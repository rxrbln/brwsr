// Glyphs for characters of one font, script and direction: joined letters, ligatures, marks and kerning
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/text_run.h"
#include "gfx/path_raster.h"

#include "unicode/normalize.h"
#include "unicode/sets.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

enum : uint32_t { kAll = 1, kIsolated = 2, kFinal = 4, kMedial = 8, kInitial = 16 };
enum : uint32_t { kBefore, kIsol, kFina, kMedi, kInit, kRequired, kContext, kLast }; // stages of joined letters

bool joined_script(utf8::Script s) {
    using enum utf8::Script;
    return s == Arabic || s == Syriac || s == Nko || s == Mandaic || s == Mongolian || s == Manichaean || s == Adlam || s == Hanifi_Rohingya ||
           s == Sogdian || s == Psalter_Pahlavi || s == Phags_Pa || s == Chorasmian || s == Old_Uyghur;
}

// The name in the tables: that of ISO 15924 in small letters, but for a few
uint32_t script_tag(utf8::Script s) {
    using enum utf8::Script;
    switch (s) {
    case Common: case Inherited: return font_tag("DFLT");
    case Hiragana: return font_tag("kana");
    case Lao: return font_tag("lao ");
    case Nko: return font_tag("nko ");
    case Vai: return font_tag("vai ");
    case Yi: return font_tag("yi  ");
    default: break;
    }
    size_t index = 0;
    const char* const names = utf8::data::kScriptNames;
    for (size_t i = 0; i + 4 < sizeof(utf8::data::kScriptNames); ++i) { // each list of names ends with an empty one
        if (index == static_cast<size_t>(s)) {
            uint32_t tag = 0;
            for (size_t k = 0; k < 4; ++k) tag = tag << 8 | static_cast<uint8_t>(names[i + k] | 0x20);
            return tag;
        }
        if (names[i] == 0 && names[i + 1] == 0) ++index, ++i;
    }
    return font_tag("DFLT");
}

LayoutPlan plan_for(const FontFile& font, utf8::Script script, bool ligatures, bool kerning) {
    std::vector<LayoutFeature> sub, place;
    if (joined_script(script)) {
        sub = {{font_tag("ccmp"), kAll, kBefore}, {font_tag("locl"), kAll, kBefore}, {font_tag("isol"), kIsolated, kIsol}, {font_tag("fina"), kFinal, kFina},
               {font_tag("medi"), kMedial, kMedi}, {font_tag("init"), kInitial, kInit}, {font_tag("rlig"), kAll, kRequired}, {font_tag("calt"), kAll, kContext},
               {font_tag("rclt"), kAll, kLast}, {font_tag("mset"), kAll, kLast}};
        if (ligatures) sub.insert(sub.end(), {{font_tag("liga"), kAll, kLast}, {font_tag("clig"), kAll, kLast}});
    } else {
        sub = {{font_tag("ccmp"), kAll, 0}, {font_tag("locl"), kAll, 0}, {font_tag("rlig"), kAll, 0}, {font_tag("rclt"), kAll, 0}};
        if (ligatures) sub.insert(sub.end(), {{font_tag("liga"), kAll, 0}, {font_tag("clig"), kAll, 0}, {font_tag("calt"), kAll, 0}});
    }
    for (const uint32_t name : {font_tag("mark"), font_tag("mkmk"), font_tag("abvm"), font_tag("blwm"), font_tag("curs"), font_tag("dist")}) place.push_back({name, kAll, 0});
    if (kerning) place.push_back({font_tag("kern"), kAll, 0});
    return make_layout_plan(font.layout_tables(), script_tag(script), sub, place);
}

bool has_forms(const LayoutPlan& plan) {
    for (size_t i = kIsol; i <= kInit && i < plan.substitute.size(); ++i) if (!plan.substitute[i].empty()) return true;
    return false;
}

struct Letter {
    uint32_t cp, gid, from;
    utf8::JoinedForm form;
    bool mark;
};

// The old character for a Hebrew letter with a point, which Unicode does not compose, or 0
uint32_t pointed_letter(uint32_t letter, uint32_t point) {
    std::vector<uint32_t> want, parts;
    utf8::decompose(letter, false, [&](uint32_t c) { want.push_back(c); });
    want.push_back(point);
    for (uint32_t c = 0xFB1Du; c <= 0xFB4Eu; ++c) {
        parts.clear();
        utf8::decompose(c, false, [&](uint32_t p) { parts.push_back(p); });
        if (parts == want) return c;
    }
    return 0;
}

// A letter and its mark become one where the font has it (UAX 15)
void compose(const FontFile& font, bool places_marks, std::vector<Letter>& text) {
    size_t w = 0, base = SIZE_MAX;
    uint8_t last = 0;
    for (const Letter& l : text) {
        const uint8_t order = utf8::combining_class(l.cp);
        if (l.mark && base != SIZE_MAX && (last == 0 || last < order)) {
            uint32_t both = utf8::compose(text[base].cp, l.cp);
            if (!both && !places_marks && utf8::script(l.cp) == utf8::Script::Hebrew) both = pointed_letter(text[base].cp, l.cp);
            if (const uint32_t gid = both ? font.glyph_index(both) : 0) {
                text[base].cp = both;
                text[base].gid = gid;
                continue;
            }
        }
        if (!l.mark) base = w, last = 0;
        else last = order;
        text[w++] = l;
    }
    text.resize(w);
}

