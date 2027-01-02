// Tests for font files, @font-face matching and loading
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/str.h"
#include "css/css.h"
#include "gfx/font.h"
#include "layout/field_text.h"
#include "gfx/font_file.h"
#include "gfx/image.h"
#include "gfx/svg.h"
#include "gfx/system_fonts.h"
#include "file_server.h"

#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

void run_font_tests();
void run_font_layout_tests();
extern int g_font_pass, g_font_fail;
int g_font_pass = 0, g_font_fail = 0;

namespace {

using namespace brwsr;

#define CHECK(cond) do { \
    if (cond) { ++g_font_pass; } \
    else { ++g_font_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

using Bytes = std::vector<uint8_t>;

void u8(Bytes& b, int v) { b.push_back(static_cast<uint8_t>(v)); }
void u16(Bytes& b, int v) { u8(b, v >> 8); u8(b, v); }
void u32(Bytes& b, uint32_t v) { u16(b, static_cast<int>(v >> 16)); u16(b, static_cast<int>(v & 0xFFFFu)); }
void add(Bytes& b, const Bytes& o) { b.insert(b.end(), o.begin(), o.end()); }

// A rectangle from the base line at the origin
struct Glyph { uint32_t cp; int advance, width, height; };

struct FontOptions {
    int ascent = 800, descent = -200;
    bool cff = false;
    bool variable = false; // wght 100 to 900, the heaviest is 200 units wider
    const char* axis = "wght";
    int low = 100, middle = 400, high = 900;
    bool wide_low = false; // the lowest is the wide one
    bool avar = false;     // half way to the heaviest is a quarter
    Bytes gpos = {};
    Bytes gsub = {};
    Bytes colr = {}, cpal = {};
    int mac_style = 0; // 1 bold, 2 italic
    int average = 0, most = 0; // widths of its characters
};

Bytes cff_index(const std::vector<Bytes>& items) {
    Bytes b;
    u16(b, static_cast<int>(items.size()));
    if (items.empty()) return b;
    u8(b, 2);
    int off = 1;
    for (const Bytes& i : items) { u16(b, off); off += static_cast<int>(i.size()); }
    u16(b, off);
    for (const Bytes& i : items) add(b, i);
    return b;
}

Bytes cff_table(const std::vector<Glyph>& glyphs) {
    auto num = [](Bytes& b, int v) { u8(b, 28); u16(b, v); };
    Bytes subr; // the rest of a rectangle: height, -width hlineto
    u8(subr, 6);
    u8(subr, 11);
    std::vector<Bytes> chars;
    for (size_t i = 0; i <= glyphs.size(); ++i) {
        const Glyph g = i ? glyphs[i - 1] : Glyph{0, 0, 10, 10};
        Bytes c;
        num(c, g.advance); // width
        num(c, 0);
        u8(c, 22); // 0 hmoveto
        num(c, g.width);
        num(c, g.height);
        num(c, -g.width);
        num(c, -107);
        u8(c, 29); // callgsubr 0
        u8(c, 14);
        chars.push_back(std::move(c));
    }
    Bytes head;
    for (const int v : {1, 0, 4, 2}) u8(head, v);
    add(head, cff_index({{'F'}}));
    Bytes tail = cff_index({});
    add(tail, cff_index({subr}));
    const size_t dict_size = 5 + 1, at = head.size() + cff_index({Bytes(dict_size)}).size() + tail.size();
    Bytes dict;
    u8(dict, 29);
    u32(dict, static_cast<uint32_t>(at));
    u8(dict, 17);
    add(head, cff_index({dict}));
    add(head, tail);
    add(head, cff_index(chars));
    return head;
}

Bytes make_font(const std::vector<Glyph>& glyphs, const FontOptions& opt = {}) {
    const int count = static_cast<int>(glyphs.size()) + 1;
    Bytes head(54), hhea(36), hmtx, maxp, cmap, glyf, loca;
    head[18] = 1000 >> 8;
    head[19] = 1000 & 255;
    head[51] = 1; // long offsets
    head[45] = static_cast<uint8_t>(opt.mac_style);
    auto put = [](Bytes& b, size_t at, int v) { b[at] = static_cast<uint8_t>(v >> 8); b[at + 1] = static_cast<uint8_t>(v); };
    put(head, 40, opt.most);
    put(hhea, 4, opt.ascent);
    put(hhea, 6, opt.descent);
    put(hhea, 34, count);
    u32(maxp, 0x00010000u);
    u16(maxp, count);
    maxp.resize(32);
    u32(loca, 0);
    u16(hmtx, 500);
    u16(hmtx, 0);
    u32(loca, 0);
    for (const Glyph& g : glyphs) {
        u16(hmtx, g.advance);
        u16(hmtx, 0);
        if (g.width) {
            for (const int v : {1, 0, 0, g.width, g.height, 3, 0}) u16(glyf, v); // one contour, bounds, last point, no instructions
            for (int i = 0; i < 4; ++i) u8(glyf, 1);
            for (const int v : {0, g.width, 0, -g.width, 0, 0, g.height, 0}) u16(glyf, v);
        }
        u32(loca, static_cast<uint32_t>(glyf.size()));
    }
    for (const int v : {0, 1, 3, 10, 0, 12, 12, 0}) u16(cmap, v);
    u32(cmap, static_cast<uint32_t>(16 + glyphs.size() * 12));
    u32(cmap, 0);
    u32(cmap, static_cast<uint32_t>(glyphs.size()));
    for (size_t i = 0; i < glyphs.size(); ++i) { u32(cmap, glyphs[i].cp); u32(cmap, glyphs[i].cp); u32(cmap, static_cast<uint32_t>(i + 1)); }

    std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"maxp", maxp}};
    if (opt.cff) {
        tables.push_back({"CFF ", cff_table(glyphs)});
    } else {
        tables.push_back({"glyf", glyf});
        tables.push_back({"loca", loca});
    }
    if (opt.variable) {
        Bytes fvar, gvar, data;
        for (const int v : {1, 0, 16, 2, 1, 20, 0, 8}) u16(fvar, v);
        for (int i = 0; i < 4; ++i) u8(fvar, opt.axis[i]);
        for (const int v : {opt.low, 0, opt.middle, 0, opt.high, 0, 0, 256}) u16(fvar, v);
        // The lower right corner and the advance move, the upper right corner follows
        for (const int v : {1, 10, 14, 0xA000, opt.wide_low ? -0x4000 : 0x4000}) u16(data, v);
        for (const int v : {3, 2, 0, 1, 4, 0x42, 0, 0, 0, 200, 0, 200, 0x82}) u8(data, v);
        u8(data, 0);
        for (const int v : {1, 0, 1, 0, 0, 0, count, 1}) u16(gvar, v);
        u32(gvar, static_cast<uint32_t>(20 + (count + 1) * 4));
        u32(gvar, 0);
        for (int i = 0; i < count; ++i) u32(gvar, static_cast<uint32_t>(static_cast<size_t>(i) * data.size()));
        for (int i = 1; i < count; ++i) add(gvar, data);
        tables.push_back({"fvar", fvar});
        tables.push_back({"gvar", gvar});
    }
    if (opt.average) tables.push_back({"OS/2", {0, 0, static_cast<uint8_t>(opt.average >> 8), static_cast<uint8_t>(opt.average)}});
    if (!opt.gpos.empty()) tables.push_back({"GPOS", opt.gpos});
    if (!opt.gsub.empty()) tables.push_back({"GSUB", opt.gsub});
    if (!opt.colr.empty()) tables.insert(tables.begin(), {"COLR", opt.colr});
    if (!opt.cpal.empty()) tables.insert(tables.begin(), {"CPAL", opt.cpal});
    if (opt.avar) {
        Bytes avar;
        for (const int v : {1, 0, 0, 1, 4, -0x4000, -0x4000, 0, 0, 0x2000, 0x1000, 0x4000, 0x4000}) u16(avar, v);
        tables.push_back({"avar", avar});
    }
    Bytes out;
    u32(out, opt.cff ? 0x4F54544Fu : 0x00010000u);
    u16(out, static_cast<int>(tables.size()));
    out.resize(12);
    size_t at = 12 + tables.size() * 16;
    for (const auto& [name, t] : tables) {
        out.insert(out.end(), name.begin(), name.end());
        u32(out, 0);
        u32(out, static_cast<uint32_t>(at));
        u32(out, static_cast<uint32_t>(t.size()));
        at += (t.size() + 3) & ~size_t{3};
    }
    for (const auto& [name, t] : tables) { add(out, t); out.resize((out.size() + 3) & ~size_t{3}); }
    return out;
}

std::string data_url(const Bytes& b) {
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string s = "data:font/ttf;base64,";
    for (size_t i = 0; i < b.size(); i += 3) {
        const uint32_t v = static_cast<uint32_t>(b[i]) << 16 | (i + 1 < b.size() ? b[i + 1] : 0u) << 8 | (i + 2 < b.size() ? b[i + 2] : 0u);
        for (size_t k = 0; k < 4; ++k) s += k <= b.size() - i ? kDigits[v >> (18 - 6 * k) & 63] : '=';
    }
    return s;
}

bool near(float a, float b, float tol = 0.02f) {
    if (std::fabs(a - b) <= tol) return true;
    std::fprintf(stderr, "  got %g want %g\n", static_cast<double>(a), static_cast<double>(b));
    return false;
}

// Sum of the coverage in pixels
float ink(const GlyphBitmap& g) {
    float sum = 0.0f;
    for (const uint8_t a : g.alpha) sum += static_cast<float>(a) / 255.0f;
    return sum;
}

void test_font_file() {
    const std::vector<Glyph> glyphs = {{'A', 700, 600, 800}, {'B', 500, 400, 400}, {0x1F600, 1000, 1000, 1000}, {' ', 300, 0, 0}};
    for (const bool cff : {false, true}) {
        FontOptions opt;
        opt.cff = cff;
        opt.ascent = 1200; // the size is that of the em, not of ascent and descent
        opt.descent = -400;
        const auto f = FontFile::load(make_font(glyphs, opt));
        CHECK(f != nullptr);
        if (!f) continue;
        CHECK(f->glyph_index('A') == 1 && f->glyph_index(0x1F600) == 3 && f->glyph_index('C') == 0);
        CHECK(near(f->advance(1, 20.0f), 14.0f) && near(f->advance(1, 14.4f), 10.08f));
        CHECK(!f->instance(700.0f, false, 20.0f));
        float a = 0.0f, d = 0.0f, gap = 1.0f;
        f->vmetrics(20.0f, a, d, gap);
        CHECK(near(a, 24.0f) && near(d, 8.0f) && near(gap, 0.0f));
        GlyphBitmap g;
        f->rasterize(1, 20.0f, {}, g);
        CHECK(g.width == 12 && g.height == 16 && g.bearing_x == 0 && g.bearing_y == 16 && near(ink(g), 192.0f, 0.1f));
        f->rasterize(1, 20.0f, {true, false}, g);
        CHECK(g.advance == 14.0f && ink(g) > 200.0f && ink(g) < 240.0f); // bold
        f->rasterize(1, 20.0f, {false, true}, g);
        CHECK(g.width == 16 && near(ink(g), 192.0f, 1.0f)); // slanted by a quarter of the height
        f->rasterize(4, 20.0f, {}, g);
        CHECK(g.alpha.empty() && near(g.advance, 6.0f));
        f->rasterize(9999, 20.0f, {}, g);
        CHECK(g.alpha.empty());
    }
}

void test_variable_font() {
    FontOptions opt;
    opt.variable = true;
    const std::vector<Glyph> glyphs = {{'A', 700, 600, 800}};
    const auto f = FontFile::load(make_font(glyphs, opt));
    CHECK(f && f->has_axis("wght") && !f->has_axis("opsz"));
    if (!f) return;
    const struct { float weight, width; } steps[] = {{400, 60}, {900, 80}, {650, 70}, {100, 60}, {1000, 80}};
    for (const auto& s : steps) {
        const auto i = f->instance(s.weight, false, 100.0f);
        CHECK(i != nullptr);
        if (!i) continue;
        GlyphBitmap g;
        i->rasterize(1, 100.0f, {}, g);
        CHECK(near(i->advance(1, 100.0f), s.width + 10.0f) && near(ink(g), s.width * 80.0f, 2.0f));
    }
    opt.avar = true;
    const auto bent = FontFile::load(make_font(glyphs, opt));
    const auto half = bent ? bent->instance(650.0f, false, 100.0f) : nullptr;
    CHECK(half && near(half->advance(1, 100.0f), 75.0f));
}

// Whatever is broken in a file, it must be read safely.
void test_damaged_fonts() {
    uint32_t seed = 0x12345678u;
    auto next = [&] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    size_t loaded = 0;
    for (const int kind : {0, 1, 2}) {
        FontOptions opt;
        opt.cff = kind == 1;
        opt.variable = opt.avar = kind == 2;
        const Bytes good = make_font({{'A', 700, 600, 800}, {'B', 500, 400, 400}}, opt);
        for (size_t round = 0; round < 3000; ++round) {
            Bytes bad = good;
            if (round % 4 == 0) bad.resize(next() % bad.size());
            else for (uint32_t k = next() % 4u + 1u; k; --k) bad[next() % bad.size()] = static_cast<uint8_t>(next());
            auto f = FontFile::load(std::move(bad));
            if (!f) continue;
            ++loaded;
            if (auto v = f->instance(800.0f, true, 20.0f)) f = v;
            GlyphBitmap g;
            for (const uint32_t gid : {0u, 1u, f->glyph_index('B'), 65535u}) f->rasterize(gid, 20.0f, {round % 2 == 0, round % 3 == 0}, g);
        }
    }
    CHECK(loaded > 3000);
}

void test_font_face_rules() {
    const auto sheet = parse_css(R"CSS(
        @font-face { font-family: "Two  Words"; font-weight: 100 900; font-stretch: 75% 125%; font-style: oblique 0deg 12deg;
                     unicode-range: U+0-7F, u+4??, U+1F600; src: local("X"), url(a.eot), url("b.svg#i") format("svg"), url('c,d.woff2') format("woff2-variations"), url(e.ttf); }
        @font-face { font-family: b; font-weight: bold; font-style: italic; src: url(old.eot); src: url(x.bin) format('embedded-opentype'), url(y) format(woff), url(data:font/woff2;base64,AA,BB) }
        @font-face { font-family: c; src: url(c); unicode-range: U+110000-2 }
        @font-face { font-family: d; src: local(d) }
    )CSS", 800, 600);
    CHECK(sheet.font_faces.size() == 4);
    if (sheet.font_faces.size() != 4) return;
    const auto& a = sheet.font_faces[0];
    CHECK(a.family == "two words" && a.weight_min == 100.0f && a.weight_max == 900.0f && a.stretch_min == 75.0f && a.stretch_max == 125.0f);
    CHECK(a.italic && a.upright);
    CHECK((a.ranges == std::vector<std::pair<uint32_t, uint32_t>>{{0, 0x7F}, {0x400, 0x4FF}, {0x1F600, 0x1F600}}));
    CHECK((a.srcs == std::vector<std::string>{"=x", "c,d.woff2", "e.ttf"}));
    const auto& b = sheet.font_faces[1];
    CHECK(b.weight_min == 700.0f && b.weight_max == 700.0f && b.italic && !b.upright && b.ranges.empty());
    CHECK((b.srcs == std::vector<std::string>{"y", "data:font/woff2;base64,AA,BB"}) && b.src_url == "y");
    CHECK(sheet.font_faces[2].ranges.empty() && sheet.font_faces[2].weight_min == 400.0f);
    CHECK(sheet.font_faces[3].srcs == std::vector<std::string>{"=d"});
}

FontFaceDecl decl(float weight, std::vector<std::string> urls, std::vector<std::pair<uint32_t, uint32_t>> ranges = {}, bool italic = false) {
    FontFaceDecl d;
    d.family = "f";
    d.weight_min = d.weight_max = weight;
    d.italic = italic;
    d.upright = !italic;
    d.urls = std::move(urls);
    d.ranges = std::move(ranges);
    return d;
}

