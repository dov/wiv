// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#pragma once

// The GPU half of the tiled display of a huge image (see ImageTiles.h for the CPU half). The scene holds a fixed
// pool of tile quads, each with a small dynamic texture, plus slot 0 which permanently shows the whole image at
// the lowest resolution so the view is never empty while tiles stream in. Every frame update() looks at the
// view, gives each needed tile a slot, fills a few missing ones from the full-resolution data, and shows exactly
// the slots that are ready - so the GPU memory stays a constant few tens of MB however big the image is.

#include "ImagePluginHost.h"
#include "ImageTiles.h"

#include <vsg/all.h>

#include <vector>

namespace giv
{

class ImageTileManager : public vsg::Inherit<vsg::Object, ImageTileManager>
{
public:
    // Slots for tiles of the current view, besides the overview. A 4K screen needs about 24.
    static constexpr int kPoolSize = 32;
    // Tiles gathered per update(): bounds the CPU time added to one frame.
    static constexpr int kTilesPerUpdate = 3;
    // Frames a changed buffer stays dirty: vsg keeps one GPU copy per frame in flight and refreshes only the
    // one being recorded, so every copy has to see the change.
    static constexpr int kDirtyFrames = 4;

    // Keeps `image`'s (shared, immutable) pixel buffers for as long as it lives.
    ImageTileManager(const LoadedImage& image, int slice);

    // One tile quad of the scene: the SceneBuilder wraps each in its own descriptor set and draw. Index 0 is the
    // overview.
    struct Slot
    {
        vsg::ref_ptr<vsg::Data> texture;     // kTileSize^2, rewritten when the slot changes tile
        vsg::ref_ptr<vsg::vec2Array> positions; // world-space corners
        vsg::ref_ptr<vsg::vec2Array> uvs;
        TileKey key{-1, 0, 0};
        bool loaded = false;
        int dirtyFrames = 0;
        uint64_t lastUse = 0;
    };
    size_t slotCount() const { return slots_.size(); }
    Slot& slot(size_t i) { return slots_[i]; }

    // Child i of this switch draws slot i; set up by the SceneBuilder, which owns the graph.
    vsg::ref_ptr<vsg::Switch> visibility;

    // Shows the part of the image in the pixel rectangle [x0,x1] x [y0,y1] (y down) at `worldPerPixel` image
    // pixels per screen pixel. Returns true while it still has work (tiles to load, buffers to re-dirty), so the
    // caller keeps rendering frames.
    bool update(double x0, double y0, double x1, double y1, double worldPerPixel);

    const LoadedImage& image() const { return image_; }

private:
    void load(Slot& slot, const TileKey& key);

    LoadedImage image_;
    int slice_ = 0;
    int overviewLevel_ = 0;
    std::vector<Slot> slots_;
    uint64_t clock_ = 0;
};

} // namespace giv
