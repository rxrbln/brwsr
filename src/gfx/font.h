// Font engine and glyph rasterizer (FreeType on host + built-in bitmap fallback)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/style.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

struct Image;

enum class TextDirection : uint8_t {
    Auto = 0, // a paragraph that the engine orders by UAX 9, by its first letter
    Ltr,      // text of this direction only
    Rtl,
    FromLeft, // a paragraph with this direction
    FromRight,
};

// How the text of a run goes, and whether its ends join the letters beyond
struct TextFlow {
    bool fast() const { return direction != TextDirection::Rtl && direction != TextDirection::FromRight; } // ASCII needs no order
    TextDirection direction = TextDirection::Auto;
    bool joins_before = false, joins_after = false; // the run is cut inside a joined word
    bool operator==(const TextFlow&) const = default;
};

// For the bytes from `from` up to `to` of a paragraph, with its control characters
TextFlow text_flow(std::string_view paragraph, size_t from, size_t to, bool right);

// Text is given in the order in which it is read; its glyphs come from left to right.
struct ShapedGlyph {
    uint32_t codepoint = 0; // above U+10FFFF the number of a sequence, ligature or form, for glyph() of the same engine
    float x = 0.0f;         // of the pen
    float advance = 0.0f;
    float dx = 0.0f, dy = 0.0f; // from the pen to the place of the glyph, dy upwards
    uint32_t at = 0;        // the byte where the characters that it shows begin
    bool rtl = false;
};

// Sizes in which glyph() draws; the caller scales for others. Advances and metrics know no limit.
constexpr float kMinGlyphPx = 1.0f, kMaxGlyphPx = 256.0f;

// All that the places of letters in a run depend on
struct TextFont {
    FontFamily family = FontFamily::Sans;
    float size_px = 16.0f;
    int weight = 400;
    bool italic = false;
    const FontFamilyList* families = nullptr;
    TextSpacing spacing{};
    TextFlow flow{};
};
template <class Run> TextFont text_font(const Run& r) {
    return {r.font_family, r.font_size, r.font_weight, r.font_italic, r.font_families.get(), r.spacing(), r.flow};
}

// Adds letter and word spacing to the places of the glyphs of the text, `scale` pixels for one of CSS
float space_glyphs(std::vector<ShapedGlyph>& glyphs, std::string_view text, const TextSpacing& spacing, float scale = 1.0f);

struct GlyphBitmap {
    int width = 0;
    int height = 0;
    int bearing_x = 0;
    int bearing_y = 0;
    float advance = 0.0f;
    std::vector<uint8_t> alpha; // width * height coverage bytes (0..255)
    std::shared_ptr<const Image> color; // of the same size, for emoji: drawn in its own colours
};

struct FontMetrics {
    float ascent = 12.0f;
    float descent = 4.0f;
    float line_height = 18.0f;
    float cap = 11.2f, ex = 8.0f; // heights of H and x
    float average = 8.0f, most = 16.0f; // widths of characters
    float em_ascent = 12.8f, em_descent = 3.2f; // the em box, as textBaseline of a canvas takes it
};

// In a kerning table: the two may be the start of a ligature, so the text has to be shaped
inline constexpr int16_t kMayJoin = -32768;

struct AsciiMetricsSnapshot {
    float advance[128]{};
    float space_w = 0.0f;
    float kern_scale = 0.0f;
    bool  has_kern = false;
    bool  fast_kern = false; // else measure_text has to be used
    std::shared_ptr<const std::vector<int16_t>> ascii_kern_fu;
};

struct PreparedFont;

struct PrewarmGlyphReq {
    uint32_t   codepoint = 0;
    FontFamily family = FontFamily::Sans;
    float      size_px = 16.0f;
    int        weight = 400;
    bool       italic = false;
    std::shared_ptr<const FontFamilyList> families;
};

// A CSS @font-face rule
struct FontFaceDecl {
    std::string family; // normalized
    uint64_t scope = 0; // font_scope() of the document that declares it
    float weight_min = 400.0f, weight_max = 400.0f;
    float stretch_min = 100.0f, stretch_max = 100.0f; // percent
    bool italic = false, upright = true;
    bool auto_weight = false, auto_stretch = false, auto_style = false; // text may use the whole axis of the file
    std::vector<std::pair<uint32_t, uint32_t>> ranges; // unicode-range, empty for all characters
    std::vector<std::string> urls;                     // absolute, in the order to try them, or kLocalFont and a name
    float size = 1.0f;                                 // size-adjust
    float ascent = -1.0f, descent = -1.0f, line_gap = -1.0f; // in em, below 0 as in the font
    bool operator==(const FontFaceDecl&) const = default;
};

