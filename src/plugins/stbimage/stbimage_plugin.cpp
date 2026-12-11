// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
//
// stbimage_plugin.cpp - wiv image plugin for PNG/JPEG/BMP/TGA/GIF/PSD via
// the vendored single-header stb_image (third_party/stb_image.h).
//
#include "../wiv_plugin_common.h"

#define STBI_WINDOWS_UTF8
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "stbimage_anim.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Paletted PNGs (1/2/4/8-bit, no transparency) are read with libpng as palette indices, never expanded
// to RGBA and - below 8 bits - never unpacked: a 390 Mpixel 2-bit slice is then a 97 MB index buffer
// instead of a 1.5 GB RGBA one, and the viewer applies the palette on the GPU. Everything else, and any file libpng rejects, goes to stb.
#if defined(WIV_HAVE_LIBPNG) && !defined(_WIN32)
#include <csetjmp>
#include <png.h>
#define WIV_INDEXED_PNG 1
#endif

namespace
{

bool hasExtension(const std::string& filename, const char* ext)
{
    size_t n = std::strlen(ext);
    if (filename.size() < n)
        return false;
    return std::equal(filename.end() - n, filename.end(), ext, [](char a, char b)
                       { return std::tolower(static_cast<unsigned char>(a)) == b; });
}

} // namespace

#ifdef WIV_INDEXED_PNG
namespace
{

struct PngRead
{
    FILE* file = nullptr;
    png_structp png = nullptr;
    png_infop info = nullptr;
    unsigned char* indices = nullptr;
    std::vector<png_bytep> rows;
    ~PngRead()
    {
        if (png) png_destroy_read_struct(&png, info ? &info : nullptr, nullptr);
        if (file) std::fclose(file);
        std::free(indices);
    }
};

// Returns the image, or NULL if `filename` isn't a paletted PNG this path handles (or libpng fails on it).
WivPluginImage* loadIndexedPng(const char* filename)
{
    PngRead* rd = new PngRead; // heap: it is reached from the longjmp'd error handler's frame
    WivPluginImage* result = nullptr;
    do
    {
        rd->file = std::fopen(filename, "rb");
        if (!rd->file) break;
        unsigned char sig[8];
        if (std::fread(sig, 1, 8, rd->file) != 8 || png_sig_cmp(sig, 0, 8) != 0) break;
        rd->png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
        if (!rd->png) break;
        rd->info = png_create_info_struct(rd->png);
        if (!rd->info) break;
        if (setjmp(png_jmpbuf(rd->png))) break; // libpng error: fall back to stb

        png_init_io(rd->png, rd->file);
        png_set_sig_bytes(rd->png, 8);
        png_read_info(rd->png, rd->info);
        if (png_get_color_type(rd->png, rd->info) != PNG_COLOR_TYPE_PALETTE || png_get_valid(rd->png, rd->info, PNG_INFO_tRNS))
            break;
        const png_uint_32 width = png_get_image_width(rd->png, rd->info), height = png_get_image_height(rd->png, rd->info);
        if (width == 0 || height == 0 || width > 0x7fffffffu / 4 || height > 0x7fffffffu) break;
        png_colorp palette = nullptr;
        int paletteSize = 0;
        if (!png_get_PLTE(rd->png, rd->info, &palette, &paletteSize) || paletteSize < 1 || paletteSize > 256) break;

        // Indices stay packed as the file stores them (1/2/4 bits, MSB first, rows padded to a byte): no
        // png_set_packing, so a 2-bit image is a quarter of the memory and the GPU unpacks it.
        const int bitDepth = png_get_bit_depth(rd->png, rd->info);
        png_set_interlace_handling(rd->png);
        png_read_update_info(rd->png, rd->info);
        const size_t rowBytes = (static_cast<size_t>(width) * bitDepth + 7) / 8;
        if (png_get_rowbytes(rd->png, rd->info) != rowBytes) break;

        rd->indices = static_cast<unsigned char*>(std::malloc(rowBytes * height));
        if (!rd->indices) break;
        rd->rows.resize(height);
        for (png_uint_32 y = 0; y < height; ++y) rd->rows[y] = rd->indices + static_cast<size_t>(y) * rowBytes;
        png_read_image(rd->png, rd->rows.data());
        png_read_end(rd->png, nullptr);

        WivPluginImage* img = wiv_plugin::allocImage(static_cast<int>(width), static_cast<int>(height), /*withPreview=*/false);
        img->sampleType = WIV_SAMPLE_U8;
        img->indexBits = bitDepth;
        img->samples = rd->indices; // freed by wiv_plugin_free_image, so no longer ours
        rd->indices = nullptr;
        img->palette = static_cast<unsigned char*>(std::calloc(256 * 3, 1));
        for (int i = 0; i < paletteSize; ++i)
        {
            img->palette[i * 3] = palette[i].red;
            img->palette[i * 3 + 1] = palette[i].green;
            img->palette[i * 3 + 2] = palette[i].blue;
        }
        result = img;
    } while (false);
    delete rd;
    return result;
}

} // namespace
#endif

