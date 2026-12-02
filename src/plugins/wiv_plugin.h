// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#pragma once
//
// wiv_plugin.h - the C ABI every wiv image-format plugin (.so) must
// export. Mirrors giv's own plugin ABI (~/hd/github/giv/src/givplugin.h,
// givplugin.cc - the real, load-bearing symbol names there are
// giv_plugin_supports_file / giv_plugin_load_file). Every plugin normalizes
// an 8-bit RGBA preview at load time (used directly for color images, and
// as the fallback for formats with no raw-sample path below). Formats that
// carry real single-channel dynamic range (grayscale PGM/TIFF/16-bit PNG)
// additionally populate an optional raw sample buffer, which is what the
// Contrast/Color Table tools operate on (see DisplayImage.h) - RGBA8 alone
// would quantize away the dynamic range those tools are stretching.
//
#include <stdbool.h>

#ifdef _WIN32
#define WIV_PLUGIN_API __declspec(dllexport)
#else
#define WIV_PLUGIN_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
// Version of this ABI: the layout of WivPluginImage and the semantics of the entry points below. Every plugin
// exports it (wiv_plugin_abi_version(), compiled in from wiv_plugin_common.cpp), and the host refuses a plugin
// whose version differs - or that doesn't export it at all, as all builds before version 2 - instead of
// running it against a struct it was not compiled for (it would be read past the end of its allocation).
// Bump it whenever WivPluginImage or an entry point changes incompatibly.
//   1  (implicit: no wiv_plugin_abi_version export) the original 40-byte WivPluginImage
//   2  WivPluginImage gained `palette` and `indexBits` (indexed-colour images)
#define WIV_PLUGIN_ABI_VERSION 2

