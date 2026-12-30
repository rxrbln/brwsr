// Font engine and glyph rasterizer (FreeType on host + built-in bitmap fallback)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/style.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

enum class TextDirection : uint8_t {
    Auto = 0,
    Ltr,
    Rtl,
};

struct ShapedGlyph {
    uint32_t codepoint = 0;
    float x = 0.0f;
    float advance = 0.0f;
    bool rtl = false;
};

// Lightweight UAX #9 Unicode BiDi helpers for RTL/LTR visual run reordering
bool is_rtl_codepoint(uint32_t cp);
std::vector<uint32_t> bidi_reorder_visual(const std::vector<uint32_t>& logical,
                                          TextDirection base_dir = TextDirection::Auto);
std::string bidi_reorder_utf8(std::string_view utf8_text,
                              TextDirection base_dir = TextDirection::Auto);

struct GlyphBitmap {
    int width = 0;
    int height = 0;
    int bearing_x = 0;
    int bearing_y = 0;
    float advance = 0.0f;
    std::vector<uint8_t> alpha; // width * height coverage bytes (0..255)
};

struct FontMetrics {
    float ascent = 12.0f;
    float descent = 4.0f;
    float line_height = 18.0f;
};

struct AsciiMetricsSnapshot {
    float advance[128]{};
    float space_w = 0.0f;
    float kern_scale = 0.0f;
    bool  has_kern = false;
    bool  fast_kern = false;
    std::shared_ptr<const std::vector<int16_t>> ascii_kern_fu;
};

struct PrewarmGlyphReq {
    uint32_t   codepoint = 0;
    FontFamily family = FontFamily::Sans;
    float      size_px = 16.0f;
    int        weight = 400;
    bool       italic = false;
    std::shared_ptr<const FontFamilyList> families;
};

class FontEngine {
public:
    FontEngine();
    ~FontEngine();

    FontEngine(const FontEngine&) = delete;
    FontEngine& operator=(const FontEngine&) = delete;

    FontMetrics metrics(FontFamily family, float size_px, int weight, bool italic,
                        const FontFamilyList* families = nullptr);
    const GlyphBitmap& glyph(uint32_t codepoint, FontFamily family, float size_px, int weight, bool italic,
                             const FontFamilyList* families = nullptr);
    std::shared_ptr<const GlyphBitmap> glyph_shared(uint32_t codepoint, FontFamily family,
                                                    float size_px, int weight, bool italic,
                                                    const FontFamilyList* families = nullptr);
    float kerning(uint32_t left_cp, uint32_t right_cp, FontFamily family, float size_px, int weight, bool italic,
                  const FontFamilyList* families = nullptr);
    float measure_text(std::string_view utf8_text, FontFamily family, float size_px, int weight, bool italic,
                       const FontFamilyList* families = nullptr);
    std::vector<ShapedGlyph> layout_text(std::string_view utf8_text, FontFamily family, float size_px,
                                         int weight, bool italic, TextDirection base_dir = TextDirection::Auto,
                                         const FontFamilyList* families = nullptr);
    void fill_ascii_snapshot(FontFamily family, float size_px, int weight, bool italic,
                             AsciiMetricsSnapshot& out,
                             const FontFamilyList* families = nullptr);
    void prewarm_glyphs(const std::vector<PrewarmGlyphReq>& reqs);
    std::shared_ptr<void> prepare_font_memory(const std::string& family, bool bold, bool italic,
                                              const uint8_t* data, size_t len) const;
    std::shared_ptr<void> prepare_font_memory(const std::string& family, int weight, bool italic,
                                              const uint8_t* data, size_t len) const;
    bool commit_prepared_font(std::shared_ptr<void> prepared);
    bool load_font_memory(std::string_view family_name, const uint8_t* data, size_t len,
                          int weight = 400, bool italic = false);
    bool register_web_font(std::string_view family_name, int weight, bool italic,
                           const uint8_t* data, size_t len);
    bool has_web_font(std::string_view family_name) const;
    uint64_t font_cache_key(FontFamily family, int weight, bool italic,
                            const FontFamilyList* families = nullptr) const;
    uint64_t web_font_generation() const;
    size_t loaded_web_font_count() const;
    size_t glyph_cache_size() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
