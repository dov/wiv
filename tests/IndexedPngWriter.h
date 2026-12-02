// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
//
// IndexedPngWriter.h - writes a paletted PNG of 1/2/4/8 bits per index for tests, with no dependency on a PNG
// library (stored deflate blocks, own CRC/Adler), so a test controls every byte of the file it feeds the viewer.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace
{
uint32_t crc32Of(const std::string& bytes)
{
    uint32_t table[256];
    for (uint32_t n = 0; n < 256; ++n)
    {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
        table[n] = c;
    }
    uint32_t c = 0xffffffffu;
    for (unsigned char b : bytes) c = table[(c ^ b) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}

void appendBE32(std::string& out, uint32_t v)
{
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>((v >> shift) & 0xff);
}

void appendChunk(std::string& out, const char* type, const std::string& data)
{
    appendBE32(out, static_cast<uint32_t>(data.size()));
    const std::string body = std::string(type) + data;
    out += body;
    appendBE32(out, crc32Of(body));
}

// Writes a paletted PNG of `depth` bits per index (1/2/4/8), no compression (stored deflate blocks),
// index (x + y) % colours at each pixel; `withTrns` adds a transparency chunk.
std::string writeIndexedPng(const std::string& name, int depth, int w, int h, const std::vector<std::array<uint8_t, 3>>& palette,
                            bool withTrns, const std::function<unsigned(int, int)>& pattern = {}, const std::filesystem::path& dir = {})
{
    std::string raw;
    const int rowBytes = (w * depth + 7) / 8;
    for (int y = 0; y < h; ++y)
    {
        raw += '\0'; // filter: none
        std::string row(static_cast<size_t>(rowBytes), '\0');
        for (int x = 0; x < w; ++x)
        {
            const unsigned idx = pattern ? pattern(x, y) : static_cast<unsigned>((x + y) % static_cast<int>(palette.size()));
            const int bit = x * depth;
            row[static_cast<size_t>(bit / 8)] = static_cast<char>(row[static_cast<size_t>(bit / 8)] | (idx << (8 - depth - bit % 8)));
        }
        raw += row;
    }
    std::string z = "\x78\x01";
    uint32_t a = 1, b = 0;
    for (unsigned char c : raw)
    {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    for (size_t pos = 0; pos < raw.size() || pos == 0;)
    {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = pos + n >= raw.size();
        z += static_cast<char>(last ? 1 : 0);
        z += static_cast<char>(n & 0xff);
        z += static_cast<char>(n >> 8);
        z += static_cast<char>(~n & 0xff);
        z += static_cast<char>((~n >> 8) & 0xff);
        z.append(raw, pos, n);
        pos += n;
        if (last) break;
    }
    appendBE32(z, (b << 16) | a);

    std::string png = "\x89PNG\r\n\x1a\n";
    std::string ihdr;
    appendBE32(ihdr, static_cast<uint32_t>(w));
    appendBE32(ihdr, static_cast<uint32_t>(h));
    ihdr += static_cast<char>(depth);
    ihdr += '\x03'; // palette
    ihdr += std::string(3, '\0');
    appendChunk(png, "IHDR", ihdr);
    std::string plte;
    for (const auto& c : palette) plte.append(reinterpret_cast<const char*>(c.data()), 3);
    appendChunk(png, "PLTE", plte);
    if (withTrns) appendChunk(png, "tRNS", std::string(1, '\x80'));
    appendChunk(png, "IDAT", z);
    appendChunk(png, "IEND", "");

    const std::filesystem::path path = (dir.empty() ? std::filesystem::temp_directory_path() : dir) / name;
    std::ofstream(path, std::ios::binary).write(png.data(), static_cast<std::streamsize>(png.size()));
    return path.string();
}
} // namespace
