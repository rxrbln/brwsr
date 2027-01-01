// Glyphs for characters of one font, script and direction: joined letters, ligatures, marks and kerning
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "gfx/font_layout.h"
#include "unicode/shaping.h"

#include <map>
#include <tuple>
#include <vector>

namespace brwsr {

struct RunCharacter {
    uint32_t cp = 0;
    uint32_t gid = 0; // by the character map of the font
    utf8::JoinedForm form = utf8::JoinedForm::Isolated;
};

struct RunStyle {
    utf8::Script script = utf8::Script::Common;
    bool right = false, ligatures = true, kerning = true;
};

// Keeps the lookups of each font and script
class RunShaper {
public:
    // The glyphs in the order of the text, from left to right their order is the other way round if `right`.
    // RunGlyph::from is the index of the character. Characters that are not drawn have no glyph.
    void shape(const FontFile& font, const RunStyle& style, const std::vector<RunCharacter>& text, std::vector<RunGlyph>& out);

private:
    std::map<std::tuple<uint64_t, utf8::Script, bool, bool>, LayoutPlan> _plans;
};

// Width of a glyph in font units
int32_t glyph_units(const FontFile& font, uint32_t gid);

} // namespace brwsr
