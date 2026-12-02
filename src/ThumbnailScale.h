#pragma once
//
// ThumbnailScale.h - fast area-average (box filter) downscaling of RGBA8 images, for thumbnails.
// Qt-free; safe to call from any thread.
//
#include <cstdint>

namespace giv
{

// Shrinks the w*h RGBA8 image `src` (row pitch `srcStride` bytes) to dw*dh (both <= the source's)
// with exact area weighting, written tightly packed into `dst` (dw*dh*4 bytes). Channels are
// averaged independently, so pass premultiplied pixels when the alpha is not opaque.
// The inner loops are compiled for AVX-512, AVX2 and baseline x86-64 where the compiler supports
// function multiversioning, and the best one for the running CPU is picked at load time.
void boxDownscaleRGBA8(const std::uint8_t* src, int w, int h, std::ptrdiff_t srcStride, std::uint8_t* dst, int dw, int dh);

} // namespace giv