void test_font_loading() {
    const auto list = make_font_family_list({"f"});
    auto width = [&](FontEngine& e, const char* text, int weight = 400, bool italic = false) {
        return e.measure_text(text, FontFamily::Sans, 100.0f, weight, italic, list.get());
    };
    auto font = [](int advance) {
        const Bytes b = make_font({{'A', advance, advance, 800}, {'B', advance, advance, 800}, {' ', advance, 0, 0}});
        return FontEngine::prepare_font(b.data(), b.size());
    };
    using Urls = std::vector<std::string>;
    {
        FontEngine e;
        const float system = width(e, "A");
        e.declare_fonts({decl(400, {"latin"}, {{0x20, 0x41}}), decl(400, {"rest"}, {{0x42, 0xFFFF}}), decl(700, {"bold"})});
        CHECK(!e.wants_fonts());
        CHECK(near(width(e, "A"), system) && (e.take_wanted_fonts() == Urls{"latin"}));
        CHECK(!e.wants_fonts() && !e.has_web_font("f"));
        e.finish_font("latin", font(1000));
        CHECK(near(width(e, "A"), 100.0f) && !e.wants_fonts() && e.has_web_font("f"));
        // The second part has the same style and does not replace the first
        width(e, "AB");
        CHECK((e.take_wanted_fonts() == Urls{"rest"}));
        e.finish_font("rest", font(500));
        CHECK(near(width(e, "AB"), 150.0f) && near(width(e, "BAB"), 200.0f));
        // Files that are loaded are kept when the sheets change
        e.declare_fonts({decl(700, {"bold"}), decl(400, {"latin"})});
        CHECK(near(width(e, "AB"), 200.0f) && !e.wants_fonts());
        e.declare_fonts({});
        CHECK(near(width(e, "A"), system) && !e.has_web_font("f"));
    }
    {
        // Weights: 500 looks at 400 first, 600 upwards, 300 downwards
        FontEngine e;
        e.declare_fonts({decl(200, {"200"}), decl(400, {"400"}), decl(800, {"800"}), decl(400, {"400i"}, {}, true)});
        const struct { int weight; bool italic; const char* url; int advance; } uses[] = {
            {500, false, "400", 400}, {600, false, "800", 800}, {300, false, "200", 200}, {900, true, "400i", 450}, {450, false, "400", 400}, {700, false, "800", 800}};
        for (const auto& u : uses) {
            width(e, "A", u.weight, u.italic);
            for (const std::string& url : e.take_wanted_fonts()) { CHECK(url == u.url); e.finish_font(url, font(u.advance)); }
            CHECK(near(width(e, "A", u.weight, u.italic), static_cast<float>(u.advance) / 10.0f));
        }
        CHECK(e.loaded_web_font_count() == 4);
    }
    {
        // The next source follows a broken one, and a failed face leaves the text to the next family
        FontEngine e;
        const float system = width(e, "A");
        e.declare_fonts({decl(400, {"one", "two", "three"})});
        width(e, "A");
        CHECK((e.take_wanted_fonts() == Urls{"one"}));
        e.finish_font("one", nullptr);
        CHECK(e.wants_fonts() && (e.take_wanted_fonts() == Urls{"two"}));
        e.finish_font("two", font(900));
        CHECK(near(width(e, "A"), 90.0f));
        e.declare_fonts({decl(400, {"x"})});
        width(e, "A");
        CHECK((e.take_wanted_fonts() == Urls{"x"}));
        e.cancel_font_loads();
        width(e, "A");
        CHECK((e.take_wanted_fonts() == Urls{"x"}));
        e.finish_font("x", nullptr);
        CHECK(near(width(e, "A"), system) && !e.wants_fonts());
        const Bytes junk(100, 7);
        CHECK(!FontEngine::prepare_font(junk.data(), junk.size()));
    }
}

// Text whose characters are in fonts that no rule names, only if the computer has such fonts
void test_fallback_fonts() {
    FontEngine e;
    {
        // An installed family is used by its name, and the usual names stand for fonts with the same widths
        SystemFont a, b;
        a.families = {"liberation sans"};
        b.families = {"arimo", "times"};
        const std::vector<SystemFont> fonts{a, b};
        const FontFamilies f = font_families(fonts);
        CHECK(f.at("arial").front() == &fonts[0] && f.at("helvetica").front() == &fonts[0] && f.at("times").front() == &fonts[1]);
        CHECK(!f.count("courier") && !f.count("inter"));
    }
    for (const SystemFont& f : system_fonts()) {
        if (!f.mono || f.italic || f.families.empty() || !f.has('i') || !f.has('W')) continue;
        const auto list = make_font_family_list({"no such font", f.families[0]});
        CHECK(near(e.measure_text("iiii", FontFamily::Sans, 50.0f, f.weight, false, list.get()), e.measure_text("WWWW", FontFamily::Sans, 50.0f, f.weight, false, list.get())));
        break;
    }
    auto shape = [&](const char* text) { return e.shape_text(text, FontFamily::Sans, 32.0f, 400, false); };
    auto glyph = [&](const ShapedGlyph& g) { return e.glyph_shared(g.codepoint, FontFamily::Sans, 32.0f, 400, false); };
    const SystemFont* cjk = find_system_font(system_fonts(), 0x4E2D, 400, false, false);
    if (cjk) {
        CHECK(cjk->has(0x4E2D) && !cjk->color);
        const auto a = shape("\u4E2D\u6587"); // two different pictures, one em wide
        CHECK(a.size() == 2 && near(a[1].x, 32.0f, 0.1f) && glyph(a[0])->alpha != glyph(a[1])->alpha && ink(*glyph(a[0])) > 50.0f);
    }
    if (!find_system_font(system_fonts(), 0x1F600, 400, false, true)) return;
    const auto face = shape("\U0001F600");
    CHECK(face.size() == 1);
    const auto g = glyph(face[0]);
    CHECK(g->color && g->color->width == g->width && g->width > 28 && g->width < 48);
    if (g->color) {
        const uint8_t* mid = g->color->rgba.data() + (static_cast<size_t>(g->height / 4) * static_cast<size_t>(g->width) + static_cast<size_t>(g->width / 2)) * 4u;
        CHECK(mid[0] > 200 && mid[1] > 130 && mid[2] < 140 && mid[3] == 255); // yellow
    }
    // One picture each: flag, family, skin colour, key, heart in emoji style
    const char* joined[] = {"\U0001F1E9\U0001F1EA", "\U0001F468\u200D\U0001F469\u200D\U0001F467", "\U0001F44D\U0001F3FD", "1\uFE0F\u20E3", "\u2764\uFE0F"};
    for (const char* s : joined) {
        const auto t = shape((std::string("a") + s + "b").c_str());
        CHECK(t.size() == 3 && glyph(t[1])->color && near(t[1].advance, face[0].advance));
        CHECK(near(e.measure_text(s, FontFamily::Sans, 32.0f, 400, false), face[0].advance));
    }
    CHECK(glyph(shape(joined[0])[0])->alpha != glyph(shape("\U0001F1EB\U0001F1F7")[0])->alpha || shape(joined[0])[0].codepoint != shape("\U0001F1EB\U0001F1F7")[0].codepoint);
    // Text style, and parts that do not belong together
    CHECK(!glyph(shape("\u231A\uFE0E")[0])->color && glyph(shape("\u231A")[0])->color && !glyph(shape("\u2764")[0])->color);
    const auto apart = shape("\U0001F600\u200D\U0001F600");
    CHECK(apart.size() == 3 && near(apart[1].advance, 0.0f) && glyph(apart[1])->alpha.empty() && near(apart[2].x, face[0].advance));

    Browser b(200, 200, true);
    b.load_html("<!DOCTYPE html><body style='margin:0;font:100px/120px sans-serif;color:#00f'>\U0001F7E5", Url{});
    b.render_software();
    const auto& sw = b.software_renderer();
    const uint8_t* p = sw.pixels() + (static_cast<size_t>(60) * sw.width() + 60u) * 4u;
    CHECK(p[0] > 180 && p[1] < 100 && p[2] < 100); // a red square, not blue
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Runs in a font that has joined letters only as the old characters, and where their letters are
void test_runs() {
    FontEngine e;
    // beh: alone, at the end, at the start, in the middle; lam with alef; a letter of Hebrew, a mark
    const Bytes b = make_font({{' ', 250, 0, 0}, {'(', 300, 300, 800}, {')', 350, 300, 800}, {'A', 1000, 800, 800}, {0x301, 400, 200, 900}, {0x5D0, 600, 600, 800},
                               {0x627, 200, 100, 800}, {0x628, 900, 100, 800}, {0x644, 800, 100, 800}, {0xFE8F, 910, 100, 800}, {0xFE90, 920, 100, 800},
                               {0xFE91, 410, 100, 800}, {0xFE92, 420, 100, 800}, {0xFEFB, 500, 100, 800}});
    CHECK(e.register_web_font("runs", 400, false, b.data(), b.size()));
    const auto list = make_font_family_list({"runs"});
    const TextFlow right{TextDirection::Rtl}, left{TextDirection::Ltr};
    const auto width = [&](std::string_view text, TextFlow flow) { return e.measure_text(text, FontFamily::Sans, 100.0f, 400, false, list.get(), flow); };
    CHECK(near(width("\u0628", right), 91) && near(width("\u0628\u0628", right), 41 + 92) && near(width("\u0628\u0628\u0628", {}), 41 + 42 + 92));
    CHECK(near(width("\u0628", {TextDirection::Rtl, false, true}), 41) && near(width("\u0628", {TextDirection::Rtl, true, true}), 42) && near(width("\u0628", {TextDirection::Rtl, true, false}), 92));
    CHECK(near(width("\u0628\u200C\u0628", right), 91 + 91)); // the non-joiner
    CHECK(near(width("\u0644\u0627", right), 50) && near(width("\u0644\u0627\u0628", right), 50 + 91));
    CHECK(near(width("A\u0301", left), 100)); // a mark is as wide as nothing

    const std::string word = "\u0628\u0628 \u0628";
    const TextFlow a = text_flow(word, 0, 2, true), c = text_flow(word, 2, 4, true), d = text_flow(word, 5, 7, true);
    CHECK(a == (TextFlow{TextDirection::Rtl, false, true}) && c == (TextFlow{TextDirection::Rtl, true, false}) && d == right && text_flow("ab", 0, 1, false) == left);

    // A (beh beh) A, where the part in the middle goes to the left: 100 | 92 41 | 100
    const auto at = [&](TextFlow flow, TextSpacing spacing = {}) { return TextFont{FontFamily::Sans, 100.0f, 400, false, list.get(), spacing, flow}; };
    const std::string_view mixed = "A\u0628\u0628A";
    CHECK(near(e.text_x(mixed, 0, at({})), 0) && near(e.text_x(mixed, 1, at({})), 233) && near(e.text_x(mixed, 3, at({})), 192) && near(e.text_x(mixed, 5, at({})), 233) && near(e.text_x(mixed, 6, at({})), 333));
    CHECK(e.text_at(mixed, 220, at({})) == 1 && e.text_at(mixed, 195, at({})) == 3 && e.text_at(mixed, 110, at({})) == 5 && e.text_at(mixed, 110, at({}), true) == 3 && e.text_at(mixed, -5, at({})) == 0 && e.text_at(mixed, 999, at({})) == 6);
    const auto parts = e.text_parts(mixed, 0, 3, at({}));
    CHECK(parts.size() == 2 && near(parts[0].first, 0) && near(parts[0].second, 100) && near(parts[1].first, 192) && near(parts[1].second, 233));
    CHECK(e.text_parts(mixed, 0, 6, at({})).size() == 1);
    // Two letters in one glyph share it
    CHECK(near(e.text_x("\u0644\u0627", 2, at(right)), 25) && near(e.text_x("\u0644\u0627", 4, at(right)), 0) && near(e.text_x("\u0644\u0627", 0, at(right)), 50));

    // Spaces between letters as readers see them, and none between joined ones
    const TextSpacing wide{10, 5};
    CHECK(near(wide.of("A\u0301A"), 20) && near(wide.of("A A"), 35) && near(wide.of("\u0628\u0628"), 0) && near(wide.of("\u05D0\u05D0"), 20) && near(wide.of("\U0001F468\u200D\U0001F469"), 10));
    CHECK(near(e.text_x("A\u0301A", 3, at(left, wide)), 110) && near(e.text_x("\u05D0\u05D0", 2, at(right, wide)), 70));

    // A mark without rules is in the middle of its letter
    const auto marked = e.shape_text("A\u0301", FontFamily::Sans, 100.0f, 400, false, list.get(), left);
    CHECK(marked.size() == 2 && near(marked[1].x + marked[1].dx, 30) && marked[1].advance == 0.0f);
    // Brackets are mirrored with their widths
    const auto run = e.shape_text("\u05D0(", FontFamily::Sans, 100.0f, 400, false, list.get(), right);
    CHECK(run.size() == 2 && run[0].codepoint == ')' && near(run[1].x, 35) && run[0].at == 2);
}

// Places of letters in mixed text on a page: a range, a field, a click
void test_runs_on_page() {
    // A beh beh A: 20 | 18.4 8.2 | 20 pixels
    const Bytes font = make_font({{' ', 250, 0, 0}, {'A', 1000, 800, 800}, {0x628, 900, 100, 800}, {0xFE8F, 910, 100, 800}, {0xFE90, 920, 100, 800}, {0xFE91, 410, 100, 800}, {0xFE92, 420, 100, 800}});
    Browser b(300, 200, true);
    b.load_html("<!doctype html><meta charset=utf-8><style>@font-face{font-family:R;src:url(" + data_url(font) + ")}body{margin:0;font:20px/30px R}input{display:block;border:0;padding:0;width:200px;font:inherit}</style>"
                "<p id=p style='margin:0;white-space:pre'>A\u0628\u0628A</p><input id=f value='A\u0628\u0628A'><input id=r dir=rtl value='A\u0628\u0628'>", Url::parse("https://runs.test/"));
    for (int i = 0; i < 5; ++i) b.update();
    std::string out, err;
    b.js_engine().eval(R"JS((() => { const t = p.firstChild, r = document.createRange(), rects = (a, b) => { r.setStart(t, a); r.setEnd(t, b); return [...r.getClientRects()].map(q => q.left.toFixed(1) + '+' + q.width.toFixed(1)).join('|') };
        return [rects(0, 4), rects(0, 2), rects(1, 2), rects(2, 3), rects(2, 4)].join(' ') })())JS", &out, &err);
    const std::string want = "0.0+20.0|20.0+26.6|46.6+20.0 0.0+20.0|38.4+8.2 38.4+8.2 20.0+18.4 20.0+18.4|46.6+20.0";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", out.c_str(), err.c_str(), want.c_str());

    const Node* f = b.document()->get_element_by_id("f");
    const LayoutBox* box = b.layout_root()->find_box(f);
    CHECK(box != nullptr);
    if (!box) return;
    FontEngine fonts;
    CHECK(fonts.register_web_font("r", 400, false, font.data(), font.size()));
    const FieldText text(*f, box->style, fonts, 200);
    for (const auto& [at, x] : {std::pair<size_t, float>{0, 0}, {1, 46.6f}, {3, 38.4f}, {5, 46.6f}, {6, 66.6f}}) CHECK(near(text.x_of(at), x, 0.1f));
    CHECK(text.position_in(0, 22) == 5 && text.position_in(0, 36) == 3 && text.position_in(0, 45) == 1 && text.position_in(0, 64) == 6 && text.position_in(0, 150) == 6 && text.position_in(0, 2) == 0);
    const auto marks = text.marks(0, 3);
    CHECK(marks.size() == 2 && near(marks[0].w, 20, 0.1f) && near(marks[1].x, 38.4f, 0.1f) && near(marks[1].w, 8.2f, 0.1f));
    ComputedStyle right = box->style;
    right.direction = Direction::Rtl;
    const FieldText turned(*b.document()->get_element_by_id("r"), right, fonts, 200);
    CHECK(turned.flow(0).direction == TextDirection::FromRight && near(turned.x_of(5) - turned.lines[0].x, 0, 0.1f) && near(turned.x_of(1) - turned.lines[0].x, 26.6f, 0.1f));
}