// The shadda goes before the vowels, whatever the order in the text, since fonts build on it
void order_marks(std::vector<Letter>& text) {
    const auto key = [](const Letter& l) { const uint8_t c = utf8::combining_class(l.cp); return c == 33 ? uint8_t{27} : c; };
    for (size_t i = 0; i < text.size();) {
        size_t end = i;
        while (end < text.size() && text[end].mark && key(text[end])) ++end;
        std::stable_sort(text.begin() + static_cast<ptrdiff_t>(i), text.begin() + static_cast<ptrdiff_t>(end), [&](const Letter& a, const Letter& b) { return key(a) < key(b); });
        i = end + 1;
    }
}

// For fonts that have joined letters only as the old characters for compatibility
void use_old_forms(const FontFile& font, std::vector<Letter>& text) {
    for (size_t i = 0; i < text.size(); ++i) {
        Letter& l = text[i];
        if (l.mark) continue;
        size_t next = i + 1;
        while (next < text.size() && text[next].mark) ++next;
        if (l.cp == 0x0644u && next < text.size()) {
            const uint32_t both = utf8::lam_alef(text[next].cp, l.form);
            if (const uint32_t gid = both ? font.glyph_index(both) : 0) {
                l.gid = gid;
                text.erase(text.begin() + static_cast<ptrdiff_t>(next));
                continue;
            }
        }
        const uint32_t old = utf8::presentation_form(l.cp, l.form);
        if (const uint32_t gid = old ? font.glyph_index(old) : 0) l.gid = gid;
    }
}

// Left and right end of the ink, in font units
bool ink_of(const FontFile& font, uint32_t gid, float& left, float& right) {
    std::vector<Subpath> paths;
    font.contours(gid, 1.0f / font.scale(1.0f), paths);
    left = 1e9f, right = -1e9f;
    for (const Subpath& p : paths) for (const auto& pt : p.pts) left = std::min(left, pt.first), right = std::max(right, pt.first);
    return left < right;
}

// Without rules for marks each stands in the middle of its letter
void center_marks(const FontFile& font, std::vector<RunGlyph>& run, bool right) {
    for (size_t i = 0, base = SIZE_MAX; i < run.size(); ++i) {
        if (run[i].kind != 3) {
            base = i;
            continue;
        }
        float bl, br, ml, mr;
        if (base == SIZE_MAX || !ink_of(font, run[base].gid, bl, br) || !ink_of(font, run[i].gid, ml, mr)) continue;
        run[i].x = run[base].x + static_cast<int32_t>(std::lround((bl + br - ml - mr) * 0.5f));
        if (!right) run[i].x -= run[base].advance; // the pen is behind the letter
    }
}

} // namespace

int32_t glyph_units(const FontFile& font, uint32_t gid) { return static_cast<int32_t>(std::lround(font.advance(gid, 1.0f) / font.scale(1.0f))); }

void RunShaper::shape(const FontFile& font, const RunStyle& style, const std::vector<RunCharacter>& text, std::vector<RunGlyph>& out) {
    out.clear();
    const auto key = std::make_tuple(font.identity(), style.script, style.ligatures, style.kerning);
    auto known = _plans.find(key);
    if (known == _plans.end()) known = _plans.emplace(key, plan_for(font, style.script, style.ligatures, style.kerning)).first;
    const LayoutPlan& plan = known->second;

    std::vector<Letter> letters;
    letters.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) letters.push_back({text[i].cp, text[i].gid, static_cast<uint32_t>(i), text[i].form, utf8::is_mark(text[i].cp)});
    compose(font, plan.marks, letters);
    if (style.script == utf8::Script::Arabic) order_marks(letters);
    if (joined_script(style.script) && !has_forms(plan)) use_old_forms(font, letters);

    const FontLayoutTables tables = font.layout_tables();
    const bool classes = tables.gdef.u16(4) != 0;
    for (const Letter& l : letters) {
        RunGlyph g;
        g.gid = l.gid;
        g.from = l.from;
        constexpr uint32_t bits[] = {kIsolated, kFinal, kInitial, kMedial}; // as in JoinedForm
        g.features = kAll | bits[static_cast<size_t>(l.form)];
        g.ignorable = utf8::has(l.cp, utf8::Property::Default_Ignorable);
        g.kind = classes ? layout_glyph_kind(tables, l.gid) : l.mark ? uint8_t{3} : uint8_t{1};
        out.push_back(g);
    }
    substitute_glyphs(tables, plan, out);
    std::erase_if(out, [](const RunGlyph& g) { return g.ignorable; });
    for (RunGlyph& g : out) g.advance = glyph_units(font, g.gid);
    place_glyphs(tables, plan, out, style.right);
    if (!plan.marks) center_marks(font, out, style.right);
}

} // namespace brwsr
