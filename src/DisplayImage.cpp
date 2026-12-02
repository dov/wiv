// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "DisplayImage.h"

#include "ImagePluginHost.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace giv
{

namespace
{

// Splits [0, n) over the hardware threads. Rendering a 15-megapixel image is
// memory-bound but still scales well over a few cores; small images stay on
// the calling thread.
template <class Fn> void parallelRange(size_t n, Fn fn)
{
    const size_t kMinPerThread = 1u << 18;
    const size_t threads = std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), std::max<size_t>(1, n / kMinPerThread));
    if (threads <= 1)
    {
        fn(size_t{0}, n);
        return;
    }
    std::vector<std::thread> pool;
    const size_t chunk = (n + threads - 1) / threads;
    for (size_t t = 1; t < threads; ++t)
    {
        const size_t begin = t * chunk, end = std::min(n, begin + chunk);
        if (begin < end) pool.emplace_back([=] { fn(begin, end); });
    }
    fn(size_t{0}, std::min(n, chunk));
    for (auto& th : pool) th.join();
}

uint32_t packRgba(const uint8_t* lut, int u8)
{
    uint8_t px[4];
    if (lut)
    {
        px[0] = lut[u8 * 3 + 0];
        px[1] = lut[u8 * 3 + 1];
        px[2] = lut[u8 * 3 + 2];
    }
    else
        px[0] = px[1] = px[2] = static_cast<uint8_t>(u8);
    px[3] = 255;
    uint32_t v;
    std::memcpy(&v, px, 4);
    return v;
}

// Contrast-stretches a sample to a 0..255 index (same rounding as before: nearest, clamped).
int stretch(double v, double contrastMin, double range)
{
    const double x = range != 0.0 ? (v - contrastMin) / range * 255.0 : 127.5;
    if (!(x > 0.0)) return 0; // also NaN
    if (x >= 255.0) return 255;
    return static_cast<int>(x + 0.5);
}

// Integer samples have at most 65536 distinct values, so the whole
// stretch + colormap is one table lookup per pixel.
template <class T>
void renderIntegral(const T* in, size_t n, size_t tableSize, double contrastMin, double range, const uint8_t* lut, uint8_t* out)
{
    std::vector<uint32_t> table(tableSize);
    for (size_t v = 0; v < tableSize; ++v) table[v] = packRgba(lut, stretch(static_cast<double>(v), contrastMin, range));
    parallelRange(n, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) std::memcpy(out + i * 4, &table[in[i]], 4);
    });
}

// giv's PSEUDO_COLOR_EQUALIZE / PSEUDO_COLOR_NORMALIZE (giv-win.gob): the gray
// table is derived from the contrast-stretched 8-bit image itself.
std::vector<uint8_t> adaptiveLut(const LoadedImage& src, double contrastMin, double range, colormaps::Id id, int slice)
{
    const size_t pixelCount = static_cast<size_t>(src.width) * src.height;
    const size_t sliceOffset = pixelCount * static_cast<size_t>(std::max(0, slice));
    std::array<size_t, 256> hist{};
    switch (src.sampleType)
    {
        case WIV_SAMPLE_U8:
        {
            const uint8_t* in = src.samples.data() + sliceOffset;
            std::array<int, 256> level;
            for (int v = 0; v < 256; ++v) level[v] = stretch(v, contrastMin, range);
            for (size_t i = 0; i < pixelCount; ++i) ++hist[level[in[i]]];
            break;
        }
        case WIV_SAMPLE_U16:
        {
            const uint16_t* in = reinterpret_cast<const uint16_t*>(src.samples.data()) + sliceOffset;
            std::vector<uint8_t> level(65536);
            for (int v = 0; v < 65536; ++v) level[v] = static_cast<uint8_t>(stretch(v, contrastMin, range));
            for (size_t i = 0; i < pixelCount; ++i) ++hist[level[in[i]]];
            break;
        }
        case WIV_SAMPLE_FLOAT:
        {
            const float* in = reinterpret_cast<const float*>(src.samples.data()) + sliceOffset;
            for (size_t i = 0; i < pixelCount; ++i) ++hist[stretch(in[i], contrastMin, range)];
            break;
        }
        default: break;
    }

    std::array<uint8_t, 256> map{};
    if (id == colormaps::Id::Equalize)
    {
        size_t accumulated = 0; // pixels strictly below this level
        for (int level = 0; level < 256; ++level)
        {
            map[level] = static_cast<uint8_t>(accumulated * 255 / std::max<size_t>(pixelCount, 1));
            accumulated += hist[level];
        }
    }
    else
    {
        int lo = 255, hi = 0;
        for (int level = 0; level < 256; ++level)
            if (hist[level])
            {
                lo = std::min(lo, level);
                hi = std::max(hi, level);
            }
        const int span = std::max(hi - lo, 1);
        for (int level = 0; level < 256; ++level) map[level] = static_cast<uint8_t>(std::clamp(255 * (level - lo) / span, 0, 255));
    }
    std::vector<uint8_t> lut(256 * 3);
    for (int level = 0; level < 256; ++level) lut[level * 3] = lut[level * 3 + 1] = lut[level * 3 + 2] = map[level];
    return lut;
}

} // namespace