// How far text reaches over and under its baseline, with the line gap
struct TextExtent {
    float above = 0.0f, below = 0.0f;
    void add(const TextExtent& o) {
        above = above > o.above ? above : o.above;
        below = below > o.below ? below : o.below;
    }
};

enum class FontLoad : uint8_t { Unloaded, Loading, Loaded, Failed };

class FontEngine {
public:
    FontEngine();
    ~FontEngine();

    FontEngine(const FontEngine&) = delete;
    FontEngine& operator=(const FontEngine&) = delete;

    FontMetrics metrics(FontFamily family, float size_px, int weight, bool italic,
                        const FontFamilyList* families = nullptr);
    // The largest extent of the fonts that the characters beyond ASCII come from
    TextExtent extent(std::string_view text, FontFamily family, float size_px, int weight, bool italic,
                      const FontFamilyList* families = nullptr);
    const GlyphBitmap& glyph(uint32_t codepoint, FontFamily family, float size_px, int weight, bool italic,
                             const FontFamilyList* families = nullptr);
    std::shared_ptr<const GlyphBitmap> glyph_shared(uint32_t codepoint, FontFamily family,
                                                    float size_px, int weight, bool italic,
                                                    const FontFamilyList* families = nullptr);
    // Of two letters in the order in which they are read
    float kerning(uint32_t first_cp, uint32_t second_cp, FontFamily family, float size_px, int weight, bool italic,
                  const FontFamilyList* families = nullptr, TextFlow flow = {});
    float measure_text(std::string_view utf8_text, FontFamily family, float size_px, int weight, bool italic,
                       const FontFamilyList* families = nullptr, TextFlow flow = {});
    std::vector<ShapedGlyph> shape_text(std::string_view utf8_text, FontFamily family, float size_px, int weight, bool italic,
                                        const FontFamilyList* families = nullptr, TextFlow flow = {});
    // Where the caret stands before the letter at this byte, or at the end of the text
    float text_x(std::string_view text, size_t byte, const TextFont& font);
    // The byte at which the caret stands that is closest to x, or where the letter begins that is there
    size_t text_at(std::string_view text, float x, const TextFont& font, bool letter = false);
    // Left and right end of the letters from `from` up to `to`, one after the other: several in mixed text
    std::vector<std::pair<float, float>> text_parts(std::string_view text, size_t from, size_t to, const TextFont& font);
    void fill_ascii_snapshot(FontFamily family, float size_px, int weight, bool italic,
                             AsciiMetricsSnapshot& out,
                             const FontFamilyList* families = nullptr);
    void prewarm_glyphs(const std::vector<PrewarmGlyphReq>& reqs);
    // The @font-face rules of the page, in the order of the sheets. A file is only wanted once text needs it.
    // True if they differ from the ones before. Pages that use the engine together have numbers from new_page(), and
    // each sees and replaces only its own rules
    bool declare_fonts(std::vector<FontFaceDecl> decls, uint32_t page = 0);
    uint32_t new_page() { return _last_page.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    void forget_page(uint32_t page);
    void add_font(const FontFaceDecl& d); // one more behind them
    FontLoad font_load(const FontFaceDecl& d) const;
    void want_font(const FontFaceDecl& d);
    bool loading_fonts(uint64_t scope) const;
    // Those that the text needs, loaded or not
    std::vector<FontFaceDecl> fonts_for(std::string_view utf8_text, int weight, bool italic, const FontFamilyList& families) const;
    bool wants_fonts(uint32_t page = 0) const;
    std::vector<std::string> take_wanted_fonts(uint32_t page = 0);
    // Decodes a font file, on any thread; null if it cannot be used.
    static std::shared_ptr<const PreparedFont> prepare_font(const uint8_t* data, size_t len);
    // Ends the load of a URL. Without a font the faces that use it try their next one.
    void finish_font(const std::string& url, std::shared_ptr<const PreparedFont> font);
    void cancel_font_loads(uint32_t page = 0);
    bool load_font_memory(std::string_view family_name, const uint8_t* data, size_t len,
                          int weight = 400, bool italic = false);
    bool register_web_font(std::string_view family_name, int weight, bool italic,
                           const uint8_t* data, size_t len);
    bool has_web_font(std::string_view family_name) const;
    uint64_t state() const; // another number after each change of the web fonts
    uint64_t font_cache_key(FontFamily family, int weight, bool italic,
                            const FontFamilyList* families = nullptr) const;
    uint64_t web_font_generation() const;
    size_t loaded_web_font_count() const;
    size_t glyph_cache_size() const;

private:
    struct Impl;
    struct Cluster; // a letter as readers see it
    std::vector<Cluster> clusters(std::string_view text, const TextFont& font);
    std::unique_ptr<Impl> _impl;
    std::atomic<bool> _wanted{false}; // by any page
    std::atomic<uint32_t> _last_page{0};
};

} // namespace brwsr