void test_fonts_on_page() {
    const std::vector<Glyph> box = {{'A', 1000, 1000, 800}, {'B', 300, 300, 800}};
    FontOptions variable;
    variable.variable = true;
    std::string css;
    // Rules that no text uses do not keep others from being loaded
    for (int i = 0; i < 12; ++i)
        css += "@font-face{font-family:U" + std::to_string(i) + ";src:url(" + data_url(make_font({{'A', 100 + i, 100, 100}})) + ")}";
    css += "@font-face{font-family:P;unicode-range:U+41;src:url(" + data_url(make_font(box)) + ")}";
    css += "@font-face{font-family:P;unicode-range:U+42-5A;src:url(" + data_url(make_font({{'A', 500, 500, 800}, {'B', 700, 700, 800}})) + ")}";
    css += "@font-face{font-family:V;font-weight:100 900;src:local(\xE2\x98\xBA),url(data:font/woff2;base64,AAAA)format(\"woff2\"),url(" + data_url(make_font({{'A', 700, 600, 800}}, variable)) +
           ")format(\"truetype\")}";
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>" + css + "body{margin:0;font-size:100px;line-height:100px}</style>"
                "<div><b id=p style='font-weight:400;font-family:P'>AB</b></div><div><b id=v style='font-weight:900;font-family:V'>A</b></div>", Url{});
    b.render_software();
    const auto& sw = b.software_renderer();
    auto dark = [&](int x, int y) { return sw.pixels()[(static_cast<size_t>(y) * sw.width() + static_cast<size_t>(x)) * 4u] < 60; };
    CHECK(dark(50, 40) && dark(98, 40) && dark(165, 40) && !dark(180, 40) && dark(78, 140) && !dark(84, 140));
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Without a generic family the standard font stands in, not that of the parent
void test_standard_font() {
    Browser b(300, 200, true);
    b.load_html("<!DOCTYPE html><style>span{font-size:40px}</style><body style='font-family:monospace'><span id=a style='font-family:none such'>iiii</span><br>"
                "<span id=b style='font-family:serif'>iiii</span><br><span id=c style='font-family:none such,monospace'>iiii</span><br><span id=d>iiii</span>", Url{});
    b.render_software();
    auto width = [&](const char* id) {
        std::string out;
        b.js_engine().eval(std::string("document.getElementById('") + id + "').getBoundingClientRect().width", &out);
        return std::atof(out.c_str());
    };
    if (b.js_engine().available()) CHECK(width("a") > 0.0 && width("a") == width("b") && width("c") == width("d") && width("a") != width("d"));
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// size-adjust and the metrics of a rule, in Chromium: of the changed size, with half of the line gap above
void test_font_overrides() {
    const std::string url = data_url(make_font({{'A', 1000, 1000, 800}}));
    const std::pair<const char*, const char*> rules[] = {
        {"", "80/40/32/80/32/8"}, {"size-adjust:150%", "120/60/48/120/48/12"}, {"ascent-override:120%", "80/56/48/80/48/8"}, {"descent-override:50%", "80/52/32/80/32/20"},
        {"line-gap-override:50%", "80/60/42/80/32/8"}, {"size-adjust:150%;ascent-override:100%;descent-override:20%;line-gap-override:10%", "120/78/63/120/60/12"},
        {"size-adjust:0%", "0/0/0/0/0/0"}, {"size-adjust:-50%;ascent-override:-10%;line-gap-override:5px", "80/40/32/80/32/8"}, {"ascent-override:200%;ascent-override:normal", "80/40/32/80/32/8"}};
    std::string css, rows;
    for (size_t i = 0; i < std::size(rules); ++i) {
        css += "@font-face{font-family:f" + std::to_string(i) + ";src:url(" + url + ");" + rules[i].first + "}";
        rows += "<div style='font-family:f" + std::to_string(i) + "'>AA<b></b></div>";
    }
    Browser b(800, 800, true);
    b.load_html("<!DOCTYPE html><style>" + css + "body{margin:0;font-size:40px}div{width:max-content}b{display:inline-block}</style>" + rows + "<script>"
                "const size = d => { const r = d.getBoundingClientRect(), c = document.createElement('canvas').getContext('2d'); c.font = '40px ' + getComputedStyle(d).fontFamily; const m = c.measureText('AA');"
                "return [r.width, r.height, d.lastChild.getBoundingClientRect().bottom - r.top, m.width, m.fontBoundingBoxAscent, m.fontBoundingBoxDescent].map(v => +v.toFixed(1)).join('/'); };"
                "const s = new FontFace('s', 'url(" + url + ")', {sizeAdjust: '200%', ascentOverride: '50%'}); document.fonts.add(s); const last = document.createElement('div'); last.style.fontFamily = 's'; last.innerHTML = 'AA<b></b>'; document.body.append(last);"
                "const bad = [{sizeAdjust: '-5%'}, {ascentOverride: 'x'}, {lineGapOverride: 'normal'}, {sizeAdjust: 'normal'}].map(o => { const f = new FontFace('b', 'url(https://a.test/x)', o); f.loaded.catch(() => {}); return f.status; }).join();</script>", Url{});
    for (int i = 0; i < 5; ++i) { b.tick_frame(false, 0.016f); b.update(); }
    b.render_software();
    const auto& sw = b.software_renderer();
    auto dark = [&](int x, int y) { return sw.pixels()[(static_cast<size_t>(y) * sw.width() + static_cast<size_t>(x)) * 4u] < 60; };
    // The second line: glyphs of 60 x 48 px
    CHECK(dark(77, 80) && dark(117, 42) && dark(117, 86) && !dark(123, 80) && !dark(77, 90));
    std::string got;
    if (b.js_engine().available()) {
        for (size_t i = 0; i < std::size(rules); ++i) {
            const bool ok = b.js_engine().eval("size(document.querySelectorAll('div')[" + std::to_string(i) + "])", &got) && got == rules[i].second;
            CHECK(ok);
            if (!ok) std::fprintf(stderr, "  %s: %s, not %s\n", rules[i].first, got.c_str(), rules[i].second);
        }
        const bool ok = b.js_engine().eval("size(last) + ' ' + bad", &got) && got == "160/56/40/160/40/16 error,error,unloaded,error";
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  FontFace: %s\n", got.c_str());
    }
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// A bold or italic file stays as it is, whatever its rule says; the results are Chromium's
void test_own_style() {
    const auto list = make_font_family_list({"own"});
    for (int style = 0; style < 4; ++style) {
        FontOptions opt;
        opt.mac_style = style;
        const Bytes f = make_font({{'A', 800, 600, 800}}, opt);
        FontEngine e;
        CHECK(e.register_web_font("own", 400, false, f.data(), f.size()));
        const auto shape = [&](int weight, bool italic) { return e.glyph('A', FontFamily::Sans, 100.0f, weight, italic, list.get()).alpha; };
        const auto plain = shape(400, false);
        CHECK(!plain.empty() && (shape(700, false) == plain) == ((style & 1) != 0) && (shape(400, true) == plain) == ((style & 2) != 0));
    }
}

// A list remembers its key for one engine in one state of its fonts only
void test_font_key_memo() {
    const Bytes f = make_font({{'A', 1000, 900, 800}});
    const auto list = make_font_family_list({"memo", "second"}, true);
    FontEngine a, b;
    const auto fresh = [&](const FontEngine& e, FontFamily fam) { return e.font_cache_key(fam, 400, false, std::make_shared<FontFamilyList>(*list).get()); };
    const auto right = [&](const FontEngine& e) {
        bool ok = true;
        for (const FontFamily fam : {FontFamily::Sans, FontFamily::Mono, FontFamily::Mono, FontFamily::Sans})
            ok = ok && e.font_cache_key(fam, 400, false, list.get()) == fresh(e, fam);
        return ok;
    };
    std::set<uint64_t> keys;
    const auto note = [&] { return keys.insert(a.font_cache_key(FontFamily::Sans, 400, false, list.get())).second; };
    CHECK(right(a) && right(b) && note());
    CHECK(a.register_web_font("memo", 400, false, f.data(), f.size()));
    CHECK(right(a) && right(b) && right(a) && note());
    CHECK(a.register_web_font("memo", 700, false, f.data(), f.size()) && right(a) && note());
    CHECK(a.register_web_font("second", 400, false, f.data(), f.size()) && right(a) && note());
    FontFaceDecl d;
    d.family = "memo";
    d.urls = {"http://127.0.0.1/f.ttf"};
    a.add_font(d);
    CHECK(right(a) && note());
    CHECK(a.declare_fonts({}) && right(a) && note());
    auto other = std::make_shared<FontFamilyList>(*list);
    other->scope = 7; // a frame does not see the fonts of the page
    CHECK(a.font_cache_key(FontFamily::Sans, 400, false, other.get()) != a.font_cache_key(FontFamily::Sans, 400, false, list.get()));
}

// CSS Fonts 4 4.4, 7.2: without a descriptor, or with auto, text has the whole axis of a file. Bold is made for a file without
// that axis, or whose rule is not bold, also if the file calls itself bold. Boxes of Chromium: left, right, height
void test_auto_descriptors() {
    FontOptions wght, both, bold, slnt;
    wght.variable = both.variable = slnt.variable = slnt.wide_low = true;
    bold.mac_style = both.mac_style = 1;
    slnt.axis = "slnt";
    slnt.low = -20, slnt.middle = 0, slnt.high = 14;
    struct Case { const FontOptions* font; const char *rule, *style, *want; };
    const char* const kBold = "font-weight:700";
    const std::vector<Case> cases = {
        {&wght, "", kBold, "0.69.77"}, {&wght, "font-weight:auto", kBold, "0.69.77"}, {&wght, "font-weight:400", kBold, "0.62.81"}, {&wght, "font-weight:700", "", "0.69.77"},
        {&both, "", kBold, "0.69.77"}, {&both, "font-weight:400", kBold, "0.62.81"}, {&both, "", "font-weight:700;font-variation-settings:'wght' 400", "0.58.77"},
        {&both, "font-weight:400", "font-weight:700;font-variation-settings:'wght' 650", "0.71.81"}, {&both, "", "font-weight:700;font-variation-settings:'wght' 900", "0.77.77"},
        {&bold, "font-weight:400", "font-weight:700;font-variation-settings:'wght' 900", "0.58.77"}, {&bold, "", kBold, "0.58.77"},
        {&slnt, "", "", "0.58.77"}, {&slnt, "", "font-style:italic", "0.71.77"}, {&slnt, "font-style:auto", "font-style:italic", "0.71.77"}, {&slnt, "font-style:italic", "", "0.71.77"},
        {&slnt, "font-style:italic", "font-style:italic", "0.71.77"}, {&slnt, "font-style:oblique -5deg 20deg", "", "0.58.77"}, {&slnt, "font-style:normal", "font-style:italic", "0.77.77"}};
    std::string css, body;
    for (size_t i = 0; i < cases.size(); ++i) {
        const std::string name = "F" + std::to_string(i);
        css += "@font-face{font-family:" + name + ";src:url(" + data_url(make_font({{'A', 700, 600, 800}}, *cases[i].font)) + ");" + cases[i].rule + "}";
        body += "<div style=\"top:" + std::to_string(i * 120 + 10) + "px;font-family:" + name + ";" + cases[i].style + "\">A</div>";
    }
    const int width = 200, height = static_cast<int>(cases.size()) * 120;
    Browser b(width, height, true);
    b.load_html("<!doctype html><style>" + css + "body{margin:0;background:#fff}div{position:absolute;left:10px;font-size:96px;line-height:100px}</style>" + body, Url::parse("https://auto.test/"));
    b.update();
    b.render_software();
    b.update();
    b.render_software();
    for (size_t i = 0; i < cases.size(); ++i) {
        int left = width, right = 0, rows = 0;
        for (int y = 0; y < 120; ++y) {
            const uint8_t* row = b.software_renderer().pixels() + (i * 120 + static_cast<size_t>(y)) * static_cast<size_t>(width) * 4;
            bool any = false;
            for (int x = 0; x < width; ++x) if (row[x * 4] < 128) { any = true; left = std::min(left, x); right = std::max(right, x + 1); }
            rows += any;
        }
        const std::string got = std::to_string(left - 10) + "." + std::to_string(right - 10) + "." + std::to_string(rows);
        if (got != cases[i].want) std::fprintf(stderr, "  %s / %s\n  got:  %s\n  want: %s\n", cases[i].rule, cases[i].style, got.c_str(), cases[i].want);
        CHECK(got == cases[i].want);
    }
}

// As fontconfig has it
void test_font_dirs() {
    std::string all;
    for (const std::string& d : font_dirs("<!-- <dir>/no</dir> --><fontconfig><dir>/usr/share/fonts</dir>\n<dir> /usr/X11/share/fonts/ </dir><dir prefix=\"xdg\">fonts</dir><dir>~/mine</dir><dirs>/no</dirs><dir>",
                                          "/home/u", "", "/usr/share:/opt/gnome/share::/opt/gnome/share/"))
        all += d + " ";
    CHECK(all == "/usr/share/fonts /usr/local/share/fonts /home/u/.fonts /home/u/.local/share/fonts /opt/gnome/share/fonts /usr/X11/share/fonts /home/u/mine ");
    CHECK(font_dirs("", "", "/data", "").back() == "/data/fonts" && font_dirs("<dir", "", "", ":").size() == 2);
}

// SVG 2, 11: text along a path, places of characters and textLength; the web font comes late. Values of Chromium
void test_svg_text_path() {
    struct Case { const char* svg; int box[4], ink; }; // left, right, top, bottom and the dark pixels
    const std::vector<Case> cases = {
        {R"_(<path id=a1 d='M10,50 H190'/><text><textPath href='#a1' startOffset='50%' text-anchor=middle>AAA</textPath></text>)_", {79, 119, 34, 50}, 576},
        {R"_(<path id=a2 d='M10,40 H70 V85'/><text><textPath xlink:href='#a2'>AAAAAAAAAAAAA</textPath></text>)_", {10, 86, 24, 90}, 1536},
        {R"_(<path id=a3 d='M10,40 H100' transform='translate(20 10) rotate(20)'/><text><textPath href='#a3'>AAA</textPath></text>)_", {16, 58, 36, 64}, 575},
        {R"_(<path id=a4 d='M10,50 H190' pathLength=10 /><text text-anchor=end><textPath href='#a4' startOffset=5> AA </textPath> </text>)_", {72, 98, 34, 50}, 384},
        {R"_(<path id=a5 d='M10,50 H90'/><text><textPath href='#a5'>A<tspan dy=-10>A</tspan>A</textPath>A</text>)_", {10, 102, 24, 50}, 768},
        {R"_(<text x=10 y=50>A<textPath href='#none'>AAA</textPath></text>)_", {10, 22, 34, 50}, 192},
        {R"_(<path id=a7 d='M50,50 H10'/><text><textPath href='#a7' startOffset=-20>AAA</textPath></text>)_", {30, 56, 50, 66}, 384},
        {R"_(<text x='-5' y=50 dy='-.5em'>AA</text>)_", {0, 21, 24, 40}, 304},
        {R"_(<text x='20 60 0' y=50 dy='0 5 -1em'>AAA</text>)_", {0, 72, 19, 55}, 576},
        {R"_(<line x1=10 y1=50 x2=190 y2=50 pathLength=100 stroke=black stroke-width=6 stroke-dasharray=25 stroke-dashoffset=-25 />)_", {55, 190, 47, 53}, 540},
        {R"_(<circle cx=100 cy=50 r=40 pathLength=4 fill=none stroke=black stroke-width=6 stroke-dasharray='1 3' />)_", {100, 143, 50, 93}, 378},
        {R"_(<text x="10" y="50" dx="5">A<tspan x="50">A</tspan></text>)_", {15, 62, 34, 50}, 384},
        {R"_(<text x="10" y="50" dy="10">A<tspan y="50">A</tspan></text>)_", {10, 36, 34, 60}, 384},
        {R"_(<path id="l2" d="M20 60H180"/><text dy="20"> <textPath href="#l2"> A</textPath></text>)_", {20, 32, 64, 80}, 192},
        {R"_(<path id="l3" d="M20 60H180"/><text dy="20" dx="30">A<textPath href="#l3">A</textPath></text>)_", {20, 42, 4, 60}, 384},
        {R"_(<path id="l4" d="M20 60H180"/><text dy="20" x="100"><tspan dy="5"><textPath href="#l4">A</textPath></tspan></text>)_", {200, 0, 100, 0}, 0},
        {R"_(<text x="10" y="50" textLength="150">AAA</text>)_", {10, 158, 34, 50}, 576},
        {R"_(<text x="10" y="50" textLength="150" lengthAdjust="spacingAndGlyphs">AAA</text>)_", {10, 153, 34, 50}, 2064},
        {R"_(<text x="10" y="50" textLength="30">AAA</text>)_", {10, 38, 34, 50}, 448},
        {R"_(<text x="10" y="50" textLength="30" lengthAdjust="spacingAndGlyphs">AAA</text>)_", {10, 39, 34, 50}, 432},
        {R"_(<text x="100" y="50" textLength="150" text-anchor="middle">AAA</text>)_", {25, 173, 34, 50}, 576},
        {R"_(<text x="10" y="50">A<tspan textLength="100">AA</tspan>A</text>)_", {10, 200, 34, 50}, 640},
        {R"_(<text x="10" y="50" textLength="160">A<tspan textLength="60">AA</tspan>A</text>)_", {10, 168, 34, 50}, 768},
        {R"_(<text x="10 60" y="50" textLength="150">AAA</text>)_", {10, 140, 34, 50}, 576},
        {R"_(<path id="l13" d="M20 60H180"/><text><textPath href="#l13" textLength="160">AAA</textPath></text>)_", {20, 178, 44, 60}, 576},
        {R"_(<path id="l14" d="M20 60H180"/><text textLength="160"><textPath href="#l14" textLength="160">AAA</textPath></text>)_", {20, 178, 44, 60}, 576},
        {R"_(<path id="l15" d="M20 60H180"/><text textLength="160"><textPath href="#l15">AAA</textPath></text>)_", {20, 178, 44, 60}, 576},
        {R"_(<path id="l16" d="M20 60H180"/><text><textPath href="#l16" textLength="160" lengthAdjust="spacingAndGlyphs">AAA</textPath></text>)_", {20, 172, 44, 60}, 2192},
        {R"_(<text x="10" y="50" textLength="100">A</text>)_", {10, 22, 34, 50}, 192},
        {R"_(<text x="10" y="50" textLength="50%">AA</text>)_", {10, 108, 34, 50}, 384},
        {R"_(<text x="10" y="50" textLength="0">AA</text>)_", {10, 36, 34, 50}, 384},
        {R"_(<text x="10" y="50" textLength="120"> A A </text>)_", {10, 128, 34, 50}, 384},
        {R"_(<path id="l21" d="M20 60H180"/><text textLength="160">A<textPath href="#l21" textLength="100">AA</textPath></text>)_", {20, 164, 44, 60}, 384},
        {R"_(<text x="10" y="50" textLength="120" letter-spacing="5">AAA</text>)_", {10, 123, 34, 50}, 576},
        {R"_(<text x="10" y="50" dx="0 10" textLength="120">AAA</text>)_", {10, 128, 34, 50}, 576},
        {R"_(<path id="m0" d="M20 60H180"/><text x="30"><textPath href="#m0">A</textPath></text>)_", {50, 62, 44, 60}, 192},
        {R"_(<path id="m1" d="M20 60H180"/><text x="30" y="10" dx="5"><textPath href="#m1" startOffset="20">A</textPath></text>)_", {75, 87, 44, 60}, 192},
        {R"_(<path id="m2" d="M20 60H180"/><text><textPath href="#m2">A<tspan x="50">A</tspan></textPath></text>)_", {20, 82, 44, 60}, 384},
        {R"_(<path id="m3" d="M20 60H180"/><text><textPath href="#m3">A<tspan y="50">A</tspan></textPath></text>)_", {20, 46, 44, 60}, 384},
        {R"_(<path id="m4" d="M20 60H180"/><text><textPath href="#m4">A<tspan dx="50" dy="10">A</tspan>A</textPath>A</text>)_", {20, 192, 44, 70}, 768},
        {R"_(<text x="10 50 90" y="50">A<tspan>A</tspan>A</text>)_", {10, 102, 34, 50}, 576},
        {R"_(<text x="10 50 90 130" y="50">A<tspan x="30 180">A</tspan>A</text>)_", {10, 102, 34, 50}, 576},
        {R"_(<text x="10" y="50" dx="0 20">A <tspan>A</tspan></text>)_", {10, 62, 34, 50}, 384},
        {R"_(<text x="100" y="50" text-anchor="end">A<tspan x="150">AA</tspan></text>)_", {86, 148, 34, 50}, 576},
        {R"_(<text x="100" y="50" text-anchor="end" textLength="80">AA<tspan textLength="40">AA</tspan></text>)_", {14, 98, 34, 50}, 768},
        {R"_(<path id="m10" d="M20 60H180"/><text text-anchor="middle"><textPath href="#m10" startOffset="50%" textLength="100">AAA</textPath></text>)_", {50, 148, 44, 60}, 576},
        {R"_(<text x="10" y="50" textLength="100" lengthAdjust="spacingAndGlyphs">A<tspan textLength="60">AA</tspan></text>)_", {10, 103, 34, 50}, 640},
        {R"_(<text x="10" y="50">A<tspan textLength="60" lengthAdjust="spacingAndGlyphs">AA</tspan>A</text>)_", {10, 96, 34, 50}, 1216},
        {R"_(<text x="10" y="50" textLength="100">A<tspan x="50">A</tspan></text>)_", {10, 62, 34, 50}, 384},
        {R"_(<text x="10" y="50"><tspan textLength="60">AA </tspan> </text>)_", {10, 68, 34, 50}, 384},
        {R"_(<text x="10" y="50" textLength="abc">AA</text>)_", {10, 36, 34, 50}, 384},
        {R"_(<text x="10" y="50" textLength="5em">AA</text>)_", {10, 108, 34, 50}, 384},
        {R"_(<text x="10" y="50" textLength="100" textlength="20" lengthAdjust="spacingandglyphs">AA</text>)_", {10, 108, 34, 50}, 384},
    };
    std::string body;
    for (size_t i = 0; i < cases.size(); ++i) body += "<svg width=200 height=100 style='top:" + std::to_string(i * 100) + "px'>" + cases[i].svg + "</svg>";
    const int height = static_cast<int>(cases.size()) * 100;
    Browser b(200, height, true);
    b.load_html("<!doctype html><style>@font-face{font-family:F;src:url(" + data_url(make_font({{'A', 700, 600, 800}})) + ")}body{margin:0;background:#fff}svg{position:absolute;left:0;font:20px F}path{fill:none}</style>" + body,
                Url::parse("https://path.test/"));
    for (int i = 0; i < 3; ++i) {
        b.update();
        b.render_software();
    }
    for (size_t i = 0; i < cases.size(); ++i) {
        int box[4] = {200, 0, 100, 0}, ink = 0;
        for (int y = 0; y < 100; ++y) for (int x = 0; x < 200; ++x) {
            if (b.software_renderer().pixels()[((i * 100 + static_cast<size_t>(y)) * 200 + static_cast<size_t>(x)) * 4] >= 128) continue;
            box[0] = std::min(box[0], x), box[1] = std::max(box[1], x + 1), box[2] = std::min(box[2], y), box[3] = std::max(box[3], y + 1);
            ++ink;
        }
        const bool same = std::equal(box, box + 4, cases[i].box, [](int a, int o) { return std::abs(a - o) <= 1; }) && std::abs(ink - cases[i].ink) <= cases[i].ink / 50;
        if (!same) std::fprintf(stderr, "  %s: got %d.%d.%d.%d %d\n", cases[i].svg, box[0], box[1], box[2], box[3], ink);
        CHECK(same);
    }
}

// A size with a unit in a file of its own, which has no computed styles
void test_svg_file_font_size() {
    FontEngine fonts;
    const auto draw = [&](const std::string& body) {
        Image img;
        CHECK(decode_svg("<svg xmlns='http://www.w3.org/2000/svg' width='100' height='40'>" + body + "</svg>", 0, 0, Color::black(), img, &fonts));
        return img.rgba;
    };
    const auto want = draw("<text y='30' font-size='24'>HHH</text>"), small = draw("<text y='30'>HHH</text>");
    CHECK(want != small);
    for (const char* body : {"<text y='30' font-size='24px'>HHH</text>", "<text y='30' style='font-size:24px'>HHH</text>", "<text y='30' style='font-size: 24px '>HHH</text>",
                             "<g style='font-size:24px'><text y='30'><tspan>HHH</tspan></text></g>", "<text y='30' font-size='1.5em'>HHH</text>", "<text y='30' font-size='18pt'>HHH</text>",
                             "<text y='30' font-size='24' letter-spacing='0px' word-spacing='3px'>HHH</text>"}) {
        const bool same = draw(body) == want;
        if (!same) std::fprintf(stderr, "  %s\n", body);
        CHECK(same);
    }
}

// HTML 15.5: `size` and `cols` count characters of the average width, the first one of a field has the largest
void test_field_widths() {
    FontOptions opt;
    opt.average = 600;
    opt.most = 1500;
    Browser b(400, 400, true);
    b.load_html("<!doctype html><style>@font-face{font-family:F;src:url(" + data_url(make_font({{'A', 700, 600, 800}, {' ', 300, 0, 0}}, opt)) + ")}body{margin:0}input,textarea{font:20px F;border:0;padding:0}</style>"
                "<b style='font:20px F'>A</b><input><input size=1><input size=2 type=password><input size=0><input size=5 type=number><textarea></textarea><textarea cols=10></textarea>", Url::parse("https://fields.test/"));
    for (int i = 0; i < 3; ++i) b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('input, textarea')].map(e => e.offsetWidth).join(' ')", &out, &err));
    if (out != "258 30 42 258 258 240 120") std::fprintf(stderr, "  %s %s\n", out.c_str(), err.c_str());
    CHECK(out == "258 30 42 258 258 240 120");
}

// local() takes an installed font by its full or its PostScript name; without one the next source is used
void test_local_fonts() {
    for (const SystemFont& f : system_fonts()) {
        if (f.color || f.index || f.names.empty() || !f.has('H') || !f.has('g')) continue;
        std::vector<uint8_t> file;
        FILE* fp = std::fopen(f.path.c_str(), "rb");
        for (int c; fp && (c = std::fgetc(fp)) != EOF;) file.push_back(static_cast<uint8_t>(c));
        if (fp) std::fclose(fp);
        FontEngine e;
        CHECK(e.register_web_font("ref", 400, false, file.data(), file.size()));
        FontFaceDecl d, none;
        d.family = "there";
        d.urls = {"=no such font", "=" + f.names.back()};
        none.family = "none";
        none.urls = {"=no such font"};
        e.declare_fonts({d, none});
        CHECK(e.font_load(d) == FontLoad::Unloaded);
        auto width = [&](std::vector<std::string> names) { return e.measure_text("Hg", FontFamily::Mono, 50.0f, 400, false, make_font_family_list(names).get()); };
        const float want = width({"ref"});
        CHECK(want > 10.0f && near(width({"there"}), want) && near(width({"none", "ref"}), want));
        CHECK(e.font_load(d) == FontLoad::Loaded && e.font_load(none) == FontLoad::Failed && !e.wants_fonts());
        // Behind a file that is not there
        d.urls = {"https://a.test/x", "=" + f.names.front()};
        e.declare_fonts({d});
        width({"there"});
        CHECK(e.take_wanted_fonts().size() == 1);
        e.finish_font("https://a.test/x", nullptr);
        CHECK(near(width({"there"}), want) && e.font_load(d) == FontLoad::Loaded);
        return;
    }
}

// Each document asks for its fonts itself, with its origin (CORS) and its policy (font-src), whoever else has them
void test_font_policies() {
    const Bytes wide = make_font({{'A', 1000, 900, 800}});
    const std::string file(wide.begin(), wide.end()), open = "font/ttf\r\nAccess-Control-Allow-Origin: *";
    const std::string body = "<!doctype html><style>@font-face{font-family:C;src:url(closed.ttf)}</style><b id=b style='font:400 20px C,monospace'>AAAA</b>";
    const FileServer other({{"/open.ttf", {open, file}}, {"/closed.ttf", {"font/ttf", file}}, {"/frame.html", {"text/html", body}}});
    const FileServer own({{"/own.ttf", {"font/ttf", file}}});
    const std::string page = "<style>@font-face{font-family:S;src:url(own.ttf)}@font-face{font-family:O;src:url(" + other.origin + "/open.ttf)}@font-face{font-family:C;src:url(" + other.origin +
                             "/closed.ttf)}b{font:400 20px monospace}</style><body><b id=s style='font-family:S'>AAAA</b> <b id=o style='font-family:O'>AAAA</b> <b id=c style='font-family:C'>AAAA</b>";
    Browser b(600, 300, true);
    auto loaded = [&](const char* ids) { // those with the width of the font
        for (int i = 0; i < 4; ++i) { b.tick_frame(false, 0.016f); b.update(); }
        std::string out, err;
        b.js_engine().eval("[...'" + std::string(ids) + "'].filter(i => Math.round(document.getElementById(i).getBoundingClientRect().width) === 80).join('')", &out, &err);
        return out;
    };
    auto frame_has_font = [&] {
        Node* f = b.document()->get_element_by_id("f");
        return f && f->iframe_doc && b.js_engine().eval_in_iframe(f, "document.documentElement.title = Math.round(b.getBoundingClientRect().width)", "", nullptr) &&
               f->iframe_doc->document_element()->attr("title") == "80";
    };
    // The other site had the file in the page before
    b.load_html(body, Url::parse(other.origin + "/"));
    CHECK(loaded("b") == "b");
    b.load_html("<!doctype html>" + page, Url::parse(own.origin + "/"));
    CHECK(loaded("soc") == "so");
    b.load_html("<!doctype html><meta http-equiv=Content-Security-Policy content=\"font-src 'self'\">" + page, Url::parse(own.origin + "/"));
    CHECK(loaded("soc") == "s");
    // A frame has it, before the page asks and at the same time
    const std::string frame = "<iframe id=f src='" + other.origin + "/frame.html'></iframe>";
    b.load_html("<!doctype html><body>" + frame, Url::parse(own.origin + "/"));
    loaded("");
    CHECK(frame_has_font());
    CHECK(b.js_engine().eval("document.body.insertAdjacentHTML('beforeend', `" + page + "`)"));
    CHECK(loaded("soc") == "so" && frame_has_font());
    b.load_html("<!doctype html>" + page + frame, Url::parse(own.origin + "/"));
    CHECK(loaded("soc") == "so" && frame_has_font());
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// A script that measures starts the requests of the fonts that its text needs, and sees the other font until they are there
void test_fonts_of_forced_layout() {
    const Bytes wide = make_font({{'A', 1000, 900, 800}});
    const std::string file(wide.begin(), wide.end());
    const std::string rules = "<!doctype html><style>@font-face{font-family:N;src:url(needed.ttf)}@font-face{font-family:U;src:url(unused.ttf)}b{font:400 20px N,monospace}</style><b id=b>AAAA</b>";
    const std::string script = "<script>const width = () => Math.round(b.getBoundingClientRect().width), first = width();"
                               "const asked = () => { const x = new XMLHttpRequest(); x.open('GET', 'asked?' + Math.random(), false); x.send(); return x.responseText; };"
                               "const end = Date.now() + 5000; let paths; do paths = asked(); while (!paths.includes('needed') && Date.now() < end);"
                               "window.seen = [paths.includes('needed'), first < 80, width() === first].join();</script>";
    for (const bool framed : {false, true}) {
        const FileServer server({{"/needed.ttf", {"font/ttf", file}}, {"/unused.ttf", {"font/ttf", file}}, {"/frame.html", {"text/html", rules + script}}});
        Browser b(600, 300, true);
        b.load_html(framed ? "<!doctype html><iframe id=f src=frame.html></iframe>" : rules + script, Url::parse(server.origin + "/"));
        for (int i = 0; i < 4; ++i) { b.tick_frame(false, 0.016f); b.update(); }
        std::string out, err;
        b.js_engine().eval(std::string("(w => [w.seen, Math.round(w.document.getElementById('b').getBoundingClientRect().width), (() => { const x = new XMLHttpRequest(); x.open('GET', '/asked?end', false); x.send();"
                                       "return x.responseText.split('\\n').filter(p => p.includes('ttf')); })()].join())(") + (framed ? "f.contentWindow" : "window") + ")", &out, &err);
        CHECK(out == "true,true,true,80,/needed.ttf");
        if (out != "true,true,true,80,/needed.ttf") std::fprintf(stderr, "  %d: %s %s\n", framed, out.c_str(), err.c_str());
    }
}

// A font that has arrived is there for the next script, before the page is drawn for the first time
void test_fonts_between_scripts() {
    const Bytes wide = make_font({{'A', 1000, 900, 800}});
    std::string html = "<!doctype html><style>@font-face{font-family:N;src:url(needed.ttf)}b{font:400 20px N,monospace}</style><b id=b>AAAA</b>"
                       "<script>const width = () => Math.round(b.getBoundingClientRect().width), first = width(); let seen = 0, asked = 0;</script>";
    // Each waits a little for the font, until one sees it
    for (int i = 0; i < 100; ++i)
        html += "<script>if (!seen) { const x = new XMLHttpRequest(); x.open('GET', 'request?' + ++asked, false); x.send(); const end = Date.now() + 50;"
                "if (width() === 80) seen = asked; else while (Date.now() < end); }</script>";
    const FileServer server({{"/needed.ttf", {"font/ttf", std::string(wide.begin(), wide.end())}}});
    Browser b(600, 300, true);
    b.load_html(html, Url::parse(server.origin + "/"));
    std::string out, err;
    b.js_engine().eval("[first < 80, seen > 1, width()].join()", &out, &err);
    CHECK(out == "true,true,80");
    if (out != "true,true,80") std::fprintf(stderr, "  %s %s\n", out.c_str(), err.c_str());
}

// A file is decoded once for a document, and leaves the memory with it
void test_font_lifetime() {
    auto font = [](int advance) { return make_font({{'A', advance, advance, 800}, {0x416, advance, advance, 800}}); };
    CHECK(FontFile::load(font(500))->identity() == FontFile::load(font(500))->identity() && FontFile::load(font(500))->identity() != FontFile::load(font(501))->identity());
    {
        FontEngine e;
        const auto list = make_font_family_list({"f"});
        e.declare_fonts({decl(400, {"x"}), decl(700, {"broken", "x"})});
        e.measure_text("A", FontFamily::Sans, 100.0f, 400, false, list.get());
        for (const std::string& url : e.take_wanted_fonts()) { const Bytes f = font(500); e.finish_font(url, FontEngine::prepare_font(f.data(), f.size())); }
        e.measure_text("A", FontFamily::Sans, 100.0f, 700, false, list.get());
        CHECK((e.take_wanted_fonts() == std::vector<std::string>{"broken"}));
        e.finish_font("broken", nullptr);
        CHECK(!e.wants_fonts() && near(e.measure_text("A", FontFamily::Sans, 100.0f, 700, false, list.get()), 50.0f));
        // Another rule leaves the others as they are, the one that failed as well
        e.declare_fonts({decl(400, {"x"}), decl(300, {"bad"})});
        e.measure_text("A", FontFamily::Sans, 100.0f, 300, false, list.get());
        for (const std::string& url : e.take_wanted_fonts()) e.finish_font(url, nullptr);
        e.declare_fonts({decl(400, {"x"}), decl(300, {"bad"}), decl(900, {"y"})});
        CHECK(e.font_load(decl(300, {"bad"})) == FontLoad::Failed);
        e.measure_text("A", FontFamily::Sans, 100.0f, 300, false, list.get());
        CHECK(!e.wants_fonts());
    }
    Browser b(400, 300, true);
    auto settle = [&] { for (int i = 0; i < 4; ++i) { b.tick_frame(false, 0.016f); b.update(); } };
    const std::string blank = "<!doctype html><p>A \xD0\x96</p>";
    size_t before = 0;
    for (int i = 0; i < 30; ++i) {
        if (i == 1) { // the first page has loaded the installed fonts, which stay
            b.load_html(blank, Url::parse("https://font.test/"));
            settle();
            before = FontFile::count();
        }
        const std::string url = data_url(font(400 + i)), inner = data_url(font(600 + i));
        std::string css;
        for (const char* rule : {"font-family:F", "font-family:F;font-weight:700", "font-family:G", "font-family:H;font-style:italic"}) css += std::string("@font-face{") + rule + ";src:url(" + url + ")}";
        css += "@font-face{font-family:K;src:url(data:font/ttf;base64,AAAA),url(" + url + ")}";
        b.load_html("<!doctype html><style>" + css + "</style><p style='font-family:F'>A \xD0\x96 <b>A</b></p><p style='font-family:G'>A</p><p style='font:italic 16px H'>A</p><p style='font-family:K'>A</p>"
                    "<iframe id=f srcdoc=\"<style>@font-face{font-family:F;src:url(" + inner + ")}</style><p style='font-family:F'>A</p>\"></iframe>", Url::parse("https://font.test/"));
        settle();
        if (!i) continue;
        CHECK(FontFile::count() == before + 2);
        if (FontFile::count() != before + 2) std::fprintf(stderr, "  page %d: %zu files, %zu before\n", i, FontFile::count(), before);
    }
    CHECK(b.js_engine().eval("document.getElementById('f').remove()"));
    settle();
    CHECK(FontFile::count() == before + 1);
    b.load_html(blank, Url::parse("https://font.test/"));
    settle();
    CHECK(FontFile::count() == before);
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// The generic family has the same faces as its font by name, a light one among them
void test_light_system_font() {
    Browser b(600, 400, true);
    b.load_html("<!doctype html><style>p { font: 40px sans-serif; float: left; margin: 0 }</style>", Url::parse("https://light.test/"));
    std::string out, err;
    b.js_engine().eval("const width = (f, w) => { const p = document.createElement('p'); p.textContent = 'Hamburgefonstiv quick'; p.style.fontFamily = f; p.style.fontWeight = w; document.body.append(p); const r = p.getBoundingClientRect().width; p.remove(); return r };"
                       "[100, 200, 300, 399, 400, 500, 700].filter(w => width('sans-serif', w) !== width('DejaVu Sans, sans-serif', w) || width('system-ui', w) !== width('Missing, sans-serif', w)).join()", &out, &err);
    if (!out.empty()) std::fprintf(stderr, "  different at: %s %s\n", out.c_str(), err.c_str());
    CHECK(out.empty() && err.empty());
}

// CSS Fonts 4 §7.6; values from Chromium
void test_font_synthesis() {
    Browser b(300, 300, true);
    b.load_html("<!doctype html><style>@font-face{font-family:S;src:url(" + data_url(make_font({{'A', 500, 400, 800}})) + ")}body{margin:0}div{position:absolute;left:20px;height:50px;font:50px/50px S}</style>"
                "<div style='top:0'>A</div><div style='top:50px;font-weight:900'>A</div><div style='top:100px;font-weight:900;font-synthesis:style'>A</div><div style='top:150px;font-style:italic'>A</div>"
                "<div style='top:200px;font-style:italic;font-synthesis-style:none'>A</div><div style='top:250px;font-weight:900;font-synthesis:none'><b>A</b></div><p id=p><i id=i></i></p>"
                "<script>const s = getComputedStyle(p), v = t => { p.style.cssText = t; return [p.style.fontSynthesis, s.fontSynthesis, s.fontSynthesisWeight, s.fontSynthesisStyle, s.fontSynthesisSmallCaps, getComputedStyle(i).fontSynthesis].join('/') }</script>",
                Url::parse("https://synth.test/"));
    b.update();
    b.render_software();
    // Where the glyph begins and how wide it is, in one line of pixels
    const auto ink = [&](int y) {
        const uint8_t* row = b.software_renderer().pixels() + static_cast<size_t>(y) * 300u * 4u;
        std::pair<int, int> at{-1, 0};
        for (int x = 0; x < 300; ++x)
            if (row[x * 4] < 128) { if (at.first < 0) at.first = x; ++at.second; }
        return at;
    };
    const auto plain = ink(25);
    CHECK(plain.second >= 18 && plain.second <= 22);
    CHECK(ink(75).second > plain.second);
    CHECK(ink(125) == plain && ink(275) == plain);
    CHECK(ink(165).first > ink(185).first && ink(215) == ink(235) && ink(225) == plain);
    const auto is = [&](const std::string& css, const std::string& want) {
        std::string out, err;
        if (!b.js_engine().eval("v('" + css + "')", &out, &err)) out = "error: " + err;
        if (out != want) std::fprintf(stderr, "  got: %s\n want: %s\n", out.c_str(), want.c_str());
        return out == want;
    };
    CHECK(is("", "/weight style small-caps/auto/auto/auto/weight style small-caps") && is("font-synthesis: none", "none/none/none/none/none/none"));
    CHECK(is("font-synthesis: style Weight", "weight style/weight style/auto/auto/none/weight style") && is("font-synthesis-weight: none", "/style small-caps/none/auto/auto/style small-caps"));
    for (const char* bad : {"weight weight", "none weight", "oblique-only", "auto"}) CHECK(is(std::string("font-synthesis: ") + bad, "/weight style small-caps/auto/auto/auto/weight style small-caps"));
}

// CSS Fonts 4 2.3, 7.2: the width and the axes that a style sets. Texts of Chromium
void test_font_axes() {
    FontOptions wide, heavy;
    wide.variable = heavy.variable = true;
    wide.axis = "wdth";
    std::string css = "@font-face{font-family:V;font-stretch:100% 900%;src:url(" + data_url(make_font({{'A', 700, 600, 800}}, wide)) + ")}@font-face{font-family:W;src:url(" + data_url(make_font({{'A', 700, 600, 800}}, heavy)) + ")}";
    for (const auto& [stretch, advance] : {std::pair{"condensed", 500}, {"normal", 1000}, {"125%", 1500}})
        css += std::string("@font-face{font-family:M;font-stretch:") + stretch + ";src:url(" + data_url(make_font({{'A', advance, 400, 800}})) + ")}";
    Browser b(800, 300, true);
    b.load_html("<!doctype html><style>" + css + "#p{position:absolute;font-size:100px}</style><div id=p><b id=i style='font-weight:inherit'>A</b></div><div id=q></div><canvas id=c></canvas><script>"
                "const w = t => { p.style.cssText = t; return Math.round(i.getBoundingClientRect().width) };"
                "const s = getComputedStyle(q), t = (k, v) => { q.style.cssText = ''; q.style.setProperty(k, v); return [q.style[k], s[k], s.font.replace(/16px.*/, '')].join('|') };"
                "const k = c.getContext('2d'), m = f => { k.font = f; return k.measureText('A').width };</script>", Url::parse("https://axes.test/"));
    b.update();
    b.render_software();
    const auto is = [&](const char* script, const std::string& want) {
        std::string out, err;
        // The first text of a face loads it
        for (int i = 0; i < 20 && out != want; ++i) {
            b.update();
            b.tick_frame(false, 0.016f);
            if (!b.js_engine().eval(script, &out, &err)) out = "error: " + err;
        }
        if (out != want) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", script, out.c_str(), want.c_str());
        return out == want;
    };
    CHECK(is("['normal', '400%', '650%', '900%', '1200%'].map(x => w('font-family: V; font-stretch: ' + x)).join()", "70,70,80,90,90"));
    CHECK(is("['\"wdth\" 900', '\"wdth\" 900, \"wdth\" 650', '\"wght\" 900'].map(x => w('font-family: V; font-stretch: 900%; font-variation-settings: ' + x)).join()", "90,80,90"));
    CHECK(is("['\"wght\" 900', '\"wght\" 650', 'normal', '\"wght\" 2000'].map(x => w('font-family: W; font-variation-settings: ' + x)).join()", "90,80,70,90"));
    CHECK(is("['60%', '80%', 'condensed', 'semi-condensed', 'normal', '110%', '150%'].map(x => w('font-family: M; font-stretch: ' + x)).join()", "50,50,50,50,100,150,150"));
    CHECK(is("w('font: condensed 100px M') + ',' + w('font-stretch: condensed; font: 100px M') + ',' + m('100px M') + ',' + m('condensed 100px M')", "50,100,100,50"));
    CHECK(is("['condensed', '75%', '80%', '-5%', '0%', 'semi-expanded', '75'].map(v => t('font-stretch', v)).join('\\n')",
             "condensed|75%|condensed \n75%|75%|condensed \n80%|80%|\n|100%|\n0%|0%|\nsemi-expanded|112.5%|semi-expanded \n|100%|"));
    CHECK(is("['normal', '\"wght\" 400, \"wdth\" 75', '\"wdth\" 75,\"wght\" 400,\"wdth\" 80', \"'slnt' -10\", '\"abc\" 1', '\"wght\"', 'wght 400', '\"wght\" 1.5'].map(v => t('font-variation-settings', v)).join('\\n')",
             "normal|normal|\n\"wght\" 400, \"wdth\" 75|\"wdth\" 75, \"wght\" 400|\n\"wdth\" 75, \"wght\" 400, \"wdth\" 80|\"wdth\" 80, \"wght\" 400|\n\"slnt\" -10|\"slnt\" -10|\n|normal|\n|normal|\n|normal|\n\"wght\" 1.5|\"wght\" 1.5|"));
    CHECK(is("t('font-optical-sizing', 'none') + t('font', 'condensed expanded 16px serif') + t('font', 'italic bold semi-expanded 16px x')", "none|none||16px serif|italic bold semi-expanded 16px x|italic 700 semi-expanded 16px x|italic 700 semi-expanded "));
}

// CSS Values 4 6.1.1: ch is the width of 0 in the font of the element, also of one that comes later
void test_glyph_units() {
    Browser b(600, 300, true);
    const std::string z = data_url(make_font({{'0', 800, 700, 700}, {'A', 1000, 900, 800}, {'x', 500, 400, 600}})), late = data_url(make_font({{'0', 300, 200, 700}}));
    const std::string face = "@font-face{font-family:Z;src:url(" + z + ")}";
    b.load_html("<!doctype html><style>" + face + R"(body { font: 20px Z } div { width: 10ch } @keyframes k { to { width: 5ch } }
#b { width: 10ch; font-family: Z; font-size: 10px } #c { font-size: 2ch; width: 1ch } #d { width: calc(1px + 2ch); --f: 30px Z; font: var(--f) } #e::before { content: ''; display: block; width: 3ch; font: 50px Z }
#f { animation: k 1ms forwards } #g { font-family: Late, Z } #h { zoom: 2; width: 10ch } #k { font-size: 0; width: 10ch } #l { font: 100px Z } #l b { display: inline-block; height: 10px; vertical-align: middle }</style>
<div id=a>A</div><div id=b></div><div id=c></div><div id=d></div><div id=e></div><div id=f></div><div id=g></div><div id=h></div><div id=k></div><div id=l>x<u style="display:inline-block"></u><b id=m></b></div><iframe id=i srcdoc="<!doctype html><style>)" +
                    face + R"(div { font: 20px Z; width: 10ch }</style><div>A</div>"></iframe>
<script>const w = (e, p) => parseFloat(getComputedStyle(e, p).width), all = () => [a, b, c, d, f, g, h, k].map(e => w(e)).join() + ',' + w(e, '::before') + ',' + w(i.contentDocument.querySelector('div'));
const arrive = () => new FontFace('Late', 'url()" + late + ")').load().then(f => { document.fonts.add(f); out = 'in'; }); let out = '';</script>)", Url::parse("https://fonts.test/"));
    std::string out, err;
    for (int i = 0; i < 20; ++i) b.update(), b.tick_frame(false, 0.016f);
    const auto is = [&](const char* js, const std::string& want) {
        CHECK(b.js_engine().eval(js, &out, &err));
        if (out != want || !err.empty()) std::fprintf(stderr, "  got %s %s want %s\n", out.c_str(), err.c_str(), want.c_str());
        return out == want;
    };
    CHECK(is("all()", "160,80,25.6,49,80,160,160,0,120,160"));
    // The middle of a box is half the height of an x over the baseline
    CHECK(is("String(Math.round(l.querySelector('u').getBoundingClientRect().bottom - m.getBoundingClientRect().top - 5))", "30"));
    CHECK(is("arrive(); ''", ""));
    for (int i = 0; i < 100 && out != "in"; ++i) {
        b.update(), b.tick_frame(false, 0.016f);
        CHECK(b.js_engine().eval("out", &out, &err));
    }
    CHECK(is("all()", "160,80,25.6,49,80,60,160,0,120,160"));
}

// Blocks that the last layout could give get the sizes of a font that arrives later
void test_late_font_in_kept_blocks() {
    const bool was = std::exchange(Browser::compares_layouts(), true);
    Browser b(400, 300, true);
    b.load_html("<!doctype html><style>p{font:20px Late,monospace;width:60px}</style><div><p id=p>AA AA AA</p></div><div><p>AA AA</p></div><i id=i>x</i>", Url::parse("https://fonts.test/"));
    b.update();
    std::string before, out, err;
    CHECK(b.js_engine().eval("var out = ''; p.offsetHeight", &before, &err));
    CHECK(b.js_engine().eval("const f = new FontFace('Late', 'url(" + data_url(make_font({{' ', 500, 0, 0}, {'A', 3000, 2900, 800}})) + ")'); f.load().then(() => { document.fonts.add(f); i.textContent = 'y'; out = p.offsetWidth + ' ' + p.scrollWidth })", nullptr, &err));
    for (int i = 0; i < 100 && out.empty(); ++i) {
        b.update(), b.tick_frame(false, 0.016f);
        CHECK(b.js_engine().eval("out", &out, &err));
    }
    CHECK(out == "60 120");
    CHECK(b.layout_stats().differences == 0);
    Browser::compares_layouts() = was;
}

// CSS Font Loading 3: what scripts see of fonts, and the ones that they bring; wanted values from Chromium
void test_script_fonts() {
    Browser b(400, 300, true);
    const std::string wide = data_url(make_font({{' ', 500, 0, 0}, {'A', 1000, 900, 800}})), narrow = data_url(make_font({{'A', 500, 400, 800}}));
    b.load_html("<!doctype html><style>@font-face{font-family:\"My Css\";src:url(" + wide + ");font-weight:bold;unicode-range:U+41-5A}@font-face{font-family:bad;src:url(data:font/ttf;base64,AAAA)}"
                "#s{font:700 20px Mine,monospace;position:absolute}</style><span id=s>AAAA</span><script>"
                "const W='" + wide + "',N='" + narrow + R"_(';
const F = document.fonts, s = document.getElementById('s'), log = [], ev = [], say = (...a) => log.push(a.join(' ')), width = () => Math.round(s.getBoundingClientRect().width);
const tell = p => p.then(v => 'ok ' + (Array.isArray(v) ? v.map(f => f.family + f.weight).join() : v.family), e => 'no ' + e.name);
for (const t of ['loadingdone', 'loadingerror']) F.addEventListener(t, e => ev.push(t + ':' + e.fontfaces.map(f => f.family)));
(async () => {
  say(F.size, F.status, [...F].map(f => [f.family, f.weight, f.style, f.stretch, f.unicodeRange, f.display, f.status].join('/')).join());
  say(F.check('16px "My Css"', 'A'), F.check('bold 16px "My Css"', 'a'), F.check('16px nofont'), F.check('16px sans-serif'));
  try { F.check('bogus'); } catch (e) { say(e.name); }
  say(await tell(F.load('bogus')), await tell(F.load('bold 16px "My Css"', 'a')), await tell(F.load('16px "my css"', 'A')), F.check('16px "My Css"', 'A'));
  say(await tell(F.load('16px nofont')), await tell(F.load('16px bad')), [...F].map(f => f.status).join());
  const f = new FontFace('Mine', 'url(' + W + ')', { weight: '700' }), before = width();
  say(f.status, f.family, f.weight, f.style, f.stretch, f.unicodeRange, f.display, F.has(f), f.load() === f.loaded);
  say(await tell(f.loaded), f.status, width() === before);
  F.add(f); say(F.size, F.has(f), width()); F.delete(f); say(F.size, width() === before); F.add(f); say(width()); F.clear(); say(F.size);
  const bytes = Uint8Array.from(atob(N.slice(N.indexOf(',') + 1)), c => c.charCodeAt(0));
  const g = new FontFace('Mine', bytes.buffer); say(await tell(g.loaded), g.status); F.add(g); say(width());
  const h = new FontFace('x', new Uint8Array(40)); say(h.status, await tell(h.loaded));
  const i = new FontFace('x', 'nonsense'); say(i.status, await tell(i.loaded), await tell(i.load()));
  const j = new FontFace('x', 'url(data:font/ttf;base64,AAAA)'); say(await tell(j.load()), j.status);
  say(new FontFace('x', 'url(x)', { weight: 'foo' }).status);
  const m = new FontFace('Third', 'url(' + W + ')'); F.add(m); s.style.fontFamily = 'Third'; width();
  say((await F.ready) === F, m.status, width());
  try { F.add(1); } catch (e) { say(e.name); }
  try { F.add([...F][0]); } catch (e) { say(e.name, F.delete([...F][0])); }
  say(ev.join(' ')); log.push('end');
})().catch(e => log.push('error ' + e));</script>)_", Url::parse("https://fonts.test/"));
    std::string out, err;
    for (int i = 0; i < 200 && !out.ends_with("end"); ++i) {
        b.update();
        b.tick_frame(false, 0.016f);
        CHECK(b.js_engine().eval("log.join('\\n')", &out, &err));
    }
    const std::string want =
        "2 loaded My Css/bold/normal/normal/U+41-5A/auto/unloaded,bad/normal/normal/normal/U+0-10FFFF/auto/unloaded\n"
        "false true true true\nSyntaxError\nno SyntaxError ok  ok My Cssbold true\nok  no NetworkError loaded,error\n"
        "unloaded Mine 700 normal normal U+0-10FFFF auto false true\nok Mine loaded true\n3 true 80\n2 true\n80\n2\nok Mine loaded\n40\n"
        "error no SyntaxError\nerror no SyntaxError no SyntaxError\nno NetworkError error\nerror\ntrue loaded 80\nTypeError\nInvalidModificationError false\n";
    CHECK(out.starts_with(want) && out.find("loadingdone:") != std::string::npos && out.find("loadingerror:bad") != std::string::npos);
    if (!out.starts_with(want) || !out.ends_with("end")) std::fprintf(stderr, "%s\n%s\n", out.c_str(), err.c_str());
}

// Fonts of scripts are asked for like those of rules: CORS, font-src, and each document for itself
void test_script_font_policies() {
    const Bytes wide = make_font({{'A', 1000, 900, 800}});
    const std::string file(wide.begin(), wide.end()), open = "font/ttf\r\nAccess-Control-Allow-Origin: *";
    const FileServer other({{"/open.ttf", {open, file}}, {"/closed.ttf", {"font/ttf", file}},
                            {"/frame.html", {"text/html", "<!doctype html><style>@font-face{font-family:C;src:url(closed.ttf)}</style><b id=b style='font:400 20px C,monospace'>AAAA</b>"}}});
    const FileServer own({{"/own.ttf", {"font/ttf", file}}});
    const std::string fonts = "const S = '" + own.origin + "', O = '" + other.origin + "', B = '" + data_url(wide) + R"_(', log = [];
const load = async (name, source) => { const f = new FontFace(name, source); await f.load().catch(() => {}); document.fonts.add(f); return f.status; };
const width = family => { const s = document.createElement('b'); s.style.cssText = `font:400 20px ${family},monospace;position:absolute`; s.textContent = 'AAAA'; document.body.append(s); const w = s.getBoundingClientRect().width; s.remove(); return Math.round(w) === 80; };
const bytes = Uint8Array.from(atob(B.slice(B.indexOf(',') + 1)), c => c.charCodeAt(0));
)_";
    const std::string script = fonts + R"_((async () => {
  for (const u of [S + '/own.ttf', O + '/open.ttf', O + '/closed.ttf', B]) log.push(await load('n' + log.length, 'url(' + u + ')'));
  log.push(await load('bytes', bytes), width('n0'), width('n1'), width('n2'), width('n3'), width('bytes'));
  for (const f of ['C1', 'C2']) log.push(await document.fonts.load('16px ' + f).then(() => 'rule', e => e.name));
  for (let i = 0; i < 9; ++i) log.push(await load('guess', 'url("' + i + '")'));
  log.push('end');
})();)_";
    const std::string rules = "<style>@font-face{font-family:C1;src:url(" + other.origin + "/open.ttf)}@font-face{font-family:C2;src:url(" + other.origin + "/closed.ttf)}</style>";
    const std::string guesses = ",error,error,error,error,error,error,error,error,error,end";
    auto run = [&](Browser& b) {
        std::string out, err;
        for (int i = 0; i < 400 && !out.ends_with("end"); ++i) {
            b.update();
            b.tick_frame(false, 0.016f);
            b.js_engine().eval("log.join()", &out, &err);
        }
        return out;
    };
    auto expect = [](const std::string& got, const std::string& want) {
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    };
    const std::string cors = "loaded,loaded,error,loaded,loaded,true,true,false,true,true,rule,NetworkError" + guesses;
    Browser b(400, 300, true);
    // The other site has the file already, in a page and then in a frame; that gives nothing to this one
    b.load_html("<!doctype html><style>@font-face{font-family:C;src:url(closed.ttf)}</style><b id=b style='font:400 20px C,monospace'>AAAA</b>", Url::parse(other.origin + "/"));
    b.update();
    std::string out;
    CHECK(b.js_engine().eval("Math.round(b.getBoundingClientRect().width)", &out) && out == "80");
    b.load_html("<!doctype html>" + rules + "<body><iframe src='" + other.origin + "/frame.html'></iframe><script>" + script + "</script>", Url::parse(own.origin + "/"));
    CHECK(expect(run(b), cors));
    // font-src is for what is fetched, not for bytes that the page has
    b.load_html("<!doctype html><meta http-equiv=Content-Security-Policy content=\"font-src 'self'\">" + rules + "<body><script>" + script + "</script>", Url::parse(own.origin + "/"));
    CHECK(expect(run(b), "loaded,error,error,error,loaded,true,false,false,false,true,NetworkError,NetworkError" + guesses));
    // A frame has fonts of its own, and the font-src of the page that wrote it, also in what it runs later
    const std::string frame = "<script>const log = parent.log, O = '" + other.origin + "', S = '" + own.origin + R"_(';
const load = async (when, u) => { const f = new FontFace('Inner', 'url(' + u + ')'); document.fonts.add(f); await f.load().catch(() => {}); log.push(when + f.status); };
(async () => {
  await load('now ', O + '/open.ttf'); await load('then ', O + '/open.ttf');
  setTimeout(async () => { await load('timer ', O + '/open.ttf'); await load('self ', S + '/own.ttf');
    log.push(document.fonts.size, parent.document.fonts.size, document.fonts === parent.document.fonts, [...document.fonts].map(f => f.family)[0], 'end'); });
})();</script>)_";
    std::string quoted;
    for (const char c : frame) quoted += c == '"' ? "&quot;" : std::string(1, c);
    for (const bool strict : {false, true}) {
        b.load_html(std::string("<!doctype html>") + (strict ? "<meta http-equiv=Content-Security-Policy content=\"font-src 'self'\">" : "") + "<body><script>const log = window.log = []; const mine = new FontFace('Outer', 'url(" + other.origin + "/open.ttf)'); document.fonts.add(mine);</script><iframe srcdoc=\"" + quoted + "\"></iframe>", Url::parse(own.origin + "/"));
        CHECK(expect(run(b), strict ? "now error,then error,timer error,self loaded,4,1,false,Inner,end" : "now loaded,then loaded,timer loaded,self loaded,4,1,false,Inner,end"));
    }
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Fonts of scripts leave the memory with the page or frame
void test_script_font_lifetime() {
    Browser b(400, 300, true);
    auto settle = [&] { for (int i = 0; i < 6; ++i) { b.tick_frame(false, 0.016f); b.update(); } };
    const std::string blank = "<!doctype html><p>A</p>";
    b.load_html(blank, Url::parse("https://font.test/"));
    settle();
    const size_t before = FontFile::count();
    for (int i = 0; i < 20; ++i) {
        const auto script = [&](int width) {
            const std::string url = data_url(make_font({{'A', width, width, 800}}));
            return "<p style='font-family:U,V'>A</p><script>const u = '" + url + "', bytes = Uint8Array.from(atob(u.slice(u.indexOf(',') + 1)), c => c.charCodeAt(0));"
                   "for (const f of [new FontFace('U', `url(${u})`), new FontFace('U', `url(${u})`, {weight: '700'}), new FontFace('V', bytes)]) { document.fonts.add(f); f.load(); }</script>";
        };
        b.load_html("<!doctype html>" + script(400 + i) + "<iframe id=f srcdoc=\"" + script(600 + i) + "\"></iframe>", Url::parse("https://font.test/"));
        settle();
        CHECK(FontFile::count() == before + 4); // the URL and the bytes, here and in the frame
        if (FontFile::count() != before + 4) std::fprintf(stderr, "  page %d: %zu files, %zu before\n", i, FontFile::count(), before);
    }
    CHECK(b.js_engine().eval("document.getElementById('f').remove()"));
    settle();
    CHECK(FontFile::count() == before + 2);
    b.load_html(blank, Url::parse("https://font.test/"));
    settle();
    CHECK(FontFile::count() == before);
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Another font with the same widths: no box moves, but the text on the screen is drawn again
void test_font_of_same_widths() {
    Browser b(400, 300, true);
    const std::string low = data_url(make_font({{'A', 1000, 900, 300}})), high = data_url(make_font({{'A', 1000, 900, 800}}));
    b.load_html("<!doctype html><style>body { margin: 0 } p { margin: 0; font: 50px/50px F, monospace }</style><p>AAAA</p>"
                "<script>const add = url => { const f = new FontFace('F', `url(${url})`); document.fonts.add(f); return f.load(); }; add('" + low + "')</script>", Url::parse("https://font.test/"));
    const auto settle = [&] { for (int i = 0; i < 6; ++i) { b.tick_frame(false, 0.016f); b.update(); b.render_software(); } };
    const auto row = [&](int y) { const auto& sw = b.software_renderer(); return sw.pixels()[(static_cast<size_t>(y) * sw.width() + 20) * 4u]; };
    settle();
    const auto dark = [&] { int n = 0; for (int y = 0; y < 50; ++y) n += row(y) < 128; return n; };
    const int before = dark();
    CHECK(before >= 13 && before <= 17);
    CHECK(b.js_engine().eval("document.fonts.clear(); add('" + high + "'); 0"));
    settle();
    const int after = dark();
    CHECK(after >= 38 && after <= 42);
    if (after < 38) std::fprintf(stderr, "  rows: %d, then %d\n", before, after);
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Kerning by GPOS: single pairs, then classes, both in extension subtables
void test_kerning() {
    FontOptions opt;
    Bytes& g = opt.gpos;
    auto words = [&](std::initializer_list<int> list) { for (const int v : list) u16(g, v); };
    words({1, 0, 10, 30, 44});
    words({1}); add(g, {'l', 'a', 't', 'n'}); words({8, 4, 0, 0, 0xFFFF, 1, 0}); // scripts
    words({1}); add(g, {'k', 'e', 'r', 'n'}); words({8, 0, 1, 0});              // features
    words({1, 4, 9, 0, 2, 10, 18, 1, 2, 0, 16, 1, 2, 0, 32});                   // a lookup with two subtables
    words({1, 18, 4, 0, 1, 12, 1, 2, -100, 1, 1, 1});                           // A and B: 100 closer
    words({2, 24, 4, 0, 34, 44, 2, 2, 0, 0, 0, 60, 2, 1, 1, 3, 0, 2, 1, 2, 2, 1, 1, 3, 1, 1}); // B and the third: 60 wider
    const Bytes font = make_font({{'A', 500, 500, 500}, {'B', 500, 500, 500}, {0x42F, 500, 500, 500}}, opt);
    const auto f = FontFile::load(font);
    CHECK(f && f->has_kerning() && f->kerning(1, 2) == -100 && f->kerning(2, 3) == 60);
    CHECK(f && f->kerning(2, 1) == 0 && f->kerning(1, 3) == 0 && f->kerning(3, 3) == 0);
    FontEngine e;
    CHECK(e.register_web_font("k", 400, false, font.data(), font.size()));
    FontFamilyList list;
    list.names = {"k"};
    CHECK(near(e.measure_text("AB", FontFamily::Sans, 100.0f, 400, false, &list), 90.0f));
    CHECK(near(e.measure_text("AB\xD0\xAF", FontFamily::Sans, 100.0f, 400, false, &list), 146.0f));
    FontFamilyList plain = list; // a list in use stays as it is
    plain.kerning = false;
    CHECK(near(e.measure_text("AB", FontFamily::Sans, 100.0f, 400, false, &plain), 100.0f));
    CHECK(near(e.measure_text("AB\xD0\xAF", FontFamily::Sans, 100.0f, 400, false, &plain), 150.0f));
}

// A frame that a script had laid out before its font arrived gets a new layout
void test_frame_font_after_layout() {
    const std::string face = "@font-face{font-family:F;src:url(" + data_url(make_font({{'A', 700, 700, 800}})) + ")}";
    Browser b(400, 300, true);
    b.load_html("<!DOCTYPE html><iframe id=f srcdoc=\"<span id=a>A</span>\"></iframe>", Url::parse("https://font.test/"));
    for (int i = 0; i < 3; ++i) { b.tick_frame(true, 0.016f); b.update(); }
    Node* f = b.document()->get_element_by_id("f");
    const std::string add = "const s = document.createElement('style'); s.textContent = '" + face + "span{font:100px F}'; document.head.append(s); a.offsetWidth;";
    CHECK(f && b.js_engine().eval_in_iframe(f, add, "", nullptr));
    for (int i = 0; i < 3; ++i) { b.tick_frame(true, 0.016f); b.update(); }
    CHECK(f && b.js_engine().eval_in_iframe(f, "document.documentElement.title = Math.round(a.getBoundingClientRect().width)", "", nullptr) &&
          f->iframe_doc->document_element()->attr("title") == "70");
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// A frame has the @font-face rules of its own document only
void test_frame_fonts() {
    auto face = [](const char* family, int advance) {
        return std::string("@font-face{font-family:") + family + ";src:url(" + data_url(make_font({{'A', advance, advance, 800}})) + ")}";
    };
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>" + face("F", 700) + face("P", 300) + "span{font:100px F}</style><span id=a>A</span><iframe id=f srcdoc=\"<style>" + face("F", 500) +
                "</style><span id=a style='font:100px F'>A</span><span id=p style='font:100px P,F'>A</span>\"></iframe>", Url::parse("https://font.test/"));
    for (int i = 0; i < 4; ++i) { b.tick_frame(true, 0.016f); b.update(); }
    std::string res, err;
    CHECK(b.js_engine().eval("document.getElementById('a').getBoundingClientRect().width", &res) && near(static_cast<float>(std::atof(res.c_str())), 70.0f));
    Node* f = b.document()->get_element_by_id("f");
    CHECK(f && b.js_engine().eval_in_iframe(f, "const c = document.createElement('canvas').getContext('2d'); c.font = '100px F'; "
        "document.documentElement.title = [...['a','p'].map(i => Math.round(document.getElementById(i).getBoundingClientRect().width)), Math.round(c.measureText('A').width)].join()", "", &err));
    CHECK(f && f->iframe_doc && f->iframe_doc->document_element()->attr("title") == "50,50,50"); // the last one on a canvas
    if (f && f->iframe_doc) std::fprintf(stderr, "  frame fonts: %s %s\n", std::string(f->iframe_doc->document_element()->attr("title")).c_str(), err.c_str());
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Pages with one font engine, as tabs: the same family is another file in each, in frames with the same number, too
void test_fonts_of_pages() {
    const auto engine = std::make_shared<FontEngine>();
    const auto face = [](int advance) { return "<style>@font-face{font-family:F;src:url(" + data_url(make_font({{'A', advance, advance, 800}, {0xE123, advance, advance, 800}})) + ")} span{font:100px F}</style>"; };
    const auto turn = [](Browser& b) { for (int i = 0; i < 4; ++i) { b.tick_frame(true, 0.016f); b.update(); } };
    const auto widths = [](Browser& b) {
        std::string out, err;
        b.js_engine().eval("(() => { const c = document.createElement('canvas').getContext('2d'); c.font = '100px F'; const w = (d) => Math.round(d.getElementById('a').getBoundingClientRect().width);"
                           "return [w(document), w(f.contentDocument), Math.round(c.measureText('A').width)].join() })()", &out, &err);
        return out + err;
    };
    const auto html = [&](int page, int frame) { return "<!DOCTYPE html>" + face(page) + "<span id=a>A</span><iframe id=f srcdoc=\"" + face(frame) + "<span id=a>A</span>\"></iframe>"; };
    auto one = std::make_unique<Browser>(400, 300, true, DeviceProfile::Desktop, engine);
    Browser two(400, 300, true, DeviceProfile::Desktop, engine), none(400, 300, true, DeviceProfile::Desktop, engine);
    one->load_html(html(700, 500), Url::parse("https://one.test/"));
    two.load_html(html(300, 200), Url::parse("https://two.test/"));
    none.load_html("<!DOCTYPE html><style>span{font:100px F}</style><span id=a>A</span><iframe id=f srcdoc='<span id=a>A</span>'></iframe>", Url::parse("https://none.test/"));
    for (int i = 0; i < 2; ++i) for (Browser* b : {one.get(), &two, &none}) turn(*b);
    const std::string plain = widths(none);
    CHECK(widths(*one) == "70,50,70" && widths(two) == "30,20,30" && plain.find("70") == plain.npos && plain.find("30") == plain.npos);
    // A font that the engine has without a page is for all pages, after their own
    const Bytes common = make_font({{'A', 900, 900, 800}});
    CHECK(engine->register_web_font("F", 400, false, common.data(), common.size()));
    for (Browser* b : {&two, &none}) { b->js_engine().eval("document.getElementById('a').textContent = 'A'", nullptr, nullptr); turn(*b); }
    CHECK(widths(two) == "30,20,30" && widths(none).substr(0, 2) == "90");
    one.reset();
    two.js_engine().eval("document.body.append('x')", nullptr, nullptr);
    turn(two);
    CHECK(widths(two) == "30,20,30");
}

// Text has the size that the style gives, also between whole pixels and above and below the usual ones
void test_font_sizes() {
    FontEngine e;
    const Bytes f = make_font({{'A', 1000, 1000, 800}, {0x42F, 1000, 500, 500}});
    CHECK(e.register_web_font("s", 400, false, f.data(), f.size()));
    FontFamilyList list;
    list.names = {"s"};
    for (const float size : {0.5f, 3.0f, 12.8f, 13.3333f, 18.72f, 127.5f, 700.0f, 5000.0f}) {
        CHECK(near(e.measure_text("AAA", FontFamily::Sans, size, 400, false, &list), size * 3.0f, size * 0.002f + 0.03f));
        CHECK(near(e.measure_text("A\xD0\xAF", FontFamily::Sans, size, 400, false, &list), size * 2.0f, size * 0.002f + 0.03f));
        const FontMetrics m = e.metrics(FontFamily::Sans, size, 400, false, &list);
        CHECK(near(m.ascent, size * 0.8f, 0.51f) && near(m.descent, size * 0.2f, 0.51f));
        CHECK(near(static_cast<float>(e.glyph('A', FontFamily::Sans, size, 400, false, &list).width), std::clamp(size, kMinGlyphPx, kMaxGlyphPx), 1.0f));
    }
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>@font-face{font-family:P;src:url(" + data_url(f) + ")}body{margin:0;font-family:P;font-size:600px;line-height:600px}</style>A", Url{});
    b.render_software();
    const auto& sw = b.software_renderer();
    auto dark = [&](int x, int y) { return sw.pixels()[(static_cast<size_t>(y) * sw.width() + static_cast<size_t>(x)) * 4u] < 60; };
    CHECK(dark(3, 3) && dark(596, 200) && dark(300, 476) && !dark(604, 200) && !dark(300, 484));
    b.load_html("<!DOCTYPE html><style>body{margin:0;font-size:20px}.z{font-size:0}</style><p id=p><b id=a style='font-size:smaller;font-weight:lighter'>a</b>"
                "<b id=b style='font-size:xxx-large'><i id=c style='font-weight:bolder'>c</i></b><i id=d style='font-weight:bolder'>d</i></p><div class=z id=z>none <span id=s>x</span></div>", Url{});
    b.update();
    std::string got;
    if (b.js_engine().available()) {
        CHECK(b.js_engine().eval("['a','b','c','d','z','s'].map(i => { const s = getComputedStyle(document.getElementById(i)); return parseFloat(s.fontSize).toFixed(1) + '/' + s.fontWeight; }).join(' ')", &got));
        CHECK(got == "16.7/100 48.0/700 48.0/900 20.0/700 0.0/400 0.0/400");
        CHECK(b.js_engine().eval("document.getElementById('z').offsetHeight + ' ' + document.getElementById('z').scrollWidth", &got) && got == "0 800");
    }
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;

    // Layout measures with the size itself, not with that of a text before it
    Browser wide(1300, 200, true);
    wide.load_html("<!doctype html><style>@font-face{font-family:q;src:url(" + data_url(f) + ")}p{font-family:q;margin:0;width:max-content}</style>"
                "<p id=a style='font-size:14px'>AAAAAAAAAA<p id=b style='font-size:14.4px'>AAAAAAAAAA<p id=c style='font-size:13.6px'>AAAAAAAAAA<p id=d style='font-size:4px'>AAAAAAAAAA", Url{});
    for (int i = 0; i < 5; ++i) { wide.tick_frame(false, 0.016f); wide.update(); }
    for (const auto& [id, width] : {std::pair{"a", 140.0f}, {"b", 144.0f}, {"c", 136.0f}, {"d", 40.0f}}) {
        const LayoutBox* box = wide.layout_root()->find_box(wide.document()->get_element_by_id(id));
        CHECK(box && near(box->content_box.w, width, 0.1f));
    }
    const_cast<Document*>(wide.document())->on_node_destroyed = nullptr;
}

// Icon fonts make one glyph of a word
void test_ligatures() {
    FontOptions opt;
    auto numbers = [&](std::initializer_list<int> v) { for (const int i : v) u16(opt.gsub, i); };
    numbers({1, 0, 10, 30, 44, 1});
    add(opt.gsub, {'l', 'a', 't', 'n'});
    numbers({8, 4, 0, 0, 0xFFFF, 1, 0, 1});
    add(opt.gsub, {'l', 'i', 'g', 'a'});
    numbers({8, 0, 1, 0, 1, 4, 4, 0, 1, 8});
    numbers({1, 8, 1, 14, 1, 1, 1, 2, 6, 14, 5, 3, 2, 3, 6, 2, 2}); // glyphs 1 2 3 are 5, 1 2 are 6
    const Bytes f = make_font({{'A', 1000, 1000, 100}, {'B', 1000, 1000, 100}, {'C', 1000, 1000, 100}, {0x42F, 1000, 1000, 100}, {0xE000, 500, 500, 800}, {0xE001, 700, 700, 100}}, opt);
    FontEngine e;
    CHECK(e.register_web_font("lig", 400, false, f.data(), f.size()));
    const auto list = make_font_family_list({"lig"});
    FontFamilyList spaced = *list;
    spaced.ligatures = false;
    const struct { const char* text; float width, alone; } cases[] = {
        {"ABC", 50, 300}, {"AB", 70, 200}, {"ABA", 170, 300}, {"CAB", 170, 300}, {"AAB", 170, 300}, {"BC", 200, 200}, {"ABCABC", 100, 600},
        {"AB\xD0\xAF", 170, 300}, {"A\xE2\x80\x8C" "B", 200, 200},
    };
    for (const auto& c : cases) {
        const bool ok = near(e.measure_text(c.text, FontFamily::Sans, 100.0f, 400, false, list.get()), c.width) &&
                        near(e.measure_text(c.text, FontFamily::Sans, 100.0f, 400, false, &spaced), c.alone);
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  ligature: %s\n", c.text);
    }
    const auto glyphs = e.shape_text("ABC", FontFamily::Sans, 100.0f, 400, false, list.get());
    CHECK(glyphs.size() == 1);
    CHECK(near(ink(e.glyph(glyphs[0].codepoint, FontFamily::Sans, 100.0f, 400, false, list.get())), 4000.0f, 1.0f));

    Browser b(1300, 300, true);
    b.load_html("<!doctype html><style>@font-face{font-family:q;src:url(" + data_url(f) + ")}body{font:100px q}p{margin:0;width:max-content}</style>"
                "<p id=a>ABC<p id=b style='letter-spacing:1px'>ABC<p id=c style='font-variant-ligatures:none'>ABC<p id=d style='font-feature-settings:\"kern\", \"liga\" 0'>ABC"
                "<p id=e style='letter-spacing:1px'><span style='letter-spacing:normal'>ABC</span>", Url{});
    for (int i = 0; i < 5; ++i) { b.tick_frame(false, 0.016f); b.update(); }
    for (const auto& [id, width] : {std::pair{"a", 50.0f}, {"b", 303.0f}, {"c", 300.0f}, {"d", 300.0f}, {"e", 50.0f}}) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(id));
        CHECK(box && near(box->content_box.w, width, 1.1f));
    }
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Features that give another glyph: by a list, by a distance, and by the number of the alternative
void test_font_features() {
    FontOptions opt;
    auto numbers = [&](std::initializer_list<int> v) { for (const int i : v) u16(opt.gsub, i); };
    numbers({1, 0, 10, 34, 72, 1});
    add(opt.gsub, {'l', 'a', 't', 'n'});
    numbers({8, 4, 0, 0, 0xFFFF, 3, 0, 1, 2, 3});
    add(opt.gsub, {'s', 's', '0', '1'});
    numbers({20});
    add(opt.gsub, {'t', 'n', 'u', 'm'});
    numbers({26});
    add(opt.gsub, {'z', 'e', 'r', 'o'});
    numbers({32, 0, 1, 2, 0, 1, 0, 0, 1, 1, 3, 8, 30, 50});
    numbers({1, 0, 1, 8, 2, 8, 1, 4, 1, 1, 1});             // tnum: glyph 1 is 4
    numbers({1, 0, 1, 8, 1, 6, 2, 1, 1, 2});                // zero: glyph 2 is 4
    numbers({3, 0, 1, 8, 1, 8, 1, 14, 1, 1, 1, 2, 5, 6});   // ss01: glyph 1 is 5 or 6
    const Bytes f = make_font({{'A', 1000, 1000, 100}, {'B', 900, 900, 100}, {'C', 800, 800, 100}, {0x42F, 600, 600, 100}, {0xE000, 500, 500, 100}, {0xE001, 700, 700, 100}}, opt);
    Browser b(1300, 700, true);
    b.load_html("<!doctype html><style>@font-face{font-family:q;src:url(" + data_url(f) + ")}body{font:100px/20px q}p{margin:0;width:max-content}</style>"
                "<p>ABC<p style='font-variant-numeric:tabular-nums'>ABC<p style='font-variant-numeric:slashed-zero tabular-nums'>ABC<p style='font-variant:slashed-zero'>ABC"
                "<p style='font-feature-settings:\"ss01\"'>ABC<p style='font-feature-settings:\"ss01\" 2'>ABC<p style='font-feature-settings:\"ss01\" 3'>ABC"
                "<p style='font-variant-numeric:tabular-nums;font-feature-settings:\"tnum\" off'>ABC<p style='font-variant-numeric:tabular-nums;font:100px/20px q'>ABC", Url{});
    for (int i = 0; i < 5; ++i) { b.tick_frame(false, 0.016f); b.update(); }
    std::string out, err;
    if (!b.js_engine().available()) return;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('p')].map(p => Math.round(p.getBoundingClientRect().width)).join()", &out, &err));
    CHECK(out == "270,230,200,240,220,240,270,270,270");
    if (out != "270,230,200,240,220,240,270,270,270") std::fprintf(stderr, "  features: %s %s\n", out.c_str(), err.c_str());
    CHECK(b.js_engine().eval("[1,2,3,4,8].map(i => { const s = getComputedStyle(document.querySelectorAll('p')[i]); return [s.fontVariantNumeric, s.fontVariant, s.fontFeatureSettings, s.fontKerning].join('/'); }).join()", &out, &err));
    CHECK(out == "tabular-nums/tabular-nums/normal/auto,tabular-nums slashed-zero/tabular-nums slashed-zero/normal/auto,slashed-zero/slashed-zero/normal/auto,normal/normal/\"ss01\"/auto,normal/normal/normal/auto");
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// font-variant-caps: the small capitals of a font, or its capitals in a smaller size. Values as in Chromium
void test_font_capitals() {
    const auto make = [](bool own) {
        FontOptions opt;
        auto numbers = [&](std::initializer_list<int> v) { for (const int i : v) u16(opt.gsub, i); };
        if (own) { // smcp: glyph 5 is 7
            numbers({1, 0, 10, 30, 44, 1});
            add(opt.gsub, {'l', 'a', 't', 'n'});
            numbers({8, 4, 0, 0, 0xFFFF, 1, 0, 1});
            add(opt.gsub, {'s', 'm', 'c', 'p'});
            numbers({8, 0, 1, 0, 1, 4, 1, 0, 1, 8, 2, 8, 1, 7, 1, 1, 5});
        }
        return make_font({{'1', 500, 500, 100}, {'A', 1000, 1000, 100}, {'B', 800, 800, 100}, {'S', 600, 600, 100}, {'a', 400, 400, 100}, {0xDF, 450, 450, 100}, {0xE000, 650, 650, 100}}, opt);
    };
    const auto page = [&](const std::string& body) {
        return "<!doctype html><meta charset=utf-8><style>@font-face{font-family:q;src:url(" + data_url(make(false)) + ")}@font-face{font-family:r;src:url(" + data_url(make(true)) +
               ")}body{font:100px/20px q}p,i{margin:0;width:max-content}p>b{font-weight:400}</style>" + body;
    };
    std::string body;
    for (const char* family : {"q", "r"})
        for (const char* css : {"normal", "small-caps", "all-small-caps", "petite-caps", "unicase", "titling-caps", "small-caps;font-synthesis:none"})
            body += "<p style='font-family:" + std::string(family) + ";font-variant-caps:" + css + "'>aB1</p>";
    body += "<p style='font-variant:small-caps'>\xC3\x9F</p><p style='font-variant:small-caps;letter-spacing:5px'>a\xC3\x9F</p><p style='font:small-caps 100px/20px q'>a<b style='font:100px q'>a</b></p>"
            "<section style='font:initial;font-size:20px'><i style='font-style:normal'>hello</i><br><i style='font-style:normal;font-variant:small-caps'>hello</i><br><i style='font-style:normal;font-size:14px'>HELLO</i></section><div id=d>";
    Browser b(1300, 900, true);
    b.load_html(page(body), Url{});
    for (int i = 0; i < 5; ++i) { b.tick_frame(false, 0.016f); b.update(); }
    if (!b.js_engine().available()) return;
    const auto is = [&](const char* code, const std::string& want) {
        std::string out, err;
        const bool ok = b.js_engine().eval(code, &out, &err) && out == want;
        if (!ok) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", out.c_str(), err.c_str(), want.c_str());
        return ok;
    };
    CHECK(is("[...document.querySelectorAll('p')].map(p => Math.round(p.getBoundingClientRect().width)).join()", "170,200,176,200,146,170,170," "170,195,176,195,146,170,195," "84,169,110"));
    CHECK(is("(() => { const [a, b, c] = [...document.querySelectorAll('i')].map(i => i.getBoundingClientRect().width); return b > a && b === c; })()", "true"));
    CHECK(is("(() => { const out = [], s = getComputedStyle(d); for (const [p, v] of [['font-variant', 'small-caps'], ['font-variant', 'small-caps tabular-nums ruby'], ['font-variant', 'none'], ['font-variant', 'small-caps unicase'],"
             "['font-variant-caps', 'SMALL-CAPS'], ['font-variant-caps', 'x'], ['font', 'small-caps 12px a'], ['font', 'all-small-caps 12px a'], ['font-variant-east-asian', 'ruby jis78 full-width'], ['font-variant-east-asian', 'jis78 jis83'], ['font-variant', 'jis04 no-common-ligatures']]) {"
             "d.style.cssText = ''; d.style.setProperty(p, v); out.push(d.style.cssText + ' ' + [s.fontVariantCaps, s.fontVariantEastAsian, s.fontVariantNumeric].join() + ' ' + s.fontVariant + ' ' + s.font); } return out.join('|'); })()",
             "font-variant: small-caps; small-caps,normal,normal small-caps small-caps 100px / 20px q|font-variant: small-caps tabular-nums ruby; small-caps,ruby,tabular-nums small-caps tabular-nums ruby |"
             "font-variant: none; normal,normal,normal none | normal,normal,normal normal 100px / 20px q|font-variant-caps: small-caps; small-caps,normal,normal small-caps small-caps 100px / 20px q| normal,normal,normal normal 100px / 20px q|"
             "font: small-caps 12px a; small-caps,normal,normal small-caps small-caps 12px a| normal,normal,normal normal 100px / 20px q|font-variant-east-asian: jis78 full-width ruby; normal,jis78 full-width ruby,normal jis78 full-width ruby |"
             " normal,normal,normal normal 100px / 20px q|font-variant: no-common-ligatures jis04; normal,jis04,normal no-common-ligatures jis04 "));
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// The font of a canvas is parsed as in a style sheet. Answers of Chromium
void test_canvas_fonts() {
    Browser b(1280, 720, true);
    b.load_html("<!doctype html><style>@font-face{font-family:q;src:url(" + data_url(make_font({{'A', 1000, 1000, 100}, {'a', 400, 400, 100}})) + ")}body{font:20px/2 serif}canvas{font:30px/3 sans-serif}</style><canvas id=c><a id=a href=x>x</a></canvas><p style='font-family:q'>a", Url{});
    for (int i = 0; i < 5; ++i) { b.tick_frame(false, 0.016f); b.update(); }
    if (!b.js_engine().available()) return;
    const auto is = [&](const char* code, const std::string& want) {
        std::string out, err;
        const bool ok = b.js_engine().eval(code, &out, &err) && out == want;
        if (!ok) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", out.c_str(), err.c_str(), want.c_str());
        return ok;
    };
    CHECK(is(R"JS(globalThis.g = c.getContext('2d'); ['bold 20px/30px x','700 20px x','600 20px A B, "c d",\'e\'','italic 20px serif','oblique 20px serif','2em x','2rem x','150% x','larger x','12pt x','condensed 20px x','small-caps 20px x','unicase 20px x','normal normal 20px x','20px','20px/1','inherit','initial','20px inherit','var(--a)','calc(10px + 1em) x','0px x','-1px x','20PX X','  20px   x ','20px x;','20px x !important','20px 1a','20px "a"b','100 20px x','lighter 20px x','bolder 20px x','1000 20px x','1001 20px x','bold bold 20px x','20.55px x','1e1px x','20px system-ui','1in x'].map(f => { g.font = '11px z'; g.font = f; return g.font; }).join('|'))JS",
             R"(bold 20px x|bold 20px x|600 20px "A B", "c d", e|italic 20px serif|italic 20px serif|60px x|32px x|45px x|36px x|16px x|20px x|small-caps 20px x|11px z|20px x|11px z|11px z|11px z|11px z|11px z|11px z|40px x|0px x|11px z|20px X|20px x|11px z|11px z|11px z|11px z|100 20px x|100 20px x|bold 20px x|1000 20px x|11px z|11px z|20.55px x|10px x|20px system-ui|96px x)"));
    CHECK(is("(() => { const o = []; g.font = '11px z'; g.fontStretch = 'condensed'; o.push(g.font); g.font = '12px z'; o.push(g.fontStretch); g.font = 'expanded 12px z'; o.push(g.font, g.fontStretch); g.fontKerning = 'none'; g.font = '13px z'; o.push(g.fontKerning);"
             "c.style.fontSize = '50px'; o.push(g.font); g.font = '2em z'; o.push(g.font); c.style.fontSize = '10px'; c.style.fontWeight = 'bold'; g.font = 'bolder 1em z'; o.push(g.font); g.fontVariantCaps = 'small-caps'; o.push(g.font); g.fontVariantCaps = 'bogus';"
             "o.push(g.fontVariantCaps); g.fontVariantCaps = 'unicase'; o.push(g.font); g.font = 'italic small-caps 9px z'; o.push(g.fontVariantCaps); g.fontVariantCaps = 'normal'; o.push(g.font); g.save(); g.fontVariantCaps = 'unicase'; g.restore(); o.push(g.fontVariantCaps); g.reset(); o.push(g.font);"
             "const d = document.createElement('canvas').getContext('2d'); d.font = '2em z'; o.push(d.font); return o.join('|'); })()",
             "11px z|normal|12px z|expanded|none|13px z|100px z|900 10px z|small-caps 900 10px z|small-caps|900 10px z|small-caps|italic 9px z|normal|10px sans-serif|20px z"));
    CHECK(is("g.font = '100px q'; [g.measureText('aA').width, (g.fontVariantCaps = 'small-caps', g.measureText('aA').width), (g.fontVariantCaps = 'all-small-caps', g.measureText('aA').width), (g.font = '100px q', g.measureText('aA').width)].map(Math.round).join()", "140,170,140,140"));
    // The focus ring
    CHECK(is("(() => { const red = () => { const d = g.getImageData(0, 0, 50, 50).data; let n = 0; for (let i = 3; i < d.length; i += 4) n += d[i] > 0; return n > 0; }, o = [], e = (f) => { try { return f(); } catch (x) { return x.name; } };"
             "g.reset(); g.beginPath(); g.rect(10, 10, 20, 20); g.drawFocusIfNeeded(a); o.push(red()); a.focus(); g.globalAlpha = 0; g.drawFocusIfNeeded(a); o.push(red(), g.globalAlpha, g.lineWidth); g.reset(); const p = new Path2D; p.rect(5, 5, 9, 9); g.drawFocusIfNeeded(p, a); o.push(red(), e(() => g.drawFocusIfNeeded()), e(() => g.drawFocusIfNeeded({}, a))); return o.join(); })()",
             "false,true,0,1,true,TypeError,TypeError"));
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Paints of COLR version 1; the paints inside follow behind the one that has them
Bytes paint(int format, const std::vector<int>& values, const std::vector<Bytes>& inside = {}) {
    Bytes b;
    u8(b, format);
    size_t at = format == 32 ? 8 : 1 + inside.size() * 3 + values.size() * 2;
    const auto offset = [&](size_t i) { u8(b, 0); u16(b, static_cast<int>(at)); at += inside[i].size(); };
    if (!inside.empty()) offset(0);
    if (format == 32) u8(b, values[0]); // the mode
    if (inside.size() > 1) offset(1);
    if (format != 32) for (const int v : values) u16(b, v);
    for (const Bytes& i : inside) add(b, i);
    return b;
}
Bytes paint_solid(int entry, int alpha = 0x4000) { return paint(2, {entry, alpha}); }
Bytes paint_glyph(int gid, const Bytes& fill) { return paint(10, {gid}, {fill}); }
Bytes color_line(const std::vector<std::pair<int, int>>& stops, int extend = 0) { // place, palette entry
    Bytes b;
    u8(b, extend);
    u16(b, static_cast<int>(stops.size()));
    for (const auto& [at, entry] : stops) { u16(b, at); u16(b, entry); u16(b, 0x4000); }
    return b;
}

// Glyphs in several colours, by layers (version 0) and by a graph of paints (version 1)
void test_color_glyphs() {
    enum { S = 1, T, A, B, First }; // glyphs: 1000 x 800, 400 x 400, those of version 0, then those of version 1
    const Bytes red = paint_solid(0), blue = paint_solid(1), green = paint_solid(2);
    Bytes layers_of; // PaintColrLayers
    for (const int v : {1, 2, 0, 0, 0, 0}) u8(layers_of, v);
    const auto glyph_ref = [](int gid) { Bytes b; u8(b, 11); u16(b, gid); return b; };
    std::vector<Bytes> paints = {
        paint_glyph(S, paint(4, {0, 0, 1000, 0, 0, 1000}, {color_line({{0, 0}, {0x4000, 1}})})),                      // linear
        paint(14, {200, 100}, {paint_glyph(T, paint_solid(2, 0x2000))}),                                              // moved, half transparent
        paint(32, {7}, {paint_glyph(T, red), paint_glyph(S, blue)}),                                                  // red where no blue is: nothing
        paint(32, {8}, {paint_glyph(T, red), paint_glyph(S, blue)}),                                                  // blue without the red part
        paint_glyph(S, paint(6, {500, 400, 0, 500, 400, 400}, {color_line({{0, 0}, {0x2000, 0}, {0x2000, 1}, {0x4000, 1}})})), // radial
        paint_glyph(S, paint(8, {500, 400, -0x4000, 0x4000}, {color_line({{0, 0}, {0x2000, 0}, {0x2000, 1}, {0x4000, 1}})})),  // sweep
        paint(26, {0x2000, 400, 400}, {paint_glyph(T, red)}),                                                         // turned by 90 degrees around its corner
        layers_of,
        paint(32, {3}, {glyph_ref(First + 7), paint(16, {0x2000, 0x2000}, {paint_glyph(S, green)})}),                 // another glyph over a small one
        paint_glyph(S, paint_glyph(T, red)),                                                                          // a shape in a shape
        green,                                                                                                        // everything, up to the clip box
        glyph_ref(First + 11),                                                                                        // itself
        paint(32, {23}, {paint_glyph(T, paint_solid(3)), paint_glyph(S, paint_solid(4))}),                            // multiplied
        paint_glyph(S, paint(4, {0, 0, 500, 0, 0, 1000}, {color_line({{0, 0}, {0x2000, 0}, {0x2000, 1}, {0x4000, 1}}, 2)})),   // reflected
    };
    const std::vector<Bytes> list = {paint_glyph(S, red), paint_glyph(T, blue)};
    const int count = static_cast<int>(paints.size());
    Bytes colr;
    const auto records = [](const std::vector<Bytes>& all, size_t head) {
        std::vector<uint32_t> out;
        size_t at = head;
        for (const Bytes& p : all) { out.push_back(static_cast<uint32_t>(at)); at += p.size(); }
        return out;
    };
    const size_t base = 34, layers = base + 12, graph = layers + 12;
    Bytes graph_list, layer_list, clip;
    u32(graph_list, static_cast<uint32_t>(count));
    const auto at = records(paints, 4 + paints.size() * 6);
    for (int i = 0; i < count; ++i) { u16(graph_list, First + i); u32(graph_list, at[static_cast<size_t>(i)]); }
    for (const Bytes& p : paints) add(graph_list, p);
    u32(layer_list, static_cast<uint32_t>(list.size()));
    for (const uint32_t v : records(list, 4 + list.size() * 4)) u32(layer_list, v);
    for (const Bytes& p : list) add(layer_list, p);
    u8(clip, 1);
    u32(clip, 1);
    u16(clip, First + 10);
    u16(clip, First + 10);
    u8(clip, 0);
    u16(clip, 12);
    u8(clip, 1);
    for (const int v : {100, -100, 300, 200}) u16(clip, v);
    for (const int v : {1, 2}) u16(colr, v);
    u32(colr, base);
    u32(colr, layers);
    u16(colr, 3);
    u32(colr, static_cast<uint32_t>(graph));
    u32(colr, static_cast<uint32_t>(graph + graph_list.size()));
    u32(colr, static_cast<uint32_t>(graph + graph_list.size() + layer_list.size()));
    u32(colr, 0);
    u32(colr, 0);
    for (const int v : std::initializer_list<int>{A, 0, 2, B, 2, 1}) u16(colr, v);
    for (const int v : std::initializer_list<int>{S, 0, T, 1, T, 0xFFFF}) u16(colr, v); // the last one in the colour of the text
    add(colr, graph_list);
    add(colr, layer_list);
    add(colr, clip);
    Bytes cpal;
    for (const int v : {0, 5, 1, 5, 0, 14, 0}) u16(cpal, v);
    for (const uint32_t bgra : {0x0000FFFFu, 0xFF0000FFu, 0x00FF00FFu, 0x0080FFFFu, 0x8080FFFFu}) u32(cpal, bgra);
    std::vector<Glyph> glyphs = {{'s', 1000, 1000, 800}, {'t', 1000, 400, 400}};
    for (int i = 0; i < count + 2; ++i) glyphs.push_back({static_cast<uint32_t>('A' + i), 1000, 10, 10});
    const FontOptions opt{.colr = colr, .cpal = cpal};
    const Bytes bytes = make_font(glyphs, opt);
    const auto f = FontFile::load(bytes);
    CHECK(f != nullptr);
    if (!f) return;
    // The colour of a place in font units; nothing outside of the picture
    const auto color = [&](int gid, int x, int y, Color text = Color::black()) {
        GlyphBitmap g;
        if (!draw_color_glyph(*f, static_cast<uint32_t>(gid), 100.0f, text, g)) return std::string("no picture");
        const int px = x / 10 - g.bearing_x, py = g.bearing_y - y / 10 - 1;
        if (!g.color || px < 0 || py < 0 || px >= g.width || py >= g.height) return std::string("-");
        const uint8_t* c = g.color->rgba.data() + (static_cast<size_t>(py) * static_cast<size_t>(g.width) + static_cast<size_t>(px)) * 4u;
        char buf[16];
        std::snprintf(buf, sizeof buf, "%02x%02x%02x%02x", c[0], c[1], c[2], c[3]);
        return c[3] ? std::string(buf) : std::string("-");
    };
    const auto is = [&](int gid, int x, int y, const char* want) {
        const std::string got = color(gid, x, y);
        if (got != want) std::fprintf(stderr, "  glyph %d at %d,%d: %s, not %s\n", gid, x, y, got.c_str(), want);
        return got == want;
    };
    const char *kRed = "ff0000ff", *kBlue = "0000ffff", *kGreen = "00ff00ff";
    CHECK(is(S, 10, 10, "no picture"));
    CHECK(is(A, 100, 100, kBlue) && is(A, 600, 100, kRed) && is(A, 100, 600, kRed) && is(A, 100, 900, "-"));
    CHECK(is(B, 100, 100, "000000ff") && color(B, 100, 100, Color::rgb(1, 2, 3)) == "010203ff");
    CHECK(is(First, 5, 400, "fe0001ff") && is(First, 995, 100, "0100feff"));
    CHECK(is(First + 1, 250, 150, "00ff0080") && is(First + 1, 590, 490, "00ff0080") && is(First + 1, 190, 150, "-") && is(First + 1, 250, 90, "-"));
    CHECK(is(First + 2, 100, 100, "-") && is(First + 2, 600, 600, "-"));
    CHECK(is(First + 3, 100, 100, "-") && is(First + 3, 600, 600, kBlue));
    CHECK(is(First + 4, 500, 400, kRed) && is(First + 4, 650, 400, kRed) && is(First + 4, 750, 400, kBlue) && is(First + 4, 20, 20, kBlue));
    CHECK(is(First + 5, 700, 500, kRed) && is(First + 5, 200, 500, kRed) && is(First + 5, 200, 200, kBlue) && is(First + 5, 700, 200, kBlue));
    CHECK(is(First + 6, 600, 100, kRed) && is(First + 6, 790, 390, kRed) && is(First + 6, 390, 100, "-") && is(First + 6, 600, 420, "-"));
    CHECK(is(First + 7, 100, 100, kBlue) && is(First + 7, 600, 600, kRed));
    CHECK(is(First + 8, 100, 100, kBlue) && is(First + 8, 450, 100, kRed) && is(First + 8, 450, 500, kRed));
    CHECK(is(First + 9, 100, 100, kRed) && is(First + 9, 600, 100, "-"));
    CHECK(is(First + 10, 150, -50, kGreen) && is(First + 10, 290, 190, kGreen) && is(First + 10, 50, 50, "-") && is(First + 10, 150, 250, "-"));
    CHECK(is(First + 11, 100, 100, "-"));
    CHECK(is(First + 12, 100, 100, "ff4000ff") && is(First + 12, 600, 600, "ff8080ff"));
    CHECK(is(First + 13, 100, 100, kRed) && is(First + 13, 400, 100, kBlue) && is(First + 13, 600, 100, kBlue) && is(First + 13, 900, 100, kRed));

    // Cut off anywhere it may miss parts, but reads nothing behind its end
    for (size_t n = 0; n < colr.size(); n += 7) {
        const auto cut = FontFile::load(make_font(glyphs, {.colr = Bytes(colr.begin(), colr.begin() + static_cast<ptrdiff_t>(n)), .cpal = cpal}));
        for (int gid = A; cut && gid < First + count; ++gid) { GlyphBitmap g; draw_color_glyph(*cut, static_cast<uint32_t>(gid), 20.0f, Color::black(), g); }
    }
    // On a page
    Browser b(300, 200, true);
    b.load_html("<!doctype html><style>@font-face{font-family:C;src:url(" + data_url(bytes) + ")}body{margin:0;font:100px/100px C;color:#0ff}</style>AJ", Url::parse("https://colr.test/"));
    b.tick_frame(false, 0.016f);
    b.update();
    b.render_software();
    const auto& sw = b.software_renderer();
    const auto at_page = [&](int x, int y) { const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * sw.width() + static_cast<size_t>(x)) * 4u; return p[0] << 16 | p[1] << 8 | p[2]; };
    CHECK(at_page(10, 70) == 0x0000FF && at_page(60, 70) == 0xFF0000 && at_page(160, 20) == 0xFF0000);
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

} // namespace

// A script that reads a size makes a layout before the page has its fonts and pictures
void test_early_layout() {
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>@font-face{font-family:F;src:url(" + data_url(make_font({{'A', 700, 700, 800}})) + ")}span{font:100px F}</style><span id=a>A</span>"
                "<img id=i src=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='120' height='50'/%3E\">"
                "<script>window.early = document.getElementById('a').offsetWidth</script>", Url::parse("https://font.test/"));
    b.update();
    std::string res;
    CHECK(b.js_engine().eval("typeof early + ' ' + ['a','i'].map(i => Math.round(document.getElementById(i).getBoundingClientRect().width)).join()", &res));
    CHECK(res == "number 70,120");
}

void run_font_tests() {
    test_color_glyphs();
    test_ligatures();
    test_font_features();
    test_font_capitals();
    test_canvas_fonts();
    test_font_file();
    test_variable_font();
    test_damaged_fonts();
    test_font_face_rules();
    test_font_loading();
    test_fallback_fonts();
    test_runs();
    test_runs_on_page();
    test_fonts_on_page();
    test_font_overrides();
    test_standard_font();
    test_own_style();
    test_font_key_memo();
    test_auto_descriptors();
    test_svg_text_path();
    test_font_dirs();
    test_svg_file_font_size();
    test_field_widths();
    test_local_fonts();
    test_early_layout();
    test_script_fonts();
    test_late_font_in_kept_blocks();
    test_glyph_units();
    test_script_font_policies();
    test_script_font_lifetime();
    test_font_of_same_widths();
    run_font_layout_tests();
    test_font_sizes();
    test_font_synthesis();
    test_font_axes();
    test_light_system_font();
    test_frame_font_after_layout();
    test_frame_fonts();
    test_fonts_of_pages();
    test_font_policies();
    test_fonts_of_forced_layout();
    test_fonts_between_scripts();
    test_font_lifetime();
    test_kerning();
    std::fprintf(stderr, "font tests: %d passed, %d failed\n", g_font_pass, g_font_fail);
}
