// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "ImageTileManager.h"

#include <algorithm>

namespace giv
{

namespace
{
vsg::ref_ptr<vsg::Data> makeTileTexture(TileFormat format)
{
    const uint32_t n = kTileSize;
    vsg::Data::Properties properties;
    properties.dataVariance = vsg::DYNAMIC_DATA;
    switch (format)
    {
        case TileFormat::Rgba8:
            properties.format = VK_FORMAT_R8G8B8A8_UNORM;
            return vsg::ubvec4Array2D::create(n, n, properties);
        case TileFormat::U16:
            properties.format = VK_FORMAT_R16_UNORM;
            return vsg::ushortArray2D::create(n, n, properties);
        case TileFormat::F32:
            properties.format = VK_FORMAT_R32_SFLOAT;
            return vsg::floatArray2D::create(n, n, properties);
        default:
            properties.format = VK_FORMAT_R8_UNORM;
            return vsg::ubyteArray2D::create(n, n, properties);
    }
}

vsg::ref_ptr<vsg::vec2Array> makeDynamicQuad()
{
    auto array = vsg::vec2Array::create(4);
    array->properties.dataVariance = vsg::DYNAMIC_DATA;
    return array;
}
} // namespace

ImageTileManager::ImageTileManager(const LoadedImage& image, int slice) : image_(image), slice_(slice)
{
    overviewLevel_ = overviewLevel(image_.width, image_.height);
    const TileFormat format = tileFormat(image_);
    slots_.resize(static_cast<size_t>(kPoolSize) + 1);
    for (Slot& s : slots_)
    {
        s.texture = makeTileTexture(format);
        s.positions = makeDynamicQuad();
        s.uvs = makeDynamicQuad();
    }
    // The overview never changes; it is ready for the first frame.
    load(slots_[0], TileKey{overviewLevel_, 0, 0});
}

void ImageTileManager::load(Slot& slot, const TileKey& key)
{
    gatherTile(image_, slice_, key, static_cast<uint8_t*>(slot.texture->dataPointer()));
    const TilePlacement p = tilePlacement(image_.width, image_.height, key);
    // Image pixels (y down) to world (y up); the same corner order as the untiled image quad.
    slot.positions->set(0, vsg::vec2(static_cast<float>(p.x0), static_cast<float>(-p.y0)));
    slot.positions->set(1, vsg::vec2(static_cast<float>(p.x1), static_cast<float>(-p.y0)));
    slot.positions->set(2, vsg::vec2(static_cast<float>(p.x1), static_cast<float>(-p.y1)));
    slot.positions->set(3, vsg::vec2(static_cast<float>(p.x0), static_cast<float>(-p.y1)));
    slot.uvs->set(0, vsg::vec2(0.0f, 0.0f));
    slot.uvs->set(1, vsg::vec2(p.u1, 0.0f));
    slot.uvs->set(2, vsg::vec2(p.u1, p.v1));
    slot.uvs->set(3, vsg::vec2(0.0f, p.v1));
    slot.key = key;
    slot.loaded = true;
    slot.dirtyFrames = kDirtyFrames;
}

bool ImageTileManager::update(double x0, double y0, double x1, double y1, double worldPerPixel)
{
    ++clock_;
    const int poolFirst = 1; // slot 0 is the overview

    // The finest level that still fits the pool; at the overview's level the overview alone is the picture.
    int level = std::min(tileLevelFor(worldPerPixel), overviewLevel_);
    std::vector<TileKey> needed;
    while (level < overviewLevel_)
    {
        needed = visibleTiles(image_.width, image_.height, level, x0, y0, x1, y1);
        if (needed.size() <= static_cast<size_t>(kPoolSize)) break;
        ++level;
    }
    if (level >= overviewLevel_) needed.clear();

    // Slots already holding a needed tile are kept; the rest of the needed ones queue for a free slot.
    std::vector<char> wanted(slots_.size(), 0);
    std::vector<TileKey> missing;
    for (const TileKey& key : needed)
    {
        bool found = false;
        for (size_t i = poolFirst; i < slots_.size() && !found; ++i)
            if (slots_[i].loaded && slots_[i].key == key)
            {
                wanted[i] = 1;
                slots_[i].lastUse = clock_;
                found = true;
            }
        if (!found) missing.push_back(key);
    }

    int loadedNow = 0;
    size_t pending = 0;
    for (const TileKey& key : missing)
    {
        if (loadedNow >= kTilesPerUpdate)
        {
            ++pending;
            continue;
        }
        // Free slot: never used, else the least recently needed one that this view doesn't want.
        Slot* victim = nullptr;
        size_t victimIndex = 0;
        for (size_t i = poolFirst; i < slots_.size(); ++i)
        {
            if (wanted[i]) continue;
            if (!victim || (!slots_[i].loaded && victim->loaded) || (slots_[i].loaded == victim->loaded && slots_[i].lastUse < victim->lastUse))
            {
                victim = &slots_[i];
                victimIndex = i;
            }
        }
        if (!victim) // cannot happen (needed fits the pool), but never loop on it
        {
            ++pending;
            continue;
        }
        load(*victim, key);
        victim->lastUse = clock_;
        wanted[victimIndex] = 1;
        ++loadedNow;
    }

    bool busy = pending > 0;
    for (size_t i = 0; i < slots_.size(); ++i)
    {
        Slot& s = slots_[i];
        if (s.dirtyFrames > 0)
        {
            s.texture->dirty();
            s.positions->dirty();
            s.uvs->dirty();
            --s.dirtyFrames;
            busy = busy || s.dirtyFrames > 0;
        }
        if (visibility && i < visibility->children.size())
            visibility->children[i].mask = (i == 0 || wanted[i]) ? vsg::MASK_ALL : vsg::MASK_OFF;
    }
    return busy;
}

} // namespace giv
