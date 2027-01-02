// The units ch, ex, cap and ic in the fonts of a page
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "gfx/glyph_units.h"

#include <functional>
#include <utility>

namespace brwsr {

GlyphUnits PageGlyphs::measure(const Used& u) {
    const FontMetrics m = _fonts.metrics(u.family, u.px, u.weight, u.italic, u.families.get());
    const auto width = [&](std::string_view text) { return _fonts.measure_text(text, u.family, u.px, u.weight, u.italic, u.families.get()); };
    return {width("0"), m.ex, m.cap, width("\xE6\xB0\xB4")};
}

GlyphUnits PageGlyphs::of(const ComputedStyle& font) {
    if (font.font_size <= 0.0f) return {};
    constexpr size_t kMost = 512; // a size that changes all the time must not add up
    Used u{font.font_family, font.font_size, font.font_weight, font.font_italic, font.font_families, {}};
    uint64_t key = std::hash<float>{}(u.px) * 1099511628211ull;
    key = (key ^ (u.families ? u.families->key() : 0u) ^ static_cast<uint64_t>(u.family)) * 1099511628211ull;
    key = (key ^ static_cast<uint64_t>(u.weight * 2 + u.italic)) * 1099511628211ull;
    for (const Used& o : _used[key])
        if (o.family == u.family && o.px == u.px && o.weight == u.weight && o.italic == u.italic &&
            (o.families == u.families || (o.families && u.families && *o.families == *u.families))) return o.units;
    if (_count >= kMost) {
        for (const auto& [k, list] : _used) for (const Used& o : list) if (o.families) _forgotten.insert(static_cast<uint32_t>(o.families->scope));
        _used.clear();
        _count = 0;
    }
    u.units = measure(u);
    ++_count;
    return _used[key].emplace_back(std::move(u)).units;
}

std::vector<uint32_t> PageGlyphs::changed() {
    const uint64_t now = _fonts.web_font_generation();
    if (std::exchange(_generation, now) == now) return {};
    std::unordered_set<uint32_t> out = std::exchange(_forgotten, {});
    for (auto& [key, list] : _used) for (Used& u : list) {
        if (!u.families) continue; // the fonts of the system stay
        const GlyphUnits units = measure(u);
        if (units == u.units) continue;
        u.units = units;
        out.insert(static_cast<uint32_t>(u.families->scope));
    }
    return {out.begin(), out.end()};
}

} // namespace brwsr