std::vector<uint8_t> displayLut(const LoadedImage& src, float contrastMin, float contrastMax, colormaps::Id colormapId,
                                bool colormapEnabled, int slice, float gamma, bool logScale)
{
    if (src.isIndexed())
    {
        // The palette is the image's own colour: the window, colormap and gamma don't apply. The stretch
        // that runs before this table is undone, so index v shows palette[v] whatever the window is.
        const double range = static_cast<double>(contrastMax) - contrastMin;
        std::vector<uint8_t> out(256 * 3);
        for (int u = 0; u < 256; ++u)
        {
            const int v = std::clamp(static_cast<int>(std::lround(range != 0.0 ? contrastMin + u * range / 255.0 : contrastMin)), 0, 255);
            std::copy_n(&src.palette[v * 3], 3, &out[u * 3]);
        }
        return out;
    }
    std::vector<uint8_t> base;
    if (colormapEnabled)
    {
        if (colormaps::isAdaptive(colormapId))
            base = adaptiveLut(src, contrastMin, static_cast<double>(contrastMax) - contrastMin, colormapId, slice);
        else if (const uint8_t* lut = colormaps::lut(colormapId))
            base.assign(lut, lut + 256 * 3);
    }
    const bool hasGamma = gamma > 0.0f && gamma != 1.0f;
    if (!hasGamma && !logScale) return base;
    if (!(gamma > 0.0f)) gamma = 1.0f;

    if (base.empty()) // gray ramp
    {
        base.resize(256 * 3);
        for (int i = 0; i < 256; ++i) base[i * 3] = base[i * 3 + 1] = base[i * 3 + 2] = static_cast<uint8_t>(i);
    }
    std::vector<uint8_t> out(256 * 3);
    const double inv = 1.0 / gamma;
    for (int i = 0; i < 256; ++i)
    {
        double t = i / 255.0;
        if (logScale) t = std::log1p(100.0 * t) / std::log(101.0);
        const int j = std::clamp(static_cast<int>(std::lround(255.0 * std::pow(t, inv))), 0, 255);
        std::copy_n(&base[j * 3], 3, &out[i * 3]);
    }
    return out;
}

