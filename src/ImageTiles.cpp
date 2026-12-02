// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "ImageTiles.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>

namespace giv
{

namespace
{
constexpr int T = kTileSize;

int levelSize(int size, int level) { return static_cast<int>((static_cast<int64_t>(size) + (int64_t(1) << level) - 1) >> level); }

// What one gather needs to know about where it is reading.
struct Geometry
{
    int width, height;
    int step;       // source pixels per texel along each axis (2^level)
    int tx, ty;
    int validW, validH; // texels of the tile that are image rather than padding
    int taps;       // sample points per axis inside a texel's block
};

Geometry geometryOf(const LoadedImage& image, const TileKey& key)
{
    Geometry g{};
    g.width = image.width;
    g.height = image.height;
    g.step = 1 << key.level;
    g.tx = key.tx;
    g.ty = key.ty;
    g.validW = std::clamp(levelSize(image.width, key.level) - key.tx * T, 0, T);
    g.validH = std::clamp(levelSize(image.height, key.level) - key.ty * T, 0, T);
    g.taps = std::min(g.step, 4);
    return g;
}

// Source coordinate of tap `k` (of g.taps) in texel `i` along an axis, clamped into the image.
inline int tapCoord(const Geometry& g, int tile, int i, int k, int size)
{
    const int64_t base = (static_cast<int64_t>(tile) * T + i) * g.step;
    const int64_t offset = (static_cast<int64_t>(k) * g.step) / g.taps + g.step / g.taps / 2;
    return static_cast<int>(std::min<int64_t>(base + offset, size - 1));
}

// Raw samples (U8/U16 averaged as integers, float averaged skipping NaN).
template <class S> void gatherSamples(const S* plane, const Geometry& g, S* out)
{
    for (int j = 0; j < g.validH; ++j)
    {
        S* dst = out + static_cast<size_t>(j) * T;
        if (g.step == 1)
        {
            const S* src = plane + static_cast<size_t>(g.ty * T + j) * g.width + static_cast<size_t>(g.tx) * T;
            std::copy(src, src + g.validW, dst);
            continue;
        }
        for (int i = 0; i < g.validW; ++i)
        {
            double sum = 0;
            int count = 0;
            for (int ky = 0; ky < g.taps; ++ky)
            {
                const S* row = plane + static_cast<size_t>(tapCoord(g, g.ty, j, ky, g.height)) * g.width;
                for (int kx = 0; kx < g.taps; ++kx)
                {
                    const S v = row[tapCoord(g, g.tx, i, kx, g.width)];
                    if (v != v) continue; // NaN (float only)
                    sum += v;
                    ++count;
                }
            }
            dst[i] = count ? static_cast<S>(std::is_floating_point_v<S> ? sum / count : std::lround(sum / count))
                           : static_cast<S>(0);
        }
    }
}

void gatherRgba(const uint8_t* pixels, const Geometry& g, uint8_t* out)
{
    for (int j = 0; j < g.validH; ++j)
    {
        uint8_t* dst = out + static_cast<size_t>(j) * T * 4;
        if (g.step == 1)
        {
            const uint8_t* src = pixels + (static_cast<size_t>(g.ty * T + j) * g.width + static_cast<size_t>(g.tx) * T) * 4;
            std::memcpy(dst, src, static_cast<size_t>(g.validW) * 4);
            continue;
        }
        for (int i = 0; i < g.validW; ++i)
        {
            unsigned sum[4] = {0, 0, 0, 0};
            for (int ky = 0; ky < g.taps; ++ky)
            {
                const uint8_t* row = pixels + static_cast<size_t>(tapCoord(g, g.ty, j, ky, g.height)) * g.width * 4;
                for (int kx = 0; kx < g.taps; ++kx)
                {
                    const uint8_t* p = row + static_cast<size_t>(tapCoord(g, g.tx, i, kx, g.width)) * 4;
                    for (int c = 0; c < 4; ++c) sum[c] += p[c];
                }
            }
            const unsigned n = static_cast<unsigned>(g.taps * g.taps);
            for (int c = 0; c < 4; ++c) dst[i * 4 + c] = static_cast<uint8_t>((sum[c] + n / 2) / n);
        }
    }
}

// Palette indices: one pick per texel, from the middle of its block.
void gatherIndices(const LoadedImage& image, int slice, const Geometry& g, uint8_t* out)
{
    std::vector<uint8_t> row;
    for (int j = 0; j < g.validH; ++j)
    {
        uint8_t* dst = out + static_cast<size_t>(j) * T;
        const int64_t y = std::min<int64_t>((static_cast<int64_t>(g.ty) * T + j) * g.step + g.step / 2, g.height - 1);
        if (g.step == 1)
        {
            // Whole source row unpacked once, then the tile's span copied out.
            row.resize(static_cast<size_t>(g.width));
            const uint8_t* packed = image.samples.data() + (static_cast<size_t>(slice) * g.height + y) * image.indexedRowBytes();
            unpackIndexRow(packed, g.width, image.indexBits, row.data());
            std::copy_n(row.data() + static_cast<size_t>(g.tx) * T, g.validW, dst);
            continue;
        }
        for (int i = 0; i < g.validW; ++i)
        {
            const int64_t x = std::min<int64_t>((static_cast<int64_t>(g.tx) * T + i) * g.step + g.step / 2, g.width - 1);
            dst[i] = image.indexAt(static_cast<int>(x), static_cast<int>(y), slice);
        }
    }
}
} // namespace

TileFormat tileFormat(const LoadedImage& image)
{
    if (image.sampleType == WIV_SAMPLE_NONE) return TileFormat::Rgba8;
    if (image.isIndexed()) return TileFormat::U8;
    switch (image.sampleType)
    {
        case WIV_SAMPLE_U16: return TileFormat::U16;
        case WIV_SAMPLE_FLOAT: return TileFormat::F32;
        default: return TileFormat::U8;
    }
}

size_t tileElementBytes(TileFormat format)
{
    switch (format)
    {
        case TileFormat::Rgba8: return 4;
        case TileFormat::U16: return 2;
        case TileFormat::F32: return 4;
        default: return 1;
    }
}

bool needsTiling(const LoadedImage& image)
{
    if (image.isPreview() || image.animated || image.width <= 0 || image.height <= 0) return false;
    const TileFormat format = tileFormat(image);
    if (format == TileFormat::Rgba8 && image.rgba.empty()) return false;
    // The texture is the image, except a packed indexed one, whose texels are its padded row bytes.
    const size_t texW = image.isIndexed() ? image.indexedRowBytes() : static_cast<size_t>(image.width);
    if (texW > static_cast<size_t>(kMaxUntiledDim) || image.height > kMaxUntiledDim) return true;
    return texW * static_cast<size_t>(image.height) * tileElementBytes(format) > kMaxUntiledBytes;
}

int tileLevelFor(double worldPerPixel)
{
    int level = 0;
    while (level < 30 && static_cast<double>(int64_t(2) << level) <= worldPerPixel) ++level;
    return level;
}

int overviewLevel(int width, int height)
{
    int level = 0;
    while (levelSize(width, level) > T || levelSize(height, level) > T) ++level;
    return level;
}

int tilesAcross(int size, int level) { return (levelSize(size, level) + T - 1) / T; }

std::vector<TileKey> visibleTiles(int width, int height, int level, double x0, double y0, double x1, double y1)
{
    std::vector<TileKey> tiles;
    if (width <= 0 || height <= 0 || x1 < 0 || y1 < 0 || x0 > width || y0 > height) return tiles;
    const double span = static_cast<double>(int64_t(T) << level); // image pixels per tile
    const int nx = tilesAcross(width, level), ny = tilesAcross(height, level);
    const int tx0 = std::clamp(static_cast<int>(std::floor(x0 / span)), 0, nx - 1);
    const int tx1 = std::clamp(static_cast<int>(std::floor(x1 / span)), 0, nx - 1);
    const int ty0 = std::clamp(static_cast<int>(std::floor(y0 / span)), 0, ny - 1);
    const int ty1 = std::clamp(static_cast<int>(std::floor(y1 / span)), 0, ny - 1);
    for (int ty = ty0; ty <= ty1; ++ty)
        for (int tx = tx0; tx <= tx1; ++tx) tiles.push_back({level, tx, ty});

    // Nearest the view's centre first: those are the ones worth loading before the rest.
    const double cx = (x0 + x1) * 0.5, cy = (y0 + y1) * 0.5;
    const auto distance = [&](const TileKey& k) {
        const double dx = (k.tx + 0.5) * span - cx, dy = (k.ty + 0.5) * span - cy;
        return dx * dx + dy * dy;
    };
    std::stable_sort(tiles.begin(), tiles.end(), [&](const TileKey& a, const TileKey& b) { return distance(a) < distance(b); });
    return tiles;
}

TilePlacement tilePlacement(int width, int height, const TileKey& key)
{
    const int64_t step = int64_t(1) << key.level;
    const int validW = std::clamp(levelSize(width, key.level) - key.tx * T, 1, T);
    const int validH = std::clamp(levelSize(height, key.level) - key.ty * T, 1, T);
    TilePlacement p;
    p.x0 = static_cast<double>(key.tx * int64_t(T) * step);
    p.y0 = static_cast<double>(key.ty * int64_t(T) * step);
    p.x1 = std::min<double>(width, static_cast<double>((key.tx * int64_t(T) + validW) * step));
    p.y1 = std::min<double>(height, static_cast<double>((key.ty * int64_t(T) + validH) * step));
    p.u1 = static_cast<float>((p.x1 - p.x0) / (static_cast<double>(step) * T));
    p.v1 = static_cast<float>((p.y1 - p.y0) / (static_cast<double>(step) * T));
    return p;
}

void gatherTile(const LoadedImage& image, int slice, const TileKey& key, uint8_t* out)
{
    const TileFormat format = tileFormat(image);
    std::memset(out, 0, static_cast<size_t>(T) * T * tileElementBytes(format));
    const Geometry g = geometryOf(image, key);
    if (g.validW <= 0 || g.validH <= 0) return;

    const size_t plane = static_cast<size_t>(image.width) * image.height;
    const size_t planeOffset = static_cast<size_t>(std::clamp(slice, 0, std::max(image.depth, 1) - 1)) * plane;
    switch (format)
    {
        case TileFormat::Rgba8: gatherRgba(image.rgba.data(), g, out); break;
        case TileFormat::U16:
            gatherSamples(reinterpret_cast<const uint16_t*>(image.samples.data()) + planeOffset, g, reinterpret_cast<uint16_t*>(out));
            break;
        case TileFormat::F32:
            gatherSamples(reinterpret_cast<const float*>(image.samples.data()) + planeOffset, g, reinterpret_cast<float*>(out));
            break;
        case TileFormat::U8:
            if (image.isIndexed())
                gatherIndices(image, slice, g, out);
            else
                gatherSamples(image.samples.data() + planeOffset, g, out);
            break;
    }
}

} // namespace giv
