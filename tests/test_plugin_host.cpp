// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "DisplayImage.h"
#include "ImagePluginHost.h"
#include "IndexedPngWriter.h"
#include "Qoi.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace
{
// Writes a little-endian version 1.0 .npy file of `count` elements of `descr` ('<f4', '<u2', ...).
std::string writeNpy(const std::string& name, const char* descr, size_t w, size_t h, const void* data, size_t bytes)
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / name;
    std::string header = std::string("{'descr': '") + descr + "', 'fortran_order': False, 'shape': (" + std::to_string(h) + ", " +
                         std::to_string(w) + "), }";
    while ((10 + header.size() + 1) % 64) header += ' ';
    header += '\n';
    std::ofstream f(path, std::ios::binary);
    f.write("\x93NUMPY\x01\x00", 8);
    const uint16_t len = static_cast<uint16_t>(header.size());
    f.write(reinterpret_cast<const char*>(&len), 2);
    f.write(header.data(), static_cast<std::streamsize>(header.size()));
    f.write(static_cast<const char*>(data), static_cast<std::streamsize>(bytes));
    return path.string();
}

class PluginHostTest : public testing::Test
{
protected:
    void SetUp() override { setenv("WIV_PLUGIN_DIR", WIV_TEST_PLUGIN_DIR, 1); }
};
} // namespace

// The min/max scan is split across threads (and ignores NaN): it must still find the extremes, wherever they sit.
TEST_F(PluginHostTest, FloatMinMaxIgnoresNaNAndSpansThreads)
{
    const size_t w = 1500, h = 1400; // over a million samples, so the scan is threaded
    std::vector<float> v(w * h);
    for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(i % 1000) * 0.01f;
    v[3] = std::numeric_limits<float>::quiet_NaN();
    v[v.size() - 1] = 123.5f;  // maximum, in the last thread's part
    v[v.size() / 3 + 5] = -42.25f; // minimum, in a middle part
    const std::string path = writeNpy("wiv_test_minmax.npy", "<f4", w, h, v.data(), v.size() * sizeof(float));

    auto img = giv::ImagePluginHost::load(path);
    ASSERT_TRUE(img.has_value());
    EXPECT_EQ(img->width, static_cast<int>(w));
    EXPECT_EQ(img->height, static_cast<int>(h));
    EXPECT_FLOAT_EQ(img->sampleMin, -42.25f);
    EXPECT_FLOAT_EQ(img->sampleMax, 123.5f);
    std::filesystem::remove(path);
}

TEST_F(PluginHostTest, Uint16MinMax)
{
    const size_t w = 1300, h = 1300;
    std::vector<uint16_t> v(w * h, 1000);
    v[7] = 3;
    v[v.size() - 2] = 65535;
    const std::string path = writeNpy("wiv_test_minmax16.npy", "<u2", w, h, v.data(), v.size() * 2);

    auto img = giv::ImagePluginHost::load(path);
    ASSERT_TRUE(img.has_value());
    EXPECT_FLOAT_EQ(img->sampleMin, 3.0f);
    EXPECT_FLOAT_EQ(img->sampleMax, 65535.0f);
    std::filesystem::remove(path);
}

// The host keeps the plugin's own buffers (no copy): their contents must be intact, survive copies of the image,
// and be released cleanly when the last copy goes.
TEST_F(PluginHostTest, AdoptedPluginBuffersStayValid)
{
    const size_t w = 64, h = 48;
    std::vector<uint16_t> v(w * h);
    for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<uint16_t>(i * 7);
    const std::string path = writeNpy("wiv_test_adopt.npy", "<u2", w, h, v.data(), v.size() * 2);

    giv::LoadedImage copy;
    {
        auto img = giv::ImagePluginHost::load(path);
        ASSERT_TRUE(img.has_value());
        ASSERT_EQ(img->samples.size(), v.size() * 2);
        copy = *img; // shares the buffers
    }
    ASSERT_EQ(copy.samples.size(), v.size() * 2);
    EXPECT_EQ(std::memcmp(copy.samples.data(), v.data(), v.size() * 2), 0);
    EXPECT_EQ(copy.rgba.size(), w * h * 4);
    std::filesystem::remove(path);
}

