// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#include "ImagePluginHost.h"

#include "plugins/wiv_plugin.h"
#include "plugins/wiv_plugin_common.h"
#include "AppPaths.h"
#include "IccProfile.h"

#include <spdlog/spdlog.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define dlopen(p, f) static_cast<void*>(LoadLibraryExA(p, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
#define dlsym(h, s) reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(h), s))
#define dlclose(h) FreeLibrary(static_cast<HMODULE>(h))
#define dlerror() ("LoadLibrary failed, error " + std::to_string(GetLastError())).c_str()
#define RTLD_NOW 0
#define RTLD_LOCAL 0
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include "PathUtils.h"
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace giv
{

namespace
{
#ifdef _WIN32
constexpr const char* kPluginExt = ".dll";
// Dependency DLLs (tiff.dll, ...) are copied next to the plugins; only load ours.
bool isPluginName(const std::string& stem) { return stem.rfind("wiv_", 0) == 0; }
#else
constexpr const char* kPluginExt = ".so";
bool isPluginName(const std::string&) { return true; }
#endif


namespace fs = std::filesystem;

using SupportsFileFn = bool (*)(const char*);
using SniffFileFn = bool (*)(const char*);
using LoadImageFn = WivPluginImage* (*)(const char*, char**);
using PageCountFn = int (*)(const char*);
using LastTimingFn = const char* (*)();
using LoadPageFn = WivPluginImage* (*)(const char*, int, char**);
using LoadPreviewFn = WivPluginImage* (*)(const char*, int, int*, int*, char**);
using LoadCancellableFn = WivPluginImage* (*)(const char*, int, const volatile int*, char**);
using AnimOpenFn = void* (*)(const char*, WivAnimInfo*);
using AnimNextFn = bool (*)(void*, unsigned char*, int*);
using AnimCloseFn = void (*)(void*);
using FreeImageFn = void (*)(WivPluginImage*);
using FreeErrorFn = void (*)(char*);
using MetadataFn = char* (*)(const char*, int);
using FreeMetadataFn = void (*)(char*);

struct Plugin
{
    std::string path;
    std::string format; // short name of the file format: the library's name ("dicom", "tiff", ...)
    void* handle = nullptr;
    SupportsFileFn supportsFile = nullptr;
    SniffFileFn sniffFile = nullptr; // optional
    LoadImageFn loadImage = nullptr;
    PageCountFn pageCount = nullptr; // optional, with loadPage
    LastTimingFn lastTiming = nullptr; // optional, diagnostics
    LoadPageFn loadPage = nullptr;
    LoadCancellableFn loadCancellable = nullptr; // optional
    LoadPreviewFn loadPreview = nullptr;         // optional
    AnimOpenFn animOpen = nullptr;               // optional, all three or none
    AnimNextFn animNext = nullptr;
    AnimCloseFn animClose = nullptr;
    FreeImageFn freeImage = nullptr;
    FreeErrorFn freeError = nullptr;
    MetadataFn metadata = nullptr; // optional, with freeMetadata
    FreeMetadataFn freeMetadata = nullptr;
};

// Reorders a row-major, top-to-bottom buffer of `elemSize`-byte elements
// (w*h elements total) per the rotation/flip implied by an EXIF/TIFF
// Orientation tag (1-8; see the Exif spec's table). Shared by both the
// RGBA8 preview (elemSize=4) and the optional raw sample buffer
// (elemSize=1/2/4, see WivSampleType) so every plugin can hand back raw
// sensor-order pixels plus an orientation value instead of each
// reimplementing this. Returns the buffer unchanged (by value-move) if
// `orientation` is 1 ("normal") or out of range.
std::vector<uint8_t> reorderBuffer(const PixelBuffer& in, int w, int h, size_t elemSize,
                                    int orientation)
{
    if (orientation <= 1 || orientation > 8 || in.empty())
        return std::vector<uint8_t>(in.data(), in.data() + in.size());

    const bool swapDims = orientation >= 5;
    const int newW = swapDims ? h : w;
    const int newH = swapDims ? w : h;

    std::vector<uint8_t> out(static_cast<size_t>(newW) * newH * elemSize);
    auto srcElem = [&](int x, int y) { return &in[(static_cast<size_t>(y) * w + x) * elemSize]; };

    for (int y = 0; y < newH; ++y)
    {
        for (int x = 0; x < newW; ++x)
        {
            int sx, sy;
            switch (orientation)
            {
                case 2: sx = w - 1 - x; sy = y; break;                 // mirror horizontal
                case 3: sx = w - 1 - x; sy = h - 1 - y; break;         // rotate 180
                case 4: sx = x; sy = h - 1 - y; break;                 // mirror vertical
                case 5: sx = y; sy = x; break;                        // transpose
                case 6: sx = y; sy = h - 1 - x; break;                 // rotate 90 CW
                case 7: sx = w - 1 - y; sy = h - 1 - x; break;         // transverse
                default: sx = w - 1 - y; sy = x; break;                // 8: rotate 270 CW
            }
            std::memcpy(&out[(static_cast<size_t>(y) * newW + x) * elemSize], srcElem(sx, sy), elemSize);
        }
    }

    return out;
}

void applyOrientation(LoadedImage& image, int orientation)
{
    if (orientation <= 1 || orientation > 8)
        return;

    // Multi-slice volumes (npy/FITS/DICOM stacks) have no EXIF/TIFF
    // orientation concept - none of those plugins set anything but 1, so
    // this is just a safety net against reorderBuffer() misinterpreting a
    // multi-slice sample buffer as a single width*height*elemSize one.
    if (image.depth > 1)
        return;
    // Packed indices (1/2/4 bits) can't be shuffled as whole bytes; no plugin hands those an orientation.
    if (image.isIndexed() && image.indexBits < 8)
        return;

    const int w = image.width;
    const int h = image.height;
    if (!image.samples.empty())
        image.samples = reorderBuffer(image.samples, w, h, wiv_plugin::sampleTypeSize(image.sampleType), orientation);
    if (!image.rgba.empty())
        image.rgba = reorderBuffer(image.rgba, w, h, 4, orientation);

    const bool swapDims = orientation >= 5;
    if (swapDims)
        std::swap(image.width, image.height);
}

// Full linear scan (over every slice) for the image's native-value min/max -
// mirrors giv's giv_image_get_min_max() (no shortcuts/caching there either),
// split over the cores: a big image is a few hundred million samples.
void computeSampleMinMax(LoadedImage& image)
{
    if (image.samples.empty())
        return;
    if (image.isIndexed()) // indices, not intensities: the whole 0..255 index range is the window, no scan needed
    {
        image.sampleMin = 0.0f;
        image.sampleMax = 255.0f;
        return;
    }

    const size_t count = static_cast<size_t>(image.width) * image.height * image.depth;
    const size_t threads = count < (size_t(1) << 20) ? 1 : std::min<size_t>(16, std::max(1u, std::thread::hardware_concurrency()));
    struct Range
    {
        double lo = std::numeric_limits<double>::max();
        double hi = std::numeric_limits<double>::lowest();
    };
    std::vector<Range> parts(threads);

    // NaNs compare false both ways, so they are skipped, as std::min/max did.
    const auto scan = [&](auto* p, size_t t) {
        const size_t b = count * t / threads, e = count * (t + 1) / threads;
        double lo = parts[t].lo, hi = parts[t].hi;
        for (size_t i = b; i < e; ++i)
        {
            const double v = static_cast<double>(p[i]);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        parts[t] = {lo, hi};
    };
    const auto run = [&](size_t t) {
        switch (image.sampleType)
        {
            case WIV_SAMPLE_U8: scan(image.samples.data(), t); break;
            case WIV_SAMPLE_U16: scan(reinterpret_cast<const uint16_t*>(image.samples.data()), t); break;
            case WIV_SAMPLE_FLOAT: scan(reinterpret_cast<const float*>(image.samples.data()), t); break;
            default: break;
        }
    };
    std::vector<std::thread> pool;
    for (size_t t = 1; t < threads; ++t)
        pool.emplace_back(run, t);
    run(0);
    for (auto& th : pool)
        th.join();

    Range all;
    for (const Range& r : parts)
    {
        all.lo = std::min(all.lo, r.lo);
        all.hi = std::max(all.hi, r.hi);
    }
    image.sampleMin = static_cast<float>(all.lo);
    image.sampleMax = static_cast<float>(all.hi);
}

// "dicom" from ".../dicom.so", "wiv_dicom.dll" or a debug build's "dicomd.so".
std::string formatNameOf(const std::string& libraryPath)
{
    std::string name = giv::pathToUtf8(fs::path(libraryPath).stem());
    if (name.rfind("wiv_", 0) == 0)
        name.erase(0, 5);
#ifndef NDEBUG
    if (name.size() > 1 && name.back() == 'd') // debug postfix
        name.pop_back();
#endif
    return name;
}

// The format each file was last recognised as, remembered from loads (which
// run on prefetch threads too) so that asking later costs no file access.
std::mutex& formatCacheMutex()
{
    static std::mutex m;
    return m;
}
std::unordered_map<std::string, std::string>& formatCache()
{
    static std::unordered_map<std::string, std::string> cache;
    return cache;
}
void rememberFormat(const std::string& filename, const std::string& format)
{
    std::lock_guard<std::mutex> lock(formatCacheMutex());
    formatCache()[filename] = format;
}

std::vector<Plugin> scanPlugins()
{
    std::vector<Plugin> plugins;

    const char* dirOverride = std::getenv("WIV_PLUGIN_DIR");
    std::string dir = dirOverride ? std::string(dirOverride) : resourceDir("plugins", "lib/wiv/plugins", WIV_PLUGIN_DIR);

    std::error_code ec;
    if (!fs::is_directory(dir, ec))
    {
        spdlog::error("Plugin directory not found: {}", dir);
        return plugins;
    }

    std::vector<std::string> candidates;
    for (const auto& entry : fs::directory_iterator(dir, ec))
    {
        if (entry.path().extension() == kPluginExt && isPluginName(giv::pathToUtf8(entry.path().stem())))
            candidates.push_back(giv::pathToUtf8(entry.path()));
    }
    std::sort(candidates.begin(), candidates.end());

#ifdef _WIN32
    // Plugins live in lib/wiv/plugins but their dependency DLLs (cfitsio,
    // libtiff, ...) sit next to wiv.exe in bin/; LOAD_WITH_ALTERED_SEARCH_PATH
    // only searches the plugin's own directory, so add the exe directory.
    {
        wchar_t exePath[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
        {
            const fs::path exeDir = fs::path(exePath).parent_path();
            SetDllDirectoryW(exeDir.c_str());
        }
    }
#endif

    for (const auto& path : candidates)
    {
        void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle)
        {
            spdlog::error("Failed to load plugin {}: {}", path, dlerror());
            continue;
        }

        // A plugin built against another WivPluginImage layout must not run: the host would read fields it
        // never wrote. Builds from before the version existed lack the symbol altogether.
        using AbiVersionFn = int (*)();
        const auto abiVersion = reinterpret_cast<AbiVersionFn>(dlsym(handle, "wiv_plugin_abi_version"));
        if (!abiVersion || abiVersion() != WIV_PLUGIN_ABI_VERSION)
        {
            spdlog::error("Plugin {} was built for plugin ABI {} but this wiv uses ABI {}: skipping it (rebuild or reinstall it)", path,
                          abiVersion ? std::to_string(abiVersion()) : std::string("1 or older"), WIV_PLUGIN_ABI_VERSION);
            dlclose(handle);
            continue;
        }

        Plugin plugin;
        plugin.path = path;
        plugin.format = formatNameOf(path);
        plugin.handle = handle;
        plugin.supportsFile = reinterpret_cast<SupportsFileFn>(dlsym(handle, "wiv_plugin_supports_file"));
        plugin.sniffFile = reinterpret_cast<SniffFileFn>(dlsym(handle, "wiv_plugin_sniff_file"));
        plugin.loadImage = reinterpret_cast<LoadImageFn>(dlsym(handle, "wiv_plugin_load_image"));
        plugin.pageCount = reinterpret_cast<PageCountFn>(dlsym(handle, "wiv_plugin_page_count"));
        plugin.lastTiming = reinterpret_cast<LastTimingFn>(dlsym(handle, "wiv_plugin_last_timing"));
        plugin.loadPage = reinterpret_cast<LoadPageFn>(dlsym(handle, "wiv_plugin_load_page"));
        if (!plugin.pageCount || !plugin.loadPage) plugin.pageCount = nullptr, plugin.loadPage = nullptr;
        plugin.loadCancellable = reinterpret_cast<LoadCancellableFn>(dlsym(handle, "wiv_plugin_load_page_cancellable"));
        plugin.loadPreview = reinterpret_cast<LoadPreviewFn>(dlsym(handle, "wiv_plugin_load_preview"));
        plugin.animOpen = reinterpret_cast<AnimOpenFn>(dlsym(handle, "wiv_plugin_anim_open"));
        plugin.animNext = reinterpret_cast<AnimNextFn>(dlsym(handle, "wiv_plugin_anim_next"));
        plugin.animClose = reinterpret_cast<AnimCloseFn>(dlsym(handle, "wiv_plugin_anim_close"));
        if (!plugin.animOpen || !plugin.animNext || !plugin.animClose)
            plugin.animOpen = nullptr, plugin.animNext = nullptr, plugin.animClose = nullptr;
        plugin.freeImage = reinterpret_cast<FreeImageFn>(dlsym(handle, "wiv_plugin_free_image"));
        plugin.freeError = reinterpret_cast<FreeErrorFn>(dlsym(handle, "wiv_plugin_free_error"));
        plugin.metadata = reinterpret_cast<MetadataFn>(dlsym(handle, "wiv_plugin_metadata"));
        plugin.freeMetadata = reinterpret_cast<FreeMetadataFn>(dlsym(handle, "wiv_plugin_free_metadata"));
        if (!plugin.metadata || !plugin.freeMetadata) plugin.metadata = nullptr, plugin.freeMetadata = nullptr;

        if (!plugin.supportsFile || !plugin.loadImage || !plugin.freeImage || !plugin.freeError)
        {
            spdlog::error("Plugin {} is missing required symbols, skipping", path);
            dlclose(handle);
            continue;
        }

        spdlog::info("Loaded image plugin: {}", path);
        plugins.push_back(plugin);
    }

    return plugins;
}

// The scan runs once, inside a function-local static's initializer, so the
// main thread and the prefetch workers can race to the first call: C++
// guarantees the losers block until the plugin list is complete, instead of
// seeing it half-built (or empty) and reporting "unsupported file format".
std::vector<Plugin>& loadedPlugins()
{
    static std::vector<Plugin> plugins = scanPlugins();
    return plugins;
}

} // namespace

namespace
{
std::atomic<bool> g_applyIcc{true};

// Converts a colour image from its embedded ICC profile to sRGB. Single-channel sample data is
// left alone (the contrast tools work on the raw values).
void applyIccToRgba(LoadedImage& image, const std::string& filename)
{
    if (!g_applyIcc.load() || !iccConversionAvailable() || image.sampleType != WIV_SAMPLE_NONE || image.rgba.empty()) return;
    const std::vector<uint8_t> profile = readIccProfile(filename);
    if (profile.empty() || !iccConversionNeeded(profile)) return;
    std::vector<uint8_t> pixels(image.rgba.data(), image.rgba.data() + image.rgba.size());
    if (convertRgba8ToSrgb(profile, pixels.data(), pixels.size() / 4))
    {
        image.rgba = std::move(pixels);
        spdlog::info("Converted {} from ICC profile \"{}\" to sRGB", filename, iccDescription(profile));
    }
}
} // namespace

void ImagePluginHost::setApplyIccProfile(bool on) { g_applyIcc.store(on); }
bool ImagePluginHost::applyIccProfile() { return g_applyIcc.load(); }

std::optional<LoadedImage> ImagePluginHost::load(const std::string& filename, int page, const volatile int* cancel)
{
    using Clock = std::chrono::steady_clock;
    const auto msSince = [](Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); };
    const auto t0 = Clock::now();
    const auto cancelled = [cancel]() { return cancel && *cancel != 0; };
    // Sniffing opens the file, so only fall back to it once no plugin
    // claims the name; a suffix match is still preferred.
    const bool claimedBySuffix = isSupported(filename);
    for (const Plugin& plugin : loadedPlugins())
    {
        if (claimedBySuffix ? !plugin.supportsFile(filename.c_str())
                            : !(plugin.sniffFile && plugin.sniffFile(filename.c_str())))
            continue;

        char* errorMsg = nullptr;
        const int pageCount = plugin.pageCount ? std::max(1, plugin.pageCount(filename.c_str())) : 1;
        const double msPageCount = msSince(t0);
        if (cancelled())
            return std::nullopt;
        const int wantedPage = (plugin.loadPage && page > 0 && page < pageCount) ? page : 0;
        const auto tPlugin = Clock::now();
        WivPluginImage* img = plugin.loadCancellable ? plugin.loadCancellable(filename.c_str(), wantedPage, cancel, &errorMsg)
                               : wantedPage > 0      ? plugin.loadPage(filename.c_str(), wantedPage, &errorMsg)
                                                     : plugin.loadImage(filename.c_str(), &errorMsg);
        if (img && cancelled())
        {
            plugin.freeImage(img);
            img = nullptr;
        }
        if (!img)
        {
            if (cancelled())
            {
                if (errorMsg)
                    plugin.freeError(errorMsg);
                return std::nullopt;
            }
            spdlog::error("{} ({})", errorMsg ? errorMsg : "failed to load image", filename);
            if (errorMsg)
                plugin.freeError(errorMsg);
            return std::nullopt;
        }

        const double msPlugin = msSince(tPlugin);
        const std::string pluginTiming = plugin.lastTiming && plugin.lastTiming() ? plugin.lastTiming() : "";
        const auto tCopy = Clock::now();
        LoadedImage result;
        result.width = img->width;
        result.height = img->height;
        result.sampleType = img->sampleType;
        result.depth = std::max(1, img->depth);
        result.pageCount = pageCount;
        // The plugin's buffers are taken over as they are (no multi-GB copy);
        // the plugin's own free runs when the last of them is released.
        const std::shared_ptr<WivPluginImage> owner(img, [freeImage = plugin.freeImage](WivPluginImage* p) { freeImage(p); });
        // A raw-sample image may come without its RGBA8 preview (rgba == NULL): it is displayed from the samples.
        if (img->rgba)
            result.rgba.adopt(std::shared_ptr<const void>(owner, img->rgba), img->rgba,
                              static_cast<size_t>(img->width) * img->height * 4);
        if (img->sampleType != WIV_SAMPLE_NONE && img->samples)
        {
            // A packed indexed image is smaller than one byte per pixel: size it by its padded rows, or every
            // reader would run past the end of the plugin's buffer.
            const bool packed = img->palette && img->sampleType == WIV_SAMPLE_U8 && img->indexBits >= 1 && img->indexBits < 8;
            if (packed) result.depth = 1;
            const size_t bytes = packed ? indexRowBytes(img->width, img->indexBits) * img->height
                                        : static_cast<size_t>(img->width) * img->height * result.depth *
                                              wiv_plugin::sampleTypeSize(img->sampleType);
            result.samples.adopt(std::shared_ptr<const void>(owner, img->samples), static_cast<const uint8_t*>(img->samples), bytes);
            if (img->palette && img->sampleType == WIV_SAMPLE_U8)
            {
                result.palette.assign(img->palette, img->palette + 256 * 3);
                result.indexBits = packed ? img->indexBits : 8;
            }
        }
        const double msCopy = msSince(tCopy);
        rememberFormat(filename, plugin.format);
        const int orientation = img->orientation;
        const auto tOrient = Clock::now();
        applyOrientation(result, orientation);
        applyIccToRgba(result, filename);
        const double msOrient = msSince(tOrient);
        const auto tMinMax = Clock::now();
        computeSampleMinMax(result);
        spdlog::info("[perf] ImagePluginHost::load {} {}x{}: total {:.1f} ms = page count {:.1f}, plugin {:.1f}, adopt buffers {:.1f}, "
                     "orientation {:.1f}, min/max {:.1f}{}{}",
                     plugin.format, result.width, result.height, msSince(t0), msPageCount, msPlugin, msCopy, msOrient,
                     msSince(tMinMax), pluginTiming.empty() ? "" : "; plugin: ", pluginTiming);
        return result;
    }

    spdlog::error("No plugin supports image file {}", filename);
    return std::nullopt;
}

bool ImagePluginHost::mayBeAnimated(const std::string& filename)
{
    for (const Plugin& plugin : loadedPlugins())
        if (plugin.animOpen && plugin.supportsFile(filename.c_str()))
            return true;
    return false;
}

std::shared_ptr<const Animation> ImagePluginHost::loadAnimation(const std::string& filename, size_t maxBytes,
                                                                const volatile int* cancel)
{
    const auto cancelled = [cancel]() { return cancel && *cancel != 0; };
    for (const Plugin& plugin : loadedPlugins())
    {
        if (!plugin.animOpen || !plugin.supportsFile(filename.c_str()))
            continue;
        WivAnimInfo info{};
        void* decoder = plugin.animOpen(filename.c_str(), &info);
        if (!decoder)
            continue; // not an animation as far as this plugin can tell
        auto anim = std::make_shared<Animation>();
        anim->width = info.width;
        anim->height = info.height;
        anim->loopCount = std::max(0, info.loop_count);
        const size_t frameBytes = static_cast<size_t>(info.width) * info.height * 4;
        bool ok = info.width > 0 && info.height > 0 && frameBytes > 0 &&
                  (info.frame_count <= 0 || frameBytes * static_cast<size_t>(info.frame_count) <= maxBytes);
        if (!ok)
            spdlog::warn("Animation {} is too large to hold in memory ({}x{}, {} frames); showing the first frame only",
                         filename, info.width, info.height, info.frame_count);
        std::vector<uint8_t> buffer(ok ? frameBytes : 0);
        while (ok && !cancelled())
        {
            int delay = 0;
            if (!plugin.animNext(decoder, buffer.data(), &delay))
                break;
            if (anim->frames.size() * frameBytes + frameBytes > maxBytes)
            {
                spdlog::warn("Animation {} exceeds the {} MiB frame budget; showing the first frame only", filename,
                             maxBytes >> 20);
                ok = false;
                break;
            }
            // Zero/tiny delays mean "as fast as possible" in the files that
            // use them; every viewer plays those at 10 fps instead.
            anim->frames.emplace_back();
            anim->frames.back().assign(buffer.data(), buffer.data() + frameBytes);
            anim->delaysMs.push_back(delay <= 10 ? 100 : delay);
        }
        plugin.animClose(decoder);
        if (!ok || cancelled() || anim->frames.size() < 2)
            return nullptr;
        return anim;
    }
    return nullptr;
}

std::optional<LoadedImage> ImagePluginHost::loadPreview(const std::string& filename, int minLongSide)
{
    // Only suffix-claimed files: the preview is an optimization, never worth a content sniff.
    for (const Plugin& plugin : loadedPlugins())
    {
        if (!plugin.supportsFile(filename.c_str()))
            continue;
        if (!plugin.loadPreview)
            return std::nullopt;

        char* errorMsg = nullptr;
        int fullWidth = 0, fullHeight = 0;
        WivPluginImage* img = plugin.loadPreview(filename.c_str(), minLongSide, &fullWidth, &fullHeight, &errorMsg);
        if (errorMsg)
            plugin.freeError(errorMsg);
        if (!img)
            return std::nullopt;

        LoadedImage result;
        result.width = img->width;
        result.height = img->height;
        result.rgba.assign(img->rgba, img->rgba + static_cast<size_t>(img->width) * img->height * 4);
        const int orientation = img->orientation;
        plugin.freeImage(img);
        applyOrientation(result, orientation);
        applyIccToRgba(result, filename);
        const bool swapDims = orientation >= 5 && orientation <= 8;
        result.fullWidth = swapDims ? fullHeight : fullWidth;
        result.fullHeight = swapDims ? fullWidth : fullHeight;
        return result;
    }
    return std::nullopt;
}

bool ImagePluginHost::isSupported(const std::string& filename)
{
    for (const Plugin& plugin : loadedPlugins())
    {
        if (plugin.supportsFile(filename.c_str()))
            return true;
    }
    return false;
}

std::string ImagePluginHost::formatOf(const std::string& filename)
{
    {
        std::lock_guard<std::mutex> lock(formatCacheMutex());
        auto it = formatCache().find(filename);
        if (it != formatCache().end())
            return it->second;
    }
    // Not loaded yet: ask the plugins the way load() would - by suffix, else by content.
    std::string format;
    for (const Plugin& plugin : loadedPlugins())
        if (plugin.supportsFile(filename.c_str()))
        {
            format = plugin.format;
            break;
        }
    if (format.empty())
        for (const Plugin& plugin : loadedPlugins())
            if (plugin.sniffFile && plugin.sniffFile(filename.c_str()))
            {
                format = plugin.format;
                break;
            }
    if (!format.empty())
        rememberFormat(filename, format);
    return format;
}

std::vector<MetadataEntry> ImagePluginHost::readMetadata(const std::string& filename, int page)
{
    // The plugin that decodes the file (suffix, else content), if it exports metadata.
    const Plugin* owner = nullptr;
    for (const Plugin& plugin : loadedPlugins())
        if (plugin.supportsFile(filename.c_str()))
        {
            owner = &plugin;
            break;
        }
    if (!owner)
        for (const Plugin& plugin : loadedPlugins())
            if (plugin.sniffFile && plugin.sniffFile(filename.c_str()))
            {
                owner = &plugin;
                break;
            }
    std::vector<MetadataEntry> entries;
    if (!owner || !owner->metadata)
        return entries;

    char* text = owner->metadata(filename.c_str(), page);
    if (!text)
        return entries;
    const std::string_view all(text);
    size_t pos = 0;
    while (pos < all.size())
    {
        size_t eol = all.find('\n', pos);
        if (eol == std::string_view::npos) eol = all.size();
        const std::string_view line = all.substr(pos, eol - pos);
        pos = eol + 1;
        const size_t t1 = line.find('\t');
        const size_t t2 = t1 == std::string_view::npos ? t1 : line.find('\t', t1 + 1);
        if (t2 == std::string_view::npos) continue;
        entries.push_back({std::string(line.substr(0, t1)), std::string(line.substr(t1 + 1, t2 - t1 - 1)),
                           std::string(line.substr(t2 + 1))});
    }
    owner->freeMetadata(text);
    return entries;
}

std::vector<std::string> ImagePluginHost::formatNames()
{
    std::vector<std::string> names;
    for (const Plugin& plugin : loadedPlugins())
        names.push_back(plugin.format);
    return names;
}

bool ImagePluginHost::isSupportedExplicit(const std::string& filename)
{
    if (isSupported(filename))
        return true;
    for (const Plugin& plugin : loadedPlugins())
    {
        if (plugin.sniffFile && plugin.sniffFile(filename.c_str()))
            return true;
    }
    return false;
}

const LoadedImage* ImageCache::get(const std::string& path, int page)
{
    const std::string key = keyFor(path, page);
    auto it = entries_.find(key);
    if (it != entries_.end())
    {
        lru_.splice(lru_.begin(), lru_, it->second.lruIt); // move to front (most-recently-used)
        return &it->second.image;
    }

    auto loaded = ImagePluginHost::load(path, page);
    if (!loaded)
        return nullptr;

    if (entries_.size() >= capacity_ && !lru_.empty())
    {
        entries_.erase(lru_.back());
        lru_.pop_back();
    }

    lru_.push_front(key);
    Entry entry{std::move(*loaded), lru_.begin()};
    return &entries_.emplace(key, std::move(entry)).first->second.image;
}

const LoadedImage* ImageCache::peek(const std::string& path, int page)
{
    auto it = entries_.find(keyFor(path, page));
    if (it == entries_.end())
        return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second.lruIt);
    return &it->second.image;
}

bool ImageCache::contains(const std::string& path, int page) const
{
    return entries_.count(keyFor(path, page)) > 0;
}

void ImageCache::put(const std::string& path, int page, LoadedImage image)
{
    const std::string key = keyFor(path, page);
    if (entries_.count(key)) return;
    if (entries_.size() >= capacity_ && !lru_.empty())
    {
        entries_.erase(lru_.back());
        lru_.pop_back();
    }
    lru_.push_back(key);
    Entry entry{std::move(image), std::prev(lru_.end())};
    entries_.emplace(key, std::move(entry));
}

void ImageCache::retain(const std::unordered_set<std::string>& keep)
{
    for (auto it = entries_.begin(); it != entries_.end();)
    {
        const std::string path = it->first.substr(0, it->first.find('\n'));
        if (keep.count(path)) { ++it; continue; }
        lru_.erase(it->second.lruIt);
        it = entries_.erase(it);
    }
}

} // namespace giv
