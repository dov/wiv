// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#pragma once

// Tiling of huge images, the CPU half of the CPU/GPU cooperation: the GPU only ever holds a small pool of
// fixed-size tile textures (see ImageTileManager), and this decides which tiles the view needs and builds
// their pixels straight from the full-resolution data.
//
// A tile is identified by (level, tx, ty). Level L shows the image reduced by 2^L in each direction, so every
// tile has the same size in texels (kTileSize) whatever the zoom, and the number of tiles on screen stays about
// constant. A tile's texel (i, j) summarises the 2^L x 2^L source block at ((tx*T+i)*2^L, (ty*T+j)*2^L). No
// pyramid is stored: a tile is gathered from the full image on demand.

#include "ImagePluginHost.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace giv
{

constexpr int kTileSize = 1024;
// An image whose texture exceeds either limit is tiled instead of uploaded whole. Well under what even a small
// GPU can allocate (a texture needs a staging copy as well).
constexpr int kMaxUntiledDim = 8192;
constexpr size_t kMaxUntiledBytes = size_t(192) << 20;

struct TileKey
{
    int level = 0;
    int tx = 0;
    int ty = 0;
    bool operator==(const TileKey& o) const { return level == o.level && tx == o.tx && ty == o.ty; }
};

// What a tile's texels hold.
enum class TileFormat
{
    Rgba8, // 4 bytes: a plain colour image
    U8,    // raw samples, or palette indices (unpacked to one byte each)
    U16,
    F32
};

TileFormat tileFormat(const LoadedImage& image);
size_t tileElementBytes(TileFormat format);

// True when `image` is too big to hold in one GPU texture. Never for a preview or an animation.
bool needsTiling(const LoadedImage& image);

// Reduction level to show at `worldPerPixel` image pixels per screen pixel (>= 0): the largest L with
// 2^L <= worldPerPixel, so a texel is never smaller than a screen pixel.
int tileLevelFor(double worldPerPixel);

// The smallest level at which the whole image fits in one tile: the always-resident overview.
int overviewLevel(int width, int height);

// Size, in tiles, of the grid at `level`.
int tilesAcross(int size, int level);

// Tiles of `level` touching the image-pixel rectangle [x0,x1] x [y0,y1] (y down), nearest to its centre first.
std::vector<TileKey> visibleTiles(int width, int height, int level, double x0, double y0, double x1, double y1);

// Where a tile goes: the image-pixel rectangle it covers, and the fraction of its texture that is real image
// (the rest of an edge tile is padding).
struct TilePlacement
{
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float u1 = 1, v1 = 1;
};
TilePlacement tilePlacement(int width, int height, const TileKey& key);

// Fills `out` (kTileSize^2 elements of tileFormat(image), padding zeroed) with the tile's texels of `slice`.
// Palette indices are picked, never blended (a blend of two indices is some other colour); everything else is
// averaged over up to 4x4 taps per texel.
void gatherTile(const LoadedImage& image, int slice, const TileKey& key, uint8_t* out);

} // namespace giv
