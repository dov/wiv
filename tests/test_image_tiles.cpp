// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "ImageTiles.h"

#include <gtest/gtest.h>

#include <cmath>
#include <vector>

using namespace giv;

namespace
{
constexpr int T = kTileSize;

LoadedImage rgbaImage(int w, int h)
{
    LoadedImage image;
    image.width = w;
    image.height = h;
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
            p[0] = static_cast<uint8_t>(x);
            p[1] = static_cast<uint8_t>(y);
            p[2] = static_cast<uint8_t>(x + y);
            p[3] = 255;
        }
    image.rgba = std::move(px);
    return image;
}

// A palette image of `bits`-bit indices (x + y) % (1 << bits), packed as PNG stores them.
LoadedImage indexedImage(int w, int h, int bits)
{
    LoadedImage image;
    image.width = w;
    image.height = h;
    image.sampleType = WIV_SAMPLE_U8;
    image.palette.assign(256 * 3, 0);
    image.indexBits = bits;
    const size_t rowBytes = image.indexedRowBytes();
    std::vector<uint8_t> packed(rowBytes * h, 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const unsigned v = static_cast<unsigned>(x + y) % (1u << bits);
            if (bits >= 8)
                packed[y * rowBytes + x] = static_cast<uint8_t>(v);
            else
            {
                const int perByte = 8 / bits;
                packed[y * rowBytes + x / perByte] |= static_cast<uint8_t>(v << (8 - bits - (x % perByte) * bits));
            }
        }
    image.samples = std::move(packed);
    return image;
}
} // namespace

TEST(ImageTiles, LevelsFollowZoom)
{
    EXPECT_EQ(tileLevelFor(0.1), 0);
    EXPECT_EQ(tileLevelFor(1.0), 0);
    EXPECT_EQ(tileLevelFor(1.99), 0);
    EXPECT_EQ(tileLevelFor(2.0), 1);
    EXPECT_EQ(tileLevelFor(7.9), 2);
    EXPECT_EQ(tileLevelFor(8.0), 3);
}

TEST(ImageTiles, OverviewFitsOneTile)
{
    EXPECT_EQ(overviewLevel(T, T), 0);
    EXPECT_EQ(overviewLevel(T + 1, 10), 1);
    EXPECT_EQ(overviewLevel(25856, 15112), 5); // 808 x 473 texels
    EXPECT_EQ(tilesAcross(25856, 5), 1);
    EXPECT_EQ(tilesAcross(25856, 0), 26);
}

TEST(ImageTiles, NeedsTilingByDimensionAndSize)
{
    EXPECT_FALSE(needsTiling(rgbaImage(512, 512)));
    LoadedImage wide;
    wide.width = kMaxUntiledDim + 1;
    wide.height = 4;
    wide.rgba = std::vector<uint8_t>(16, 0);
    EXPECT_TRUE(needsTiling(wide));
    // 2-bit, 25856 wide: the packed texture is 6464 texels wide, but the height alone is enough.
    LoadedImage packed = indexedImage(64, 8, 2);
    packed.width = 25856;
    packed.height = 15112;
    EXPECT_TRUE(needsTiling(packed));
    // Previews and animations stand in for something else and are never tiled.
    wide.fullWidth = 100000;
    EXPECT_FALSE(needsTiling(wide));
}

TEST(ImageTiles, VisibleTilesAreClampedAndCentreFirst)
{
    const int w = 3 * T + 10, h = 2 * T;
    auto all = visibleTiles(w, h, 0, -50, -50, w + 50, h + 50);
    EXPECT_EQ(all.size(), 8u); // 4 x 2
    auto one = visibleTiles(w, h, 0, T + 1, 5, T + 2, 6);
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(one[0], (TileKey{0, 1, 0}));
    EXPECT_TRUE(visibleTiles(w, h, 0, w + 1, 0, w + 5, 5).empty());
    // The tile under the view centre comes first.
    auto ordered = visibleTiles(w, h, 0, T - 5, T - 5, T + 5, T + 5);
    ASSERT_EQ(ordered.size(), 4u);
    auto level1 = visibleTiles(w, h, 1, 0, 0, w, h);
    EXPECT_EQ(level1.size(), 2u); // 1541 x 1024 texels: 2 x 1
}

