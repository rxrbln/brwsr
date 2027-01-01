// Tests for glyph substitution and placement by the tables of a font, against what HarfBuzz makes of the same font
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/str.h"
#include "gfx/font_file.h"
#include "gfx/font_layout.h"
#include "gfx/text_run.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

void run_font_layout_tests();
extern int g_font_pass, g_font_fail;

namespace {

using namespace brwsr;

#define CHECK(cond) do { \
    if (cond) { ++g_font_pass; } \
    else { ++g_font_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

using Bytes = std::vector<uint8_t>;

// A table with others that it points to by offsets of 16 bits; null has the offset 0
struct Part {
    std::vector<int> words;
    std::vector<std::pair<size_t, Part>> inner; // at this word

    Part(std::initializer_list<int> w = {}) : words(w) {}
    Part& to(Part p) {
        inner.emplace_back(words.size(), std::move(p));
        words.push_back(0);
        return *this;
    }
    Part& none() { words.push_back(0); return *this; }
    Part& add(std::initializer_list<int> w) { words.insert(words.end(), w); return *this; }
    Part& tag(const char* t) { return add({t[0] << 8 | t[1], t[2] << 8 | t[3]}); }
    Bytes bytes() const {
        Bytes out;
        for (const int w : words) { out.push_back(static_cast<uint8_t>(w >> 8)); out.push_back(static_cast<uint8_t>(w)); }
        for (const auto& [at, p] : inner) {
            out[at * 2] = static_cast<uint8_t>(out.size() >> 8);
            out[at * 2 + 1] = static_cast<uint8_t>(out.size());
            const Bytes b = p.bytes();
            out.insert(out.end(), b.begin(), b.end());
        }
        return out;
    }
};

enum : int { kBeh = 1, kAlef, kLam, kFatha, kShadda, kBehInit, kBehMedi, kBehFina, kLamInit, kLamMedi, kAlefFina, kLamAlef, kLamAlefFina, kBehFinaAlt, kMadda, kReh, kRehFina, kRehLow, kCount };

Part covers(std::initializer_list<int> glyphs) {
    Part p{1, static_cast<int>(glyphs.size())};
    for (const int g : glyphs) p.add({g});
    return p;
}

Part lookup(int type, int flags, Part sub) { return Part{type, flags, 1}.to(std::move(sub)); }

Part single(std::initializer_list<std::pair<int, int>> pairs) {
    Part cover{1, static_cast<int>(pairs.size())}, p{2};
    for (const auto& [from, to] : pairs) cover.add({from});
    p.to(std::move(cover)).add({static_cast<int>(pairs.size())});
    for (const auto& [from, to] : pairs) p.add({to});
    return p;
}

Bytes layout_table(const std::vector<std::pair<const char*, std::vector<int>>>& features, const std::vector<Part>& lookups) {
    Part lang{0, 0xFFFF, static_cast<int>(features.size())}, list{static_cast<int>(features.size())}, all{static_cast<int>(lookups.size())};
    for (size_t i = 0; i < features.size(); ++i) {
        lang.add({static_cast<int>(i)});
        Part feature{0, static_cast<int>(features[i].second.size())};
        for (const int l : features[i].second) feature.add({l});
        list.tag(features[i].first).to(std::move(feature));
    }
    for (const Part& l : lookups) all.to(l);
    return Part{1, 0}.to(Part{1}.tag("arab").to(Part().to(std::move(lang)).add({0}))).to(std::move(list)).to(std::move(all)).bytes();
}

Bytes gsub_table() {
    constexpr int kSkipMarks = 8;
    return layout_table({{"calt", {4}}, {"ccmp", {6}}, {"fina", {2}}, {"init", {0}}, {"liga", {7}}, {"medi", {1}}, {"rlig", {3}}}, {
        lookup(1, 0, single({{kBeh, kBehInit}, {kLam, kLamInit}})),
        lookup(1, 0, single({{kBeh, kBehMedi}, {kLam, kLamMedi}})),
        lookup(1, 0, single({{kBeh, kBehFina}, {kAlef, kAlefFina}, {kReh, kRehFina}})),
        lookup(4, kSkipMarks, Part{1}.to(covers({kLamInit, kLamMedi})).add({2}).to(Part{1}.to(Part{kLamAlef, 2, kAlefFina})).to(Part{1}.to(Part{kLamAlefFina, 2, kAlefFina}))),
        // The last beh after a first one, whatever marks are between them
        lookup(6, kSkipMarks, Part{3, 1}.to(covers({kBehInit})).add({1}).to(covers({kBehFina})).add({0, 1, 0, 5})),
        lookup(1, 0, Part{1}.to(covers({kBehFina})).add({kBehFinaAlt - kBehFina})),
        lookup(2, 0, Part{1}.to(covers({kMadda})).add({1}).to(Part{2, kAlef, kShadda})),
        // From the end: a reh before a reh or one that is low already
        lookup(8, 0, Part{1}.to(covers({kReh})).add({0, 1}).to(covers({kReh, kRehLow})).add({1, kRehLow})),
    });
}

Part anchor(int x, int y) { return Part{1, x, y}; }

Bytes gpos_table() {
    auto marks = [](bool both) { return both ? Part{2, 0}.to(anchor(50, 600)).add({1}).to(anchor(60, 620)) : Part{1, 0}.to(anchor(50, 600)); };
    return layout_table({{"curs", {3}}, {"kern", {4}}, {"mark", {0, 1}}, {"mkmk", {2}}}, {
        lookup(4, 0, Part{1}.to(covers({kFatha, kShadda})).to(covers({kBeh, kAlef, kBehInit, kAlefFina})).add({2}).to(marks(true))
            .to(Part{4}.to(anchor(300, 700)).to(anchor(310, 710)).to(anchor(100, 800)).to(anchor(110, 810)).to(anchor(200, 650)).none().to(anchor(90, 820)).to(anchor(95, 825)))),
        lookup(5, 0, Part{1}.to(covers({kFatha, kShadda})).to(covers({kLamAlef, kLamAlefFina})).add({2}).to(marks(true))
            .to(Part{2}.to(Part{2}.to(anchor(500, 900)).to(anchor(510, 910)).to(anchor(150, 880)).to(anchor(160, 890)))
                .to(Part{2}.to(anchor(520, 920)).none().to(anchor(170, 870)).to(anchor(180, 860))))),
        lookup(6, 0, Part{1}.to(covers({kFatha})).to(covers({kShadda})).add({1}).to(marks(false)).to(Part{1}.to(anchor(70, 900)))),
        lookup(3, 9, Part{1}.to(covers({kBehInit, kBehMedi, kBehFina})).add({3}).none().to(anchor(0, 40)).to(anchor(400, 10)).to(anchor(0, 90)).to(anchor(420, 20)).none()),
        lookup(2, 8, Part{2}.to(covers({kAlef, kReh})).add({4, 0}).to(Part{2, 2, kAlef, kAlef, 1, kReh, kReh, 1}).to(Part{2, 1, kReh, kReh, 1}).add({2, 2, 0, 0, 0, -80})),
    });
}

Bytes gdef_table() {
    return Part{1, 0}.to(Part{2, 4, kBeh, kLam, 1, kFatha, kShadda, 3, kBehInit, kAlefFina, 1, kLamAlef, kLamAlefFina, 2}).add({0, 0, 0}).bytes();
}

Bytes make_font(const std::vector<std::pair<const char*, Bytes>>& layout) {
    const int codes[] = {0x628, 0x627, 0x644, 0x64E, 0x651, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x622, 0x631};
    Part head, hhea, hmtx, maxp{1, 0, kCount}, loca, cmap{0, 1, 3, 10, 0, 12, 12, 0};
    head.words.assign(27, 0);
    head.words[6] = 0x5F0F;
    head.words[7] = 0x3CF5;
    head.words[9] = 1000;
    hhea.words.assign(18, 0);
    hhea.words[0] = 1;
    hhea.words[2] = 800;
    hhea.words[17] = kCount;
    for (int i = 0; i < kCount; ++i) hmtx.add({i == kFatha || i == kShadda ? 100 : 400 + 10 * i, 0});
    maxp.words.resize(16);
    loca.words.assign(kCount + 1, 0);
    int groups = 0;
    for (const int c : codes) groups += c != 0;
    cmap.add({0, 16 + groups * 12, 0, 0, 0, groups});
    for (const int want : {0x622, 0x627, 0x628, 0x631, 0x644, 0x64E, 0x651})
        for (size_t i = 0; i < std::size(codes); ++i) if (codes[i] == want) cmap.add({0, want, 0, want, 0, static_cast<int>(i) + 1});
    std::vector<std::pair<std::string, Bytes>> tables;
    for (const auto& [name, t] : layout) tables.emplace_back(name, t);
    for (const auto& [name, t] : {std::pair{"cmap", &cmap}, {"glyf", &loca}, {"head", &head}, {"hhea", &hhea}, {"hmtx", &hmtx}, {"loca", &loca}, {"maxp", &maxp}}) tables.emplace_back(name, t->bytes());
    Bytes out, data;
    auto u32 = [&](size_t v) { for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>(v >> s)); };
    u32(0x10000);
    u32(tables.size() << 16);
    u32(0);
    for (const auto& [name, t] : tables) {
        out.insert(out.end(), name.begin(), name.end());
        u32(0);
        u32(12 + tables.size() * 16 + data.size());
        u32(t.size());
        data.insert(data.end(), t.begin(), t.end());
        data.resize((data.size() + 3) & ~size_t{3});
    }
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

// Glyphs from left to right with offsets and advances, in the way of hb-shape --no-glyph-names --no-clusters
std::string listed(const std::vector<RunGlyph>& run) {
    std::string out;
    for (size_t i = run.size(); i-- > 0;) {
        out += (out.empty() ? "" : "|") + std::to_string(run[i].gid);
        if (run[i].x || run[i].y) out += "@" + std::to_string(run[i].x) + "," + std::to_string(run[i].y);
        out += "+" + std::to_string(run[i].advance);
    }
    return out;
}

std::string shape(const FontFile& font, const std::u32string& text) {
    enum : uint32_t { kFina = 2, kMedi = 4, kInit = 8 };
    const FontLayoutTables tables = font.layout_tables();
    auto joins = [&](size_t i, int step) { // the letter beside it, marks are looked through
        for (i += static_cast<size_t>(step); i < text.size(); i += static_cast<size_t>(step))
            if (text[i] != 0x64E && text[i] != 0x651) return step > 0 || text[i] == 0x628 || text[i] == 0x644;
        return false;
    };
    std::vector<RunGlyph> run;
    for (size_t i = 0; i < text.size(); ++i) {
        RunGlyph g;
        g.gid = font.glyph_index(text[i]);
        g.from = static_cast<uint32_t>(i);
        g.kind = layout_glyph_kind(tables, g.gid);
        const bool mark = text[i] == 0x64E || text[i] == 0x651, both = text[i] == 0x628 || text[i] == 0x644;
        if (!tables.gdef.n && mark) g.kind = 3;
        if (!mark) g.features |= joins(i, -1) ? (both && joins(i, 1) ? kMedi : kFina) : both && joins(i, 1) ? uint32_t{kInit} : 0u;
        run.push_back(g);
    }
    const LayoutPlan plan = make_layout_plan(tables, font_tag("arab"),
        {{font_tag("ccmp"), 1, 0}, {font_tag("fina"), kFina, 1}, {font_tag("medi"), kMedi, 2}, {font_tag("init"), kInit, 3}, {font_tag("rlig"), 1, 4}, {font_tag("calt"), 1, 5}, {font_tag("liga"), 1, 6}},
        {{font_tag("curs"), 1, 0}, {font_tag("kern"), 1, 0}, {font_tag("mark"), 1, 0}, {font_tag("mkmk"), 1, 0}});
    substitute_glyphs(tables, plan, run);
    for (RunGlyph& g : run) g.advance = static_cast<int32_t>(font.advance(g.gid, 1.0f / font.scale(1.0f)) + 0.5f);
    place_glyphs(tables, plan, run, true);
    return listed(run);
}

// The same for a run that is shaped as text of a page
std::string shape_run(const FontFile& font, const std::u32string& text) {
    std::string bytes;
    for (const char32_t c : text) append_utf8(bytes, c);
    std::vector<RunCharacter> run;
    utf8::joined_forms(bytes.data(), bytes.size(), 0, bytes.size(), [&](size_t, uint32_t c, utf8::JoinedForm form) { run.push_back({c, font.glyph_index(c), form}); });
    std::vector<RunGlyph> glyphs;
    RunShaper().shape(font, {utf8::Script::Arabic, true, true, true}, run, glyphs);
    return listed(glyphs);
}

void test_shaping() {
    const Bytes file = make_font({{"GDEF", gdef_table()}, {"GPOS", gpos_table()}, {"GSUB", gsub_table()}});
    if (const char* to = std::getenv("BRWSR_TEST_FONT_OUT")) // for hb-shape
        std::ofstream(to, std::ios::binary).write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    const auto font = FontFile::load(file);
    CHECK(font != nullptr);
    if (!font) return;
    const std::pair<std::u32string, const char*> cases[] = {
        {U"\u0628", "1+410"},
        {U"\u0628\u0628", "14+540|6+460"},
        {U"\u0628\u0628\u0628", "8+420|7@0,-70+400|6@0,-100+460"},
        {U"\u0628\u064E\u0628", "14+540|4@150,50+0|6+460"},
        {U"\u0628\u0651\u064E\u0628", "14+540|4@20,300+0|5+0|6+460"},
        {U"\u0644\u0627", "12+520"},
        {U"\u0644\u064E\u0627\u064E", "4@100,280+0|4@450,300+0|12+520"},
        {U"\u0628\u0644\u0627", "13+530|6+460"},
        {U"\u0628\u064E\u0644\u0651\u0627\u064E", "4@120,270+0|5+0|13+530|4@150,50+0|6+460"},
        {U"\u0644\u0627\u064E", "4@100,280+0|12+520"},
        {U"\u0622", "5@50,190+0|2+420"},
        {U"\u0622\u064E", "4@70,490+0|5@50,190+0|2+420"},
        {U"\u0628\u0622\u064E", "4@55,505+0|5@35,205+0|11+510|6+460"},
        {U"\u0631\u0631\u0631", "16+560|18+580|18+580"},
        {U"\u0631\u0628", "1+410|16+560"},
        {U"\u0627\u0631", "16+560|2+340"},
        {U"\u0627\u064E\u0631\u0631", "16+560|18+580|4@50,200+0|2+420"},
        {U"\u0628\u0651\u064E\u0644\u064E\u0627\u0651\u064E", "4@140,540+0|5@120,240+0|4@470,320+0|13+530|4@20,300+0|5+0|6+460"},
        {U"\u0644\u0644\u0627", "13+530|9+490"},
    };
    for (const auto& [text, want] : cases) {
        for (const std::string& got : {shape(*font, text), shape_run(*font, text)}) {
            CHECK(got == want);
            if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
        }
    }
}

// Any damage to the tables ends without a crash and without endless work
void test_damaged_tables() {
    Bytes tables[] = {gdef_table(), gpos_table(), gsub_table()};
    uint32_t random = 1;
    size_t glyphs = 0;
    for (int round = 0; round < 3000; ++round) {
        Bytes t[3] = {tables[0], tables[1], tables[2]};
        for (int i = 0; i < 1 + round % 4; ++i) {
            random = random * 1664525 + 1013904223;
            Bytes& b = t[random >> 8 & 1 ? 2 : 1];
            b[(random >> 10) % b.size()] = static_cast<uint8_t>(round & 1 ? random >> 24 : random >> 30);
        }
        if (round % 7 == 0) t[2].resize(t[2].size() / 2);
        const auto font = FontFile::load(make_font({{"GDEF", t[0]}, {"GPOS", t[1]}, {"GSUB", t[2]}}));
        if (font) glyphs = std::max(glyphs, shape(*font, U"\u0628\u064E\u0628\u0651\u064E\u0644\u0627\u0622\u0631\u0631").size());
    }
    CHECK(glyphs > 0);
    // A lookup that calls itself and grows the run
    const Bytes loop = layout_table({{"ccmp", {0}}}, {lookup(5, 0, Part{3, 1, 2}.to(covers({kBeh})).add({0, 1, 0, 0})), lookup(2, 0, Part{1}.to(covers({kBeh})).add({1}).to(Part{3, kBeh, kBeh, kBeh}))});
    const auto font = FontFile::load(make_font({{"GSUB", loop}}));
    CHECK(font && shape(*font, std::u32string(200, U'\u0628')).size() < 1000000);
}

} // namespace

void run_font_layout_tests() {
    test_shaping();
    test_damaged_tables();
}