void renderDisplayRgba(const LoadedImage& src, float contrastMin, float contrastMax,
                        colormaps::Id colormapId, bool colormapEnabled, PixelBuffer& outRgba,
                        int slice, float gamma, bool logScale)
{
    if (src.sampleType == WIV_SAMPLE_NONE)
    {
        outRgba = src.rgba; // shares the buffer: a colour image is displayed as is
        return;
    }
    if (src.isIndexed())
    {
        outRgba = paletteRgba(src, slice); // the palette is the colour: no window or colormap
        return;
    }
    const size_t pixelCount = static_cast<size_t>(src.width) * src.height;
    std::vector<uint8_t> rendered(pixelCount * 4);

    const std::vector<uint8_t> lutTable = displayLut(src, contrastMin, contrastMax, colormapId, colormapEnabled, slice, gamma, logScale);
    const uint8_t* lut = lutTable.empty() ? nullptr : lutTable.data();
    const double range = static_cast<double>(contrastMax) - contrastMin;
    const size_t sliceOffset = pixelCount * static_cast<size_t>(std::max(0, slice));
    uint8_t* out = rendered.data();

    switch (src.sampleType)
    {
        case WIV_SAMPLE_U8:
            renderIntegral(src.samples.data() + sliceOffset, pixelCount, 256, contrastMin, range, lut, out);
            break;
        case WIV_SAMPLE_U16:
            renderIntegral(reinterpret_cast<const uint16_t*>(src.samples.data()) + sliceOffset, pixelCount, 65536, contrastMin,
                           range, lut, out);
            break;
        case WIV_SAMPLE_FLOAT:
        {
            uint32_t table[256];
            for (int u = 0; u < 256; ++u) table[u] = packRgba(lut, u);
            const float* in = reinterpret_cast<const float*>(src.samples.data()) + sliceOffset;
            const float fmin = contrastMin, scale = range != 0.0 ? static_cast<float>(255.0 / range) : 0.0f;
            const float fallback = 127.5f;
            parallelRange(pixelCount, [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i)
                {
                    const float x = range != 0.0 ? (in[i] - fmin) * scale : fallback;
                    const int u8 = !(x > 0.0f) ? 0 : (x >= 255.0f ? 255 : static_cast<int>(x + 0.5f));
                    std::memcpy(out + i * 4, &table[u8], 4);
                }
            });
            break;
        }
        default:
        {
            const uint32_t black = packRgba(nullptr, 0);
            for (size_t i = 0; i < pixelCount; ++i) std::memcpy(out + i * 4, &black, 4);
        }
    }
    outRgba = std::move(rendered);
}

uint32_t displayRgbaAt(const LoadedImage& src, float contrastMin, float contrastMax, colormaps::Id colormapId,
                       bool colormapEnabled, size_t sampleIndex, float gamma, bool logScale)
{
    if (src.isIndexed()) return packRgba(src.palette.data(), src.indexAtFlat(sampleIndex));
    double v = 0.0;
    switch (src.sampleType)
    {
        case WIV_SAMPLE_U8: v = src.samples[sampleIndex]; break;
        case WIV_SAMPLE_U16: v = reinterpret_cast<const uint16_t*>(src.samples.data())[sampleIndex]; break;
        case WIV_SAMPLE_FLOAT: v = reinterpret_cast<const float*>(src.samples.data())[sampleIndex]; break;
        default: break;
    }
    const double range = static_cast<double>(contrastMax) - contrastMin;
    if ((logScale || (gamma != 1.0f && gamma > 0.0f)) && (!colormapEnabled || !colormaps::isAdaptive(colormapId)))
    {
        const std::vector<uint8_t> t = displayLut(src, contrastMin, contrastMax, colormapId, colormapEnabled, 0, gamma, logScale);
        return packRgba(t.data(), stretch(v, contrastMin, range));
    }
    if (!colormapEnabled || !colormaps::isAdaptive(colormapId))
        return packRgba(colormapEnabled ? colormaps::lut(colormapId) : nullptr, stretch(v, contrastMin, range));

    // Equalize/Normalize need the whole image's histogram: keep the table for
    // the pixel under the cursor instead of rebuilding it on every mouse move.
    static struct
    {
        const void* samples = nullptr;
        float min = 0, max = 0, gamma = 1;
        bool logScale = false;
        colormaps::Id id = colormaps::Id::None;
        std::vector<uint8_t> lut;
    } cache;
    const size_t pixelCount = static_cast<size_t>(src.width) * src.height;
    const int slice = pixelCount ? static_cast<int>(sampleIndex / pixelCount) : 0;
    if (cache.samples != src.samples.data() || cache.min != contrastMin || cache.max != contrastMax || cache.id != colormapId || cache.gamma != gamma || cache.logScale != logScale ||
        cache.lut.empty())
    {
        cache.lut = displayLut(src, contrastMin, contrastMax, colormapId, true, slice, gamma, logScale);
        cache.gamma = gamma;
        cache.logScale = logScale;
        cache.samples = src.samples.data();
        cache.min = contrastMin;
        cache.max = contrastMax;
        cache.id = colormapId;
    }
    return packRgba(cache.lut.data(), stretch(v, contrastMin, range));
}