extern "C" bool wiv_plugin_supports_file(const char* filename)
{
    std::string f(filename);
    static const char* kExtensions[] = {".png", ".apng", ".jpg", ".jpeg", ".bmp", ".tga", ".gif", ".psd"};
    for (const char* ext : kExtensions)
        if (hasExtension(f, ext))
            return true;
    return false;
}

extern "C" WivPluginImage* wiv_plugin_load_image(const char* filename, char** error_msg)
{
#ifdef WIV_INDEXED_PNG
    if (hasExtension(filename, ".png") || hasExtension(filename, ".apng"))
        if (WivPluginImage* indexed = loadIndexedPng(filename)) return indexed;
#endif
    int width = 0, height = 0, channels = 0;
    unsigned char* pixels = stbi_load(filename, &width, &height, &channels, 4);
    if (!pixels)
    {
        if (error_msg)
            *error_msg = wiv_plugin::makeError("stbimage: failed to load %s", filename);
        return nullptr;
    }

    // stb allocates with plain malloc, which is what wiv_plugin_free_image() frees with, so the
    // decoded buffer is adopted as it is instead of being copied (a multi-GB copy for huge images).
    WivPluginImage* img = wiv_plugin::allocImage(width, height, /*withPreview=*/false);
    img->rgba = pixels;

    // 16-bit grayscale PNG carries real dynamic range beyond the 8-bit
    // preview above - decode it a second time into a raw sample buffer for
    // the Contrast/Color Table tools. Other formats/channel counts stay
    // RGBA8-only (stbi_load already collapsed them to an 8-bit preview).
    int rawWidth = 0, rawHeight = 0, rawChannels = 0;
    if (stbi_info(filename, &rawWidth, &rawHeight, &rawChannels) && rawChannels == 1 &&
        stbi_is_16_bit(filename))
    {
        unsigned short* samples16 = stbi_load_16(filename, &rawWidth, &rawHeight, &rawChannels, 1);
        if (samples16 && rawWidth == width && rawHeight == height)
        {
            wiv_plugin::allocSamples(img, WIV_SAMPLE_U16);
            std::memcpy(img->samples, samples16, static_cast<size_t>(width) * height * 2);
        }
        if (samples16)
            stbi_image_free(samples16);
    }

    // 8-bit gray stored as RGB/RGBA (or as plain gray/gray+alpha, which stb has expanded to RGBA above) is
    // really single-channel: give it raw samples too, so Contrast and Color Table work on it. Only when
    // every pixel has R == G == B and is opaque - alpha would be lost in a sample buffer.
    if (img->sampleType == WIV_SAMPLE_NONE)
    {
        const size_t count = static_cast<size_t>(width) * height;
        size_t i = 0;
        for (; i < count; ++i)
        {
            const unsigned char* px = pixels + i * 4;
            if (px[0] != px[1] || px[0] != px[2] || px[3] != 255) break;
        }
        if (i == count)
        {
            wiv_plugin::allocSamples(img, WIV_SAMPLE_U8);
            auto* dst = static_cast<unsigned char*>(img->samples);
            for (size_t k = 0; k < count; ++k) dst[k] = pixels[k * 4];
        }
    }

    return img;
}