// The qoi plugin loads a file written by the shared codec, by suffix and by content.
TEST_F(PluginHostTest, QoiPluginLoadsEncodedImage)
{
    const int w = 5, h = 3;
    std::vector<uint8_t> px(w * h * 4);
    for (size_t i = 0; i < px.size(); ++i) px[i] = static_cast<uint8_t>(i * 7);
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    const auto enc = giv::qoi::encode(px.data(), w, h, 4);
    for (const char* name : {"wiv_test_qoi.qoi", "wiv_test_qoi_noext.bin"})
    {
        const std::filesystem::path path = std::filesystem::temp_directory_path() / name;
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(enc.data()), static_cast<std::streamsize>(enc.size()));
        auto img = giv::ImagePluginHost::load(path.string());
        ASSERT_TRUE(img.has_value()) << name;
        EXPECT_EQ(img->width, w);
        EXPECT_EQ(img->height, h);
        EXPECT_EQ(std::memcmp(img->rgba.data(), px.data(), px.size()), 0);
        std::filesystem::remove(path);
    }
}

// A paletted PNG is kept as palette indices (no RGBA) at every bit depth, and shows through its palette.
TEST_F(PluginHostTest, PalettedPngStaysIndexed)
{
    for (int depth : {1, 2, 4, 8})
    {
        const int colours = std::min(1 << depth, 5);
        std::vector<std::array<uint8_t, 3>> palette;
        for (int i = 0; i < colours; ++i)
            palette.push_back({static_cast<uint8_t>(10 + 40 * i), static_cast<uint8_t>(200 - 30 * i), static_cast<uint8_t>(7 * i + 1)});
        const int w = 37, h = 11; // odd width: rows end mid-byte for the packed depths
        const std::string path = writeIndexedPng("wiv_test_indexed" + std::to_string(depth) + ".png", depth, w, h, palette, false);

        auto img = giv::ImagePluginHost::load(path);
        ASSERT_TRUE(img.has_value()) << depth;
        EXPECT_EQ(img->width, w);
        EXPECT_EQ(img->height, h);
        ASSERT_TRUE(img->isIndexed()) << depth;
        EXPECT_EQ(img->sampleType, WIV_SAMPLE_U8);
        EXPECT_TRUE(img->rgba.empty());
        EXPECT_FLOAT_EQ(img->sampleMin, 0.0f);
        EXPECT_FLOAT_EQ(img->sampleMax, 255.0f);
        // Kept packed as the file stores it: `depth` bits per index, every row padded to a whole byte.
        EXPECT_EQ(img->indexBits, depth);
        ASSERT_EQ(img->samples.size(), (static_cast<size_t>(w) * depth + 7) / 8 * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const size_t i = static_cast<size_t>(y) * w + x;
                const int idx = (x + y) % colours;
                ASSERT_EQ(img->indexAt(x, y), idx) << depth << " @" << x << "," << y; // indices unscaled
                ASSERT_EQ(img->indexAtFlat(i), idx) << depth << " @" << x << "," << y;
                const uint32_t px = giv::displayRgbaAt(*img, 0, 255, giv::colormaps::Id::None, false, i);
                EXPECT_EQ(px & 0xff, palette[idx][0]);
                EXPECT_EQ((px >> 8) & 0xff, palette[idx][1]);
                EXPECT_EQ((px >> 16) & 0xff, palette[idx][2]);
            }

        // The GPU table is the palette whatever contrast window is set, so the stretch before it cancels out.
        for (std::pair<float, float> window : {std::pair<float, float>{0, 255}, {0, 4}, {1, 200}})
        {
            const std::vector<uint8_t> lut = giv::displayLut(*img, window.first, window.second, giv::colormaps::Id::None, false, 0);
            ASSERT_EQ(lut.size(), 256u * 3);
            for (int idx = 0; idx < colours; ++idx)
            {
                const double range = static_cast<double>(window.second) - window.first;
                const int u = std::clamp(static_cast<int>((idx - window.first) / range * 255.0 + 0.5), 0, 255);
                if (idx >= window.first && idx <= window.second) EXPECT_EQ(lut[u * 3], palette[idx][0]) << depth << " window " << window.first;
            }
        }

        // The fallbacks that do need pixels.
        giv::LoadedImage expanded = *img;
        giv::expandPaletteToRgba(expanded);
        EXPECT_EQ(giv::paletteRgba(*img).size(), expanded.rgba.size());
        ASSERT_EQ(expanded.rgba.size(), static_cast<size_t>(w) * h * 4);
        EXPECT_EQ(expanded.rgba[3], 255);
        EXPECT_EQ(expanded.rgba[(static_cast<size_t>(h - 1) * w + (w - 1)) * 4 + 1], palette[(w - 1 + h - 1) % colours][1]);
        const std::vector<uint8_t> same = giv::paletteBoxDownscale(*img, w, h);
        ASSERT_EQ(same.size(), expanded.rgba.size());
        EXPECT_TRUE(std::equal(same.begin(), same.end(), expanded.rgba.data()));
        std::filesystem::remove(path);
    }
}