std::vector<uint8_t> paletteRgba(const LoadedImage& src, int slice)
{
    if (!src.isIndexed() || src.sampleType != WIV_SAMPLE_U8 || src.width <= 0 || src.height <= 0) return {};
    const int w = src.width, h = src.height;
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
    uint32_t table[256];
    for (int i = 0; i < 256; ++i) table[i] = packRgba(src.palette.data(), i);
    const size_t rowBytes = src.indexedRowBytes();
    const uint8_t* base = src.samples.data() + rowBytes * static_cast<size_t>(h) * static_cast<size_t>(std::max(0, slice));
    // Rows are independent: unpack each into a scratch row of indices and look the colours up.
    parallelRange(static_cast<size_t>(h) * w, [&](size_t begin, size_t end) {
        std::vector<uint8_t> row(static_cast<size_t>(w));
        for (size_t y = (begin + w - 1) / w; y * w < end; ++y) // the rows that start inside [begin, end)
        {
            unpackIndexRow(base + y * rowBytes, w, src.indexBits, row.data());
            for (int x = 0; x < w; ++x) std::memcpy(&rgba[(y * w + x) * 4], &table[row[x]], 4);
        }
    });
    return rgba;
}

void expandPaletteToRgba(LoadedImage& image)
{
    if (!image.isIndexed() || !image.rgba.empty()) return;
    std::vector<uint8_t> rgba = paletteRgba(image, 0);
    if (!rgba.empty()) image.rgba = std::move(rgba);
}

std::vector<uint8_t> paletteBoxDownscale(const LoadedImage& src, int dw, int dh, int slice)
{
    const int sw = src.width, sh = src.height;
    if (!src.isIndexed() || src.sampleType != WIV_SAMPLE_U8 || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return {};
    dw = std::min(dw, sw);
    dh = std::min(dh, sh);
    std::vector<uint8_t> out(static_cast<size_t>(dw) * dh * 4);
    const size_t rowBytes = src.indexedRowBytes();
    const uint8_t* base = src.samples.data() + rowBytes * static_cast<size_t>(sh) * static_cast<size_t>(std::max(0, slice));
    const uint8_t* pal = src.palette.data();

    std::vector<int> xs(static_cast<size_t>(dw) + 1);
    for (int dx = 0; dx <= dw; ++dx) xs[dx] = static_cast<int>(static_cast<int64_t>(dx) * sw / dw);

    // Each destination pixel is the plain average of the source block it covers; destination rows are
    // independent, so they are dealt out to the cores. (The source is read once: ~100 MB for a huge 2-bit slice.)
    const auto doRows = [&](int dyBegin, int dyEnd) {
        std::vector<uint64_t> sum(static_cast<size_t>(dw) * 3);
        std::vector<uint8_t> row(static_cast<size_t>(sw)); // one source row of unpacked indices
        for (int dy = dyBegin; dy < dyEnd; ++dy)
        {
            std::fill(sum.begin(), sum.end(), 0);
            const int y0 = static_cast<int>(static_cast<int64_t>(dy) * sh / dh), y1 = static_cast<int>(static_cast<int64_t>(dy + 1) * sh / dh);
            for (int y = y0; y < y1; ++y)
            {
                unpackIndexRow(base + static_cast<size_t>(y) * rowBytes, sw, src.indexBits, row.data());
                for (int dx = 0; dx < dw; ++dx)
                {
                    uint64_t r = 0, g = 0, b = 0;
                    for (int x = xs[dx]; x < xs[dx + 1]; ++x)
                    {
                        const uint8_t* c = pal + row[x] * 3;
                        r += c[0], g += c[1], b += c[2];
                    }
                    sum[dx * 3] += r, sum[dx * 3 + 1] += g, sum[dx * 3 + 2] += b;
                }
            }
            for (int dx = 0; dx < dw; ++dx)
            {
                const uint64_t n = static_cast<uint64_t>(y1 - y0) * (xs[dx + 1] - xs[dx]);
                uint8_t* px = &out[(static_cast<size_t>(dy) * dw + dx) * 4];
                for (int c = 0; c < 3; ++c) px[c] = static_cast<uint8_t>((sum[dx * 3 + c] + n / 2) / n);
                px[3] = 255;
            }
        }
    };
    const int threads = static_cast<int>(std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), static_cast<size_t>(dh)));
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t) pool.emplace_back(doRows, dh * t / threads, dh * (t + 1) / threads);
    doRows(0, dh / threads);
    for (auto& th : pool) th.join();
    return out;
}

} // namespace giv
