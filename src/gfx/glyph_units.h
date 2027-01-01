// The units ch, ex, cap and ic in the fonts of a page
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "css/css.h"
#include "gfx/font.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace brwsr {

class PageGlyphs final : public GlyphSizes {
public:
    explicit PageGlyphs(FontEngine& fonts) : _fonts(fonts) {}
    GlyphUnits of(const ComputedStyle& font) override;
    // The documents (0 or an <iframe>) for which a size is another one now, as fonts came or went
    std::vector<uint32_t> changed();

private:
    struct Used {
        FontFamily family = FontFamily::Sans;
        float px = 0.0f;
        int weight = 400;
        bool italic = false;
        std::shared_ptr<const FontFamilyList> families;
        GlyphUnits units;
    };
    GlyphUnits measure(const Used& u);
    FontEngine& _fonts;
    std::unordered_map<uint64_t, std::vector<Used>> _used;
    size_t _count = 0; // in all of _used
    std::unordered_set<uint32_t> _forgotten; // documents with sizes that are not in _used any more
    uint64_t _generation = 0;
};

} // namespace brwsr