TEST(ImageTiles, PlacementClipsEdgeTiles)
{
    const int w = 2 * T + 100, h = T;
    const TilePlacement mid = tilePlacement(w, h, {0, 1, 0});
    EXPECT_DOUBLE_EQ(mid.x0, T);
    EXPECT_DOUBLE_EQ(mid.x1, 2 * T);
    EXPECT_FLOAT_EQ(mid.u1, 1.0f);
    const TilePlacement edge = tilePlacement(w, h, {0, 2, 0});
    EXPECT_DOUBLE_EQ(edge.x0, 2 * T);
    EXPECT_DOUBLE_EQ(edge.x1, w);
    EXPECT_NEAR(edge.u1, 100.0f / T, 1e-6);
    EXPECT_FLOAT_EQ(edge.v1, 1.0f);
    // At level 1 a tile spans 2T source pixels.
    const TilePlacement l1 = tilePlacement(w, h, {1, 1, 0});
    EXPECT_DOUBLE_EQ(l1.x0, 2.0 * T);
    EXPECT_DOUBLE_EQ(l1.x1, w);
}

TEST(ImageTiles, GatherRgbaLevelZeroCopiesAndPads)
{
    const LoadedImage image = rgbaImage(T + 5, 3);
    std::vector<uint8_t> tile(static_cast<size_t>(T) * T * 4, 0xAA);
    gatherTile(image, 0, {0, 1, 0}, tile.data());
    // Tile 1 holds image columns T..T+4 of rows 0..2; everything else is zero padding.
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 5; ++x)
        {
            const uint8_t* p = &tile[(static_cast<size_t>(y) * T + x) * 4];
            EXPECT_EQ(p[0], static_cast<uint8_t>(T + x));
            EXPECT_EQ(p[1], y);
        }
    EXPECT_EQ(tile[(static_cast<size_t>(0) * T + 5) * 4 + 3], 0);
    EXPECT_EQ(tile[(static_cast<size_t>(3) * T + 0) * 4 + 3], 0);
}

TEST(ImageTiles, GatherRgbaReducedAverages)
{
    LoadedImage image;
    image.width = 4;
    image.height = 2;
    image.rgba = std::vector<uint8_t>{0, 0, 0, 255, 100, 0, 0, 255, 200, 0, 0, 255, 200, 0, 0, 255,
                                      0, 0, 0, 255, 100, 0, 0, 255, 200, 0, 0, 255, 200, 0, 0, 255};
    std::vector<uint8_t> tile(static_cast<size_t>(T) * T * 4);
    gatherTile(image, 0, {1, 0, 0}, tile.data()); // 2x2 blocks -> 2 x 1 texels
    EXPECT_EQ(tile[0], 50);
    EXPECT_EQ(tile[4], 200);
}

TEST(ImageTiles, GatherIndicesUnpacksAndPicksNeverBlends)
{
    for (int bits : {1, 2, 4, 8})
    {
        const LoadedImage image = indexedImage(70, 9, bits);
        std::vector<uint8_t> tile(static_cast<size_t>(T) * T);
        gatherTile(image, 0, {0, 0, 0}, tile.data());
        for (int y = 0; y < 9; ++y)
            for (int x = 0; x < 70; ++x) ASSERT_EQ(tile[static_cast<size_t>(y) * T + x], (x + y) % (1 << bits)) << bits << " " << x << "," << y;
        EXPECT_EQ(tile[70], 0); // padding
        // Reduced: every texel is one of the source indices (a pick), taken from the block's middle.
        gatherTile(image, 0, {2, 0, 0}, tile.data()); // 4x4 blocks
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 18; ++i)
            {
                const int sx = std::min(i * 4 + 2, 69), sy = std::min(j * 4 + 2, 8);
                ASSERT_EQ(tile[static_cast<size_t>(j) * T + i], (sx + sy) % (1 << bits));
            }
    }
}

TEST(ImageTiles, GatherFloatSkipsNaN)
{
    LoadedImage image;
    image.width = 2;
    image.height = 1;
    image.sampleType = WIV_SAMPLE_FLOAT;
    const float v[2] = {4.0f, std::nanf("")};
    image.samples.assign(reinterpret_cast<const uint8_t*>(v), reinterpret_cast<const uint8_t*>(v) + sizeof v);
    std::vector<float> tile(static_cast<size_t>(T) * T);
    gatherTile(image, 0, {1, 0, 0}, reinterpret_cast<uint8_t*>(tile.data()));
    EXPECT_FLOAT_EQ(tile[0], 4.0f);
}
