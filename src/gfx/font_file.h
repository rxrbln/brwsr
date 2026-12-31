// OpenType font files: character map, metrics, TrueType and CFF outlines, variations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

struct GlyphBitmap;

// Part of a font file; reading behind its end gives 0.
struct FontBytes {
    const uint8_t* p = nullptr;
    size_t n = 0;

    uint32_t u8(size_t i) const { return i < n ? p[i] : 0u; }
    uint32_t u16(size_t i) const { return (u8(i) << 8) | u8(i + 1); }
    uint32_t u32(size_t i) const { return (u16(i) << 16) | u16(i + 2); }
    int32_t  s16(size_t i) const { return static_cast<int16_t>(u16(i)); }
    float    f2dot14(size_t i) const { return static_cast<float>(s16(i)) / 16384.0f; }
    FontBytes sub(size_t off, size_t len = SIZE_MAX) const {
        if (off >= n) return {};
        return {p + off, len < n - off ? len : n - off};
    }
};

// Changes to the outline for a style that the font does not have.
struct FontSynthesis {
    bool bold = false;
    bool slant = false;
    bool operator==(const FontSynthesis&) const = default;
};

// Immutable, so all threads may use it at the same time.
class FontFile {
public:
    // Null if the data has no usable font; `index` selects one of a collection.
    static std::shared_ptr<const FontFile> load(std::vector<uint8_t> bytes, uint32_t index = 0);
    ~FontFile();

    bool has_axis(const char (&name)[5]) const;
    // The instance of a variable font for this style, null if the font is not variable.
    std::shared_ptr<const FontFile> instance(float weight, bool italic, float em_px) const;

    const std::vector<uint8_t>& bytes() const;
    float scale(float em_px) const { return em_px / _upem; }
    void vmetrics(float em_px, float& ascent, float& descent, float& line_gap) const;
    uint32_t glyph_index(uint32_t cp) const;
    float advance(uint32_t gid, float em_px) const;
    void rasterize(uint32_t gid, float em_px, FontSynthesis synth, GlyphBitmap& out) const;

private:
    struct Tables;
    struct Cff;
    struct Outline;

    FontFile() = default;
    bool outline(uint32_t gid, float em_px, FontSynthesis synth, Outline& out) const;

    std::shared_ptr<const Tables> _t; // shared by all instances
    std::vector<float> _coords;       // normalized position on each axis, empty for the default instance
    float _upem = 1000.0f;
};

} // namespace brwsr
