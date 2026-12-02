#include "ThumbnailScale.h"

#include <algorithm>
#include <cmath>
#include <vector>

// Multiversioned kernels: GCC/Clang emit AVX-512 / AVX2 / baseline clones and resolve the best one
// for the running CPU at load time. Elsewhere (MSVC) the plain loop is left to the auto-vectorizer.
#if defined(__x86_64__) && defined(__has_attribute)
#if __has_attribute(target_clones)
#define GIV_CLONES __attribute__((target_clones("arch=skylake-avx512", "avx2", "default")))
#endif
#endif
#ifndef GIV_CLONES
#define GIV_CLONES
#endif

namespace giv
{

namespace
{

constexpr int kShift = 16; // weights are 16.16 fixed point and sum to exactly 1<<16

// Source pixels [first, first+n) contribute to one destination pixel with these weights.
struct Span
{
    int first = 0;
    int n = 0;
    std::size_t w = 0; // offset of its weights in the shared table
};

// For each of `dn` destination pixels, the coverage of the `sn` source pixels, normalised.
void buildSpans(int sn, int dn, std::vector<Span>& spans, std::vector<std::uint32_t>& weights)
{
    spans.resize(dn);
    weights.clear();
    const double ratio = double(sn) / dn;
    for (int d = 0; d < dn; ++d)
    {
        const double a = d * ratio, b = (d + 1) * ratio;
        const int first = int(a);
        const int last = std::min(sn - 1, int(std::ceil(b)) - 1);
        Span& s = spans[d];
        s.first = first;
        s.n = last - first + 1;
        s.w = weights.size();
        std::uint32_t sum = 0;
        int widest = 0;
        for (int i = 0; i < s.n; ++i)
        {
            const double cover = std::min(b, double(first + i + 1)) - std::max(a, double(first + i));
            const auto wt = std::uint32_t(std::lround(cover / ratio * (1 << kShift)));
            weights.push_back(wt);
            sum += wt;
            if (wt > weights[s.w + widest]) widest = i;
        }
        // Rounding must not tint flat areas: fold the residue into the widest tap.
        weights[s.w + widest] += (1u << kShift) - sum;
    }
}

// acc[i] += row[i] * w, for one source row of a destination row.
GIV_CLONES void accumulateRow(std::uint32_t* __restrict acc, const std::uint8_t* __restrict row, std::uint32_t w, std::size_t n)
{
    for (std::size_t i = 0; i < n; ++i) acc[i] += row[i] * w;
}

GIV_CLONES void roundToBytes(std::uint8_t* __restrict out, const std::uint32_t* __restrict acc, std::size_t n)
{
    for (std::size_t i = 0; i < n; ++i) out[i] = std::uint8_t((acc[i] + (1u << (kShift - 1))) >> kShift);
}

// One destination row of the horizontal pass: the four channels of each pixel are kept in
// separate lanes so the multiply-adds stay vector-wide.
GIV_CLONES void shrinkRowHorizontally(const std::uint8_t* __restrict row, std::uint8_t* __restrict out, const Span* spans,
                                      const std::uint32_t* weights, int dw)
{
    for (int x = 0; x < dw; ++x)
    {
        const Span& s = spans[x];
        const std::uint8_t* px = row + std::size_t(s.first) * 4;
        const std::uint32_t* wt = weights + s.w;
        std::uint32_t c0 = 1u << (kShift - 1), c1 = c0, c2 = c0, c3 = c0;
        for (int i = 0; i < s.n; ++i, px += 4)
        {
            c0 += px[0] * wt[i];
            c1 += px[1] * wt[i];
            c2 += px[2] * wt[i];
            c3 += px[3] * wt[i];
        }
        std::uint8_t* o = out + std::size_t(x) * 4;
        o[0] = std::uint8_t(c0 >> kShift);
        o[1] = std::uint8_t(c1 >> kShift);
        o[2] = std::uint8_t(c2 >> kShift);
        o[3] = std::uint8_t(c3 >> kShift);
    }
}

} // namespace

void boxDownscaleRGBA8(const std::uint8_t* src, int w, int h, std::ptrdiff_t srcStride, std::uint8_t* dst, int dw, int dh)
{
    std::vector<Span> hs, vs;
    std::vector<std::uint32_t> hw, vw;
    buildSpans(w, dw, hs, hw);
    buildSpans(h, dh, vs, vw);

    // Vertical first: it walks whole contiguous rows (the dominant cost, and perfectly vectorizable),
    // and leaves only dh rows for the horizontal pass.
    const std::size_t rowBytes = std::size_t(w) * 4;
    std::vector<std::uint32_t> acc(rowBytes);
    std::vector<std::uint8_t> reduced(rowBytes);
    for (int y = 0; y < dh; ++y)
    {
        const Span& s = vs[y];
        std::fill(acc.begin(), acc.end(), 0u);
        for (int i = 0; i < s.n; ++i) accumulateRow(acc.data(), src + std::ptrdiff_t(s.first + i) * srcStride, vw[s.w + i], rowBytes);
        roundToBytes(reduced.data(), acc.data(), rowBytes);
        shrinkRowHorizontally(reduced.data(), dst + std::size_t(y) * dw * 4, hs.data(), hw.data(), dw);
    }
}

} // namespace giv