extern "C"
{
#endif

    typedef enum WivSampleType
    {
        WIV_SAMPLE_NONE = 0, // no raw sample data; rgba is the only representation
        WIV_SAMPLE_U8,
        WIV_SAMPLE_U16,
        WIV_SAMPLE_FLOAT
    } WivSampleType;

    typedef struct WivPluginImage
    {
        int width;
        int height;
        unsigned char* rgba; // width*height*4 bytes, top-to-bottom row order.
                             // MAY be NULL, but only when sampleType != WIV_SAMPLE_NONE: a
                             // raw-sample image too large for its preview to be worth the
                             // memory and time is displayed from `samples` alone.

        // EXIF/TIFF Orientation tag value (1-8, see the Exif spec's table),
        // or 1 ("normal", no transform) if the plugin doesn't parse one.
        // The host applies the corresponding rotation/flip centrally
        // (ImagePluginHost::load()) so every plugin shares one
        // implementation instead of duplicating it; a plugin that already
        // hands back upright pixels (e.g. tiff_plugin.cpp's
        // TIFFReadRGBAImageOriented) should just leave this at 1.
        int orientation;

        // Optional raw single-channel sample buffer: width*height*depth
        // samples, row-major, top-to-bottom, slice-major (slice 0's
        // width*height samples, then slice 1's, ...), each sampleType wide
        // (1/2/4 bytes). WIV_SAMPLE_NONE/NULL for plugins/formats with no
        // meaningful dynamic range beyond the RGBA8 preview (e.g. color
        // JPEG/WebP).
        WivSampleType sampleType;
        void* samples;

        // Number of 2D slices stacked in `samples` (1 for an ordinary 2D
        // image). >1 for formats that carry a depth axis (npy 3D arrays,
        // FITS NAXIS=3, multi-frame DICOM) - see giv's Up/Down slice-cycling
        // (giv-win.cc's current_slice). `rgba` is always just a single
        // width*height*4 preview (slice 0) - the host regenerates the
        // per-slice display buffer from `samples` (see DisplayImage.h).
        int depth;

        // Optional palette that turns `samples` into an indexed-colour image:
        // NULL, or exactly 256*3 RGB bytes (unused entries black), freed with the
        // image. Only meaningful with sampleType == WIV_SAMPLE_U8, whose samples
        // are then palette indices (not intensities). `rgba` should be NULL: the
        // host shows such an image from the indices alone - a palette lookup on the
        // GPU - and never expands it to RGBA unless something needs the pixels.
        unsigned char* palette;

        // Bits per palette index in `samples`: 8 (one index per byte, the default - allocImage() sets it),
        // or 1/2/4 for a packed image, as PNG stores it: most significant bits first, every row padded to a
        // whole byte, so a row is (width*indexBits+7)/8 bytes. Only with a palette; packed images have depth 1.
        int indexBits;
    } WivPluginImage;

    // The WIV_PLUGIN_ABI_VERSION this plugin was built against.
    WIV_PLUGIN_API int wiv_plugin_abi_version(void);

    // Does this plugin recognize `filename` (by extension)? Called by the
    // host for every loaded plugin, in sorted-filename order, until one
    // returns true (first-match-wins).
    WIV_PLUGIN_API bool wiv_plugin_supports_file(const char* filename);

    // OPTIONAL. Does the *content* of `filename` look like a format this
    // plugin handles, regardless of its name? Does file I/O, so the host only
    // calls it for a file the user named explicitly (command line, drop, File
    // > Open) whose suffix no plugin claims - never from a directory scan.
    // Plugins that don't export it are simply never sniffed.
    WIV_PLUGIN_API bool wiv_plugin_sniff_file(const char* filename);

    // Load `filename` into a freshly heap-allocated WivPluginImage. On
    // failure returns NULL and, if error_msg is non-NULL, sets *error_msg
    // to a freshly heap-allocated message (free with wiv_plugin_free_error).
    WIV_PLUGIN_API WivPluginImage* wiv_plugin_load_image(const char* filename, char** error_msg);

    // OPTIONAL, for formats that hold several pages in one file (multi-page
    // TIFF). A plugin exports both or neither. wiv_plugin_page_count returns
    // the number of pages (>= 1, or 0 if the file can't be read);
    // wiv_plugin_load_page loads page `page` (0-based) like
    // wiv_plugin_load_image does, which is equivalent to page 0. Plugins
    // that don't export them are treated as having a single page.
    WIV_PLUGIN_API int wiv_plugin_page_count(const char* filename);
    WIV_PLUGIN_API WivPluginImage* wiv_plugin_load_page(const char* filename, int page, char** error_msg);

    // OPTIONAL, diagnostics only: a one-line breakdown of where the calling
    // thread's most recent load spent its time (the host logs it as-is), or
    // NULL. The string stays valid until that thread's next load.
    WIV_PLUGIN_API const char* wiv_plugin_last_timing(void);

    // OPTIONAL, for plugins whose decode can take long enough that the host
    // wants to abandon it (background prefetch of a neighbour the user has
    // already navigated away from). Like wiv_plugin_load_page (`page` is 0
    // for single-page formats), but the plugin polls `*cancel` at convenient
    // points - e.g. every few scanlines - and, as soon as it reads non-zero,
    // frees whatever it allocated and returns NULL. The host sets the flag
    // from another thread and never clears it while the call is running, so
    // a plain (volatile) read suffices. On cancellation the error message
    // may be left NULL; the host ignores it. A plugin that doesn't export
    // this is simply run to completion (its result is discarded if the flag
    // was set meanwhile), so exporting it is purely an optimization.
    WIV_PLUGIN_API WivPluginImage* wiv_plugin_load_page_cancellable(const char* filename, int page,
                                                                       const volatile int* cancel, char** error_msg);

    // OPTIONAL. A fast, reduced-resolution decode used to put *something* on
    // screen while the full decode runs in the background (JPEG: libjpeg's
    // 1/2, 1/4 or 1/8 DCT scaling, several times faster than a full decode).
    // The plugin picks the largest reduction whose longer side is still
    // >= min_long_side, returns that image (same ownership/`orientation`
    // rules as wiv_plugin_load_image) and stores the full-resolution
    // dimensions - before orientation is applied - in *full_width/*full_height.
    // Returns NULL, leaving error_msg NULL, if no worthwhile reduction exists
    // (the image is small, or the format can't decode cheaply at reduced
    // size); the host then just does the full load.
    WIV_PLUGIN_API WivPluginImage* wiv_plugin_load_preview(const char* filename, int min_long_side, int* full_width,
                                                              int* full_height, char** error_msg);

    // OPTIONAL, for formats that can hold an animation (GIF, APNG, animated
    // WebP, AVIF sequences). A plugin exports all three or none. This is
    // orthogonal to the loads above: the host calls anim_open for any file
    // the plugin claims (and for misnamed ones, so the decision is made on
    // content), independently of which plugin did the still decode, which
    // keeps showing frame 0.
    //
    // anim_open returns an opaque decoder handle positioned at the first
    // frame, or NULL if the file is not an animation (a still GIF/PNG/...,
    // fewer than two frames) or cannot be read; it fills *info. anim_next
    // writes the next fully composited frame - width*height*4 RGBA bytes,
    // top-to-bottom, over the whole canvas - to `rgba` and its display time
    // to *delay_ms, and returns false once the frames are exhausted (it is
    // never asked for more than one pass: the host re-opens to loop).
    typedef struct WivAnimInfo
    {
        int width;
        int height;
        int frame_count; // 0 if not known up front
        int loop_count;  // number of plays; 0 = forever
    } WivAnimInfo;

    WIV_PLUGIN_API void* wiv_plugin_anim_open(const char* filename, WivAnimInfo* info);
    WIV_PLUGIN_API bool wiv_plugin_anim_next(void* decoder, unsigned char* rgba, int* delay_ms);
    WIV_PLUGIN_API void wiv_plugin_anim_close(void* decoder);

    // OPTIONAL, for formats with rich metadata (DICOM tags, NIfTI header, FITS cards, HDF5/netCDF
    // attributes, ...). A plugin exports both or neither. wiv_plugin_metadata returns a malloc'd,
    // NUL-terminated UTF-8 text with one entry per line, `section<TAB>key<TAB>value<LF>`, in display
    // order; tabs and line breaks inside a field are replaced by spaces (see
    // wiv_plugin::MetadataBuilder). `page` is the same page index as wiv_plugin_load_page (the
    // dataset/variable shown, for formats where pages are datasets). NULL if nothing is known or the
    // file cannot be read. The text must be released with wiv_plugin_free_metadata (the plugin's
    // allocator, as for images). May be called from the GUI thread while another thread decodes.
    WIV_PLUGIN_API char* wiv_plugin_metadata(const char* filename, int page);
    WIV_PLUGIN_API void wiv_plugin_free_metadata(char* text);

    // Frees an image returned by wiv_plugin_load_image.
    WIV_PLUGIN_API void wiv_plugin_free_image(WivPluginImage* img);

    // Frees an error message set by wiv_plugin_load_image.
    WIV_PLUGIN_API void wiv_plugin_free_error(char* error_msg);

#ifdef __cplusplus
}
#endif
