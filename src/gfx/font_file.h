// OpenType font files: character map, metrics, TrueType and CFF outlines, variations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/style.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace brwsr {

struct Color;
struct GlyphBitmap;
struct Subpath;
struct FontLayoutTables;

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

// The characters of a cmap table, sorted
std::vector<std::pair<uint32_t, uint32_t>> cmap_coverage(const std::vector<uint8_t>& cmap);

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
    // The same for a file on disk, which is mapped into memory where the system can, so that only the parts drawn are read.
    static std::shared_ptr<const FontFile> open(const std::string& path, uint32_t index = 0);
    ~FontFile();
    static std::vector<std::pair<uint32_t, uint32_t>> coverage_of(FontBytes cmap);

    bool has_axis(const char (&name)[5]) const;
    FontSynthesis own_style() const; // that the file has without our help, by OS/2 or head
    // The instance of a variable font for this style, null if the font is not variable.
    std::shared_ptr<const FontFile> instance(float weight, bool italic, float em_px, const FontAxes& axes = {}) const;

    FontBytes bytes() const;
    float scale(float em_px) const { return em_px / _upem; }
    void vmetrics(float em_px, float& ascent, float& descent, float& line_gap) const;
    float em_ascent() const; // part of the em box above the baseline, negative if the font does not tell
    void letter_heights(float em_px, float& cap, float& ex) const; // unchanged when the file does not tell and has no such letter
    void letter_widths(float em_px, float& average, float& most) const; // the same
    uint32_t glyph_index(uint32_t cp) const;
    float advance(uint32_t gid, float em_px) const;
    void rasterize(uint32_t gid, float em_px, FontSynthesis synth, GlyphBitmap& out) const;

    // Change of the distance of two glyphs in font units, by the GPOS table; `has_kerning` is false without rules.
    bool has_kerning() const;
    int32_t kerning(uint32_t left, uint32_t right) const;
    // The glyph that the font makes of these, 0 if it has none for all of them.
    uint32_t ligature(std::vector<uint32_t> gids) const;
    // The lookups of features that replace one glyph by one, each with the number of the alternative
    using Replacements = std::vector<std::pair<uint32_t, uint32_t>>;
    Replacements replacements(const std::vector<std::pair<uint32_t, uint32_t>>& features) const;
    uint32_t replaced(uint32_t gid, const Replacements& by) const;
    // Common ligatures: replaces glyphs, `lengths` (1 each) becomes the number of glyphs that went into them.
    bool has_ligatures() const;
    void join(std::vector<uint32_t>& gids, std::vector<uint32_t>& lengths) const;
    // Adds the glyphs that may follow this one in a ligature.
    void ligature_starts(uint32_t gid, std::vector<uint32_t>& second) const;
    FontLayoutTables layout_tables() const;
    // The same for all instances of a font, and whenever the same file is loaded again
    uint64_t identity() const;
    static size_t count(); // of the files in memory
    // The picture of a glyph (PNG) in the size that fits best, for `ppem` pixels per em. Empty without one.
    struct Picture {
        FontBytes png;
        float ppem = 0.0f;
        int bearing_x = 0, bearing_y = 0;
    };
    Picture picture(uint32_t gid, float em_px) const;
    // The tables of glyphs in several colours, and the change of value `index` in the first one at this place of the axes
    FontBytes colr() const;
    FontBytes cpal() const;
    float colr_delta(uint32_t index) const;
    void contours(uint32_t gid, float em_px, std::vector<Subpath>& out) const; // in pixels, y downwards

private:
    struct Tables;
    struct Cff;
    struct Outline;

    FontFile() = default;
    static std::shared_ptr<const FontFile> finish(std::shared_ptr<Tables> t, uint32_t index, size_t hashed);
    bool outline(uint32_t gid, float em_px, FontSynthesis synth, Outline& out) const;

    std::shared_ptr<const Tables> _t; // shared by all instances
    std::vector<float> _coords;       // normalized position on each axis, empty for the default instance
    float _upem = 1000.0f;
};

// A glyph of COLR, where `text` stands for the colour of the text. False if the font has none for it.
bool draw_color_glyph(const FontFile& file, uint32_t gid, float em_px, Color text, GlyphBitmap& out);

} // namespace brwsr