// Block averaging runs on the palette colours: a 2x2 block of black/white pixels comes out mid-gray.
TEST_F(PluginHostTest, PaletteBoxDownscaleAverages)
{
    giv::LoadedImage image;
    image.width = 4;
    image.height = 2;
    image.indexBits = 8; // one index per byte
    image.sampleType = WIV_SAMPLE_U8;
    image.samples = std::vector<uint8_t>{0, 1, 1, 1, 1, 0, 1, 1};
    image.palette.assign(256 * 3, 0);
    image.palette[3] = image.palette[4] = image.palette[5] = 200; // index 1 = (200,200,200), index 0 = black
    const std::vector<uint8_t> out = giv::paletteBoxDownscale(image, 2, 1);
    ASSERT_EQ(out.size(), 2u * 4);
    EXPECT_EQ(out[0], 100); // (0 + 200 + 200 + 0) / 4
    EXPECT_EQ(out[4], 200);
    EXPECT_EQ(out[3], 255);
}

// Transparency can't go through the palette table: such a file keeps the RGBA decode.
TEST_F(PluginHostTest, PalettedPngWithTransparencyFallsBackToRgba)
{
    const std::vector<std::array<uint8_t, 3>> palette{{255, 0, 0}, {0, 255, 0}};
    const std::string path = writeIndexedPng("wiv_test_indexed_trns.png", 2, 8, 4, palette, true);
    auto img = giv::ImagePluginHost::load(path);
    ASSERT_TRUE(img.has_value());
    EXPECT_FALSE(img->isIndexed());
    ASSERT_EQ(img->rgba.size(), 8u * 4 * 4);
    EXPECT_EQ(img->rgba[0], 255); // index 0 = red, alpha 0x80 from the first tRNS entry
    EXPECT_EQ(img->rgba[3], 0x80);
    std::filesystem::remove(path);
}

// The same picture at every packing: unpacking rows, expanding and block-averaging agree with the 8-bit form.
TEST_F(PluginHostTest, PackedIndexRowsUnpackLikeEightBit)
{
    for (int bits : {1, 2, 4})
    {
        const int w = 21, h = 6, colours = 1 << bits;
        giv::LoadedImage packed;
        packed.width = w;
        packed.height = h;
        packed.sampleType = WIV_SAMPLE_U8;
        packed.indexBits = bits;
        packed.palette.assign(256 * 3, 0);
        for (int i = 0; i < colours; ++i) packed.palette[i * 3] = static_cast<uint8_t>(i * 255 / (colours - 1)), packed.palette[i * 3 + 1] = static_cast<uint8_t>(255 - i);
        giv::LoadedImage plain = packed;
        plain.indexBits = 8;
        std::vector<uint8_t> packedBytes(giv::indexRowBytes(w, bits) * h, 0), plainBytes(static_cast<size_t>(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const unsigned idx = static_cast<unsigned>((x * 5 + y * 3) % colours);
                plainBytes[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(idx);
                const int bit = x * bits;
                packedBytes[giv::indexRowBytes(w, bits) * y + bit / 8] |= static_cast<uint8_t>(idx << (8 - bits - bit % 8)); // MSB first
            }
        packed.samples = std::vector<uint8_t>(packedBytes);
        plain.samples = std::vector<uint8_t>(plainBytes);
        EXPECT_EQ(giv::paletteRgba(packed), giv::paletteRgba(plain)) << bits;
        EXPECT_EQ(giv::paletteBoxDownscale(packed, 7, 3), giv::paletteBoxDownscale(plain, 7, 3)) << bits;
        for (size_t i = 0; i < plainBytes.size(); ++i) ASSERT_EQ(packed.indexAtFlat(i), plainBytes[i]) << bits << " @" << i;
        std::vector<uint8_t> row(w);
        giv::unpackIndexRow(packedBytes.data() + giv::indexRowBytes(w, bits) * 2, w, bits, row.data());
        EXPECT_TRUE(std::equal(row.begin(), row.end(), plainBytes.begin() + static_cast<size_t>(2) * w)) << bits;
    }
}
