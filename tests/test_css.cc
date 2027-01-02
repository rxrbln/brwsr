// Regression tests for the CSS parser, selector matching, cascade and style invalidation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/css_math.h"
#include "css/css.h"
#include "css/declaration_text.h"
#include "css/invalidation.h"
#include "css/style.h"
#include "gfx/image.h"
#include "gfx/paint.h"
#include "html/parser.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_css_tests();

namespace {

using namespace brwsr;

void adopt(Node& host, const std::string& css) {
    auto sheet = std::make_shared<AdoptedSheet>();
    sheet->rules.push_back(css);
    host.adopted_sheets.push_back(std::move(sheet));
}

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

std::string repeat(std::string_view s, size_t n) {
    std::string out;
    out.reserve(s.size() * n);
    for (size_t i = 0; i < n; ++i) out += s;
    return out;
}

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

struct Styled {
    std::unique_ptr<Document> doc;
    std::vector<Stylesheet> sheets;
    StyleMap styles;

    Styled(const std::string& css, const std::string& body)
        : doc(parse_html("<!DOCTYPE html><html><head></head><body>" + body + "</body></html>")) {
        doc->stylesheets_dirty = false; // as the browser does once it has collected them
        sheets.push_back(parse_css(css));
        styles = compute_styles(*doc, sheets, 1280.0f, 800.0f);
    }
    const Node* node(const char* id) const { return doc->get_element_by_id(id); }
    const ComputedStyle& operator[](const char* id) const { return styles.at(node(id)); }
    bool red(const char* id) const {
        const Color c = (*this)[id].color;
        return c.r == 255 && c.g == 0 && c.b == 0;
    }
};

// Selectors 4, 6.3.1: what scripts ask is the scope, in a sheet without @scope it is the root element
void test_scope_pseudo() {
    Browser b(800, 600, true);
    b.load_html(R"HTML(<!doctype html><style>:scope { --root: yes } :scope div { --in: yes } :scope > i { --child: yes } @scope (#u) { :scope { --u: yes } :scope > li { --li: yes } }</style>
<ul id=u><li id=a><div id=d><a>x</a><svg id=s><path/></svg></div><ul id=v><li id=w>z</ul><li id=b><i id=i>y</i></ul>)HTML", Url::parse("https://builtin.test/"));
    const auto is = [&](const std::string& script, std::string_view want) {
        std::string res, err;
        const bool ok = b.js_engine().eval("var names = l => Array.from(l).map(e => e.id || e.localName).join(' ');" + script, &res, &err);
        if (res != want) std::fprintf(stderr, "%s: %s %s\n", script.c_str(), res.c_str(), err.c_str());
        return ok && res == want;
    };
    for (const char* sel : {":scope > *", ":scope>*", ":scope > :not(.c)", ":scope > li", ":scope > :nth-child(n)", ":is(:scope) > *"}) CHECK(is("names(u.querySelectorAll('" + std::string(sel) + "'))", "a b"));
    CHECK(is("names(u.querySelectorAll(':scope *'))", "a d a s path v w b i"));
    CHECK(is("names(u.querySelectorAll(':scope'))", ""));
    CHECK(is("names(u.querySelectorAll(':scope > li li'))", "w"));
    CHECK(is("names(a.querySelectorAll(':scope > div, :scope > ul > li'))", "d w"));
    CHECK(is("names(a.querySelectorAll(':scope + li'))", "")); // not in it
    CHECK(is("names([a.querySelector(':scope > ul'), d.querySelector(':scope > svg')])", "v s"));
    CHECK(is("String(a.querySelector(':scope > path'))", "null"));
    CHECK(is("[u.matches(':scope'), a.matches(':scope > li'), a.matches('ul > :scope'), a.matches(':not(:scope)')].join()", "true,false,true,false"));
    CHECK(is("names([w.closest(':scope'), w.closest('li:not(:scope)'), i.closest(':has(> :scope)')])", "w a b"));
    CHECK(is("names(document.querySelectorAll(':scope')) + ' ' + names(document.querySelectorAll(':scope > body'))", "html body"));
    CHECK(is("var f = document.createDocumentFragment(); f.append(document.createElement('b'), document.createElement('p')); f.firstChild.innerHTML = '<i></i>'; names(f.querySelectorAll(':scope > *'))", "b p"));
    CHECK(is("var r = document.createElement('div').attachShadow({mode: 'open'}); r.innerHTML = '<b><i></i></b><p></p>'; names(r.querySelectorAll(':scope > *')) + names([r.querySelector(':scope > p')])", "b pp"));
    CHECK(is("['--root', '--in', '--child', '--u', '--li'].map(p => [document.documentElement, u, a, d, w, i].filter(e => getComputedStyle(e).getPropertyValue(p) == 'yes' && (e == document.documentElement || getComputedStyle(e.parentNode).getPropertyValue(p) != 'yes')).map(e => e.id || e.localName).join(' ')).join('|')", "html|d||u|a"));
    // An endless row: a script copies the entries until they fill the line twice
    CHECK(is("for (let k = 0; k < 4; k++) for (const e of u.querySelectorAll(':scope > *')) u.append(e.cloneNode(true)); u.children.length + ' ' + u.querySelectorAll('path').length", "32 16"));
}

// Equal texts of font-family give one list
void test_font_lists_by_text() {
    Styled p("", "<p id=a style='font-family: Foo, \"Bar Baz\", serif'>x<p id=b style='font-family: Foo, \"Bar Baz\", serif'>y<p id=c style='font-family: Foo, serif'>z<p id=d style='font-family: Foo, 1x'>w");
    CHECK(p["a"].font_families && p["a"].font_families == p["b"].font_families && p["a"].font_families != p["c"].font_families);
    CHECK(p["a"].font_families->names == std::vector<std::string>({"foo", "bar baz"}) && p["a"].font_families->text == "Foo, \"Bar Baz\", serif");
    CHECK(p["c"].font_family == FontFamily::Serif && p["d"].font_families != p["c"].font_families);
    FontFamily g = FontFamily::Mono;
    std::shared_ptr<const FontFamilyList> list = p["a"].font_families;
    for (int i = 0; i < 2; ++i) parse_css_font_family("Foo,, Bar", g, list); // invalid: nothing changes, the second time too
    CHECK(g == FontFamily::Mono && list == p["a"].font_families);
    parse_css_font_family("sans-serif", g, list);
    CHECK(g == FontFamily::Sans && !list);
}

// Groups of properties that copies of a style share until one of them changes
void test_rare_parts() {
    ComputedStyle a;
    CHECK(a.grid->cols.empty() && a.grid.same(ComputedStyle().grid));
    a.grid.edit().cols.resize(2);
    ComputedStyle b = a;
    CHECK(b.grid.same(a.grid));
    b.grid.edit().auto_flow_col = true;
    CHECK(!a.grid->auto_flow_col && b.grid->cols.size() == 2 && a != b);
    b.grid.edit().auto_flow_col = false;
    CHECK(!b.grid.same(a.grid) && a == b);
    b.grid.edit().cols.clear();
    CHECK(b == ComputedStyle());
    Styled p("#o { display: grid; grid: 10px / 20px 30px; grid-auto-flow: column } #a { grid-template-columns: inherit; grid-auto-flow: inherit } #b { grid: inherit; grid-template-rows: initial }",
             "<div id=o><p id=a></p><p id=b></p><p id=c></p></div>");
    CHECK(p["a"].grid->cols.size() == 2 && p["a"].grid->auto_flow_col && p["a"].grid->rows.empty());
    CHECK(p["b"].grid->cols == p["o"].grid->cols && p["b"].grid->rows.empty() && p["o"].grid->rows.size() == 1);
    CHECK(p["c"].grid.same(ComputedStyle().grid));

    Styled q("#o { clip-path: inset(1px); counter-reset: a 1; counter-increment: b; counter-set: c 3 } #a { clip-path: inherit; counter-reset: inherit } "
             "#b { all: inherit; counter-set: initial } #c { clip-path: inset(2px); clip-path: none } #o::first-letter { color: red }",
             "<div id=o>x<p id=a></p><p id=b></p><p id=c></p></div>");
    CHECK(q["a"].clip_path == q["o"].clip_path && q["a"].counters->reset.size() == 1 && q["a"].counters->increment.empty());
    CHECK(q["b"].counters->increment.size() == 1 && q["b"].counters->set.empty() && q["o"].counters->set.size() == 1);
    CHECK(q["c"].clip_path.same(ComputedStyle().clip_path) && q["c"].counters.same(ComputedStyle().counters));
    CHECK(q["o"].pseudos->first_letter && !q["b"].pseudos->first_letter && q["c"].pseudos.same(ComputedStyle().pseudos));
}

// What a change costs, by the number of elements that are laid out again
void test_layout_counters() {
    Browser b(800, 600, true);
    b.load_html("<!doctype html><body><div id=a>one</div><div>two</div><p>three<iframe srcdoc='<p>x<p>y'></iframe>", Url::parse("https://builtin.test/"));
    b.update();
    const auto count = [&](const char* script) {
        const Browser::LayoutStats was = b.layout_stats();
        CHECK(b.js_engine().eval(script));
        b.update();
        return std::make_pair(b.layout_stats().layouts - was.layouts, b.layout_stats().elements - was.elements);
    };
    using Cost = std::pair<uint64_t, uint64_t>;
    const uint64_t page = b.layout_root()->laid_out;
    CHECK(page == 6);
    CHECK(count("a.offsetWidth; a.style.color = 'red'; a.offsetWidth") == Cost(0, 0));
    CHECK(count("document.body.style.width = '500px'") == Cost(1, page));
    CHECK(count("for (const w of [60, 70, 80]) { document.body.style.width = w + 'px'; a.offsetWidth; a.offsetHeight }") == Cost(3, 3 * page));
}

// What a change marks for the next layout
void test_layout_marks() {
    Browser b(800, 600, true);
    b.load_html("<!doctype html><style>.w { width: 50px } .c { color: red }</style><div id=o><div id=a><p id=p>one</p></div><div id=s><p>two</p></div></div><svg id=v><text id=t>x</text></svg>", Url::parse("https://builtin.test/"));
    const auto marked = [&](const std::string& script) { // the ids, with ! if the style changed, or "all"
        b.update();
        CHECK(b.js_engine().eval(script + "; getComputedStyle(document.body).color")); // brings the styles up to date
        Document& d = *const_cast<Document*>(b.document());
        std::string out = !d.dirty_layout ? "none " : d.dirty_layout.all() ? "all " : "";
        if (out.empty()) for (const char* id : {"o", "a", "p", "s"}) if (const Node* n = d.get_element_by_id(id); n && d.layout_changed(n)) out += std::string(id) + (n->layout_mark & 1u ? "! " : " ");
        return out;
    };
    CHECK(marked("p.firstChild.data = 'three'") == "o a p ");
    CHECK(marked("p.className = 'w'") == "o a p! ");
    CHECK(marked("a.className = 'c'") == "none ");
    CHECK(marked("a.className = 'w'; s.append('x')") == "o a! p! s ");
    CHECK(marked("s.append(p)") == "o a p s ");
    CHECK(marked("t.firstChild.data = 'y'") == ""); // the picture alone, which is in none of them
    CHECK(marked("s.firstChild.remove()") == "o s ");
    CHECK(marked("s.innerHTML = '<b>c</b>'") == "o s ");
    // Attributes that nothing but selectors can read
    for (const char* name : {"accesskey", "draggable", "onclick", "foo", "x-bar", "itemprop", "autocomplete", "title"}) CHECK(marked("s.setAttribute('" + std::string(name) + "', 'true')") == "none ");
    CHECK(marked("s.lang = 'de'") == "none ");
    Browser c(800, 600, true);
    c.load_html("<!doctype html><style>b { float: left } .at::before { content: attr(foo) } .q { quotes: auto }</style><b class=at id=x></b><b id=y><q class=q>a</q></b>", Url::parse("https://builtin.test/"));
    std::string res, err;
    CHECK(c.js_engine().eval("x.offsetWidth", &res, &err) && res == "0");
    CHECK(c.js_engine().eval("x.setAttribute('foo', 'long text'); x.offsetWidth > 20", &res, &err) && res == "true");
    CHECK(c.js_engine().eval("var w = y.offsetWidth; y.lang = 'fr'; y.offsetWidth != w", &res, &err) && res == "true");
    CHECK(marked("s.setAttribute('align', 'right')") != "none ");
    CHECK(marked("document.body.dir = 'rtl'").starts_with("o! a! "));
}

// A box and the map have one style together, until one of them changes it
void test_shared_styles() {
    Styled p("p { color: red; margin: 1px } #g { display: grid; grid-template-columns: repeat(auto-fill, 100px) }",
             "<p id=a>x</p><p id=b>y</p><div id=g><i>1</i><i>2</i></div><table><tr id=r><td>z</table>");
    FontEngine fonts;
    const ImageCache images;
    const auto root = compute_layout(*p.doc, p.styles, fonts, images, 800.0f, 600.0f);
    const auto box = [&](const char* id) { return const_cast<LayoutBox*>(root->find_box(p.node(id))); };
    const auto shares = [&](const char* id) { return box(id)->style.same(p.styles.find(p.node(id)).ref()); };
    CHECK(shares("a") && shares("b") && shares("r") && !box("a")->style.same(box("b")->style));

    p.styles.edit(p.node("a")).color = Color::rgb(0, 0, 255); // as an animation does
    CHECK(!shares("a") && box("a")->style->color == Color::rgb(255, 0, 0) && p["a"].color == Color::rgb(0, 0, 255));
    const ComputedStyle* const own = &p["a"];
    CHECK(&p.styles.edit(p.node("a")) == own);
    box("b")->style.edit().opacity = 0.5f;
    CHECK(!shares("b") && p["b"].opacity == 1.0f && p["b"].color == box("b")->style->color);

    // The columns that fit belong to the box
    CHECK(!shares("g") && box("g")->style->grid->cols.size() == 7 && p["g"].grid->cols.size() != 7);
    p.styles.clear();
    CHECK(box("r")->style->display == Display::TableRow);
}

// CSS Cascade 5 7.3: `all`, revert and revert-layer; numbers of the reference engine
void test_all_keyword() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!doctype html><style>#w{color:#723ff5;font-size:20px} .a{color:red;background:lime;padding:5px;display:flex;font-size:30px;border:1px solid;font-weight:700;--v:1}
        #b,#c,#d{all:unset} #b{color:blue!important} #c{color:green} b.r{font-weight:100;display:block;font-weight:revert;display:revert}
        .z{all:unset;display:revert} @layer x{.l{color:red;width:5px}} @layer y{.l{color:blue;color:revert-layer}} #p{padding:3px 20px;margin:1px 2px 3px 4px;border:2px solid red}</style>
        <div id=w><button class=a id=a>x</button><button class=a id=b>x</button><button class=a id=c>x</button><button class=a id=d>x</button><i class=a id=e style="all:initial">x</i>
        <i class=a id=f style="all:revert">x</i><i class=a id=g style="all:inherit;padding:2px">x</i><b class=r id=h>x</b><p class=l id=i>x</p><p class="a z" id=j>x</p></div><div id=p>x</div>)_", Url::parse("https://all.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...'abcdefghij'].map(i=>{const c=getComputedStyle(document.getElementById(i));
        return [c.color,c.backgroundColor,c.paddingLeft,c.display,c.fontSize,c.borderTopWidth,c.fontWeight,c.fontStyle,c.getPropertyValue('--v')].join('|')}).join('\n'))_", &out, &err));
    const std::string_view want = "rgb(255, 0, 0)|rgb(0, 255, 0)|5px|flex|30px|1px|700|normal|1\n"
                                  "rgb(0, 0, 255)|rgba(0, 0, 0, 0)|0px|inline|20px|0px|400|normal|1\nrgb(0, 128, 0)|rgba(0, 0, 0, 0)|0px|inline|20px|0px|400|normal|1\n"
                                  "rgb(114, 63, 245)|rgba(0, 0, 0, 0)|0px|inline|20px|0px|400|normal|1\nrgb(0, 0, 0)|rgba(0, 0, 0, 0)|0px|inline|16px|0px|400|normal|1\n"
                                  "rgb(114, 63, 245)|rgba(0, 0, 0, 0)|0px|inline|20px|0px|400|italic|1\nrgb(114, 63, 245)|rgba(0, 0, 0, 0)|2px|block|20px|0px|400|normal|1\n"
                                  "rgb(114, 63, 245)|rgba(0, 0, 0, 0)|0px|inline|20px|0px|700|normal|\nrgb(255, 0, 0)|rgba(0, 0, 0, 0)|0px|block|20px|0px|400|normal|\n"
                                  "rgb(114, 63, 245)|rgba(0, 0, 0, 0)|0px|block|20px|0px|400|normal|1";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "%s\n", out.c_str());
    CHECK(b.js_engine().eval("(c=>[c.padding,c.margin,c.border,c.borderTop,c.borderColor,c.inset,c.flexFlow,c.placeSelf].join('|'))(getComputedStyle(document.getElementById('p')))", &out, &err));
    CHECK(out == "3px 20px|1px 2px 3px 4px|2px solid rgb(255, 0, 0)|2px solid rgb(255, 0, 0)|rgb(255, 0, 0)|auto|row nowrap|auto");
}

// Shrink-to-fit widths count the space after a box or text that has no width
void test_space_after_nothing() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!doctype html><style>div{float:left;clear:left}u{display:inline-block;width:20px;height:9px}label{font-size:0}</style>
        <div id=a><u></u> <u></u></div><div id=b><label>x</label> <u></u></div><div id=c><label></label> <u></u></div><div id=d><label>x y</label> <u></u></div>
        <div id=e><u style="width:0"></u> <u></u></div><div id=f><b></b> <u></u> </div>)_", Url::parse("https://space.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    const float w = rect("a").w - 20.0f;
    CHECK(w > 22.0f && rect("c").w == 20.0f && rect("f").w == 20.0f);
    for (const char* id : {"b", "d", "e"}) CHECK(std::fabs(rect(id).w - w) < 0.1f && rect(id).h < rect("a").h * 1.5f);
}

// Matching asks a filter of the tag, id and classes first, which every change of them renews
void test_class_filter() {
    Browser b(800, 600, true);
    b.load_html("<!doctype html><p id=a class='x y'><b id=c>z</b></p>", Url::parse("https://filter.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_((()=>{const o=[],a=document.getElementById('a'),c=a.firstChild,m=(e,s)=>o.push(+e.matches(s));
        m(a,'.x.y');m(c,'p.x > b');a.className='z';m(a,'.x');m(a,'.z');m(c,'.x b');m(c,'.z b');a.classList.add('x');m(c,'p.z.x b');
        a.id='q';m(c,'#a b');m(c,'#q b');a.removeAttribute('class');m(a,'.x');m(a,':is(.x,p)');const k=a.cloneNode(true);k.className='w';m(k,'#q.w');m(a,'.w');
        a.setAttribute('CLASS','v');m(a,'p.v');a.toggleAttribute('class');m(a,'.v');return o.join('')})())_", &out, &err));
    CHECK(out == "110101101011010");
}

// CSS Generated Content: escapes, attributes and quotes; escapes of symbols are what icon fonts need
void test_generated_text() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!doctype html><style>#a::before{content:'\2039'}#b::before{content:"\f101 \0041x\-\62"}#c::before{content:"\0"}
        #d::before{content:'[' attr(data-x) ']' attr(nix, "none")}#e{--v:attr(title)}#e b::before{content:var(--v) "."}
        s::before{content:open-quote}s::after{content:close-quote}</style>
        <p id=a></p><p id=b></p><p id=c></p><p id=d data-x=one></p><p id=e><b id=f title=t1></b></p><s id=g>x<s id=h>y</s></s>)_", Url::parse("https://content.test/"));
    b.update();
    std::string out, err;
    auto text = [&](const std::string& id, bool after = false) {
        CHECK(b.js_engine().eval("getComputedStyle(document.getElementById('" + id + "'),'::" + (after ? "after" : "before") + "').content", &out, &err));
        return out;
    };
    CHECK(text("a") == "\"\u2039\"" && text("b") == "\"\uF101Ax-b\"" && text("c") == "\"\uFFFD\"");
    CHECK(text("d") == "\"[one]none\"" && text("f") == "\"t1.\"");
    CHECK(text("g") == "open-quote" && text("g", true) == "close-quote" && text("h") == "open-quote" && text("h", true) == "close-quote");
    const auto shown = [&](const char* id) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(id));
        return box && box->style->before_style && box->style->after_style ? box->style->before_style->content + box->style->after_style->content : std::string();
    };
    CHECK(shown("g") == "\u201C\u201D" && shown("h") == "\u2018\u2019");
    // The computed values of Chromium: strings and attributes become one, the other functions stay
    const std::pair<const char*, const char*> values[] = {{"'a' 'b'", "\"ab\""}, {"'a' attr(title)", "\"aT \\\"q\\\"\""}, {"attr(nope)", "\"\""}, {"attr(nope, 'fb)')", "\"fb)\""},
        {"'a' counter(n)", "\"a\" counter(n)"}, {"counters(n,'.') \"x\"", "counters(n, \".\") \"x\""}, {"counter(n, DECIMAL)", "counter(n)"}, {"counter(n, lower-roman)", "counter(n, lower-roman)"},
        {"counters(n,'')", "counter(n)"}, {"counters(n, '.', lower-alpha)", "counters(n, \".\", lower-alpha)"}, {"counters(list-item,'.') ' '", "counters(list-item, \".\") \" \""},
        {"no-open-quote 'x' no-close-quote", "no-open-quote \"x\" no-close-quote"}, {"OPEN-QUOTE", "open-quote"}, {"'a\\\"b' counter(n)", "\"a\\\"b\" counter(n)"},
        {"'a\\a b' counter(n)", "\"a\\a b\" counter(n)"}, {"'\\201c' counter(n)", "\"\u201C\" counter(n)"}, {"\"it's\"", "\"it's\""}, {"\"a\\\\b\"", "\"a\\\\b\""},
        {"url(https://content.test/x.png) 'a'", "url(\"https://content.test/x.png\") \"a\""}, {"'a' / 'b'", "\"a\" / \"b\""}, {"counter(n) / 'b' counter(n)", "counter(n) / \"b\" counter(n)"},
        {"none", "none"}, {"normal", "none"}};
    Browser v(800, 600, true);
    v.load_html("<!doctype html><style id=s></style><i id=e title='T \"q\"'>z</i>", Url::parse("https://content.test/"));
    for (const auto& [written, expect] : values) {
        const_cast<Document*>(v.document())->get_element_by_id("e")->set_attr("data-v", written);
        CHECK(v.js_engine().eval("s.textContent = '#e::before{content:' + e.dataset.v + '}'; getComputedStyle(e, '::before').content", &out, &err));
        if (out != expect) std::fprintf(stderr, "content: %s: %s instead of %s\n", written, out.c_str(), expect);
        CHECK(out == expect);
    }
    CHECK(b.js_engine().eval("d.dataset.x = 'two'; f.title = 't2'", &out, &err));
    b.update();
    CHECK(text("d") == "\"[two]none\"" && text("f") == "\"t2.\"");
}

// Pictures in `content`, alone and between texts, in all kinds of boxes
void test_generated_images() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!doctype html><style>body { margin: 0 } div { height: 50px; line-height: 50px } b { display: inline-block }
        div { --u: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='20' height='10'%3E%3Cpath fill='%23f00' d='M0 0h20v10H0z'/%3E%3C/svg%3E") }
        #in b::before { content: var(--u) } #ib b::after { content: var(--u) / "a word"; display: inline-block; padding: 5px } #mix b::before { content: var(--u) "" var(--u) }
        #abs { position: relative } #abs::before { content: var(--u); position: absolute; left: 100px; top: 7px }
        #flex { display: flex } #flex::after { content: var(--u); width: 60px; background: #00f }
        #float::before { content: var(--u); float: right; line-height: 0 } #img img { content: var(--u) } #none b::before { content: url(data:image/png;base64,AAAA) }</style>
        <div id=in><b></b></div><div id=ib><b></b></div><div id=mix><b></b></div><div id=abs></div><div id=flex></div><div id=float></div><div id=img><img></div><div id=none><b></b></div>)_",
                Url::parse("https://content.test/"));
    b.render_software();
    std::string out, err;
    CHECK(b.js_engine().eval("['in', 'ib', 'mix', 'img', 'none'].map(i => document.getElementById(i).firstElementChild.getBoundingClientRect().width).join(' ') + "
                             "' ' + getComputedStyle(document.querySelector('#in b'), '::before').content.slice(0, 20)", &out, &err));
    if (out != "20 30 40 20 0 url(\"data:image/svg+") std::fprintf(stderr, "  %s %s\n", out.c_str(), err.c_str());
    CHECK(out == "20 30 40 20 0 url(\"data:image/svg+");
    auto red = [&](int x, int y0, int y1) { // how many rows are red there
        const auto& sw = b.software_renderer();
        int n = 0;
        for (int y = y0; y < y1; ++y) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + static_cast<size_t>(x)) * 4u;
            n += p[0] > 250 && p[1] < 5 && p[2] < 5;
        }
        return n;
    };
    CHECK(red(10, 0, 50) == 10 && red(25, 0, 50) == 0 && red(15, 50, 100) == 10 && red(2, 50, 100) == 0 && red(30, 100, 150) == 10);
    CHECK(red(110, 170, 195) == 10 && red(110, 150, 200) == 10 && red(10, 200, 250) == 10 && red(30, 200, 250) == 0);
    CHECK(red(790, 250, 300) == 10 && red(10, 250, 300) == 0 && red(10, 300, 350) == 10 && red(10, 350, 400) == 0);
}

// Generated text is laid out like any other: it wraps, collapses, is aligned
void test_generated_boxes() {
    Browser b(400, 400, true);
    b.load_html(R"_(<!doctype html><style>* { margin: 0 } body { font: 16px/20px sans-serif } #a::before, #a::after { content: " "; display: table }
        #b::before { content: " "; display: block } #p::before { content: " "; display: block; white-space: pre }
        #w::before { content: "aaaa bbbb cccc dddd"; display: block; width: 50px } #l::before { content: "a\a b"; display: block; white-space: pre }
        #f::before { content: "x"; color: #f00; display: flex; height: 60px; align-items: center; justify-content: center }
        #r::before { content: "x"; float: right; background: #f00 } #g { float: left } #g::before { content: "aaaa bbbb"; display: block }</style>
        <div id=a></div><div id=b></div><div id=p></div><div id=w></div><div id=l></div><div id=f></div><div id=r>y</div><div id=g></div><span id=s>aaaa bbbb</span>)_", Url::parse("https://content.test/"));
    b.render_software();
    std::string out, err;
    CHECK(b.js_engine().eval("document.getElementById('g').offsetWidth >= document.getElementById('s').offsetWidth && document.getElementById('g').offsetHeight", &out, &err) && out == "20");
    CHECK(b.js_engine().eval("['a', 'b', 'p', 'w', 'l', 'f', 'r'].map(i => document.getElementById(i).offsetHeight).join(' ')", &out, &err));
    if (out != "0 0 20 80 40 60 20") std::fprintf(stderr, "  %s %s\n", out.c_str(), err.c_str());
    CHECK(out == "0 0 20 80 40 60 20");
    const auto& sw = b.software_renderer();
    auto red = [&](int x0, int y0, int x1, int y1) { // pixels with some red and no white
        int n = 0;
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + static_cast<size_t>(x)) * 4u;
            n += p[0] > 150 && p[1] < 150;
        }
        return n;
    };
    CHECK(red(190, 160, 210, 180) > 10 && red(0, 140, 190, 200) == 0 && red(210, 140, 400, 200) == 0);
    CHECK(red(391, 200, 400, 220) > 90 && red(0, 200, 380, 220) == 0);
}

// Tears a deep tree down from the leaf so the test does not depend on the DOM destructor.
void unnest(std::vector<Node*>& chain) {
    while (!chain.empty()) {
        Node* n = chain.back();
        chain.pop_back();
        if (n->parent) n->parent->remove_child(n);
    }
}

void test_an_plus_b_range() {
    Styled p("p:nth-child(-n - 2147483647) { color: red } i:nth-child(-n + 99999999999) { color: red }"
             "b:nth-child(-2147483648n + 3) { color: red } u:nth-child(2n - 99999999998) { color: red } s:nth-child(2n - 99999999998) { color: red }",
             "<p id=p>a</p><i id=i>a</i><b id=b>a</b><u id=u>a</u><s id=s>a</s>");
    CHECK(!p.red("p"));
    CHECK(p.red("i"));
    CHECK(p.red("b"));
    CHECK(p.red("u"));
    CHECK(!p.red("s"));
}

void test_condition_grammar() {
    const MediaEnv env{1280.0f, 800.0f, 1.0f, false};
    CHECK(eval_media_query("(min-width: 100px) and (max-width: 2000px)", env));
    CHECK(!eval_media_query("(min-width: 100px) and (max-width: 200px)", env));
    CHECK(eval_media_query("(max-width: 200px) or (min-width: 100px)", env));
    CHECK(eval_media_query("((max-width: 200px) or (min-width: 100px)) and (min-height: 1px)", env));
    CHECK(eval_media_query("not (max-width: 200px)", env));
    const auto at = [](float w, float h, const char* query) { return eval_media_query(query, MediaEnv{w, h, 1.5f, false}); };
    CHECK(!at(1280, 720, "(max-width: 1279.98px)") && at(1279, 720, "(max-width: 1279.98px)") && at(1280, 720, "(max-width: 1280px)"));
    CHECK(!at(1280, 720, "(min-width: 1280.02px)") && at(1280, 720, "(width: 1280px)") && !at(1280, 720, "(width: 1280.4px)") && !at(1280, 720, "(width = 1279.6px)"));
    CHECK(!at(1280, 720, "(max-height: 719.98px)") && at(1280, 720, "(min-aspect-ratio: 16/9)") && !at(1279, 720, "(min-aspect-ratio: 16/9)") && at(1280, 720, "(aspect-ratio: 16/9)"));
    CHECK(at(1280, 720, "(min-resolution: 1.5dppx)") && at(1280, 720, "(resolution: 144dpi)") && !at(1280, 720, "(max-resolution: 1.49dppx)") && at(1280, 720, "(color: 8)"));
    CHECK(eval_media_query("not print", env));
    CHECK(!eval_media_query("not screen and (min-width: 100px)", env));
    CHECK(eval_media_query("only screen and (not (max-width: 200px))", env));
    CHECK(!eval_media_query("(min-width: 1px) and (min-height: 1px) or (color)", env)); // mixing needs parentheses
    CHECK(!eval_media_query("not not print", env));
    CHECK(eval_media_query("print, (100px <= width < 2000px)", env));
    // Features and values that do not exist never match, also behind `not` (Media Queries L4 3.1)
    for (const char* mq : {"(-ms-high-contrast: none)", "screen and (-ms-high-contrast: active)", "(-ms-high-contrast)", "not (-ms-high-contrast: none)",
                           "all and (-moz-touch-enabled: 0)", "(min--moz-device-pixel-ratio: 0)", "(width: thick)", "(orientation: round)",
                           "(prefers-color-scheme: no-preference)", "(foo) and (min-width: 1px)", "not all and (foo)", "(foo < 3px)",
                           "(-webkit-foo: 1)", "(min-orientation: portrait)"})
        CHECK(!eval_media_query(mq, env));
    CHECK(eval_media_query("(foo) or (min-width: 1px)", env) && eval_media_query("(foo), (min-width: 1px)", env));
    for (const char* mq : {"(display-mode: browser)", "(prefers-reduced-motion: no-preference)", "(min-color: 8)", "(color-gamut: srgb)", "(update: fast)",
                           "(-webkit-min-device-pixel-ratio: 1)", "(horizontal-viewport-segments: 1)", "not (min-vertical-viewport-segments: 2)", "(min-width: calc(100px + 1em))", "(scripting: enabled)", "(prefers-reduced-motion)"})
        CHECK(eval_media_query(mq, env) == (std::string_view(mq) != "(prefers-reduced-motion)"));
    CHECK(source_size("(max-width: 200px) 10px, (min-width: 100px) calc(50vw - 40px), 7px", env) == env.vw * 0.5f - 40.0f);
    CHECK(source_size("(foo) 10px, 33px", env) == 33.0f && source_size("", env) == env.vw && source_size("50%, 25vw", env) == env.vw * 0.25f);

    auto rules = [](const std::string& css) { return parse_css(css).rules.size(); };
    CHECK(rules("@supports (display: grid) and (not (display: masonry)) { a { color: red } }") == 1);
    CHECK(rules("@supports not (display: masonry) { a { color: red } }") == 1);
    CHECK(rules("@supports ((display: masonry) or (display: grid)) { a { color: red } }") == 1);
    CHECK(rules("@supports selector(:has(a)) { a { color: red } }") == 1);
    CHECK(rules("@supports (display: grid) and (display: masonry) { a { color: red } }") == 0);
    CHECK(rules("@container side (min-width: 100px) { a { color: red } }") == 1);
    CHECK(rules("@container not (min-width: 100px) { a { color: red } }") == 1); // decided for each element
}

void test_parser_recursion() {
    const auto t0 = std::chrono::steady_clock::now();
    const size_t n = 100000;
    CHECK(parse_css("@media " + repeat("not ", n) + "print { a { color: red } }").rules.empty());
    CHECK(parse_css("@media " + repeat("not (", n) + "color" + repeat(")", n) + " { a { color: red } }").rules.empty());
    CHECK(parse_css("@media (color)" + repeat(" and (color)", n) + " { a { color: red } }").rules.size() == 1);
    CHECK(parse_css("@supports " + repeat("not ", n) + "(color: red) { a { color: red } }").rules.empty());
    CHECK(parse_css("@supports " + repeat("(", n) + "color: red" + repeat(")", n) + " { a { color: red } }").rules.empty());
    const Stylesheet deep = parse_css("@layer a" + repeat(".a", n) + ";@layer b.c.d { a { color: red } }");
    CHECK(deep.layer_order.size() == 3);
    CHECK(deep.rules.size() == 1 && deep.rules[0].layer == "b.c.d");

    Styled p("p { width: calc(" + repeat("(", n) + "1px" + repeat(")", n) + "); height: calc(" + repeat("(", 40) + "7px" +
             repeat(")", 40) + "); left: calc(" + repeat("-", n) + "1px) }", "<p id=p>a</p>");
    CHECK(p["p"].width.is_auto());
    CHECK(p["p"].left.is_auto());
    CHECK(p["p"].height.value == 7.0f);
    CHECK(ms_since(t0) < 5000.0);
}

void test_nesting_selector() {
    Styled p(".a, #none { & .b { color: red } > .c { color: red } &.d { color: red } .e & { color: red }"
             " [title='&'] { color: red } &:is(.f, & .g) { color: red } }"
             ".h { .i & { &.j { color: red } } }"
             "@media (min-width: 1px) { .k { @media (min-width: 1px) { color: red; .l { color: red } } } }",
             "<div class=a id=a><p class=b id=b>x</p><p class=c id=c>x</p><div><p class=c id=c2>x</p></div>"
             "<p id=t title='&'>x</p><p class='a g' id=g>x</p></div><p title='&' id=t2>x</p>"
             "<p class='a d' id=d>x</p><div class=e><p class=a id=e>x</p></div>"
             "<div class=i><p class='h j' id=j>x</p><p class=h id=h>x</p></div><div class=k id=k><p class=l id=l>x</p></div>");
    CHECK(!p.red("a"));
    CHECK(p.red("b") && p.red("c") && !p.red("c2"));
    CHECK(p.red("t") && !p.red("t2"));
    CHECK(p.red("d") && p.red("e") && p.red("g"));
    CHECK(p.red("j") && !p.red("h"));
    CHECK(p.red("k") && p.red("l"));

    // `&` weighs as much as the most specific parent selector, like :is()
    Styled s(".x, #y { & p { color: red } } .x p.z { color: blue }", "<div class=x><p class=z id=p>x</p></div>");
    CHECK(s.red("p"));

    // Expanding this textually needs 20^7 copies of the parent selector
    const auto t0 = std::chrono::steady_clock::now();
    const std::string amp = repeat("&", 20) + "{", desc = repeat("& ", 6) + "{", deep = repeat("& ", 20) + "{";
    std::string nested;
    for (int i = 1; i <= 40; ++i) nested += "<div class=b id=n" + std::to_string(i) + ">";
    Styled m(".a{" + repeat(amp, 7) + "color:red" + repeat("}", 8) + ".b{" + repeat(desc, 7) + "width:3px" + repeat("}", 8),
             "<p class=a id=a>x</p>" + nested);
    CHECK(m.red("a"));
    // Each of the 7 levels asks for 5 more `.b` ancestors
    CHECK(m["n35"].width.is_auto());
    CHECK(m["n36"].width.value == 3.0f);
    Styled u(".b{" + repeat(deep, 7) + "width:3px" + repeat("}", 8), nested);
    CHECK(u["n40"].width.is_auto()); // would need 134 levels
    CHECK(ms_since(t0) < 3000.0);
}

void test_nesting_in_shadow_host() {
    Styled p("", "<div id=h><p id=l>x</p></div>");
    Node* host = p.doc->get_element_by_id("h");
    host->shadow_root = p.doc->create_element("#document-fragment");
    host->shadow_root->shadow_host = host;
    Node* in = host->shadow_root->append_child(p.doc->create_element("p"));
    adopt(*host, ":host { &:not(.off) { color: red } p { width: 5px } } .q, :host { &.on { height: 9px } }");
    host->set_attr("class", "on");
    p.styles = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
    CHECK(p.red("h"));
    CHECK(p["h"].height.value == 9.0f);
    CHECK(p.styles.at(in).width.value == 5.0f);
}

void test_deep_dom() {
    Styled p("div div > p { color: red }", "<div id=r></div>");
    std::vector<Node*> chain;
    Node* cur = p.doc->get_element_by_id("r");
    for (int i = 0; i < 50000; ++i) {
        cur = cur->append_child(p.doc->create_element("div"));
        chain.push_back(cur);
    }
    cur = cur->append_child(p.doc->create_element("p"));
    chain.push_back(cur);
    p.styles = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
    CHECK(p.styles.count(cur) == 1 && p.styles.at(cur).color.r == 255);

    Node* root = p.doc->root.get();
    for (const char* sel : {"p", "div div > p", "p:not(.a)"}) CHECK(query_selector(root, sel) == cur && query_selector_all(root, sel).size() == 1);
    CHECK(query_selector(root, ".none") == nullptr && query_selector_all(root, "div div").size() == 50000);

    p.doc->dirty_style = false;
    p.doc->mark_style_dirty(chain[1]);
    update_styles(*p.doc, p.sheets, MediaEnv{}, p.styles);
    CHECK(p.styles.at(cur).color.r == 255);
    unnest(chain);
}

void test_custom_properties() {
    Styled p(":root { --w: 100px; --b: var(--w); --empty:; --fs: 11px } .r { --w: 300px }"
             "#own { --w: 7px; --b: var(--w) }" // resolves in dependency order, not in source order
             "#x, #own, #r { width: var(--b) } #r { height: var(--w) }"
             "#fs { font-size: var(--fs); height: 2em }"
             "#late { width: var(--l1); --l1: var(--l2); --l2: var(--l3); --l3: 9px }"
             "#esc { width: var(--none, var(--none2, 5px)); height: VAR( --w ) }"
             "#emp { width: var(--empty, 5px); content: 'var(--w)' }"
             "#init { --w: initial; width: var(--w, 3px) }",
             "<div class=r id=r><div id=x></div></div><div id=own></div><div id=fs style='--fs: 40px'></div>"
             "<div id=late></div><div id=esc></div><div id=emp></div><div id=init></div>");
    CHECK(p["x"].width.value == 100.0f);
    CHECK(p["r"].width.value == 100.0f && p["r"].height.value == 300.0f);
    CHECK(p["own"].width.value == 7.0f);
    CHECK(p["fs"].font_size == 40.0f && p["fs"].height.resolve(0.0f, p["fs"].font_size, 16.0f, 1280.0f, 800.0f) == 80.0f);
    CHECK(p["late"].width.value == 9.0f);
    CHECK(p["esc"].width.value == 5.0f && p["esc"].height.value == 100.0f);
    CHECK(p["emp"].width.is_auto());
    CHECK(p["init"].width.value == 3.0f);

    // Substituted parts stay tokens of their own, with or without a space between them
    Styled t("p { --x: 0; --y: calc(calc(100px + 1px)*-1); --n: 5; --u: px; --r: 3px; --none:; margin: 1px }"
             "#a { margin: var(--x)var(--y) } #b { border: var(--r)solid var(--no,)red } #c { width: var(--n)px; height: var(--n)var(--u) }"
             "#d { margin: var(--r)var(--none)var(--no,)var(--r) calc(var(--n)*1px) } #e { width: var(--n)% }",
             "<p id=a></p><p id=b></p><p id=c></p><p id=d></p><p id=e></p>");
    CHECK(t["a"].margin.top.value == 0.0f && t["a"].margin.right.value == -101.0f);
    CHECK(t["b"].border_top == 3.0f && t["b"].border_left_color == Color::rgb(255, 0, 0));
    CHECK(t["c"].width.is_auto() && t["c"].height.is_auto() && t["e"].width.is_auto());
    CHECK(t["d"].margin.top.value == 3.0f && t["d"].margin.right.value == 3.0f && t["d"].margin.bottom.value == 5.0f);

    // Cycles and missing references are invalid at computed-value time: the property computes to `unset`
    Styled c("#p { --a: 1px; color: red; --k: 4px } b { color: blue; color: var(--a) }"
             "#c { --a: var(--b, 2px); --b: var(--a, 2px); --s: var(--s, 2px); --k: var(--a, 6px); --dead: var(--a) }"
             "#c1, #c2, #c3, #c4 { width: 50px } #c1 { width: var(--a) } #c2 { width: var(--s) }"
             "#c3 { width: var(--k) } #c4 { width: var(--dead, 8px) }",
             "<div id=p><div id=c><b id=b>x</b><i id=c1>x</i><i id=c2>x</i><i id=c3>x</i><i id=c4>x</i></div></div>");
    CHECK(c.red("b"));
    CHECK(c["c1"].width.is_auto());
    CHECK(c["c2"].width.is_auto());
    CHECK(c["c3"].width.value == 6.0f);
    CHECK(c["c4"].width.value == 8.0f);
}

void test_expansion_budget() {
    const auto t0 = std::chrono::steady_clock::now();
    // 10^9 characters when expanded; the first steps stay usable
    std::string css = ":root { --a0: xxxxxxxxxx;";
    for (int i = 1; i < 10; ++i)
        css += "--a" + std::to_string(i) + ":" + repeat("var(--a" + std::to_string(i - 1) + ")", 10) + ";";
    Styled v(css + "} p { color: red; width: 5px } #q { color: blue; color: var(--a9); width: var(--a9, 6px) }",
             "<p id=p>x</p><p id=q>x</p>");
    const CustomPropMap* props = v["q"].custom_props.get();
    CHECK(props && props->lookup("--a3") && props->lookup("--a3")->size() == 10999); // with the spaces between
    CHECK(props && !props->lookup("--a9"));
    CHECK(v["q"].width.value == 6.0f);

    // A long dependency chain and a long cycle need no call stack
    std::string chain = "p {", cycle = "i {";
    const int n = 20000;
    for (int i = 0; i < n; ++i) {
        const std::string at = std::to_string(i), next = std::to_string(i + 1);
        chain += "--c" + at + ":var(--c" + next + ");";
        cycle += "--c" + at + ":var(--c" + std::to_string((i + 1) % n) + ");";
    }
    Styled l(chain + "--c" + std::to_string(n) + ":4px; width: var(--c0) }" + cycle + "width: var(--c0, 5px) }",
             "<p id=p>x</p><i id=i>x</i>");
    CHECK(l["p"].width.value == 4.0f);
    CHECK(l["i"].width.value == 5.0f);
    Styled f("p { width: " + repeat("var(--no,", 100000) + "1px" + repeat(")", 100000) + " }", "<p id=p>x</p>");
    CHECK(f["p"].width.is_auto());

    // Doubling values on every level of the tree: the restyle budget stops it
    std::string levels, body;
    for (int i = 0; i < 40; ++i) {
        levels += "#e" + std::to_string(i) + "{--v:" + std::string(100000, 'x') + std::to_string(i) + ";--g:var(--v)" +
                  repeat(" var(--v)", 15) + "}";
        body += "<div id=e" + std::to_string(i) + ">";
    }
    Styled b(levels, body);
    size_t kept = 0;
    for (int i = 0; i < 40; ++i) {
        const std::string* g = b[("e" + std::to_string(i)).c_str()].custom_props->lookup("--g");
        kept += g ? g->size() : 0;
    }
    CHECK(kept > (32u << 20) && kept < (80u << 20));
    CHECK(ms_since(t0) < 10000.0);
}

void test_grid_repeat() {
    Styled g("#a { grid-template-columns: repeat(100, 1px 2px) } #b { grid-template-columns: 5px repeat(1000000, 1px) }"
             "#c { grid-template-columns: 7px; grid-template-columns: repeat(2, repeat(2, 1px)) }"
             "#d { grid-template-columns: 7px 8px; grid-template-columns: repeat(0, 1px) }",
             "<div id=a></div><div id=b></div><div id=c></div><div id=d></div>");
    CHECK(g["a"].grid->cols.size() == 200 && g["a"].grid->cols[199].max_len.value == 2.0f);
    CHECK(g["b"].grid->cols.size() == 10000);
    CHECK(g["c"].grid->cols.size() == 1);
    CHECK(g["d"].grid->cols.size() == 2);
}

void test_stylesheet_base_url_and_imports() {
    const std::string base = "https://www.kernel.org/theme/css/main.css";
    const std::string css = R"CSS(
        @import "normalize.css";
        @import url('../extra/print.css') print;
        @import url('../extra/screen.css') screen;
        @font-face {
            font-family: 'oswald';
            src: url('../fonts/oswald-regular-webfont.eot');
            src: url('../fonts/oswald-regular-webfont.eot?#iefix') format('embedded-opentype'),
                 url('../fonts/oswald-regular-webfont.woff2') format('woff2'),
                 url('../fonts/oswald-regular-webfont.woff') format('woff'),
                 url('../fonts/oswald-regular-webfont.ttf') format('truetype');
            font-weight: normal;
            font-style: normal;
        }
        #tux { background-image: url('../images/logos/tux.png'); }
        #sh { background: #fff url("../images/bg.png") no-repeat center; }
        #data { background-image: url("data:image/png;base64,AAAA"); }
    )CSS";
    Stylesheet sh = parse_css(css, 1280.0f, 800.0f, base);
    CHECK(sh.base_url == base);
    CHECK(sh.imports.size() == 2);
    if (sh.imports.size() == 2) {
        CHECK(sh.imports[0].url == "https://www.kernel.org/theme/css/normalize.css");
        CHECK(sh.imports[1].url == "https://www.kernel.org/theme/extra/screen.css");
    }
    CHECK(sh.font_faces.size() == 1);
    if (sh.font_faces.size() == 1) {
        CHECK(sh.font_faces[0].family == "oswald");
        CHECK(sh.font_faces[0].src_url == "https://www.kernel.org/theme/fonts/oswald-regular-webfont.woff2");
    }
    auto doc = parse_html("<!DOCTYPE html><html><body><div id=tux></div><div id=sh></div><div id=data></div></body></html>");
    std::vector<Stylesheet> sheets{std::move(sh)};
    StyleMap styles = compute_styles(*doc, sheets, 1280.0f, 800.0f);
    CHECK(styles.at(doc->get_element_by_id("tux")).bg->images[0].url == "https://www.kernel.org/theme/images/logos/tux.png");
    CHECK(styles.at(doc->get_element_by_id("sh")).bg->images[0].url == "https://www.kernel.org/theme/images/bg.png");
    CHECK(styles.at(doc->get_element_by_id("data")).bg->images[0].url == "data:image/png;base64,AAAA");
}

void test_border_shorthands_multivalue() {
    Styled s(R"CSS(
        #b1 { border: thin solid; border-color: #111111 #222222 #333333; }
        #b2 { border-style: solid; border-width: 1px 2px 3px 4px; border-color: #111 #222 #333 #444; }
        #b3 { border-style: solid; border-width: thin medium thick; border-color: #aaa #bbb; }
    )CSS", "<div id=b1></div><div id=b2></div><div id=b3></div>");
    const auto& b1 = s["b1"];
    CHECK(b1.border_top == 1.0f && b1.border_right == 1.0f && b1.border_bottom == 1.0f && b1.border_left == 1.0f);
    CHECK(b1.border_top_color == Color::rgb(0x11, 0x11, 0x11));
    CHECK(b1.border_right_color == Color::rgb(0x22, 0x22, 0x22));
    CHECK(b1.border_left_color == Color::rgb(0x22, 0x22, 0x22));
    CHECK(b1.border_bottom_color == Color::rgb(0x33, 0x33, 0x33));

    const auto& b2 = s["b2"];
    CHECK(b2.border_top == 1.0f && b2.border_right == 2.0f && b2.border_bottom == 3.0f && b2.border_left == 4.0f);
    CHECK(b2.border_top_color == Color::rgb(0x11, 0x11, 0x11));
    CHECK(b2.border_right_color == Color::rgb(0x22, 0x22, 0x22));
    CHECK(b2.border_bottom_color == Color::rgb(0x33, 0x33, 0x33));
    CHECK(b2.border_left_color == Color::rgb(0x44, 0x44, 0x44));

    const auto& b3 = s["b3"];
    CHECK(b3.border_top == 1.0f && b3.border_right == 3.0f && b3.border_left == 3.0f && b3.border_bottom == 5.0f);
    CHECK(b3.border_top_color == Color::rgb(0xaa, 0xaa, 0xaa));
    CHECK(b3.border_bottom_color == Color::rgb(0xaa, 0xaa, 0xaa));
    CHECK(b3.border_right_color == Color::rgb(0xbb, 0xbb, 0xbb));
    CHECK(b3.border_left_color == Color::rgb(0xbb, 0xbb, 0xbb));
}

// Regression test for MacRumors featured card titles: `color: inherit` / `currentColor` and CSS-wide keywords.
void test_css_wide_keywords_and_color_inherit() {
    Styled s(R"CSS(
        a { color: #000060; }
        .heading { color: #041427; }
        .heading a { color: inherit; }
        .card .title { color: #ffffff; background-color: #152a44; }
        .cur a { color: currentColor; }
        .init { color: #ff0000; }
        .init span { color: initial; }
        .uns { color: #00aa00; background-color: #222222; }
        .uns span { color: #ff00ff; color: unset; background-color: inherit; }
        .minw-default { display: block; }
        .minw-zero { min-width: 0; }
    )CSS", R"HTML(
        <div class="card"><div class="heading title"><a id="a1" href="#">Title</a></div></div>
        <div class="card"><div class="cur title"><a id="a2" href="#">CurrentColor</a></div></div>
        <div class="init"><span id="s_init">Init</span></div>
        <div class="uns"><span id="s_uns">Unset</span></div>
        <div id="mw_def" class="minw-default"></div>
        <div id="mw_zero" class="minw-zero"></div>
    )HTML");
    CHECK(s["a1"].color == Color::rgb(255, 255, 255));
    CHECK(s["a2"].color == Color::rgb(255, 255, 255));
    CHECK(s["s_init"].color == ComputedStyle{}.color);
    CHECK(s["s_uns"].color == Color::rgb(0, 0xaa, 0));
    CHECK(s["s_uns"].background == Color::rgb(0x22, 0x22, 0x22));
    CHECK(s["mw_def"].min_width.is_auto());
    CHECK(!s["mw_zero"].min_width.is_auto() && s["mw_zero"].min_width.value == 0.0f);
}

// Regression test for Crates.io UnoCSS mask properties: var() substitution, non-inheritance, and mask: none reset.
void test_css_mask_non_inheriting() {
    Styled s(R"CSS(
        .i-mdi\:download {
            --un-icon: url("data:image/svg+xml;utf8,%3Csvg viewBox='0 0 24 24'%3E%3Cpath d='M5 20h14v-2H5z'/%3E%3C/svg%3E");
            -webkit-mask: var(--un-icon) no-repeat;
            mask: var(--un-icon) no-repeat;
            background-color: currentColor;
            -webkit-mask-size: 100% 100%;
            mask-size: 100% 100%;
        }
        .cleared { mask: none; }
    )CSS", R"HTML(
        <span id="icon" class="i-mdi:download"><span id="child"></span></span>
        <span id="none" class="i-mdi:download cleared"></span>
    )HTML");
    const FillStyleRef& icon = s["icon"].mask;
    CHECK(icon && icon->images.size() == 1 && icon->images[0].url.rfind("data:image/svg+xml", 0) == 0);
    CHECK(icon && icon->sizes.size() == 1 && icon->sizes[0].w == Length::pct(100.0f) && icon->sizes[0].h == Length::pct(100.0f));
    CHECK(!s["child"].mask && !s["none"].mask);
}

// A random selector with a predicate that decides it by exhaustive search, independent of the matcher.
struct SelectorOracle {
    using Pred = std::function<bool(const Node*)>;
    struct Chain {
        std::string text;
        std::vector<Pred> parts;
        std::vector<char> combs; // combs[i] joins parts[i] and parts[i + 1]
    };
    std::mt19937 rng{20261230};

    int pick(int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); }

    static bool holds(const Chain& c, size_t i, const Node* n) {
        if (!c.parts[i](n)) return false;
        if (i == 0) return true;
        switch (c.combs[i - 1]) {
        case '>': return up(n) && up(n)->is_element() && holds(c, i - 1, up(n));
        case '+': return n->prev_element_sibling() && holds(c, i - 1, n->prev_element_sibling());
        case '~':
            for (const Node* s = n->prev_element_sibling(); s; s = s->prev_element_sibling())
                if (holds(c, i - 1, s)) return true;
            return false;
        default:
            for (const Node* p = up(n); p && p->is_element(); p = up(p))
                if (holds(c, i - 1, p)) return true;
            return false;
        }
    }

    static int index(const Node* n, const Pred& p, bool from_end) {
        int idx = 1;
        for (const Node* s = n; (s = from_end ? s->next_element_sibling() : s->prev_element_sibling());) idx += p(s);
        return idx;
    }

    std::pair<std::string, Pred> compound(int depth) {
        const std::string cls(1, static_cast<char>('a' + pick(4)));
        const Pred has_cls = [cls](const Node* n) { return n->has_class(cls); };
        const int kind = depth > 2 ? 0 : pick(12);
        if (kind <= 5) return {"." + cls, has_cls};
        if (kind == 6) return {"*", [](const Node*) { return true; }};
        if (kind == 7) {
            const int k = 1 + pick(3);
            const bool end = pick(2) != 0;
            return {std::string(end ? ":nth-last-child(" : ":nth-child(") + std::to_string(k) + "n of ." + cls + ")",
                    [=](const Node* n) { return has_cls(n) && index(n, has_cls, end) % k == 0; }};
        }
        if (kind == 8) {
            const Pred same = [](const Node* n) { return n->tag == "p"; };
            return {"p:nth-of-type(odd)", [=](const Node* n) { return same(n) && index(n, same, false) % 2 == 1; }};
        }
        const Chain x = chain(depth + 1), y = chain(depth + 1);
        if (kind == 9 || kind == 10) {
            const bool neg = kind == 9;
            return {(neg ? ":not(" : ":is(") + x.text + ", " + y.text + ")", [=](const Node* n) {
                        return (holds(x, x.parts.size() - 1, n) || holds(y, y.parts.size() - 1, n)) != neg;
                    }};
        }
        const char lead = " >+~"[pick(4)];
        return {has_text(lead, x), has_pred(lead, x)};
    }

    static std::string has_text(char lead, const Chain& x) { return std::string(":has(") + lead + " " + x.text + ")"; }
    // Shadow trees hang below their host; the host itself has no class and no tag the chains ask for.
    static const Node* up(const Node* n) { return n->parent && n->parent->shadow_host ? n->parent->shadow_host : n->parent; }

    // `of_host`: `:host:has()`, which looks into the shadow tree
    static Pred has_pred(char lead, const Chain& x, bool of_host = false) {
        return [=](const Node* anchor) {
            Chain full = x;
            full.parts.insert(full.parts.begin(), [anchor](const Node* n) { return n == anchor; });
            full.combs.insert(full.combs.begin(), lead);
            const Node* top = anchor;
            while (top->parent) top = top->parent;
            if (of_host && (lead == ' ' || lead == '>')) top = anchor->shadow_root.get();
            bool hit = false;
            walk_nodes(top, false, [&](const Node* n) {
                hit = hit || (n->is_element() && holds(full, full.parts.size() - 1, n));
                return !hit;
            });
            return hit;
        };
    }

    // Classes joined by combinators, e.g. "a~b c"
    static Chain classes(std::string_view spec) {
        Chain c;
        for (size_t i = 0; i < spec.size(); i += 2) {
            const std::string cls(1, spec[i]);
            c.text += "." + cls;
            c.parts.push_back([cls](const Node* n) { return n->has_class(cls); });
            if (i + 1 < spec.size()) {
                c.combs.push_back(spec[i + 1]);
                c.text += std::string(" ") + spec[i + 1] + " ";
            }
        }
        return c;
    }

    Chain chain(int depth) {
        Chain c;
        const int n = 1 + pick(depth == 0 ? 5 : 3);
        for (int i = 0; i < n; ++i) {
            if (i > 0) {
                c.combs.push_back(" >+~"[pick(4)]);
                c.text += std::string(" ") + c.combs.back() + " ";
            }
            auto [text, pred] = compound(depth);
            c.text += text;
            c.parts.push_back(std::move(pred));
        }
        return c;
    }
};

// Compares cascade, query and single-element matching with the reference; returns the number of wrong selectors.
int compare_with_reference(Styled& p, const std::vector<SelectorOracle::Chain>& chains, int& hits) {
    std::string css;
    for (size_t k = 0; k < chains.size(); ++k) css += chains[k].text + " { --m" + std::to_string(k) + ": 1 }\n";
    p.sheets = {parse_css(css)};
    p.styles = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
    int wrong = 0;
    for (size_t k = 0; k < chains.size(); ++k) {
        const auto& c = chains[k];
        const auto sels = parse_selector_list(c.text);
        const auto found = query_selector_all(p.doc->root.get(), c.text);
        const std::string prop = "--m" + std::to_string(k);
        size_t at = 0;
        int bad = 0;
        walk_nodes(p.doc->root.get(), false, [&](Node* n) {
            if (!n->is_element()) return true;
            const bool want = SelectorOracle::holds(c, c.parts.size() - 1, n);
            const bool queried = at < found.size() && found[at] == n;
            at += queried;
            hits += want;
            bad += want != queried;
            bad += want != matches_selector_list(n, sels);
            if (auto it = p.styles.find(n); it != p.styles.end()) {
                const ComputedStyle& st = it->second;
                const Node* up = n->parent;
                const bool inherited = up && up->is_element() && p.styles.at(up).custom_props &&
                                       p.styles.at(up).custom_props->lookup(prop);
                const bool set = st.custom_props && st.custom_props->lookup(prop);
                bad += set != (want || inherited);
            }
            return true;
        });
        bad += query_selector(p.doc->root.get(), c.text) != (found.empty() ? nullptr : found[0]);
        if (bad && wrong++ < 5) std::fprintf(stderr, "selector mismatch (%d): %s\n", bad, c.text.c_str());
    }
    return wrong;
}

// Random tree below #r. `recent` favours the latest nodes as parents, `one_in` is the class density.
void grow_tree(Styled& p, SelectorOracle& gen, int size, int recent, int one_in) {
    std::vector<Node*> nodes{p.doc->get_element_by_id("r")};
    for (int i = 0; i < size; ++i) {
        const int n_nodes = static_cast<int>(nodes.size());
        const int at = gen.pick(3) ? n_nodes - 1 - gen.pick(std::min(recent, n_nodes)) : gen.pick(n_nodes);
        Node* n = nodes[static_cast<size_t>(at)]->append_child(p.doc->create_element(gen.pick(2) ? "p" : "div"));
        std::string cls;
        for (char c = 'a'; c <= 'd'; ++c)
            if (gen.pick(one_in) == 0) cls += std::string(1, c) + " ";
        n->set_attr("class", cls);
        nodes.push_back(n);
    }
}

void test_matcher_against_reference() {
    SelectorOracle gen;
    int wrong = 0, hits = 0;
    for (int round = 0; round < 150; ++round) {
        Styled p("", "<div id=r></div>");
        grow_tree(p, gen, 60, 6, 3);
        std::vector<SelectorOracle::Chain> chains;
        for (int k = 0; k < 8; ++k) chains.push_back(gen.chain(0));
        wrong += compare_with_reference(p, chains, hits);
    }
    CHECK(wrong == 0);
    CHECK(hits > 5000);

    // Large sparse trees: searches fail often enough to use the :has() index and the sibling marks
    wrong = hits = 0;
    for (int round = 0; round < 6; ++round) {
        Styled p("", "<div id=r></div>");
        const bool flat = round % 2 != 0;
        if (flat) {
            Node* r = p.doc->get_element_by_id("r");
            for (int i = 0; i < 500; ++i) {
                Node* n = r->append_child(p.doc->create_element("p"));
                const int k = gen.pick(60);
                n->set_attr("class", k < 4 ? std::string(1, static_cast<char>('a' + k)) : "");
                if (gen.pick(40) == 0) n->append_child(p.doc->create_element("i"))->set_attr("class", "a");
            }
        } else {
            grow_tree(p, gen, 1500, 2, 40);
        }
        std::vector<SelectorOracle::Chain> chains;
        for (const char* spec : {"a~b", "a~b~c", "a+b~c", "a b~c", "a>b", "a b c"}) chains.push_back(SelectorOracle::classes(spec));
        for (const char lead : {' ', '>', '+', '~'}) {
            for (const char* spec : {"a", "b a", "b~a", "c>a"}) {
                const auto x = SelectorOracle::classes(spec);
                chains.push_back({SelectorOracle::has_text(lead, x), {SelectorOracle::has_pred(lead, x)}, {}});
            }
        }
        wrong += compare_with_reference(p, chains, hits);
    }
    CHECK(wrong == 0);
    CHECK(hits > 1000);
}

// :has() of page and shadow sheets on hosts among siblings, and inside of their shadow trees
void test_has_across_shadow_trees() {
    SelectorOracle gen;
    int wrong = 0, hits = 0;
    const size_t limit = has_direct_visits;
    std::vector<std::pair<char, SelectorOracle::Chain>> args;
    std::string page, shadow;
    for (const char lead : {' ', '>', '+', '~'})
        for (const char* spec : {"a", "a b", "a>b", "b~a", "b~c d", "d>a+b"}) args.emplace_back(lead, SelectorOracle::classes(spec));
    for (size_t k = 0; k < args.size(); ++k) {
        const std::string has = SelectorOracle::has_text(args[k].first, args[k].second), id = std::to_string(k);
        page += has + " { --p" + id + ": 1 }\n";
        shadow += ":host" + has + " { --h" + id + ": 1 }\n p" + has + ", div" + has + " { --i" + id + ": 1 }\n";
    }
    for (int round = 0; round < 6; ++round) {
        // The last round exceeds the limit in use, once with siblings and once in a shadow tree
        const bool large = round == 5;
        has_direct_visits = large ? limit : round % 2 ? 50 : 0;
        Styled p(page, "<div id=r></div>");
        Node* r = p.doc->get_element_by_id("r");
        std::vector<Node*> hosts;
        for (int i = 0; i < (large ? 5000 : 60); ++i) {
            Node* n = r->append_child(p.doc->create_element(large ? "p" : "x"));
            if (large && i > 1) continue;
            if (!large && gen.pick(4)) {
                n->set_attr("class", std::string(1, "abcd"[gen.pick(4)]));
                n->append_child(p.doc->create_element("p"))->set_attr("class", std::string(1, "abcd"[gen.pick(4)]));
                continue;
            }
            n->shadow_root = p.doc->create_element("#document-fragment");
            n->shadow_root->shadow_host = n;
            adopt(*n, shadow);
            hosts.push_back(n);
            std::vector<Node*> nodes{n->shadow_root.get()};
            for (int j = 0; j < (large ? 5000 : 20); ++j) {
                Node* c = nodes[static_cast<size_t>(gen.pick(static_cast<int>(nodes.size())))]->append_child(p.doc->create_element(gen.pick(2) ? "p" : "div"));
                if (large ? j > 4980 : gen.pick(3) == 0) c->set_attr("class", std::string(1, "abcd"[gen.pick(4)]));
                nodes.push_back(c);
            }
        }
        if (large) r->children.back()->append_child(p.doc->create_element("p"))->set_attr("class", "a");
        p.styles = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
        auto set = [&](const Node* n, const char* prefix, size_t k) {
            const auto it = p.styles.find(n);
            return it != p.styles.end() && it->second.custom_props && it->second.custom_props->lookup(prefix + std::to_string(k));
        };
        for (size_t k = 0; k < args.size(); ++k) {
            const auto& [lead, x] = args[k];
            const auto of_node = SelectorOracle::has_pred(lead, x), of_host = SelectorOracle::has_pred(lead, x, true);
            int bad = 0;
            auto expect = [&](bool want, bool got) { hits += want; bad += want != got; };
            const bool inherited = set(r, "--p", k);
            for (const Node* h : hosts) {
                expect(of_host(h), set(h, "--h", k));
                expect(of_node(h) || inherited, set(h, "--p", k));
                if (large) continue; // the reference is quadratic
                walk_nodes(h->shadow_root.get(), false, [&](const Node* n) {
                    if (n->parent) expect(of_node(n) || set(SelectorOracle::up(n), "--i", k), set(n, "--i", k));
                });
            }
            if (bad && wrong++ < 5) std::fprintf(stderr, "round %d, :has() mismatch (%d): %c %s\n", round, bad, lead, x.text.c_str());
        }
    }
    has_direct_visits = limit;
    CHECK(wrong == 0);
    CHECK(hits > 1000);

    // Same selector text in both kinds of sheet, and an anchor the index cannot reach
    Styled q("div:is(.no :is(.no), :host) { width: 7px } div:is(.no :is(.no), :target) { height: 7px }", "<div id=h><p></p></div>");
    Node* h = q.doc->get_element_by_id("h");
    h->shadow_root = q.doc->create_element("#document-fragment");
    h->shadow_root->shadow_host = h;
    adopt(*h, ":host:is(.no :is(.no), :host) { color: red } :host(:is(.no :is(.no), :target)) { opacity: 0.5 }");
    q.doc->url_hash = "h";
    q.styles = compute_styles(*q.doc, q.sheets, 1280.0f, 800.0f);
    CHECK(q.red("h") && q["h"].width.is_auto());
    CHECK(q["h"].height.value == 7.0f && q["h"].opacity == 0.5f);

    has_direct_visits = 0;
    auto holder = q.doc->create_text("");
    Node* outer = holder->append_child(q.doc->create_element("div"));
    outer->append_child(q.doc->create_element("p"))->append_child(q.doc->create_element("b"));
    Node* top = q.doc->get_element_by_id("h")->append_child(std::move(holder));
    {
        ScopedMatchMemo memo;
        CHECK(matches_selector_list(outer, parse_selector_list(":has(p b)")));
        CHECK(!matches_selector_list(outer, parse_selector_list(":has(b p)")));
        CHECK(matches_selector_list(outer->children[0].get(), parse_selector_list(":not(:has(~ p b))")));
    }
    has_direct_visits = limit;
    CHECK(top->parent == h);
}

void test_matching_cost() {
    auto timed = [](const char* what, double limit_ms, const std::string& css, const std::string& body) {
        const auto t0 = std::chrono::steady_clock::now();
        Styled p(css, body);
        const double ms = ms_since(t0);
        if (ms >= limit_ms) std::fprintf(stderr, "%s: %.0f ms\n", what, ms);
        return ms < limit_ms;
    };
    // Each of these needs seconds to minutes when failures are retried from every ancestor or sibling
    const std::string deep = repeat("<div>", 200) + "<p>x</p>";
    CHECK(timed("descendant", 2000, "x " + repeat("div ", 12) + "p { color: red } x > div " + repeat("div > div ", 8) + "p { color: red }", deep));
    CHECK(timed("nested :is", 2000, repeat(":is(", 10) + "x p" + repeat(", * p)", 10) + " { color: red }", deep));
    const std::string wide = repeat("<i></i>", 30000);
    CHECK(timed("siblings", 4000, "i[x] ~ i { color: red } i[x] ~ i ~ i ~ i { color: red } i[x] > i ~ i { color: red }", wide));
    CHECK(timed("nth", 4000, "i:nth-child(2n of :not([x])) { color: red } i:nth-last-child(3 of i) ~ b { color: red }"
                             "i:nth-child(7n) + i { color: red } i:nth-last-of-type(5n) + i { color: red }", wide));
    CHECK(timed("has siblings", 4000, "i:has(~ b) { color: red } i:has(~ i b) { color: red } i:has(+ b) { color: red }", wide));
    CHECK(timed("has descendants", 4000, "div:has(b) { color: red } div:has(> div b) { color: red } :has(i) { color: red }",
                repeat("<div>", 400) + repeat("<i></i>", 20000)));
}

void test_has() {
    Styled p("#far:has(.x) { color: red } #anc:has(.anc .y) { color: red } #in:has(.in .y) { color: red }"
             "#w:has(b) { width: 1px } #w.k { width: 2px } #o:has(#nope, b) { width: 1px } #o.k.k.k { width: 2px }",
             "<div id=far>" + repeat("<i></i>", 1000) + "<b class=x></b></div>"
             "<div class=anc><div id=anc><b class=y></b></div></div><div id=in><div class=in><b class=y></b></div></div>"
             "<div id=w class=k><b></b></div><div id=o class=k><b></b></div>");
    CHECK(p.red("far"));
    CHECK(!p.red("anc")); // both compounds must be below the anchor
    CHECK(p.red("in"));
    CHECK(p["w"].width.value == 2.0f); // :has(b) weighs (0,0,1)
    CHECK(p["o"].width.value == 1.0f); // :has(#nope, b) weighs (1,0,0)
}

// Properties set by the invalidation tests, as one comparable text per element
std::string style_text(const StyleMap& styles, const Node* n, size_t n_props) {
    const auto it = styles.find(n);
    if (it == styles.end()) return "none";
    std::string out = std::to_string(it->second.color.r) + "/" + std::to_string(it->second.width.value);
    for (size_t k = 0; k < n_props; ++k) {
        const std::string* v = it->second.custom_props ? it->second.custom_props->lookup("--m" + std::to_string(k)) : nullptr;
        out += v ? "1" : "0";
    }
    if (it->second.mask) for (const FillImage& i : it->second.mask->images) out += i.url;
    return out;
}

// Applies pending changes and compares every visible element with a complete computation.
int stale_after_update(Styled& p, size_t n_props) {
    update_styles(*p.doc, p.sheets, MediaEnv{}, p.styles);
    const auto deps = p.doc->selector_deps; // the reference must not reset the bookkeeping under test
    p.doc->selector_deps = nullptr;
    const StyleMap fresh = compute_styles(*p.doc, p.sheets, 1280.0f, 800.0f);
    p.doc->selector_deps = deps;
    int bad = 0;
    walk_nodes(p.doc->root.get(), true, [&](const Node* n) {
        if (n->is_element() && fresh.count(n)) bad += style_text(p.styles, n, n_props) != style_text(fresh, n, n_props);
    });
    return bad;
}

void test_invalidation_against_full_restyle() {
    SelectorOracle gen;
    int wrong = 0;
    const char* fixed[] = {
        "p:empty + p", "div:has(p:empty)", ".a:empty ~ .b", "[data-x] ~ p", "div:has(> [data-x='2'])", ":checked ~ .c", ".b:has(:checked)",
        ".a:not(:has(.b)) > p", "p:nth-last-child(2)", "div:has(p + div)", "#k ~ .d", "p:only-child", ".c:has(~ .d .a) p", ":is(.a > .b) + *",
        "p:has(~ :not(.a))", "div:not(:is(.a .b)) + p", "input:placeholder-shown + p", ":nth-child(2 of [data-x]) p",
        "p:hover > *", ":is(p:hover, .a) + p", "div:has(:hover) ~ p", ":not(:hover) > .b", ":active .c", "p:has(+ :focus)", ".a:focus-within p",
        ":focus ~ .b", ":not(:defined) + *", "div:has(> :defined.a)", ":nth-child(odd of :hover) p"};
    const int n_fixed = static_cast<int>(std::size(fixed));
    for (int round = 0; round < 6 * n_fixed; ++round) {
        Styled p("", "<div id=r></div>");
        grow_tree(p, gen, 30, 6, 3);
        std::vector<Node*> nodes;
        walk_nodes(p.doc->get_element_by_id("r"), false, [&](Node* n) { nodes.push_back(n); });
        for (int k = 0; k < 4; ++k) {
            Node* in = nodes[static_cast<size_t>(gen.pick(static_cast<int>(nodes.size())))]->append_child(p.doc->create_element("input"));
            in->set_attr("placeholder", "x");
            nodes.push_back(in);
            nodes.push_back(in->parent->append_child(p.doc->create_element("x-" + std::to_string(k))));
        }
        std::vector<NodeRef> hovered, active;
        // One rule at a time: another one would mark more and hide a missing dependency
        const std::vector<std::string> sels{round % 6 ? fixed[round / 6] : gen.chain(0).text};
        std::string css;
        for (size_t k = 0; k < sels.size(); ++k) css += sels[k] + " { --m" + std::to_string(k) + ": 1 }\n";
        p.sheets = {parse_css(css)};
        p.doc->dirty_style = true;
        update_styles(*p.doc, p.sheets, MediaEnv{}, p.styles);

        for (int step = 0; step < 40; ++step) {
            std::string what;
            for (int k = 1 + gen.pick(2); k > 0; --k) {
                Node* n = nodes[static_cast<size_t>(gen.pick(static_cast<int>(nodes.size())))];
                const int kind = gen.pick(12);
                what += " " + std::to_string(kind);
                if (kind <= 2) {
                    std::string cls;
                    for (char c = 'a'; c <= 'd'; ++c)
                        if (gen.pick(3) == 0) cls += std::string(1, c) + " ";
                    n->set_attr("class", cls);
                    mark_attr_mutated(p.doc.get(), n, "class");
                } else if (kind == 3) {
                    if (gen.pick(2)) n->set_attr("data-x", std::to_string(gen.pick(3)));
                    else n->remove_attr("data-x");
                    mark_attr_mutated(p.doc.get(), n, "data-x");
                } else if (kind == 4) {
                    if (Node* k0 = p.doc->get_element_by_id("k")) k0->remove_attr("id");
                    if (n != nodes[0]) n->set_attr("id", "k");
                    mark_attr_mutated(p.doc.get(), n, "id");
                } else if (kind == 5) {
                    if (n->tag != "input") continue;
                    if (gen.pick(2)) n->set_checked(!n->is_checked());
                    else n->set_control_value(gen.pick(2) ? "v" : "");
                } else if (kind == 6) {
                    if (n->first_element_child()) continue;
                    n->set_text_content(n->children.empty() ? "t" : "");
                    mark_dom_mutated(p.doc.get(), n);
                } else if (kind == 8 || kind == 9) {
                    Node* to = gen.pick(4) && n->connected ? n : nullptr;
                    move_path_state(kind == 8 ? hovered : active, node_path(to), kind == 8 ? StyleState::Hover : StyleState::Active);
                } else if (kind == 10) {
                    p.doc->set_focused(gen.pick(4) && n->connected ? n : nullptr);
                } else if (kind == 11) {
                    p.doc->define_custom_element("x-" + std::to_string(gen.pick(4)));
                } else {
                    // Move below another element outside of its own subtree
                    Node* to = nodes[static_cast<size_t>(gen.pick(static_cast<int>(nodes.size())))];
                    bool inside = n == nodes[0];
                    for (Node* up = to; up; up = up->parent) inside |= up == n;
                    if (inside || !n->parent || !to->connected) continue;
                    Node* from = n->parent;
                    auto owned = from->remove_child(n);
                    mark_dom_mutated(p.doc.get(), from);
                    to->insert_child_before(std::move(owned), static_cast<size_t>(gen.pick(3)));
                    mark_dom_mutated(p.doc.get(), to);
                }
            }
            if (const int bad = stale_after_update(p, sels.size())) {
                if (wrong++ < 5) std::fprintf(stderr, "%d stale after%s with:\n%s", bad, what.c_str(), css.c_str());
                break;
            }
        }
    }
    CHECK(wrong == 0);
}

// Changes that only one kind of dependency covers; #x is red after some of them only
void test_invalidation_cases() {
    struct Case {
        const char* css;
        const char* body;
        const char* changed;
        std::function<void(Node&)> change;
    };
    auto set_class = [](const char* c) { return [c](Node& n) { n.set_attr("class", c); mark_attr_mutated(n.owner_doc, &n, "class"); }; };
    auto set_text = [](const char* t) { return [t](Node& n) { n.set_text_content(t); mark_dom_mutated(n.owner_doc, &n); }; };
    auto add = [](const char* tag) { return [tag](Node& n) { n.append_child(n.owner_doc->create_element(tag)); mark_dom_mutated(n.owner_doc, &n); }; };
    const Case cases[] = {
        {"#x:has(p:not(:empty))", "<div id=x><i><p id=c></p></i></div>", "c", set_text("t")},
        {"#x:has(u:not(:last-child))", "<div id=x><i><b id=c><u></u></b></i></div>", "c", add("s")},
        {"#x:has(s)", "<div id=x><i><b id=c></b></i></div>", "c", add("s")},
        {"#x:has(:is(.a .b))", "<div id=c><div id=x><p class=b></p></div></div>", "c", set_class("a")},
        {"#x:has(~ div .a)", "<div id=x></div><p></p><div><b><i id=c></i></b></div>", "c", set_class("a")},
        {"input:not(:placeholder-shown) + #x", "<input id=c placeholder=p><p id=x></p>", "c", [](Node& n) { n.set_control_value("v"); }},
        {"input:checked ~ div #x", "<input id=c><p></p><div><p id=x></p></div>", "c", [](Node& n) { n.set_checked(true); }},
        {"#x:nth-child(1 of .a)", "<b class=a></b><p id=c></p><p class=a id=x></p>", "c", [](Node& n) {
             Node* b = n.prev_element_sibling();
             b->set_attr("class", "");
             mark_attr_mutated(n.owner_doc, b, "class");
         }},
        {":not(:empty) + #x", "<p id=c></p><p id=x></p>", "c", set_text("t")},
        {"[lang=de] p:lang(de)", "<div id=c><b><p id=x></p></b></div>", "c", [](Node& n) { n.set_attr("lang", "de"); mark_attr_mutated(n.owner_doc, &n, "lang"); }},
        {"#c + #x", "<p id=c0></p><p id=x></p>", "c0", [](Node& n) { n.set_attr("id", "c"); mark_attr_mutated(n.owner_doc, &n, "id"); }},
    };
    for (const Case& c : cases) {
        Styled p(std::string(c.css) + " { color: red }", c.body);
        update_styles(*p.doc, p.sheets, MediaEnv{}, p.styles);
        p.doc->dirty_style = false;
        const bool before = p.red("x");
        c.change(*p.doc->get_element_by_id(c.changed));
        const bool narrow = !p.doc->dirty_style || std::string_view(c.css).find(":is(") != std::string_view::npos;
        const bool ok = !before && narrow && stale_after_update(p, 0) == 0 && p.red("x");
        if (!ok) std::fprintf(stderr, "invalidation: %s\n", c.css);
        CHECK(ok);
    }

    // Masks are not inherited
    Styled m(".on > #x, .on + #y { mask-image: url(m.svg) }", "<div id=c><p id=x><b id=z></b></p></div><p id=y></p>");
    update_styles(*m.doc, m.sheets, MediaEnv{}, m.styles);
    m.doc->dirty_style = false;
    for (const char* cls : {"on", "", "on"}) {
        set_class(cls)(*m.doc->get_element_by_id("c"));
        CHECK(stale_after_update(m, 0) == 0);
        for (const char* id : {"x", "y", "z"})
            CHECK((style_text(m.styles, m.node(id), 0).find("m.svg") != std::string::npos) == (*cls != 0 && *id != 'z'));
    }

    // The same parent again after a restyle
    Styled p(":empty + #x { color: red }", "<p id=c></p><p id=x></p>");
    p.doc->dirty_style = false;
    Node* c = p.doc->get_element_by_id("c");
    set_text("t")(*c);
    CHECK(stale_after_update(p, 0) == 0 && !p.red("x"));
    set_text("")(*c);
    CHECK(stale_after_update(p, 0) == 0 && p.red("x"));
}

// :hover, :active and :focus-within restyle only what depends on the nodes where they change
void test_state_invalidation() {
    Styled p(".m:hover > u { color: red } li:hover + li { color: red } div:has(:focus) em { color: red } .f:focus-within { color: red }"
             "b:active i { color: red }",
             "<div class=m><u id=u></u><p id=q><s id=t></s></p><p id=r></p></div><ul><li id=l1><s id=k></s></li><li id=l2></li></ul>"
             "<div class=f id=f><input id=in><em id=e></em></div><b><s id=s><i id=i></i></s></b>");
    Document& d = *p.doc;
    update_styles(d, p.sheets, MediaEnv{}, p.styles);
    d.dirty_style = false;
    std::vector<NodeRef> path;
    auto hover = [&](const char* id) {
        Node* n = id ? d.get_element_by_id(id) : nullptr;
        move_path_state(path, node_path(n), StyleState::Hover);
        const bool restyled = d.needs_style_recompute();
        CHECK(!d.dirty_style && stale_after_update(p, 0) == 0);
        return restyled;
    };
    CHECK(hover("t") && p.red("u"));
    CHECK(!hover("q") && !hover("r") && p.red("u")); // still inside .m
    CHECK(hover("k") && !p.red("u") && p.red("l2"));
    Node* l1 = d.get_element_by_id("l1");
    l1->remove_child(d.get_element_by_id("k")); // destroys the hovered node
    mark_dom_mutated(&d, l1);
    CHECK(stale_after_update(p, 0) == 0);
    CHECK(hover(nullptr) && !p.red("l2") && !l1->hovered);

    CHECK(hover("u"));
    for (const char* css : {"p:hover { color: red }", "a:hover { color: red }"}) {
        // Nothing here is a p under the pointer or a link
        Styled q(css, "<div><b id=x></b><b id=y></b></div>");
        update_styles(*q.doc, q.sheets, MediaEnv{}, q.styles);
        q.doc->dirty_style = false;
        std::vector<NodeRef> none;
        move_path_state(none, node_path(q.doc->get_element_by_id("x")), StyleState::Hover);
        CHECK(!q.doc->needs_style_recompute());
    }

    d.set_focused(d.get_element_by_id("in"));
    CHECK(!d.dirty_style && stale_after_update(p, 0) == 0 && p.red("e") && p.red("f"));
    d.set_focused(d.get_element_by_id("r"));
    CHECK(!d.dirty_style && stale_after_update(p, 0) == 0 && !p.red("e") && !p.red("f"));
    std::vector<NodeRef> pressed;
    move_path_state(pressed, node_path(d.get_element_by_id("s")), StyleState::Active);
    CHECK(!d.dirty_style && stale_after_update(p, 0) == 0 && p.red("i"));
}

void test_invalidation_scope() {
    Styled p(".p.on + .q { width: 111px } .w:has(.on) { width: 222px } #c:checked ~ .z { width: 77px } .t:hover b { color: red } .f { color: red }"
             "ol { counter-reset: n } li { counter-increment: n } li.skip { counter-increment: none } li::before { content: counter(n) }",
             "<div class=w id=w><div class=p id=p></div><div class=q id=q></div><div class=q id=q2></div></div>"
             "<input type=checkbox id=c><i id=i></i><div class=z id=z></div><div id=n style='display:none'><b id=nb><u id=nu></u></b></div>"
             "<ol><li id=l1></li><li id=l2></li></ol>");
    Document& d = *p.doc;
    auto clean = [&] { update_styles(d, p.sheets, MediaEnv{}, p.styles); d.dirty_style = d.dirty_layout = d.dirty_paint = false; };
    auto node = [&](const char* id) { return d.get_element_by_id(id); };
    clean();

    // No rule mentions these
    for (const char* name : {"class", "id", "data-x", "aria-label"}) {
        node("i")->set_attr(name, "other");
        mark_attr_mutated(&d, d.get_element_by_id("other") ? node("other") : node("i"), name);
        if (Node* o = d.get_element_by_id("other")) o->set_attr("id", "i");
    }
    CHECK(!d.needs_style_recompute() && !d.dirty_layout && !d.dirty_paint);
    // Presentation still follows
    node("i")->set_attr("style", "width: 5px");
    mark_attr_mutated(&d, node("i"), "style");
    clean();
    CHECK(p["i"].width.value == 5.0f);

    node("p")->set_attr("class", "p on");
    mark_attr_mutated(&d, node("p"), "class");
    CHECK(!d.dirty_style && node("q")->dirty_style_subtree && !node("q2")->dirty_style_subtree);
    clean();
    CHECK(p["q"].width.value == 111.0f && p["w"].width.value == 222.0f && p["q2"].width.is_auto());
    node("c")->set_checked(true);
    clean();
    CHECK(p["z"].width.value == 77.0f);

    // Changes below display:none wait for the element to be shown
    node("nu")->set_attr("class", "f");
    mark_attr_mutated(&d, node("nu"), "class");
    std::vector<Node*> roots;
    update_styles(d, p.sheets, MediaEnv{}, p.styles, nullptr, &roots);
    CHECK(roots.size() == 1 && roots[0] == node("nu"));
    node("n")->remove_attr("style");
    mark_attr_mutated(&d, node("n"), "style");
    clean();
    CHECK(p.red("nu"));

    // Counters reach later elements
    CHECK(p["l2"].before_style && p["l2"].before_style->content == "2");
    node("l1")->set_attr("class", "skip");
    mark_attr_mutated(&d, node("l1"), "class");
    clean();
    CHECK(p["l2"].before_style && p["l2"].before_style->content == "1");
}

void test_invalidation_in_shadow_trees() {
    Styled p(".deep b { color: red }", "<div id=before></div><div id=h><p id=l>x</p></div><div id=after class=deep></div>");
    Document& d = *p.doc;
    auto element = [&](Node* parent, const char* tag, const char* cls) {
        Node* n = parent->append_child(d.create_element(tag));
        n->set_attr("class", cls);
        return n;
    };
    Node* host = d.get_element_by_id("h");
    host->shadow_root = d.create_element("#document-fragment");
    host->shadow_root->shadow_host = host;
    host->shadow_root->connected = true;
    Node* box = element(host->shadow_root.get(), "div", "");
    Node* slot = element(box, "slot", "");
    Node* tail = element(host->shadow_root.get(), "p", "");
    adopt(*host, ":host(.on) p { width: 5px } ::slotted(.s) { width: 6px } .x ::slotted(p) { height: 7px }"
                               ".c { color: red } .x + p { height: 8px } :host:has(~ .a) p { opacity: 0.5 }");
    p.styles.clear();
    auto change = [&](Node* n, const char* cls) {
        n->set_attr("class", cls);
        mark_attr_mutated(&d, n, "class");
        CHECK(!d.dirty_style);
        CHECK(stale_after_update(p, 0) == 0);
    };
    update_styles(d, p.sheets, MediaEnv{}, p.styles);
    change(host, "on");
    CHECK(p.styles.at(tail).width.value == 5.0f);
    change(d.get_element_by_id("l"), "s");
    CHECK(p["l"].width.value == 6.0f);
    change(box, "x");
    CHECK(p["l"].height.value == 7.0f && p.styles.at(tail).height.value == 8.0f);
    change(slot, "c"); // slotted nodes inherit from the slot
    CHECK(p.red("l"));
    change(d.get_element_by_id("after"), "a");
    CHECK(p.styles.at(tail).opacity == 0.5f);
}

void test_invalidation_cost() {
    Styled p(".on ~ i { color: red } .none:has(b) { color: red } i:has(+ .on) { width: 1px }", "<p id=s></p>" + repeat("<i></i>", 20000) + "<div id=r></div>");
    Document& d = *p.doc;
    update_styles(d, p.sheets, MediaEnv{}, p.styles);
    d.dirty_style = false;
    const auto t0 = std::chrono::steady_clock::now();
    Node* s = d.get_element_by_id("s");
    for (int i = 0; i < 5; ++i) {
        s->set_attr("class", i % 2 ? "" : "on");
        mark_attr_mutated(&d, s, "class");
        update_styles(d, p.sheets, MediaEnv{}, p.styles);
    }
    for (int i = 0; i < 20000; ++i) {
        Node* r = d.get_element_by_id("r");
        r->append_child(d.create_element("b"));
        mark_dom_mutated(&d, r);
    }
    update_styles(d, p.sheets, MediaEnv{}, p.styles);
    const double ms = ms_since(t0);
    CHECK(p.styles.at(s->next_element_sibling()).color.r == 255);
    if (ms >= 4000) std::fprintf(stderr, "invalidation: %.0f ms\n", ms);
    CHECK(ms < 4000);
}

// A length is inherited as it is, a number follows the font size of each element
void test_line_height_inheritance() {
    Styled p(".o { font-size: 20px } .o > i { font-size: 10px } #px { line-height: 30px } #em { line-height: 1.5em } #pc { line-height: 150% }"
             "#num { line-height: 1.5 } #calc { line-height: calc(1 + .5) } #calcpx { line-height: calc(1em + 10px) } #zero { line-height: 0 }"
             "#big { line-height: 400px } #bad { line-height: 30px; line-height: -1px; line-height: nope } #sh { font: 20px/30px serif }"
             "#shn { font: 20px/1.5 serif } #shd { line-height: 30px; font: 20px serif } #back { line-height: 30px } #back > i { line-height: normal }"
             "#late { line-height: 2em; font-size: 40px } #ps { line-height: 30px } #ps::before { content: 'x'; font-size: 10px }"
             "#inh { line-height: 30px } #inh > i { line-height: 3; line-height: inherit }",
             [] {
                 std::string body;
                 for (const char* id : {"px", "em", "pc", "num", "calc", "calcpx", "zero", "big", "bad", "sh", "shn", "shd", "back", "late", "ps", "inh"})
                     body += std::string("<div class=o id=") + id + "><i id=" + id + "-i></i></div>";
                 return body;
             }());
    auto height = [](const ComputedStyle& s) { return s.font_size * s.line_height; }; // negative: normal
    const struct { const char* id; float own, child; } cases[] = {
        {"px", 30, 30}, {"em", 30, 30}, {"pc", 30, 30}, {"num", 30, 15}, {"calc", 30, 15}, {"calcpx", 30, 30}, {"zero", 0, 0}, {"big", 400, 400},
        {"bad", 30, 30}, {"sh", 30, 30}, {"shn", 30, 15}, {"shd", -20, -10}, {"back", 30, -10}, {"late", 80, 80}, {"ps", 30, 30}, {"inh", 30, 30}};
    for (const auto& c : cases) {
        const float own = height(p[c.id]), child = height(p[(std::string(c.id) + "-i").c_str()]);
        const bool ok = std::fabs(own - c.own) < 0.01f && std::fabs(child - c.child) < 0.01f;
        if (!ok) std::fprintf(stderr, "line-height: #%s is %g, its child %g\n", c.id, own, child);
        CHECK(ok);
    }
    CHECK(p["ps"].before_style && std::fabs(height(*p["ps"].before_style) - 30.0f) < 0.01f);
}

// Percentages inside of min(), max() and clamp() refer to the containing block, not to the viewport
void test_math_with_percentages() {
    static_assert(sizeof(Length) == 12);
    const size_t live = MathRef::live();
    const struct { const char* value; float at200, at1000; } cases[] = {
        {"min(50%, 300px)", 100, 300}, {"max(10%, 50px)", 50, 100}, {"clamp(80px, 30%, 250px)", 80, 250}, {"min(300px)", 300, 300},
        {"calc(100% - min(10%, 40px))", 180, 960}, {"calc(2 * max(10%, 30px) + 1px)", 61, 201}, {"max(min(50%, 90px), 20%)", 90, 200},
        {"min(calc(100% - 20px), 25%, 90px)", 50, 90}, {"calc(-1 * max(-10%, -30px))", 20, 30}, {"calc(min(10%, 30px) / 2)", 10, 15},
        {"clamp(100px, calc(50% + 10px), 90%)", 110, 510}, {"min(1px, 2px, 3px, 4px, 5px, 6px, 7px, 8px, 9px, 0.5px)", 0.5f, 0.5f},
        {"max(1%, 2%, 3%, 4%, 5%, 6%, 7%, 8%, 9%, 10%)", 20, 100}};
    for (const auto& c : cases) {
        Styled p(std::string("#x { width: ") + c.value + " }", "<div id=x></div>");
        const Length w = p["x"].width;
        const float a = w.resolve(200, 16, 16, 1280, 800), b = w.resolve(1000, 16, 16, 1280, 800);
        const bool ok = std::fabs(a - c.at200) < 0.01f && std::fabs(b - c.at1000) < 0.01f;
        if (!ok) std::fprintf(stderr, "%s: %g at 200, %g at 1000\n", c.value, a, b);
        CHECK(ok);
    }
    for (const char* bad : {"clamp(1px, 50%)", "min()", "min(10%, )", "calc(min(10%, 5px)", "max(10% 5px)", "clamp(1px, 2px, 3px, 4%)"}) {
        Styled p(std::string("#x { width: 7px; width: ") + bad + " }", "<div id=x></div>");
        CHECK(p["x"].width.resolve(100, 16, 16, 1280, 800) == 7.0f);
    }
    CHECK(MathRef::live() == live);

    Browser b(1000, 500, true);
    b.load_html("<!doctype html><html><head><style>body{margin:0}#w{width:400px}#a{width:min(50%,300px)}#b{padding-left:max(5%,3px);width:10px}"
                "#c{height:min(50%,40px)}#d{height:200px}#e{height:min(50%,150px)}</style></head><body><div id=w><div id=a>x</div><div id=b>x</div>"
                "<div id=c></div><div id=d><div id=e></div></div></div></body></html>", Url::parse("http://127.0.0.1:1/"));
    b.update();
    auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    auto near = [](float x, float want) { return std::fabs(x - want) < 0.01f; };
    CHECK(near(box("a").w, 200) && near(box("b").w, 30));
    CHECK(box("c").h == 0.0f && near(box("e").h, 100)); // of an automatic height: auto
}

// The size of the grid, not of the viewport, sets the number of auto-fill and auto-fit tracks
void test_grid_auto_repeat() {
    const struct { const char* columns; int width, items; const char* tops; float first_w; } cases[] = {
        // `tops`: the row of each item
        {"repeat(auto-fill,minmax(100px,1fr))", 320, 4, "0001", 320.0f / 3}, {"repeat(auto-fill,minmax(100px,1fr))", 320, 2, "00", 320.0f / 3},
        {"repeat(auto-fit,minmax(100px,1fr))", 320, 2, "00", 160}, {"repeat(auto-fit,minmax(100px,1fr))", 320, 4, "0001", 320.0f / 3},
        {"repeat(auto-fill,minmax(min(100%,500px),1fr))", 320, 2, "01", 320}, {"repeat(auto-fill,50px)", 210, 5, "00001", 50},
        {"repeat(auto-fill,25%)", 200, 5, "00001", 50}, {"100px repeat(auto-fill,50px)", 210, 4, "0001", 100},
        {"repeat(auto-fill,40px 60px)", 210, 5, "00001", 40}, {"repeat(auto-fill,minmax(20px,80px))", 170, 3, "001", 80},
        {"repeat(auto-fill,500px)", 100, 2, "01", 500}, {"repeat(auto-fill,1fr)", 100, 2, "01", 100}, {"100px repeat(auto-fill,[a] 30px [b]) 100px", 200, 2, "00", 100}};
    for (const auto& c : cases) {
        Browser b(1000, 500, true);
        std::string items;
        for (int i = 0; i < c.items; ++i) items += "<i id=i" + std::to_string(i) + "></i>";
        b.load_html("<html><head><style>body{margin:0}i{display:block;height:10px}#g{display:grid;width:" + std::to_string(c.width) +
                        "px;grid-template-columns:" + c.columns + "}</style></head><body><div id=g>" + items + "</div></body></html>",
                    Url::parse("http://127.0.0.1:1/"));
        b.update();
        bool ok = true;
        for (int i = 0; i < c.items; ++i) {
            const Rect r = b.layout_root()->find_box(b.document()->get_element_by_id("i" + std::to_string(i)))->border_box;
            ok &= std::fabs(r.y - 10.0f * static_cast<float>(c.tops[i] - '0')) < 0.1f && (i > 0 || std::fabs(r.w - c.first_w) < 0.1f);
            if (!ok) { std::fprintf(stderr, "grid: %s item %d at %g, width %g\n", c.columns, i, r.y, r.w); break; }
        }
        CHECK(ok);
    }
    std::vector<GridTrack> tracks{GridTrack::single(Length::px(10)), GridTrack::single(Length::px(20))};
    GridAutoRepeat rep{{GridTrack::single(Length::px(20))}, 1, 1, false};
    for (const auto& [size, n] : {std::pair{120.0f, 4u}, {50.0f, 1u}, {-1.0f, 1u}, {120.0f, 4u}, {5.0f, 1u}}) { // again and again on the same list
        fit_grid_repeat(tracks, rep, size, 5.0f, 0, 16, 16, 1280, 800);
        CHECK(tracks.size() == n + 1 && rep.count == n && tracks[0].min_len.value == 10.0f);
    }
}

// Numbers with exponents; `e` also starts the unit em
void test_number_syntax() {
    const struct { const char* text; size_t len; float value; } nums[] = {
        {"1e3px", 3, 1000}, {"1em", 1, 1}, {"1e", 1, 1}, {"1e+2%", 4, 100}, {"-1.5E-1x", 7, -0.15f}, {"+.5", 3, 0.5f}, {"1.", 1, 1}, {"1.e3", 1, 1},
        {".", 0, 0}, {"-", 0, 0}, {"inf", 0, 0}, {"nan", 0, 0}, {"0x10", 1, 0}, {"", 0, 0}, {"1e+", 1, 1}, {"1-2", 1, 1}};
    for (const auto& c : nums) {
        float v = 0;
        const size_t len = scan_css_number(c.text, v);
        if (len != c.len || std::fabs(v - c.value) > 1e-5f) std::fprintf(stderr, "number: '%s' has %zu characters, value %g\n", c.text, len, v);
        CHECK(len == c.len && std::fabs(v - c.value) <= 1e-5f);
    }
    float v = 0;
    CHECK(scan_css_number("1e999", v) == 5 && std::isfinite(v) && scan_css_number("-1e999px", v) == 6 && std::isfinite(v));

    const struct { const char* value; float px; } lengths[] = {
        {"1e3px", 1000}, {"1e1em", 160}, {"1em", 16}, {"5e-1px", 0.5f}, {"calc(1e2px + 1em)", 116}, {"1E2Px", 100}, {"inf", 7}, {"nan", 7}, {"infpx", 7},
        {"0x10px", 7}, {"1e3", 7}};
    for (const auto& c : lengths) {
        Styled p(std::string("#x { width: 7px; width: ") + c.value + " }", "<div id=x></div>");
        const float w = p["x"].width.resolve(100, 16, 16, 1280, 800);
        if (std::fabs(w - c.px) > 0.001f) std::fprintf(stderr, "width: %s is %g\n", c.value, w);
        CHECK(std::fabs(w - c.px) <= 0.001f);
    }
    for (const char* huge : {"1e38px", "1e999px", "calc(1e38px * 10)", "calc(1e38px + 1e38px + 1e38px + 1e38px)", "1e38%", "1e38em", "1e38vw",
                             "calc(1e38% + 1px)", "calc(1% + 1e38px)", "calc(1e38% * 1e38 + 1e38px)", "min(1e38%, 1e38px)", "max(1%, 1e38px)", "calc(min(1e38%, 1e38px) * 1e38)",
                             "calc(1px + max(1%, calc(1e38% + min(50%, 1e38px)) * 1e38))"}) {
        Styled p(std::string("#x { width: ") + huge + "; margin-left: -" + (huge[0] == 'c' ? "1px" : huge) + " }", "<div id=x></div>");
        const float w = p["x"].width.resolve(100, 16, 16, 1280, 800);
        if (!(w > 1e7f && w < 4e7f)) std::fprintf(stderr, "width: %s is %g\n", huge, w);
        CHECK(w > 1e7f && w < 4e7f && std::isfinite(p["x"].margin.left.value));
    }
    for (const char* zero : {"calc((1e38% * 1e38) * 0)", "calc(min(1e38%, 1e38px) * 1e38 * 0)", "calc(1e38px * 1e38 * 0)", "calc(min(0%, 1px) * 1e38 * 1e38)"}) {
        Styled p(std::string("#x { width: ") + zero + " }", "<div id=x></div>");
        CHECK(p["x"].width.resolve(1000, 16, 16, 1280, 800) == 0.0f);
    }
    const struct { const char* value; int z; } orders[] = {
        {"calc(1e38)", std::numeric_limits<int>::max()}, {"calc(-1e38)", std::numeric_limits<int>::min()}, {"calc(1e38 * 1e38 * 0)", 0}, {"calc(2 * 3)", 6},
        {"99999999999999999999", std::numeric_limits<int>::max()}, {"-99999999999", std::numeric_limits<int>::min()}};
    for (const auto& c : orders) CHECK(Styled(std::string("#x { z-index: ") + c.value + " }", "<div id=x></div>")["x"].z_index == c.z);
    Styled p("#x { transform: rotate(1e2deg); line-height: 2e1px; opacity: 5e-1 }", "<div id=x></div>");
    CHECK(p["x"].line_height_px == 20.0f && p["x"].opacity == 0.5f && !p["x"].transforms.empty());
}

void test_selector_validity() {
    const char* valid[] = {
        "a", "*", "*|a", "*|*", "|a", "ä", "-a", "--a", ".-a", "#\\31 a", ".a\\,b", "a>b", "a + b", "a~b", "[a]", "[ a = b ]", "[a='1' i]",
        "[a=b s]", "[*|a]", "[a|=b]", "[a=\"]\"]", ":is()", ":is(:nosuch)", ":where(:nosuch, .a)", ":not(.a", ":valid", ":invalid", ":fullscreen", ":autofill",
        ":host-context(.a)", ":state(x)", ":-webkit-any(a, b)", ":-webkit-any-link", ":dir(foo)", "::-webkit-scrollbar", "::-webkit-scrollbar-button:single-button:vertical:decrement", "::-webkit-foo:hover", "::part(x)", "::cue",
        "::marker", "a::before", "a:first-line", ":before", "::before:hover", ":has(> a, + b)", ":has([a=')'], [a=','])", ":nth-child(2n of a, b)", "::slotted(.a)::before",
        ":host(.a) b", ":lang(\"en\")"};
    const char* invalid[] = {
        "", ",", "a,", ",a", "a,,b", "a:nosuch", "a, b:nosuch", "a::nosuch", "::-moz-foo", ":-ms-input-placeholder", ":-moz-focusring", ":", "::", "a:", ".", "#", "a.", "a#",
        ".1a", "#1a", ".-", ".-1", "1", "a >", "> a", "a > > b", "a !", "a*", "a||b", "[", "[]", "[=a]", "[a=]", "[a=1]", "[a!=b]", "[a b]", "svg|a", "[a=b x]", "[a=b i x]", ":not()",
        ":not(:nosuch)", ":not(a, :nosuch)", ":not", ":has()", ":has(:nosuch)", ":has(a,,b)", ":has(>)", ":hover()", ":nth-child(foo)", ":nth-child(2 of :nosuch)", ":nth-child()",
        ":lang()", ":dir()", ":host()", ":host(a b)", ":slotted(a)", "::slotted(a b)", ":marker", ":selection", "::hover", "a::before b", "a::before > b", "::before.a",
        ":not(::before)", ":contains(a)"};
    for (const char* s : valid) {
        const bool ok = !parse_selector_list(s).empty();
        if (!ok) std::fprintf(stderr, "selector '%s' is valid\n", s);
        CHECK(ok);
    }
    for (const char* s : invalid) {
        const bool ok = parse_selector_list(s).empty();
        if (!ok) std::fprintf(stderr, "selector '%s' is invalid\n", s);
        CHECK(ok);
    }

    // An invalid selector drops the whole rule, except within :is() and :where()
    Styled p(".a:nosuch, .b { color: red } .c::nosuch, .d { color: red } .e:valid, .f, .f::-webkit-x { color: red }"
             ":is(.g:nosuch, .h) { color: red } .i { .x:nosuch, & { color: red } } @scope (.j:nosuch, .j) { .j { color: red } }"
             "@supports selector(:nosuch) { .k { color: red } } @supports selector(:valid) { .l { color: red } } i:not(:valid) { color: red }"
             ":is(.m) { color: red } @supports not selector(.m, ) { .n { color: red } }",
             "<p id=b class=b></p><p id=d class=d></p><p id=f class=f></p><p id=h class=h></p><p id=i class=i></p><p id=j class=j></p>"
             "<p id=k class=k></p><p id=l class=l></p><i id=n></i><p id=m class=m></p><p id=o class=n></p>");
    for (const char* id : {"f", "h", "l", "n", "m", "o"}) CHECK(p.red(id));
    for (const char* id : {"b", "d", "i", "j", "k"}) CHECK(!p.red(id));

    // Namespaces: `*|` is any, one that is not declared makes the whole list invalid
    auto doc = parse_html("<!DOCTYPE html><p a=1></p>");
    CHECK(query_selector(doc->root.get(), "*|p[*|a]") != nullptr);
    CHECK(query_selector(doc->root.get(), "x|p") == nullptr && query_selector(doc->root.get(), "p[x|a]") == nullptr);
    CHECK(query_selector(doc->root.get(), "x|q, p") == nullptr);
    CHECK(query_selector(doc->root.get(), "p:not([a='1'") == nullptr && query_selector(doc->root.get(), "p:not([a='2'") != nullptr);
}

// The query functions throw for what the parser rejects; libraries then use their own engine
void test_selector_errors() {
    // The invalid nested use must not stay in the cache for the valid one
    CHECK(parse_selector_list(":not(q::after)").empty() && parse_selector_list("q::after").size() == 1);
    CHECK(parse_selector_list("q::before").size() == 1 && parse_selector_list(":not(q::before)").empty());

    Browser b(400, 300, true);
    b.load_html("<!doctype html><table id=t><tr id=r1 style='display:none'><td>a</td></tr><tr id=r2><td>b</td></tr></table><ul><li id=l1><li id=l2></ul>",
                Url::parse("http://127.0.0.1:1/"));
    b.update();
    auto run = [&](const std::string& code) {
        std::string out, err;
        if (!b.js_engine().eval(code, &out, &err)) out = "error: " + err;
        return out;
    };
    const std::string got = run(R"js((() => {
        const frag = document.createDocumentFragment(), host = document.createElement('div'), li = document.getElementById('l1');
        frag.appendChild(document.createElement('p'));
        const shadow = host.attachShadow({mode: 'open'});
        const other = document.implementation.createHTMLDocument('x');
        const calls = [];
        for (const o of [document, li, frag, shadow, other]) calls.push(s => o.querySelector(s), s => o.querySelectorAll(s));
        calls.push(s => li.matches(s), s => li.closest(s), s => li.webkitMatchesSelector(s));
        const bad = [];
        calls.forEach((f, i) => {
            for (const s of ['tr:visible', 'li:first', 'a:contains(x)', '', '  ', '> a', 'a,', '[a=1]', '#1a', 'a:not(:nosuch)', '::nosuch', undefined + ':x', {toString: () => ':y'}]) {
                let e = null;
                try { f(s); } catch (x) { e = x; }
                if (!(e instanceof DOMException) || e.name !== 'SyntaxError' || e.code !== 12) bad.push(i + ' ' + s);
            }
            for (const s of ['li', ' #l1 ', ':is(:nosuch)', ':where(:nosuch, li)', 'li:valid', '::before', 'li/* x */', '[title="a/*b*/c"]', null, undefined, {toString: () => '.a'}]) {
                try { f(s); } catch (x) { bad.push(i + ' ' + s + ' ' + x); }
            }
        });
        return bad.join('; ') + '|' + li.matches('li/* x */#l1') + li.closest(':is(:nosuch, ul)').tagName +
            ['a/*b*/c', 'ac'].map(t => { li.title = t; return document.querySelectorAll('[title="a/*b*/c"], .\\/\\*x').length; });
    })())js");
    if (got != "|trueUL1,0") std::fprintf(stderr, "selector errors: %s\n", got.c_str());
    CHECK(got == "|trueUL1,0");
    // As jQuery does it: native query first, its own engine for what throws
    CHECK(run(R"js((() => {
        const find = sel => {
            try { return [...document.querySelectorAll(sel)]; } catch (e) {}
            const m = /^(\w+):(visible|first)$/.exec(sel), all = [...document.getElementsByTagName(m[1])];
            return m[2] === 'first' ? all.slice(0, 1) : all.filter(n => getComputedStyle(n).display !== 'none');
        };
        return ['tr:visible', 'li:first', 'li'].map(s => find(s).map(n => n.id)).join(';');
    })())js") == "r2;l1;l1,l2");
}

// Markers of all list items in the order of their boxes
std::string markers(const std::string& page) {
    Browser b(800, 600, true);
    b.load_html("<!doctype html>" + page, Url::parse("http://127.0.0.1:1/"));
    b.update();
    std::string out;
    walk_nodes(b.document()->root.get(), false, [&](const Node* n) {
        const LayoutBox* box = n->is_element() && b.layout_root() ? b.layout_root()->find_box(n) : nullptr;
        if (box && box->style->display == Display::ListItem && !box->inline_runs.empty() && box->inline_runs[0].rect.x < box->border_box.x)
            out += box->inline_runs[0].text + "|";
    });
    return out;
}

void test_list_styles() {
    const struct { int value; ListStyle style; const char* text; } counters[] = {
        {0, ListStyle::Decimal, "0"}, {-3, ListStyle::DecimalLeadingZero, "-03"}, {7, ListStyle::DecimalLeadingZero, "07"},
        {10, ListStyle::DecimalLeadingZero, "10"}, {1, ListStyle::LowerAlpha, "a"}, {26, ListStyle::LowerAlpha, "z"}, {27, ListStyle::UpperAlpha, "AA"},
        {702, ListStyle::LowerAlpha, "zz"}, {703, ListStyle::LowerAlpha, "aaa"}, {0, ListStyle::LowerAlpha, "0"}, {17, ListStyle::LowerGreek, "ρ"},
        {18, ListStyle::LowerGreek, "σ"}, {24, ListStyle::LowerGreek, "ω"}, {25, ListStyle::LowerGreek, "αα"}, {1994, ListStyle::UpperRoman, "MCMXCIV"},
        {4000, ListStyle::LowerRoman, "4000"}, {5, ListStyle::Disc, "•"}, {5, ListStyle::None, ""},
        {std::numeric_limits<int>::min(), ListStyle::DecimalLeadingZero, "-2147483648"}};
    for (const auto& c : counters) CHECK(format_counter(c.value, c.style) == c.text);

    const struct { const char* page; const char* expect; } pages[] = {
        {"<ol><li>x<li>x</ol><ul><li>x</ul>", "1. |2. |•|"},
        {"<ol start=9><li>x<li>x<li value=3>x<li>x</ol>", "9. |10. |3. |4. |"},
        {"<ol reversed><li>x<li>x<li>x</ol>", "3. |2. |1. |"},
        {"<ol><li>x<li style='display:none'>x<li style='display:block'>x<li style='list-style:none'>x<li>x</ol>", "1. |3. |"},
        {"<ol><li>x<ol><li>x<li>x</ol><li>x</ol>", "1. |1. |2. |2. |"},
        {"<ul><li>x<ul><li>x<ul><li>x</ul></ul></ul>", "•|◦|▪|"},
        {"<ol type=a><li>x<li type=I>x</ol><ol type=A><li>x</ol><ol type=i><li>x<li>x</ol>", "a. |II. |A. |i. |ii. |"},
        {"<ol style='list-style-type:lower-greek'><li>x</ol><ol style='list-style:inside upper-roman url(none.png)'><li>x</ol>", "α. |"},
        {"<ul style='list-style:none'><li>x</ul><ul style='list-style:none url(x.png)'><li>x</ul><ul style='list-style:none disc'><li>x</ul>", "•|"},
        {"<ul style='list-style-type:decimal'><li>x<li style='list-style-type:initial'>x<li style='list-style-type:nonesuch'>x</ul>", "1. |•|3. |"},
        {"<style>li::before{content:counter(n,upper-roman)}li{counter-increment:n 4;list-style:none}</style><ol><li></ol>", ""}};
    for (const auto& c : pages) {
        const std::string got = markers(c.page);
        if (got != c.expect) std::fprintf(stderr, "list: %s\n  '%s' instead of '%s'\n", c.page, got.c_str(), c.expect);
        CHECK(got == c.expect);
    }

    // An inserted item renumbers the following ones, a new type changes all
    Browser b(800, 600, true);
    b.load_html("<!doctype html><ol id=l><li>x<li id=i>x</ol>", Url::parse("http://127.0.0.1:1/"));
    b.update();
    auto marker = [&] {
        b.update();
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id("i"));
        return box && !box->inline_runs.empty() ? box->inline_runs[0].text : std::string();
    };
    CHECK(marker() == "2. ");
    b.js_engine().eval("l.insertBefore(document.createElement('li'), l.firstChild)");
    CHECK(marker() == "3. ");
    b.js_engine().eval("l.style.listStyleType = 'lower-roman'");
    CHECK(marker() == "iii. ");
    b.js_engine().eval("l.start = 5; l.setAttribute('start', 5)");
    CHECK(marker() == "vii. ");
}

// Strings, pictures, ::marker rules and the places of markers
void test_list_markers() {
    const std::string svg = "url(\"data:image/svg+xml,%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 width=%2212%22 height=%2210%22%3E%3Crect width=%2212%22 height=%2210%22/%3E%3C/svg%3E\")";
    const struct { const char* page; const char* expect; } pages[] = {
        {"<ul style='list-style-type:\"- \"'><li>x<li>x</ul>", "- |- |"},
        {"<ul style='list-style:\"\\2192\" outside'><li>x</ul>", "→|"},
        {"<ol style='list-style-type:\"\"'><li>x</ol>", ""},
        {"<style>li::marker{content:'* '}</style><ul><li>x</ul>", "* |"},
        {"<style>li::marker{content:counter(list-item) ') '}</style><ol><li>x<li value=7>x<li>x</ol>", "1) |7) |8) |"},
        {"<style>li::marker{content:counter(list-item,upper-roman) '/'}</style><ol start=4><li>x</ol>", "IV/|"},
        {"<style>li::marker{content:'+'}</style><ul style='list-style:none'><li>x</ul>", "+|"},
        {"<style>li::marker{content:none}</style><ol><li>x</ol>", ""},
    };
    for (const auto& c : pages) {
        const std::string got = markers(c.page);
        if (got != c.expect) std::fprintf(stderr, "marker: %s\n  '%s' instead of '%s'\n", c.page, got.c_str(), c.expect);
        CHECK(got == c.expect);
    }

    Browser b(800, 600, true);
    b.load_html("<!doctype html><style>body{font:16px/20px Arial}ul{margin:0}#c li::marker{color:red;font-weight:700}#c li{color:blue}#q::before{content:counter(list-item)}</style>"
                "<ul style='list-style-type:\"- \"'><li id=s>x</ul><ul style='list-style:\"- \" inside'><li id=si>x</ul><span id=w style='white-space:pre'>- </span>"
                "<ul style='list-style-image:" + svg + "'><li id=p>x</ul><ul style='list-style:inside " + svg + "'><li id=pi>x</ul>"
                "<ul style='list-style:inside'><li id=d>x</ul><div id=c><ul><li id=m>x</ul></div>"
                "<ul style='list-style:none'><li id=n>x<li id=q>x</ul>", Url::parse("https://builtin.test/"));
    b.update();
    const auto answer = [](Browser& page, const std::string& js) {
        std::string out, err;
        CHECK(page.js_engine().eval(js, &out, &err));
        return out;
    };
    // Where the text begins in its item
    const auto at = [&](const std::string& id) {
        return std::strtof(answer(b, "(e=>{const r=document.createRange();r.selectNodeContents(e);r.setStart(e.firstChild,0);"
                                     "return String(r.getClientRects()[0].left-e.getBoundingClientRect().left)})(document.getElementById('" + id + "'))").c_str(), nullptr);
    };
    const auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id)); };
    const float w = std::strtof(answer(b, "String(document.getElementById('w').getBoundingClientRect().width)").c_str(), nullptr);
    CHECK(w > 5.0f && at("s") == 0.0f && std::fabs(at("si") - w) < 0.1f);
    CHECK(at("p") == 0.0f && std::fabs(at("pi") - 19.0f) < 0.1f);
    CHECK(std::fabs(at("d") - 22.0f) <= 1.0f);
    const LayoutBox* p = box("p");
    CHECK(p && p->children.size() == 1 && std::fabs(p->content_box.x - p->children[0]->border_box.x - 19.0f) < 0.1f);
    CHECK(p && p->border_box.h == 20.0f);
    const LayoutBox* m = box("m");
    CHECK(m && m->inline_runs.size() == 2 && m->inline_runs[0].color.r == 255 && m->inline_runs[0].color.b == 0 && m->inline_runs[0].font_weight == 700);
    CHECK(m && m->inline_runs.size() == 2 && m->inline_runs[1].color.b == 255 && m->inline_runs[1].font_weight == 400);
    CHECK(answer(b, "getComputedStyle(document.getElementById('s')).listStyleType") == "\"- \"");
    CHECK(answer(b, "getComputedStyle(document.getElementById('s')).listStyleImage") == "none");
    CHECK(answer(b, "getComputedStyle(document.getElementById('p')).listStyleImage.slice(0, 20)") == "url(\"data:image/svg+");
    CHECK(box("q") && box("q")->inline_runs.size() == 2 && box("q")->inline_runs[0].text == "2");
    // A marker rule that comes later is shown
    answer(b, "document.getElementById('n').insertAdjacentHTML('beforebegin','<style>#n::marker{content:\"!\"}</style>')");
    b.update();
    CHECK(box("n") && box("n")->inline_runs.size() == 2 && box("n")->inline_runs[0].text == "!");
}

// Chromium's answers; far contents of content-visibility: auto are laid out when a script asks for them or the window comes near
void test_skipped_contents() {
    Browser b(1265, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.b{height:30px;width:50px}</style>
<div id=a style="contain:size"><div class=b></div></div><div id=b style="contain:size;contain-intrinsic-size:70px 40px;float:left"><div class=b></div></div>
<div id=c style="contain:inline-size;float:left"><div class=b></div></div><br style="clear:both">
<div id=d style="contain:size;contain-intrinsic-size:auto 200px auto 25px;display:inline-block;border:2px solid;padding:3px"><div class=b></div></div>
<div id=e style="content-visibility:hidden">text<div id=e1 class=b></div></div><div id=f style="content-visibility:hidden;contain-intrinsic-height:33px;contain-intrinsic-width:44px;display:flex"><i id=f1>x</i></div>
<span id=g style="content-visibility:hidden">inline</span><div id=h style="display:grid;contain:size;contain-intrinsic-size:10px 15px"><div class=b></div></div>
<div id=n style="content-visibility:auto;contain-intrinsic-size:auto 500px"><div class=b></div></div>
<div style="height:5000px"></div>
<div id=k style="content-visibility:auto;contain-intrinsic-size:auto 500px"><div id=k1 class=b></div></div><div id=l style="content-visibility:auto;contain-intrinsic-size:100px"><div class=b></div></div>
<div id=m style="content-visibility:auto"><div class=b></div></div><div id=o style="contain-intrinsic-size:none"></div>)_", Url::parse("https://builtin.test/"));
    b.update();
    const auto answer = [&](const std::string& js) {
        std::string out, err;
        CHECK(b.js_engine().eval(js, &out, &err));
        return out;
    };
    const auto rect = [&](const std::string& id) {
        return answer("(r=>[r.x,r.y,r.width,r.height].map(v=>v.toFixed(0)).join())(document.getElementById('" + id + "').getBoundingClientRect())");
    };
    const auto size = [&](const std::string& id) { const std::string r = rect(id); return r.substr(r.rfind(',', r.rfind(',') - 1) + 1); };
    const std::pair<const char*, const char*> sizes[] = {{"a", "1265,0"}, {"b", "70,40"}, {"c", "0,30"}, {"d", "210,35"}, {"e", "1265,0"}, {"f", "1265,33"}, {"h", "1265,15"}, {"n", "1265,30"}, {"k", "1265,500"}, {"l", "1265,100"}, {"m", "1265,0"}};
    for (const auto& [id, expect] : sizes) {
        const std::string got = size(id);
        if (got != expect) std::fprintf(stderr, "contained %s: %s instead of %s\n", id, got.c_str(), expect);
        CHECK(got == expect);
    }
    const LayoutBox* k = b.layout_root()->find_box(b.document()->get_element_by_id("k"));
    CHECK(k && k->children.empty());
    CHECK(size("k1") == "50,30" && size("k") == "1265,500");
    const std::pair<const char*, const char*> styles[] = {{"b", "70px 40px | 70px | 40px | visible"},
        {"d", "auto 200px auto 25px | auto 200px | auto 25px | visible"},
        {"f", "44px 33px | 44px | 33px | hidden"},
        {"n", "auto 500px | auto 500px | auto 500px | auto"},
        {"k", "auto 500px | auto 500px | auto 500px | auto"},
        {"l", "auto 100px | auto 100px | auto 100px | auto"},
        {"o", "none | none | none | visible"}};
    for (const auto& [id, expect] : styles) {
        const std::string got = answer("(c=>['containIntrinsicSize','containIntrinsicWidth','containIntrinsicHeight','contentVisibility'].map(p=>c[p]).join(' | '))(getComputedStyle(document.getElementById('" + std::string(id) + "')))");
        if (got != expect) std::fprintf(stderr, "contained %s: %s instead of %s\n", id, got.c_str(), expect);
        CHECK(got == expect);
    }
    answer("scrollTo(0, 4000)");
    b.update();
    CHECK(size("k") == "1265,30" && size("l") == "1265,30" && size("m") == "1265,30");
}

// CSS Lists 3 and Generated Content 3: the texts that Chromium shows
void test_counter_scopes_and_quotes() {
    const auto texts = [](const std::string& page, const char* of, bool after = false) {
        Browser b(800, 600, true);
        b.load_html("<!doctype html>" + page, Url::parse("https://builtin.test/"));
        b.update();
        std::string out;
        walk_nodes(b.document()->root.get(), false, [&](const Node* n) {
            if (!n->is_element() || n->tag != of) return;
            const LayoutBox* box = b.layout_root() ? b.layout_root()->find_box(n) : nullptr;
            const auto& st = box ? (after ? box->style->after_style : box->style->before_style) : nullptr;
            out += (out.empty() ? "" : "|") + (st ? st->content : std::string("-"));
        });
        return out;
    };
    const std::string nested = "<ol><li>x<li>y<ol><li>x<li>y<ol><li>z</ol></ol><li>z</ol>";
    const struct { std::string page; const char* tag; const char* expect; } cases[] = {
        {"<style>ol{counter-reset:n}li::before{counter-increment:n;content:counters(n,'.')}</style>" + nested, "li", "1|2|2.1|2.2|2.2.1|3"},
        {"<style>li::before{counter-increment:n;content:counter(n)}</style><ol><li>x<li>y<li>z</ol>", "li", "1|1|1"},
        {"<style>p{counter-increment:n}p::before{content:counter(n)}</style><div><p>x<p>y</div><div><p>x<p>y</div>", "p", "1|2|1|2"},
        {"<style>p{counter-increment:n}.s{counter-set:n 7}p::before{content:counter(n)}</style><p>x<p>y<p class=s>s<p>t", "p", "1|2|7|8"},
        {"<style>ol{counter-reset:n}li{counter-increment:n}li::before{content:counters(n,'-',upper-roman)}</style><ol><li>x<li>y<ol><li>x<li>y</ol></li><li>z</ol>", "li", "I|II|II-I|II-II|III"},
        {"<style>p{counter-reset:n}b{counter-increment:n}b::before{content:counters(n,'.')}</style><p><b>x</b><b>y</b><p><b>x</b>", "b", "1|2|1"},
        {"<style>p::before{content:counter(zz) counters(zz,'.')}</style><p>x", "p", "00"},
        {"<style>q{quotes:'<' '>' '[' ']'}</style><q>a <q>b <q>c</q></q></q><q>d</q>", "q", "<|[|[|<"},
        {"<q style='quotes:none'>a <q>b</q></q>", "q", ""},
        {"<q>a <q>b</q></q><q lang=de>a <q>b</q></q><q lang=fr-CA>a <q>b</q></q><q lang=pt-PT>a</q><q lang=zh-Hant-TW>a</q><q lang=frx>a</q>", "q", "“|‘|„|‚|«|”|«|「|“"},
    };
    for (const auto& c : cases) {
        const std::string got = texts(c.page, c.tag);
        if (got != c.expect) std::fprintf(stderr, "counters: %s\n  '%s' instead of '%s'\n", c.page.c_str(), got.c_str(), c.expect);
        CHECK(got == c.expect);
    }
    CHECK(texts("<div lang=de><q>a <q>b</q></q></div>", "q", true) == "“|‘");

    Browser b(800, 600, true);
    b.load_html("<!doctype html><style>ol{list-style:none}li::before{content:counters(list-item,'.') ' '}</style><ol><li id=a>x<li>y<ol><li>x<li id=c>y</ol></li></ol>"
                "<p><q>a <q id=q>b</q></q>", Url::parse("https://builtin.test/"));
    b.update();
    const auto first = [&](const char* id) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(id));
        return box && !box->inline_runs.empty() ? box->inline_runs[0].text : std::string();
    };
    CHECK(first("a").rfind("1", 0) == 0 && first("c").rfind("2.2", 0) == 0);
    // A new style of the inner one alone leaves its level as it is
    b.js_engine().eval("document.getElementById('q').style.color = 'red'");
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("getComputedStyle(document.getElementById('q'), '::before').content", &out, &err));
    CHECK(out == "open-quote");
    const auto shown = [](const Browser& of, const char* id) {
        const LayoutBox* box = of.layout_root()->find_box(of.document()->get_element_by_id(id));
        return box && box->style->before_style ? box->style->before_style->content : std::string();
    };
    CHECK(shown(b, "q") == "‘");
    // Neither does one of an element with counters, and its boxes stay
    Browser k(800, 600, true);
    k.load_html("<!doctype html><style>p{counter-increment:n}b::before{content:url(a.png) counter(n)}</style><p>x<p>y <b id=e>z</b>", Url::parse("https://builtin.test/"));
    k.update();
    const LayoutBox* const was = k.layout_root();
    for (const char* change : {"e.style.setProperty('--other', 1)", "e.title = 'x'"}) {
        k.js_engine().eval(change);
        k.update();
        CHECK(k.layout_root() == was);
    }
    CHECK(shown(k, "e") == "2");
    k.js_engine().eval("document.querySelector('p').style.counterSet = 'n 6'");
    CHECK(k.js_engine().eval("getComputedStyle(e, '::before').content", &out, &err));
    CHECK(out == "url(\"https://builtin.test/a.png\") counter(n)");
    k.update();
    CHECK(shown(k, "e") == "7");
    // A title is laid out only if a rule asks for it
    k.js_engine().eval("document.querySelector('style').append('b[title=wide]{padding-left:9px}i::before{content:attr(title)}'); e.insertAdjacentHTML('afterend', '<i id=i>x</i>')");
    k.update();
    const auto width = [&](const char* id) { return k.layout_root()->find_box(k.document()->get_element_by_id(id))->border_box.w; };
    const float plain = width("e");
    k.js_engine().eval("e.title = 'wide'; i.title = 'new'");
    k.update();
    CHECK(width("e") == plain + 9.0f && shown(k, "i") == "new");
    CHECK(b.js_engine().eval("(s=>{s.quotes='\"a\" \"b\"';s.counterSet='n 3';const c=getComputedStyle(document.body);return c.quotes+c.counterSet})(document.body.style)", &out, &err));
    CHECK(out == "\"a\" \"b\"n 3");
}

// Scripted scrolling ends where a box meets the port; the positions are those of Chromium
void test_scroll_snap() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}.r{width:300px;height:100px;overflow:auto;scrollbar-width:none;position:relative;white-space:nowrap;font-size:0;margin:5px}.r>b{display:inline-block;width:200px;height:80px;background:#ccc;margin-right:10px;vertical-align:top}.v>i{display:block;height:70px;background:#aaa;margin-bottom:10px}</style>
<div id=a class=r style="scroll-snap-type:x mandatory"><b></b><b></b><b></b><b></b></div><div id=b class=r style="scroll-snap-type:x mandatory"><b></b><b></b><b></b><b></b></div>
<div id=c class=r style="scroll-snap-type:x proximity;scroll-padding-left:20px"><b></b><b></b><b></b><b></b></div><div id=d class=r style="scroll-snap-type:x mandatory"><b></b><b></b><b></b><b></b></div>
<div id=e class="r v" style="scroll-snap-type:y mandatory"><i></i><i></i><i></i><i></i><i></i></div><div id=f class=r style="scroll-snap-type:inline mandatory"><b style="width:900px"></b><b></b><b></b></div>
<div id=g class=r style="scroll-snap-type:both mandatory"><div style="overflow:hidden;display:inline-block;width:500px;height:50px"><b style="scroll-snap-align:start;margin-left:33px"></b></div><b></b><b></b></div>
<div id=h class=r style="scroll-snap-type:x mandatory;direction:rtl"><b></b><b></b><b></b><b></b></div>
<style>#a b,#c b,#f b,#g>b,#h b{scroll-snap-align:start}#b b{scroll-snap-align:center}#d b{scroll-snap-align:end;scroll-margin:0 15px}#e i{scroll-snap-align:start none}#c b{scroll-margin-left:5px}</style>
<div style="height:3000px"></div>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_((()=>{const o=[];for(const [i,l] of Object.entries({a:[30,104,106,200,9999,0],b:[10,80,150,300,9999],c:[20,90,150,160,180,330],d:[0,60,150,400],f:[100,500,650,700,900],g:[10,40,300,500],h:[-30,-110,-250,-9999]})){const e=document.getElementById(i),r=[e.scrollLeft];for(const x of l){e.scrollLeft=x;r.push(e.scrollLeft)}o.push(i+' '+r.map(v=>Math.round(v)).join())}
const e=document.getElementById('e'),r=[];for(const y of [30,41,100,130,9999]){e.scrollTop=y;r.push(e.scrollTop)}o.push('e '+r.join());
e.scrollTop=0;e.scrollBy(0,60);o.push('by '+e.scrollTop);
const s=document.body.style;for(const v of ['x mandatory','both proximity','x mandatory','none','y']){s.scrollSnapType=v;o.push(getComputedStyle(document.body).scrollSnapType)}
for(const v of ['contain','contain auto','none contain']){s.overscrollBehavior=v;const c=getComputedStyle(document.body);o.push([c.overscrollBehavior,c.overscrollBehaviorX,c.overscrollBehaviorY].join('|'))}
s.scrollSnapAlign='start';o.push(getComputedStyle(document.body).scrollSnapAlign);s.scrollSnapAlign='start end';o.push(getComputedStyle(document.body).scrollSnapAlign);s.scrollSnapStop='always';o.push(getComputedStyle(document.body).scrollSnapStop);return o.join('\n')})())_", &out, &err));
    CHECK(out == R"_(a 0,0,0,210,210,540,0
b 0,0,0,160,370,540
c 0,0,0,185,185,185,395
d 0,0,0,125,335
f 0,100,500,600,600,910
g 500,500,500,500,500
h -10,-10,-10,-220,-540
e 0,80,80,160,300
by 80
x mandatory
both
x mandatory
none
y
contain|contain|contain
contain auto|contain|auto
none contain|none|contain
start
start end
always)_");
    if (out.rfind("a 0,0,0,210,210,540,0\nb 0,0,0,160,370,540", 0) != 0) std::fprintf(stderr, "snap: %s %s\n", out.c_str(), err.c_str());
}

void test_hyphens() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}p{width:100px;margin:0;border:1px solid}</style>
        <p>Inter&shy;natio&shy;nali&shy;zation is</p><p style="hyphens:none">Inter&shy;natio&shy;nali&shy;zation is</p><p style="hyphens:auto">Inter&shy;natio&shy;nali&shy;zation is</p>
        <p style="width:min-content">Inter&shy;natio</p><p style="width:min-content;hyphens:none">Inter&shy;natio</p><p style="hyphenate-character:'='">Inter&shy;natio&shy;nalization</p>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('p')].map(p=>p.offsetHeight).join()+' '+getComputedStyle(document.querySelectorAll('p')[1]).hyphens", &out, &err));
    CHECK(out == "42,42,42,42,22,42 none");
    const auto& last = b.layout_root()->find_box(b.document()->body())->children.back()->inline_runs;
    CHECK(!last.empty() && last[0].text.ends_with("="));
}

void test_scrollbar_and_background_values() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><body style="color:#123"><p style="scrollbar-color:red blue;scrollbar-gutter:both-edges stable"><i></i></p><p style="scrollbar-color:red;scrollbar-gutter:both-edges"></p>
        <p style="background-blend-mode:multiply;background:red local;scrollbar-color:currentcolor #fff"></p><p style="background:linear-gradient(red,blue) fixed,linear-gradient(red,blue);background-blend-mode:multiply,foo"></p>)_", Url::parse("https://builtin.test/"));
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('p,i')].map(e=>{const s=getComputedStyle(e);return [s.scrollbarColor,s.scrollbarGutter,s.backgroundBlendMode,s.backgroundAttachment].join('/')}).join('\n'))_", &out, &err));
    CHECK(out == "rgb(255, 0, 0) rgb(0, 0, 255)/stable both-edges/normal/scroll\nrgb(255, 0, 0) rgb(0, 0, 255)/auto/normal/scroll\nauto/auto/normal/scroll\n"
                 "rgb(17, 34, 51) rgb(255, 255, 255)/auto/multiply/local\nauto/auto/normal/fixed, scroll");
    if (!err.empty() || out.find("fixed, scroll") == std::string::npos) std::fprintf(stderr, "values: %s %s\n", out.c_str(), err.c_str());
}

// The grip in the corner changes the inline style, only along the axes of `resize`
void test_resize() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0}div,textarea{display:block;box-sizing:content-box;margin:0;width:150px;height:60px;padding:5px;border:0}</style>
        <textarea id=a></textarea><div id=b style="resize:vertical;overflow:auto"></div><div id=c style="resize:both"></div><div id=d style="resize:both;overflow:hidden;box-sizing:border-box;max-width:170px"></div><textarea id=e dir=rtl></textarea>)_", Url::parse("https://builtin.test/"));
    b.update();
    const auto pull = [&](const char* id, int dx, int dy, bool left = false) {
        const Rect r = b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box;
        InputEvent ev{};
        ev.type = EventType::MouseDown;
        ev.x = left ? static_cast<int>(r.x) + 4 : static_cast<int>(r.x + r.w) - 4;
        ev.y = static_cast<int>(r.y + r.h + b.chrome_height()) - 4;
        ev.buttons_mask = 1;
        b.handle_event(ev);
        ev.type = EventType::MouseMove;
        ev.x += dx;
        ev.y += dy;
        b.handle_event(ev);
        ev.type = EventType::MouseUp;
        ev.buttons_mask = 0;
        b.handle_event(ev);
        ev.type = EventType::MouseMove;
        ev.x += 50;
        b.handle_event(ev);
        b.update();
    };
    pull("e", -30, 20, true); // its grip is at the left
    for (const char* id : {"d", "c", "b", "a"}) pull(id, 30, 20); // from below, so that the others stay in their places
    std::string out, err;
    CHECK(b.js_engine().eval("[...'abcde'].map(i=>{const e=document.getElementById(i);return getComputedStyle(e).resize+' '+e.style.width+' '+e.style.height+' '+e.offsetWidth+' '+e.offsetHeight}).join()", &out, &err));
    CHECK(out == "both 180px 80px 190 90,vertical  80px 160 90,both   160 70,both 180px 80px 170 80,both 180px 80px 190 90");
    if (!out.starts_with("both 180px")) std::fprintf(stderr, "resize: %s %s\n", out.c_str(), err.c_str());
}

// Distances from the upper edge of inline flex boxes and grids to their baseline, from Chromium
void test_flex_baselines() {
    static constexpr struct { const char* html; float y; } kCases[] = {
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:center"><i style=""></i>)", 26.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:center"><i style=""></i>text)", 26.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:center">text<i style=""></i>)", 25.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:baseline"><i style=""></i>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><i style=""></i><u style="align-self:baseline;font-size:30px">b</u>)", 20.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><i style=""></i><u style="align-self:last baseline">b</u>)", 35.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column"><i style=""></i>text)", 12.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column"><i style=""></i><u style="align-self:baseline">b</u>)", 12.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:row-reverse">text<i style=""></i>)", 12.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-wrap:wrap-reverse"><i style="margin-right:40px"></i>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-wrap:wrap"><i style="margin-right:50px"></i>text)", 12.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><i style="order:2"></i>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><i style="position:absolute"></i>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><input type=checkbox>text)", 37.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><b style="height:20px;overflow:hidden">c</b>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><b style="display:flex;padding:3px"><i style=""></i></b>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;"><b style="margin:7px;padding:3px;height:9px"></b>text)", 22.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;">)", 40.0f},
        {R"(<span style="display:inline-flex;padding:6px;border:1px solid">)", 14.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;overflow:hidden"><i style=""></i>)", 12.0f},
        {R"(<span style="display:inline-grid;height:40px;grid:auto/20px 40px"><i style=""></i>text)", 12.0f},
        {R"(<span style="display:inline-grid;height:40px;grid:20px 20px/20px 40px"><i style="grid-row:2"></i><u>text</u>)", 15.0f},
        {R"(<span style="display:inline-grid;height:40px;align-items:center"><i style=""></i>)", 26.0f},
        {R"(<span style="display:inline-grid;height:40px;grid:auto/20px 40px;align-items:baseline"><i style=""></i>text)", 15.0f},
        {R"(<span style="display:inline-grid;height:40px;grid:40px/20px 40px;align-items:end"><i style=""></i><u style="align-self:start">text</u>)", 40.0f},
        {R"(<span style="display:inline-grid;height:40px">)", 40.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;direction:rtl"><i style=""></i>text)", 12.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;direction:rtl;flex-direction:row-reverse"><i style=""></i>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column-reverse"><i style=""></i>text)", 23.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column-reverse">text<i style=""></i>)", 20.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column;flex-wrap:wrap"><i style="width:12px;height:30px"></i>text)", 30.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column;flex-wrap:wrap-reverse"><i style="width:12px;height:30px"></i>text)", 15.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column;justify-content:center"><i style=""></i>text)", 16.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;flex-direction:column;align-items:baseline"><i style=""></i>text)", 12.0f},
        {R"(<span style="display:inline-grid;grid:auto/20px 40px;direction:rtl"><i style=""></i>text)", 12.0f},
        {R"(<span style="display:inline-grid;grid:20px 30px/20px 40px"><i style="grid-row:2"></i>)", 32.0f},
        {R"(<span style="display:inline-grid;grid:20px 30px/20px 40px"><i style="grid-column:2"></i><u style="grid-column:1;grid-row:1">t</u>)", 15.0f},
        {R"(<span style="display:inline-grid;grid:20px 30px/20px 40px"><i style="grid-row:1/3"></i>text)", 12.0f},
        {R"(<span style="display:inline-grid;grid:20px 30px/20px 40px"><i style="order:1"></i>text)", 15.0f},
        {R"(<span style="display:inline-grid;grid:20px 30px/20px 40px"><i style="grid-column:2;grid-row:1"></i><u style="grid-row:2;align-self:baseline">t</u>)", 12.0f},
        {R"(<span style="display:inline-block"><b style="display:flex;height:40px"><i style=""></i>text</b>)", 12.0f},
        {R"(<span style="display:inline-block"><b style="display:flex;height:40px"><i style=""></i></b>)", 12.0f},
        {R"(<span style="display:inline-block"><b style="display:flex;height:30px"></b>)", 30.0f},
        {R"(<span style="display:inline-block">aa<b style="display:flex;height:40px"><i style=""></i></b>)", 32.0f},
        {R"(<span style="display:inline-block"><b style="display:grid;height:40px"><i style=""></i></b><u style="display:block;height:7px"></u>)", 12.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:center;"><svg width=12 height=12></svg>text)", 26.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:center;"><b style="display:flex"></b>text)", 20.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-direction:column"><i style=""></i>text</b>)", 12.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-direction:column">text<i style=""></i></b>)", 15.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-direction:column-reverse"><i style=""></i>text</b>)", 33.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-wrap:wrap"><i style="margin-right:50px"></i>text</b>)", 12.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-wrap:wrap">text<i style="margin-left:40px"></i><u>t</u></b>)", 15.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-wrap:wrap-reverse">text<i style="margin-left:40px"></i></b>)", 21.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-direction:row-reverse"><i style=""></i>text</b>)", 15.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;align-items:center"><i style=""></i><u style="align-self:baseline">t</u></b>)", 15.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:grid;grid:20px 30px/20px 40px"><i style=""></i>text<i style=""></i><u>t</u></b>)", 12.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:grid;grid:20px 30px/20px 40px"><i style=""></i>text</b>)", 12.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:grid;grid:20px 30px/20px 40px"><i style=""></i>text<i style=""></i><u style="align-self:baseline">t</u></b>)", 12.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:grid;grid:20px 30px/20px 40px"><u style="grid-row:1/3">t</u><i style=""></i><i style=""></i></b>)", 15.0f},
        {R"(<span style="display:inline-block;width:60px"><b style="height:50px;display:flex;flex-direction:column;flex-wrap:wrap"><i style="width:12px;height:40px"></i>text</b>)", 40.0f},
        // Positioned boxes are none of the items, and a box that scrolls has its baseline inside of it
        {R"(<span style="display:inline-flex;width:60px;height:40px;align-items:center;position:relative"><s style="position:absolute">a</s><u>text</u>)", 25.0f},
        {R"(<span class=p style="display:inline-flex;width:60px;height:40px;align-items:center;position:relative"><u>text</u>)", 25.0f},
        {R"(<span class=p style="display:inline-grid;width:60px;height:40px;align-items:center;position:relative"><u>text</u>)", 25.0f},
        {R"(<span class=p style="display:inline-flex;width:60px;position:relative"><u style="align-self:center;height:40px">a</u><u style="align-self:baseline;padding-top:9px">b</u>)", 24.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px"><u style="overflow:hidden;height:10px"><b style="display:block;padding-top:24px">a</b></u>)", 10.0f},
        {R"(<span style="display:inline-flex;width:60px;height:40px"><u><b style="display:block;overflow:auto;height:10px"><b style="display:block;padding-top:24px">a</b></b></u>)", 10.0f},
    };
    Browser b(1280, 744, true);
    std::string html = "<!doctype html><style>body{margin:0;font:16px/20px Arial}i{width:12px;height:12px}b,u{text-decoration:none;font-weight:400}section{height:80px;width:200px;float:left}img{width:1px;height:1px}.p::before{content:'';position:absolute;inset:0}</style>";
    for (const auto& c : kCases) html += std::string("<section>x<img>") + c.html + "</span></section>";
    b.load_html(html, Url::parse("https://builtin.test/"));
    b.update();
    const Node* section = b.document()->body()->first_element_child();
    for (const auto& c : kCases) {
        const Node* img = section->first_element_child();
        Rect line, box;
        CHECK(b.layout_root()->node_rect(img, line) && b.layout_root()->node_rect(img->next_element_sibling(), box));
        const float y = line.y + line.h - box.y;
        CHECK(std::fabs(y - c.y) < 0.6f);
        if (std::fabs(y - c.y) >= 0.6f) std::fprintf(stderr, "baseline: %.1f instead of %.1f: %s\n", y, c.y, c.html);
        section = section->next_element_sibling();
    }
}

void test_field_sizing() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}section{float:left;width:300px;height:100px}input,textarea{font:16px/20px Arial;field-sizing:content;padding:2px;border:1px solid;margin:0;box-sizing:content-box}</style>
        <section><input value="hello world"></section><section><input></section><section><input placeholder="place"></section><section><input placeholder="a long placeholder" value=x></section><section><input value="hello" style="width:100px"></section>
        <section><textarea>one
two three
four</textarea></section><section><textarea rows=5 cols=10></textarea></section><section><textarea style="width:60px">one two three four five</textarea></section>
        <section style="width:80px"><textarea style="max-width:100%;box-sizing:border-box">one two three four five</textarea></section>
        <section><textarea style="min-height:50px;max-height:60px">1
2
3
4
5</textarea></section><section><input value="hello" style="min-width:80px"></section>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    const char* sizes = "[...document.querySelectorAll('input,textarea')].map(e=>e.offsetWidth+' '+e.offsetHeight).join()";
    CHECK(b.js_engine().eval(sizes, &out, &err));
    CHECK(out == "82 26,7 26,44 26,14 26,106 26,72 66,7 26,66 66,80 66,15 66,86 26");
    if (!out.starts_with("82 26,7 26,44 26,14 26,106 26,72 66,7 26,66 66,80 66,15 66,86 26")) std::fprintf(stderr, "fields: %s\n", out.c_str());
    CHECK(b.js_engine().eval("(()=>{const i=document.querySelectorAll('input')[1],t=document.querySelector('textarea');i.value='hello world';t.value='a\\nb';return [i.offsetWidth,t.offsetHeight]+''})()", &out, &err));
    CHECK(out == "82,46");
}

// The places are those of Chromium
void test_anchors() {
    Browser b(1265, 744, true);
    b.load_html(R"_(<!doctype html><meta charset=utf-8><style>body{margin:0;font:16px/20px Arial}section{position:relative;float:left;width:300px;height:160px;border:2px solid}.a{anchor-name:--a;position:absolute;left:100px;top:60px;width:80px;height:30px;background:#ccc}.p{position:absolute;position-anchor:--a;width:40px;height:20px;background:#f88}section{anchor-scope:all}</style>
<section><div class=a></div><div class=p style="position-area:inline-end center"></div></section>
<section><div class=a></div><div class=p style="position-area:bottom"></div></section>
<section><div class=a></div><div class=p style="position-area:top left"></div></section>
<section><div class=a></div><div class=p style="position-area:bottom span-right"></div></section>
<section><div class=a></div><div class=p style="position-area:center"></div></section>
<section><div class=a></div><div class=p style="position-area:block-start span-all"></div></section>
<section><div class=a></div><div class=p style="left:anchor(right);top:anchor(top)"></div></section>
<section><div class=a></div><div class=p style="left:anchor(--a center);bottom:anchor(top);margin:3px"></div></section>
<section><div class=a></div><div class=p style="left:anchor(--b right,7px);top:calc(anchor(bottom) + 5px);width:anchor-size(width)"></div></section>
<section><div class=a></div><div class=p style="justify-self:anchor-center;top:anchor(bottom)"></div></section>
<section><div class=a></div><div class=p style="position-area:right;width:auto;height:auto">text</div></section>
<section><div class=a></div><div class=p style="position-area:right;align-self:stretch;height:auto;left:5px;width:50%">text</div></section>
<section><p style="margin:0">some <span style="anchor-name:--a">words in</span> a line</p><div class=p style="position-area:bottom center"></div></section>
<section><div class=p style="left:anchor(right);top:anchor(top)"></div><div class=a></div></section>
<section><div class=p style="position-area:bottom;position-anchor:--none"></div><div class=a></div></section>
<section><div class=a></div><div class=p style="position-area:bottom;height:90px;position-try-fallbacks:flip-block"></div></section>
<section><div class=a></div><div class=p style="left:anchor(inside);right:anchor(outside);top:anchor(50%);width:auto"></div></section>
<section><div class=a style="position:static;margin:50px 0 0 30px"></div><div class=p style="position-area:top"></div></section>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('.p')].map(e=>{const r=e.getBoundingClientRect(),q=e.parentNode.getBoundingClientRect();return [r.x-q.x-2,r.y-q.y-2,r.width,r.height].map(v=>Math.round(v)).join()}).join(' '))_", &out, &err));
    const std::string expect = "180,65,40,20 120,90,40,20 60,40,40,20 100,90,40,20 120,65,40,20 120,40,40,20 180,60,40,20 143,37,40,20 7,95,80,20 120,90,40,20 180,65,26,20 185,0,60,160 53,18,40,20 0,0,40,20 130,0,40,20 120,90,40,90 100,75,0,20 50,30,40,20";
    CHECK(out == expect);
    if (out != expect) std::fprintf(stderr, "anchors: %s\n", out.c_str());
}

// The kerning between a letter and a space counts as in text that is not broken
void test_space_kerning() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{font:40px Arial,sans-serif}div{display:inline-block}</style><div>1 A V To Y A&Eacute; V</div><br><div style="white-space:pre">1 A V To Y A&Eacute; V</div><br>
        <div style="width:min-content">A V</div><br><div>V</div>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("(d=>{const w=i=>d[i].getBoundingClientRect().width;return (Math.abs(w(0)-w(1))<.1)+' '+(w(2)-w(3)<.1)})(document.querySelectorAll('div'))", &out, &err));
    CHECK(out == "true true");
}

// A line that is too wide overflows at its end, from right to left at the left
void test_rtl_overflow() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0}div{width:100px;margin-left:200px;height:20px}b{display:inline-block;width:160px;height:10px}</style>
        <div dir=rtl><b></b></div><div dir=rtl style="text-align:left"><b></b></div><div dir=rtl style="text-align:center;overflow:auto"><b></b></div><div style="text-align:right"><b></b></div><div dir=rtl><b style="width:60px"></b></div>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('div')].map(e=>e.firstChild.getBoundingClientRect().left-200+' '+e.scrollWidth).join()", &out, &err));
    CHECK(out == "-60 160,-60 160,-60 160,0 160,40 100");
    if (out != "-60 160,-60 160,-60 160,0 160,40 100") std::fprintf(stderr, "rtl: %s\n", out.c_str());
}

// The order of the pieces of a line and the edges of inline elements, as in Chromium
void test_line_order() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}p{margin:0;width:400px}q{display:inline-block;width:10px;height:10px;quotes:none}.e{border:solid;border-width:0 2px 0 5px;padding:0 3px 0 7px;margin:0 4px 0 9px}.n{width:25px}.c{-webkit-box-decoration-break:clone;box-decoration-break:clone}</style>
<p><u>א</u> <u>a</u> <u>ב</u>
<p dir=rtl><u>א</u> <u>a</u> <u>ב</u>
<p><u>א</u> <u>ב</u> <u>a</u>
<p><u>א</u> <u>12</u>: <u>3</u>
<p><bdi><u>א</u></bdi> <u>12</u>: <u>3</u>
<p>x <bdo dir=rtl><u>a</u><u>b</u></bdo> <u>c</u>
<p>x <i style="unicode-bidi:embed;direction:rtl"><u>a</u> <u>ב</u></i> <u>c</u>
<p>x <i style="unicode-bidi:bidi-override;direction:rtl"><u>a</u> <u>b</u></i> <u>c</u>
<p>x <i style="direction:rtl"><u>a</u> <u>b</u></i> <u>c</u>
<p>x <i dir=rtl><u>a</u> <u>ב</u></i> <u>c</u>
<p dir=rtl><u>א</u> <i dir=ltr><u>1</u> + <u>2</u></i> <u>ב</u>
<p style="unicode-bidi:bidi-override;direction:rtl"><u>a</u><u>b</u>
<p dir=rtl><q></q><u>א</u><q></q><u>a</u><q></q>
<p>א<q></q>א<q></q> <u>a</u>
<p style="unicode-bidi:plaintext"><u>א</u> <u>a</u><br><u>a</u> <u>א</u>
<p dir=rtl style="unicode-bidi:plaintext"><u>1</u> <u>2</u><br><u>א</u>
<p style="white-space:pre"><u>&#x202e;a</u><u>b</u>&#10;<u>a</u><u>b</u>
<p><u>א</u>&lrm; <u>ב</u>
<p><i class=e><q></q>א</i><u>ב</u> c
<p><i class=e dir=rtl><q></q> a <q></q></i>
<p dir=rtl><i class=e><q></q> א a <q></q></i>
<p dir=rtl class=n><i class=e><q></q> <q></q> <q></q></i>
<p dir=rtl class=n><i class="e c"><q></q> <q></q></i>
<p class=n><i class=e dir=rtl><q></q> <q></q></i>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('p')].map((p,i)=>{const o=p.getBoundingClientRect(),all=[...p.querySelectorAll('u,q')],line=r=>Math.floor((r.y+r.height/2-o.y)/20);const m=all.flatMap((e,k)=>[...e.getClientRects()].filter(r=>r.width>0).map(r=>[line(r),r.x,k]));m.sort((a,b)=>a[0]-b[0]||a[1]-b[1]);const e=p.querySelector('.e');return m.map((v,j)=>(j&&v[0]!=m[j-1][0]?'/':'')+v[2]).join('')+' '+getComputedStyle(p).direction[0]+(e?' '+[...e.getClientRects()].map(r=>{const q=m.filter(v=>all[v[2]].tagName=='Q'&&v[0]==line(r)&&v[1]>=r.x&&v[1]<r.right).map(v=>v[1]);return q.length?(q[0]-r.x).toFixed(0)+'_'+(r.right-q[q.length-1]-10).toFixed(0):'-'}).join(';'):'')}).join('\n'))_", &out, &err));
    const std::string want = R"_(012 l
210 r
102 l
210 l
012 l
102 l
102 l
102 l
012 l
102 l
3120 r
10 r
43210 r
012 l
10/23 l
01/2 r
10/23 l
01 l
01 l 12_0;-
10 l 12_5
10 r 12_5
0/1/2 r 0_5;0_0;12_0
0/1 r 12_5;12_5
0/1 l 0_5;12_0)_";
    CHECK(out == want);
    for (size_t a = 0, c = 0, n = 1; out != want && a < want.size() && c < out.size(); ++n) { // which of them
        const std::string x = want.substr(a, want.find('\n', a) - a), y = out.substr(c, out.find('\n', c) - c);
        if (x != y) std::fprintf(stderr, "line %zu: %s, not %s\n", n, y.c_str(), x.c_str());
        a += x.size() + 1;
        c += y.size() + 1;
    }
}

// HTML 3.2.6.4: the direction by the text, and what it is after changes
void test_text_direction() {
    Browser b(1280, 744, true);
    b.load_html("<!doctype html><style>:dir(rtl)>s{color:red}</style><body><div id=t></div>", Url::parse("https://builtin.test/"));
    b.update();
    const auto run = [&](const std::string& js) {
        std::string out, err;
        CHECK(b.js_engine().eval("(()=>{const t=document.getElementById('t'),c=e=>getComputedStyle(e);" + js + "})()", &out, &err));
        return out;
    };
    const std::pair<const char*, const char*> cases[] = {
        {"<i dir=rtl></i>", "isolate rtl start"}, {"<i dir=x></i>", "normal ltr start"}, {"<i dir=auto>א</i>", "isolate rtl start"}, {"<i dir=auto>\n\n א</i>", "isolate rtl start"},
        {"<i dir=auto>\u2067a\u2069א</i>", "isolate ltr start"}, {"<i dir=auto><b dir=rtl>א</b></i>", "isolate ltr start"}, {"<i dir=auto><bdi>א</bdi>b</i>", "isolate ltr start"},
        {"<i dir=auto><style>a</style>א</i>", "isolate rtl start"}, {"<i dir=auto><textarea>א</textarea></i>", "isolate ltr start"}, {"<bdi>א</bdi>", "isolate rtl start"},
        {"<bdi dir=ltr>א</bdi>", "isolate ltr start"}, {"<bdo dir=auto>א</bdo>", "isolate-override rtl start"}, {"<pre dir=auto>א</pre>", "plaintext rtl start"},
        {"<textarea dir=auto>א</textarea>", "plaintext rtl start"}, {"<input dir=auto value=א>", "isolate rtl start"}, {"<input type=search dir=auto value=א>", "plaintext rtl start"},
        {"<input type=button dir=auto value=א>", "isolate rtl center"}, {"<input type=checkbox dir=auto value=א>", "isolate ltr start"}, {"<i style='unicode-bidi:-webkit-isolate'></i>", "isolate ltr start"},
        {"<i style='unicode-bidi:foo;text-align:justify-all'></i>", "normal ltr start"}, {"<p style='text-align:end' dir=rtl>", "isolate rtl end"}, {"<p style='text-align:left'>", "isolate ltr left"}};
    for (const auto& [html, want] : cases) {
        const std::string got = run("t.innerHTML=`" + std::string(html) + "`;const s=c(t.firstElementChild);return s.unicodeBidi+' '+s.direction+' '+s.textAlign");
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "%s: %s\n", html, got.c_str());
    }
    CHECK(run("t.innerHTML='<ul dir=rtl><li></ul><table><th></table><table style=\"text-align:right\"><th></table>';return [...t.querySelectorAll('li,th')].map(e=>c(e).textAlign).join()") == "right,center,right");
    CHECK(run("t.innerHTML='<div dir=auto><p>a<s></s></p></div>';const d=t.firstChild,p=d.firstChild,o=[],w=()=>o.push(c(p).direction+c(p.lastChild).color.includes('255'));w();p.firstChild.data='א';w();"
              "d.prepend('x');w();d.firstChild.remove();w();p.dir='ltr';w();o.push(c(d).direction);return o.join()") == "ltrfalse,rtltrue,ltrfalse,rtltrue,ltrfalse,ltr");
    CHECK(run("t.innerHTML='<input dir=auto>';const i=t.firstChild,o=[c(i).direction];i.value='א';o.push(c(i).direction);i.value='';o.push(c(i).direction);return o.join()") == "ltr,rtl,ltr");
    CHECK(run("t.innerHTML='<div dir=rtl></div>';const h=t.firstChild,r=h.attachShadow({mode:'open'});r.innerHTML='<i></i><slot dir=auto></slot><u dir=auto><slot></slot></u>';"
              "const w=()=>[...r.children].map(e=>c(e).direction).join();const a=w();h.textContent='א';return a+' '+w()") == "rtl,ltr,rtl rtl,rtl,rtl");
}

// CSS 2.1 10.3.7: without insets an absolute box ends where it would begin in text from right to left
void test_static_positions_rtl() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}section{position:relative;width:200px;margin:0 0 5px 30px;height:20px;padding:0 10px 0 20px}a{position:absolute;width:15px;height:5px;margin:0 2px 0 3px}q{display:inline-block;width:30px;height:10px;quotes:none}.b{display:block}</style>

        <section dir=rtl><q></q><a></a></section><section dir=rtl><a class=b></a></section><section dir=rtl><div>x</div><a class=b></a></section>
<section dir=rtl><q></q><a class=b></a></section><section dir=rtl><q></q><span dir=ltr><a></a></span></section><section dir=rtl><div dir=ltr><q></q><a></a></div></section>
<section dir=ltr><div dir=rtl style="width:100px"><q></q><a></a></div></section><section dir=rtl style="display:flex"><a class=b></a></section><section dir=rtl style="display:grid"><a class=b></a></section>
<section dir=rtl><div style="width:100px;margin-right:20px"><a class=b></a></div></section><section dir=rtl><a class=b style="position:fixed"></a></section><section dir=rtl><q></q><a style="left:4px"></a></section>
<section dir=rtl style="text-align:center"><a></a></section><section style="text-align:center"><a></a></section><section style="text-align:center"><a class=b></a></section>
<section dir=rtl style="columns:2"><a class=b></a></section><section><q></q><span dir=rtl><a></a></span></section>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('section')].map(s=>s.querySelector('a').getBoundingClientRect().x-30).join()", &out, &err));
    const std::string want = "173,203,203,203,193,53,73,203,213,183,203,7,103,123,23,203,33";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "static: %s\n  want: %s\n", out.c_str(), want.c_str());
}

// The first column, item or side is at the right from right to left; places and widths of Chromium
void test_boxes_right_to_left() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;width:500px;font:16px/20px Arial}div,table{margin:0 0 4px}i{display:block;height:10px;background:#ccc}</style>
<div dir=rtl style="display:grid;grid-template-columns:100px 50px 1fr;gap:10px"><i></i><i></i><i></i><i style="grid-column:2/4"></i></div>
<div dir=rtl style="display:grid;grid-template-columns:100px 50px;justify-content:start"><i></i><i style="width:20px"></i><i style="width:20px;justify-self:end"></i><i style="width:20px;justify-self:center"></i></div>
<div dir=rtl style="display:grid;grid-template-columns:100px 50px;justify-content:end;justify-items:left"><i style="width:20px"></i><i style="width:20px;justify-self:right"></i></div>
<div dir=rtl style="display:grid;grid-template-columns:100px 50px;justify-content:space-between"><i></i><i style="margin-left:7px"></i></div>
<div dir=rtl style="display:grid;grid-template-columns:100px 50px"><section style="display:grid;grid-template-columns:subgrid;grid-column:span 2"><i></i><i></i></section></div>
<div dir=rtl style="display:flex;gap:5px"><i style="width:50px"></i><i style="width:70px;margin-right:auto"></i></div>
<div dir=rtl style="display:flex;flex-wrap:wrap;justify-content:flex-end"><i style="width:300px"></i><i style="width:250px"></i></div>
<table dir=rtl style="border-spacing:3px"><caption><i style="width:20px"></i></caption><colgroup><col style="background:red"><col></colgroup><tr><td style="width:50px;padding:0"><i></i><td style="width:80px;padding:0"><i></i><td rowspan=2 style="width:20px;padding:0"><i></i><tr><td colspan=2 style="padding:0"><i></i></table>
<div dir=rtl style="columns:2;column-gap:20px"><i></i><i></i></div>
<fieldset dir=rtl style="margin:0"><legend><i style="width:40px"></i></legend><i></i></fieldset><fieldset dir=rtl style="margin:0"><legend align=center><i style="width:40px"></i></legend><i></i></fieldset>
<div dir=rtl><i style="width:60px"></i><i style="width:60px;margin:auto"></i><i style="width:60px;margin-left:20px"></i><i style="width:600px"></i></div>
<div dir=rtl style="display:inline-block;width:90px"><i style="float:left;width:10px"></i><i style="width:30px"></i></div>
<div dir=rtl style="position:relative;height:20px"><i style="position:absolute;left:3px;right:4px;width:20px"></i><i style="position:absolute;left:3px;right:4px;width:20px;justify-self:end"></i><i style="position:absolute;left:3px;right:4px;width:20px;justify-self:left"></i><i style="position:absolute;left:3px;right:4px;width:20px;margin-right:auto"></i></div>
<div dir=rtl style="position:relative;height:20px;display:grid;justify-items:end"><i style="position:absolute;width:20px"></i><i style="position:absolute;width:20px;justify-self:start"></i><i style="position:absolute;width:20px;justify-self:right"></i><i style="position:absolute;width:20px;justify-self:left"></i></div>
<div style="display:grid;grid-template-columns:100px 50px"><i dir=rtl style="width:20px;justify-self:self-start"></i><i dir=rtl style="width:20px;justify-self:start"></i></div>
<div dir=rtl style="display:grid;grid-template-columns:100px 50px"><section style="display:grid;grid-template-columns:subgrid;grid-column:span 2;padding:0 7px 0 3px"><i></i><i></i></section></div>
<fieldset dir=rtl style="margin:0"><legend align=left><i style="width:40px"></i></legend><i></i></fieldset><fieldset style="margin:0"><legend align=right><i style="width:40px"></i></legend><i></i></fieldset><fieldset style="margin:0"><legend style="margin-left:auto"><i style="width:40px"></i></legend><i></i></fieldset>
<ol dir=rtl><li><i></i></ol><dl dir=rtl><dd><i></i></dl>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('i,td,caption,legend')].map(e=>{const r=e.getBoundingClientRect();return Math.round(r.x)+'+'+Math.round(r.width)}).join(' ')", &out, &err));
    const std::string want = "400+100 340+50 0+330 0+390 400+100 380+20 400+20 365+20 50+20 30+20 400+100 7+43 400+100 350+50 450+50 0+70 0+300 0+250 0+162 71+20 109+50 109+50 26+80 26+80 3+20 3+20 26+133 26+133 260+240 0+240 442+44 444+40 14+472 228+44 230+40 14+472 440+60 220+60 440+60 -100+600 0+10 60+30 476+20 3+20 3+20 3+20 0+20 480+20 480+20 0+20 80+20 100+20 400+93 353+47 14+44 16+40 14+472 442+44 444+40 14+472 442+44 444+40 14+472 0+460 0+460";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "boxes: %s\n  want: %s\n%s\n", out.c_str(), want.c_str(), err.c_str());
}

// CSS Grid 9: the lines of an absolute box give its containing block; places of Chromium
void test_absolute_in_grid_area() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;width:500px;font:16px/20px Arial}div{display:grid;position:relative;grid-template:20px 30px/100px [m] 50px [n] 60px;gap:5px 10px;padding:3px 4px 5px 6px;border:1px solid;margin-bottom:5px}i{position:absolute}.f{inset:0}.s{width:10px;height:5px}</style>
<div><i class=f style="grid-column:2/3"></i><i class=f style="grid-column:2"></i><i class=f style="grid-column:auto/2"></i><i class=f style="grid-column:m/n;grid-row:2"></i><i class=f style="grid-area:1/1/2/3"></i></div>
<div><i class=f style="grid-column:3/1"></i><i class=f style="grid-column:2/2"></i><i class=f style="grid-column:7/9"></i><i class=f style="grid-column:2/9"></i><i class=f style="grid-column:span 2/4"></i><i class=f style="grid-column:2/span 2"></i><i class=f style="grid-column:span 2"></i><i class=f style="grid-column:-2/-1"></i><i class=f style="grid-column:4"></i><i class=f style="grid-row:1/2"></i></div>
<div><i class=s style="grid-column:2/4"></i><i class=s style="grid-area:2/2/3/3;justify-self:end;align-self:end"></i><i class=s style="grid-area:2/2/3/3;place-self:center"></i><i class=s style="grid-column:2;left:3px"></i><i class=s style="grid-area:2/2/3/3;right:3px;bottom:2px"></i><i class=s style="grid-column:2/3;width:50%;height:100%"></i></div>
<div style="grid-template-areas:'a b b' 'c b b';justify-content:end;align-content:center;height:100px"><i class=f style="grid-area:b"></i><i class=f style="grid-area:c"></i><i class=f style="grid-column:b-start"></i><i class=f style="grid-area:zz"></i></div>
<div dir=rtl><i class=f style="grid-column:2/3"></i><i class=f style="grid-column:2"></i><i class=s style="grid-column:1/2"></i><i class=s style="grid-column:2/4;justify-self:end"></i></div>
<div style="position:static"><i class=s style="grid-area:2/2/3/3"></i></div>
<div><section style="display:grid;grid-template-columns:subgrid;grid-column:2/4;position:relative"><i class=f style="grid-column:2/3"></i></section></div>
<div style="grid-auto-rows:15px;grid-auto-columns:25px"><b style="grid-area:4/5"></b><i class=f style="grid-area:3/4/5/6"></i></div>
<div><i style="grid-column:2/3;padding:0 3px">a b c d e f g h i j</i></div>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('i')].map((e,n)=>{const r=e.getBoundingClientRect(),p=e.closest('div').getBoundingClientRect();return [r.x-p.x,r.y-p.y,r.width,r.height].map(v=>+v.toFixed(1)).join()}).join(' '))_", &out, &err));
    const std::string want = "117,1,50,63 117,1,382,63 1,1,106,63 117,29,50,35 7,4,160,20 7,1,160,63 117,1,50,63 1,1,498,63 117,1,382,63 117,1,120,63 117,1,120,63 1,1,498,63 177,1,60,63 237,1,262,63 1,4,498,20 117,1,10,5 157,54,10,5 137,41.5,10,5 120,1,10,5 154,52,10,5 117,1,25,63 375,26.5,120,55 265,51.5,100,30 375,1,50,108 1,1,498,108 335,1,50,63 1,1,384,63 485,1,10,5 265,1,10,5 7,4,10,5 177,4,60,20 247,64,60,35 117,1,50,60";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "areas: %s\n  want: %s\n%s\n", out.c_str(), want.c_str(), err.c_str());
}

// The answers are those of Chromium
static void check_answers(int line, const char* page, const char* script, const std::string& want) {
    Browser b(1280, 744, true);
    b.load_html(page, Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(script, &out, &err));
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "line %d: %s\n  want: %s\n%s\n", line, out.c_str(), want.c_str(), err.c_str());
}

// ::before and ::after of tables, rows and sections, fixed boxes in grids; empty generated tables; boxes out of flow and sections without rows; rows as containing blocks, heights of sections, captions
void test_parts_of_tables() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}table{border-spacing:2px;margin-bottom:5px}td{padding:0;width:50px;height:20px}.a::before{content:"ab"}.b::before{content:"";display:table}.b::after{content:"";display:table;clear:both}.c::before{content:"x";display:table-cell;width:30px}.c::after{content:"y";display:block;width:40px;height:30px}.d::before{content:"c";display:table-caption}.e::after{content:"";display:table-row;height:9px}.f::before{content:"";position:absolute;width:9px;height:9px}.g::before{content:"";display:table-row-group}.h tr::before{content:"q";display:table-cell;width:20px}.i tr::after{content:"z"}.j tbody::before{content:"w";display:block;height:12px}.k{display:table}.k::after{content:"";display:block;height:7px;width:90px}.l{display:table-row}.l::before{content:"";display:table-cell;width:15px}.m{display:table-row-group}.m::after{content:"";display:block;height:6px}</style>
<table class=a><tr><td>1<td>2</table><table class=b><tr><td>1<td>2</table><table class=c><tr><td>1<td>2</table><table class=d><tr><td>1</table><table class=e><tr><td>1</table><table class=f><tr><td>1</table><table class=g><tr><td>1</table><table class=h><tr><td>1<tr><td>2</table><table class=i><tr><td>1</table><table class=j><tr><td>1</table>
<div class=k>text<p style="margin:0">p</p></div><div class=l><b>x</b></div><div style="display:table"><div class=l><b>x</b></div></div><div style="display:table"><div class=m><i>x</i></div></div>
<div style="position:relative;display:grid;grid:20px 30px/100px 50px;padding:3px"><i style="grid-area:2/2;position:fixed;width:5px;height:5px"></i><i style="position:fixed;width:5px;height:5px"></i><i style="position:absolute;width:5px;height:5px;grid-area:2/2"></i><i style="position:fixed;width:5px;height:5px;grid-column:2;justify-self:end"></i></div>
<div style="display:grid;grid:20px 30px/100px 50px;padding:3px"><i style="grid-area:2/2;position:fixed;width:5px;height:5px"></i><i style="grid-area:2/2;position:absolute;width:5px;height:5px;align-self:end"></i></div>
<div style="transform:translate(0);padding:4px"><div style="display:grid;grid:20px 30px/100px 50px;padding:3px;position:relative"><i style="grid-area:2/2;position:fixed;width:5px;height:5px"></i></div></div>)_",
        R"_([...document.querySelectorAll('table,td,tr,tbody,div,b,i,p')].map((e,n)=>{const r=e.getBoundingClientRect(),p=(e.closest('table')||e.closest('body>div')).getBoundingClientRect();return [n,e.tagName,e.className,r.x-p.x,r.y-p.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 TABLE a 0 0 106 46
1 TBODY  2 24 102 20
2 TR  2 24 102 20
3 TD  2 24 50 20
4 TD  54 24 50 20
5 TABLE b 0 0 106 36
6 TBODY  2 8 102 20
7 TR  2 8 102 20
8 TD  2 8 50 20
9 TD  54 8 50 20
10 TABLE c 0 0 106 78
11 TBODY  2 24 102 20
12 TR  2 24 102 20
13 TD  2 24 50 20
14 TD  54 24 50 20
15 TABLE d 0 0 54 44
16 TBODY  2 22 50 20
17 TR  2 22 50 20
18 TD  2 22 50 20
19 TABLE e 0 0 54 35
20 TBODY  2 2 50 20
21 TR  2 2 50 20
22 TD  2 2 50 20
23 TABLE f 0 0 54 26
24 TBODY  2 4 50 20
25 TR  2 4 50 20
26 TD  2 4 50 20
27 TABLE g 0 0 54 26
28 TBODY  2 4 50 20
29 TR  2 4 50 20
30 TD  2 4 50 20
31 TABLE h 0 0 76 46
32 TBODY  2 2 72 42
33 TR  2 2 72 20
34 TD  24 2 50 20
35 TR  2 24 72 20
36 TD  24 24 50 20
37 TABLE i 0 0 64 24
38 TBODY  2 2 60 20
39 TR  2 2 60 20
40 TD  2 2 50 20
41 TABLE j 0 0 54 38
42 TBODY  2 2 50 34
43 TR  2 16 50 20
44 TD  2 16 50 20
45 DIV k 0 0 90 47
46 P  0 20 90 20
47 DIV l 0 0 23.9 20
48 B  15 1 8.9 17
49 DIV  0 0 23.9 20
50 DIV l 0 0 23.9 20
51 B  15 1 8.9 17
52 DIV  0 0 8 26
53 DIV m 0 0 8 26
54 I  0 1 8 17
55 DIV  0 0 1280 56
56 I  103 23 5 5
57 I  0 0 5 5
58 I  103 23 5 5
59 I  1275 0 5 5
60 DIV  0 0 1280 56
61 I  3 3 5 5
62 I  3 48 5 5
63 DIV  0 0 1280 64
64 DIV  4 4 1272 56
65 I  107 27 5 5)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}table{border-spacing:2px;margin-bottom:5px}td{padding:0;width:50px;height:20px}p{margin:0}.o{position:absolute}</style>
<table></table><table><tbody></tbody></table><table><tbody></tbody><tbody><tr><td></table><table><tr></tr></table><table><tr></tr><tr><td></table><table><thead></thead><tr><td><tfoot></tfoot></table><table><tr><td></table><table><caption>c</caption></table><table style="height:30px"></table><table style="width:30px"></table>
<div style="display:table;border-spacing:2px"></div><div style="display:table"><div class=o>x</div></div><div style="display:table;border-spacing:2px"><div class=o>x</div><p>a</p></div><div style="display:table;border-spacing:2px"><p>a</p><div class=o>x</div></div><div style="display:table;border-spacing:2px"><div class=o>x</div><div style="display:table-row"><p>a</p></div></div><div style="display:table;border-spacing:2px"><div style="display:table-row"><div class=o>x</div><p style="display:table-cell">a</p></div></div><div style="display:table;border-spacing:2px"><div style="display:table-row"><p style="display:table-cell">a</p><div class=o>x</div><p style="display:table-cell">a</p></div></div>
<table><colgroup><col></colgroup></table><table><tbody><tr style="display:none"><td></tr></tbody><tbody><tr><td></table><table><tbody style="height:10px"></tbody></table><table><tr style="height:10px"></tr></table><table style="padding:3px;border:1px solid"></table>)_",
        R"_([...document.querySelectorAll('table,tbody,tr,td,div,p,thead,tfoot')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 TABLE  0 0 0 0
1 TABLE  0 5 0 0
2 TBODY  0 5 0 0
3 TABLE  0 10 54 24
4 TBODY  2 10 50 0
5 TBODY  2 12 50 20
6 TR  2 12 50 20
7 TD  2 12 50 20
8 TABLE  0 39 0 0
9 TBODY  0 39 0 0
10 TR  0 39 0 0
11 TABLE  0 44 54 26
12 TBODY  2 46 50 22
13 TR  2 46 50 0
14 TR  2 48 50 20
15 TD  2 48 50 20
16 TABLE  0 75 54 24
17 THEAD  2 75 50 0
18 TBODY  2 77 50 20
19 TR  2 77 50 20
20 TD  2 77 50 20
21 TFOOT  2 97 50 0
22 TABLE  0 104 54 24
23 TBODY  2 106 50 20
24 TR  2 106 50 20
25 TD  2 106 50 20
26 TABLE  0 133 8 20
27 TABLE  0 158 0 30
28 TABLE  0 193 30 0
29 DIV  0 198 0 0
30 DIV  0 198 0 0
31 DIV o 0 198 8 20
32 DIV  0 198 12.9 24
33 DIV o 2 200 8 20
34 P  2 200 8.9 20
35 DIV  0 222 12.9 24
36 P  2 224 8.9 20
37 DIV o 2 244 8 20
38 DIV  0 246 12.9 26
39 DIV o 2 248 8 20
40 DIV  2 250 8.9 20
41 P  2 250 8.9 20
42 DIV  0 272 14.9 24
43 DIV  2 274 10.9 20
44 DIV o 2 274 8 20
45 P  4 274 8.9 20
46 DIV  0 296 25.8 24
47 DIV  2 298 21.8 20
48 P  2 298 8.9 20
49 DIV o 12.9 298 8 20
50 P  14.9 298 8.9 20
51 TABLE  0 320 0 0
52 TABLE  0 325 54 24
53 TBODY  2 325 50 0
54 TR  0 0 0 0
55 TD  0 0 0 0
56 TBODY  2 327 50 20
57 TR  2 327 50 20
58 TD  2 327 50 20
59 TABLE  0 354 0 10
60 TBODY  0 354 0 10
61 TABLE  0 369 0 10
62 TBODY  0 369 0 10
63 TR  0 369 0 10
64 TABLE  0 384 8 8)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}table{margin-bottom:5px}td{padding:0;width:50px}.a::before,.c::after{content:"";display:table}.b::before{content:" ";display:table}.d::before{content:" ";display:table-row}.e::before{content:"";display:table-cell}.f::before{content:"";display:table-row-group}.g::before{content:"";display:inline-table}.h::before{content:"";display:table;border:1px solid;padding:3px}.i::before{content:" ";display:table-cell;padding:3px}.s{border-spacing:2px;width:40px;border-bottom:1px solid}.z{border-spacing:0;width:40px;border-bottom:1px solid}</style>
<table><tr><td><div class=a>x</div></table><table><tr><td><div class=b>x</div></table><table><tr><td><div class=c>x</div></table>
<div class="s a">x</div><div class="s b">x</div><div class="s d">x</div><div class="s e">x</div><div class="s f">x</div><div class="s g">x</div><div class="s h">x</div><div class="s i">x</div>
<div class="z a">x</div><div class="z b">x</div><div class="z d">x</div><div class="z e">x</div><div class="z f">x</div><div class="z g">x</div><div class="z h">x</div><div class="z i">x</div>
<div class=s><div style="display:table"></div>x</div><div class=s><div style="display:table"> </div>x</div><div class=s><div style="display:table"><span></span></div>x</div><div class=s><div style="display:table-row"></div>x</div><div class=s><div style="display:table-row"><span></span></div>x</div>
<table class=b><tr><td>x</table><table class=d><tr><td>x</table><table class=i><tr><td>x</table><table><tr class=b><td>x</table><table><tr class=a><td>x</table><table><tr class=i><td>x</table><table><tr class=e><td>x</table>)_",
        R"_([...document.querySelectorAll('table,tr,td,div')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 TABLE  0 0 54 28
1 TR  2 2 50 24
2 TD  2 2 50 24
3 DIV a 2 2 50 24
4 TABLE  0 33 54 28
5 TR  2 35 50 24
6 TD  2 35 50 24
7 DIV b 2 35 50 24
8 TABLE  0 66 54 28
9 TR  2 68 50 24
10 TD  2 68 50 24
11 DIV c 2 68 50 24
12 DIV s a 0 99 40 25
13 DIV s b 0 124 40 25
14 DIV s d 0 149 40 25
15 DIV s e 0 174 40 25
16 DIV s f 0 199 40 25
17 DIV s g 0 224 40 21
18 DIV s h 0 245 40 33
19 DIV s i 0 278 40 31
20 DIV z a 0 309 40 21
21 DIV z b 0 330 40 21
22 DIV z d 0 351 40 21
23 DIV z e 0 372 40 21
24 DIV z f 0 393 40 21
25 DIV z g 0 414 40 21
26 DIV z h 0 435 40 29
27 DIV z i 0 464 40 27
28 DIV s 0 491 40 21
29 DIV  0 491 0 0
30 DIV s 0 512 40 21
31 DIV  0 512 0 0
32 DIV s 0 533 40 25
33 DIV  0 533 4 4
34 DIV s 0 558 40 21
35 DIV  0 558 0 0
36 DIV s 0 579 40 25
37 DIV  2 581 0 0
38 TABLE b 0 604 54 30
39 TR  2 612 50 20
40 TD  2 612 50 20
41 TABLE d 0 639 54 26
42 TR  2 643 50 20
43 TD  2 643 50 20
44 TABLE i 0 670 54 32
45 TR  2 680 50 20
46 TD  2 680 50 20
47 TABLE  0 707 60 24
48 TR b 2 709 56 20
49 TD  8 709 50 20
50 TABLE  0 736 60 24
51 TR a 2 738 56 20
52 TD  8 738 50 20
53 TABLE  0 765 62 24
54 TR i 2 767 58 20
55 TD  10 767 50 20
56 TABLE  0 794 56 24
57 TR e 2 796 52 20
58 TD  4 796 50 20)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}table{border-spacing:2px;margin-bottom:5px}td{padding:0;width:50px;height:20px}.o{position:absolute;inset:0}.r{position:relative}.s{position:absolute;width:5px;height:5px}</style>
<table class=r><tr class=r><td>a<td><i class=o></i>b</table><table class=r><tr><td>a<tr class=r><td>a<td><i class=o></i>b<tr><td>a</table><table class=r><tr><td>a<tbody class=r><tr><td>a<td><i class=o></i>b<tr><td>a</table><table class=r><tr style="transform:translate(3px)"><td>a<td><i class=o></i>b</table>
<table class=r><tr><td class=r>a<td><i class=o></i>b</table><div class=r><table><tr><td>a<td><i class=o></i>b</table></div><div class=r style="height:30px"><table><tr class=r><td>a<td><b class=r><i class=o></i>b</b></table></div>
<table class=r><tr class=r><i class=s></i><td>a<td>b<i class=s></i></table><table><tr class=r style="height:50px"><td style="vertical-align:top">a<i class=s style="bottom:0;right:0"></i><td rowspan=2><i class=o></i>b<tr><td>c</table>
<table><tbody style="height:90px"><tr><td>a<tr><td>b</table><table><tbody style="height:90px"></tbody><tr><td>b</table><table><tbody style="height:30px"><tr style="height:20px"><td>a</tbody><tbody style="height:60px"><tr><td>b<tr style="height:25px"><td>c</table><table style="height:200px"><tbody style="height:30px"><tr><td>a</tbody><tbody><tr><td>b</table>
<table><caption>longword other</caption><tr><td style="width:5px">a</table><table style="width:20px;padding:4px"><caption>longword</caption><tr><td style="width:5px">a</table><table style="width:100px"><caption style="width:150px">longword</caption><tr><td style="width:5px">a</table><table><caption style="margin:0 10px;padding:3px">longword other</caption></table>)_",
        R"_([...document.querySelectorAll('table,tbody,tr,td,caption,i')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 TABLE r 0 0 106 24
1 TBODY  2 2 102 20
2 TR r 2 2 102 20
3 TD  2 2 50 20
4 TD  54 2 50 20
5 I o 2 2 102 20
6 TABLE r 0 29 106 68
7 TBODY  2 31 102 64
8 TR  2 31 102 20
9 TD  2 31 50 20
10 TR r 2 53 102 20
11 TD  2 53 50 20
12 TD  54 53 50 20
13 I o 2 53 102 20
14 TR  2 75 102 20
15 TD  2 75 50 20
16 TABLE r 0 102 106 68
17 TBODY  2 104 102 20
18 TR  2 104 102 20
19 TD  2 104 50 20
20 TBODY r 2 126 102 42
21 TR  2 126 102 20
22 TD  2 126 50 20
23 TD  54 126 50 20
24 I o 2 126 102 42
25 TR  2 148 102 20
26 TD  2 148 50 20
27 TABLE r 0 175 106 24
28 TBODY  2 177 102 20
29 TR  5 177 102 20
30 TD  5 177 50 20
31 TD  57 177 50 20
32 I o 5 177 102 20
33 TABLE r 0 204 106 24
34 TBODY  2 206 102 20
35 TR  2 206 102 20
36 TD r 2 206 50 20
37 TD  54 206 50 20
38 I o 0 204 106 24
39 TABLE  0 233 106 24
40 TBODY  2 235 102 20
41 TR  2 235 102 20
42 TD  2 235 50 20
43 TD  54 235 50 20
44 I o 0 233 1280 24
45 TABLE  0 262 106 24
46 TBODY  2 264 102 20
47 TR r 2 264 102 20
48 TD  2 264 50 20
49 TD  54 264 50 20
50 I o 54 265 9.8 17
51 I s 0 292 5 5
52 TABLE r 0 292 106 24
53 TBODY  2 294 102 20
54 TR r 2 294 102 20
55 TD  2 294 50 20
56 TD  54 294 50 20
57 I s 62.9 294 5 5
58 TABLE  0 321 106 76
59 TBODY  2 323 102 72
60 TR r 2 323 102 50
61 TD  2 323 50 50
62 I s 99 368 5 5
63 TD  54 323 50 72
64 I o 2 323 102 50
65 TR  2 375 102 20
66 TD  2 375 50 20
67 TABLE  0 402 54 94
68 TBODY  2 404 50 90
69 TR  2 404 50 44
70 TD  2 404 50 44
71 TR  2 450 50 44
72 TD  2 450 50 44
73 TABLE  0 501 54 114
74 TBODY  2 501 50 90
75 TBODY  2 593 50 20
76 TR  2 593 50 20
77 TD  2 593 50 20
78 TABLE  0 620 54 96
79 TBODY  2 622 50 30
80 TR  2 622 50 30
81 TD  2 622 50 30
82 TBODY  2 654 50 60
83 TR  2 654 50 25.8
84 TD  2 654 50 25.8
85 TR  2 681.8 50 32.2
86 TD  2 681.8 50 32.2
87 TABLE  0 721 54 200
88 TBODY  2 723 50 30
89 TR  2 723 50 30
90 TD  2 723 50 30
91 TBODY  2 755 50 164
92 TR  2 755 50 164
93 TD  2 755 50 164
94 TABLE  0 926 64.9 64
95 CAPTION  0 926 64.9 40
96 TBODY  2 968 60.9 20
97 TR  2 968 60.9 20
98 TD  2 968 60.9 20
99 TABLE  0 995 64.9 52
100 CAPTION  0 995 64.9 20
101 TBODY  6 1021 52.9 20
102 TR  6 1021 52.9 20
103 TD  6 1021 52.9 20
104 TABLE  0 1052 150 44
105 CAPTION  0 1052 150 20
106 TBODY  2 1074 146 20
107 TR  2 1074 146 20
108 TD  2 1074 146 20
109 TABLE  0 1101 90.9 46
110 CAPTION  10 1101 70.9 46)_");
}

// CSS Tables 3 9.3; the answers of this and the next ones are Chromium's
void test_row_heights() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}table,.t{border-spacing:0;margin-bottom:5px;display:table}td{padding:0;width:50px}.r{display:table-row}.c{display:table-cell}p{margin:10px 0}i{display:block}</style>
<table style="height:200px"><tr><td>a<tr style="height:100%"><td>b</table><table style="height:200px"><tr style="height:30%"><td>a<tr style="height:50%"><td>b<tr><td>c</table><table style="height:200px"><tr style="height:30%"><td>a<tr style="height:20%"><td>b</table><table style="height:200px"><tr style="height:60%"><td>a<tr style="height:70%"><td>b<tr><td>c</table><table style="height:200px"><tr><td style="height:100%">a<tr><td>b</table><table style="height:200px"><tr><td height=25%>a<tr style="height:30px"><td>b<tr><td>c</table><table><tr style="height:100%"><td>a<tr><td>b</table><table style="height:200px"><tr style="height:50%"><td>a<br>b<tr style="height:30px"><td>b</table>
<table style="height:200px"><tbody style="height:50%"><tr><td>a<tr><td>b</tbody><tbody><tr><td>c</table><table style="height:200px"><tbody><tr style="height:50%"><td>a</tbody><tbody><tr><td>c<tr><td>d</table>
<div style="height:200px"><div class=t style="height:100%"><i>x</i><div class=r style="height:100%"><i style="height:inherit">a</i></div></div></div>
<div class=t style="height:100px"><div class=r><i style="height:100%">a</i></div></div><div class=t style="height:100px"><div class=c><i style="height:100%">a</i></div></div><div class=t style="height:100px"><div class=c><i style="height:50%">a</i><i style="height:25%">b</i></div></div>
<div class=t style="height:150px"><p>a</p><p>b</p><i style="float:left;width:20px;height:30px"></i><i style="float:right;width:20px;height:40px"></i><p>c</p><div class=r style="height:inherit"><p>d</p></div></div>
<div class=t style="height:100px"><div class=r><i style="height:100%">a</i><div class=c>b</div></div><div class=r><div class=c style="height:100%">b</div></div></div>
<div class=t style="height:100px"><div class=r><div class=c style="height:20%">a</div><div class=c style="height:60%">b</div></div><div class=r><div class=c>b</div></div></div>
<table style="height:200px;border-spacing:10px"><tr style="height:50%"><td>a<tr><td>b</table><table style="height:200px"><tr style="height:50%"><td>a<td rowspan=2 style="height:150px">x<tr><td>b</table>)_",
        R"_([...document.querySelectorAll('table,tbody,tr,td,div,i,p')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 TABLE  0 0 50 200
1 TBODY  0 0 50 200
2 TR  0 0 50 20
3 TD  0 0 50 20
4 TR  0 20 50 180
5 TD  0 20 50 180
6 TABLE  0 205 50 200
7 TBODY  0 205 50 200
8 TR  0 205 50 60
9 TD  0 205 50 60
10 TR  0 265 50 100
11 TD  0 265 50 100
12 TR  0 365 50 40
13 TD  0 365 50 40
14 TABLE  0 410 50 200
15 TBODY  0 410 50 200
16 TR  0 410 50 120
17 TD  0 410 50 120
18 TR  0 530 50 80
19 TD  0 530 50 80
20 TABLE  0 615 50 200
21 TBODY  0 615 50 200
22 TR  0 615 50 107.5
23 TD  0 615 50 107.5
24 TR  0 722.5 50 72.5
25 TD  0 722.5 50 72.5
26 TR  0 795 50 20
27 TD  0 795 50 20
28 TABLE  0 820 50 200
29 TBODY  0 820 50 200
30 TR  0 820 50 180
31 TD  0 820 50 180
32 TR  0 1000 50 20
33 TD  0 1000 50 20
34 TABLE  0 1025 50 200
35 TBODY  0 1025 50 200
36 TR  0 1025 50 50
37 TD  0 1025 50 50
38 TR  0 1075 50 30
39 TD  0 1075 50 30
40 TR  0 1105 50 120
41 TD  0 1105 50 120
42 TABLE  0 1230 50 40
43 TBODY  0 1230 50 40
44 TR  0 1230 50 20
45 TD  0 1230 50 20
46 TR  0 1250 50 20
47 TD  0 1250 50 20
48 TABLE  0 1275 50 200
49 TBODY  0 1275 50 200
50 TR  0 1275 50 153.8
51 TD  0 1275 50 153.8
52 TR  0 1428.8 50 46.2
53 TD  0 1428.8 50 46.2
54 TABLE  0 1480 50 200
55 TBODY  0 1480 50 100
56 TR  0 1480 50 50
57 TD  0 1480 50 50
58 TR  0 1530 50 50
59 TD  0 1530 50 50
60 TBODY  0 1580 50 100
61 TR  0 1580 50 100
62 TD  0 1580 50 100
63 TABLE  0 1685 50 200
64 TBODY  0 1685 50 66.7
65 TR  0 1685 50 66.7
66 TD  0 1685 50 66.7
67 TBODY  0 1751.7 50 133.3
68 TR  0 1751.7 50 66.7
69 TD  0 1751.7 50 66.7
70 TR  0 1818.3 50 66.7
71 TD  0 1818.3 50 66.7
72 DIV  0 1890 1280 200
73 DIV t 0 1890 8.9 200
74 I  0 1890 8.9 20
75 DIV r 0 1910 8.9 180
76 I  0 1910 8.9 180
77 DIV t 0 2090 8.9 100
78 DIV r 0 2090 8.9 100
79 I  0 2090 8.9 100
80 DIV t 0 2195 8.9 100
81 DIV c 0 2195 8.9 100
82 I  0 2195 8.9 100
83 DIV t 0 2300 8.9 100
84 DIV c 0 2300 8.9 100
85 I  0 2300 8.9 50
86 I  0 2350 8.9 25
87 DIV t 0 2405 40 280
88 P  0 2415 40 20
89 P  0 2445 40 20
90 I  0 2475 20 30
91 I  20 2475 20 40
92 P  0 2475 40 50
93 DIV r 0 2535 40 150
94 P  0 2545 40 20
95 DIV t 0 2690 17.8 100
96 DIV r 0 2690 17.8 20
97 I  0 2690 8.9 20
98 DIV c 8.9 2690 8.9 20
99 DIV r 0 2710 17.8 80
100 DIV c 0 2710 8.9 80
101 DIV t 0 2795 17.8 100
102 DIV r 0 2795 17.8 60
103 DIV c 0 2795 8.9 60
104 DIV c 8.9 2795 8.9 60
105 DIV r 0 2855 17.8 40
106 DIV c 0 2855 8.9 40
107 TABLE  0 2900 70 200
108 TBODY  10 2910 50 180
109 TR  10 2910 50 90
110 TD  10 2910 50 90
111 TR  10 3010 50 80
112 TD  10 3010 50 80
113 TABLE  0 3105 100 200
114 TBODY  0 3105 100 200
115 TR  0 3105 100 100
116 TD  0 3105 50 100
117 TD  50 3105 50 200
118 TR  0 3205 100 100
119 TD  0 3205 50 100)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}table,.t{border-spacing:0;margin-bottom:5px;display:table}td,th{padding:0;width:50px}div.t i{display:block}.r{display:table-row}.c{display:table-cell}</style>
<table style="height:200px"><tbody><tr style="height:30px"><td>a</tbody><tbody><tr><td>c</table>
<table style="height:200px"><thead><tr><td>a</thead><tbody><tr><td>b</tbody><tfoot><tr><td>c</tfoot></table>
<table style="height:200px"><thead><tr><td>a</thead><tfoot><tr><td>c</tfoot></table>
<table style="height:200px"><thead><tr style="height:30%"><td>a</thead><tbody><tr><td>b<tr style="height:10%"><td>b2</tbody></table>
<table style="height:200px"><thead style="height:30%"><tr><td>a</thead><tbody><tr><td>b<tr><td>b2</tbody></table>
<table style="height:200px"><tbody style="height:60px"><tr><td>a<tr><td>a2</tbody><tbody><tr><td>c</tbody><tbody style="height:20%"><tr><td>d</table>
<table style="height:200px"><tbody style="height:60px"><tr><td>a<tr><td>a2</tbody><tbody style="height:20%"><tr><td>d</table>
<table style="height:200px"><tbody style="height:60px"><tr><td>a</tbody><tbody style="height:30px"><tr><td>d</table>
<table style="height:200px"><tbody style="height:100px"><tr style="height:20%"><td>a<tr style="height:30%"><td>b<tr><td>c</tbody></table>
<table><tbody style="height:100px"><tr style="height:20%"><td>a<tr style="height:30%"><td>b<tr><td>c</tbody></table>
<table style="height:200px"><tr style="height:30px"><td>a<tr style="height:20%"><td>b</table>
<table style="height:200px"><tr style="height:30px"><td>a<tr style="height:60px"><td>b</table>
<table style="height:200px"><tr><td rowspan=2 style="height:120px">a<td>b<tr style="height:60%"><td>c<tr><td>d<td>e</table>
<table style="height:200px"><tr><td rowspan=2 style="height:70%">a<td>b<tr><td>c<tr><td>d<td>e</table>
<table style="height:200px"><tr><td><tr><td>b<tr style="height:20px"><td></table>
<table style="height:200px"><tr><td><tr style="height:30px"><td>b</table>
<table style="height:200px"><tr><td><tr><td></table>
<table style="height:200px"><tr><td rowspan=2>a<br>b<br>c<tr></table>
<table style="min-height:200px"><tr style="height:20%"><td>a<tr><td>b</table>
<table style="height:100px;border-spacing:10px"><thead style="height:20%"><tr><td>a<tbody><tr style="height:40%"><td>b<tr><td>c</table>
<div class=t style="height:100px"><thead><tr><td>x</div><div class=t style="height:100px"><div class=r style="height:20%"><div class=c>a</div></div><div class=r><div class=c>a</div></div></div>
<div class=t style="height:100px"><div class=r><i style="height:50%;width:20px;background:red">a</i><i style="height:25%">b</i></div></div>
<div class=t><i style="float:left;width:20px;height:30px"></i><i style="float:right;width:20px;height:40px"></i><i>c</i></div>
<div class=t><i style="float:left;width:20px;height:30px"></i>text here<i style="float:right;width:20px;height:40px"></i><i>c</i></div>
<div class=t><i style="float:left;width:20px;height:30px"></i><i style="clear:left;float:left;width:30px;height:40px"></i><i>cccccccccccccccc</i></div>)_",
        R"_([...document.querySelectorAll('table,thead,tfoot,tbody,tr,td,div,i,p')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 TABLE  0 0 50 200
1 TBODY  0 0 50 120
2 TR  0 0 50 120
3 TD  0 0 50 120
4 TBODY  0 120 50 80
5 TR  0 120 50 80
6 TD  0 120 50 80
7 TABLE  0 205 50 200
8 THEAD  0 205 50 20
9 TR  0 205 50 20
10 TD  0 205 50 20
11 TBODY  0 225 50 160
12 TR  0 225 50 160
13 TD  0 225 50 160
14 TFOOT  0 385 50 20
15 TR  0 385 50 20
16 TD  0 385 50 20
17 TABLE  0 410 50 200
18 THEAD  0 410 50 100
19 TR  0 410 50 100
20 TD  0 410 50 100
21 TFOOT  0 510 50 100
22 TR  0 510 50 100
23 TD  0 510 50 100
24 TABLE  0 615 50 200
25 THEAD  0 615 50 20
26 TR  0 615 50 20
27 TD  0 615 50 20
28 TBODY  0 635 50 180
29 TR  0 635 50 160
30 TD  0 635 50 160
31 TR  0 795 50 20
32 TD  0 795 50 20
33 TABLE  0 820 50 200
34 THEAD  0 820 50 60
35 TR  0 820 50 60
36 TD  0 820 50 60
37 TBODY  0 880 50 140
38 TR  0 880 50 70
39 TD  0 880 50 70
40 TR  0 950 50 70
41 TD  0 950 50 70
42 TABLE  0 1025 50 200
43 TBODY  0 1025 50 60
44 TR  0 1025 50 30
45 TD  0 1025 50 30
46 TR  0 1055 50 30
47 TD  0 1055 50 30
48 TBODY  0 1085 50 100
49 TR  0 1085 50 100
50 TD  0 1085 50 100
51 TBODY  0 1185 50 40
52 TR  0 1185 50 40
53 TD  0 1185 50 40
54 TABLE  0 1230 50 200
55 TBODY  0 1230 50 160
56 TR  0 1230 50 80
57 TD  0 1230 50 80
58 TR  0 1310 50 80
59 TD  0 1310 50 80
60 TBODY  0 1390 50 40
61 TR  0 1390 50 40
62 TD  0 1390 50 40
63 TABLE  0 1435 50 200
64 TBODY  0 1435 50 133.3
65 TR  0 1435 50 133.3
66 TD  0 1435 50 133.3
67 TBODY  0 1568.3 50 66.7
68 TR  0 1568.3 50 66.7
69 TD  0 1568.3 50 66.7
70 TABLE  0 1640 50 200
71 TBODY  0 1640 50 200
72 TR  0 1640 50 40
73 TD  0 1640 50 40
74 TR  0 1680 50 60
75 TD  0 1680 50 60
76 TR  0 1740 50 100
77 TD  0 1740 50 100
78 TABLE  0 1845 50 100
79 TBODY  0 1845 50 100
80 TR  0 1845 50 20
81 TD  0 1845 50 20
82 TR  0 1865 50 30
83 TD  0 1865 50 30
84 TR  0 1895 50 50
85 TD  0 1895 50 50
86 TABLE  0 1950 50 200
87 TBODY  0 1950 50 200
88 TR  0 1950 50 85.7
89 TD  0 1950 50 85.7
90 TR  0 2035.7 50 114.3
91 TD  0 2035.7 50 114.3
92 TABLE  0 2155 50 200
93 TBODY  0 2155 50 200
94 TR  0 2155 50 66.7
95 TD  0 2155 50 66.7
96 TR  0 2221.7 50 133.3
97 TD  0 2221.7 50 133.3
98 TABLE  0 2360 100 200
99 TBODY  0 2360 100 200
100 TR  0 2360 100 60
101 TD  0 2360 50 180
102 TD  50 2360 50 60
103 TR  0 2420 100 120
104 TD  50 2420 50 120
105 TR  0 2540 100 20
106 TD  0 2540 50 20
107 TD  50 2540 50 20
108 TABLE  0 2565 100 200
109 TBODY  0 2565 100 200
110 TR  0 2565 100 66.7
111 TD  0 2565 50 133.3
112 TD  50 2565 50 66.7
113 TR  0 2631.7 100 66.7
114 TD  50 2631.7 50 66.7
115 TR  0 2698.3 100 66.7
116 TD  0 2698.3 50 66.7
117 TD  50 2698.3 50 66.7
118 TABLE  0 2770 50 200
119 TBODY  0 2770 50 200
120 TR  0 2770 50 0
121 TD  0 2770 50 0
122 TR  0 2770 50 180
123 TD  0 2770 50 180
124 TR  0 2950 50 20
125 TD  0 2950 50 20
126 TABLE  0 2975 50 200
127 TBODY  0 2975 50 200
128 TR  0 2975 50 170
129 TD  0 2975 50 170
130 TR  0 3145 50 30
131 TD  0 3145 50 30
132 TABLE  0 3180 50 200
133 TBODY  0 3180 50 200
134 TR  0 3180 50 100
135 TD  0 3180 50 100
136 TR  0 3280 50 100
137 TD  0 3280 50 100
138 TABLE  0 3385 50 200
139 TBODY  0 3385 50 200
140 TR  0 3385 50 0
141 TD  0 3385 50 200
142 TR  0 3385 50 200
143 TABLE  0 3590 50 200
144 TBODY  0 3590 50 200
145 TR  0 3590 50 40
146 TD  0 3590 50 40
147 TR  0 3630 50 160
148 TD  0 3630 50 160
149 TABLE  0 3795 70 100
150 THEAD  10 3805 50 20
151 TR  10 3805 50 20
152 TD  10 3805 50 20
153 TBODY  10 3835 50 50
154 TR  10 3835 50 20
155 TD  10 3835 50 20
156 TR  10 3865 50 20
157 TD  10 3865 50 20
158 DIV t 0 3900 8 100
159 DIV t 0 4005 8.9 100
160 DIV r 0 4005 8.9 20
161 DIV c 0 4005 8.9 20
162 DIV r 0 4025 8.9 80
163 DIV c 0 4025 8.9 80
164 DIV t 0 4110 20 100
165 DIV r 0 4110 20 100
166 I  0 4110 20 50
167 I  0 4160 20 25
168 DIV t 0 4215 40 50
169 I  0 4215 20 30
170 I  20 4215 20 40
171 I  0 4215 40 50
172 DIV t 0 4270 102.3 40
173 I  0 4270 20 30
174 I  82.3 4270 20 40
175 I  0 4290 102.3 20
176 DIV t 0 4315 128 90
177 I  0 4315 20 30
178 I  0 4345 30 40
179 I  0 4315 128 90)_");
}

// The width of a multi-column box by its content
void test_widths_of_columns() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}.f{display:flex;margin-bottom:5px}.w{width:0;margin-bottom:5px}.i{width:min-content}.a{width:max-content}i{display:block;width:30px;height:10px}b{display:inline-block;width:20px;height:10px}</style>
<div class=f><div style="column-count:4;column-gap:0"><i></i><i></i></div></div><div class=f><div style="column-count:3;column-gap:10px"><b></b><b></b></div></div><div class=f><div style="columns:50px;column-gap:10px"><i></i></div></div><div class=f><div style="columns:3 50px;column-gap:10px"><i></i></div></div><div class=f><div style="columns:3 20px;column-gap:10px;padding:3px"><i></i></div></div>
<div class=w><div class=i style="column-count:4;column-gap:0"><b></b> <b></b></div></div><div class=w><div class=i style="column-count:3;column-gap:10px"><b></b> <b></b></div></div><div class=w><div class=i style="columns:50px;column-gap:10px"><i></i></div></div><div class=w><div class=i style="columns:3 50px;column-gap:10px"><i></i></div></div><div class=w><div class=i style="columns:3 20px;column-gap:10px"><i></i></div></div>
<div class=w><div class=a style="column-count:3"><i style="column-span:all;width:70px"></i><i></i></div></div><div class=w><div class=a style="column-count:3;column-gap:10%"><i></i></div></div><div class=f style="width:60px"><div style="column-count:3;column-gap:10px"><b></b> <b></b></div></div><table cellspacing=0 cellpadding=0><tr><td style="column-count:2;column-gap:5px"><i></i><td>x</table>
<span style="display:inline-block;column-count:2;column-gap:5px"><i></i></span><p style="float:left;column-count:2;column-gap:5px"><i></i></p>)_",
        R"_([...document.querySelectorAll('table,td,div,span,i,p')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 DIV f 0 0 1280 5
1 DIV  0 0 120 5
2 I  0 0 60 5
3 I  60 0 60 5
4 DIV f 0 10 1280 20
5 DIV  0 10 140 20
6 DIV f 0 35 1280 10
7 DIV  0 35 50 10
8 I  0 35 30 10
9 DIV f 0 50 1280 3.3
10 DIV  0 50 170 3.3
11 I  0 50 150 3.3
12 DIV f 0 58.3 1280 9.3
13 DIV  0 58.3 116 9.3
14 I  3 61.3 110 3.3
15 DIV w 0 72.7 0 40
16 DIV i 0 72.7 80 40
17 DIV w 0 117.7 0 40
18 DIV i 0 117.7 80 40
19 DIV w 0 162.7 0 10
20 DIV i 0 162.7 30 10
21 I  0 162.7 30 10
22 DIV w 0 177.7 0 10
23 DIV i 0 177.7 30 10
24 I  0 177.7 30 10
25 DIV w 0 192.7 0 10
26 DIV i 0 192.7 20 10
27 I  0 192.7 30 10
28 DIV w 0 207.7 0 13.3
29 DIV a 0 207.7 122 13.3
30 I  0 207.7 70 10
31 I  0 217.7 122 3.3
32 DIV w 0 226 0 3.3
33 DIV a 0 226 90 3.3
34 I  0 226 96 3.3
35 DIV f 0 234.4 60 40
36 DIV  0 234.4 80 40
37 TABLE  0 279.4 73 20
38 TD  0 279.4 65 20
39 I  0 286.9 65 5
40 TD  65 279.4 8 20
41 SPAN  65 309.4 65 5
42 I  65 309.4 65 5
43 P  0 315.4 65 5
44 I  0 315.4 65 5)_");
}

void test_baselines_of_boxes() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}div{margin-bottom:4px}button{border:0;padding:0;margin:0;font:inherit}svg{display:block;width:24px;height:24px}span.a{position:absolute}</style>
<div><button><svg></svg></button></div><div><button><svg></svg><span class=a>x</span></button></div><div><button><span class=a>x</span></button></div><div><button></button></div><div><button><svg></svg>x</button></div>
<div><button style="height:40px"><svg></svg></button></div><div><button style="padding:5px;border:2px solid"><svg></svg></button></div><div><button style="overflow:hidden"><svg></svg></button></div><div><button style="overflow:hidden">x</button></div>
<div><button style="display:flex"><svg></svg></button></div><div><button style="display:inline-flex"><svg></svg></button></div><div><button style="display:inline-flex;padding:5px"></button></div><div>a<button><div style="height:30px"></div></button></div><div>a<button><img width=20 height=30></button></div>
<div>a<button style="display:inline-block;width:20px;height:20px"></button></div><div>a<input type=button style="height:30px"></div><div>a<input type=button value=x style="height:50px"></div><div>a<span style="display:inline-block"><svg></svg></span></div><div>a<button style="padding:10px 0"><div style="height:10px;margin:5px"></div></button></div>
<div><button><svg style="overflow:hidden"></svg></button></div><div><button><svg style="vertical-align:middle"></svg></button></div><div><button> <svg></svg> <span class=a style="display:block;margin-top:-14px">x</span> </button></div><div><button style="appearance:none"><svg></svg></button></div><div><button style="height:30px;line-height:10px"><svg></svg></button></div><div>a<button style="height:40px"><div style="height:10px;overflow:hidden"></div></button></div><div>a<button><div style="height:10px;overflow:hidden">x</div></button></div><div>a<button><div style="height:30px;overflow:auto;width:20px">x</div></button></div><div>a<span style="display:inline-block"><div style="height:10px;overflow:hidden">x</div></span></div><div>a<span style="display:inline-block"><svg style="overflow:hidden"></svg></span></div><div>a<span style="display:inline-block">x<svg style="overflow:hidden"></svg></span></div><div>a<span style="display:inline-block">x<div style="height:10px;overflow:hidden">x</div></span></div>
<style>li{list-style:none;padding-top:10px}ul{margin:0;padding:0}ul:after{content:"";display:block;clear:both}</style><ul><li><button><svg></svg></button></li></ul><ul><li style="float:left"><button><svg></svg></button></li></ul><ul><li> <button><svg></svg></button> </li></ul><ul><li style="float:left;position:relative"> <button><svg></svg></button><!-- --></li></ul>)_",
        R"_([...document.querySelectorAll('div,li,button,svg,input,span')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 DIV  0 0 1280 29
1 BUTTON  0 0 24 24
2 svg [object SVGAnimatedString] 0 0 24 24
3 DIV  0 33 1280 29
4 BUTTON  0 33 24 24
5 svg [object SVGAnimatedString] 0 33 24 24
6 SPAN a 12 57 8 20
7 DIV  0 66 1280 20
8 BUTTON  0 81 0 0
9 SPAN a 0 81 8 20
10 DIV  0 90 1280 20
11 BUTTON  0 105 0 0
12 DIV  0 114 1280 44
13 BUTTON  0 114 24 44
14 svg [object SVGAnimatedString] 0 114 24 24
15 DIV  0 162 1280 45
16 BUTTON  0 162 24 40
17 svg [object SVGAnimatedString] 0 170 24 24
18 DIV  0 211 1280 38
19 BUTTON  0 211 38 38
20 svg [object SVGAnimatedString] 7 218 24 24
21 DIV  0 253 1280 29
22 BUTTON  0 253 24 24
23 svg [object SVGAnimatedString] 0 253 24 24
24 DIV  0 286 1280 20
25 BUTTON  0 286 8 20
26 DIV  0 310 1280 24
27 BUTTON  0 310 24 24
28 svg [object SVGAnimatedString] 0 310 24 24
29 DIV  0 338 1280 29
30 BUTTON  0 338 24 24
31 svg [object SVGAnimatedString] 0 338 24 24
32 DIV  0 371 1280 20
33 BUTTON  0 381 10 10
34 DIV  0 395 1280 39
35 BUTTON  8.9 395 0 34
36 DIV  8.9 395 0 30
37 DIV  0 438 1280 35
38 BUTTON  8.9 438 20 35
39 DIV  0 477 1280 25
40 BUTTON  8.9 477 20 20
41 DIV  0 506 1280 30
42 INPUT  8.9 506 16 30
43 DIV  0 540 1280 50
44 INPUT  8.9 540 22.7 50
45 DIV  0 594 1280 29
46 SPAN  8.9 594 24 24
47 svg [object SVGAnimatedString] 8.9 594 24 24
48 DIV  0 627 1280 40
49 BUTTON  8.9 627 10 40
50 DIV  13.9 642 0 10
51 DIV  0 671 1280 29
52 BUTTON  0 671 24 24
53 svg [object SVGAnimatedString] 0 671 24 24
54 DIV  0 704 1280 29
55 BUTTON  0 704 24 24
56 svg [object SVGAnimatedString] 0 704 24 24
57 DIV  0 737 1280 29
58 BUTTON  0 737 24 24
59 svg [object SVGAnimatedString] 0 737 24 24
60 SPAN a 0 747 8 20
61 DIV  0 770 1280 29
62 BUTTON  0 770 24 24
63 svg [object SVGAnimatedString] 0 770 24 24
64 DIV  0 803 1280 35
65 BUTTON  0 803 24 30
66 svg [object SVGAnimatedString] 0 806 24 24
67 DIV  0 842 1280 40
68 BUTTON  8.9 842 0 40
69 DIV  8.9 855 0 10
70 DIV  0 886 1280 20
71 BUTTON  8.9 887 8 14
72 DIV  8.9 887 8 10
73 DIV  0 910 1280 39
74 BUTTON  8.9 910 20 34
75 DIV  8.9 910 20 30
76 DIV  0 953 1280 20
77 SPAN  8.9 954 8 14
78 DIV  8.9 954 8 10
79 DIV  0 977 1280 29
80 SPAN  8.9 977 24 24
81 svg [object SVGAnimatedString] 8.9 977 24 24
82 DIV  0 1010 1280 44
83 SPAN  8.9 1010 24 44
84 svg [object SVGAnimatedString] 8.9 1030 24 24
85 DIV  0 1058 1280 39
86 SPAN  8.9 1058 8 34
87 DIV  8.9 1078 8 10
88 LI  0 1101 1280 39
89 BUTTON  0 1111 24 24
90 svg [object SVGAnimatedString] 0 1111 24 24
91 LI  0 1140 24 39
92 BUTTON  0 1150 24 24
93 svg [object SVGAnimatedString] 0 1150 24 24
94 LI  0 1179 1280 39
95 BUTTON  0 1189 24 24
96 svg [object SVGAnimatedString] 0 1189 24 24
97 LI  0 1218 24 39
98 BUTTON  0 1228 24 24
99 svg [object SVGAnimatedString] 0 1228 24 24)_");
    check_answers(__LINE__, R"_(<style>body{margin:0;font:16px/20px Arial}div{margin-bottom:4px}button{border:0;padding:0;margin:0;font:inherit}svg{display:block;width:24px;height:24px}span.a{position:absolute}</style><style>li{list-style:none;padding-top:10px}ul{margin:0;padding:0}ul:after{content:"";display:block;clear:both}</style><style>li{list-style:none;padding-top:10px}ul{margin:0;padding:0}ul:after{content:"";display:block;clear:both}</style><ul><li><button><svg></svg></button></li></ul><ul><li style="float:left"><button><svg></svg></button></li></ul><ul><li> <button><svg></svg></button> </li></ul><ul><li style="float:left;position:relative"> <button><svg></svg></button><!-- --></li></ul>
<ul><li>x<button><svg></svg></button></li></ul><ul><li style="display:block"><button><svg></svg></button></li></ul><div style="display:list-item"><button><svg></svg></button></div><div style="display:list-item"><span><button><svg></svg></button></span></div>)_",
        R"_([...document.querySelectorAll('div,li,button,svg,input,span')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 LI  0 0 1280 39
1 BUTTON  0 10 24 24
2 svg [object SVGAnimatedString] 0 10 24 24
3 LI  0 39 24 39
4 BUTTON  0 49 24 24
5 svg [object SVGAnimatedString] 0 49 24 24
6 LI  0 78 1280 39
7 BUTTON  0 88 24 24
8 svg [object SVGAnimatedString] 0 88 24 24
9 LI  0 117 24 39
10 BUTTON  0 127 24 24
11 svg [object SVGAnimatedString] 0 127 24 24
12 LI  0 156 1280 39
13 BUTTON  8 166 24 24
14 svg [object SVGAnimatedString] 8 166 24 24
15 LI  0 195 1280 34
16 BUTTON  0 205 24 24
17 svg [object SVGAnimatedString] 0 205 24 24
18 DIV  0 229 1280 29
19 BUTTON  0 229 24 24
20 svg [object SVGAnimatedString] 0 229 24 24
21 DIV  0 262 1280 29
22 SPAN  0 272 24 17
23 BUTTON  0 262 24 24
24 svg [object SVGAnimatedString] 0 262 24 24)_");
}

// Pictures with <source>, and as wide as their content or nothing
void test_picture_boxes() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}div{margin-bottom:5px}.f{display:flex;gap:8px;align-items:center}img{display:block;width:20px;height:20px}.z{width:0}</style>
<div class=f><picture><source media="(prefers-color-scheme:dark)"><img></picture><span>x</span></div><div><picture><source><img></picture><span>x</span></div><div class=f><source><span>x</span></div><div class=f><video style="display:inline"><source></video><audio><source></audio><span>x</span></div><div class=f><param><track><embed hidden><span>x</span></div>
<div>a<picture><img style="display:inline"></picture></div><div style="display:grid;grid-auto-flow:column;gap:5px"><picture><source><img></picture><picture><img></picture></div><div style="text-align:center"><picture><source><img></picture></div><div><picture style="display:block"><source><img></picture></div><div class=f><picture class=f style="margin:0"><source><source><img></picture></div><div><span>a<img>b</span></div><div><span><img></span></div><div><span><img><img style="width:50px"></span></div><div style="padding-left:9px"><span><i></i><p style="margin:3px;width:40px;height:5px"></p></span></div>
<div class=z><img style="width:min-content;max-width:100%"></div><div class=z><img style="width:100%"></div><div style="width:200px"><div style="width:min-content"><img src='data:image/svg+xml,<svg xmlns="http://www.w3.org/2000/svg" width="70" height="40"/>' style="width:auto;height:auto;max-width:100%"></div><img src='data:image/svg+xml,<svg xmlns="http://www.w3.org/2000/svg" width="70" height="40"/>' style="width:min-content;height:auto;max-width:50%"><img src='data:image/svg+xml,<svg xmlns="http://www.w3.org/2000/svg" width="70" height="40"/>' style="width:min-content;height:auto;max-width:100%"><img src='data:image/svg+xml,<svg xmlns="http://www.w3.org/2000/svg" width="70" height="40"/>' style="width:max-content;height:auto;max-width:20px"></div>)_",
        R"_([...document.querySelectorAll('div,picture,source,img,span,video,audio,track,param,p')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 DIV f 0 0 1280 20
1 PICTURE  0 0 20 20
2 SOURCE  0 0 0 0
3 IMG  0 0 20 20
4 SPAN  28 0 8 20
5 DIV  0 25 1280 40
6 PICTURE  0 25 1280 20
7 SOURCE  0 25 0 0
8 IMG  0 25 20 20
9 SPAN  0 46 8 17
10 DIV f 0 70 1280 20
11 SOURCE  0 80 0 0
12 SPAN  8 70 8 20
13 DIV f 0 95 1280 150
14 VIDEO  0 95 300 150
15 SOURCE  0 0 0 0
16 AUDIO  0 0 0 0
17 SOURCE  0 0 0 0
18 SPAN  308 160 8 20
19 DIV f 0 250 1280 20
20 PARAM  0 0 0 0
21 TRACK  0 260 0 0
22 SPAN  8 250 8 20
23 DIV  0 275 1280 25
24 PICTURE  8.9 281 20 17
25 IMG  8.9 275 20 20
26 DIV  0 305 1280 20
27 PICTURE  0 305 637.5 20
28 SOURCE  0 305 0 0
29 IMG  0 305 20 20
30 PICTURE  642.5 305 637.5 20
31 IMG  642.5 305 20 20
32 DIV  0 330 1280 20
33 PICTURE  0 330 1280 20
34 SOURCE  640 330 0 0
35 IMG  0 330 20 20
36 DIV  0 355 1280 20
37 PICTURE  0 355 1280 20
38 SOURCE  0 355 0 0
39 IMG  0 355 20 20
40 DIV f 0 380 1280 20
41 PICTURE f 0 380 36 20
42 SOURCE  0 390 0 0
43 SOURCE  8 390 0 0
44 IMG  16 380 20 20
45 DIV  0 405 1280 60
46 SPAN  0 406 1280 57
47 IMG  0 425 20 20
48 DIV  0 470 1280 20
49 SPAN  0 470 1280 20
50 IMG  0 470 20 20
51 DIV  0 495 1280 40
52 SPAN  0 495 1280 40
53 IMG  0 495 20 20
54 IMG  0 515 50 20
55 DIV  0 540 1280 5
56 SPAN  9 540 1271 5
57 P  12 540 40 5
58 DIV z 0 550 0 20
59 IMG  0 550 0 20
60 DIV z 0 575 0 20
61 IMG  0 575 0 20
62 DIV  0 600 200 96.4
63 DIV  0 600 0 0
64 IMG  0 600 0 0
65 IMG  0 605 70 40
66 IMG  0 645 70 40
67 IMG  0 685 20 11.4)_");
}

void test_least_widths_in_grids() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}div.w{width:0;margin-bottom:5px}.g{display:grid;width:min-content}.h{overflow:hidden}i{display:block;width:30px;height:10px}img{width:100px;height:10px;display:block}.f{display:flex}.m{width:max-content}</style>
<div class=w><div class=g><div class=h><i></i></div></div></div><div class=w><div class=g><div><i></i></div></div></div><div class=w><div class=g><div class=h style="overflow:clip"><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:auto auto"><div class=h><i></i></div><div><i></i></div></div></div>
<div class=w><div class=g style="grid-template-columns:min-content auto"><div class=h><i></i></div><div class=h><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:1fr 1fr"><div class=h><i></i></div><div><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:1fr 1fr"><div class=h><i></i></div><div class=h><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:minmax(0,1fr) 1fr"><div><i></i></div><div><i></i></div></div></div>
<div class=w><div class=g><div class=h style="padding:3px;min-width:5px"><i></i></div></div></div><div class=w><div class=g><div style="min-width:0"><i></i></div></div></div><div class=w><div class=g><div style="min-width:10px"><i></i></div></div></div><div class=w><div class=g><div style="width:10px"><i></i></div></div></div><div class=w><div class=g><div style="width:10px" class=h><i></i></div></div></div><div class=w><div class=g><div style="width:50%"><i></i></div></div></div>
<div class=w><div class=g style="grid-template-columns:auto auto"><div class=h style="grid-column:span 2"><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:auto 20px"><div style="grid-column:span 2"><i></i></div></div></div>
<div class=w><div class="g m"><div class=h><i></i></div></div></div><div class=w><div class="g m" style="grid-template-columns:1fr 1fr"><div class=h><i></i></div><div style="min-width:0"><i style="width:20px"></i></div></div></div>
<div class=f style="width:20px"><div style="display:grid"><div class=h><i></i></div></div></div><div class=f style="width:20px"><div style="display:grid;grid-template-columns:repeat(2,auto)"><div class=h><i></i></div><div><i></i></div></div></div>
<div style="display:grid;width:20px"><div style="display:grid"><div class=h><i></i></div></div></div><div style="display:grid;width:20px"><div style="display:grid"><div><i></i></div></div></div>
<div class=w><div style="float:left;display:grid"><div class=h><i></i></div></div></div>
<div class=w><div class=g style="grid-template-columns:minmax(min-content,auto)"><div class=h><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:fit-content(20px)"><div><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:fit-content(20px)"><div class=h><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:minmax(auto,20px)"><div><i></i></div></div></div><div class=w><div class=g style="grid-template-columns:minmax(auto,20px)"><div class=h><i></i></div></div></div>)_",
        R"_([...document.querySelectorAll('div,i')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 DIV w 0 0 0 10
1 DIV g 0 0 0 10
2 DIV h 0 0 0 10
3 I  0 0 30 10
4 DIV w 0 15 0 10
5 DIV g 0 15 30 10
6 DIV  0 15 30 10
7 I  0 15 30 10
8 DIV w 0 30 0 10
9 DIV g 0 30 30 10
10 DIV h 0 30 30 10
11 I  0 30 30 10
12 DIV w 0 45 0 10
13 DIV g 0 45 30 10
14 DIV h 0 45 0 10
15 I  0 45 30 10
16 DIV  0 45 30 10
17 I  0 45 30 10
18 DIV w 0 60 0 10
19 DIV g 0 60 30 10
20 DIV h 0 60 30 10
21 I  0 60 30 10
22 DIV h 30 60 0 10
23 I  30 60 30 10
24 DIV w 0 75 0 10
25 DIV g 0 75 30 10
26 DIV h 0 75 0 10
27 I  0 75 30 10
28 DIV  0 75 30 10
29 I  0 75 30 10
30 DIV w 0 90 0 10
31 DIV g 0 90 0 10
32 DIV h 0 90 0 10
33 I  0 90 30 10
34 DIV h 0 90 0 10
35 I  0 90 30 10
36 DIV w 0 105 0 10
37 DIV g 0 105 30 10
38 DIV  0 105 0 10
39 I  0 105 30 10
40 DIV  0 105 30 10
41 I  0 105 30 10
42 DIV w 0 120 0 16
43 DIV g 0 120 11 16
44 DIV h 0 120 11 16
45 I  3 123 30 10
46 DIV w 0 141 0 10
47 DIV g 0 141 0 10
48 DIV  0 141 0 10
49 I  0 141 30 10
50 DIV w 0 156 0 10
51 DIV g 0 156 10 10
52 DIV  0 156 10 10
53 I  0 156 30 10
54 DIV w 0 171 0 10
55 DIV g 0 171 10 10
56 DIV  0 171 10 10
57 I  0 171 30 10
58 DIV w 0 186 0 10
59 DIV g 0 186 10 10
60 DIV h 0 186 10 10
61 I  0 186 30 10
62 DIV w 0 201 0 10
63 DIV g 0 201 30 10
64 DIV  0 201 15 10
65 I  0 201 30 10
66 DIV w 0 216 0 10
67 DIV g 0 216 0 10
68 DIV h 0 216 0 10
69 I  0 216 30 10
70 DIV w 0 231 0 10
71 DIV g 0 231 30 10
72 DIV  0 231 30 10
73 I  0 231 30 10
74 DIV w 0 246 0 10
75 DIV g m 0 246 30 10
76 DIV h 0 246 30 10
77 I  0 246 30 10
78 DIV w 0 261 0 10
79 DIV g m 0 261 60 10
80 DIV h 0 261 30 10
81 I  0 261 30 10
82 DIV  30 261 30 10
83 I  30 261 20 10
84 DIV f 0 276 20 10
85 DIV  0 276 20 10
86 DIV h 0 276 20 10
87 I  0 276 30 10
88 DIV f 0 286 20 10
89 DIV  0 286 30 10
90 DIV h 0 286 0 10
91 I  0 286 30 10
92 DIV  0 286 30 10
93 I  0 286 30 10
94 DIV  0 296 20 10
95 DIV  0 296 20 10
96 DIV h 0 296 20 10
97 I  0 296 30 10
98 DIV  0 306 20 10
99 DIV  0 306 30 10
100 DIV  0 306 30 10
101 I  0 306 30 10
102 DIV w 0 316 0 0
103 DIV  0 316 0 10
104 DIV h 0 316 0 10
105 I  0 316 30 10
106 DIV w 0 321 0 10
107 DIV g 0 321 30 10
108 DIV h 0 321 30 10
109 I  0 321 30 10
110 DIV w 0 336 0 10
111 DIV g 0 336 30 10
112 DIV  0 336 30 10
113 I  0 336 30 10
114 DIV w 0 351 0 10
115 DIV g 0 351 0 10
116 DIV h 0 351 0 10
117 I  0 351 30 10
118 DIV w 0 366 0 10
119 DIV g 0 366 20 10
120 DIV  0 366 20 10
121 I  0 366 30 10
122 DIV w 0 381 0 10
123 DIV g 0 381 0 10
124 DIV h 0 381 0 10
125 I  0 381 30 10)_");
}

void test_rects_around_blocks() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial;width:300px}div{margin-bottom:5px}</style>
<div><span><p style="margin:0"></p></span></div><div><span>ab<p style="margin:0"></p></span></div><div><span><p style="margin:0;height:5px;width:0"></p><p style="margin:0;height:5px;width:9px"></p></span></div><div>ab<span><p style="margin:0;"></p></span></div><div>a<span><p style="margin:0;"></p>cd</span></div><div><span></span></div><div>a<span><br></span></div><div>abc<span> <br>x</span></div><div><span><p style="margin:0"></p><p style="margin:0"></p></span>x</div>
<div><span><p style="margin:0"></p>x<p style="margin:0"></p></span></div><div><span><p style="margin:0"></p> <p style="margin:0">y</p></span></div><div dir=rtl><span><p style="margin:0;width:20px;height:5px"></p></span></div><div style="text-align:center"><span><p style="margin:0;width:20px;height:5px"></p></span></div><div><span><b><p style="margin:0;width:20px;height:5px"></p></b></span></div><div style="text-align:center">a<span><p style="margin:0;width:20px;height:5px"></p></span></div><div><span style="padding:0 5px"><p style="margin:0;height:5px"></p></span></div>)_",
        R"_([...document.querySelectorAll('span,b')].map(e=>{const f=r=>[r.x,r.y,r.width,r.height].map(Math.round).join(' ');return f(e.getBoundingClientRect())+' | '+[e.offsetLeft,e.offsetTop,e.offsetWidth,e.offsetHeight]+' | '+[...e.getClientRects()].map(f).join(', ')}).map((t,i)=>i+' '+t).join('\n'))_", R"_(0 0 5 0 0 | 0,5,300,0 | 0 5 0 0, 0 5 300 0, 0 5 0 0
1 0 6 18 17 | 0,6,300,19 | 0 6 18 17, 0 25 300 0, 0 25 0 0
2 0 30 300 10 | 0,30,300,10 | 0 30 0 0, 0 30 300 10, 0 40 0 0
3 0 65 0 0 | 18,46,300,19 | 18 46 0 17, 0 65 300 0, 0 65 0 0
4 0 91 17 17 | 9,71,300,37 | 9 71 0 17, 0 90 300 0, 0 91 17 17
5 0 115 0 0 | 0,115,0,0 | 0 115 0 0
6 9 116 0 17 | 9,116,0,17 | 9 116 0 17
7 0 161 8 17 | 26,141,26,37 | 26 141 0 17, 0 161 8 17
8 0 186 0 17 | 0,185,300,18 | 0 185 0 0, 0 185 300 0, 0 186 0 17
9 0 211 8 17 | 0,210,300,20 | 0 210 0 0, 0 210 300 0, 0 211 8 17, 0 230 300 0, 0 230 0 0
10 0 235 300 20 | 0,235,300,20 | 0 235 0 0, 0 235 300 20, 0 255 0 0
11 0 260 300 5 | 300,260,300,5 | 300 260 0 0, 0 260 300 5, 300 265 0 0
12 0 270 300 5 | 150,270,300,5 | 150 270 0 0, 0 270 300 5, 150 275 0 0
13 0 280 300 5 | 0,280,300,5 | 0 280 0 0, 0 280 300 5, 0 285 0 0
14 0 280 300 5 | 0,280,300,5 | 0 280 0 0, 0 280 300 5, 0 285 0 0
15 0 310 300 5 | 154,291,300,24 | 154 291 0 17, 0 310 300 5, 150 315 0 0
16 0 321 300 42 | 0,321,300,42 | 0 321 5 17, 0 340 300 5, 0 346 5 17)_");
}

// CSS Flexbox 9.2.3; the answers are those of Chromium
void test_wide_items_of_rows() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}.f{display:flex;width:200px;margin-bottom:5px}i{display:inline-block;width:40px;height:10px}</style>
<div class=f><div><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=f><div style="min-width:45%"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div style="min-width:45%"><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=f><div style="min-width:45%"><p><i></i><i></i><i></i><i></i><i></i><i></i><i></i></p></div><div style="min-width:45%"><p><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></p></div></div>
<div class=f><div style="max-width:150%"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div style="padding:0 2%"><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=f><div style="width:max-content"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=f>aaa bbb ccc ddd eee fff ggg hhh iii jjj kkk lll mmm nnn ooo<div><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=f><div style="width:fit-content"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=f style="flex-wrap:wrap"><div><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div><i></i><i></i></div><div><i></i></div></div>
<div class=f><div style="display:flex"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><div><i></i><i></i><i></i></div></div>
<div class=f><div style="display:grid;grid-template-columns:1fr 1fr"><div><i></i><i></i><i></i><i></i></div><div><i></i></div></div><div><i></i><i></i><i></i></div></div>
<div class=f><div><div style="width:100%"><i></i><i></i><i></i><i></i><i></i><i></i></div></div><div><i style="width:100%"></i><i></i><i></i></div></div>
<div class=f><div style="margin-right:10px"><div style="max-width:60px"><i></i><i></i></div><i></i><i></i><i></i><i></i><i></i><i></i></div><div style="flex:0 1 auto;min-width:0;overflow:hidden;white-space:nowrap">aaaaaaaa bbbbbbbbbbbbb ccccccccccccc ddddddddddddd eeeeeeeeeee</div></div>
<div class=f><div style="float:left"><table cellspacing=0 cellpadding=0><tr><td><i></i><i></i><i></i><i></i><i></i></table></div><div><i></i><i></i><i></i></div></div>
<div class=f><div style="columns:2;column-gap:10px"><i></i><i></i><i></i><i></i></div><div><i></i><i></i><i></i></div></div>
<div class=f style="justify-content:space-between">aaaaaa bbbbbb cccccc dddddd eeeeee ffff<div><i></i><i></i></div><div><i></i></div></div><div class=f style="text-align:center">aaaaaa bbbbbb cccccc dddddd<div><i></i><i></i><i></i></div>x</div><div class=f style="justify-content:flex-end">ab<div><i></i></div></div><div class=f dir=rtl>aaaaaa bbbbbb cccccc dddddd eeeeee ffff<div><i></i><i></i></div></div>)_",
        R"_((()=>{const t=document.createTreeWalker(document.body,4),o=[];while(t.nextNode()){const r=document.createRange();r.selectNode(t.currentNode);for(const b of r.getClientRects())if(b.width)o.push([b.x,b.y,b.width].map(Math.round).join(' '))}return o.join(', ')+'\n'})()+[...document.querySelectorAll('div')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 798 86, 0 818 106, 0 838 100, 0 858 102, 70 1308 522, 0 1603 111, 0 1623 106, 0 1643 75, 7 1668 111, 9 1688 106, 192 1668 8, 142 1733 18, 89 1758 111, 94 1778 106, 125 1798 75
0 DIV f 0 0 200 140
1 DIV  0 0 73.7 140
2 DIV  73.7 0 126.3 140
3 DIV f 0 145 200 160
4 DIV  0 145 90 160
5 DIV  90 145 110 160
6 DIV f 0 310 200 192
7 DIV  0 310 90 192
8 DIV  90 310 110 192
9 DIV f 0 507 200 140
10 DIV  0 507 61.1 140
11 DIV  61.1 507 138.9 140
12 DIV f 0 652 200 140
13 DIV  0 652 77.8 140
14 DIV  77.8 652 122.2 140
15 DIV f 0 797 200 80
16 DIV  112.2 797 87.8 80
17 DIV f 0 882 200 140
18 DIV  0 882 62.5 140
19 DIV  62.5 882 137.5 140
20 DIV f 0 1027 200 60
21 DIV  0 1027 200 40
22 DIV  0 1067 80 20
23 DIV  80 1067 40 20
24 DIV f 0 1092 200 60
25 DIV  0 1092 280 60
26 DIV  280 1092 40 60
27 DIV f 0 1157 200 80
28 DIV  0 1157 145.5 80
29 DIV  0 1157 72.7 80
30 DIV  72.7 1157 72.7 80
31 DIV  145.5 1157 54.5 80
32 DIV f 0 1242 200 60
33 DIV  0 1242 150 60
34 DIV  0 1242 150 40
35 DIV  150 1242 50 60
36 DIV f 0 1307 200 160
37 DIV  0 1307 59.8 160
38 DIV  0 1307 59.8 40
39 DIV  69.8 1307 130.2 160
40 DIV f 0 1472 200 60
41 DIV  0 1472 125 60
42 DIV  125 1472 75 60
43 DIV f 0 1537 200 60
44 DIV  0 1537 146.7 60
45 DIV  146.7 1537 53.3 60
46 DIV f 0 1602 200 60
47 DIV  120 1602 40 60
48 DIV  160 1602 40 60
49 DIV f 0 1667 200 60
50 DIV  124.5 1667 67.5 60
51 DIV f 0 1732 200 20
52 DIV  160 1732 40 20
53 DIV f 0 1757 200 60
54 DIV  0 1757 42 60)_");
}

// CSS Syntax 3 5.5; the answers are those of Chromium
void test_broken_sheets() {
    check_answers(__LINE__, R"_(<!doctype html><body>)_",
        R"_((()=>{const o=[],l=["a: b; } .X{color:red}", "} .X{color:red}", "; .X{color:red}", "a: b; } @media all{.X{color:red}}", "} @media all{.X{color:red}}", "a: b; .X{color:red}", "@media all{ a: b; .X{color:red}}", "@media all{ ; .X{color:red}}", "@media all{ foo; .X{color:red}}", "} .Y{} .X{color:red}", "a: b; } @media all{.X{color:red}} .X{color:red}", "@supports (display:block){a: b; } .X{color:red}", ".Y{ } } .X{color:red}", ".X{color:red;} }", "--a: {b:c} .X{color:red}", ".Y{ --a: } .X{color:red}", "@foo; .X{color:red}", "@foo } .X{color:red}", "@foo } ; .X{color:red}", "a ) .X{color:red}", ") .X{color:red}", ".Y{ ) } .X{color:red}", ".Y{ ( } .X{color:red}", ".Y{ [ } ] .X{color:red} } .X{color:red}", "@media all { } } .X{color:red}", "<!-- .X{color:red}", "--> .X{color:red}", ".Y{} --> } .X{color:red}", "@media all{ } .X{color:red}", "a: b; } } .Y{} .X{color:red}", "@media all{ .Y{} } .X{color:red}", "@media ) all{ .X{color:red}}", "@media all{ .Y{ ; } ; .X{color:red}}", "@layer a; } .X{color:red}", "@foo ( } .X{color:red}", "a ( } .X{color:red} .X{color:red}", "a [ { } ] .X{color:red} .X{color:red}", ".Y ( {} .X{color:red}", "@media all{ foo } .X{color:red}", ".X{ } color:red } .X{color:red}", ".X{ a{ } color:red }", ".X{ a; color:red }", ".X{ a{}; color:red }", ".X{ :b{} color:red }", ".X{ foo:b{} color:red }", ".X{ a; b{} color:red }"];l.forEach((t,i)=>{const s=document.createElement('style');s.textContent=t.replace(/X/g,'x');document.head.append(s);const p=document.createElement('p');p.className='x';document.body.append(p);const c=getComputedStyle(p).color;o.push(i+' '+(c==='rgb(255, 0, 0)'));s.remove();p.remove()});return o.join('\n')})())_", R"_(0 false
1 false
2 false
3 false
4 false
5 false
6 false
7 false
8 false
9 true
10 true
11 true
12 false
13 true
14 true
15 true
16 true
17 false
18 true
19 false
20 false
21 true
22 false
23 true
24 false
25 true
26 true
27 false
28 true
29 true
30 true
31 false
32 false
33 false
34 false
35 false
36 true
37 false
38 true
39 false
40 true
41 true
42 true
43 true
44 true
45 true)_");
}

// CSS Sizing 3 5.1; the answers are those of Chromium
void test_fit_content_in_narrow_boxes() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}.w{width:10px;margin-bottom:5px}.r{position:relative;height:10px}i{display:inline-block;width:40px;height:10px}.t{width:fit-content}.a{position:absolute}</style>
<div class=w><div class=t><i></i></div></div><div class=w><div class=t><i></i><i></i></div></div><div class=w style="width:60px"><div class=t><i></i><i></i></div></div><div class=w style="width:90px"><div class=t><i></i><i></i></div></div><div class="w r"><div class="a t"><i></i></div></div><div class="w r" style="width:0"><div class="a t" style="right:0"><i></i></div></div><div class="w r" style="width:50px"><div class="a t" style="left:20px"><i></i><i></i></div></div><div class="w r" style="width:50px"><div class="a t" style="left:20px;right:10px"><i></i><i></i></div></div>
<div class=w style="display:flex"><div class=t><i></i></div></div><div class=w style="display:flex"><div class=t style="flex-shrink:0"><i></i><i></i></div></div><div class=w style="display:flex;flex-direction:column"><div class=t><i></i></div></div><div class=w style="display:grid"><div class=t><i></i></div></div><div class=w><div class=t style="float:left"><i></i><i></i></div></div><div class=w style="clear:both"><span class=t style="display:inline-block"><i></i></span></div><div class=w><div class=t style="padding:0 5px;margin:0 3px"><i></i></div></div><div class=w><div class=t style="overflow:hidden"><i></i></div></div><div class=w><div class=t style="min-width:50px"><i></i></div></div><div class=w><div class=t style="max-width:20px"><i></i></div></div><div class=w><div style="max-width:fit-content;width:100px"><i></i></div></div><div class=w><div style="min-width:fit-content"><i></i></div></div>
<div class=w><table class=t><tr><td><i></i></table></div><div class=w><button class=t><i></i></button></div><div class=w style="width:50px"><div class=t style="display:flex"><i></i><i></i></div></div><div class=w style="width:50px"><div class=t style="display:grid;grid-template-columns:auto auto"><i></i><i></i></div></div><div class=w><div style="width:min-content"><i></i><i></i></div></div><div class=w><div style="width:max-content"><i></i><i></i></div></div>
<div class=w style="width:70px"><div class=t style="margin:0 auto"><i></i></div></div><div class=w><img class=t width=30 height=10></div><div class=w><div class=t style="display:list-item">a</div></div>)_",
        R"_([...document.querySelectorAll('div,table,button,span,img')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 DIV w 0 0 10 20
1 DIV t 0 0 40 20
2 DIV w 0 25 10 40
3 DIV t 0 25 40 40
4 DIV w 0 70 60 40
5 DIV t 0 70 60 40
6 DIV w 0 115 90 20
7 DIV t 0 115 80 20
8 DIV w r 0 140 10 10
9 DIV a t 0 140 40 20
10 DIV w r 0 155 0 10
11 DIV a t -40 155 40 20
12 DIV w r 0 170 50 10
13 DIV a t 20 170 40 40
14 DIV w r 0 185 50 10
15 DIV a t 20 185 40 40
16 DIV w 0 200 10 20
17 DIV t 0 200 40 20
18 DIV w 0 225 10 40
19 DIV t 0 225 40 40
20 DIV w 0 270 10 20
21 DIV t 0 270 40 20
22 DIV w 0 295 10 20
23 DIV t 0 295 40 20
24 DIV w 0 320 10 0
25 DIV t 0 320 40 40
26 DIV w 0 360 10 20
27 SPAN t 0 360 40 20
28 DIV w 0 385 10 20
29 DIV t 3 385 50 20
30 DIV w 0 410 10 20
31 DIV t 0 410 40 20
32 DIV w 0 435 10 20
33 DIV t 0 435 50 20
34 DIV w 0 460 10 20
35 DIV t 0 460 20 20
36 DIV w 0 485 10 20
37 DIV  0 485 40 20
38 DIV w 0 510 10 20
39 DIV  0 510 40 20
40 DIV w 0 535 10 26
41 TABLE t 0 535 46 26
42 DIV w 0 566 10 21
43 BUTTON t 0 566 56 21
44 DIV w 0 592 50 10
45 DIV t 0 592 80 10
46 DIV w 0 607 50 10
47 DIV t 0 607 80 10
48 DIV w 0 622 10 40
49 DIV  0 622 40 40
50 DIV w 0 667 10 20
51 DIV  0 667 80 20
52 DIV w 0 692 70 20
53 DIV t 15 692 40 20
54 DIV w 0 717 10 20
55 IMG t 0 722 30 10
56 DIV w 0 742 10 20
57 DIV t 0 742 8.9 20)_");
}

// The answers are those of Chromium
void test_content_of_low_buttons() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}div{margin-bottom:5px;height:60px}button,input{padding:0;border:0;height:40px;width:40px;vertical-align:top}i{display:inline-block;width:40px;height:40px}svg{width:40px;height:40px}</style>
<div><button><svg></svg></button></div><div><button><i></i></button></div><div><button style="line-height:60px">a<u>b</u></button></div><div><button><i style="height:60px"></i></button></div>
<div><button><i style="display:block;height:60px"></i></button></div><div><button style="display:block"><i style="display:block;height:60px"></i></button></div><div><button style="padding:5px"><i style="display:block;height:60px"></i></button></div>
<div><button style="display:flex"><i style="display:block;height:60px"></i></button></div><div><button style="display:flex;align-items:center"><i style="display:block;height:60px"></i></button></div><div><button style="display:inline-flex;align-items:center"><i style="width:60px"></i></button></div>
<div><button style="display:grid"><i style="display:block;height:60px"></i></button></div><div><button style="position:fixed;top:5px;left:5px"><svg></svg></button></div><div><button style="height:auto;min-height:20px;max-height:30px"><i></i></button></div><div><button><i style="height:20px"></i></button></div>
<div><button style="overflow:hidden"><i style="height:60px"></i></button></div><div><button style="align-content:center"><i style="height:60px"></i></button></div><div><button style="align-content:start"><i style="height:10px"></i></button></div><div><button style="align-content:end"><i style="height:60px"></i></button></div>)_",
        R"_([...document.querySelectorAll('button,button *')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('body>*').getBoundingClientRect();return i+' '+[r.x-p.x,r.y-p.y,r.width,r.height].map(v=>Math.round(v*10)/10).join(' ')}).join('\n'))_", R"_(0 0 0 40 40
1 0 0 40 40
2 0 0 40 40
3 0 0 40 40
4 0 0 40 40
5 20 22 7.4 15
6 0 0 40 40
7 0 0 40 60
8 0 0 40 40
9 0 0 40 60
10 0 0 40 40
11 0 0 40 60
12 0 0 40 40
13 5 5 40 60
14 0 0 40 40
15 0 0 40 60
16 0 0 40 40
17 0 -10 40 60
18 0 0 40 40
19 0 0 40 40
20 0 0 40 40
21 0 0 40 60
22 5 -710 40 40
23 5 -710 40 40
24 0 0 40 30
25 0 0 40 40
26 0 0 40 40
27 0 8.5 40 20
28 0 0 40 40
29 0 0 40 60
30 0 0 40 40
31 0 0 40 60
32 0 0 40 40
33 0 14.5 40 10
34 0 0 40 40
35 0 0 40 60)_");
}

// CSS 2.1 9.5; the answers are those of Chromium
void test_boxes_beside_floats() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}.c{width:300px;margin:0 0 10px 20px}.g::after{content:"";display:table;clear:both}.g>b{float:left;width:50px;height:20px;margin-bottom:24px}.x{display:flex;height:20px}.y{margin-top:-24px}u{display:inline-block;width:10px;height:10px}</style>
<div class=c><div class=g><b></b></div><div class="x y" style="width:300px"></div></div>
<div class=c><div class=g><b></b></div><div class="x y" style="width:324px;margin-left:-24px"></div></div>
<div class=c><div class=g><b></b></div><div class="x y" style="width:200px"></div></div>
<div class=c><div class=g><b></b></div><div class="x y" style="width:280px;margin-left:-24px"></div></div>
<div class=c><div class=g><b></b></div><div class="x y" style="width:250px;margin-right:-40px"></div></div>
<div class=c><div class=g><b></b></div><div class="x y" style="width:280px;margin-right:-40px"></div></div>
<div class=c><div class=g><b></b></div><div class="y" style="overflow:hidden;height:20px"></div></div>
<div class=c><div class=g><b></b></div><div class="y" style="overflow:hidden;height:20px;margin-left:-24px"></div></div>
<div class=c><div class=g><b></b></div><table class="y" style="width:300px;height:20px"><tr><td></table></div>
<div class=c><div class=g><b></b><b style="height:30px"></b></div><div class="x y" style="width:324px;margin-left:-24px"></div></div>
<div class=c><div class=g><b style="float:right"></b></div><div class="x y" style="width:324px;margin-left:-24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:324px;margin-left:-24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:274px;margin-left:-24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:250px;margin-left:-24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:250px;margin-left:24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:251px;margin-left:24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="margin-left:-24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:100px;margin:0 auto"></div></div>
<div class=c><b style="float:right;width:50px;height:20px"></b><div class="x" style="width:100px;margin:0 auto"></div></div>
<div class=c><b style="float:right;width:50px;height:20px"></b><div class="x" style="width:100px;margin:0 0 0 auto"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="margin:0 20px 0 10px"></div></div>
<div class=c><b style="float:left;width:400px;height:20px"></b><div class="x" style="width:100px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><table class="x" style="display:table;border-spacing:0;margin-left:-24px"><tr><td style="width:274px;padding:0"></table></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div style="margin-right:200px"><div class="x" style="width:100px"></div></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div style="margin-right:200px"><div class="x" style="width:50px"></div></div></div>
<div class=c><b style="float:right;width:50px;height:20px"></b><div class="x" style="width:250px;margin-left:-24px"></div></div>
<div class=c><b style="float:right;width:50px;height:20px"></b><div class="x" style="width:270px;margin-left:-24px"></div></div>
<div class=c><b style="float:right;width:50px;height:20px"></b><div class="x" style="margin-left:-24px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="margin:0 -30px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><b style="float:left;clear:left;width:150px;height:20px"></b><div class="x" style="margin:0 auto;width:150px;height:60px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="margin:0 auto 0 30px;width:50%;height:60px"></div></div>
<div class=c><b style="float:left;width:350px;height:20px"></b><div class="x" style="height:60px"></div></div>
<div class=c><b style="float:left;width:50px;height:20px"></b><div class="x" style="width:20%;margin:0 auto"></div></div>)_",
        R"_([...document.querySelectorAll('body>div>:last-child')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('body>*').getBoundingClientRect();return i+' '+[r.x-p.x,r.y-p.y,r.width,r.height].map(v=>Math.round(v*10)/10).join(' ')}).join('\n'))_", R"_(0 0 44 300 20
1 -24 44 324 20
2 50 20 200 20
3 -24 44 280 20
4 50 20 250 20
5 0 44 280 20
6 50 20 250 20
7 50 20 250 20
8 0 44 300 20
9 -24 54 324 20
10 -24 44 324 20
11 -24 20 324 20
12 -24 20 274 20
13 50 0 250 20
14 50 0 250 20
15 24 20 251 20
16 50 0 250 20
17 125 0 100 20
18 75 0 100 20
19 150 0 100 20
20 50 0 230 20
21 0 20 100 20
22 50 0 250 20
23 0 0 100 40
24 0 0 100 20
25 0 0 250 20
26 -24 20 270 20
27 0 0 250 20
28 50 0 250 20
29 150 0 150 60
30 50 0 150 60
31 350 0 0 60
32 145 0 60 20)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}.c{width:300px;margin:0 0 10px 20px;min-height:90px}b{float:left;width:50px;height:20px}b+b{clear:left;width:150px}.x{overflow:hidden}i{display:inline-block;width:40px;height:20px;vertical-align:top}</style>
<div class=c><b style="width:300px"></b><div class=x style="height:60px"></div></div>
<div class=c><b style="width:301px"></b><div class=x style="height:60px"></div></div>
<div class=c><b style="width:299.5px"></b><div class=x style="height:60px"></div></div>
<div class=c><b style="width:320px"></b><div class=x><i></i><i></i></div></div>
<div class=c><b style="width:280px"></b><div class=x><i></i><i></i></div></div>
<div class=c><b></b><b></b><div class=x style="height:60px"></div></div>
<div class=c><b></b><b></b><div class=x style="height:20px"></div></div>
<div class=c><b></b><b></b><div class=x style="height:60px;width:160px"></div></div>
<div class=c><b></b><b></b><div class=x style="height:60px;width:240px"></div></div>
<div class=c><b></b><b></b><div class=x><i></i><i></i><i></i></div></div>
<div class=c><b></b><b></b><div class=x><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><b></b><div class=x><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><b></b><div class=x style="width:120px"><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><b style="width:200px"></b><div class=x style="width:120px"><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><b style="clear:none;float:right;width:100px;height:40px"></b><div class=x style="height:60px"></div></div>
<div class=c><b></b><b style="height:10px"></b><div class=x style="height:60px;width:200px"></div></div>
<div class=c><b></b><b></b><div class=x style="height:60px;margin-left:60px"></div></div>
<div class=c><b></b><b></b><table class=x style="width:200px;border-spacing:0;height:60px"><tr><td></table></div>
<div class=c><b></b><b></b><table class=x style="border-spacing:0"><tr><td style="padding:0"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></table></div>
<div class=c><b></b><b></b><div class=x style="display:flex;flex-wrap:wrap"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><b></b><div><div class=x style="height:60px"></div></div></div>
<div class=c><b></b><b></b><div style="margin-top:10px" class=x><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div><p style="margin:0">a</p></div>
<div class=c><b></b><b></b><div class=x style="height:60px;width:270px"></div></div>
<div class=c><b></b><b style="width:280px"></b><div class=x><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><div class=x style="width:100%;height:20px"></div></div>
<div class=c><b></b><div class=x style="width:80%;height:20px"></div></div>
<div class=c><b></b><div class=x style="width:80%;padding:5px;height:20px"></div></div>
<div class=c><b></b><div class=x style="width:100%;max-width:200px;height:20px"></div></div>
<div class=c><b></b><div class=x style="width:10%;min-width:260px;height:20px"></div></div>
<div class=c><b></b><div class=x style="min-width:260px;height:20px"></div></div>
<div class=c><b style="width:290px"></b><div class=x style="padding:0 8px;height:20px"></div></div>
<div class=c><b></b><div class=x style="width:max-content"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><div class=x style="width:fit-content"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div></div>
<div class=c><b></b><img class=x style="display:block;width:100%;height:20px"></div>
<div class=c><b></b><table class=x style="width:100%;border-spacing:0;height:20px"><tr><td></table></div>)_",
        R"_([...document.querySelectorAll('.x')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('body>*').getBoundingClientRect();return i+' '+[r.x-p.x,r.y-p.y,r.width,r.height].map(v=>Math.round(v*10)/10).join(' ')}).join('\n'))_", R"_(0 300 0 0 60
1 301 0 0 60
2 299.5 0 0.5 60
3 320 0 0 40
4 280 0 20 40
5 150 0 150 60
6 50 0 250 20
7 0 40 160 60
8 0 40 240 60
9 50 0 250 20
10 50 0 250 20
11 150 0 150 60
12 150 0 120 40
13 0 40 120 40
14 50 0 150 60
15 0 30 200 60
16 150 0 150 60
17 0 40 200 60
18 150 0 150 60
19 150 0 150 60
20 150 0 150 60
21 150 0 150 60
22 0 40 270 60
23 280 0 20 140
24 0 20 300 20
25 50 0 240 20
26 50 0 250 30
27 50 0 200 20
28 0 20 260 20
29 0 20 300 20
30 0 20 300 20
31 0 20 280 20
32 50 0 250 40
33 0 20 300 20
34 0 20 300 20)_");
}

// CSS Flexbox 9.8; the answers are those of Chromium
void test_offsets_by_percentages() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;width:700px;font:16px/20px Arial}div{margin-bottom:5px}i{position:relative;top:30%;width:10px;height:10px;display:inline-block}s{position:relative;top:30%;display:block;height:10px;width:10px}span{min-width:5px}</style>
<div style="display:flex"><span>a<i></i></span></div>
<div style="display:inline-flex"><span>a<i></i></span></div>
<div style="display:flex;height:50px"><span>a<i></i></span></div>
<div style="display:flex;height:50px;align-items:start"><span>a<i></i></span></div>
<div style="display:flex;flex-wrap:wrap"><span>a<i></i></span><span style="height:40px"></span></div>
<div style="display:flex"><span>a<s></s></span><span style="height:80px"></span></div>
<div style="display:flex;flex-direction:column"><span>a<s></s></span></div>
<div style="display:flex;flex-direction:column;height:90px"><span>a<s></s></span></div>
<div style="display:flex;flex-direction:column;height:90px"><span style="flex:1">a<s></s></span></div>
<div style="display:grid"><span>a<s></s></span></div>
<div style="display:grid"><span>a<i></i></span><span style="align-self:start">a<i></i></span></div>
<div style="display:grid;height:60px"><span>a<i></i></span></div>
<div>a<i></i></div>
<div style="min-height:50px">a<i></i></div>
<div style="display:flex"><s></s></div>
<div style="display:flex;height:40px"><s></s></div>
<div style="display:grid"><s></s></div>
<div style="display:grid;grid-template-rows:40px"><s></s></div>
<div style="display:flex"><span style="display:flex">a<s></s></span></div>
<div style="display:flex"><span><span>a<i></i></span></span></div>
<div style="position:relative;height:50px"><span style="position:absolute;top:0;bottom:0">a<s></s></span></div>
<div style="position:relative;height:30px"><span style="position:absolute">a<s></s></span></div>
<table style="height:60px;border-spacing:0"><tr><td style="padding:0">a<s></s></table>
<div style="display:flex"><span>a<s style="bottom:20%;top:auto"></s></span></div>
<div style="display:flex"><s style="position:static;top:0"><s style="height:50%"></s></s></div>
<div style="display:flex;flex-direction:column;height:90px"><span>a<s style="top:0;height:50%"></s></span></div>
<div style="display:flex;flex-direction:column;height:90px"><span style="flex:none">a<s style="height:50%"></s></span></div>
<div style="display:flex;flex-direction:column"><span style="flex:none">a<s style="height:50%"></s></span></div>
<div style="display:flex;flex-direction:column;min-height:90px"><span>a<s style="height:50%"></s></span></div>
<div style="display:flex;flex-direction:column;height:90px"><s></s><s style="height:50%"></s></div>
<div style="display:flex;flex-direction:column;height:90px"><span style="display:flex"><s></s><s style="height:50%"></s></span></div>
<div style="display:grid;grid-template-rows:auto 1fr;height:90px"><s></s><s></s></div>
<div style="display:grid;grid-template-rows:20px;align-items:center"><s style="height:auto">a</s></div>)_",
        R"_([...document.querySelectorAll('i,s,span')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('body>*').getBoundingClientRect();return i+' '+[r.x-p.x,r.y-p.y,r.width,r.height].map(v=>Math.round(v*10)/10).join(' ')}).join('\n'))_", R"_(0 0 0 18.9 20
1 8.9 11 10 10
2 0 0 18.9 20
3 8.9 11 10 10
4 0 0 18.9 50
5 8.9 20 10 10
6 0 0 18.9 20
7 8.9 5 10 10
8 0 0 18.9 40
9 8.9 17 10 10
10 18.9 0 5 40
11 0 0 10 80
12 0 44 10 10
13 10 0 5 80
14 0 0 700 30
15 0 20 10 10
16 0 0 700 30
17 0 29 10 10
18 0 0 700 90
19 0 47 10 10
20 0 0 700 30
21 0 29 10 10
22 0 0 700 20
23 8.9 11 10 10
24 0 20 700 20
25 8.9 25 10 10
26 0 0 700 60
27 8.9 23 10 10
28 8.9 5 10 10
29 8.9 5 10 10
30 0 0 10 10
31 0 12 10 10
32 0 3 10 10
33 0 12 10 10
34 0 0 18.9 20
35 8.9 6 10 10
36 0 0 18.9 20
37 0 1 18.9 17
38 8.9 11 10 10
39 0 0 10 50
40 0 35 10 10
41 0 0 10 30
42 0 20 10 10
43 0 53 10 10
44 0 0 10 30
45 0 14 10 10
46 0 0 10 10
47 0 3 10 5
48 0 0 700 20
49 0 20 10 10
50 0 0 700 20
51 0 26 10 10
52 0 0 700 20
53 0 20 10 0
54 0 0 700 20
55 0 20 10 0
56 0 27 10 10
57 0 37 10 45
58 0 0 700 10
59 0 3 10 10
60 10 3 10 5
61 0 3 10 10
62 0 34 10 10
63 0 6 10 20)_");
}

// CSS Scoping 3.2.3; the answers are those of Chromium
void test_slots_in_slots() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}</style>
<div id=a></div><div id=b></div><div id=c></div><div id=d></div>
<script>
customElements.define('x-in',class extends HTMLElement{constructor(){super();this.attachShadow({mode:'open'}).innerHTML=this.getAttribute('s')}});
function mk(host,outer,inner,light){const e=document.createElement('div');e.innerHTML=light;const r=e.attachShadow({mode:'open'});r.innerHTML=outer;for(const x of r.querySelectorAll('x-in'))x.shadowRoot.innerHTML=inner;host.append(e);return e}
mk(a,'<x-in><slot name=t></slot></x-in>','<style>slot::slotted(:not(b)){display:none}</style><slot></slot>','<b slot=t>b</b><i slot=t>i</i>');
mk(b,'<style>b{color:red}</style><x-in><slot name=t></slot></x-in>','<style>::slotted(*){color:rgb(1,2,3);margin-left:5px}slot::slotted(slot){color:rgb(9,9,9);padding-left:3px}</style><slot></slot>','<b slot=t>b</b>');
mk(c,'<x-in><slot name=t><u>fallback</u></slot></x-in>','<style>::slotted(*){letter-spacing:3px}::slotted(u){display:block}</style><slot></slot>','text');
mk(d,'<x-in><slot name=t style="display:block"></slot></x-in>','<style>::slotted(*){border:2px solid;color:rgb(4,5,6)}</style><slot></slot>','<b slot=t>b</b>');
</script>)_",
        R"_((()=>{const o=[];const walk=(r,p)=>{for(const e of r.children){if(e.tagName!='STYLE'&&e.tagName!='SCRIPT'){const s=getComputedStyle(e);o.push(o.length+' '+p+e.tagName+' '+[s.display,s.color,s.marginLeft,s.paddingLeft,s.letterSpacing,s.borderTopWidth].join(' '))}if(e.shadowRoot)walk(e.shadowRoot,p+'#');walk(e,p+'.')}};walk(document.body,'');return o.join('\n')})())_", R"_(0 DIV block rgb(0, 0, 0) 0px 0px normal 0px
1 .DIV block rgb(0, 0, 0) 0px 0px normal 0px
2 .#X-IN inline rgb(0, 0, 0) 0px 0px normal 0px
3 .##SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
4 .#.SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
5 ..B inline rgb(0, 0, 0) 0px 0px normal 0px
6 ..I none rgb(0, 0, 0) 0px 0px normal 0px
7 DIV block rgb(0, 0, 0) 0px 0px normal 0px
8 .DIV block rgb(0, 0, 0) 0px 0px normal 0px
9 .#X-IN inline rgb(0, 0, 0) 0px 0px normal 0px
10 .##SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
11 .#.SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
12 ..B inline rgb(1, 2, 3) 5px 0px normal 0px
13 DIV block rgb(0, 0, 0) 0px 0px normal 0px
14 .DIV block rgb(0, 0, 0) 0px 0px normal 0px
15 .#X-IN inline rgb(0, 0, 0) 0px 0px normal 0px
16 .##SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
17 .#.SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
18 .#..U inline rgb(0, 0, 0) 0px 0px normal 0px
19 DIV block rgb(0, 0, 0) 0px 0px normal 0px
20 .DIV block rgb(0, 0, 0) 0px 0px normal 0px
21 .#X-IN inline rgb(0, 0, 0) 0px 0px normal 0px
22 .##SLOT contents rgb(0, 0, 0) 0px 0px normal 0px
23 .#.SLOT block rgb(0, 0, 0) 0px 0px normal 0px
24 ..B inline rgb(4, 5, 6) 0px 0px normal 2px)_");
}

// CSS Scoping 3.2.1; the answers are those of Chromium
void test_host_in_lists() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}</style><div id=z></div><script>
['','sm','md'].forEach((v,i)=>[':is(:host([s=md]),:host) slot::slotted(*){color:red}',':is(:host([s=md]),:host) ::slotted(*){color:red}',':where(:host) ::slotted(*){color:red}',':is(:host([s=md])) ::slotted(*){color:red}',':is(:host([s=md]),:host) p{margin:3px}',':is(:host) p{margin:3px}',':is(:host){padding:1px}',':is(:host([s=md]),.q){padding:1px}',':not(:host) p{margin:3px}',':not(:host([s=md])) p{margin:3px}',':is(:host,div) > p{margin:3px}',':is(:host([s]) div,:host) p{margin:3px}',':is(:host p){margin:3px}',':is(:host,x):hover p,:is(:host(.k),:host) p{margin:3px}',':not(:host([s=md]),.q) p{margin:3px}',':not(.q) p{margin:3px}',':not(:host(.q)){padding:1px}',':host(:is([s=md],.k)) p{margin:3px}',':is(:host) ::slotted(:is(b,i)){color:red}',':is(:host,b) slot{color:blue}',':host:is([s=md]) p{margin:3px}',':is(:host)::before{content:"a"}',':is(:host):is(:host) p{margin:3px}',':is(:host([s=md]),:host) p{color:red}:host p{color:blue}',':where(:host([s=md])) p{color:red}p{color:blue}',':is(:host([s=md]),:host) ::slotted(*){color:red}:host ::slotted(b){color:blue}'].forEach((c,n)=>{const e=document.createElement('div');e.className='t';if(v)e.setAttribute('s',v);e.innerHTML='<b>b</b>';e.attachShadow({mode:'open'}).innerHTML='<style>'+c+'</style><p>a</p><slot></slot>';z.append(e)}));
</script>)_",
        R"_([...document.querySelectorAll('.t')].map((e,i)=>{const g=x=>getComputedStyle(x),p=g(e.shadowRoot.querySelector('p')),b=g(e.firstChild);return [i,g(e).paddingTop,p.marginTop,p.color,b.color,g(e.shadowRoot.querySelector('slot')).color,getComputedStyle(e,'::before').content].join(' ')}).join('\n'))_", R"_(0 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
1 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
2 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
3 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
4 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
5 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
6 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
7 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
8 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
9 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
10 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
11 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
12 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
13 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
14 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
15 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
16 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
17 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
18 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
19 0px 16px rgb(0, 0, 0) rgb(0, 0, 255) rgb(0, 0, 255) none
20 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
21 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) "a"
22 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
23 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
24 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) rgb(0, 0, 0) none
25 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
26 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
27 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
28 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
29 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
30 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
31 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
32 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
33 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
34 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
35 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
36 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
37 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
38 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
39 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
40 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
41 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
42 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
43 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
44 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
45 0px 16px rgb(0, 0, 0) rgb(0, 0, 255) rgb(0, 0, 255) none
46 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
47 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) "a"
48 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
49 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
50 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) rgb(0, 0, 0) none
51 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
52 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
53 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
54 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
55 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
56 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
57 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
58 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
59 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
60 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
61 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
62 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
63 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
64 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
65 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
66 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
67 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
68 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
69 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
70 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none
71 0px 16px rgb(0, 0, 0) rgb(0, 0, 255) rgb(0, 0, 255) none
72 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
73 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) "a"
74 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
75 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) rgb(0, 0, 0) none
76 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) rgb(0, 0, 0) none
77 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) rgb(0, 0, 0) none)_");
}

// The boxes of 2009; the answers are those of Chromium
void test_old_boxes_with_lines() {
    check_answers(__LINE__, R"_(<!doctype html><style>.t{zoom:.5}.g::before{content:"<"}.g::after{content:">"}.p::before{content:"<";display:block}body{margin:0;font:16px/20px Arial;width:600px}.v,.h{display:-webkit-box;width:200px;margin-bottom:5px;border:1px solid}.v{-webkit-box-orient:vertical}a{display:inline-block}b{display:block}i{display:inline-block;width:30px;height:30px}</style>
<div class=v>some text <a>an inline block</a></div>
<div class=v>some text <u>inline</u> and <a>ib</a> more</div>
<div class=v>some text <b>block</b> after <u>inline</u></div>
<div class=v><u>one</u><u>two</u></div>
<div class=v><i></i><i></i></div>
<div class=v><i></i><b>b</b><i></i><i></i></div>
<div class=h>some text <a>an inline block</a></div>
<div class=h>some <u>inline</u> and <a>ib</a> more</div>
<div class=h>some text <b>block</b> after <u>inline</u></div>
<div class=h><u>one</u><u>two</u></div>
<div class=h><i></i><i></i></div>
<div class=h><i></i><b>b</b><i></i><i></i></div>
<div class=h style="display:-webkit-inline-box"><u>one</u><u>two</u> x</div>
<div class=v style="-webkit-line-clamp:2">some text <a>an inline block</a></div>
<div class=v style="-webkit-line-clamp:none">some text <a>an inline block</a></div>
<div class=h style="-webkit-box-align:center;height:60px"><u>one</u><u>two</u> x</div>
<div class=h style="-webkit-box-pack:center"><u>one</u><u>two</u> x</div>
<div class=h><u style="-webkit-box-flex:1">one</u><u>two</u> x</div>
<div class=h><u style="position:absolute">one</u><u>two</u><u style="float:left">x</u></div>
<div class=v style="-webkit-box-align:center"><img width=20 height=20>ab cd<img width=20 height=20></div>
<div style="display:flex;width:200px"><u>one</u><u>two</u> x</div>
<div class=h><u style="display:flex">one</u><u>two</u> x</div>
<div class=h><u>one</u> <u>two</u></div>
<div class=v>a<div>b</div>c</div>
<div class="v g">a <u>b</u></div>
<div class="h g"><u>b</u> c</div>
<div class="v p">a <u>b</u></div>
<div class=h><u style="-webkit-box-ordinal-group:2">one</u><b>two</b><b style="-webkit-box-ordinal-group:3">three</b>x</div>
<div class=v style="width:min-content">ab <a>cd</a></div>
<div class=h><input size=3> <button>x</button> t</div>)_",
        R"_((()=>{const o=[];const at=(e,r)=>{const p=e.closest('body>*').getBoundingClientRect();return [r.x-p.x,r.y-p.y,r.width,r.height].map(v=>Math.round(v+.01)).join(' ')};for(const d of document.querySelectorAll('body>div')){o.push(at(d,d.getBoundingClientRect())+' '+getComputedStyle(d).display);const w=document.createTreeWalker(d,5);let n;while(n=w.nextNode()){if(n.nodeType==1)o.push(' '+n.tagName+' '+at(n,n.getBoundingClientRect())+' '+getComputedStyle(n).display+(n.tagName=='U'&&n.textContent&&n.getBoundingClientRect().y<700?' '+(document.elementFromPoint(n.getBoundingClientRect().x+3,n.getBoundingClientRect().y+8)==n):''));else if(n.data.trim()){const r=document.createRange();r.selectNodeContents(n);o.push(' "'+n.data.trim().slice(0,9)+'" '+at(n.parentElement,r.getBoundingClientRect()))}}}return o.map((l,i)=>i+l.replace(/^(?! )/,' ')).join('\n')})())_", R"_(0 0 0 202 22 -webkit-box
1 "some text" 1 2 74 17
2 A 75 1 101 20 inline-block
3 "an inline" 75 2 101 17
4 0 0 202 42 -webkit-box
5 "some text" 1 2 74 17
6 U 75 2 37 17 inline true
7 "inline" 75 2 37 17
8 "and" 112 2 36 17
9 A 148 1 12 20 inline-block
10 "ib" 148 2 12 17
11 "more" 1 22 36 17
12 0 0 202 62 -webkit-box
13 "some text" 1 2 69 17
14 B 1 21 200 20 block
15 "block" 1 22 42 17
16 "after" 1 42 36 17
17 U 37 42 37 17 inline true
18 "inline" 37 42 37 17
19 0 0 202 22 -webkit-box
20 U 1 2 27 17 inline true
21 "one" 1 2 27 17
22 U 28 2 25 17 inline true
23 "two" 28 2 25 17
24 0 0 202 37 -webkit-box
25 I 1 1 30 30 inline-block
26 I 31 1 30 30 inline-block
27 0 0 202 92 -webkit-box
28 I 1 1 30 30 inline-block
29 B 1 36 200 20 block
30 "b" 1 37 10 17
31 I 1 56 30 30 inline-block
32 I 31 56 30 30 inline-block
33 0 0 202 22 -webkit-box
34 "some text" 1 2 74 17
35 A 75 1 101 20 inline-block
36 "an inline" 75 2 101 17
37 0 0 202 22 -webkit-box
38 "some" 1 2 44 17
39 U 45 2 37 17 inline true
40 "inline" 45 2 37 17
41 "and" 82 2 36 17
42 A 118 1 12 20 inline-block
43 "ib" 118 2 12 17
44 "more" 130 2 41 17
45 0 0 202 22 -webkit-box
46 "some text" 1 2 69 17
47 B 70 1 42 20 block
48 "block" 70 2 42 17
49 "after" 112 2 36 17
50 U 149 2 37 17 inline true
51 "inline" 149 2 37 17
52 0 0 202 22 -webkit-box
53 U 1 2 27 17 inline true
54 "one" 1 2 27 17
55 U 28 2 25 17 inline true
56 "two" 28 2 25 17
57 0 0 202 37 -webkit-box
58 I 1 1 30 30 inline-block
59 I 31 1 30 30 inline-block
60 0 0 202 37 -webkit-box
61 I 1 1 30 30 inline-block
62 B 31 1 10 35 block
63 "b" 31 2 10 17
64 I 41 1 30 30 inline-block
65 I 71 1 30 30 inline-block
66 0 0 202 22 -webkit-inline-box
67 U 1 2 27 17 inline true
68 "one" 1 2 27 17
69 U 28 2 25 17 inline true
70 "two" 28 2 25 17
71 "x" 53 2 12 17
72 0 0 202 22 flow-root
73 "some text" 1 2 74 17
74 A 75 1 101 20 inline-block
75 "an inline" 75 2 101 17
76 0 0 202 22 -webkit-box
77 "some text" 1 2 74 17
78 A 75 1 101 20 inline-block
79 "an inline" 75 2 101 17
80 0 0 202 62 -webkit-box
81 U 1 22 27 17 inline true
82 "one" 1 22 27 17
83 U 28 22 25 17 inline true
84 "two" 28 22 25 17
85 "x" 53 22 12 17
86 0 0 202 22 -webkit-box
87 U 69 2 27 17 inline true
88 "one" 69 2 27 17
89 U 96 2 25 17 inline true
90 "two" 96 2 25 17
91 "x" 121 2 12 17
92 0 0 202 22 -webkit-box
93 U 1 2 27 17 inline true
94 "one" 1 2 27 17
95 U 28 2 25 17 inline true
96 "two" 28 2 25 17
97 "x" 53 2 12 17
98 0 0 202 22 -webkit-box
99 U 1 1 27 20 block
100 "one" 1 2 27 17
101 U 1 2 25 17 inline
102 "two" 1 2 25 17
103 U 26 1 8 20 block
104 "x" 26 2 8 17
105 0 0 202 27 -webkit-box
106 IMG 61 1 20 20 inline
107 "ab cd" 81 7 39 17
108 IMG 121 1 20 20 inline
109 0 0 200 20 flex
110 U 0 0 27 20 block
111 "one" 0 1 27 17
112 U 27 0 25 20 block
113 "two" 27 1 25 17
114 "x" 52 1 8 17
115 0 0 202 22 -webkit-box
116 U 1 1 27 20 flex
117 "one" 1 2 27 17
118 U 28 2 25 17 inline
119 "two" 28 2 25 17
120 "x" 53 2 12 17
121 0 0 202 22 -webkit-box
122 U 1 2 27 17 inline
123 "one" 1 2 27 17
124 U 28 2 25 17 inline
125 "two" 28 2 25 17
126 0 0 202 62 -webkit-box
127 "a" 1 2 9 17
128 DIV 1 21 200 20 block
129 "b" 1 22 9 17
130 "c" 1 42 8 17
131 0 0 202 22 -webkit-box
132 "a" 10 2 13 17
133 U 24 2 9 17 inline
134 "b" 24 2 9 17
135 0 0 202 22 -webkit-box
136 U 10 2 9 17 inline
137 "b" 10 2 9 17
138 "c" 19 2 12 17
139 0 0 202 42 -webkit-box
140 "a" 1 22 13 17
141 U 14 22 9 17 inline
142 "b" 14 22 9 17
143 0 0 202 22 -webkit-box
144 U 1 2 27 17 inline
145 "one" 1 2 27 17
146 B 28 1 28 20 block
147 "two" 28 2 28 17
148 B 63 1 39 20 block
149 "three" 63 2 39 17
150 "x" 55 2 8 17
151 0 0 20 42 -webkit-box
152 "ab" 1 2 18 17
153 A 1 21 17 20 inline-block
154 "cd" 1 22 17 17
155 0 0 202 23 -webkit-box
156 INPUT 1 1 49 21 inline-block
157 BUTTON 50 1 23 21 inline-block
158 "x" 58 4 7 15
159 "t" 73 2 9 17)_");
}

// CSSOM View 6; the answers are those of Chromium
void test_rects_of_slots() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial;width:600px}</style><div id=a>some slotted text that wraps to the next line</div><div id=b>text <b>bold</b></div><div id=c>slotted</div><div id=d>slotted text</div>
<script>
a.attachShadow({mode:'open'}).innerHTML='<style>slot{display:inline}p{margin:0;width:200px;display:-webkit-box;-webkit-box-orient:vertical}</style><p><slot></slot></p>';
b.attachShadow({mode:'open'}).innerHTML='<style>slot{display:inline}p{margin:0;width:200px;display:-webkit-box;-webkit-box-orient:vertical}</style><p><slot></slot></p>';
c.attachShadow({mode:'open'}).innerHTML='<style>slot{display:inline}p{margin:0;width:200px}</style><p><slot></slot></p>';
d.attachShadow({mode:'open'}).innerHTML='<style>slot{display:inline}p{margin:0;width:200px;text-align:center}</style><p>a <slot></slot> b <slot name=x>fallback</slot></p>';
</script>)_",
        R"_([a,b,c,d].map((e,i)=>i+' '+[...e.shadowRoot.querySelectorAll('p,slot')].map(s=>{const r=s.getBoundingClientRect();return [r.x,r.y,r.width,r.height].map(v=>Math.round(v)).join(' ')+' '+(s.offsetWidth|0)}).join(' | ')).join('\n'))_", R"_(0 0 0 200 40 200 | 0 1 199 37 199
1 0 40 200 20 200 | 0 41 64 17 64
2 0 60 200 20 200 | 0 61 47 17 47
3 0 80 200 20 200 | 32 81 77 17 77 | 127 81 54 17 54)_");
}

// CSS 2.1 9.5; the answers are those of Chromium
void test_floats_without_room() {
    check_answers(__LINE__, R"_(<!doctype html><body style="margin:0"><div style="width:400px"><style>.f { float: left; width: 100px; height: 20px } .r { float: right } .t { height: 50px } .b { overflow: hidden; height: 10px }</style><div class='f t'></div><div class='f r'></div><div class='f'></div><div class=f></div><div class='f' style='width: 250px'></div><div class='f r' style='clear: left'></div><div class=b></div><div style='margin-top: 100px'><div class=f></div><div class=b style='clear: both'></div></div></div>
<div style="width:300px;position:relative;top:50px"><div class=f></div><div class=f style="width:200px"></div><div class=b style="height:15px"></div></div>
<div style="width:300px;position:relative;top:150px"><div class=f></div><div class='f r' style="width:200px"></div><div class=b style="height:15px"></div></div>
<div style="width:300px;position:relative;top:250px"><div class='f r' style="width:300px"></div><div class=b style="height:15px"></div></div>
<div style="width:300px;position:relative;top:350px"><div class='f r' style="width:200px"></div><div class=b style="height:15px;width:0"></div></div>
<div style="width:300px;position:relative;top:450px"><div class='f r' style="width:300px"></div><div class=b style="height:15px;width:0"></div></div>)_",
        R"_([...document.querySelectorAll('.f,.b')].map((e,i)=>{const r=e.getBoundingClientRect();return i+' '+[r.x,r.y,r.width,r.height].join()}).join('\n'))_", R"_(0 0,0,100,50
1 300,0,100,20
2 100,0,100,20
3 200,0,100,20
4 100,20,250,20
5 300,50,100,20
6 300,0,0,10
7 0,110,100,20
8 0,130,400,10
9 0,190,100,20
10 100,190,200,20
11 300,190,0,15
12 0,310,100,20
13 100,310,200,20
14 100,310,0,15
15 0,430,300,20
16 0,430,0,15
17 100,550,200,20
18 0,545,0,15
19 0,670,300,20
20 0,660,0,15)_");
    check_answers(__LINE__, R"_(<!doctype html><body style="margin:0"><style>.c{width:300px;margin-bottom:60px;display:flow-root;background:#eee}.f{float:left;width:100px;height:20px}.g{width:200px}.r{float:right}.b{overflow:hidden;height:15px;background:red}</style>
<div class=c><div><div class=f></div><div class="f g"></div><div class=b></div></div><div><div class=b></div></div></div>
<div class=c><div><div class=f></div><div class="f g"></div><div class=b></div></div><div class=b></div></div>
<div class=c><div><div class=f></div><div class="f g"></div><div class=b></div></div><div><div class=f></div><div class=b></div></div></div>
<div class=c><div><div class=f></div><div class="f g"></div><div class=b></div></div><div class=f></div><div class=b></div></div>
<div class=c><div><div class=f></div><div class=f></div><div class=b></div></div><div><div class=f style="width:150px"></div><div class=b></div></div></div>
<div class=c><div><div class=f></div><div class=f></div><div class=b></div></div><div class=f style="width:150px"></div><div class=b></div></div>
<div class=c><div class=f style="width:200px"></div><div class=b></div><div class=f style="width:150px"></div><div class=b></div></div>
<div class=c><div class=f style="width:200px"></div><div class=b></div><div class=f style="width:150px"></div><div class=b style="width:100px"></div></div>
<div class=c><div class=f style="width:200px"></div><div class=b></div><div class=f style="width:150px;clear:left"></div><div class=b></div></div>
<div class=c><div class=f style="width:200px"></div><div class=f style="width:150px;clear:left"></div><div class=b></div></div>
<div class=c><div class=f style="width:200px"></div><div class=f style="width:150px"></div><div class=b></div></div>
<div class=c><div class=f style="width:200px"></div><div class="f r" style="width:150px"></div><div class=b></div></div>
<div class=c><div class=f style="width:200px"></div><div><div class="f" style="width:150px"></div><div class=b></div></div></div>
<div class=c><div class=f style="width:200px"></div><div style="padding-top:1px"><div class="f" style="width:150px"></div><div class=b></div></div></div>
<div class=c><div class=f style="width:200px"></div>text<div><div class="f" style="width:150px"></div><div class=b></div></div></div>
<div class=c><div class=f style="width:200px"></div><p style="margin:5px 0;height:1px"></p><div><div class="f" style="width:150px"></div><div class=b></div></div></div>
<div class=c><div class=f style="width:200px"></div><p style="margin:5px 0;height:1px"></p><div><div class="f" style="width:150px"></div><div style="height:15px"></div></div></div>
<div class=c><div class=f style="width:200px"></div><p style="margin:5px 0;height:1px"></p><div><div class="f" style="width:150px"></div>text</div></div>
<div class=c><div class=f></div><div class="f g"></div><div class=b></div><div class=f></div><div class="f r g"></div><div class=b></div></div>
<div class=c><div class=f></div><div class="f g"></div><div class=b></div><div class="f r" style="width:300px"></div><div class=b></div></div>
<div class=c><div class=f></div><div class="f g"></div><div class=b></div><div class=f style="width:150px"></div><div class="f r" style="width:100px;height:30px"></div><div class=b style="height:60px"></div></div>
<div class=c><div class="f g"></div><div class="f r g"></div><div class=b style="height:60px"></div></div>
<div class=c><div class="f g"></div><div class="f r g"></div><div class=b style="height:60px;width:50px"></div></div>
<div class=c><div class="f g"></div><div class="f r g"></div><div class=b style="height:20px;width:50px"></div></div>)_",
        R"_([...document.querySelectorAll('.f,.b')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('.c'),q=p.getBoundingClientRect();return i+' '+[[...document.querySelectorAll('.c')].indexOf(p),e.className.replace(' ',''),r.x,r.y-q.y,r.width,r.height,'of',q.height].join(' ')}).join('\n'))_", R"_(0 0 f 0 0 100 20 of 30
1 0 fg 100 0 200 20 of 30
2 0 b 300 0 0 15 of 30
3 0 b 300 15 0 15 of 30
4 1 f 0 0 100 20 of 30
5 1 fg 100 0 200 20 of 30
6 1 b 300 0 0 15 of 30
7 1 b 300 15 0 15 of 30
8 2 f 0 0 100 20 of 40
9 2 fg 100 0 200 20 of 40
10 2 b 300 0 0 15 of 40
11 2 f 0 20 100 20 of 40
12 2 b 300 15 0 15 of 40
13 3 f 0 0 100 20 of 40
14 3 fg 100 0 200 20 of 40
15 3 b 300 0 0 15 of 40
16 3 f 0 20 100 20 of 40
17 3 b 300 15 0 15 of 40
18 4 f 0 0 100 20 of 40
19 4 f 100 0 100 20 of 40
20 4 b 200 0 100 15 of 40
21 4 f 0 20 150 20 of 40
22 4 b 200 15 100 15 of 40
23 5 f 0 0 100 20 of 40
24 5 f 100 0 100 20 of 40
25 5 b 200 0 100 15 of 40
26 5 f 0 20 150 20 of 40
27 5 b 200 15 100 15 of 40
28 6 f 0 0 200 20 of 40
29 6 b 200 0 100 15 of 40
30 6 f 0 20 150 20 of 40
31 6 b 200 15 100 15 of 40
32 7 f 0 0 200 20 of 40
33 7 b 200 0 100 15 of 40
34 7 f 0 20 150 20 of 40
35 7 b 200 15 100 15 of 40
36 8 f 0 0 200 20 of 40
37 8 b 200 0 100 15 of 40
38 8 f 0 20 150 20 of 40
39 8 b 200 15 100 15 of 40
40 9 f 0 0 200 20 of 40
41 9 f 0 20 150 20 of 40
42 9 b 200 0 100 15 of 40
43 10 f 0 0 200 20 of 40
44 10 f 0 20 150 20 of 40
45 10 b 200 0 100 15 of 40
46 11 f 0 0 200 20 of 40
47 11 fr 150 20 150 20 of 40
48 11 b 200 0 100 15 of 40
49 12 f 0 0 200 20 of 40
50 12 f 0 20 150 20 of 40
51 12 b 200 0 100 15 of 40
52 13 f 0 0 200 20 of 40
53 13 f 0 20 150 20 of 40
54 13 b 200 1 100 15 of 40
55 14 f 0 0 200 20 of 40
56 14 f 0 20 150 20 of 40
57 14 b 200 19 100 15 of 40
58 15 f 0 0 200 20 of 40
59 15 f 0 20 150 20 of 40
60 15 b 200 11 100 15 of 40
61 16 f 0 0 200 20 of 40
62 16 f 0 20 150 20 of 40
63 17 f 0 0 200 20 of 40
64 17 f 0 20 150 20 of 40
65 18 f 0 0 100 20 of 40
66 18 fg 100 0 200 20 of 40
67 18 b 300 0 0 15 of 40
68 18 f 0 20 100 20 of 40
69 18 fr g 100 20 200 20 of 40
70 18 b 100 20 0 15 of 40
71 19 f 0 0 100 20 of 40
72 19 fg 100 0 200 20 of 40
73 19 b 300 0 0 15 of 40
74 19 fr 0 20 300 20 of 40
75 19 b 0 20 0 15 of 40
76 20 f 0 0 100 20 of 80
77 20 fg 100 0 200 20 of 80
78 20 b 300 0 0 15 of 80
79 20 f 0 20 150 20 of 80
80 20 fr 200 20 100 30 of 80
81 20 b 150 20 50 60 of 80
82 21 fg 0 0 200 20 of 80
83 21 fr g 100 20 200 20 of 80
84 21 b 0 20 100 60 of 80
85 22 fg 0 0 200 20 of 80
86 22 fr g 100 20 200 20 of 80
87 22 b 0 20 50 60 of 80
88 23 fg 0 0 200 20 of 40
89 23 fr g 100 20 200 20 of 40
90 23 b 200 0 50 20 of 40)_");
}

// CSS Scoping 1 3.1; the answers are those of Chromium
void test_host_context() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}</style><div id=z class=q><div class=t></div><section class=k><div class=t></div></section><div class=t id=o></div><div class="t k"></div></div><script>
const S=[':host-context(.k) p{margin:3px}',':host-context(body) p{margin:3px}',':host-context(.q .k) p{margin:3px}',':host-context(.k){padding:1px}',':host-context(#y) p{margin:3px}',':host-context(.w) p{margin:3px}',':is(:host-context(.k)) p{margin:3px}',':host-context(.k) ::slotted(b){color:red}',':host-context(.k) p{color:red}:host p{color:blue}',':host(.k) p{color:red}:host-context(.k) p{color:blue}',':host-context(.k,.q) p{margin:3px}',':host-context(.k):hover p{margin:3px}',':host-context(slot) p{margin:3px}'];
const all=[];document.querySelectorAll('.t').forEach((h,i)=>S.forEach(c=>{const e=document.createElement('div');e.className=h.className;e.innerHTML='<b>b</b>';e.attachShadow({mode:'open'}).innerHTML='<style>'+c+'</style><p>a</p><slot></slot>';all.push(e);if(h.id=='o'){if(!h.shadowRoot)h.attachShadow({mode:'open'}).innerHTML='<div class="w"><slot></slot></div>';(all.length%2?h:h.shadowRoot.firstChild).append(e)}else h.append(e)}));
</script>)_",
        R"_((()=>{const z=document.querySelector('body>div'),o=document.querySelectorAll('.t')[0].ownerDocument.getElementById('o');const g=()=>all.map(e=>{const p=getComputedStyle(e.shadowRoot.querySelector('p'));return [getComputedStyle(e).paddingTop,p.marginTop,p.color,getComputedStyle(e.firstChild).color].join(' ')});const a=g();z.classList.add('k');const b=g();z.classList.remove('k');z.id='y';const c=g();z.id='z';o.shadowRoot.firstChild.className='';const d=g();return a.map((x,i)=>i+' '+[x,b[i],c[i],d[i]].join(' | ')).join('\n')})())_", R"_(0 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
1 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
2 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
3 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
4 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
5 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
6 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
7 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
8 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0)
9 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
10 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
11 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
12 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
13 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
14 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
15 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
16 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0)
17 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
18 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
19 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
20 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0)
21 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0)
22 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0)
23 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
24 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
25 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
26 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
27 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
28 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
29 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
30 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
31 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
32 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
33 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
34 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0)
35 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
36 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
37 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
38 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
39 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
40 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
41 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
42 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 1px 16px rgb(0, 0, 0) rgb(0, 0, 0)
43 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
44 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
45 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 3px rgb(0, 0, 0) rgb(0, 0, 0)
46 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(255, 0, 0)
47 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(255, 0, 0) rgb(0, 0, 0)
48 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 255) rgb(0, 0, 0)
49 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
50 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0)
51 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0) | 0px 16px rgb(0, 0, 0) rgb(0, 0, 0))_");
}

// CSS Anchor Positioning 1 5; the answers are those of Chromium
void test_position_try() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}section{position:relative;width:300px;height:100px;margin-bottom:10px;border:1px solid}.a{anchor-name:--a;position:absolute;width:40px;height:20px}.p{position:absolute;position-anchor:--a;width:60px;height:30px}
@position-try --right{position-area:right}@position-try --wide{position-area:bottom;width:120px;height:20px;margin-top:3px}@position-try --ins{inset:auto;left:anchor(right);top:anchor(top)}@position-try --bad{color:red;width:5px !important;position-area:left}@position-try --var{--w:33px;width:var(--w,44px);position-area:top}@position-try --r{position-area:top}@position-try --r{position-area:bottom}@position-try --auto{position-area:bottom;width:auto;justify-self:start}
@position-try --log{inset-block-start:anchor(end);inset-inline-start:anchor(start);bottom:auto;right:auto;inline-size:50%}
@media (min-width:1px){@position-try --m{position-area:right;align-self:end}}@layer x{@position-try --lay{position-area:right}}@position-try --b2{position-anchor:--b;position-area:bottom}@position-try --max{position-area:bottom;max-width:25px;min-height:28px;height:auto}
#s{--w:22px}</style>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--right"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--wide"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="bottom:anchor(top);left:anchor(left);position-try-fallbacks:--ins"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--bad"></div></section>
<section id=s><div class=a style="left:130px;bottom:0"></div><div class=p style="position-area:bottom;position-try-fallbacks:--var"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--r"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--auto">ab cd</div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="bottom:anchor(top);left:anchor(left);position-try-fallbacks:--log"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--m"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--lay"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=a style="anchor-name:--b;left:10px;top:30px"></div><div class=p style="position-area:top;position-try-fallbacks:--b2"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--max">ab cd ef</div></section>
<section><div class=a style="left:0;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--none, --right flip-inline, --right"></div></section>
<section><div class=a style="left:260px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--right, --right flip-inline"></div></section>
<section><div class=a style="left:0;bottom:0"></div><div class=p style="position-area:left;position-try-fallbacks:--wide flip-block, --right"></div></section>
<section><div class=a style="left:100px;top:30px"></div><div class=p style="position-area:top;height:10px;position-try:most-height --r, --right"></div></section>
<section><div class=a style="left:100px;top:30px"></div><div class=p style="position-area:top;height:10px;position-try-order:most-width;position-try-fallbacks:--r, --right, left"></div></section>
<section><div class=a style="left:100px;top:30px"></div><div class=p style="position-area:left;height:10px;position-try-order:most-inline-size;position-try-fallbacks:flip-inline"></div></section>
<section><div class=a style="left:100px;top:60px"></div><div class=p style="top:anchor(bottom);left:anchor(left);height:10px;position-try-order:most-block-size;position-try-fallbacks:flip-block"></div></section>
<section><div class=a style="left:100px;top:60px"></div><div class=p style="position-area:bottom;height:80px;position-try-fallbacks:--right,--r">none fits</div></section>
<section><div class=p style="left:280px;top:0;position-try-fallbacks:--abs"></div><style>@position-try --abs{left:10px;top:5px}</style></section>
<section><div class=p style="left:100px;top:0;position-try-fallbacks:--abs"></div></section>)_",
        R"_([...document.querySelectorAll('.p')].map((e,n)=>{const r=e.getBoundingClientRect(),p=e.closest('section').getBoundingClientRect(),s=getComputedStyle(e);return [n,r.x-p.x,r.y-p.y,r.width,r.height,s.width,s.marginTop,s.color,s.positionTryOrder,s.positionTryFallbacks].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 171 1 60 30 60px 0px rgb(0, 0, 0) normal --right
1 91 24 120 20 120px 3px rgb(0, 0, 0) normal --wide
2 171 1 60 30 60px 0px rgb(0, 0, 0) normal --ins
3 71 1 60 30 60px 0px rgb(0, 0, 0) normal --bad
4 140 51 22 30 22px 0px rgb(0, 0, 0) normal --var
5 121 21 60 30 60px 0px rgb(0, 0, 0) normal --r
6 1 21 39.1 30 39.1406px 0px rgb(0, 0, 0) normal --auto
7 131 21 150 30 150px 0px rgb(0, 0, 0) normal --log
8 171 71 60 30 60px 0px rgb(0, 0, 0) normal --m
9 171 1 60 30 60px 0px rgb(0, 0, 0) normal --lay
10 1 51 60 30 60px 0px rgb(0, 0, 0) normal --b2
11 138.5 21 25 60 25px 0px rgb(0, 0, 0) normal --max
12 41 1 60 30 60px 0px rgb(0, 0, 0) normal --none, --right flip-inline, --right
13 201 1 60 30 60px 0px rgb(0, 0, 0) normal --right, --right flip-inline
14 1 58 120 20 120px 0px rgb(0, 0, 0) normal --wide flip-block, --right
15 141 36 60 10 60px 0px rgb(0, 0, 0) most-height --r, --right
16 91 21 60 10 60px 0px rgb(0, 0, 0) most-width --r, --right, left
17 141 36 60 10 60px 0px rgb(0, 0, 0) most-inline-size flip-inline
18 101 51 60 10 60px 0px rgb(0, 0, 0) most-block-size flip-block
19 141 21 60 80 60px 0px rgb(0, 0, 0) normal --right, --r
20 11 6 60 30 60px 0px rgb(0, 0, 0) normal --abs
21 101 1 60 30 60px 0px rgb(0, 0, 0) normal --abs)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}section{position:relative;width:300px;height:100px;margin-bottom:10px;border:1px solid}.a{anchor-name:--a;position:absolute;width:40px;height:20px}.p{position:absolute;position-anchor:--a;width:60px;height:30px}
@position-try --right{position-area:right}@position-try --wide{position-area:bottom;width:120px;height:20px;margin-top:3px}@position-try --r{position-area:bottom}@position-try --pct{position-area:right;width:50%;height:80%}@position-try --top{top:0;left:10px}@position-try --flip-block{position-area:left}@position-try --mar{margin:4px;position-area:right}@position-try nodash{position-area:right}@position-try --Case{position-area:right}@position-try --em{position-area:right;width:2em;margin-left:1ch}@position-try --inh{position-area:right;width:inherit;height:initial}@position-try --two, --three{position-area:right}</style>
<section><div class=a style="left:100px;top:60px"></div><div class=p style="position-area:bottom;height:120px;position-try:most-height --right,--r">none</div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:flip-inline --right"></div></section>
<section><div class=a style="left:30px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--pct"><div style="width:50%;height:50%;background:red" class=i></div></div></section>
<section><div class=p style="left:280px;top:0;position-try-fallbacks:flip-inline,--top"></div></section>
<section><div class=p style="left:280px;top:90px;position-try-fallbacks:--top flip-inline"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--flip-block"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--mar flip-inline"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:nodash,--case,--Case"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--em"></div></section>
<section style="width:280px"><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--inh">text</div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--two,--three"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try:most-width --r,--right"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try:most-widthx --r"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try:--r normal"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try:normal none"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-order:most-height;position-try-fallbacks:none"></div></section>
<section id=h><div class=a style="left:130px;top:0"></div></section>
<section id=dyn><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:--late"></div></section>
<section><div class=p style="right:280px;bottom:80px;position-try-fallbacks:flip-inline flip-block"></div></section>
<section style="display:grid;grid-template-columns:100px 200px"><div class=p style="grid-column:2;left:180px;top:5px;position-try-fallbacks:--top"></div></section>
<script>
const e=document.createElement('div');e.className='host';h.append(e);e.attachShadow({mode:'open'}).innerHTML='<style>@position-try --right{position-area:left}.q{position:absolute;position-anchor:--a;width:60px;height:30px;position-area:top;position-try-fallbacks:--right}</style><div class=q></div><div class=q style="position-try-fallbacks:--wide"></div>';
</script>)_",
        R"_((()=>{const all=()=>[...document.querySelectorAll('.p,.i'),...document.querySelector('.host').shadowRoot.querySelectorAll('.q')].map((e,n)=>{const r=e.getBoundingClientRect(),p=(e.closest('section')||document.getElementById('h')).getBoundingClientRect(),s=getComputedStyle(e);return [n,r.x-p.x,r.y-p.y,r.width,r.height,s.width,s.marginTop,s.marginLeft,s.positionArea,s.positionTryOrder,s.positionTryFallbacks,s.left,s.top].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')});const a=all();const st=document.createElement('style');st.textContent='@position-try --late{position-area:right}';document.head.append(st);const b=all();const x=document.createElement('p'),o=[];for(const v of ['most-width --a','--a','most-height','--a most-width','none','flip-block flip-inline flip-start','--a --b','flip-block left']){x.style.cssText='position-try:'+v;o.push(v+' => '+(x.style.cssText||'invalid'))}return [...a,...b.filter((v,i)=>v!=a[i]).map(v=>'9'+v),...o.map((v,i)=>'200'+i+' '+v)].join('\n')})())_", R"_(0 91 81 60 120 60px 0px 0px bottom most-height --right, --r 0px 0px
1 71 1 60 30 60px 0px 0px left normal --right flip-inline 0px 0px
2 71 1 115 80 115px 0px 0px right normal --pct 0px 0px
3 71 1 57.5 40 57.5px 0px 0px none normal none auto auto
4 11 1 60 30 60px 0px 0px none normal flip-inline, --top 10px 0px
5 231 1 60 30 60px 0px 0px none normal --top flip-inline 230px 0px
6 71 1 60 30 60px 0px 0px left normal --flip-block 0px 0px
7 67 5 60 30 60px 4px 4px left normal --mar flip-inline 0px 0px
8 121 -29 60 30 60px 0px 0px top normal none 0px 0px
9 179.9 1 32 30 32px 0px 8.89844px right normal --em 0px 0px
10 121 -29 60 30 60px 0px 0px top normal --inh 0px 0px
11 121 -29 60 30 60px 0px 0px top normal --two, --three 0px 0px
12 121 21 60 30 60px 0px 0px bottom most-width --r, --right 0px 0px
13 121 -29 60 30 60px 0px 0px top normal none 0px 0px
14 121 -29 60 30 60px 0px 0px top normal none 0px 0px
15 121 -29 60 30 60px 0px 0px top normal none 0px 0px
16 121 -29 60 30 60px 0px 0px top most-height none 0px 0px
17 121 -29 60 30 60px 0px 0px top normal --late 0px 0px
18 -39 -9 60 30 60px 0px 0px none normal flip-inline flip-block -40px -10px
19 111 1 60 30 60px 0px 0px none normal --top 10px 0px
20 121 1 60 30 60px 0px 0px top normal --right 0px 0px
21 121 1 60 30 60px 0px 0px top normal --wide 0px 0px
917 171 1 60 30 60px 0px 0px right normal --late 0px 0px
2000 most-width --a => position-try: most-width --a;
2001 --a => position-try: --a;
2002 most-height => invalid
2003 --a most-width => invalid
2004 none => position-try: none;
2005 flip-block flip-inline flip-start => position-try: flip-block flip-inline flip-start;
2006 --a --b => invalid
2007 flip-block left => invalid)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}section{position:relative;width:300px;height:100px;margin-bottom:10px;border:1px solid}.a{anchor-name:--a;position:absolute;width:40px;height:20px}.p{position:absolute;position-anchor:--a;width:60px;height:30px}
@position-try --l{left:10px;top:5px;margin-left:2px}@position-try --s{position-area:top;align-self:start;margin-top:4px}</style>
<section><div class=p style="position-anchor:--no;position-area:top"></div></section>
<section><div class=p style="position-anchor:--no;position-area:bottom"></div></section>
<section><div class=p style="position-anchor:--no;position-area:left"></div></section>
<section><div class=p style="position-anchor:--no;position-area:right"></div></section>
<section><div class=p style="position-anchor:--no;position-area:center"></div></section>
<section><div class=p style="position-anchor:--no;position-area:top left"></div></section>
<section><div class=p style="position-anchor:--no;position-area:bottom right"></div></section>
<section><div class=p style="position-anchor:--no;position-area:span-all"></div></section>
<section><div class=p style="position-anchor:--no;position-area:top span-left"></div></section>
<section><div class=p style="position-anchor:--no;position-area:bottom span-right"></div></section>
<section><div class=p style="position-anchor:--no;position-area:center right"></div></section>
<section><div class=p style="position-anchor:--no;position-area:span-top left"></div></section>
<section><div class=p style="position-anchor:--no;position-area:top;width:auto;height:auto">ab</div></section>
<section><div class=p style="position-anchor:--no;position-area:right;left:5px;top:7px;margin:3px"></div></section>
<section><div class=p style="position-anchor:auto;position-area:top"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;margin-top:3px;position-try-fallbacks:flip-block"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;margin-bottom:3px;align-self:start;position-try-fallbacks:flip-block"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:left;margin:1px 2px 3px 4px;width:140px;position-try-fallbacks:flip-inline"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="left:280px;top:5px;margin-left:3px;position-try-fallbacks:flip-inline"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="left:280px;right:-40px;top:5px;position-try-fallbacks:flip-inline"></div></section>
<section><div class=a style="left:140px;top:0"></div><div class=p style="left:anchor(right);top:5px;width:150px;position-try-fallbacks:flip-inline"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="left:280px;top:5px;position-try-fallbacks:--l flip-inline"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="left:280px;top:90px;position-try-fallbacks:--l flip-inline flip-block"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top left;width:140px;position-try-fallbacks:flip-inline flip-block"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;justify-self:start;align-self:start;position-try-fallbacks:--s flip-block"></div></section>
<section><div class=a style="left:130px;top:0"></div><div class=p style="position-area:top;position-try-fallbacks:bottom"></div></section>)_",
        R"_([...document.querySelectorAll('.p')].map((e,n)=>{const r=e.getBoundingClientRect(),p=e.closest('section').getBoundingClientRect(),s=getComputedStyle(e);return [n,r.x-p.x,r.y-p.y,r.width,r.height,s.marginTop,s.marginRight,s.marginBottom,s.marginLeft,s.positionArea,s.left,s.top,s.alignSelf,s.justifySelf].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 121 1 60 30 0px 0px 0px 0px top 0px 0px auto auto
1 121 1 60 30 0px 0px 0px 0px bottom 0px 0px auto auto
2 1 36 60 30 0px 0px 0px 0px left 0px 0px auto auto
3 1 36 60 30 0px 0px 0px 0px right 0px 0px auto auto
4 1 1 60 30 0px 0px 0px 0px center 0px 0px auto auto
5 1 1 60 30 0px 0px 0px 0px left top 0px 0px auto auto
6 1 1 60 30 0px 0px 0px 0px right bottom 0px 0px auto auto
7 121 36 60 30 0px 0px 0px 0px span-all 0px 0px auto auto
8 1 1 60 30 0px 0px 0px 0px span-left top 0px 0px auto auto
9 1 1 60 30 0px 0px 0px 0px span-right bottom 0px 0px auto auto
10 1 1 60 30 0px 0px 0px 0px right center 0px 0px auto auto
11 1 1 60 30 0px 0px 0px 0px left span-top 0px 0px auto auto
12 142.1 1 17.8 20 0px 0px 0px 0px top 0px 0px auto auto
13 9 39.5 60 30 3px 3px 3px 3px right 5px 7px auto auto
14 121 1 60 30 0px 0px 0px 0px top 0px 0px auto auto
15 121 21 60 30 0px 0px 3px 0px bottom 0px 0px auto auto
16 121 71 60 30 3px 0px 0px 0px bottom 0px 0px end auto
17 -11 2 140 30 1px 2px 3px 4px left 0px 0px auto auto
18 284 6 60 30 0px 0px 0px 3px none 280px 5px auto auto
19 281 6 60 30 0px 0px 0px 0px none 280px 5px auto auto
20 181 6 150 30 0px 0px 0px 0px none 180px 5px auto auto
21 229 6 60 30 0px 2px 0px 0px none 228px 5px auto auto
22 229 66 60 30 0px 2px 0px 0px none 228px 65px auto auto
23 -9 -29 140 30 0px 0px 0px 0px left top 0px 0px auto auto
24 1 67 60 30 0px 0px 4px 0px bottom 0px 0px end start
25 121 21 60 30 0px 0px 0px 0px bottom 0px 0px auto auto)_");
}

// Percentages of an item that is stretched, even by nothing
void test_percent_height_in_items() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}.f{display:flex;width:300px;margin-bottom:5px}.g{display:grid;grid-template-columns:1fr 1fr;width:300px;margin-bottom:5px}.p{width:50px;height:60px}.i{display:inline-block;height:100%;width:20px;vertical-align:top}.b{height:100%;width:20px}.t{height:60px;width:30px}</style>
<div class=f><div class=t></div><div><span class=i></span></div></div>
<div class=f><div><span class=i></span></div><div class=t style="height:1px"></div></div>
<div class=f><div class=t></div><div><span class=i>x</span></div></div>
<div class=f><div class=t></div><div><div class=b></div></div></div>
<div class=f><div><span class=i>xy</span></div></div>
<div class=f><div><div class=b>xy</div></div></div>
<div class=g><div class=t></div><div><span class=i></span></div></div>
<div class=g><div><span class=i>x</span></div></div>
<div class=g><div><div class=b>x</div></div></div>
<div class=f style="height:50px"><div><span class=i>x</span></div></div>
<div class=f style="height:20px"><div><span class=i>x</span></div></div>
<div class=f style="height:20px"><div><span class=i></span></div></div>
<div class=f style="height:20px"><div>a<span class=i></span></div></div>
<div class=f><div>a<span class=i></span></div></div>
<div class=f><div>a<img class=i></div><div>b</div></div>
<div class=g><div>a<span class=i></span></div></div>
<div class=f><div><a><span class=i style="height:50%"></span></a>a</div></div>
<div class=f style="align-items:center"><div>a<span class=i></span></div></div>
<div class=f style="flex-direction:column;height:80px"><div style="flex:1">a<span class=i></span></div></div>
<div class=f><div style="display:flex"><div>a<span class=i></span></div></div></div>)_",
        R"_([...document.querySelectorAll('div,span,img')].map((e,n)=>{const r=e.getBoundingClientRect();return [n,e.tagName,e.className,r.x,r.y,r.width,r.height].map(v=>typeof v=='number'?+v.toFixed(1):v).join(' ')}).join('\n'))_", R"_(0 DIV f 0 0 300 60
1 DIV t 0 0 30 60
2 DIV  30 0 20 60
3 SPAN i 30 0 20 60
4 DIV f 0 65 300 20
5 DIV  0 65 20 20
6 SPAN i 0 65 20 20
7 DIV t 20 65 30 1
8 DIV f 0 90 300 60
9 DIV t 0 90 30 60
10 DIV  30 90 20 60
11 SPAN i 30 90 20 60
12 DIV f 0 155 300 60
13 DIV t 0 155 30 60
14 DIV  30 155 20 60
15 DIV b 30 155 20 60
16 DIV f 0 220 300 20
17 DIV  0 220 20 20
18 SPAN i 0 220 20 20
19 DIV f 0 245 300 20
20 DIV  0 245 20 20
21 DIV b 0 245 20 20
22 DIV g 0 270 300 60
23 DIV t 0 270 30 60
24 DIV  150 270 150 60
25 SPAN i 150 270 20 60
26 DIV g 0 335 300 20
27 DIV  0 335 150 20
28 SPAN i 0 335 20 20
29 DIV g 0 360 300 20
30 DIV  0 360 150 20
31 DIV b 0 360 20 20
32 DIV f 0 385 300 50
33 DIV  0 385 20 50
34 SPAN i 0 385 20 50
35 DIV f 0 440 300 20
36 DIV  0 440 20 20
37 SPAN i 0 440 20 20
38 DIV f 0 465 300 20
39 DIV  0 465 20 20
40 SPAN i 0 465 20 20
41 DIV f 0 490 300 20
42 DIV  0 490 28.9 20
43 SPAN i 8.9 490 20 20
44 DIV f 0 515 300 20
45 DIV  0 515 28.9 20
46 SPAN i 8.9 515 20 20
47 DIV f 0 540 300 20
48 DIV  0 540 28.9 20
49 IMG i 8.9 540 20 20
50 DIV  28.9 540 8.9 20
51 DIV g 0 565 300 20
52 DIV  0 565 150 20
53 SPAN i 8.9 565 20 20
54 DIV f 0 590 300 20
55 DIV  0 590 28.9 20
56 SPAN i 0 590 20 10
57 DIV f 0 615 300 20
58 DIV  0 615 28.9 20
59 SPAN i 8.9 615 20 0
60 DIV f 0 640 300 80
61 DIV  0 640 300 80
62 SPAN i 8.9 640 20 80
63 DIV f 0 725 300 20
64 DIV  0 725 28.9 20
65 DIV  0 725 28.9 20
66 SPAN i 8.9 725 20 20)_");
    // Each grid lays its items out twice, which must not double with each level
    std::string deep = "<!doctype html>";
    for (int i = 0; i < 24; ++i) deep += "<div style='display:grid'>";
    deep += "<div>a<span style='display:inline-block;height:100%;width:9px'></span></div>";
    check_answers(__LINE__, deep.c_str(), "'' + [document.querySelector('span').getBoundingClientRect().height, document.querySelector('div').getBoundingClientRect().height]", "19,19");
}

// CSSOM 9: used sizes of ::before and ::after, used automatic margins
void test_used_sizes() {
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}div{width:200px}
.a::before{content:"";display:block;width:50%;height:10px;padding:3px;border:1px solid;margin-left:10%}.b::before{content:"ab";display:block}.c::before{content:"ab";display:inline-block;width:25%;height:1em}.d{position:relative;height:40px}.d::after{content:"";position:absolute;left:10%;right:10px;height:50%;top:auto;bottom:0}.e::before{content:"ab";width:30px;height:9px}.f{display:flex}.f::before{content:"ab";flex:1}.g::before{content:"";display:none;width:50%}.h::after{content:"";float:left;width:10%;height:3px;box-sizing:border-box;padding:4px}.i::before{width:50%;display:block}.j span::before{content:"";position:absolute;width:100%;height:4px}.j{position:relative}.l::before{content:"";display:block;padding-top:56.25%;margin:0 auto;width:20px}.m::before{content:"ab";display:table}.n::before{content:"ab";border:1px solid;padding:2px 10%}</style>
<div class=a></div><div class=b></div><div class=c></div><div class=d></div><div class=e></div><div class=f>x</div><div class=g></div><div class=h></div><div class=i></div><div class=j><span>s</span></div><div class=l></div><div class=m></div><div class=n></div>)_",
        R"_([...document.querySelectorAll('div,span')].map((e,n)=>['::before','::after'].map(p=>{const s=getComputedStyle(e,p);return [n,e.className,p].concat('width height left right top bottom marginLeft marginRight paddingLeft paddingTop'.split(' ').map(k=>s[k])).join(' ')}).join('\n')).join('\n'))_", R"_(0 a ::before 100px 10px auto auto auto auto 20px 0px 3px 3px
0 a ::after auto auto auto auto auto auto 0px 0px 0px 0px
1 b ::before 200px 20px auto auto auto auto 0px 0px 0px 0px
1 b ::after auto auto auto auto auto auto 0px 0px 0px 0px
2 c ::before 50px 16px auto auto auto auto 0px 0px 0px 0px
2 c ::after auto auto auto auto auto auto 0px 0px 0px 0px
3 d ::before auto auto auto auto auto auto 0px 0px 0px 0px
3 d ::after 170px 20px 20px 10px 20px 0px 0px 0px 0px 0px
4 e ::before 30px 9px auto auto auto auto 0px 0px 0px 0px
4 e ::after auto auto auto auto auto auto 0px 0px 0px 0px
5 f ::before 192px 20px auto auto auto auto 0px 0px 0px 0px
5 f ::after auto auto auto auto auto auto 0px 0px 0px 0px
6 g ::before 50% auto auto auto auto auto 0px 0px 0px 0px
6 g ::after auto auto auto auto auto auto 0px 0px 0px 0px
7 h ::before auto auto auto auto auto auto 0px 0px 0px 0px
7 h ::after 20px 8px auto auto auto auto 0px 0px 4px 4px
8 i ::before 50% auto auto auto auto auto 0px 0px 0px 0px
8 i ::after auto auto auto auto auto auto 0px 0px 0px 0px
9 j ::before auto auto auto auto auto auto 0px 0px 0px 0px
9 j ::after auto auto auto auto auto auto 0px 0px 0px 0px
10  ::before 200px 4px 20px -20px 0px 16px 0px 0px 0px 0px
10  ::after auto auto auto auto auto auto 0px 0px 0px 0px
11 l ::before 20px 0px auto auto auto auto 90px 90px 0px 112.5px
11 l ::after auto auto auto auto auto auto 0px 0px 0px 0px
12 m ::before 17.7969px 20px auto auto auto auto 0px 0px 0px 0px
12 m ::after auto auto auto auto auto auto 0px 0px 0px 0px
13 n ::before auto auto auto auto auto auto 0px 0px 10% 2px
13 n ::after auto auto auto auto auto auto 0px 0px 0px 0px)_");
    check_answers(__LINE__, R"_(<!doctype html><style>body{margin:0}.w{width:200px}.w *{width:20px;height:5px}</style><div class=w><p style="margin:0 auto"></p><p style="margin:0 10px 0 auto"></p><p style="margin:3px"></p><table style="margin:0 auto"></table></div><div class=w style="display:grid;height:50px"><p style="margin:auto"></p></div><div class=w style="position:relative;height:50px"><p style="margin:auto;position:absolute;inset:0"></p></div><div class=w dir=rtl><p style="margin:0"></p></div><div class=w align=center><p style="margin:0"></p></div>)_",
        R"_([...document.querySelectorAll('p,table')].map((e,n)=>{const s=getComputedStyle(e);return [n,s.marginTop,s.marginRight,s.marginBottom,s.marginLeft].join(' ')}).join('\n'))_", R"_(0 0px 90px 0px 90px
1 0px 10px 0px 170px
2 3px 3px 3px 3px
3 0px 90px 0px 90px
4 0px 0px 0px 0px
5 22.5px 90px 22.5px 90px
6 0px 0px 0px 0px
7 0px 0px 0px 0px)_");
}

// offsetTop does not depend on how far boxes below the offsetParent are scrolled; the answers of Chromium
void test_offsets_in_scrollers() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}div.s{width:200px;height:60px;overflow:hidden}p{margin:0;height:150px;width:300px}</style>
<div class=s><p><i>a</i></p></div><div class=s style="position:relative"><p><i>a</i></p></div><div style="position:relative;padding:5px"><div class=s><p><i>a</i></p><i style="position:absolute;top:7px">x</i><i style="position:relative;top:3px">x</i><div class=s><b>b</b><p></p></div></div></div>
<hr size=10><hr size=1><hr size=2 noshade><hr size=7 color=red><hr size=0><hr size=1 noshade><hr style="height:5px">)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('.s')].forEach(s=>{s.scrollTop=30;s.scrollLeft=11}),[...document.querySelectorAll('p,i,b,hr,div')].map((e,n)=>{const c=getComputedStyle(e);return [n,e.tagName,e.offsetLeft,e.offsetTop,e.offsetHeight,c.height,c.borderTopWidth,c.borderBottomWidth,c.borderTopStyle].join(' ')}).join('\n'))_", &out, &err));
    const std::string want = R"_(0 DIV 0 0 60 60px 0px 0px none
1 P 0 0 150 150px 0px 0px none
2 I 0 1 17 auto 0px 0px none
3 DIV 0 60 60 60px 0px 0px none
4 P 0 0 150 150px 0px 0px none
5 I 0 1 17 auto 0px 0px none
6 DIV 0 120 70 60px 0px 0px none
7 DIV 5 5 60 60px 0px 0px none
8 P 5 5 150 150px 0px 0px none
9 I 5 6 17 auto 0px 0px none
10 I 5 7 20 20px 0px 0px none
11 I 5 159 17 auto 0px 0px none
12 DIV 5 175 60 60px 0px 0px none
13 B 5 176 17 auto 0px 0px none
14 P 5 195 150 150px 0px 0px none
15 HR 0 198 10 8px 1px 1px inset
16 HR 0 216 1 0px 1px 0px inset
17 HR 0 225 2 0px 1px 1px solid
18 HR 0 235 7 5px 1px 1px solid
19 HR 0 250 1 0px 1px 0px inset
20 HR 0 259 1 0px 1px 0px solid
21 HR 0 268 7 5px 1px 1px inset)_";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "offsets: %s\n  want: %s\n%s\n", out.c_str(), want.c_str(), err.c_str());
}

// Lengths, places and sizes for scripts inside of `zoom`; the answers of Chromium
void test_zoom() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><meta charset=utf-8><style>html{font-size:20px}body{margin:0;width:800px;font:16px/20px Arial}.z{zoom:.5}.z::before{content:"";display:block;width:30px;height:2rem;border:medium solid}svg.z::before{display:none}svg{display:block}td{width:40px;height:20px}.v{--z:200%;zoom:var(--z)}@property --l{syntax:"<length>";inherits:false;initial-value:0px}</style>
<div class=z style="width:10rem;height:min(50px,3em);border:medium solid;box-shadow:2px 4px 6px 8px #000;text-shadow:1px 2px 3px red;letter-spacing:2px;transform:translate(10px,20px);font-size:large;--l:2em;margin-left:var(--l);border-radius:7px;background:linear-gradient(red 3px,blue 9px)"><p style="zoom:2;margin:0">a<b style="letter-spacing:inherit">b</b></p></div>
<div class=z style="width:200px;height:80px;overflow:hidden"><div style="width:400px;height:300px"></div></div>
<svg class=z width=100 height=60><rect x=10 y=10 width=40 height=20 stroke-width=4 /></svg>
<svg class=z width=100 height=60 viewBox="0 0 50 30"><rect x=10 y=10 width=20 height=10 /></svg>
<div class=v style="width:50px;height:20px"><i style="zoom:inherit;display:block;width:10px;height:5px"></i></div>
<div style="zoom:0.25;width:80px"><div style="width:inherit;height:40px;zoom:2"></div></div>
<div style="zoom:-1;height:7px"></div><div style="zoom:reset;height:7px"></div><div style="zoom:50%;all:initial;display:block;height:10px;font-size:1em"></div>
<input type=checkbox class=z><hr class=z size=10><font size=5 class=z>f</font>
<div style="display:grid;grid:40px/40px 1fr;gap:10px;position:relative" class=z><i style="position:absolute;inset:4px;grid-column:1/2"></i></div>
<div class=z style="line-height:2;font-size:30px">l<span style="font-size:smaller">m</span></div><div class=z style="columns:2;column-rule:thick solid;column-gap:1em;text-indent:3em;outline:thin solid;outline-offset:4px">c</div>
<script>{const s=document.querySelectorAll(".z")[1];s.scrollTop=30;s.scrollLeft=11}</script>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('body *:not(script)')].map(e=>{const r=e.getBoundingClientRect(),c=getComputedStyle(e),f=v=>+(+v).toFixed(1);return [f(r.x),f(r.y),f(r.width),f(r.height),e.offsetWidth,e.offsetHeight,e.offsetLeft,e.offsetTop,e.clientWidth,e.scrollWidth,e.scrollTop,e.currentCSSZoom,c.zoom,c.fontSize,c.lineHeight,c.borderTopWidth,c.letterSpacing,c.marginLeft,c.boxShadow,c.textShadow,c.transform,c.borderRadius,c.outlineWidth,c.outlineOffset,c.columnRuleWidth,c.textIndent,c.getPropertyValue('--l'),c.gridTemplateColumns,c.backgroundImage].map(v=>v===undefined?'-':v).join(' ').replace(/( (none|0px|0|normal))+$/,'').replace(/( 0px| none)+/g,'~')}).join('\n'))_", &out, &err));
    const std::string want = R"_(23 10 102 27 204 54 36 0 200 200 0 0.5 0.5 18px 20px 2px 2px 36px rgb(0, 0, 0) 2px 4px 6px 8px rgb(255, 0, 0) 1px 2px 3px matrix(1, 0, 0, 1, 10, 20) 7px~ 36px~ linear-gradient(rgb(255, 0, 0) 3px, rgb(0, 0, 255) 9px)
24 33 100 20 100 20 0 22 100 100 0 1 2 18px 20px~ 2px~ rgb(255, 0, 0) 1px 2px 3px
36 33 13 20 13 20 12 22 0 0 0 1 1 18px 20px~ 2px~ rgb(255, 0, 0) 1px 2px 3px
0 27 100 40 200 80 0 54 200 400 30 0.5 0.5 16px 20px
-6 34 200 150 400 300 0 98 400 400 0 0.5 1 16px 20px
0 67 50 30 - - - - 100 100 0 0.5 0.5 16px 20px
5 72 20 10 - - - - 0 0 0 0.5 1 16px 20px
0 97 50 30 - - - - 100 100 0 0.5 0.5 16px 20px
10 107 20 10 - - - - 0 0 0 0.5 1 16px 20px
0 127 100 40 50 20 0 64 50 50 0 2 2 16px 20px
0 127 40 20 10 5 0 0 10 10 0 4 2 16px 20px
0 167 20 20 80 80 0 668 80 160 0 0.25 0.25 16px 20px
0 167 40 20 80 40 0 0 80 80 0 0.5 2 16px 20px
0 187 800 7 800 7 0 187 800 800 0 1 1 16px 20px
0 194 800 7 800 7 0 194 800 800 0 1 1 16px 20px
0 201 800 10 800 10 0 201 800 800 0 1 1 16px
2 219.5 6.5 6.5 13 13 4 439 13 34 0 0.5 0.5 13.3333px normal~ normal 4px
0 235 800 6 1600 12 0 470 1596 1596 0 0.5 0.5 16px 20px 2px
0 245 800 40 1600 80 0 490 0 0 0 0.5 0.5 24px 20px
0 287 800 20 1600 40 0 574 1600 1600 0 0.5 0.5 16px 20px~ normal~ 40px 1550px
2 289 16 16 32 32 4 4 32 32 0 0.5 1 16px 20px
0 307 800 52 1600 104 0 614 1600 1600 0 0.5 0.5 30px 60px
3.3 338 10.4 14 21 28 7 676 0 0 0 0.5 1 25px 50px
0 359 800 16 1600 32 0 718 1600 1600 0 0.5 0.5 16px 20px~ normal~ 2px 4px 4px 48px)_";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "zoom: %s\n  want: %s\n%s\n", out.c_str(), want.c_str(), err.c_str());
}

// The same for more kinds of boxes
void test_zoom_places() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><meta charset=utf-8><style>body{margin:0;font:16px/20px Arial}section{float:left;width:300px;height:110px;position:relative}.z{zoom:.5}p{margin:0}</style>
<section><div class=z style="width:200px;height:100px;border:4px solid;padding:10px"><p style="width:5em;height:2rem;background:#ccc;margin:10px">ab</p></div></section>
<section><div style="width:200px;height:100px"><p class=z style="width:50%;height:40px;background:#ccc">text</p></div></section>
<section><img class=z width=100 height=60></section><section><canvas class=z width=100 height=60></canvas></section>
<section><div class=z><div class=z style="width:200px;height:100px"></div></div></section><section style="line-height:30px;letter-spacing:4px"><div class=z>abc</div></section>
<section><div class=z style="position:absolute;left:40px;top:20px;width:100px;height:100px"></div></section><section><div class=z style="width:10vw;height:calc(50px + 1em)"></div></section>
<section><div class=z style="display:grid;grid:40px/40px 1fr;gap:10px;width:200px"><i></i><i></i></div></section><section><input class=z></section><section><div style="zoom:150%;width:100px;height:20px"></div></section>
<section style="font-size:20px"><div class=z style="font-size:1em;width:1em;height:2em"></div></section><section style="font-size:20px"><div class=z style="height:1em"></div></section><section><div style="zoom:normal;height:5px"></div></section><section><div style="zoom:0;height:5px"></div></section>)_", Url::parse("https://builtin.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('section > *, p, .z .z, i')].map((e,i)=>{const r=e.getBoundingClientRect(),q=e.parentNode.getBoundingClientRect(),s=getComputedStyle(e);return [i,e.tagName,(r.x-q.x).toFixed(1),(r.y-q.y).toFixed(1),r.width.toFixed(1),r.height.toFixed(1),e.offsetWidth,e.offsetHeight,e.offsetLeft,e.clientWidth,s.width,s.fontSize,s.lineHeight,s.zoom,s.marginTop,s.borderTopWidth,e.currentCSSZoom].join(' ')}).join('\n'))_", &out, &err));
    const std::string want = R"_(0 DIV 0.0 0.0 114.0 64.0 228 128 0 220 200px 16px 20px 0.5 0px 4px 0.5
1 P 12.0 12.0 40.0 16.0 80 32 24 80 80px 16px 20px 1 10px 0px 0.5
2 DIV 0.0 0.0 200.0 100.0 200 100 0 200 200px 16px 20px 1 0px 0px 1
3 P 0.0 0.0 100.0 20.0 200 40 0 200 200px 16px 20px 0.5 0px 0px 0.5
4 IMG 0.0 0.0 50.0 30.0 100 60 0 100 100px 16px 20px 0.5 0px 0px 0.5
5 CANVAS 0.0 0.0 50.0 30.0 100 60 0 100 100px 16px 20px 0.5 0px 0px 0.5
6 DIV 0.0 0.0 300.0 25.0 600 50 0 600 600px 16px 20px 0.5 0px 0px 0.5
7 DIV 0.0 0.0 50.0 25.0 200 100 0 200 200px 16px 20px 0.5 0px 0px 0.25
8 DIV 0.0 0.0 300.0 15.0 600 30 0 600 600px 16px 30px 0.5 0px 0px 0.5
9 DIV 20.0 10.0 50.0 50.0 100 100 40 100 100px 16px 20px 0.5 0px 0px 0.5
10 DIV 0.0 0.0 64.0 33.0 128 66 0 128 128px 16px 20px 0.5 0px 0px 0.5
11 DIV 0.0 0.0 100.0 20.0 200 40 0 200 200px 16px 20px 0.5 0px 0px 0.5
12 I 0.0 0.0 20.0 20.0 40 40 0 40 40px 16px 20px 1 0px 0px 0.5
13 I 25.0 0.0 75.0 20.0 150 40 50 150 150px 16px 20px 1 0px 0px 0.5
14 INPUT 0.0 7.5 92.0 10.0 184 20 0 180 176px 13.3333px normal 0.5 0px 2px 0.5
15 DIV 0.0 0.0 150.0 30.0 100 20 0 100 100px 16px 20px 1.5 0px 0px 1.5
16 DIV 0.0 0.0 10.0 20.0 20 40 0 20 20px 20px 20px 0.5 0px 0px 0.5
17 DIV 0.0 0.0 300.0 10.0 600 20 0 600 600px 20px 20px 0.5 0px 0px 0.5
18 DIV 0.0 0.0 300.0 5.0 300 5 0 300 300px 16px 20px 1 0px 0px 1
19 DIV 0.0 0.0 300.0 5.0 300 5 0 300 300px 16px 20px 1 0px 0px 1)_";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "zoomed: %s\n  want: %s\n%s\n", out.c_str(), want.c_str(), err.c_str());
}

// offsetX of events; places of boxes that stick, and scrollIntoView(), also in a zoom; the answers of Chromium
void test_places_for_scripts() {
    struct Case { const char *page, *script, *want; };
    for (const Case& c : {
             Case{R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}#p{width:100px;height:50px;padding:5px;border:3px solid;margin:10px}#q{width:40px;height:20px;border:1px solid}#r{border:4px solid;padding:2px}#t{width:50px;height:30px;border:2px solid;transform:translate(7px,5px) scale(2);transform-origin:0 0}#u{width:60px;height:40px;overflow:scroll;border:3px solid}#u div{height:200px}</style><div id=p><div id=q></div></div><div id=t></div><div style="height:60px"></div><div id=u><div id=v></div></div><svg id=w width=60 height=40 style="border:2px solid"><rect id=x x=5 y=6 width=20 height=20 /></svg>)_", R"_((()=>{const o=[];document.getElementById('u').scrollTop=15;for(const i of 'pqtuvwx'){const e=document.getElementById(i),r=e.getBoundingClientRect(),f=v=>{if(v.target===e)o.push([i,(v.clientX-r.x).toFixed(0),(v.clientY-r.y).toFixed(0),v.offsetX,v.offsetY].join(' '))};document.addEventListener('mousemove',f);
e.dispatchEvent(new MouseEvent('mousemove',{clientX:Math.round(r.x)+10,clientY:Math.round(r.y)+9,bubbles:true}));document.removeEventListener('mousemove',f)}
document.onmousemove=v=>o.push('doc '+v.offsetX);document.dispatchEvent(new MouseEvent('mousemove',{clientX:33,clientY:4}));return o.map((v,n)=>n+' '+v).join('\n')})())_", R"_(0 p 10 9 7 6
1 q 10 9 9 8
2 t 10 9 3 3
3 u 10 9 7 6
4 v 10 9 10 9
5 w 10 9 8 7
6 x 10 9 15 15
7 doc 33)_"},
             Case{R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial}#p{zoom:2;width:100px;height:50px;padding:5px;border:3px solid;margin:10px}#q{width:40px;height:20px;border:1px solid}</style><div id=p><div id=q></div></div>)_", R"_((()=>{const o=[],p=document.getElementById('p'),q=document.getElementById('q');for(const e of [p,q])e.addEventListener('mousemove',v=>o.push([v.currentTarget.id,v.target.id,v.clientX,v.clientY,v.pageX,v.offsetX,v.offsetY,v.screenX].join(' ')));
q.dispatchEvent(new MouseEvent('mousemove',{clientX:60,clientY:50,bubbles:true}));const r=q.getBoundingClientRect(),c=getComputedStyle(q),l=q.getClientRects()[0];
o.push([r.x,r.y,r.width,r.height,l.width,q.offsetWidth,q.clientWidth,q.clientLeft,q.offsetLeft,c.width,c.borderTopWidth,document.elementFromPoint(60,50).id,document.elementFromPoint(25,20).id,document.elementFromPoint(250,125)?.id].join(' '));return o.map((v,i)=>i+' '+v).join('\n')})())_", R"_(0 q q 60 50 60 22 12 0
1 p q 60 50 60 22 12 0
2 36 36 84 44 84 42 40 1 18 40px 1px q p p)_"},
             Case{R"_(<!doctype html><style>body{margin:0;font:16px/20px Arial;height:3000px}.s{width:200px;height:100px;overflow:auto;scrollbar-width:none}.s>p{margin:0;height:80px}h4{margin:0;height:20px;position:sticky;top:0}</style>
<div style="height:50px"></div>
<div class=s id=a><p>1</p><h4 id=h1>x</h4><p id=t1>2</p><h4 id=h2>y</h4><p id=t2>3</p><p>4</p></div>
<div class=s id=b style="position:relative"><p>1</p><h4 id=h3>x</h4><p id=t3>2</p><p>4</p><div class=s id=c><p>5</p><p id=t4>6</p></div><p>7</p></div>
<div class=s id=z style="zoom:.5"><p>1</p><h4 id=h5>x</h4><p id=t5>2</p><p>3</p><p>4</p></div>
<div id=m style="zoom:2;width:50px;height:30px;padding:3px"><b id=mb>m</b></div>
<h4 id=h6 style="top:7px">page</h4><div style="height:900px"></div><p id=t6>far</p>)_", R"_((()=>{const o=[],all=['a','h1','t1','h2','t2','h3','t3','c','t4','h5','t5','m','mb','h6','t6'].map(i=>document.getElementById(i)),$=i=>document.getElementById(i);
const say=w=>o.push(w+' '+all.map(e=>{const r=e.getBoundingClientRect();return [r.x,r.y,r.width,r.height].map(v=>+v.toFixed(1)).join()+'/'+e.offsetTop+','+e.offsetLeft}).join(' ')+' | '+['a','b','c','z'].map(i=>$(i).scrollTop).join()+','+scrollY);
say('0');$('a').scrollTop=90;say('1');$('b').scrollTop=60;say('2');$('t4').scrollIntoView();say('3');$('t2').scrollIntoView({block:'nearest'});say('4');$('t5').scrollIntoView({block:'center'});say('5');$('z').scrollTop=35;say('6');
scrollTo(0,500);say('7');$('a').scrollTop=$('t1').offsetTop-$('a').offsetTop;say('8');$('z').scrollTop=$('t5').offsetTop-$('z').offsetTop;say('9');$('t6').scrollIntoView();say('10');scrollTo(0,0);
return o.join('\n')})())_", R"_(0 0,50,200,100/50,0 0,130,200,20/130,0 0,150,200,80/150,0 0,230,200,20/230,0 0,250,200,80/250,0 0,230,200,20/80,0 0,250,200,80/100,0 0,410,200,100/260,0 0,490,200,80/340,0 0,290,100,10/580,0 0,300,100,40/600,0 0,300,112,72/150,0 6,308,28.5,36/154,3 0,372,1265,20/372,0 0,1308,1265,20/1308,0 | 0,0,0,0,0
1 0,50,200,100/50,0 0,50,200,20/140,0 0,60,200,80/150,0 0,140,200,20/230,0 0,160,200,80/250,0 0,230,200,20/80,0 0,250,200,80/100,0 0,410,200,100/260,0 0,490,200,80/340,0 0,290,100,10/580,0 0,300,100,40/600,0 0,300,112,72/150,0 6,308,28.5,36/154,3 0,372,1265,20/372,0 0,1308,1265,20/1308,0 | 90,0,0,0,0
2 0,50,200,100/50,0 0,50,200,20/140,0 0,60,200,80/150,0 0,140,200,20/230,0 0,160,200,80/250,0 0,170,200,20/80,0 0,190,200,80/100,0 0,350,200,100/260,0 0,430,200,80/340,0 0,290,100,10/580,0 0,300,100,40/600,0 0,300,112,72/150,0 6,308,28.5,36/154,3 0,372,1265,20/372,0 0,1308,1265,20/1308,0 | 90,60,0,0,0
3 0,-100,200,100/50,0 0,-100,200,20/140,0 0,-90,200,80/150,0 0,-10,200,20/230,0 0,10,200,80/250,0 0,0,200,20/280,0 0,-180,200,80/100,0 0,-20,200,100/260,0 0,0,200,80/340,0 0,140,100,10/580,0 0,150,100,40/600,0 0,150,112,72/150,0 6,158,28.5,36/154,3 0,222,1265,20/372,0 0,1158,1265,20/1308,0 | 90,280,60,0,150
4 0,-20,200,100/50,0 0,-20,200,20/230,0 0,-100,200,80/150,0 0,-20,200,20/230,0 0,0,200,80/250,0 0,80,200,20/280,0 0,-100,200,80/100,0 0,60,200,100/260,0 0,80,200,80/340,0 0,220,100,10/580,0 0,230,100,40/600,0 0,230,112,72/150,0 6,238,28.5,36/154,3 0,302,1265,20/372,0 0,1238,1265,20/1308,0 | 180,280,60,0,70
5 0,50,200,100/50,0 0,50,200,20/230,0 0,-30,200,80/150,0 0,50,200,20/230,0 0,70,200,80/250,0 0,150,200,20/280,0 0,-30,200,80/100,0 0,130,200,100/260,0 0,150,200,80/340,0 0,250,100,10/590,0 0,255,100,40/600,0 0,300,112,72/150,0 6,308,28.5,36/154,3 0,372,1265,20/372,0 0,1308,1265,20/1308,0 | 180,280,60,90,0
6 0,50,200,100/50,0 0,50,200,20/230,0 0,-30,200,80/150,0 0,50,200,20/230,0 0,70,200,80/250,0 0,150,200,20/280,0 0,-30,200,80/100,0 0,130,200,100/260,0 0,150,200,80/340,0 0,272,100,10/580,0 0,282,100,40/600,0 0,300,112,72/150,0 6,308,28.5,36/154,3 0,372,1265,20/372,0 0,1308,1265,20/1308,0 | 180,280,60,36,0
7 0,-450,200,100/50,0 0,-450,200,20/230,0 0,-530,200,80/150,0 0,-450,200,20/230,0 0,-430,200,80/250,0 0,-350,200,20/280,0 0,-530,200,80/100,0 0,-370,200,100/260,0 0,-350,200,80/340,0 0,-228,100,10/580,0 0,-218,100,40/600,0 0,-200,112,72/150,0 6,-192,28.5,36/154,3 0,7,1265,20/507,0 0,808,1265,20/1308,0 | 180,280,60,36,500
8 0,-450,200,100/50,0 0,-450,200,20/150,0 0,-450,200,80/150,0 0,-370,200,20/230,0 0,-350,200,80/250,0 0,-350,200,20/280,0 0,-530,200,80/100,0 0,-370,200,100/260,0 0,-350,200,80/340,0 0,-228,100,10/580,0 0,-218,100,40/600,0 0,-200,112,72/150,0 6,-192,28.5,36/154,3 0,7,1265,20/507,0 0,808,1265,20/1308,0 | 100,280,60,36,500
9 0,-450,200,100/50,0 0,-450,200,20/150,0 0,-450,200,80/150,0 0,-370,200,20/230,0 0,-350,200,80/250,0 0,-350,200,20/280,0 0,-530,200,80/100,0 0,-370,200,100/260,0 0,-350,200,80/340,0 0,-250,100,10/600,0 0,-250,100,40/600,0 0,-200,112,72/150,0 6,-192,28.5,36/154,3 0,7,1265,20/507,0 0,808,1265,20/1308,0 | 100,280,60,100,500
10 0,-1258,200,100/50,0 0,-1258,200,20/150,0 0,-1258,200,80/150,0 0,-1178,200,20/230,0 0,-1158,200,80/250,0 0,-1158,200,20/280,0 0,-1338,200,80/100,0 0,-1178,200,100/260,0 0,-1158,200,80/340,0 0,-1058,100,10/600,0 0,-1058,100,40/600,0 0,-1008,112,72/150,0 6,-1000,28.5,36/154,3 0,7,1265,20/1315,0 0,0,1265,20/1308,0 | 100,280,60,100,1308)_"},
         }) {
        Browser b(1265, 744, true);
        b.load_html(c.page, Url::parse("https://builtin.test/"));
        b.update();
        std::string out, err;
        CHECK(b.js_engine().eval(c.script, &out, &err));
        CHECK(out == c.want);
        if (out != c.want) std::fprintf(stderr, "places: %s\n  want: %s\n%s\n", out.c_str(), c.want, err.c_str());
    }
}

// Every way to change a style starts a transition; going back or hiding the element ends it
void test_transitions_on_restyle() {
    const std::string page =
        "<!doctype html><html><head><style>#t { height: 50px; opacity: 1; transition: opacity 0.4s } #t.g { opacity: .2 }"
        "#t[data-x] { opacity: .2 } .on #t { opacity: .2 } .on + p #t { opacity: .2 } #u { opacity: 1 } #u.g { opacity: .2; transition: opacity 0.4s }"
        "@keyframes k { from { opacity: 0 } to { opacity: 1 } } #u.k { animation: k 2s } .off { display: none }</style></head>"
        "<body id=b><i id=i></i><p><b id=t style='display:block'>x</b></p><div id=u>y</div></body></html>";
    auto opacity = [](Browser& b, const char* id) {
        const LayoutBox* box = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id(id)) : nullptr;
        return box ? box->style->opacity : -1.0f;
    };
    for (const char* js : {"t.className='g'", "t.classList.add('g')", "t.setAttribute('class','g')", "t.dataset.x=1", "t.style.opacity='.2'",
                           "t.setAttribute('style','display:block;opacity:.2')", "document.body.className='on'", "i.className='on'",
                           "u.className='g'"}) {
        Browser b(320, 200, true);
        b.load_html(page, Url::parse("https://trans.test/"));
        b.update();
        const char* id = js[0] == 'u' ? "u" : "t";
        bool ok = b.active_transition_count() == 0 && opacity(b, id) == 1.0f;
        ok &= b.js_engine().eval("var i=document.getElementById('i'),t=document.getElementById('t'),u=document.getElementById('u');" + std::string(js));
        b.update();
        ok &= b.active_transition_count() == 1 && opacity(b, id) == 1.0f;
        for (int k = 0; k < 4; ++k) b.tick_frame(false, 0.05f);
        ok &= opacity(b, id) > 0.3f && opacity(b, id) < 0.9f;
        for (int k = 0; k < 6; ++k) b.tick_frame(false, 0.05f);
        ok &= b.active_transition_count() == 0 && std::fabs(opacity(b, id) - 0.2f) < 0.01f;
        if (!ok) std::fprintf(stderr, "transition: %s\n", js);
        CHECK(ok);
    }

    Browser b(320, 200, true);
    b.load_html(page, Url::parse("https://trans.test/"));
    b.update();
    auto run = [&](const char* js) { CHECK(b.js_engine().eval(js)); b.update(); };
    run("var t=document.getElementById('t'),u=document.getElementById('u');t.className='g'");
    run("t.className=''"); // nothing painted in between: back at the start value
    CHECK(b.active_transition_count() == 0 && opacity(b, "t") == 1.0f);
    run("t.className='g'");
    for (int k = 0; k < 10; ++k) b.tick_frame(false, 0.05f);
    CHECK(std::fabs(opacity(b, "t") - 0.2f) < 0.01f);
    run("t.className=''"); // a removed class fades back
    CHECK(b.active_transition_count() == 1 && std::fabs(opacity(b, "t") - 0.2f) < 0.01f);
    run("document.body.dataset.y=1;t.setAttribute('title','x')"); // unrelated changes keep it running
    CHECK(b.active_transition_count() == 1);
    run("t.parentNode.className='off'");
    run("t.className='g';t.parentNode.className=''"); // shown again: starts with its new style
    CHECK(b.active_transition_count() == 0 && std::fabs(opacity(b, "t") - 0.2f) < 0.01f);

    run("u.className='k'"); // keyframes start from a class change, too
    for (int k = 0; k < 4; ++k) b.tick_frame(false, 0.05f);
    CHECK(opacity(b, "u") < 0.9f);
    run("u.className=''");
    b.tick_frame(false, 0.05f);
    CHECK(opacity(b, "u") == 1.0f);
}

// The pointer restyles for :hover at any place of a selector and in shadow trees
void test_hover_events() {
    struct Case {
        const char* css;
        const char* shadow;
        bool inside; // red wherever the pointer is in #w, not just over #a
    };
    const Case cases[] = {
        {"#a:hover + #x", nullptr, false},
        {":is(#a:hover, .no) + #x", nullptr, false},
        {"#a:not(:not(:hover)) + #x", nullptr, false},
        {"#w:has(#a:hover) #x", nullptr, false},
        {".no", "<style>:host(:hover) p{color:#f00}</style><slot></slot><p>x</p>", true},
    };
    for (const Case& c : cases) {
        Browser b(400, 300, true);
        b.load_html(std::string("<html><head><style>body{margin:0}#a,#x{display:block;height:50px}") + c.css +
                        "{color:#f00}</style></head><body><div id=w><b id=a>a</b><b id=x>x</b></div></body></html>",
                    Url::parse("http://127.0.0.1:1/"));
        if (c.shadow)
            b.js_engine().eval("document.getElementById('w').attachShadow({mode:'open'}).innerHTML='" + std::string(c.shadow) + "'");
        b.update();
        auto red = [&] {
            const Node* n = b.document()->get_element_by_id(c.shadow ? "w" : "x");
            if (c.shadow) n = n->shadow_root->children[n->shadow_root->children.size() - 1].get();
            const LayoutBox* box = b.layout_root()->find_box(n);
            return box && box->style->color == Color::rgb(255, 0, 0);
        };
        bool ok = !red();
        for (int y : {10, 60, 250}) {
            InputEvent ev{};
            ev.type = EventType::MouseMove;
            ev.x = 10;
            ev.y = y + static_cast<int>(b.chrome_height());
            b.handle_event(ev);
            b.update();
            ok &= red() == (y == 10 || (y == 60 && c.inside));
        }
        if (!ok) std::fprintf(stderr, "hover: %s %s\n", c.css, c.shadow ? c.shadow : "");
        CHECK(ok);
    }
}

// Every value of every command that the painter makes of the boxes
std::string display_text(const LayoutBox& root) {
    DisplayList dl;
    build_display_list(&root, dl);
    std::string out;
    auto num = [&](auto... v) {
        char buf[48];
        ((std::snprintf(buf, sizeof buf, " %g", static_cast<double>(v)), out += buf), ...);
    };
    auto rect = [&](const Rect& r) { num(r.x, r.y, r.w, r.h); };
    auto color = [&](Color c) { num(c.r, c.g, c.b, c.a); };
    auto radii = [&](const CornerRadii& r) { num(r.tl, r.tr, r.br, r.bl, r.tl_y, r.tr_y, r.br_y, r.bl_y); };
    auto dump = [&](const std::vector<DrawCmd>& cmds) {
        for (const DrawCmd& c : cmds) {
            num(static_cast<int>(c.op), c.radius, c.opacity, c.bt, c.br, c.bb, c.bl, static_cast<int>(c.border_style), c.blur, c.shadow_dx, c.shadow_dy,
                c.shadow_spread, c.shadow_inset, c.font_size, c.font_weight, c.font_italic, c.letter_spacing, c.lines.under, c.lines.through, c.repeat_x, c.repeat_y);
            rect(c.rect);
            rect(c.tile);
            radii(c.radii);
            for (Color k : {c.color, c.ct, c.cr, c.cb, c.cl}) color(k);
            for (float f : c.transform.v) num(f);
            if (c.image) num(c.image->width, c.image->height, std::hash<std::string_view>{}({reinterpret_cast<const char*>(c.image->rgba.data()), c.image->rgba.size()}) % 1000000);
            if (c.layer) num(c.layer->opacity, static_cast<int>(c.layer->blend), c.layer->filters.size());
            if (c.gradient) {
                num(static_cast<int>(c.gradient->kind), c.gradient->x0, c.gradient->y0, c.gradient->x1, c.gradient->y1, c.gradient->opacity);
                radii(c.gradient->radii);
                for (size_t i = 0; i < c.gradient->stops.size(); ++i) {
                    num(c.gradient->stops[i].position);
                    color(c.gradient->stops[i].color);
                }
            }
            out += " " + c.text + "\n";
        }
        out += "--\n";
    };
    color(dl.clear_color);
    dump(dl.cmds);
    for (const MovingLayer& l : dl.layers) dump(l.cmds);
    return out;
}

std::string painted_text(const LayoutBox& root) {
    std::string out = display_text(root);
    char buf[256];
    auto color = [&](Color c) {
        std::snprintf(buf, sizeof buf, " %02x%02x%02x%02x", c.r, c.g, c.b, c.a);
        out += buf;
    };
    std::vector<const LayoutBox*> work{&root};
    while (!work.empty()) {
        const LayoutBox& b = *work.back();
        work.pop_back();
        const ComputedStyle& s = b.style;
        std::snprintf(buf, sizeof buf, "%u [%g %g %g %g] op%g r%g,%g o%g sh%d,%g g%zu pe%d u%d", b.node ? b.node->id : 0u, b.border_box.x, b.border_box.y,
                      b.border_box.w, b.border_box.h, s.opacity, s.corners.get().x[0].value, s.corners.get().y[2].value, s.outline_width, !s.shadows.empty(), s.shadows.empty() ? 0.0f : s.shadows[0].blur,
                      s.bg ? s.bg->images[0].gradient.stops.size() : 0u, s.pointer_events_none, s.underline);
        out += buf;
        if (s.mask) for (const FillImage& i : s.mask->images) out += " " + i.url;
        for (Color c : {s.color, s.background, s.border_top_color, s.border_left_color, s.outline_color}) color(c);
        for (const InlineRun& r : b.inline_runs) {
            std::snprintf(buf, sizeof buf, "\n  run %u [%g %g %g %g] op%g r%g u%d l%d ", r.node ? r.node->id : 0u, r.rect.x, r.rect.y, r.rect.w, r.rect.h,
                          r.opacity, r.border_radii.tl, r.lines.under, r.lines.through);
            out += buf + r.text;
            color(r.lines.under_color);
            color(r.lines.through_color);
            color(r.color);
            color(r.background);
        }
        out += "\n";
        for (const auto& ch : b.children) work.push_back(ch.get());
    }
    return out;
}

// A restyle that moves nothing keeps the boxes, and they look as if they were laid out again
void test_repaint_without_layout() {
    const char* decls[] = {"color:#f00", "background:#0f0", "text-decoration:underline", "opacity:.5", "border-radius:4px", "box-shadow:0 0 5px #00f",
                           "outline:2px solid #f0f", "border-color:#0ff", "pointer-events:none", "background:linear-gradient(#f00,#00f)",
                           "text-decoration:line-through;color:#00f",
                           "background:#00f;mask-image:url(\"data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' width='9' height='9'><circle cx='4' cy='4' r='4'/></svg>\")",
                           "padding-left:9px", "font-size:30px", "display:none", "transform:scale(2)", "visibility:hidden"};
    const size_t n_paint = 12;
    std::string css = "body{margin:0} p i{padding:1px} div,p{border:1px solid #999} #f,#g,#jt{display:flex} #q::before{content:'x'} #w{writing-mode:vertical-rl;height:80px} #z,#k{display:contents}";
    for (size_t k = 0; k < std::size(decls); ++k) css += " .k" + std::to_string(k) + "{" + decls[k] + "}";
    Browser b(600, 500, true);
    b.load_html("<html><head><style>" + css + "</style></head><body id=y><div id=a>text <span id=s>inline <i id=i>nested</i> <b>b</b></span> tail</div>"
                "<ul><li id=l>item</li><li id=m><p>block</p></li></ul><a id=f>flex text<b>b</b></a><div id=g><p id=p>x</p></div>"
                "<table id=t><tr id=r><td id=c>cell</td></tr></table><input id=n value=v><input id=o type=checkbox checked><svg id=v width=10 height=10></svg>"
                "<div id=j0>1<span id=j>a<div>b</div>c</span>2</div><div><s id=k>d<p>e</p>f</s></div><div id=e style='display:table'>g<em id=d>h <b>i</b></em>j</div>"
                "<div id=q>pseudo</div><div id=h>light</div><button id=u>btn</button><div id=w>vert</div><p style='width:60px'>w <b>o <i id=ii>several lines of <u>text</u> here</i></b> r</p><s id=z>contents <u id=x>u</u></s><div id=jt>two texts<b>b</b></div></body></html>",
                Url::parse("http://127.0.0.1:1/"));
    CHECK(b.js_engine().eval("document.getElementById('h').attachShadow({mode:'open'}).innerHTML='<p>in shadow</p><slot></slot>'; document.getElementById('jt').firstChild.splitText(4)"));
    b.update();
    Document& d = *b.document()->root->owner_doc;
    const std::string_view plain = " a i ii p r c u j0 j "; // nothing here may force a layout
    const char* ids[] = {"y", "a", "s", "i", "ii", "l", "m", "f", "g", "p", "t", "r", "c", "n", "o", "v", "q", "h", "u", "w", "z", "x", "j0", "j", "k", "e", "d", "jt"};
    size_t n_kept = 0;
    // Whether the boxes were kept; `same` tells if they look like those of a complete layout
    auto change = [&](const char* id, const std::string& cls, bool& same) {
        auto order = [&]() -> uint32_t& { return const_cast<LayoutBox*>(b.layout_root())->dom_order; };
        const uint32_t was = std::exchange(order(), ~0u); // new boxes may get the address of the old ones
        Node* n = d.get_element_by_id(id);
        n->set_attr("class", cls);
        mark_attr_mutated(&d, n, "class");
        b.update();
        const bool kept = order() == ~0u;
        if (kept) order() = was;
        const std::string got = painted_text(*b.layout_root());
        d.dirty_layout = true;
        b.update();
        same = got == painted_text(*b.layout_root());
        n_kept += kept;
        return kept;
    };
    for (const char* id : ids) {
        for (size_t k = 0; k < std::size(decls); ++k) {
            for (const std::string& cls : {"k" + std::to_string(k), std::string()}) {
                bool ok = false;
                const bool kept = change(id, cls, ok);
                if (k >= n_paint && plain.find(" " + std::string(id) + " ") != std::string_view::npos) ok &= !kept;
                const bool new_box = k == 1 && std::string_view(id) == "i"; // for the background
                if (k < 3 && !new_box && plain.find(" " + std::string(id) + " ") != std::string_view::npos) ok &= kept;
                if (!ok) std::fprintf(stderr, "repaint: #%s {%s} '%s' kept=%d\n", id, decls[k], cls.c_str(), kept);
                CHECK(ok);
            }
        }
    }
    // Several changes on top of each other, in nested elements
    std::mt19937 rng(7);
    n_kept = 0;
    for (int step = 0; step < 600; ++step) {
        std::string cls;
        for (size_t k = 0; k < std::size(decls); ++k)
            if (rng() % (k < n_paint ? 5 : 60) == 0) cls += "k" + std::to_string(k) + " ";
        const char* id = ids[rng() % std::size(ids)];
        bool same = false;
        const bool kept = change(id, cls, same);
        if (!same) std::fprintf(stderr, "repaint: step %d #%s '%s' kept=%d\n", step, id, cls.c_str(), kept);
        CHECK(same);
    }
    CHECK(n_kept > 100);
}

// A label never wraps in a box that takes its width from the label
void test_shrink_to_fit_labels() {
    const char* const labels[] = {"Log in", "Sign in", "Start building", "Create a free account"};
    std::string page = "<!doctype html><style>body{margin:0;font-family:sans-serif}ul{display:flex;margin:0;padding:0}li{display:block;margin:0}"
                       "a{display:inline-flex;line-height:20px;gap:4px}</style>";
    int count = 0;
    for (int size = 11; size < 24; ++size)
        for (const char* pad : {"0", "0 12px", "0 13.3px"})
            for (const char* label : labels)
                page += "<ul><li><a id=a" + std::to_string(count++) + " style='font-size:" + std::to_string(size) + "px;padding:" + pad + "'>" + label + "</a></li></ul>";
    Browser b(1280, 800, true);
    b.load_html(page, Url::parse("https://labels.test/"));
    b.update();
    int wrapped = 0;
    for (int i = 0; i < count; ++i) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id("a" + std::to_string(i)));
        wrapped += !box || box->border_box.h > 30.0f;
    }
    CHECK(wrapped == 0);

    // A row is as wide as its items at every level, so none of them has to shrink
    b.load_html("<!doctype html><style>body{margin:0;font-family:sans-serif}.row{display:flex;justify-content:flex-end}.row>div{display:flex;flex-shrink:0}"
                "a{display:inline-flex}span{white-space:nowrap}</style><div class=row><div id=in><p><a><span>Help</span></a></p><p><a><span>Sign up</span></a></p>"
                "<p id=last><a>Log in</a></p></div></div><div style='position:absolute' id=abs> Two words <b> and more </b> </div>",
                Url::parse("https://labels.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("last").h < 30.0f);
    CHECK(std::fabs(rect("last").x + rect("last").w - rect("in").x - rect("in").w) < 0.1f);
    CHECK(rect("abs").h < 30.0f);

    // Empty items have their gap, preserved spaces their width
    b.load_html("<!doctype html><style>body{margin:0;font-family:sans-serif;width:1000px}.row{display:flex}.row div{display:flex;gap:20px}</style>"
                "<div class=row><div id=gap><b>In The Lab</b><i></i></div></div>"
                "<div class=row style='white-space:pre-wrap'><div id=pre><b>Sign up</b>  It's   free   </div></div>"
                "<div class=row><div><b style='letter-spacing:3px' id=ls>In a new lab</b></div></div>"
                "<div class=row><div><b style='letter-spacing:-2px' id=neg>In a new lab</b></div></div>"
                "<div style='width:40px;text-wrap:nowrap' id=wrap>It is free</div>"
                "<div style='width:40px;white-space:preserve nowrap' id=keep>It is  free</div>", Url::parse("https://labels.test/"));
    b.update();
    CHECK(rect("gap").h < 30.0f && rect("pre").h < 30.0f && rect("wrap").h < 30.0f && rect("keep").h < 30.0f && rect("ls").h < 30.0f && rect("neg").h < 30.0f);
}

// Controls shrink to their content and center it; boxes that stretch take their content along
void test_controls_and_stretching() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>
        body { margin: 0; font: 16px/20px sans-serif }
        button, input, select { border: 0; padding: 0; margin: 0; font: inherit }
        button { height: 60px } button div { height: 20px }
        .row { display: flex } .tall { height: 100px; width: 10px }
        .in { width: 20px; height: 20px }
        </style>
        <button id=block style="display:block"><div id=t1>Label</div></button>
        <button id=flex style="display:flex;align-items:center;height:auto;min-height:60px"><div id=t2>Label</div></button>
        <button id=wide style="display:block;width:100%"><div id=t3>Label</div></button>
        <input id=field value=Text style="display:block;height:60px">
        <select id=sel style="display:block;height:60px"><option>One<option>A much longer option</select>
        <select id=sel1 style="display:block"><option>One</select>
        <a id=min style="display:inline-flex;align-items:center;min-height:48px"><i id=t4 style="display:block">Label</i></a>
        <div class=row><div class=tall></div>
            <div id=s1 style="display:flex;align-items:center"><div class=in id=t5></div></div>
            <div style="display:flex;align-items:stretch"><div style="display:flex;align-items:flex-end"><div class=in id=t6></div></div></div>
            <div style="display:flex;flex-direction:column;justify-content:center"><div class=in id=t7></div></div>
            <div style="display:flex;flex-direction:column"><div style="flex:1" id=t8></div><div class=in></div></div>
            <div style="display:grid;align-items:center"><div class=in id=t9></div></div>
            <button style="height:auto"><div id=t10>Label</div></button></div>
        <div style="display:grid;grid-template-columns:20px 100px"><div class=tall></div>
            <div style="display:flex;align-items:center"><div class=in id=t11></div></div></div>
        <div style="display:flex;height:40px;align-items:center"><div id=t12 style="height:60px;width:10px"></div></div>
        )", Url::parse("https://controls.test/"));
    b.update();
    auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id)); };
    auto rel_y = [&](const char* id) { // to the parent
        const Node* n = b.document()->get_element_by_id(id);
        return b.layout_root()->find_box(n)->border_box.y - b.layout_root()->find_box(n->parent)->border_box.y;
    };
    CHECK(box("block")->border_box.w < 60.0f && box("flex")->border_box.w < 60.0f);
    CHECK(box("wide")->border_box.w == 800.0f);
    CHECK(rel_y("t1") == 20.0f && rel_y("t2") == 20.0f && rel_y("t3") == 20.0f);
    CHECK(box("field")->border_box.w < 300.0f && box("sel")->border_box.w < 300.0f);
    CHECK(box("sel1")->border_box.w < box("sel")->border_box.w - 60.0f);
    for (const char* id : {"field", "sel"}) {
        const LayoutBox* c = box(id);
        CHECK(c->border_box.h == 60.0f && !c->inline_runs.empty() && std::fabs(c->inline_runs[0].rect.y - c->border_box.y - 20.0f) <= 1.0f);
    }
    CHECK(box("min")->border_box.h == 48.0f && rel_y("t4") == 14.0f);
    CHECK(box("s1")->border_box.h == 100.0f && rel_y("t5") == 40.0f && rel_y("t6") == 80.0f && rel_y("t7") == 40.0f);
    CHECK(box("t8")->border_box.h == 80.0f);
    CHECK(rel_y("t9") == 40.0f && rel_y("t10") == 40.0f && rel_y("t11") == 40.0f);
    CHECK(rel_y("t12") == -10.0f);
}

// Tables shrink to their content, honor heights, spans, captions and the alignment of blocks
void test_tables() {
    Browser b(1000, 800, true);
    auto load = [&](const std::string& html) { b.load_html(html, Url::parse("https://tables.test/")); b.update(); };
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    auto style = [&](const char* id) { return *b.layout_root()->find_box(b.document()->get_element_by_id(id))->style; };
    const std::string head = "<!doctype html><style>body{margin:0;font:16px/20px sans-serif}td,th{padding:0}table{border-spacing:0}"
                             ".b{width:100px;height:20px}</style>";
    load(head + R"(
        <table id=shrink><tr><td><div class=b></div><td id=c2><div class=b></div></table>
        <table id=mid style="margin:0 auto"><tr><td><div class=b></div></table>
        <center id=cen><table id=ct><tr><td id=ctd>x</table><div style="width:200px" id=cd></div></center>
        <div align=right><table width="50%" id=rt><tr><td>x</table></div>
        <table id=high height=300><tr style="height:50px"><td><tr id=r2><td id=low valign=bottom><div class=b id=lowb></div></table>
        <table id=wide width=600><tr><td width=100 id=w1>a<td width="50%" id=w2>b<td id=w3>c</table>
        <table id=pct><tr><td width="50%"><div class=b></div><td><div class=b style="width:50px"></div></table>
        <table id=small style="width:10px"><tr><td><div class=b></div></table>)");
    CHECK(rect("shrink").w == 200.0f && rect("c2").x == 100.0f);
    CHECK(rect("mid").x == 450.0f);
    CHECK(rect("ct").w < 50.0f && std::fabs(rect("ct").x + rect("ct").w * 0.5f - 500.0f) < 1.0f && rect("cd").x == 400.0f);
    CHECK(style("cen").text_align == TextAlign::Center && style("ctd").text_align == TextAlign::Start);
    CHECK(rect("rt").w == 500.0f && rect("rt").x == 500.0f);
    CHECK(rect("high").h == 300.0f && rect("low").h == 250.0f && rect("lowb").y == rect("high").y + 280.0f);
    CHECK(rect("wide").w == 600.0f && rect("w1").w == 100.0f && rect("w2").w == 300.0f && std::fabs(rect("w3").w - 200.0f) < 0.01f);
    CHECK(rect("pct").w == 200.0f && rect("small").w == 100.0f);

    load(head + R"(
        <table id=t><caption id=cap><div class=b></div></caption>
        <tr><td rowspan=2 id=a><div class=b style="height:100px"></div><td id=b><div class=b></div>
        <tr><td id=c><div class=b></div>
        <tr><td colspan=2 id=d><div class=b style="width:300px"></div></table><p id=after style="margin:0">x
        <table id=gaps style="border-spacing:10px"><tr><td id=g1><div class=b></div><td id=g2><div class=b></div></table>
        <table id=coll style="border-collapse:collapse"><tr><td style="border:1px solid" id=k1><div class=b></div><td style="border:1px solid" id=k2><div class=b></div></table>
        <table id=fix style="table-layout:fixed;width:300px"><tr><td width=50 id=f1><td id=f2><div class=b style="width:400px"></div></table>
        <div id=loose><div style="display:table-cell" id=l1><div class=b></div></div><div style="display:table-cell" id=l2><div class=b style="height:40px"></div></div></div>
        <table style="display:block"><tr><td id=o1><div class=b></div><td id=o2>x</table>)");
    CHECK(rect("t").w == 300.0f && rect("cap").w == 300.0f && rect("cap").y + rect("cap").h == rect("t").y);
    CHECK(rect("a").h == 100.0f && rect("b").h == 50.0f && rect("c").y == rect("b").y + 50.0f && rect("c").x == rect("b").x);
    CHECK(rect("d").w == 300.0f && rect("d").y == rect("a").y + 100.0f && rect("after").y == rect("d").y + 20.0f);
    CHECK(rect("gaps").w == 230.0f && rect("g1").x == 10.0f && rect("g2").x == 120.0f);
    CHECK(rect("coll").w == 203.0f && rect("k2").x == 101.0f);
    CHECK(rect("fix").w == 300.0f && rect("f1").w == 50.0f && rect("f2").w == 250.0f);
    CHECK(rect("loose").h == 40.0f && rect("l1").h == 40.0f && rect("l2").x == 100.0f && rect("o2").x == 100.0f);

    // Quirks mode: tables do not inherit the font
    const std::string font = "<body style='font-size:30px;text-align:center'><table><tr><td id=q>x</table>";
    load(font);
    CHECK(style("q").font_size == 16.0f && style("q").text_align == TextAlign::Start);
    load("<!DOCTYPE HTML PUBLIC \"-//W3C//DTD HTML 4.01 Transitional//EN\" \"http://www.w3.org/TR/html4/loose.dtd\">" + font);
    CHECK(style("q").font_size == 30.0f && style("q").text_align == TextAlign::Center);
}

// An outline is a frame around the box; the one of a focused element is a rule that pages can change
void test_outline_and_focus() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>div { width: 50px; height: 20px } button:focus-visible { color: lime } button:focus { background: red }
        .none:focus { outline: none }</style><div id=o style="outline:3px dashed blue;outline-offset:2px"></div>
        <div id=n style="outline-width:3px"></div><div id=p style="position:absolute;left:300px;top:300px;width:30px;outline:3px solid blue;outline-offset:2px"></div><button id=b>b</button><input id=i><input id=x class=none>)", Url::parse("https://focus.test/"));
    b.update();
    auto node = [&](const char* id) { return b.document()->get_element_by_id(id); };
    auto frames = [&](const char* id, float grow) {
        DisplayList dl;
        build_display_list(b.layout_root(), dl, false);
        const Rect r = b.layout_root()->find_box(node(id))->border_box;
        return std::count_if(dl.cmds.begin(), dl.cmds.end(), [&](const DrawCmd& c) {
            return c.op == DrawOp::BorderRect && std::fabs(c.rect.x - (r.x - grow)) < 0.01f && std::fabs(c.rect.w - (r.w + 2 * grow)) < 0.01f; });
    };
    CHECK(frames("o", 5.0f) == 1 && frames("n", 3.0f) == 0 && frames("p", 5.0f) == 1);
    const Color lime = Color::rgb(0, 255, 0);
    auto color = [&](const char* id) { return b.layout_root()->find_box(node(id))->style->color; };
    auto focus = [&](const char* id) {
        b.js_engine().eval(std::string("document.getElementById('") + id + "').focus()");
        b.update();
    };
    focus("b");
    CHECK(color("b") == lime && frames("b", 2.0f) == 1);
    b.js_engine().eval("document.activeElement.blur()");
    InputEvent down{};
    down.type = EventType::MouseDown;
    const Rect at = b.layout_root()->find_box(node("b"))->border_box;
    down.x = static_cast<int>(at.x + at.w * 0.5f);
    down.y = static_cast<int>(at.y + b.chrome_height() + at.h * 0.5f);
    down.buttons_mask = 1;
    b.handle_event(down);
    b.update();
    CHECK(!(color("b") == lime) && b.layout_root()->find_box(node("b"))->style->background == Color::rgb(255, 0, 0) && frames("b", 2.0f) == 0);
    focus("i"); // text is typed there, so that it shows
    CHECK(frames("i", 2.0f) == 1);
    focus("x");
    CHECK(frames("x", 2.0f) == 0 && frames("i", 2.0f) == 0);
}

// The built-in style sheet follows "Rendering" of the HTML standard, with the rules of quirks mode apart
void test_builtin_sheet() {
    static constexpr const char* kPage = R"(<body><h1 id=h1>x</h1><h2 id=h2>x</h2><h5 id=h5>x</h5><ul id=ul><li><ol id=ol><li>x</ol></ul>
        <blockquote id=bq>x</blockquote><form id=fo>x</form><a id=a>x</a><a id=l href="#">x</a><b style="font-weight:500"><b id=bb>x</b></b>
        <button id=bu>x</button><input id=in><input id=ch type=checkbox><input id=cw type=checkbox style="width:30px;height:20px"><textarea id=ta></textarea>
        <dialog id=dl>x</dialog><dialog id=dn style="display:block">x</dialog><div id=po popover style="color:red">x</div>
        <details id=de><summary id=su>s</summary><p id=dp style="display:flex">x</p></details>)";
    const auto answer = [](Browser& b, const std::string& js) {
        std::string out, err;
        b.js_engine().eval(js, &out, &err);
        b.update();
        return out;
    };
    const std::string values = "['h1','h2','h5','ul','ol','bq','fo','bb','bu','in','ta'].map(i=>{const c=getComputedStyle(document.getElementById(i));"
                               "return [c.fontSize,c.fontWeight,c.marginTop,c.marginLeft,c.marginBottom,c.paddingLeft,c.boxSizing].join(' ')}).join('\\n')";
    const std::string common = "32px 700 21.44px 0px 21.44px 0px content-box\n24px 700 19.92px 0px 19.92px 0px content-box\n13.28px 700 22.1776px 0px 22.1776px 0px content-box\n"
                               "16px 400 16px 0px 16px 40px content-box\n16px 400 0px 0px 0px 40px content-box\n16px 400 16px 40px 16px 0px content-box\n";
    const std::string rest = "16px 700 0px 0px 0px 0px content-box\n13.3333px 400 0px 0px 0px 6px border-box\n";
    for (const bool quirks : {false, true}) {
        Browser b(800, 600, true);
        b.load_html(std::string(quirks ? "" : "<!doctype html>") + kPage, Url::parse("https://builtin.test/"));
        b.update();
        const std::string got = answer(b, values);
        CHECK(got == common + (quirks ? "16px 400 0px 0px 16px 0px content-box\n" : "16px 400 0px 0px 0px 0px content-box\n") + rest +
                         (quirks ? "13.3333px 400 0px 0px 0px 2px border-box\n13.3333px 400 0px 0px 0px 2px content-box"
                                 : "13.3333px 400 0px 0px 0px 2px content-box\n13.3333px 400 0px 0px 0px 2px content-box"));
        if (got.find(common) != 0) std::fprintf(stderr, "%s\n", got.c_str());
    }
    Browser b(800, 600, true);
    b.load_html(std::string("<!doctype html>") + kPage, Url::parse("https://builtin.test/"));
    b.update();
    auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id)); };
    CHECK(answer(b, "getComputedStyle(document.getElementById('a')).color+getComputedStyle(document.getElementById('l')).color") == "rgb(0, 0, 0)rgb(0, 0, 238)");
    b.load_html("<!doctype html><ol style='list-style:inside upper-roman'><li id=m>x</ol>", Url::parse("https://builtin.test/"));
    b.update();
    CHECK(box("m")->inline_runs.size() == 2 && box("m")->inline_runs[0].text == "I. ");
    b.load_html(std::string("<!doctype html>") + kPage, Url::parse("https://builtin.test/"));
    b.update();
    CHECK(box("ch")->border_box.w == 13.0f && box("ch")->border_box.h == 13.0f && box("cw")->border_box.w == 30.0f);

    // Closed: only the summary; an author display must not bring the content back
    CHECK(box("su") && !box("dp") && !box("dl") && box("dn"));
    answer(b, "document.getElementById('de').open = true");
    CHECK(box("dp"));
    answer(b, "document.getElementById('de').removeAttribute('open')");
    CHECK(!box("dp"));

    // Top layer: centered in the window while open
    CHECK(!box("po"));
    answer(b, "document.getElementById('po').showPopover()");
    CHECK(box("po") && std::fabs(box("po")->border_box.x + box("po")->border_box.w * 0.5f - 400.0f) < 1.0f);
    CHECK(answer(b, "document.getElementById('po').matches(':popover-open')") == "true");
    answer(b, "document.getElementById('po').hidePopover()");
    CHECK(!box("po"));
    answer(b, "document.getElementById('dl').showModal()");
    CHECK(box("dl") && std::fabs(box("dl")->border_box.y + box("dl")->border_box.h * 0.5f - 300.0f) < 1.0f);
    CHECK(answer(b, "document.getElementById('dl').matches(':modal')") == "true");
    answer(b, "document.getElementById('dl').close()");
    CHECK(!box("dl"));
}

// The end of the input ends open functions and strings, so that no other declaration is lost
void test_open_functions() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><div id=a></div><div id=b style="color:red;width:calc(100% - (20px + 30px"></div><div id=c style="content:'x"></div>)", Url::parse("https://open.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval("const a=document.getElementById('a'),s=document.getElementById('b');a.style.width='calc(50% - 40px';a.style.paddingLeft='7px';s.style.paddingLeft='9px';"
                       "a.style.fontFamily='\"A;B';a.style.marginLeft='3px';[a.style.width,a.style.paddingLeft,a.style.marginLeft,s.style.color,s.style.paddingLeft].join('|')", &out, &err);
    CHECK(out == "calc(50% - 40px)|7px|3px|red|9px");
    b.update();
    auto style = [&](const char* id) -> const ComputedStyle& { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->style; };
    auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->content_box; };
    const float outer = b.layout_root()->find_box(b.document()->get_element_by_id("c"))->border_box.w;
    CHECK(box("a").w == outer * 0.5f - 40.0f && style("a").padding.left.value == 7.0f);
    CHECK(box("b").w == outer - 50.0f && style("b").padding.left.value == 9.0f);
    const auto end = [](std::string_view s) { std::string buf; return std::string(close_blocks(s, buf)); };
    CHECK(end("a(b") == "a(b)" && end("a('b(") == "a('b(')" && end("a") == "a" && end("'\\") == "''" && end("a(\\)") == "a(\\))");
}

// style.setProperty() with a priority wins over !important of a sheet; other setters take no priority
void test_inline_priority() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>div { width: 10px !important }</style><div id=a></div>)", Url::parse("https://priority.test/"));
    b.update();
    auto w = [&](const char* js) {
        std::string out, err;
        b.js_engine().eval(std::string("(()=>{const s=document.getElementById('a').style;") + js + "})()", &out, &err);
        b.update();
        return out + " " + std::to_string(static_cast<int>(b.layout_root()->find_box(b.document()->get_element_by_id("a"))->content_box.w));
    };
    CHECK(w("s.setProperty('width','20px');return s.cssText") == "width: 20px; 10");
    CHECK(w("s.setProperty('width','20px','important');return s.cssText+s.getPropertyPriority('width')+s.width") == "width: 20px !important;important20px 20");
    CHECK(w("s.setProperty('width','30px','urgent');s.width='40px !important';return s.width") == "20px 20");
    CHECK(w("s.width='50px';return s.width+s.getPropertyPriority('width')") == "50px 10");
}

// ::before and ::after of a flex or grid container are items of it
void test_generated_items() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0 } div { width: 200px } i { width: 20px; height: 20px }
        #f { display: flex; justify-content: space-between } #f::before { content: ''; width: 30px; height: 40px; background: lime } #f::after { content: ''; width: 10px; height: 10px; order: -1; background: red }
        #g { display: grid; grid-template-columns: 50px 1fr 50px } #g::before { content: ''; height: 5px } #g::after { content: ''; height: 15px; background: blue }
        #c { display: flex; flex-direction: column } #c::after { content: ''; flex: 1; min-height: 12px } #w { display: inline-flex; width: auto } #w::before { content: ''; width: 33px }
        #a { display: flex; position: relative } #a::before { content: ''; position: absolute; width: 9px; height: 9px } #t { display: flex; font: 20px/30px sans-serif } #t::before { content: 'word word'; width: 50px }</style>
        <div id=f><i id=f1></i></div><div id=g><i id=g1></i></div><div id=c><i id=c1></i></div><div id=w><i id=w1></i></div><div id=a><i id=a1></i></div><div id=t><i id=t1></i></div>)", Url::parse("https://items.test/"));
    b.update();
    const LayoutBox* root = b.layout_root();
    auto box = [&](const char* id) { return root->find_box(b.document()->get_element_by_id(id)); };
    CHECK(box("f")->border_box.h == 40.0f && box("f1")->border_box.x == 180.0f && box("f")->children.size() == 3);
    CHECK(box("g")->border_box.h == 20.0f && box("g1")->border_box.x == 50.0f && box("c")->border_box.h == 32.0f);
    CHECK(box("w")->border_box.w == 53.0f && box("w1")->border_box.x == 33.0f && box("a1")->border_box.x == 0.0f);
    CHECK(box("t")->border_box.h == 60.0f && box("t1")->border_box.x == 50.0f);
    for (const char* id : {"f", "g", "c", "w", "t"}) // the boxes belong to the element, no node of the layout stays behind
        for (const auto& ch : box(id)->children) CHECK(ch->node == b.document()->get_element_by_id(id) || ch->node->tag == "i");
    std::string out, err;
    b.js_engine().eval("document.elementFromPoint(90, 20).id", &out, &err);
    CHECK(out == "f");
}

// Percentages of a grid item refer to the height of its area, also in rows that are sized by their content
void test_grid_item_percentages() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0 } .g { display: grid; grid-template-columns: 100px 100px } .g > :first-child { height: 300px }</style>
        <div class=g id=g><div></div><div id=a style="height:0;min-height:100%"><div id=a1 style="height:100%"></div></div></div>
        <div class=g><div></div><div id=b style="height:50%"></div></div><div class=g><div></div><div id=c style="height:400px;max-height:calc(100% - 20px);width:30px;position:relative"><i id=c1 style="position:absolute;bottom:0;width:5px;height:5px"></i></div></div>)", Url::parse("https://grid.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("g").h == 300.0f && rect("a").h == 300.0f && rect("a1").h == 300.0f && rect("b").h == 150.0f && rect("b").y == 300.0f);
    CHECK(rect("c").w == 30.0f && rect("c1").y + 5.0f == rect("c").y + rect("c").h);
}

// word-break and overflow-wrap are apart; only `anywhere` and word-break make the smallest width of a box smaller
void test_overflow_wrap() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0; font: 20px/20px sans-serif } p { margin: 0; width: 100px } .f { display: flex; width: 100px } .f div { flex: none; width: min-content }</style>
        <p id=a style="overflow-wrap:break-word;word-break:normal">aaaaaaaaaaaaaaaaaaaa</p><p id=b>aaaaaaaaaaaaaaaaaaaa</p>
        <p id=c style="word-break:break-all;overflow-wrap:normal">aaa aaaaaaaaaaaaaaaaaaaa</p>
        <div class=f><div id=d style="overflow-wrap:break-word">aaaaaaaaaaaaaaaaaaaa</div></div><div class=f><div id=e style="overflow-wrap:anywhere">aaaaaaaaaaaaaaaaaaaa</div></div>
        <div style="display:flex;width:100px"><div id=g style="word-break:break-word">aaaaaaaaaaaaaaaaaaaa</div></div>)", Url::parse("https://wrap.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("a").h > 20.0f && rect("b").h == 20.0f && rect("c").h > 20.0f);
    CHECK(rect("d").w > 100.0f && rect("d").h == 20.0f && rect("e").w < 20.0f && rect("g").w <= 100.0f && rect("g").h > 20.0f);

    // The smallest width counts the parts between which a line may break
    b.load_html(R"(<!doctype html><style>body { margin: 0; font: 20px/20px sans-serif } div { width: min-content }</style>
        <div id=u>git.example.org/pub/linux/kernel/torvalds/linux.git</div><div id=v>git.example.org/</div><div id=w>well-known-name</div><div id=x>known-</div><div id=y>2/3/4</div>)", Url::parse("https://wrap.test/"));
    b.update();
    CHECK(rect("u").w == rect("v").w && rect("u").h > 40.0f && rect("w").w == rect("x").w && rect("w").h == 60.0f && rect("y").h == 20.0f);
}

// A <br> with clear ends its line below the floats. As in Chromium
void test_line_break_clear() {
    Browser b(200, 400, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;width:200px;font:10px/20px monospace}section{display:flow-root;background:#eee}i{float:left;width:50px;height:50px}.r{float:right;height:70px}u{display:inline-block;width:10px;height:10px;vertical-align:top}</style>
<section><i></i><br clear=all><i></i></section>
<section><i></i><u></u><br clear=all><u></u></section>
<section><i></i><i class=r></i><u></u><br clear=left><u></u></section>
<section><i></i><i class=r></i><u></u><br style="clear:right"><u></u></section>
<section><i></i><u></u><br clear=all></section>
<section><i></i><u></u><br clear=none><u></u><i></i></section>
<section><i></i><u></u><br style="clear:both"><div><u></u></div></section>
<section><u></u><br clear=all><u></u></section>
<section><i></i><span><u></u><br clear=all><u></u></span><br><u></u></section>
<section><u></u><br><br clear=all><i></i><u></u><br clear=both><u></u></section>)_", Url::parse("https://clear.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('section')].map(s => { const t = s.getBoundingClientRect().top; return s.offsetHeight + [...s.querySelectorAll('i, u')].map(e => { const r = e.getBoundingClientRect(); return ' ' + r.left + ',' + (r.top - t) }).join('') }).join('|')", &out, &err));
    const std::string want = "100 0,0 0,50|70 0,0 50,0 0,50|70 0,0 150,0 50,0 0,50|90 0,0 150,0 50,0 0,70|50 0,0 50,0|70 0,0 50,0 100,20 50,20|70 0,0 50,0 0,50|40 0,0 0,20|90 0,0 50,0 0,50 0,70|110 0,0 0,40 50,40 0,90";
    if (out != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", out.c_str(), err.c_str(), want.c_str());
    CHECK(out == want);
}

// Floats shorten the lines, not the block that percentages refer to; offsets in percent of an auto height are auto
void test_containing_block() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0; font: 10px/10px sans-serif } .f { float: left; width: 150px; height: 40px } .r { position: relative }</style>
        <div style="width:200px"><div class=f></div><span><b id=a style="display:inline-block;width:95%;height:10px"></b></span></div>
        <div style="width:200px;clear:both"><div class=f></div><b id=b style="display:inline-block;width:20%;height:10px"></b></div>
        <div id=p style="clear:both"><div id=c class=r style="top:50%;height:10px"></div><span id=d class=r style="bottom:50%;left:10%">x</span></div>
        <div id=q style="height:100px"><div id=e class=r style="top:50%;height:10px"></div><div id=g class=r style="bottom:calc(10% - 5px);height:10px"></div></div>
        <i id=h style="float:left"></i><div style="display:grid"><i id=i style="display:inline-flex"></i></div>)", Url::parse("https://block.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("a").w == 190.0f && rect("a").x == 0.0f && rect("a").y >= 40.0f);
    CHECK(std::fabs(rect("b").w - 40.0f) < 0.01f && rect("b").x == 150.0f);
    CHECK(rect("c").y == rect("p").y && rect("d").y >= rect("p").y + 9.0f && std::fabs(rect("d").x - 80.0f) < 0.01f);
    CHECK(rect("e").y == rect("q").y + 50.0f && rect("g").y == rect("q").y + 5.0f);
    std::string out, err;
    CHECK(b.js_engine().eval("['a','h','i'].map(i => getComputedStyle(document.getElementById(i)).display).join()", &out, &err) && out == "inline-block,block,flex");
}

// CSS 2.1 9.5: a float goes beside the line it is in if there is room, and the line goes on; numbers of the reference engine
void test_floats_in_lines() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body{margin:0;font:16px/20px monospace}.w{width:200px;clear:both;overflow:hidden}.l{float:left;width:50px;height:30px}.r{float:right;width:50px;height:30px}b{font-weight:400;display:inline-block;width:40px;height:10px}</style>
        <div class=w><b id=a></b> <span class=r id=b></span><b id=c></b></div>
        <div class=w><b id=d></b><span class=l id=e></span><b id=f></b></div>
        <div class=w><b style="width:160px" id=g></b> <span class=r id=h></span> <b id=i></b></div>
        <div class=w><b style="width:120px" id=j></b> <b style="width:120px" id=k></b> <span class=l id=l></span><b id=m></b></div>
        <div class=w><b id=n></b><br><span class=r id=o></span><b id=p></b></div>
        <div class=w><b id=q></b><span class=r id=r style="width:170px"></span><span class=l id=s></span><b id=t></b></div>
        <div class=w> <span class=l id=u></span> <span class=r id=v></span> <b id=x></b></div>
        <div style="float:right" id=y><b id=z></b> <span class=r id=z1></span></div>
        <div class=w><b id=a2></b><span class=r id=b2 style="clear:both"></span><div id=c2 style="height:5px"></div></div>)", Url::parse("https://float.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    const struct { const char* id; float x, y; } want[] = {
        {"a", 0, 5}, {"b", 150, 0}, {"c", 40, 5}, {"d", 50, 35}, {"e", 0, 30}, {"f", 90, 35}, {"g", 0, 65}, {"h", 150, 80}, {"i", 0, 85},
        {"j", 0, 115}, {"k", 50, 135}, {"l", 0, 130}, {"m", 50, 155}, {"n", 0, 175}, {"o", 150, 190}, {"p", 0, 195}, {"q", 0, 225}, {"r", 30, 240},
        {"s", 0, 270}, {"t", 40, 225}, {"u", 0, 300}, {"v", 150, 300}, {"x", 50, 305}, {"y", 710, 330}, {"z", 710, 335}, {"z1", 750, 330},
        {"a2", 0, 365}, {"b2", 150, 360}, {"c2", 0, 380}};
    for (const auto& w : want) {
        const Rect r = rect(w.id);
        const float space = std::string_view(w.id) == "c" ? 12.0f : 0.6f; // the width of the space before it
        const bool ok = r.x >= w.x - 0.6f && r.x <= w.x + space && std::fabs(r.y - w.y) < 0.6f;
        if (!ok) std::fprintf(stderr, "float %s: %g %g, not %g %g\n", w.id, r.x, r.y, w.x, w.y);
        CHECK(ok);
    }
}

// CSS Flexbox 9.3: columns wrap at the height of the box; numbers of the reference engine
void test_flex_column_lines() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0}.f{display:flex;flex-flow:column wrap;width:300px}u{height:25px;width:20px}</style>
        <div class=f id=a0 style="height:60px;align-content:flex-start"><u id=a1></u><u id=a2 style="width:50px"></u><u id=a3></u></div>
        <div class=f id=b0 style="max-height:60px;gap:5px 10px"><u id=b1></u><u id=b2 style="width:50px"></u><u id=b3></u></div>
        <div class=f id=c0><u id=c1></u><u id=c2 style="width:auto"></u></div>
        <div class=f id=d0 style="height:60px"><u id=d1 style="width:50%"></u><u id=d2 style="width:auto"></u><u id=d3 style="width:auto"></u></div>
        <div class=f id=e0 style="height:60px;align-content:center;align-items:flex-end"><u id=e1 style="flex:1 0 25px"></u><u id=e2 style="width:50px"></u><u id=e3 style="flex:1 0 25px"></u></div>
        <div class=f id=f0 style="height:60px;flex-wrap:wrap-reverse;align-content:space-between;justify-content:space-between"><u id=f1></u><u id=f2></u><u id=f3></u></div>
        <div class=f id=g0 style="height:100px"><u id=g1></u><u id=g2 style="width:auto"></u></div>)_", Url::parse("https://flex-column-lines.test/"));
    b.update();
    const struct { const char* id; float x, y, w, h; } want[] = {
        {"a0", 0, 0, 300, 60}, {"a1", 0, 0, 20, 25}, {"a2", 0, 25, 50, 25}, {"a3", 50, 0, 20, 25}, {"b0", 0, 60, 300, 55}, {"b1", 0, 60, 20, 25},
        {"b2", 0, 90, 50, 25}, {"b3", 170, 60, 20, 25}, {"c0", 0, 115, 300, 50}, {"c1", 0, 115, 20, 25}, {"c2", 0, 140, 300, 25},
        {"d0", 0, 165, 300, 60}, {"d1", 0, 165, 150, 25}, {"d2", 0, 190, 225, 25}, {"d3", 225, 165, 75, 25}, {"e0", 0, 225, 300, 60},
        {"e1", 145, 225, 20, 35}, {"e2", 115, 260, 50, 25}, {"e3", 165, 225, 20, 60}, {"f0", 0, 285, 300, 60}, {"f1", 280, 285, 20, 25},
        {"f2", 280, 320, 20, 25}, {"f3", 0, 285, 20, 25}, {"g0", 0, 345, 300, 100}, {"g1", 0, 345, 20, 25}, {"g2", 0, 370, 300, 25}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.w - w.w) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "flex_column_lines %s: %g %g %g %g, not %g %g %g %g\n", w.id, r.x, r.y, r.w, r.h, w.x, w.y, w.w, w.h);
        CHECK(ok);
    }
}

// CSS Flexbox 4.5, CSS Sizing 5.2.2: what gives way in a row; numbers of the reference engine
void test_controls_in_a_row() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0}.x{display:flex;width:168px;height:20px}.x>b{width:36px;flex:none}input,select{border:0;margin:0;box-sizing:border-box}</style>
        <div class=x><b></b><input id=a style="width:100%"></div><div class=x><b></b><input id=b style="width:calc(100% - 1px);padding:0 5px"></div>
        <div class=x><b></b><select id=c style="width:100%"><option>a long option of this select field</select></div>
        <div class=x><b></b><input id=d type=range style="width:100%"></div><div class=x><b></b><textarea id=e></textarea></div>
        <div class=x><b></b><textarea id=f style="max-width:100%"></textarea></div><div class=x><b></b><iframe id=g style="width:100%"></iframe></div>
        <div class=x><b></b><iframe id=h></iframe></div><div class=x><b></b><img id=i style="width:100%" src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='300' height='40'/%3E"></div>
        <div><progress id=j value=.5>text</progress></div><div><meter id=k value=.5>text</meter></div><div><progress id=l style="width:100%;height:8px"></progress></div>
        <div class=x><img id=m style="padding:2px" src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='300' height='40'/%3E"></div><div class=x style="width:60px"><img id=n style="min-width:0" src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='300' height='40'/%3E"></div>
        <div class=x style="width:400px;align-items:center"><img id=o src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='300' height='40'/%3E"></div>)_", Url::parse("https://controls-in-a-row.test/"));
    b.update();
    const struct { const char* id; float x, w; } want[] = {
        {"a", 36, 132}, {"b", 36, 132}, {"c", 36, 132}, {"d", 36, 132}, {"e", 36, 132}, {"f", 36, 132}, {"g", 36, 172}, {"h", 36, 304}, {"i", 36, 150},
        {"j", 0, 160}, {"k", 0, 80}, {"l", 0, 1280}, {"m", 0, 124}, {"n", 0, 60}, {"o", 0, 300}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.w - w.w) < 0.6f;
        if (!ok) std::fprintf(stderr, "controls_in_a_row %s: %g %g, not %g %g\n", w.id, r.x, r.w, w.x, w.w);
        CHECK(ok);
    }
}

// HTML 15.5: controls without a width of their own
void test_control_sizes() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0}textarea,select{border:0;padding:0}</style>
        <div><textarea id=t></textarea></div><div><textarea id=t2 cols=40 rows=4></textarea></div><div><textarea id=t3 style="display:block"></textarea></div>
        <div><select id=s><option>abc</select></div><div><select id=s2 style="appearance:none"><option>abc</select></div>
        <div><select id=l multiple><option>abc<option>de</select></div><div><select id=l2 size=2><option>abc<option>de<option>f</select></div>
        <div><select id=l3 multiple size=1><option>abc</select></div>)_", Url::parse("https://controls.test/"));
    b.update();
    auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id)); };
    auto size = [&](const char* id) { return box(id)->border_box; };
    auto near = [](float a, float c) { return std::fabs(a - c) < 0.6f; };
    CHECK(size("t").w > 100.0f && std::fabs(size("t2").w - size("t").w * 2.0f) <= 1.0f && near(size("t2").h, size("t").h * 2.0f)); // whole pixels
    CHECK(near(size("t3").w, size("t").w));
    CHECK(size("s2").w > 10.0f && near(size("s").w, size("s2").w + 20.0f) && near(size("s").h, size("s2").h + 2.0f));
    CHECK(near(size("l").w, size("s2").w + 19.0f));
    CHECK(near(size("l").h, size("l3").h * 4.0f) && near(size("l2").h, size("l3").h * 2.0f));
    CHECK(box("l")->inline_runs.size() == 2 && box("l2")->inline_runs.size() == 2 && box("s")->inline_runs.size() == 1);
}

// Quirks Mode 3.5 to 3.7: percentage heights, html and body fill the window; numbers of the reference engine
void test_heights_in_quirks_mode() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<html style="overflow:hidden"><style>i{font-size:16px}</style>
        <body id=body style="margin:8px"><div id=a style="height:auto"><div id=b><i id=c style="display:block;height:50%"></i></div></div>
        <div id=d style="position:relative"><p id=e style="height:10%;margin:0"></p><img id=f height="10%" width=10></div>
        <div id=g style="height:100px"><div><i id=h style="display:block;height:50%"></i></div></div>
        <div style="position:absolute;width:9px"><i id=j style="display:block;height:50%"></i></div>
        <table id=t height="20%" cellspacing=0 cellpadding=0><tr><td><i id=u style="display:block;height:50%"></i></table>
        <div id=v style="overflow:hidden"><b id=w style="display:inline-block;height:5%"></b></div><div id=x style="display:flex"><i id=y style="height:5%"></i></div>)_", Url::parse("https://heights-in-quirks-mode.test/"));
    b.update();
    const struct { const char* id; float x, y, h; } want[] = {
        {"body", 8, 8, 791.578}, {"a", 8, 8, 364}, {"b", 8, 8, 364}, {"c", 8, 8, 364}, {"d", 8, 372, 145.594}, {"e", 8, 372, 72.7969},
        {"f", 8, 444.797, 72.7969}, {"g", 8, 517.594, 100}, {"h", 8, 517.594, 50}, {"j", 8, 617.594, 0}, {"t", 8, 617.594, 145.594},
        {"u", 8, 653.984, 72.7969}, {"v", 8, 763.188, 36.3906}, {"w", 8, 763.188, 36.3906}, {"x", 8, 799.578, 0}, {"y", 8, 799.578, 0}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "heights_in_quirks_mode %s: %g %g %g, not %g %g %g\n", w.id, r.x, r.y, r.h, w.x, w.y, w.h);
        CHECK(ok);
    }

    b.load_html("<!doctype html><body id=k0 style='height:100%;margin:0'><div id=k1 style='height:50%'></div>x", Url::parse("https://standard.test/"));
    b.update();
    auto height = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box.h; };
    CHECK(height("k0") < 40.0f && height("k1") == 0.0f);
}

// CSS Grid 9: static position in a grid box; numbers of the reference engine
void test_absolute_in_grid() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0}.g{position:relative;display:grid;width:200px;height:50px;padding:5px}i{position:absolute;width:20px;height:10px}</style>
        <div class=g id=a0 style="place-items:center"><i id=a1></i><b></b></div>
        <div class=g id=b0><i id=b1></i><i id=b2 style="justify-self:end;align-self:end;margin:3px"></i><i id=b3 style="left:0;align-self:center"></i></div>
        <div class=g id=c0 style="position:static"><i id=c1></i><i id=c2 style="justify-self:end;align-self:end;margin:3px"></i></div>)_", Url::parse("https://absolute-in-grid.test/"));
    b.update();
    const struct { const char* id; float x, y; } want[] = {
        {"a0", 0, 0}, {"a1", 95, 25}, {"b0", 0, 60}, {"b1", 0, 60}, {"b2", 187, 107}, {"b3", 0, 85}, {"c0", 0, 120}, {"c1", 5, 125}, {"c2", 182, 162}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f;
        if (!ok) std::fprintf(stderr, "absolute_in_grid %s: %g %g, not %g %g\n", w.id, r.x, r.y, w.x, w.y);
        CHECK(ok);
    }
}

// Lines keep a line-height in px when the font size is 0, and boxes in lines give the baseline; numbers of the reference engine
void test_line_without_font_size() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-family:monospace;font-size:0}u{display:inline-block;height:20px;width:20px}div{width:200px}</style>
        <div id=a0 style="line-height:30px"><u id=a1 style="vertical-align:middle"></u></div>
        <div id=c0 style="line-height:30px"><u id=c1></u></div>
        <div id=d0 style="line-height:2"><u id=d1></u></div>
        <div id=e0 style="display:flex;align-items:baseline;line-height:0"><div id=e1 style="padding-bottom:9px"><u></u></div><div id=e2 style="padding-top:9px"><p style="margin:0"><u></u></p></div></div>)_", Url::parse("https://line-without-font-size.test/"));
    b.update();
    const struct { const char* id; float x, y, h; } want[] = {
        {"a0", 0, 0, 30}, {"a1", 0, 5, 20}, {"c0", 0, 30, 35}, {"c1", 0, 30, 20}, {"d0", 0, 65, 20}, {"d1", 0, 65, 20}, {"e0", 0, 85, 38},
        {"e1", 0, 94, 29}, {"e2", 100, 85, 29}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "line_without_font_size %s: %g %g %g, not %g %g %g\n", w.id, r.x, r.y, r.h, w.x, w.y, w.h);
        CHECK(ok);
    }
}

// HTML 15.3.13: the legend stands in the upper border; numbers of the reference engine
void test_fieldset_legend() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0;line-height:0}fieldset{margin:5px;padding:10px;border:2px solid;width:200px}legend{padding:0 5px}u{display:inline-block;height:20px;width:20px}</style>
        <fieldset id=a0><legend id=a1><u></u></legend><div id=a2 style="height:20px"></div></fieldset>
        <fieldset id=b0 style="border:0;padding:0"><legend id=b1 style="margin-bottom:9px"><u></u></legend><div id=b2 style="height:20px"></div></fieldset>
        <fieldset id=c0><div id=c2 style="height:20px"></div></fieldset>
        <fieldset id=d0><legend id=d1 style="width:100%;padding:0"><u></u></legend><div id=d2 style="height:20px;margin-top:7px"></div></fieldset>
        <fieldset id=e0 style="border-top-width:30px"><legend id=e1 style="margin:0 auto"><u></u></legend><div id=e2 style="height:20px"></div></fieldset>
        <fieldset id=f0><legend id=f1 style="float:left"><u></u></legend><div id=f2 style="height:20px"></div></fieldset>)_", Url::parse("https://fieldset-legend.test/"));
    b.update();
    const struct { const char* id; float x, y, w, h; } want[] = {
        {"a0", 5, 5, 224, 62}, {"a1", 17, 5, 30, 20}, {"a2", 17, 35, 200, 20}, {"b0", 5, 72, 200, 49}, {"b1", 5, 72, 30, 20}, {"b2", 5, 101, 200, 20},
        {"c0", 5, 126, 224, 44}, {"c2", 17, 138, 200, 20}, {"d0", 5, 175, 224, 69}, {"d1", 17, 175, 200, 20}, {"d2", 17, 212, 200, 20},
        {"e0", 5, 249, 224, 72}, {"e1", 102, 254, 30, 20}, {"e2", 17, 289, 200, 20}, {"f0", 5, 326, 224, 44}, {"f1", 17, 338, 30, 20},
        {"f2", 17, 338, 200, 20}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.w - w.w) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "fieldset_legend %s: %g %g %g %g, not %g %g %g %g\n", w.id, r.x, r.y, r.w, r.h, w.x, w.y, w.w, w.h);
        CHECK(ok);
    }
}

// CSS Flexbox 5.1: rows from the right; numbers of the reference engine
void test_reversed_rows() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0;line-height:0}.f{display:flex;flex-direction:row-reverse;width:100px}u{height:20px;width:30px}</style>
        <div class=f id=a0><u id=a1></u><u id=a2 style="margin-left:5px"></u></div>
        <div class=f id=b0 style="flex-wrap:wrap"><u id=b1></u><u id=b2></u><u id=b3></u><u id=b4 style="width:40px"></u></div>
        <div class=f id=c0 style="justify-content:flex-end"><u id=c1></u><u id=c2></u></div>
        <div class=f id=d0 style="justify-content:space-between"><u id=d1></u><u id=d2></u></div>
        <div class=f id=e0><u id=e1 style="margin-left:auto"></u><u id=e2></u></div>
        <div class=f id=f0 style="flex-direction:row;direction:rtl"><u id=f1></u><u id=f2 style="margin-right:7px"></u></div>
        <div class=f id=g0 style="direction:rtl"><u id=g1></u><u id=g2></u></div>
        <div style="direction:rtl;width:200px" id=h0><div id=h1 style="width:50px;height:10px"></div><div id=h2 style="width:50px;height:10px;margin-right:20px"></div><div id=h3 style="width:250px;height:10px"></div></div>
        <div class=f id=i0 style="gap:4px"><u id=i1 style="flex:1"></u><u id=i2 style="flex:2"></u></div>)_", Url::parse("https://reversed-rows.test/"));
    b.update();
    const struct { const char* id; float x, y, w; } want[] = {
        {"a0", 0, 0, 100}, {"a1", 70, 0, 30}, {"a2", 40, 0, 30}, {"b0", 0, 20, 100}, {"b1", 70, 20, 30}, {"b2", 40, 20, 30}, {"b3", 10, 20, 30},
        {"b4", 60, 40, 40}, {"c0", 0, 60, 100}, {"c1", 30, 60, 30}, {"c2", 0, 60, 30}, {"d0", 0, 80, 100}, {"d1", 70, 80, 30}, {"d2", 0, 80, 30},
        {"e0", 0, 100, 100}, {"e1", 70, 100, 30}, {"e2", 0, 100, 30}, {"f0", 0, 120, 100}, {"f1", 70, 120, 30}, {"f2", 33, 120, 30},
        {"g0", 0, 140, 100}, {"g1", 0, 140, 30}, {"g2", 30, 140, 30}, {"h0", 0, 160, 200}, {"h1", 150, 160, 50}, {"h2", 130, 170, 50},
        {"h3", -50, 180, 250}, {"i0", 0, 190, 100}, {"i1", 68, 190, 32}, {"i2", 0, 190, 64}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.w - w.w) < 0.6f;
        if (!ok) std::fprintf(stderr, "reversed_rows %s: %g %g %g, not %g %g %g\n", w.id, r.x, r.y, r.w, w.x, w.y, w.w);
        CHECK(ok);
    }
}

// CSS 2.1 17.5.3: content of cells that are taller than it; numbers of the reference engine
void test_cell_alignment() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0;line-height:0}table{border-spacing:0}td{padding:0}u{display:inline-block;height:20px;width:20px}</style>
        <div style="display:table;width:200px" id=a0><div id=a1 style="display:table-cell;width:50px"><u></u></div><div id=a2 style="display:table-cell;vertical-align:middle;height:50px"><u id=a3></u></div></div>
        <table id=b0><tr><td id=b1 height=60><u id=b2></u><td id=b3 valign=top><u id=b4></u><td id=b5 valign=bottom style="height:10px"><u id=b6></u></table>
        <table id=c0><tr style="vertical-align:baseline"><td id=c1 style="padding-top:20px"><u id=c2></u><td id=c3><u id=c4></u><td id=c5 style="padding-bottom:30px"><u id=c6></u></table>
        <table id=d0><tr><td id=d1 style="height:10px"><u id=d2></u><u id=d3 style="height:30px"></u></table>
        <table id=e0 height=100><tr><td id=e1><u id=e2></u><tr><td id=e3 style="height:20px"><u id=e4></u></table>)_", Url::parse("https://cell-alignment.test/"));
    b.update();
    const struct { const char* id; float x, y, h; } want[] = {
        {"a0", 0, 0, 50}, {"a1", 0, 0, 50}, {"a2", 50, 0, 50}, {"a3", 50, 15, 20}, {"b0", 0, 50, 60}, {"b1", 0, 50, 60}, {"b2", 0, 70, 20},
        {"b3", 20, 50, 60}, {"b4", 20, 50, 20}, {"b5", 40, 50, 60}, {"b6", 40, 90, 20}, {"c0", 0, 110, 70}, {"c1", 0, 110, 70}, {"c2", 0, 130, 20},
        {"c3", 20, 110, 70}, {"c4", 20, 130, 20}, {"c5", 40, 110, 70}, {"c6", 40, 130, 20}, {"d0", 0, 180, 30}, {"d1", 0, 180, 30}, {"d2", 0, 190, 20},
        {"d3", 20, 180, 30}, {"e0", 0, 210, 100}, {"e1", 0, 210, 80}, {"e2", 0, 240, 20}, {"e3", 0, 290, 20}, {"e4", 0, 290, 20}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "cell_alignment %s: %g %g %g, not %g %g %g\n", w.id, r.x, r.y, r.h, w.x, w.y, w.h);
        CHECK(ok);
    }
}

// CSS 2.1 8.3.1 and 9.5: margins of blocks, floats and clear; numbers of the reference engine
void test_margins_collapse() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:8px;font-size:0;line-height:0}div,p,section{margin:0}u{display:inline-block;height:20px;width:20px}.l{float:left;width:30px;height:30px}.c::after{content:"";display:table;clear:both}.d::before,.d::after{content:"";display:block}</style>
        <section id=a0 style="margin:20px 0"><p id=a1 style="margin:30px 0;height:10px"></p></section><p id=a2 style="height:5px"></p>
        <div id=b0><div id=b1><p id=b2 style="margin:12px 0 -4px;height:10px"></p></div></div><p id=b3 style="height:5px;margin-top:9px"></p>
        <div id=c0 style="padding-top:1px"><p id=c1 style="margin:12px 0;height:10px"></p></div><p id=c2 style="height:5px"></p>
        <div id=d0 style="overflow:hidden;margin:10px 0"><p id=d1 style="margin:12px 0;height:10px"></p></div>
        <div id=e0 class=c><i class=l></i><p id=e1 style="margin:14px 0;height:10px"></p></div><p id=e2 style="height:5px"></p>
        <div id=f0 class=d><p id=f1 style="margin:14px 0;height:10px"></p></div><p id=f2 style="height:5px"></p>
        <div id=g0 style="margin:15px 0"></div><p id=g1 style="height:5px;margin:10px 0"></p><div id=g2 style="margin:25px 0"><div style="margin:33px 0"></div></div><p id=g3 style="height:5px"></p>
        <div id=h0 style="height:40px"><p id=h1 style="margin:16px 0;height:10px"></p></div><p id=h2 style="height:5px"></p>
        <div id=i0 style="min-height:40px"><p id=i1 style="margin:16px 0;height:10px"></p></div><p id=i2 style="height:5px"></p>
        <div id=j0><i class=l id=j1></i><p id=j2 style="clear:both;margin:50px 0 5px;height:10px"></p></div><p id=j3 style="height:5px"></p>
        <div id=k0><i class=l id=k1></i><p id=k2 style="clear:both;margin:10px 0 5px;height:10px"></p></div><p id=k3 style="height:5px"></p>
        <div id=l0><i class=l id=l1></i><p id=l2 style="margin:10px 0 5px"><u id=l3></u></p></div><p id=l4 style="height:5px;clear:both"></p>
        <div id=m0 style="display:flow-root"><p id=m1 style="margin:10px 0;height:5px"></p></div>
        <div id=n0 style="display:flex"><div id=n1><p id=n2 style="margin:10px 0;height:5px"></p></div></div>
        <ul id=o0 style="margin:16px 0;padding:0"><li id=o1 style="list-style:none"><p id=o2 style="margin:11px 0;height:5px"></p></li><li id=o3 style="list-style:none"><ul id=o4 style="margin:18px 0;padding:0"><li id=o5 style="height:7px"></li></ul></li></ul>
        <table id=q0 style="margin:13px 0;border-spacing:0"><tr><td id=q1 style="padding:0"><p id=q2 style="margin:10px 0;height:5px"></p></table><p id=q3 style="height:5px;margin-top:20px"></p>
        <div id=r0><i class=l id=r1></i><div id=r2 style="overflow:hidden;height:10px"></div><div id=r3 style="overflow:hidden;width:1250px;height:10px"></div></div>
        <div id=s0 style="clear:both"><i class=l id=s1></i><div id=s2 style="display:flex;margin:4px 6px 0 10px;height:8px"></div><div id=s3 style="display:flex;margin:4px 6px 0 40px;height:8px"></div></div>
        <div id=t0 style="clear:both"><i class=l id=t1></i><div id=t2 style="clear:both"></div></div><p id=t3 style="height:5px"></p>
        <div id=v0><div id=v1></div><p id=v2 style="margin:17px 0;height:5px"></p>text<p id=v3 style="margin:17px 0;height:5px"></p></div>
        <div id=w0><i style="position:absolute" id=w1></i><p id=w2 style="margin:17px 0;height:5px"></p></div>
        <section id=x0 style="margin-bottom:-10px"><p id=x1 style="margin-bottom:20px;height:5px"></p></section><p id=x2 style="height:5px"></p>
        <table id=y0 style="margin:13px 0;border-spacing:0"><caption id=y1 style="height:9px"></caption><tr><td id=y2 style="padding:0;height:6px"></table><p id=y3 style="height:5px;margin-top:20px"></p>)_", Url::parse("https://margins-collapse.test/"));
    b.update();
    const struct { const char* id; float x, y, h; } want[] = {
        {"a0", 8, 30, 10}, {"a1", 8, 30, 10}, {"a2", 8, 70, 5}, {"b0", 8, 87, 10}, {"b1", 8, 87, 10}, {"b2", 8, 87, 10}, {"b3", 8, 102, 5},
        {"c0", 8, 107, 23}, {"c1", 8, 120, 10}, {"c2", 8, 142, 5}, {"d0", 8, 157, 34}, {"d1", 8, 169, 10}, {"e0", 8, 205, 30}, {"e1", 8, 205, 10},
        {"e2", 8, 235, 5}, {"f0", 8, 254, 10}, {"f1", 8, 254, 10}, {"f2", 8, 278, 5}, {"g0", 8, 298, 0}, {"g1", 8, 298, 5}, {"g2", 8, 336, 0},
        {"g3", 8, 336, 5}, {"h0", 8, 357, 40}, {"h1", 8, 357, 10}, {"h2", 8, 397, 5}, {"i0", 8, 418, 40}, {"i1", 8, 418, 10}, {"i2", 8, 458, 5},
        {"j0", 8, 463, 40}, {"j1", 8, 463, 30}, {"j2", 8, 493, 10}, {"j3", 8, 508, 5}, {"k0", 8, 513, 40}, {"k1", 8, 513, 30}, {"k2", 8, 543, 10},
        {"k3", 8, 558, 5}, {"l0", 8, 573, 20}, {"l1", 8, 573, 30}, {"l2", 8, 573, 20}, {"l3", 38, 573, 20}, {"l4", 8, 603, 5}, {"m0", 8, 608, 25},
        {"m1", 8, 618, 5}, {"n0", 8, 633, 25}, {"n1", 8, 633, 25}, {"n2", 8, 643, 5}, {"o0", 8, 674, 30}, {"o1", 8, 674, 5}, {"o2", 8, 674, 5},
        {"o3", 8, 697, 7}, {"o4", 8, 697, 7}, {"o5", 8, 697, 7}, {"q0", 8, 722, 25}, {"q1", 8, 722, 25}, {"q2", 8, 732, 5}, {"q3", 8, 767, 5},
        {"r0", 8, 772, 40}, {"r1", 8, 772, 30}, {"r2", 38, 772, 10}, {"r3", 8, 802, 10}, {"s0", 8, 816, 20}, {"s1", 8, 816, 30}, {"s2", 38, 816, 8},
        {"s3", 48, 828, 8}, {"t0", 8, 846, 30}, {"t1", 8, 846, 30}, {"t2", 8, 876, 0}, {"t3", 8, 876, 5}, {"v0", 8, 898, 44}, {"v1", 8, 898, 0},
        {"v2", 8, 898, 5}, {"v3", 8, 937, 5}, {"w0", 8, 959, 5}, {"w1", 8, 959, 0}, {"w2", 8, 959, 5}, {"x0", 8, 981, 5}, {"x1", 8, 981, 5},
        {"x2", 8, 996, 5}, {"y0", 8, 1014, 15}, {"y1", 8, 1014, 9}, {"y2", 8, 1023, 6}, {"y3", 8, 1049, 5}};
    for (const auto& w : want) {
        Rect r{-1, -1, -1, -1};
        b.layout_root()->node_rect(b.document()->get_element_by_id(w.id), r);
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "margins_collapse %s: %g %g %g, not %g %g %g\n", w.id, r.x, r.y, r.h, w.x, w.y, w.h);
        CHECK(ok);
    }
}

// CSS Align 9: items of a flex line or grid row with a common baseline; numbers of the reference engine
void test_item_baselines() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0;line-height:0}.f{display:flex;align-items:baseline;width:300px}u{display:inline-block;height:20px;width:20px}</style>
        <div class=f id=a0 style="height:80px"><p style="margin:0" id=a1><u style="height:40px"></u></p><p style="margin:0" id=a2><u></u></p></div>
        <div class=f id=b0><p id=b1 style="margin:0;padding-top:20px"><u></u></p><p style="margin:0;padding-bottom:20px" id=b2><u></u></p><p id=b3 style="margin:5px 0;height:30px"></p></div>
        <div class=f id=c0 style="height:70px;align-items:center"><p id=c1 style="align-self:baseline;margin:9px 0 0"><u></u></p><p id=c2 style="align-self:first baseline;margin:0"><u></u></p><p id=c3 style="margin:0"><u></u></p></div>
        <div class=f id=d0 style="flex-wrap:wrap;width:50px"><p id=d1 style="margin:0;padding-top:20px"><u></u></p><p style="margin:0" id=d2><u></u></p><p id=d3 style="margin:0;padding-top:7px"><u></u></p><p style="margin:0" id=d4><u></u></p></div>
        <div style="display:grid;grid-template-columns:50px 50px;align-items:baseline" id=e0><p id=e1 style="margin:0;padding-top:20px"><u></u></p><p id=e2 style="margin:0;padding-bottom:20px"><u></u></p><p id=e3 style="margin:0"><u></u></p><p id=e4 style="margin:0"><u></u></p></div>
        <div class=f id=f0><div id=f1 style="display:flex;padding-top:7px"><p style="margin:0"><u></u></p></div><p id=f2 style="margin:0"><u></u></p></div>
        <div class=f id=g0 style="height:60px"><p id=g1 style="margin:auto 0 0"><u></u></p><p id=g2 style="margin:0"><u></u></p></div>
        <div class=f id=h0 style="flex-direction:column"><p id=h1 style="margin:0"><u></u></p></div>)_", Url::parse("https://item-baselines.test/"));
    b.update();
    const struct { const char* id; float x, y, w, h; } want[] = {
        {"a0", 0, 0, 300, 80}, {"a1", 0, 0, 20, 40}, {"a2", 20, 20, 20, 20}, {"b0", 0, 80, 300, 60}, {"b1", 0, 80, 20, 40}, {"b2", 20, 100, 20, 40},
        {"b3", 40, 90, 0, 30}, {"c0", 0, 140, 300, 70}, {"c1", 0, 149, 20, 20}, {"c2", 20, 149, 20, 20}, {"c3", 40, 165, 20, 20},
        {"d0", 0, 210, 50, 67}, {"d1", 0, 210, 20, 40}, {"d2", 20, 230, 20, 20}, {"d3", 0, 250, 20, 27}, {"d4", 20, 257, 20, 20},
        {"e0", 0, 277, 1280, 80}, {"e1", 0, 277, 50, 40}, {"e2", 50, 297, 50, 40}, {"e3", 0, 337, 50, 20}, {"e4", 50, 337, 50, 20},
        {"f0", 0, 357, 300, 27}, {"f1", 0, 357, 20, 27}, {"f2", 20, 364, 20, 20}, {"g0", 0, 384, 300, 60}, {"g1", 0, 424, 20, 20},
        {"g2", 20, 384, 20, 20}, {"h0", 0, 444, 300, 20}, {"h1", 0, 444, 20, 20}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.w - w.w) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "item_baselines %s: %g %g %g %g, not %g %g %g %g\n", w.id, r.x, r.y, r.w, r.h, w.x, w.y, w.w, w.h);
        CHECK(ok);
    }
}

// CSS Flexbox 9.4 to 9.6: heights of the lines and align-content; top and height as in the reference engine
void test_flex_lines() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px monospace}.g{display:flex;flex-wrap:wrap;width:100px;height:200px}.g>*{width:60px}i{display:block;height:20px}p{margin:0}</style>
        <div class=g id=a0><i id=a1></i><i id=a2></i></div>
        <div class=g id=b0><p id=b1>x</p><p id=b2>x</p></div>
        <div class=g id=c0 style="align-content:flex-start"><p id=c1>x</p><p id=c2>x</p></div>
        <div class=g id=d0 style="align-content:center"><p id=d1>x</p><p id=d2>x</p></div>
        <div class=g id=e0 style="align-content:space-between"><p id=e1>x</p><p id=e2>x</p></div>
        <div class=g id=f0 style="align-content:flex-end;align-items:center"><p id=f1>x</p><p id=f2>x</p></div>
        <div class=g id=g0 style="align-items:center"><p id=g1>x</p><p id=g2>x</p></div>
        <div class=g id=h0 style="height:auto;min-height:100px"><p id=h1>x</p><p id=h2>x</p></div>
        <div class=g id=i0 style="align-items:center"><p id=i1>x</p></div>
        <div class=g id=j0 style="align-content:center"><p id=j1>x</p></div>
        <div class=g id=k0 style="flex-wrap:nowrap;align-content:center"><p id=k1>x</p></div>
        <div class=g id=l0 style="flex-wrap:wrap-reverse"><p id=l1>x</p><p id=l2>x</p></div>
        <div class=g id=m0 style="height:auto;flex-wrap:wrap-reverse"><p id=m1>x</p><p id=m2 style="height:40px">x</p></div>
        <div class=g id=o0 style="height:10px;align-content:center"><p id=o1>x</p><p id=o2>x</p></div>
        <div class=g id=q0 style="height:60px;align-content:space-around;row-gap:4px"><p id=q1>x</p><p id=q2>x</p></div>)_", Url::parse("https://lines.test/3"));
    b.update();
    const struct { const char* id; float y, h; } want[] = {
        {"a1", 0, 20}, {"a2", 100, 20}, {"b1", 200, 100}, {"b2", 300, 100}, {"c1", 400, 20}, {"c2", 420, 20}, {"d1", 680, 20}, {"d2", 700, 20},
        {"e1", 800, 20}, {"e2", 980, 20}, {"f1", 1160, 20}, {"f2", 1180, 20}, {"g1", 1240, 20}, {"g2", 1340, 20}, {"h1", 1400, 50}, {"h2", 1450, 50},
        {"i1", 1590, 20}, {"j1", 1790, 20}, {"k1", 1900, 200}, {"l1", 2200, 100}, {"l2", 2100, 100}, {"m1", 2340, 20}, {"m2", 2300, 40},
        {"o1", 2345, 20}, {"o2", 2365, 20}, {"q1", 2374, 20}, {"q2", 2406, 20}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.y - w.y) < 0.6f && std::fabs(r.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "line %s: %g %g, not %g %g\n", w.id, r.y, r.h, w.y, w.h);
        CHECK(ok);
    }
}

// CSS Grid 8.5 and 12: cells of the items and widths of columns; left, top and width as in the reference engine
void test_grid_column_sizes() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font-size:0}.g{display:grid;width:400px}u{display:inline-block;height:20px;width:40px}p{margin:0;height:20px}</style>
        <div class=g style="grid-template-columns:100px auto"><p id=a1><u></u></p><p id=a2><u></u></p></div>
        <div class=g style="grid-template-columns:auto auto"><p id=b1><u></u></p><p id=b2><u style="width:120px"></u></p></div>
        <div class=g style="grid-template-columns:1fr 1fr"><p id=c1><u style="width:300px"></u></p><p id=c2><u></u></p></div>
        <div class=g style="grid-template-columns:minmax(0,1fr) 1fr"><p id=d1><u style="width:300px"></u></p><p id=d2><u></u></p></div>
        <div class=g style="grid-template-columns:1fr 1fr"><p id=e1 style="overflow:hidden"><u style="width:300px"></u></p><p id=e2></p></div>
        <div class=g style="grid-template-columns:minmax(50px,100px) minmax(100px,1fr)"><p id=f1></p><p id=f2></p></div>
        <div class=g style="grid-template-columns:max-content 1fr min-content"><p id=g1><u></u><u></u></p><p id=g2></p><p id=g3><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:auto 165px"><p id=h1 style="grid-column:span 2"><u style="width:300px"></u></p><p id=h2></p><p id=h3></p></div>
        <div class=g style="grid-template-columns:auto auto;justify-content:start"><p id=i1><u></u></p><p id=i2><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:auto auto;justify-content:center"><p id=j1><u></u></p><p id=j2><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:auto auto auto"><p id=k1 style="grid-column:span 2"><u style="width:300px"></u></p><p id=k2><u></u></p><p id=k3><u></u></p><p id=k4></p><p id=k5></p></div>
        <div class=g style="grid-template-columns:50px 1fr;width:200px"><p id=l1><u style="width:300px"></u></p><p id=l2><u style="width:300px"></u></p></div>
        <div class=g style="grid-template-columns:auto 1fr;width:200px"><p id=m1><u></u><u></u><u></u></p><p id=m2><u></u><u></u><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:fit-content(100px) 1fr"><p id=n1><u></u><u></u><u></u></p><p id=n2></p></div>
        <div class=g style="grid-template-columns:0.2fr 0.3fr"><p id=o1></p><p id=o2></p></div>
        <div class=g style="grid-template-columns:50% 50%;column-gap:20px"><p id=q1></p><p id=q2></p></div>
        <div class=g style="grid-template-columns:repeat(3,minmax(auto,120px))"><p id=r1></p><p id=r2></p><p id=r3></p></div>
        <div style="display:inline-grid;grid-template-columns:1fr 1fr" id=s0><p id=s1><u></u></p><p id=s2><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:auto auto;width:100px"><p id=t1><u></u><u></u><u></u></p><p id=t2><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:1fr auto"><p id=u1></p><p id=u2 style="justify-self:end"><u></u></p></div>
        <div class=g style="grid-template-columns:2fr 1fr"><p id=v1 style="grid-column:span 2"></p><p id=v2></p><p id=v3></p></div>
        <div class=g style="grid-template-columns:minmax(min-content,200px) 100px minmax(100px,max-content)"><p id=w1><u></u></p><p id=w2></p><p id=w3><u></u><u></u><u></u></p></div>
        <div class=g style="grid-auto-flow:column;grid-template-rows:20px 20px;grid-auto-columns:50px 1fr"><p id=x1></p><p id=x2></p><p id=x3></p><p id=x4></p><p id=x5 style="grid-row:span 2"></p></div>
        <div class=g style="grid-template-columns:repeat(3,1fr);grid-auto-flow:dense"><p id=y1 style="grid-column:span 2"></p><p id=y2 style="grid-column:span 2"></p><p id=y3></p><p id=y4></p></div>
        <div class=g style="grid-template-columns:repeat(3,1fr)"><p id=z1 style="order:2"></p><p id=z2></p><p id=z3 style="grid-column:1/-1"></p></div>
        <div style="display:flex;width:400px"><div style="display:grid;grid-template-columns:repeat(2,minmax(60px,1fr));gap:10px" id=A0><p id=A1><u></u></p><p id=A2><u style="width:90px"></u></p></div><p id=A3></p></div>
        <div style="width:min-content;display:grid;grid-template-columns:auto 1fr" id=B0><p id=B1><u></u><u></u></p><p id=B2><u></u><u></u></p></div>
        <div class=g style="grid-template-columns:fit-content auto;width:100px"><p id=C1></p><p id=C2></p></div>
        <div class=g style="grid-template-columns:1fr 1fr"><p id=D1 style="min-width:250px"></p><p id=D2></p></div>
        <div class=g style="grid-template-columns:auto 1fr 1fr"><p id=E1 style="grid-column:span 2"><u style="width:300px"></u></p><p id=E2></p><p id=E3><u></u></p></div>
        <div class=g style="justify-content:space-between;grid-template-columns:auto auto auto"><p id=F1><u></u></p><p id=F2><u></u></p><p id=F3><u></u></p></div>
        <div class=g style="grid-template-columns:100px"><p id=G1 style="grid-column:3"><u></u></p></div>)_", Url::parse("https://columns.test/"));
    b.update();
    const struct { const char* id; float x, y, w; } want[] = {
        {"a1", 0, 0, 100}, {"a2", 100, 0, 300}, {"b1", 0, 20, 160}, {"b2", 160, 20, 240}, {"c1", 0, 40, 300}, {"c2", 300, 40, 100}, {"d1", 0, 60, 200},
        {"d2", 200, 60, 200}, {"e1", 0, 80, 200}, {"e2", 200, 80, 200}, {"f1", 0, 100, 100}, {"f2", 100, 100, 300}, {"g1", 0, 120, 80},
        {"g2", 80, 120, 280}, {"g3", 360, 120, 40}, {"h1", 0, 140, 400}, {"h2", 0, 160, 235}, {"h3", 235, 160, 165}, {"i1", 0, 180, 40},
        {"i2", 40, 180, 80}, {"j1", 140, 200, 40}, {"j2", 180, 200, 80}, {"k1", 0, 220, 340}, {"k2", 340, 220, 60}, {"k3", 0, 240, 190},
        {"k4", 190, 240, 150}, {"k5", 340, 240, 60}, {"l1", 0, 260, 50}, {"l2", 50, 260, 300}, {"m1", 0, 280, 120}, {"m2", 120, 280, 80},
        {"n1", 0, 300, 100}, {"n2", 100, 300, 300}, {"o1", 0, 320, 80}, {"o2", 80, 320, 120}, {"q1", 0, 340, 200}, {"q2", 220, 340, 200},
        {"r1", 0, 360, 120}, {"r2", 120, 360, 120}, {"r3", 240, 360, 120}, {"s0", 0, 380, 160}, {"s1", 0, 380, 80}, {"s2", 80, 380, 80},
        {"t1", 0, 400, 50}, {"t2", 50, 400, 50}, {"u1", 0, 420, 360}, {"u2", 360, 420, 40}, {"v1", 0, 440, 399.984}, {"v2", 0, 460, 266.656},
        {"v3", 266.656, 460, 133.328}, {"w1", 0, 480, 180}, {"w2", 180, 480, 100}, {"w3", 280, 480, 120}, {"x1", 0, 500, 50}, {"x2", 0, 520, 50},
        {"x3", 50, 500, 300}, {"x4", 50, 520, 300}, {"x5", 350, 500, 50}, {"y1", 0, 540, 266.656}, {"y2", 0, 560, 266.656},
        {"y3", 266.656, 540, 133.328}, {"y4", 266.656, 560, 133.328}, {"z1", 0, 620, 133.328}, {"z2", 0, 580, 133.328}, {"z3", 0, 600, 400},
        {"A0", 0, 640, 190}, {"A1", 0, 640, 90}, {"A2", 100, 640, 90}, {"A3", 190, 640, 0}, {"B0", 0, 660, 80}, {"B1", 0, 660, 40},
        {"B2", 40, 660, 40}, {"C1", 0, 680, 100}, {"C2", 0, 700, 100}, {"D1", 0, 720, 250}, {"D2", 250, 720, 150}, {"E1", 0, 740, 220},
        {"E2", 220, 740, 180}, {"E3", 0, 760, 40}, {"F1", 0, 780, 40}, {"F2", 180, 780, 40}, {"F3", 360, 780, 40}, {"G1", 230, 800, 170}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{-1, -1, -1, -1};
        const bool ok = std::fabs(r.x - w.x) < 0.6f && std::fabs(r.y - w.y) < 0.6f && std::fabs(r.w - w.w) < 0.6f;
        if (!ok) std::fprintf(stderr, "column %s: %g %g %g, not %g %g %g\n", w.id, r.x, r.y, r.w, w.x, w.y, w.w);
        CHECK(ok);
    }
    // Text in a grid is an item
    b.load_html("<!doctype html><button style='display:grid;place-items:center;width:200px;height:50px'>Go<i>on</i></button>", Url::parse("https://columns.test/2"));
    b.update();
    std::string text;
    std::vector<const LayoutBox*> work{b.layout_root()};
    while (!work.empty()) {
        const LayoutBox* box = work.back();
        work.pop_back();
        for (const InlineRun& r : box->inline_runs) text += r.text;
        for (const auto& ch : box->children) work.push_back(ch.get());
    }
    CHECK(text == "Goon" || text == "onGo");
}

// CSS Grid 12: heights of rows; top and height of each box as in the reference engine
void test_grid_row_sizes() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px monospace}.g{display:grid;width:300px}i{display:block;height:20px}</style>
        <div class=g id=a0 style="min-height:200px;grid-template-rows:auto 1fr auto"><i id=a1></i><i id=a2></i><i id=a3></i></div>
        <div class=g id=b0 style="min-height:200px"><p id=b1 style="margin:0">x</p><p id=b2 style="margin:0">x</p></div>
        <div class=g id=c0 style="height:200px"><p id=c1 style="margin:0">x</p><p id=c2 style="margin:0">x</p></div>
        <div class=g id=d0 style="height:200px;align-content:start"><p id=d1 style="margin:0">x</p><p id=d2 style="margin:0">x</p></div>
        <div class=g id=e0 style="height:200px;grid-template-rows:50px auto"><p id=e1 style="margin:0">x</p><p id=e2 style="margin:0">x</p></div>
        <div class=g id=f0 style="grid-template-rows:1fr 1fr"><i id=f1></i><i id=f2 style="height:60px"></i></div>
        <div class=g id=g0 style="grid-template-rows:1fr 2fr"><i id=g1></i><i id=g2 style="height:60px"></i></div>
        <div class=g id=h0 style="grid-template-columns:100px 100px"><i id=h1 style="grid-row:span 3;height:120px"></i><i id=h2></i><i id=h3></i><i id=h4></i></div>
        <div class=g id=i0 style="grid-template-columns:100px 100px;grid-template-rows:auto 1fr"><i id=i1 style="grid-row:span 2;height:120px"></i><i id=i2></i><i id=i3></i></div>
        <div class=g id=j0 style="grid-template-rows:minmax(30px,50px) minmax(10px,auto)"><i id=j1 style="height:80px"></i><i id=j2></i></div>
        <div class=g id=k0 style="height:200px;grid-template-rows:minmax(30px,50px) minmax(0,1fr)"><i id=k1></i><i id=k2 style="height:300px"></i></div>
        <div class=g id=l0 style="height:200px;grid-template-rows:minmax(auto,100px) minmax(40px,100px)"><i id=l1></i><i id=l2></i></div>
        <div class=g id=m0 style="height:100px;grid-template-rows:1fr 1fr"><i id=m1 style="height:80px"></i><i id=m2></i></div>
        <div class=g id=n0 style="height:100px;grid-template-rows:0.2fr 0.3fr"><i id=n1></i><i id=n2></i></div>
        <div class=g id=o0 style="grid-template-rows:repeat(2,40px);grid-template-columns:100px 100px"><i id=o1 style="grid-row:span 2;height:120px"></i><i id=o2></i><i id=o3></i><i id=o4></i></div>
        <div class=g id=q0 style="height:0;grid-template-rows:0fr"><p id=q1 style="overflow:hidden;margin:0">x</p></div>
        <div class=g id=r0 style="grid-template-rows:0fr"><p id=r1 style="overflow:hidden;margin:0;">x</p></div>
        <div class=g id=s0 style="grid-template-rows:0fr"><p id=s1 style="margin:0">x</p></div>
        <div class=g id=t0 style="grid-template-rows:50% auto"><i id=t1></i><i id=t2></i></div>
        <div class=g id=u0 style="height:100px;grid-template-rows:20px"></div>
        <div class=g id=v0 style="grid-template-rows:20px 30px;row-gap:10px"></div>
        <div class=g id=w0 style="grid-template-rows:20px 30px 40px;row-gap:10px"><i id=w1></i></div>
        <div class=g id=x0 style="min-height:100px;grid-template-rows:1fr;align-items:center"><i id=x1></i></div>
        <div class=g id=y0 style="height:100px;grid-template-rows:min-content auto max-content"><p id=y1 style="margin:0">x</p><p id=y2 style="margin:0">x</p><p id=y3 style="margin:0">x</p></div>
        <div class=g id=z0 style="max-height:50px;grid-template-rows:1fr"><i id=z1 style="height:80px"></i></div>
        <div class=g id=A0 style="grid-template-rows:fit-content(30px) auto"><i id=A1 style="height:80px"></i><i id=A2></i></div>)_", Url::parse("https://rows.test/"));
    b.update();
    const struct { const char* id; float y, h; } want[] = {
        {"a0", 0, 200}, {"a1", 0, 20}, {"a2", 20, 20}, {"a3", 180, 20}, {"b0", 200, 200}, {"b1", 200, 100}, {"b2", 300, 100}, {"c0", 400, 200},
        {"c1", 400, 100}, {"c2", 500, 100}, {"d0", 600, 200}, {"d1", 600, 20}, {"d2", 620, 20}, {"e0", 800, 200}, {"e1", 800, 50}, {"e2", 850, 150},
        {"f0", 1000, 120}, {"f1", 1000, 20}, {"f2", 1060, 60}, {"g0", 1120, 90}, {"g1", 1120, 20}, {"g2", 1150, 60}, {"h0", 1210, 120},
        {"h1", 1210, 120}, {"h2", 1210, 20}, {"h3", 1250, 20}, {"h4", 1290, 20}, {"i0", 1330, 120}, {"i1", 1330, 120}, {"i2", 1330, 20},
        {"i3", 1350, 20}, {"j0", 1450, 70}, {"j1", 1450, 80}, {"j2", 1500, 20}, {"k0", 1520, 200}, {"k1", 1520, 20}, {"k2", 1570, 300},
        {"l0", 1720, 200}, {"l1", 1720, 20}, {"l2", 1820, 20}, {"m0", 1920, 100}, {"m1", 1920, 80}, {"m2", 2000, 20}, {"n0", 2020, 100},
        {"n1", 2020, 20}, {"n2", 2040, 20}, {"o0", 2120, 100}, {"o1", 2120, 120}, {"o2", 2120, 20}, {"o3", 2160, 20}, {"o4", 2200, 20},
        {"q0", 2220, 0}, {"q1", 2220, 0}, {"r0", 2220, 0}, {"r1", 2220, 0}, {"s0", 2220, 20}, {"s1", 2220, 20}, {"t0", 2240, 40}, {"t1", 2240, 20},
        {"t2", 2260, 20}, {"u0", 2280, 100}, {"v0", 2380, 60}, {"w0", 2440, 110}, {"w1", 2440, 20}, {"x0", 2550, 100}, {"x1", 2590, 20},
        {"y0", 2650, 100}, {"y1", 2650, 20}, {"y2", 2670, 60}, {"y3", 2730, 20}, {"z0", 2750, 50}, {"z1", 2750, 80}, {"A0", 2800, 100},
        {"A1", 2800, 80}, {"A2", 2880, 20}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const bool ok = box && std::fabs(box->border_box.y - w.y) < 0.6f && std::fabs(box->border_box.h - w.h) < 0.6f;
        if (!ok) std::fprintf(stderr, "row %s: %g %g, not %g %g\n", w.id, box ? box->border_box.y : -1.0f, box ? box->border_box.h : -1.0f, w.y, w.h);
        CHECK(ok);
    }
}

// The lines of an element go through what is in it, but not into floats and inline-blocks; numbers of the reference engine
void test_text_lines() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>a{color:#f00;text-decoration:underline}s{text-decoration-color:#0f0}#x::before{content:'pre'}span{color:#00f}</style>
        <a id=x><span id=in>one <b id=deep style="text-decoration:none">two</b></span></a> <a><span id=ib style="display:inline-block">three</span><span style="float:left">four</span></a>
        <s><i id=th style="text-decoration:underline #123456 3px;text-underline-offset:5px">five</i></s><div style="text-decoration:underline"><p>six</p></div><ul><li style="text-decoration:underline;list-style:inside decimal">seven</ul>)", Url::parse("https://lines.test/"));
    b.update();
    std::unordered_map<std::string, TextLines> got;
    std::vector<const LayoutBox*> work{b.layout_root()};
    while (!work.empty()) {
        const LayoutBox* box = work.back();
        work.pop_back();
        for (const InlineRun& r : box->inline_runs) got[std::string(trim_view(r.text))] = r.lines;
        for (const auto& ch : box->children) work.push_back(ch.get());
    }
    const Color red = Color::rgb(255, 0, 0);
    for (const char* t : {"pre", "one", "two"}) CHECK(got[t].under && got[t].under_color == red && !got[t].through);
    for (const char* t : {"three", "four", "1."}) CHECK(got.count(t) && !got[t].any());
    CHECK(got["five"].under && got["five"].through && got["five"].under_color == Color::rgb(0x12, 0x34, 0x56) && got["five"].through_color == Color::rgb(0, 255, 0));
    CHECK(got["five"].thickness == 3.0f && got["five"].offset == 5.0f && got["six"].under && got["seven"].under);
    const TextLines plain;
    CHECK(plain.used_thickness(16) == 1.0f && plain.used_thickness(24) == 2.0f && plain.used_thickness(32) == 3.0f);
    CHECK(plain.under_y(16) == 1.0f && plain.under_y(24) == 2.0f && plain.under_y(32) == 2.0f);
    std::string out, err;
    CHECK(b.js_engine().eval("(s=>[s.textDecorationLine,s.textDecorationColor,s.textDecorationThickness,s.textUnderlineOffset].join('|'))(getComputedStyle(document.getElementById('th')))", &out, &err) &&
          out == "underline|rgb(18, 52, 86)|3px|5px");
}

// CSS Sizing 3 5.2.2: images whose width depends on the container do not make it wider
void test_replaced_gives_way() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body{margin:0}</style><div style="display:flex;flex-wrap:wrap;width:600px"><div style="flex:1;padding:20px;width:50%" id=i1><img width=1024 height=57 style="max-width:96%"></div>
        <div style="flex:1;width:50%;padding:20px" id=i2>x</div></div>)", Url::parse("https://float.test/2"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("i1").w == 300.0f && rect("i2").x == 300.0f && rect("i2").y == 0.0f);
}

// position: sticky at each side, in boxes that scroll and in the page; numbers of the reference engine
void test_sticky() {
    Browser b(800, 600, true);
    std::string out, err;
    b.load_html(R"(<!doctype html><style>body{margin:0}.s{width:200px;height:100px;overflow:auto;padding:10px;border:2px solid;position:relative}.k{position:sticky;height:20px}.t{height:300px}</style>
        <div class=s id=s1><div class=k id=a style="top:5px">a</div><div class=t></div><div class=k id=b style="bottom:5px">b</div></div>
        <div class=s id=s2><div><div class=t></div><div class=k id=c style="bottom:0;margin-bottom:7px">c</div></div></div>
        <div class=s id=s3><div class=t style="width:500px"><div style="height:80px"><div class=k id=d style="top:0;left:0;width:50px">d</div></div></div></div>
        <div class=s id=s4 style="padding:0"><table style="border-spacing:0"><tr><th class=k id=e style="top:0;padding:0">e</th></tr><tr><td class=t></td></tr></table></div>
        <div class=s id=s5 style="overflow:hidden"><div class=k id=f style="top:50%">f</div><div class=t></div></div>)", Url::parse("https://sticky.test/"));
    b.update();
    const char* places = R"((()=>[...'abcdef'].map(i=>{const e=document.getElementById(i),r=e.getBoundingClientRect(),s=e.closest('.s').getBoundingClientRect();return Math.round(r.x-s.x)+','+Math.round(r.y-s.y)}).join(' '))())";
    std::string all;
    for (const auto& [x, y] : {std::pair{0.0f, 0.0f}, {0.0f, 60.0f}, {40.0f, 120.0f}, {0.0f, 1000.0f}}) {
        for (const char* id : {"s1", "s2", "s3", "s4", "s5"}) {
            Node* n = b.document()->get_element_by_id(id);
            n->scroll_left = x;
            n->scroll_top = y;
        }
        b.document()->root->owner_doc->dirty_layout = true;
        b.update();
        CHECK(b.js_engine().eval(places, &out, &err));
        all += (all.empty() ? "" : "|") + out;
    }
    CHECK(all == "12,17 12,87 12,92 12,12 2,2 12,62|12,17 12,87 12,92 12,12 2,2 12,62|12,17 12,87 12,92 12,-48 2,2 12,62|12,17 12,87 12,85 12,-128 2,2 12,62");

    b.load_html(R"(<!doctype html><style>body{margin:0}div{width:100px}</style><div style="height:900px"><div style="height:50px"></div><div id=h style="position:sticky;top:10px;height:20px"><b id=hb>x</b></div></div>
        <div style="height:1000px"><div style="height:960px"></div><div id=g style="position:sticky;bottom:5px;height:30px"></div></div><div id=x style="position:fixed;top:30px;left:200px;height:20px"></div>)", Url::parse("https://sticky.test/2"));
    b.update();
    const char* page = R"((()=>{const at=(x,y)=>(document.elementFromPoint(x,y)||{}).id||'';
        return ['h','g','x'].map(i=>{const v=document.getElementById(i).getBoundingClientRect().y;return i=='g'&&v!=900?innerHeight-v:v}).join(' ')+' '+at(50,15)+','+at(210,35)})())";
    all.clear();
    for (float y : {0.0f, 500.0f, 880.0f, 1100.0f}) {
        b.set_scroll_y(y);
        CHECK(b.js_engine().eval(page, &out, &err));
        all += (all.empty() ? "" : "|") + out;
    }
    CHECK(all == "50 900 30 ,x|10 35 30 h,x|0 35 30 h,x|-220 35 30 ,x");

    b.load_html("<!doctype html><style>body{margin:0}</style><div id=o style='position:sticky;top:0'><p style='margin:0;height:30px'></p><div id=i style='position:sticky;top:5px;height:20px'></div><p style='height:3000px'></p></div>", Url::parse("https://sticky.test/3"));
    b.update();
    b.set_scroll_y(500.0f);
    CHECK(b.js_engine().eval("o.getBoundingClientRect().y + ' ' + i.getBoundingClientRect().y", &out, &err) && out == "-500 5");
    b.load_html("<!doctype html><style>body{margin:0}</style><div><span><b><div id=i style='position:sticky;top:5px;height:20px'></div></b></span><p style='height:3000px'></p></div>", Url::parse("https://sticky.test/4"));
    b.update();
    b.set_scroll_y(500.0f);
    CHECK(b.js_engine().eval("i.getBoundingClientRect().y", &out, &err) && out == "5");
}

// A text in a flex box or grid is as wide as in its own font, also inside of a slot or an element without a box
void test_width_of_text_items() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:10px/1 monospace}section{width:700px}span{display:contents;font-size:40px}#w,#v{white-space:nowrap}</style>
<i id=w style="display:inline-block;font:40px/1 monospace">abcd efgh</i><i id=v style="display:inline-block;font:30px/1 monospace">abcd efgh</i>
<section><div class=w style="display:inline-flex"><span>abcd efgh</span></div></section>
<section><div class=w style="display:inline-flex;flex-direction:column"><span>abcd efgh</span></div></section>
<section><div class=w style="display:inline-grid"><span>abcd efgh</span></div></section>
<section style="display:flex;flex-direction:column;align-items:center"><div class=v><b id=h>abcd efgh</b></div></section>
<script>h.attachShadow({mode:'open'}).innerHTML='<style>:host{display:block}div{display:flex;flex-direction:column}slot{font-size:30px}</style><div><slot></slot></div>'</script>)_", Url::parse("https://css.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval("[...document.querySelectorAll('div')].map(e => { const r = e.getBoundingClientRect(), o = window[e.className].getBoundingClientRect(); return Math.abs(r.width - o.width) < 1 && r.height == o.height }).join()", &out, &err);
    CHECK(out == "true,true,true,true");
}

// A string ends with its line (CSS Syntax 3 4.3.5), and only its own rule or declaration is invalid. Values of Chromium
void test_unclosed_strings() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!doctype html><style>#a{display:flex;justify-content:space-between'
}
#a{width:60px;background-image:url(x y);height:7px;--u:url(a"b)}
@media (min-width:1px){#a{max-width:50px}}
#b{font-family:'x
;color:red;
margin-left:3px;--v:"q
;--w:1;& i{color:"
}&:not(c){width:9px}& i[title="
],& i{height:5px}}
#c[title="
],#c{width:1px}
#c{width:4px;background:url({);background-image:url(//x/*y);height:3px}
@import "x
;
#e{width:6px}</style><div id=a></div><div id=b><i id=i></i></div><div id=c></div><div id=e></div><div id=f style="width:8px;color:red;font-family:'x
;color:lime;height:2px"></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval(R"_((() => { const q = (e, ...p) => p.map(k => getComputedStyle(e).getPropertyValue(k)).join();
        return [q(a, 'width', 'max-width', 'height', 'background-image', '--u'), q(b, 'color', 'margin-left', '--v', '--w', 'width'), q(i, 'color', 'height'), q(c, 'width', 'height', 'background-image'),
            q(e, 'width'), q(f, 'width', 'color', 'height')].join('|') + ' ' + [...document.styleSheets[0].cssRules].map(r => r.selectorText || r.media.mediaText) + ' ' + document.styleSheets[0].cssRules[3].style.length; })())_", &out, &err);
    const std::string want = "50px,50px,7px,none,|rgb(255, 0, 0),3px,,1,9px|rgb(255, 0, 0),auto|4px,3px,url(\"https://x/*y\")|6px|8px,rgb(0, 255, 0),2px "
                             "#a,#a,(min-width: 1px),#b,#c,#e 3";
    if (out != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", out.c_str(), err.c_str(), want.c_str());
    CHECK(out == want);
}

// An invalid list leaves the one before in place; values are those of Chromium
void test_font_family_grammar() {
    Browser b(300, 200, true);
    b.load_html("<!doctype html><style>p { font-family: Kept; font-family: Foo,,Arial } i { font: 10px Kept; font: 20px 1a }</style><p id=a></p><i id=i></i><canvas id=c></canvas>", Url::parse("https://fonts.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval(R"_((() => { const o = [], s = document.createElement('p').style;
        for (const v of ['Foo,', '1a', 'a 1b', '"Foo" bar', 'Foo/bar', 'Foo!', 'a.b', 'inherit, a', 'default', 'serif x', '#a', 'a:b', '@a']) { s.fontFamily = 'Kept'; s.fontFamily = v; if (s.fontFamily !== 'Kept' || CSS.supports('font-family', v)) o.push(v) }
        for (const v of ['"Foo"', '-a', '"a" , b c', 'a inherit', 'x serif', 'a b  c', "'a\"b'", 'Serif', '"', 'Foo,"b', "'a\\'b'", '\\66oo', 'a\\ b', '"inherit"', '"serif"']) { s.fontFamily = v; o.push(s.fontFamily) }
        const g = c.getContext('2d'); g.font = '20px Foo'; g.font = '30px 1a'; o.push(g.font, getComputedStyle(a).fontFamily, getComputedStyle(i).fontFamily + getComputedStyle(i).fontSize);
        return o.join('|') })())_", &out, &err);
    const std::string want = "Foo|-a|a, \"b c\"|\"a inherit\"|\"x serif\"|\"a b c\"|\"a\\\"b\"|serif|\"\"|Foo, b|\"a'b\"|foo|\"a b\"|\"inherit\"|\"serif\"|20px Foo|Kept|Kept10px";
    if (out != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", out.c_str(), err.c_str(), want.c_str());
    CHECK(out == want);
}

// The families count in the order of the list, generic ones too; without one of them the standard font is the last
void test_font_family_order() {
    Browser b(400, 300, true);
    b.load_html(R"(<!doctype html><script>const w = f => { const s = document.createElement('span'); s.style.fontFamily = f; s.textContent = 'The quick brown fox WM ill'; document.body.append(s);
        const r = s.offsetWidth + ' ' + s.offsetHeight + ' ' + getComputedStyle(s).fontFamily; s.remove(); return r }, same = (a, b) => w(a).replace(/[^ ]* */, '').split(' ')[0] + w(a).split(' ')[0] === w(b).replace(/[^ ]* */, '').split(' ')[0] + w(b).split(' ')[0]</script><body>)",
                Url::parse("https://family.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[w('serif') != w('monospace') && !same('sans-serif', 'monospace') && !same('serif', 'sans-serif'), same('monospace, serif', 'Monospace, monospace'), same('serif, monospace', 'serif'),"
                             " same('no such font, system-ui, monospace', 'sans-serif'), same('no sans mono font', 'serif'), same('ui-monospace, -apple-system, BlinkMacSystemFont', 'serif'),"
                             " same('\"monospace\", serif', 'monospace, serif'), same('math, monospace', 'monospace, serif'), same('\"sans-serif\", monospace', 'monospace, serif') && same('sans, monospace', 'cursive')].join()", &out, &err) && out == "true,true,true,true,true,true,true,true,true");
    CHECK(b.js_engine().eval("['system-ui', 'Monospace', '-apple-system, system-ui, \"My  Font\"', 'Cursive, \"serif\", Serif'].map(f => w(f).split(' ').slice(2).join(' ')).join('|')", &out, &err) &&
          out == "system-ui|monospace|-apple-system, system-ui, \"My  Font\"|cursive, \"serif\", serif");
}

// A point belongs to the box that is painted last: z-index: 0 and auto are one layer
void test_hit_order() {
    Browser b(400, 300, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0 } div, p { position: absolute; left: 0; margin: 0; width: 40px; height: 20px }</style>
        <div id=a style="top: 0; z-index: 0"></div><div id=b style="top: 0"></div><div id=c style="top: 30px"></div><div id=d style="top: 30px; z-index: 0"></div>
        <div id=e style="top: 60px; z-index: 1"></div><div id=f style="top: 60px; z-index: 0"></div><div id=g style="top: 60px; opacity: .9"></div>
        <div id=h style="top: 90px; z-index: -1"></div><p id=i style="top: 90px"></p>)", Url::parse("https://order.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[5, 35, 65, 95].map(y => document.elementFromPoint(5, y).id).join()", &out, &err) && out == "b,d,e,i");
}

// A declaration with an unknown keyword is dropped, the one before it stays
void test_unknown_keywords() {
    Styled p("#a { white-space: pre-wrap; white-space: -moz-pre-wrap !important; float: right; float: middle; clear: both; clear: all; visibility: hidden; visibility: maybe }"
             "#b { flex-direction: column; flex-direction: down; flex-wrap: wrap; flex-wrap: yes; object-fit: cover; object-fit: crop; text-align: right; text-align: middle }"
             "#c { white-space: pre; white-space: normal; float: left; float: none; pointer-events: none; pointer-events: auto }",
             "<div id=a></div><div id=b></div><div id=c></div>");
    CHECK(p["a"].white_space == WhiteSpace::PreWrap && p["a"].float_mode == FloatMode::Right && p["a"].clear_mode == ClearMode::Both && !p["a"].visible);
    CHECK(p["b"].flex_dir == FlexDir::Column && p["b"].flex_wrap == FlexWrap::Wrap && p["b"].object_fit == ObjectFit::Cover && p["b"].text_align == TextAlign::Right);
    CHECK(p["c"].white_space == WhiteSpace::Normal && p["c"].float_mode == FloatMode::None && !p["c"].pointer_events_none);
}

// The flex shorthand by its grammar, and the automatic minimum height of items in a column
void test_flex_column_minimum() {
    Styled p("#a { flex: 2 } #b { flex: 300px } #c { flex: 10% 3 4 } #d { flex: 1 1 0 } #e { flex: 0 auto } #f { flex: 5; flex: 1 2 3 } #g { flex: 5; flex: 1 4px 2 } #h { flex: none }",
             "<i id=a></i><i id=b></i><i id=c></i><i id=d></i><i id=e></i><i id=f></i><i id=g></i><i id=h></i>");
    auto is = [&](const char* id, float grow, float shrink, const Length& basis) {
        return p[id].flex_grow == grow && p[id].flex_shrink == shrink && p[id].flex_basis == basis;
    };
    CHECK(is("a", 2, 1, Length::pct(0)) && is("b", 1, 1, Length::px(300)) && is("c", 3, 4, Length::pct(10)) && is("d", 1, 1, Length::px(0)));
    CHECK(is("e", 0, 1, Length::auto_len()) && is("f", 5, 1, Length::pct(0)) && is("g", 5, 1, Length::pct(0)) && is("h", 0, 0, Length::auto_len()));

    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0 } .c { display: flex; flex-direction: column; width: 100px } i { display: block; height: 300px }</style>
        <div class=c style="min-height:100px"><div id=a style="flex:1 0 100px"><i></i></div><div id=b style="height:20px"></div></div>
        <div class=c style="height:200px"><div id=c style="flex:1 1 0"><i></i></div></div>
        <div class=c style="height:200px"><div id=d style="flex:1 1 0;min-height:0"><i></i></div></div>
        <div class=c style="height:200px"><div id=e style="min-height:0"><i></i></div></div>
        <div class=c style="height:200px"><div id=f style="flex:1;overflow:hidden"><i></i></div></div>
        <div class=c><div id=g style="flex:1;min-height:0"><i></i></div></div>
        <div class=c style="height:200px"><div id=h style="flex:1;max-height:250px"><i></i></div></div>)", Url::parse("https://flex.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("a").h == 300.0f && rect("b").y == 300.0f && rect("c").h == 300.0f && rect("d").h == 200.0f);
    CHECK(rect("e").h == 200.0f && rect("f").h == 200.0f && rect("g").h == 300.0f && rect("h").h == 250.0f);
}

// Stretched items of a row get the height of the line, also when that is less than their content
void test_flex_row_limit() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0 } .r { display: flex; width: 300px; max-height: 100px } .c { display: flex; flex-direction: column; width: 200px } .s { flex: 1; min-height: 0; overflow: hidden } i { display: block; height: 400px } b { display: block; height: 20px }</style>
        <div class=r id=a><div class=c id=a1><b></b><div class=s id=a2><i></i></div><b></b></div></div>
        <div class=r><div id=b1 style="overflow:auto"><i></i></div><div id=b2 style="min-height:150px"><i></i></div><div id=b3 style="height:120px"><i></i></div></div>
        <div class=r style="flex-wrap:wrap"><div id=c1><i></i></div></div>
        <div class=r style="align-items:flex-start"><div id=d1><i></i></div></div>)", Url::parse("https://flex.test/"));
    b.update();
    auto h = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box.h; };
    CHECK(h("a") == 100.0f && h("a1") == 100.0f && h("a2") == 60.0f);
    CHECK(h("b1") == 100.0f && h("b2") == 150.0f && h("b3") == 120.0f && h("c1") == 400.0f && h("d1") == 400.0f);
}

// CSS Sizing 4, 5.1: a height by aspect-ratio is definite for the percentages inside
void test_ratio_height() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0; width: 200px } .p { height: 100% }</style>
        <div style="aspect-ratio:44/32;width:22px" id=f><div id=g class=p></div></div>
        <div style="aspect-ratio:2;width:100px;display:flex" id=h><div id=i><div id=j style="height:50%"></div></div></div>
        <div style="aspect-ratio:2;min-height:150px" id=k><div id=l class=p></div></div><div style="aspect-ratio:2;max-height:50px" id=m><div id=n class=p></div></div>
        <div style="aspect-ratio:4" id=o><div id=p class=p></div><div style="height:90px"></div></div>
        <div style="aspect-ratio:2;display:flex;flex-direction:column" id=q><div id=r style="flex:1"></div></div>)", Url::parse("https://ratio.test/"));
    b.update();
    std::string got;
    for (char id = 'f'; id <= 'r'; ++id) got += std::to_string(static_cast<int>(b.layout_root()->find_box(b.document()->get_element_by_id(std::string(1, id)))->border_box.h)) + " ";
    CHECK(got == "16 16 50 50 25 150 150 50 50 140 50 100 100 ");
}

// getComputedStyle() answers for the text, list, table and border properties
void test_computed_answers() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><p id=a style="font:20px 'Foo Bar',monospace;text-transform:uppercase;text-indent:10px;letter-spacing:2px;text-decoration:underline;border-top:1px dashed red;list-style-type:square">x</p>
        <span id=b style="vertical-align:sub;color:lime;border-collapse:collapse;border-spacing:3px;text-align:left">x</span><s id=c style="vertical-align:4px">x</s>)", Url::parse("https://computed.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval("['a','b','c'].map(i=>{const c=getComputedStyle(document.getElementById(i));return [c.fontFamily,c.textTransform,c.textIndent,c.letterSpacing,"
                       "c.textDecorationLine,c.borderTopStyle,c.borderLeftStyle,c.borderLeftColor,c.listStyleType,c.verticalAlign,c.borderCollapse,c.borderSpacing,c.textAlign,c.lineHeight].join('|')}).join('\\n')", &out, &err);
    CHECK(out == "\"Foo Bar\", monospace|uppercase|10px|2px|underline|dashed|none|rgb(0, 0, 0)|square|baseline|separate|0px|start|normal\n"
                 "serif|none|0px|normal|none|none|none|rgb(0, 255, 0)|disc|sub|collapse|3px|left|normal\n"
                 "serif|none|0px|normal|line-through|none|none|rgb(0, 0, 0)|disc|4px|separate|0px|start|normal");
}

// Keywords, sizes that depend on the parent, the smaller default of monospace, `font` in the order of the cascade
void test_font_sizes() {
    auto fonts = std::make_shared<FontEngine>();
    Browser b(800, 600, true, DeviceProfile::Desktop, fonts);
    b.load_html(R"(<!doctype html><style>.o { font-size: 30px } .o { font: 20px serif } .p { font: 20px/2 serif; font-size: 30px } tt, pre { font-family: monospace } tt, u { display: block }</style>
        <p id=a style="font-size:smaller"></p><p id=b style="font-size:larger"></p><p id=c style="font-size:xxx-large"></p><p id=d style="font-size:0">text</p>
        <tt id=e><u id=e1 style="font-size:1.2em"></u></tt><pre><tt id=f></tt></pre><tt id=g style="font-family:Arial,monospace"></tt>
        <p style="font-size:20px"><tt id=h></tt></p><tt id=i style="font-size:small"></tt><p id=j class=o></p><p id=k class=p></p>
        <p id=l style="font-size:300px"></p><p id=m style="font-family:monospace,monospace;font-size:1em"></p><p id=n style="font:italic 1em monospace"></p>)", Url::parse("https://font.test/"));
    b.update();
    auto style = [&](const char* id) -> const ComputedStyle& { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->style; };
    auto size = [&](const char* id, float px) { return std::fabs(style(id).font_size - px) < 0.01f; };
    CHECK(size("a", 13.3333f) && size("b", 19.2f) && size("c", 48.0f) && size("d", 0.0f) && size("l", 300.0f));
    CHECK(size("e", 13.0f) && size("e1", 15.6f) && size("f", 13.0f) && size("g", 16.0f) && size("h", 20.0f) && size("i", 12.0f));
    CHECK(size("m", 16.0f) && size("n", 13.0f));
    CHECK(size("j", 20.0f) && size("k", 30.0f) && style("k").line_height == 2.0f);
    CHECK(b.layout_root()->find_box(b.document()->get_element_by_id("d"))->border_box.h == 0.0f);

    // The shorthand: any number from 1 to 1000 is a weight, functions and slashes may have spaces
    b.load_html(R"(<!doctype html><style>p { font: italic 700 20px/2 monospace }</style><p id=a style="font:420 .875rem / 1.25rem 'A B', serif"></p>
        <p id=b style="font:oblique 10deg condensed bold clamp(1rem, 5vw, 2rem)/1.5 serif"></p><p id=c style="font:12px"></p><p id=d style="font:900 serif"></p>
        <p id=e style="font:12px/x serif"></p><p id=f style="font:small-caps 0/0 a"></p><p id=g style="font:menu"></p>)", Url::parse("https://font.test/"));
    b.update();
    CHECK(size("a", 14.0f) && style("a").font_weight == 420 && !style("a").font_italic && std::fabs(style("a").line_height * 14.0f - 20.0f) < 0.01f);
    CHECK(size("b", 32.0f) && style("b").font_weight == 700 && style("b").font_italic && style("b").line_height == 1.5f);
    for (const char* bad : {"c", "d", "e"}) CHECK(size(bad, 20.0f) && style(bad).font_weight == 700 && style(bad).font_italic && style(bad).line_height == 2.0f);
    CHECK(size("f", 0.0f) && size("g", 13.3333f) && style("g").font_weight == 400);

    // line-height: normal is that of the font
    b.load_html(R"(<!doctype html><p id=a style="font-size:20px">x</p><p id=b style="font-size:20px;line-height:1.5">x</p>)", Url::parse("https://font.test/"));
    b.update();
    const ComputedStyle& st = style("a");
    const FontMetrics m = fonts->metrics(st.font_family, 20.0f, 400, false);
    const float h = b.layout_root()->find_box(b.document()->get_element_by_id("a"))->border_box.h;
    CHECK(h >= std::round(m.ascent) + std::round(m.descent) && h < 27.0f);
    CHECK(b.layout_root()->find_box(b.document()->get_element_by_id("b"))->border_box.h == 30.0f);
}

// Inline boxes have margins, borders and padding on their own sides, generated content and a baseline
void test_inline_boxes() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0; font: 20px/30px sans-serif } p, div { margin: 0; width: 600px }
        .i { display: inline-block; width: 10px; height: 40px } .e::before { content: ''; display: inline-block; width: 12px; height: 12px }
        .r { position: relative; top: 5px } .r i { position: absolute; left: 0; top: 0; width: 3px; height: 3px }</style>
        <p><i class=i id=a0></i><a id=a style="margin-left:7px;padding:2px 5px 3px 11px;border:1px solid red;background:blue">text</a><i class=i id=a1></i></p>
        <p>x<b class=i id=b1></b></p>
        <p id=c><span class=e id=c1></span><i class=i id=c2></i></p>
        <p>word <span class=r id=d>rel<i id=d1></i></span></p>
        <p><b>one</b><i class=i id=e1 style="position:absolute"></i> two</p>
        <p style="width:60px"><span id=f style="background:red;padding:0 4px">aaaa bbbb cccc</span></p>
        <p>x<i class=i id=g1 style="height:10px;vertical-align:6px"></i><i class=i id=g2 style="height:10px"></i></p>
        <p id=h style="display:inline-block;width:auto"><u style="padding:0 9px 0 0">ab</u><u style="margin-left:4px">cd</u></p>)", Url::parse("https://inline.test/"));
    b.update();
    auto rect = [&](const char* id) {
        Rect r;
        CHECK(b.layout_root()->node_rect(b.document()->get_element_by_id(id), r));
        return r;
    };
    auto near = [](float x, float y) { return std::fabs(x - y) < 0.1f; };
    const LayoutBox* a = b.layout_root()->find_box(b.document()->get_element_by_id("a"));
    CHECK(a && near(a->border_box.x, 17.0f) && near(a->content_box.x, 29.0f) && a->inline_runs.size() == 1);
    CHECK(a && near(a->inline_runs[0].rect.x, 29.0f) && near(a->border_box.w, a->inline_runs[0].rect.w + 18.0f) && near(a->border_box.h, a->content_box.h + 7.0f));
    CHECK(near(rect("a1").x, rect("a").x + rect("a").w));
    CHECK(b.layout_root()->find_box(b.document()->get_element_by_id("b1"))->border_box.y >= 40.0f); // the box stands on the baseline
    CHECK(near(rect("c1").w, 12.0f) && near(rect("c2").x, 12.0f));
    CHECK(near(rect("d1").x, rect("d").x) && near(rect("d1").y, rect("d").y) && rect("d").x > 40.0f);
    CHECK(rect("e1").x > 20.0f);
    CHECK(rect("f").h > 60.0f && rect("f").w <= 60.0f);
    CHECK(near(rect("g2").y - rect("g1").y, 6.0f));
    const Rect h = rect("h");
    CHECK(h.h < 31.0f && h.w > 13.0f);
}

// The shorthands of the grid give the same tracks as the single properties
void test_grid_shorthands() {
    Browser b(800, 600, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0 } div { display: grid; width: 500px; font: 10px/10px sans-serif }
        i { display: block } .n { grid-area: n } .s { grid-area: s } .c { grid-area: c }</style>
        <div style="grid-template: 20px 1fr / 100px minmax(0, 1fr); grid-template-areas: 'n n' 's c'"><i class=n id=a1></i><i class=s id=a2></i><i class=c id=a3>x</i></div>
        <div style="grid-template:[top a]'n n' 20px [mid]'s c'/100px 1fr"><i class=n id=b1></i><i class=s id=b2></i><i class=c id=b3>x</i></div>
        <div style="grid-template: 'n n' 's c' 30px / auto 100px"><i class=n>x</i><i class=s id=c2></i><i class=c id=c3>x</i></div>
        <div style="grid: auto-flow 15px 25px / 1fr 4fr"><i id=d1></i><i id=d2></i><i id=d3></i><i></i><i id=d5></i></div>
        <div style="grid-auto-columns: 10px; grid: 40px / auto-flow 50px"><i></i><i id=e2></i><i id=e3></i></div>
        <div style="grid-template-rows: 10px; grid-auto-rows: 20px"><i></i><i id=f2></i></div>
        <div style="grid-template: 10px / 100px; grid-template: none"><i id=g1>x</i></div>
        <div style="grid-template-columns: 100px; grid-template-columns: none"><i id=g2>x</i></div>)", Url::parse("https://grid.test/"));
    b.update();
    auto rect = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id))->border_box; };
    CHECK(rect("a1").w == 500.0f && rect("a1").h == 20.0f && rect("a2").w == 100.0f && rect("a3").x == 100.0f && rect("a3").w == 400.0f);
    CHECK(rect("b1").h == 20.0f && rect("b2").w == 100.0f && rect("b3").h == 10.0f && rect("b3").w == 400.0f);
    CHECK(rect("c2").w == 400.0f && rect("c3").h == 30.0f);
    CHECK(rect("d1").h == 15.0f && rect("d2").x == 100.0f && rect("d3").h == 25.0f && rect("d5").h == 15.0f);
    CHECK(rect("e2").x == 50.0f && rect("e3").x == 100.0f && rect("e2").h == 40.0f);
    CHECK(rect("f2").h == 20.0f && rect("g1").w == 500.0f && rect("g2").w == 500.0f);
}

// All sheets of a page apply, however many it has
void test_many_style_sheets() {
    std::string page = "<!doctype html>";
    for (int i = 0; i < 300; ++i) page += "<style>#p" + std::to_string(i) + "{height:" + std::to_string(i + 1) + "px}</style>";
    for (int i = 0; i < 300; ++i) page += "<p id=p" + std::to_string(i) + "></p>";
    Browser b(320, 200, true);
    b.load_html(page, Url::parse("https://sheets.test/"));
    for (int pass = 0; pass < 2; ++pass) {
        b.update();
        int wrong = 0;
        for (int i = 0; i < 300; ++i) {
            const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id("p" + std::to_string(i)));
            wrong += !box || box->border_box.h != static_cast<float>(i + 1);
        }
        CHECK(wrong == 0);
        CHECK(b.js_engine().eval("document.head.appendChild(document.createElement('style')).textContent = 'b{color:red}'"));
    }
}

// Animated colors reach the text of the element and what inherits them, and nothing else
void test_animated_text_color() {
    const std::string page =
        "<!doctype html><style>body { color: #000 } #t, #t2 { color: #000; transition: color .4s } .g { color: #f00 !important } i { color: #00f }"
        "#t2 p::after { content: 'arrow'; position: absolute } #t2::before { content: 'pre'; display: block } #t2::after { content: 'post'; display: block; color: #00f }"
        "#t2 { border-bottom: 1px solid; outline: 1px solid; box-shadow: 0 0 2px; text-decoration: underline } #m { transition: background .4s, opacity .4s } .bg { background: #0f0; opacity: .5 }"
        "@keyframes k { from { color: #000 } to { color: #f00 } } .k { animation: k .4s 1 }</style>"
        "<p id=o>out <a id=t>link <b id=b>bold</b> <i>own</i></a></p><div id=t2>block <b>bold</b> <i>own</i><p>inner</p><table><tr><td>cell</table></div><ul><li id=m>item</ul>";
    Browser b(320, 200, true);
    b.load_html(page, Url::parse("https://trans.test/"));
    b.update();
    // Colors of the runs by their text; also checks that a layout gives the same
    auto colors = [&]() {
        std::map<std::string, int> red;
        std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
            for (const InlineRun& r : box.inline_runs) red[std::string(trim_view(r.text))] = r.color.b ? -1 : r.color.r;
            for (const auto& ch : box.children) walk(*ch);
        };
        walk(*b.layout_root());
        const std::string shown = painted_text(*b.layout_root());
        b.document()->root->owner_doc->dirty_layout = true;
        b.update();
        CHECK(shown == painted_text(*b.layout_root()));
        return red;
    };
    auto run = [&](const char* js) { CHECK(b.js_engine().eval(js)); b.update(); };
    auto ticks = [&](int n) {
        const LayoutBox* before = b.layout_root();
        while (n--) { b.tick_frame(false, 0.05f); b.update(); }
        CHECK(b.layout_root() == before); // no layout per frame
    };
    auto all = [&](bool block, auto ok) {
        auto c = colors();
        CHECK(c["own"] == -1 && c["out"] == 0);
        CHECK(ok(c[block ? "block" : "link"]) && ok(c["bold"]) && (!block || (ok(c["inner"]) && ok(c["cell"]) && ok(c["pre"]) && ok(c["arrow"]) && c["post"] == -1)));
    };
    auto black = [](int r) { return r == 0; };
    auto red = [](int r) { return r == 255; };
    auto between = [](int r) { return r > 20 && r < 235; };
    for (const bool block : {false, true}) {
        // The other element is hidden, as its words are the same
        run(block ? "var t=document.getElementById('t2');document.getElementById('t').textContent=''" :
                    "var t=document.getElementById('t'),t2=document.getElementById('t2');t2.style.display='none'");
        if (block) run("t.style.display=''");
        run("t.className='g'");
        all(block, black);
        ticks(4);
        all(block, between);
        run("t.className=''"); // back in the middle: from the current color
        all(block, between);
        ticks(3);
        run("t.className='g'");
        all(block, between);
        run("t.querySelector('b').title='x'"); // restyled alone while the parent changes
        ticks(12);
        CHECK(b.active_transition_count() == 0);
        all(block, red);
        run("t.className=''");
        ticks(3);
        all(block, between);
        run("document.body.className='any'");
        ticks(12);
        all(block, black);
        run("t.style.transition='none';t.className='k'");
        ticks(4);
        all(block, [](int r) { return r > 20; }); // how far depends on the clock, which all animations of a page share
        run("t.className='';t.style.transition=''");
        ticks(12);
        all(block, black);
    }

    // The background of a list item is behind its text, but not behind the marker
    run("document.getElementById('m').className='bg'");
    for (int k = 0; k < 10; ++k) {
        b.tick_frame(false, 0.05f);
        b.update();
        colors();
    }

    // Nested animations that start with the same color; many, as the order of their addresses is random
    std::string nested = "<!doctype html><style>@keyframes r { from { color: #000 } to { color: #f00 } } @keyframes g { from { color: #000 } to { color: #0f0 } }"
                         ".r { animation: r .4s linear both } .g { animation: g .4s linear both }</style>";
    for (int i = 0; i < 12; ++i) nested += "<div class=r>r <p class=g>g <b>g</b> <i class=r>r</i></p><span class=g>g</span></div>";
    b.load_html(nested, Url::parse("https://trans.test/"));
    b.update();
    for (int k = 1; k <= 12; ++k) {
        ticks(1);
        const std::string shown = painted_text(*b.layout_root());
        bool ok = true;
        std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
            for (const InlineRun& r : box.inline_runs) {
                const std::string_view t = trim_view(r.text);
                if (t.empty()) continue;
                const int on = t == "r" ? r.color.r : r.color.g, off = t == "r" ? r.color.g : r.color.r;
                ok &= off == 0 && r.color.b == 0 && (k < 3 || on > 20) && (k < 9 || on == 255);
            }
            for (const auto& ch : box.children) walk(*ch);
        };
        walk(*b.layout_root());
        CHECK(ok);
        b.document()->root->owner_doc->dirty_layout = true;
        b.update();
        CHECK(shown == painted_text(*b.layout_root()));
    }
}

// Names and mixtures of colors (CSS Color 4 and 5)
void test_colors() {
    auto is = [](const char* text, int r, int g, int b, int a = 255) {
        Color c;
        const bool ok = parse_css_color(text, c) && std::abs(c.r - r) <= 1 && std::abs(c.g - g) <= 1 && std::abs(c.b - b) <= 1 && std::abs(c.a - a) <= 1;
        if (!ok) std::fprintf(stderr, "color: %s gives %d %d %d %d\n", text, c.r, c.g, c.b, c.a);
        return ok;
    };
    CHECK(is("darkorange", 255, 140, 0) && is("DeepPink", 255, 20, 147) && is("lightsteelblue", 176, 196, 222) && is("peru", 205, 133, 63));
    CHECK(is("color-mix(in srgb, red, blue)", 128, 0, 128) && is("color-mix(in oklab, red, blue)", 140, 83, 162) && is("color-mix(in xyz, red, lime)", 188, 188, 0));
    CHECK(is("color-mix(in lab, #123456, #123456)", 18, 52, 86) && is("color-mix(in lch, #345 30%, #334455)", 51, 68, 85) && is("color-mix(in hwb, red, lime)", 255, 255, 0));
    CHECK(is("color-mix(in lch, gray, red 0%)", 128, 128, 128) && is("color-mix(in oklab, #000 20%, transparent)", 0, 0, 0, 51));
    Color c;
    CHECK(!parse_css_color("color-mix(in foo, red, blue)", c) && !parse_css_color("color-mix(in lch shortest hue, red, blue)", c));
}

// All forms of a color on a white page, as the reference paints them; - is none. The current color is rgb(10 120 230)
void test_color_syntax() {
    const std::string_view cases = R"_(rgb(10%,20,30%) => -
rgb(10%,20%,30%) => 26,51,77
rgb(10,20,30) => 10,20,30
rgb(10,20,30,50%) => 132,137,142
rgb(10,20,30,.5) => 132,137,142
rgb(none,0,0) => -
rgb(1,2,3,none) => -
rgb(1 2 3,.5) => -
rgb(1,2,3/.5) => -
rgb(10% 20 30%) => 26,20,77
rgb(none 20 none / none) => 255,255,255
rgb(none 20 none / .5) => 127,137,127
rgba(1 2 3) => 1,2,3
rgb(1,2) => -
rgb(1 2) => -
rgb(1.5,2.5,3.5) => 2,3,4
rgb(300,-20,5) => 255,0,5
rgb(calc(10 + 5),2,3) => 15,2,3
rgb(calc(10% + 5%),2%,3%) => 38,5,8
rgb(calc(10%),2,3) => -
rgb(10deg,2,3) => -
rgb(,1,2) => -
rgb(1,2,3,) => -
rgb() => -
rgb( 1 , 2 , 3 ) => 1,2,3
rgb(1, 2 3) => -
hsl(1,2,3) => -
hsl(120,50%,40%) => 51,153,51
hsl(120deg,50%,40%,.5) => 153,204,153
hsl(.5turn,50%,40%,50%) => 153,204,204
hsl(none,50%,40%) => -
hsl(120,none,40%) => -
hsl(120 50 40) => 51,153,51
hsl(120 50% 40) => 51,153,51
hsl(none 50% 40%) => 153,51,51
hsl(120 none 40%) => 102,102,102
hsl(120 150% 40%) => 0,204,0
hsl(120 -50% 40%) => 102,102,102
hsl(120 50% 140%) => 255,255,255
hsl(50% 50% 40%) => -
hsl(50%,50%,40%) => -
hsla(120 50 40 / .5) => 153,204,153
hwb(120 20% 30%) => 51,179,51
hwb(120 20 30) => 51,179,51
hwb(120,20%,30%) => -
hwb(120 60% 80%) => 109,109,109
hwb(none none none) => 255,0,0
lab(50 40 20) => 185,88,87
lab(50% 40% 20%) => 199,76,80
lab(50,40,20) => -
lab(150 40 20) => 255,224,218
lch(50 40 200) => 0,136,141
lch(50% 40% 200deg) => 0,142,152
lch(50 -40 200) => 119,119,119
oklab(.5 .1 .1) => 161,66,3
oklab(50% 50% 20%) => 192,0,35
oklch(.6 .2 150) => 0,159,52
oklch(.6 .4 150) => 0,179,0
oklch(60% 50% 150) => 0,159,52
oklch(1.5 .2 150) => 140,255,180
color(srgb .2 .4 .6) => 51,102,153
color(srgb 20% 40% 60% / 50%) => 153,178,204
color(srgb 1.2 .4 -.1) => 255,102,0
color(srgb .2 .4) => -
color(srgb .2) => -
color(srgb) => -
color(srgb .2 .4 .6 .8) => -
color(srgb-linear .2 .4 .6) => 124,170,203
color(display-p3 .2 .4 .6) => 27,104,157
color(display-p3 1 0 0) => 255,0,0
color(display-p3-linear .2 .4 .6) => -
color(a98-rgb .2 .4 .6) => 0,102,156
color(prophoto-rgb .2 .4 .6) => 0,130,176
color(rec2020 .2 .4 .6) => 0,120,168
color(xyz .2 .4 .6) => 0,201,198
color(xyz-d50 .2 .4 .6) => 0,202,227
color(xyz-d65 .2 .4 .6) => 0,201,198
color(srgb none none .5) => 0,0,128
color(foo .2 .4 .6) => -
color(srgb,.2,.4,.6) => -
rgb(from red r g b) => 255,0,0
rgb(from red g r b) => 0,255,0
rgb(from red r g b / 50%) => 255,127,127
rgb(from red r g b / alpha) => 255,0,0
rgb(from #12345678 r g b / alpha) => 143,159,175
rgb(from #12345678 r g b) => 143,159,175
rgb(from #12345678 r g b / calc(alpha / 2)) => 199,207,215
rgb(from red, r, g, b) => -
rgb(from red r g) => -
rgb(from red) => -
rgb(from red r g b 50%) => -
rgb(from #224466 calc(r * 2) calc(g + 10) b) => 68,78,102
rgb(from #224466 calc(r / 255 * 100%) g b) => 34,68,102
rgb(from #224466 r 50% none) => 34,128,0
rgb(from #224466 max(r, g) min(r, g) clamp(0, b, 50)) => 68,34,50
rgb(from #224466 h g b) => -
rgb(from #224466 R G B) => 34,68,102
rgb(from currentColor r g b / .5) => 132,187,242
rgb(from currentcolor calc(255 - r) calc(255 - g) calc(255 - b)) => 245,135,25
rgb(from rgb(from red g r b) b g r) => 0,255,0
rgb(from color-mix(in srgb, red, blue) r g b) => 128,0,128
rgb(from hsl(120 50% 40%) r g b) => 51,153,51
rgba(from red r g b / .3) => 255,178,178
rgb(from oklch(.7 .3 150) r g b) => 0,203,0
rgb(from rgb(none 10 20) r g b) => 0,10,20
rgb(from rgb(300 -20 5) r g b) => 255,0,5
rgb(from foo r g b) => -
rgb(from red calc(r + 10%) g b) => -
rgb(from red calc(r) calc(pi * 10) b) => 255,31,0
hsl(from red h s l) => 255,0,0
hsl(from red calc(h + 120) s l) => 0,255,0
hsl(from red calc(h + 120deg) s l) => -
hsl(from #224466 h s calc(l + 20)) => 60,119,178
hsl(from #224466 h calc(s * 1%) calc(l * 1%)) => 34,68,102
hsl(from #224466 h 100% 50% / alpha) => 0,128,255
hsl(from #808080 h s l) => 128,128,128
hsl(from #808080 h 50% l) => 192,65,65
hsl(from oklch(.7 .3 150) h s l) => 0,203,0
hsla(from red h s l / .5) => 255,127,127
hwb(from red h w b) => 255,0,0
hwb(from #224466 h calc(w + 10) b) => 60,81,102
hwb(from #224466 h w b / .5) => 144,161,178
hwb(from #224466 h 50% 50%) => 128,128,128
lab(from #224466 l a b) => 34,68,102
lab(from #224466 calc(l + 10) a b) => 60,91,127
lab(from #224466 l 0 0) => 65,65,65
lch(from #224466 l c h) => 34,68,102
lch(from #224466 l c calc(h + 180)) => 79,63,27
lch(from #224466 l 0 h) => 65,65,65
oklab(from #224466 l a b) => 34,68,102
oklab(from #224466 calc(l + .1) a b) => 61,96,132
oklab(from #224466 l b a) => 0,77,80
oklch(from #224466 l c h) => 34,68,102
oklch(from #224466 calc(l * 1.2) c h) => 54,89,124
oklch(from #224466 .8 c h) => 156,194,234
oklch(from #224466 80% c h / 50%) => 205,224,244
oklch(from #224466 l calc(c * 2) calc(h + 90)) => 111,22,89
oklch(from currentColor clamp(0, (.6 - l) * infinity, 1) 0 h) => 255,255,255
oklch(from white l c h) => 255,255,255
oklch(from oklch(.7 .3 150) l c h) => 0,203,0
oklch(from oklch(.7 .3 150) l calc(c / 2) h) => 76,184,106
color(from #224466 srgb r g b) => 34,68,102
color(from #224466 srgb r g b / .5) => 144,161,178
color(from #224466 srgb calc(r * 2) g b) => 68,68,102
color(from #224466 srgb x y z) => -
color(from #224466 xyz x y z) => 34,68,102
color(from #224466 xyz-d50 x y z) => 34,68,102
color(from #224466 xyz-d50 r g b) => -
color(from #224466 srgb-linear r g b) => 34,68,102
color(from #224466 display-p3 r g b) => 34,68,102
color(from #224466 rec2020 r g b) => 34,68,102
color(from #224466 a98-rgb r g b) => 34,68,102
color(from #224466 prophoto-rgb r g b) => 34,68,102
color(from color(display-p3 1 0 0) display-p3 r g b) => 255,0,0
color(from color(display-p3 1 0 0) srgb r calc(g + .3) b) => 255,19,0
rgb(from light-dark(red, blue) r g b) => 255,0,0
rgb(from transparent r g b / alpha) => 255,255,255
rgb(from rgb(0 0 255 / none) r g b / alpha) => 255,255,255
color-mix(in srgb, red, blue) => 128,0,128
color-mix(in srgb, currentColor, blue) => 5,60,243
color-mix(in oklab, currentColor 20%, transparent) => 206,228,250
color-mix(in oklch, rgb(from red g r b), blue) => 0,187,227
color-mix(in srgb, color(srgb 1.5 0 0), black) => 191,0,0
color-mix(in srgb, rgb(none 0 0), rgb(200 100 50)) => 200,50,25
color-mix(in oklch, oklch(.6 .2 none), oklch(.5 .1 200)) => 0,137,148
color-mix(in hsl, hsl(120 none 50%), hsl(60 100% 50%)) => 128,255,0
color-mix(in display-p3, red, blue) => 128,10,145
color-mix(in rec2020, red, blue) => 162,19,147
color-mix(in a98-rgb, red, blue) => 128,0,128
color-mix(in prophoto-rgb, red, blue) => 186,3,157
color-mix(in xyz-d50, red, blue) => 188,0,188
color-mix(red, blue) => -
color-mix(in srgb, red 20%, blue 30%) => 178,127,204
color-mix(in srgb, 20% red, blue) => 51,0,204
color-mix(in srgb, red calc(10% + 10%), blue) => 51,0,204
color-mix(in srgb, red 0%, blue 0%) => -
color-mix(in srgb, red 120%, blue) => -
color-mix(in srgb, red) => -
color-mix(in srgb, red, blue, lime) => -
color-mix(in srgb shorter hue, red, blue) => -
alpha(from red / .5) => -
contrast-color(red) => -
contrast-color(white) => -
device-cmyk(0 1 1 0) => -
#12345 => -
#1234 => 192,196,201
Red => 255,0,0
CanvasText => 0,0,0
Canvas => 255,255,255
LinkText => 0,0,238
ButtonFace => 239,239,239
GrayText => 128,128,128
Highlight => 51,103,209
AccentColor => -
-webkit-link => 0,0,238
-internal-light-dark(red, blue) => -
)_";
    for (size_t at = 0; at < cases.size();) {
        const size_t end = cases.find('\n', at), sep = cases.find(" => ", at);
        const std::string text(cases.substr(at, sep - at)), want(cases.substr(sep + 4, end - sep - 4));
        at = end + 1;
        Color c;
        int r = 0, g = 0, b = 0;
        const bool found = parse_css_color_with_current(text, Color::rgb(10, 120, 230), c);
        auto near = [&](int got, int shown) { return std::abs((got * c.a + 255 * (255 - c.a)) / 255 - shown) <= 1; };
        const bool ok = want == "-" ? !found : found && std::sscanf(want.c_str(), "%d,%d,%d", &r, &g, &b) == 3 && near(c.r, r) && near(c.g, g) && near(c.b, b);
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  %s gives %d: %d %d %d %d, not %s\n", text.c_str(), found, c.r, c.g, c.b, c.a, want.c_str());
    }
    // The current color in the properties, and the text of a declaration
    Browser b(800, 600, true);
    b.load_html("<style>div{color:rgb(10,120,230)}p{color:rgb(from currentColor b g r);background:rgb(from currentColor r g b / 50%);text-decoration:underline color-mix(in srgb,currentColor,black)}</style><div><p id=p>x",
                Url::parse("https://color.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval("const s = getComputedStyle(p); p.style.borderColor = 'hwb(120 20% 30%)'; p.style.outlineColor = 'rgb(from #224466 R G B)';"
                       "s.color + s.backgroundColor + s.textDecorationColor + p.style.borderTopColor + p.style.outlineColor + CSS.supports('color', 'rgb(from currentColor r g b)')", &r, &e);
    CHECK(r == "rgb(230, 120, 10)rgba(230, 120, 10, 0.5)rgb(115, 60, 5)rgb(51, 179, 51)rgb(from rgb(34, 68, 102) r g b)true");
    if (e.size() || r.find("true") == std::string::npos) std::fprintf(stderr, "  %s %s\n", r.c_str(), e.c_str());
}

// Borders, outlines and column rules: styles by side, widths in whole pixels, what attributes of HTML set
void test_border_sides() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:10px/10px monospace;color:rgb(10,20,30)}.t{width:20px;height:10px;margin:3px}</style><body><table border><tr><td>x</table><table border=5 cellspacing=4><tr><td>x<th>y</table><table border=0><tr><td>x</table><table border=2 bordercolor=red><tr><td>x</table><img border=3 width=5 height=5><img border=0 width=5 height=5><hr><hr size=5 color=red><hr noshade><fieldset>f</fieldset><button>b</button><input><textarea></textarea><iframe width=9 height=9></iframe><iframe frameborder=0 width=9 height=9></iframe><select><option>x</select><div id=d class=t></div>)_",
                Url::parse("https://border.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((() => {
        const S = ['top', 'right', 'bottom', 'left'], o = [], d = document.getElementById('d');
        const f = e => { const c = getComputedStyle(e), q = p => { const v = S.map(s => c.getPropertyValue('border-' + s + '-' + p)); return v.every(x => x == v[0]) ? v[0] : v.join(' ') };
            return q('width') + ' | ' + q('style') + ' | ' + q('color') };
        for (const e of document.querySelectorAll('table,td,th,img,hr,fieldset,button,input,textarea,iframe,select')) o.push(e.localName + ' => ' + f(e));
        window.check = t => { d.style.cssText = t; const c = getComputedStyle(d); return f(d) + (t.startsWith('outline') ? ' # ' + [c.outlineWidth, c.outlineStyle, c.outlineColor].join() : '') + ' ' + d.offsetWidth + 'x' + d.offsetHeight };
        return o.join('\n') })())_", &got, &e);
    const std::string_view elements = R"_(table => 1px | outset | rgb(128, 128, 128)
td => 1px | inset | rgb(128, 128, 128)
table => 5px | outset | rgb(128, 128, 128)
td => 1px | inset | rgb(128, 128, 128)
th => 1px | inset | rgb(128, 128, 128)
table => 0px | none | rgb(128, 128, 128)
td => 0px | none | rgb(10, 20, 30)
table => 2px | solid | rgb(255, 0, 0)
td => 1px | solid | rgb(255, 0, 0)
img => 3px | solid | rgb(10, 20, 30)
img => 0px | solid | rgb(10, 20, 30)
hr => 1px | inset | rgb(128, 128, 128)
hr => 1px | solid | rgb(255, 0, 0)
hr => 1px | solid | rgb(128, 128, 128)
fieldset => 2px | groove | rgb(239, 239, 239)
button => 2px | outset | rgb(0, 0, 0)
input => 2px | inset | rgb(118, 118, 118)
textarea => 1px | solid | rgb(118, 118, 118)
iframe => 2px | inset | rgb(10, 20, 30)
iframe => 0px | inset | rgb(10, 20, 30)
select => 1px | solid | rgb(118, 118, 118))_";
    CHECK(got == elements);
    if (got != elements) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
    const std::string_view cases = R"_(border:1px => 0px | none | rgb(10, 20, 30) 20x10
border:red => 0px | none | rgb(255, 0, 0) 20x10
border:1px red => 0px | none | rgb(255, 0, 0) 20x10
border:solid => 3px | solid | rgb(10, 20, 30) 26x16
border:solid red => 3px | solid | rgb(255, 0, 0) 26x16
border:dashed => 3px | dashed | rgb(10, 20, 30) 26x16
border:0 => 0px | none | rgb(10, 20, 30) 20x10
border:0 solid => 0px | solid | rgb(10, 20, 30) 20x10
border:none => 0px | none | rgb(10, 20, 30) 20x10
border:hidden => 0px | hidden | rgb(10, 20, 30) 20x10
border:1px solid transparent => 1px | solid | rgba(0, 0, 0, 0) 22x12
border:1px solid currentColor => 1px | solid | rgb(10, 20, 30) 22x12
border:thin solid => 1px | solid | rgb(10, 20, 30) 22x12
border:medium dotted => 3px | dotted | rgb(10, 20, 30) 26x16
border:thick double => 5px | double | rgb(10, 20, 30) 30x20
border:1px solid 2px => 0px | none | rgb(10, 20, 30) 20x10
border:1px solid solid => 0px | none | rgb(10, 20, 30) 20x10
border:1px foo => 0px | none | rgb(10, 20, 30) 20x10
border:-1px solid => 0px | none | rgb(10, 20, 30) 20x10
border:10% solid => 0px | none | rgb(10, 20, 30) 20x10
border:solid 1px red;border-top:none => 0px 1px 1px 1px | none solid solid solid | rgb(10, 20, 30) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x11
border:solid 1px red;border-top:0 => 0px 1px 1px 1px | none solid solid solid | rgb(10, 20, 30) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x11
border:solid 1px red;border-top:blue => 0px 1px 1px 1px | none solid solid solid | rgb(0, 0, 255) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x11
border:solid 1px red;border-top:dashed => 3px 1px 1px 1px | dashed solid solid solid | rgb(10, 20, 30) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x14
border:solid 1px red;border-top:2px => 0px 1px 1px 1px | none solid solid solid | rgb(10, 20, 30) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x11
border-width:1px => 0px | none | rgb(10, 20, 30) 20x10
border-width:1px 2px 3px 4px;border-style:solid => 1px 2px 3px 4px | solid | rgb(10, 20, 30) 26x14
border-width:1px 2px;border-style:solid dashed => 1px 2px 1px 2px | solid dashed solid dashed | rgb(10, 20, 30) 24x12
border-style:solid => 3px | solid | rgb(10, 20, 30) 26x16
border-style:solid none => 3px 0px 3px 0px | solid none solid none | rgb(10, 20, 30) 20x16
border-style:solid dashed dotted double => 3px | solid dashed dotted double | rgb(10, 20, 30) 26x16
border-style:groove ridge inset outset => 3px | groove ridge inset outset | rgb(10, 20, 30) 26x16
border-style:solid foo => 0px | none | rgb(10, 20, 30) 20x10
border-style:solid;border-width:0 0 1px => 0px 0px 1px 0px | solid | rgb(10, 20, 30) 20x11
border-style:none;border-width:5px => 0px | none | rgb(10, 20, 30) 20x10
border-width:5px;border-style:none;border-style:solid => 5px | solid | rgb(10, 20, 30) 30x20
border:5px none red;border-style:solid => 5px | solid | rgb(255, 0, 0) 30x20
border-bottom-style:solid => 0px 0px 3px 0px | none none solid none | rgb(10, 20, 30) 20x13
border-bottom:1px solid;border-color:red => 0px 0px 1px 0px | none none solid none | rgb(255, 0, 0) 20x11
border-color:red => 0px | none | rgb(255, 0, 0) 20x10
border-color:red blue => 0px | none | rgb(255, 0, 0) rgb(0, 0, 255) rgb(255, 0, 0) rgb(0, 0, 255) 20x10
border-color:red blue lime => 0px | none | rgb(255, 0, 0) rgb(0, 0, 255) rgb(0, 255, 0) rgb(0, 0, 255) 20x10
border-color:red foo => 0px | none | rgb(10, 20, 30) 20x10
border:1px solid;color:red => 1px | solid | rgb(255, 0, 0) 22x12
border-top-width:2px;border-top-style:dashed => 2px 0px 0px 0px | dashed none none none | rgb(10, 20, 30) 20x12
border-top:2px dashed red;border-style:solid => 2px 3px 3px 3px | solid | rgb(255, 0, 0) rgb(10, 20, 30) rgb(10, 20, 30) rgb(10, 20, 30) 26x15
border:1px solid red;border-width:initial => 3px | solid | rgb(255, 0, 0) 26x16
border:1px solid red;border-style:initial => 0px | none | rgb(255, 0, 0) 20x10
border:1px solid red;border-color:initial => 1px | solid | rgb(10, 20, 30) 22x12
border:1px solid red;border:initial => 0px | none | rgb(10, 20, 30) 20x10
border:1px solid red;border-top:inherit => 0px 1px 1px 1px | none solid solid solid | rgb(10, 20, 30) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x11
border:1px solid red;border-top:unset => 0px 1px 1px 1px | none solid solid solid | rgb(10, 20, 30) rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) 22x11
border-width:1.5px;border-style:solid => 1px | solid | rgb(10, 20, 30) 22x12
border-width:0.4px;border-style:solid => 1px | solid | rgb(10, 20, 30) 22x12
border-width:.9px;border-style:solid => 1px | solid | rgb(10, 20, 30) 22x12
border:1.99px solid => 1px | solid | rgb(10, 20, 30) 22x12
border:calc(1px + 1px) solid => 2px | solid | rgb(10, 20, 30) 24x14
border:.1em solid => 1px | solid | rgb(10, 20, 30) 22x12
border-image:none => 0px | none | rgb(10, 20, 30) 20x10
border-block:1px solid red => 1px 0px 1px 0px | solid none solid none | rgb(255, 0, 0) rgb(10, 20, 30) rgb(255, 0, 0) rgb(10, 20, 30) 20x12
border-inline-start:2px dotted blue => 0px 0px 0px 2px | none none none dotted | rgb(10, 20, 30) rgb(10, 20, 30) rgb(10, 20, 30) rgb(0, 0, 255) 22x10
border-block-style:dashed => 3px 0px 3px 0px | dashed none dashed none | rgb(10, 20, 30) 20x16
border-inline-width:2px 3px;border-style:solid => 3px 3px 3px 2px | solid | rgb(10, 20, 30) 25x16
border-block-color:red blue => 0px | none | rgb(255, 0, 0) rgb(10, 20, 30) rgb(0, 0, 255) rgb(10, 20, 30) 20x10
outline:1px => 0px | none | rgb(10, 20, 30) # 0px,none,rgb(10, 20, 30) 20x10
outline:solid => 0px | none | rgb(10, 20, 30) # 3px,solid,rgb(10, 20, 30) 20x10
outline:red => 0px | none | rgb(10, 20, 30) # 0px,none,rgb(255, 0, 0) 20x10
outline:solid red => 0px | none | rgb(10, 20, 30) # 3px,solid,rgb(255, 0, 0) 20x10
outline:0 => 0px | none | rgb(10, 20, 30) # 0px,none,rgb(10, 20, 30) 20x10
outline-style:solid => 0px | none | rgb(10, 20, 30) # 3px,solid,rgb(10, 20, 30) 20x10
outline-style:auto => 0px | none | rgb(10, 20, 30) # 3px,auto,rgb(10, 20, 30) 20x10
outline-width:5px => 0px | none | rgb(10, 20, 30) # 0px,none,rgb(10, 20, 30) 20x10
outline-width:0.5px;outline-style:dashed => 0px | none | rgb(10, 20, 30) # 1px,dashed,rgb(10, 20, 30) 20x10
outline:auto => 0px | none | rgb(10, 20, 30) # 3px,auto,rgb(10, 20, 30) 20x10
outline:5px auto red => 0px | none | rgb(10, 20, 30) # 5px,auto,rgb(255, 0, 0) 20x10
outline:thick double => 0px | none | rgb(10, 20, 30) # 5px,double,rgb(10, 20, 30) 20x10
outline-style:hidden => 0px | none | rgb(10, 20, 30) # 0px,none,rgb(10, 20, 30) 20x10
outline-color:red => 0px | none | rgb(10, 20, 30) # 0px,none,rgb(255, 0, 0) 20x10
)_";
    for (size_t at = 0; at < cases.size();) {
        const size_t end = cases.find('\n', at), sep = cases.find(" => ", at);
        const std::string text(cases.substr(at, sep - at)), want(cases.substr(sep + 4, end - sep - 4));
        at = end + 1;
        b.js_engine().eval("check('" + text + "')", &got, &e);
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "  %s gives %s %s, not %s\n", text.c_str(), got.c_str(), e.c_str(), want.c_str());
    }
    b.js_engine().eval("d.style.cssText = 'border:solid'; const w = d.style.borderTopWidth + d.style.borderLeftStyle; d.style.border = '1px foo'; w + d.style.border + CSS.supports('border', '1px solid solid') + CSS.supports('border-style', 'solid double')", &got, &e);
    CHECK(got == "initialsolidsolidfalsetrue");
}

// CSS Backgrounds 3, 4.2: edges that are lit from the top left, two lines, and sides with styles of their own
void test_border_painting() {
    Browser b(400, 100, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0}div{position:absolute;box-sizing:border-box;top:0;width:40px;height:40px;border:8px solid red}</style>"
                "<div style='border-style:inset'></div><div style='left:50px;border-style:outset'></div><div style='left:100px;border-style:groove'></div>"
                "<div style='left:150px;border-style:ridge'></div><div style='left:200px;border-style:double'></div><div style='left:250px;border-style:inset;border-color:#000'></div>"
                "<div style='left:300px;border-style:solid double'></div><div style='left:350px;border:5px groove red'></div>"
                "<style>section>*{position:absolute;box-sizing:border-box;top:60px;width:40px;height:30px;margin:0}</style><section><button></button><button style='left:50px;border-width:2px'></button>"
                "<input style='left:100px'><select style='left:150px'></select><select style='left:200px;border-color:red'></select><hr style='left:250px'><hr noshade style='left:300px'></section>",
                Url::parse("https://border.test/"));
    b.update();
    b.render_software();
    const auto at = [&](int x, int y) { const uint8_t* p = b.software_renderer().pixels() + (y * 400 + x) * 4; return p[0] << 16 | p[1] << 8 | p[2]; };
    constexpr int dark = 0xab0000, red = 0xff0000, white = 0xffffff;
    CHECK(at(20, 1) == dark && at(1, 20) == dark && at(20, 38) == red && at(38, 20) == red);
    CHECK(at(70, 1) == red && at(51, 20) == red && at(70, 38) == dark && at(88, 20) == dark);
    CHECK(at(120, 3) == dark && at(120, 4) == red && at(138, 20) == red && at(133, 20) == dark);
    CHECK(at(170, 3) == red && at(170, 4) == dark && at(188, 20) == dark && at(183, 20) == red);
    CHECK(at(220, 2) == red && at(220, 3) == white && at(220, 4) == white && at(220, 5) == red && at(220, 8) == white);
    CHECK(at(270, 1) == 0 && at(288, 20) == 0x545454);
    CHECK(at(320, 4) == red && at(304, 20) == white && at(301, 20) == red);
    CHECK(at(370, 2) == dark && at(370, 3) == red);
    // Controls and lines look like those of the system until the page sets a frame or a background
    CHECK(at(20, 60) == 0x767676 && at(20, 61) == 0xefefef && at(70, 60) == 0x545454 && at(70, 89) == 0);
    CHECK(at(120, 60) == 0x767676 && at(120, 61) == white && at(170, 70) == white && at(220, 60) == red && at(220, 70) == 0xefefef);
    CHECK(at(270, 60) == 0x9a9a9a && at(270, 89) == 0xeeeeee && at(320, 60) == 0x808080 && at(320, 75) == 0x808080);
}

// getComputedStyle() tells what a box paints
void test_painted_texts() {
    const std::pair<const char*, const char*> cases[] = {
        {"background-image:url(a.png),linear-gradient(red,#0000ff80 50%)|backgroundImage", "url(\"https://a.test/x/a.png\"), linear-gradient(rgb(255, 0, 0), rgba(0, 0, 255, 0.5) 50%)"},
        {"background-image:radial-gradient(circle at 10px 20%,red,25%,blue)|background-image", "radial-gradient(circle at 10px 20%, rgb(255, 0, 0), 25%, rgb(0, 0, 255))"},
        {"background-image:linear-gradient(to top left in oklab,red,blue)|backgroundImage", "linear-gradient(to top left in oklab, rgb(255, 0, 0), rgb(0, 0, 255))"},
        {"|backgroundImage", "none"},
        {"background:url(data:image/gif;base64,AAAA) 10px center/cover no-repeat|backgroundImage", "url(\"data:image/gif;base64,AAAA\")"},
        {"background:url(b.png) 10px center/50% auto repeat-x|backgroundPosition", "10px 50%"},
        {"background:url(b.png) right 10px top/50% auto repeat-x|backgroundPosition", "calc(100% - 10px) 0%"},
        {"background:url(b.png) 0 0/50% auto repeat-x|backgroundSize", "50%"},
        {"background:url(b.png) 0 0/50% 2em repeat-x|backgroundRepeat", "repeat-x"},
        {"-webkit-mask-image:url(/m.svg)|webkitMaskImage", "url(\"https://a.test/m.svg\")"},
        {"filter:blur(4px) drop-shadow(1px 2px 6px red)|filter", "blur(4px) drop-shadow(rgb(255, 0, 0) 1px 2px 6px)"},
        {"|filter", "none"},
        {"clip-path:inset(1px 2px)|clipPath", "inset(1px 2px)"},
        {"clip-path:path('M0 0H100V80H0ZM20 20V60H80V20Z')|clipPath", "path(\"M 0 0 H 100 V 80 H 0 Z M 20 20 V 60 H 80 V 20 Z\")"},
        {"clip-path:path(evenodd,'M0,0 h100 v80 h-100 z m20,20 h60 v40 h-60 z')|clipPath", "path(evenodd, \"M 0 0 H 100 V 80 H 0 Z M 20 20 H 80 V 60 H 20 Z\")"},
        {"clip-path:path('M50 0 C80 0 100 30 100 40 S 80 80 50 80 Q 0 80 0 40 T 50 0')|clipPath", "path(\"M 50 0 C 80 0 100 30 100 40 S 80 80 50 80 Q 0 80 0 40 T 50 0\")"},
        {"clip-path:path('M0 40A50 40 0 1 1 100 40')|clipPath", "path(\"M 0 40 A 50 40 0 1 1 100 40\")"},
        {"clip-path:rect(10px 90px 70px 20px)|clipPath", "inset(10px calc(100% - 90px) calc(100% - 70px) 20px)"},
        {"clip-path:rect(auto 50% auto 10%)|clipPath", "inset(0% 50% 0% 10%)"},
        {"clip-path:rect(0 100% 100% 0 round 20px)|clipPath", "inset(0px 0% 0% 0px round 20px)"},
        {"clip-path:xywh(10px 20px 50px 30px)|clipPath", "inset(20px calc(100% - 60px) calc(100% - 50px) 10px)"},
        {"clip-path:xywh(10% 1em 50% 40px round 10px 0)|clipPath", "inset(20px 40% calc(100% - 60px) 10% round 10px 0px)"},
        {"clip-path:inset(0 round 20px 20px 0 0)|clipPath", "inset(0px round 20px 20px 0px 0px)"},
        {"clip-path:inset(10px 5% round 10px 20px 30px 40px / 5px 10px)|clipPath", "inset(10px 5% round 10px 20px 30px 40px / 5px 10px)"},
        {"clip-path:inset(0 round 10px / 50%)|clipPath", "inset(0px round 10px / 50%)"},
        {"clip-path:path('')|clipPath", "none"},
        {"clip-path:path('M10 10L90 10L50 70')|clipPath", "path(\"M 10 10 L 90 10 L 50 70\")"},
        {"clip-path:path('m 10 10 l 10 0 x')|clipPath", "none"},
        {"clip-path:rect(50px 20px 10px 80px)|clipPath", "inset(50px calc(100% - 20px) calc(100% - 10px) 80px)"},
        {"clip-path:rect(-10px calc(50% + 10px) 90px 1em)|clipPath", "inset(-10px calc(50% - 10px) calc(100% - 90px) 20px)"},
        {"clip-path:polygon(0 0,100% 0,50% 100%)|clipPath", "polygon(0px 0px, 100% 0px, 50% 100%)"},
        {"object-fit:scale-down;object-position:right 1em|objectFit", "scale-down"},
        {"object-position:right 1em|objectPosition", "100% 20px"},
        {"transform-origin:left 25%|transformOrigin", "0px 10px"},
        {"letter-spacing:.1em|letterSpacing", "2px"},
        {"|letterSpacing", "normal"},
        {"font-family:\\\"My Font\\\",arial,sans-serif|fontFamily", "\"My Font\", arial, sans-serif"},
        {"outline:3px dotted #00f|outlineColor", "rgb(0, 0, 255)"},
        {"outline:3px dotted #00f|outlineWidth", "3px"},
        {"|outlineWidth", "0px"},
        {"writing-mode:vertical-rl|writingMode", "vertical-rl"},
        {"translate:calc(100% - 1px) 2px|translate", "calc(100% - 1px) 2px"},
        {"translate:5px|translate", "5px"},
        {"|translate", "none"},
        {"rotate:90deg|rotate", "90deg"},
        {"scale:.5 2|scale", "0.5 2"},
        {"mix-blend-mode:plus-lighter|mixBlendMode", "plus-lighter"},
        {"clear:both|clear", "both"},
        {"aspect-ratio:16/8|aspectRatio", "16 / 8"},
        {"column-count:3|columnCount", "3"},
        {"color:red;fill:currentColor|fill", "rgb(255, 0, 0)"},
        {"display:grid;grid-template-columns:repeat(2,1fr) 20px;column-gap:10px|gridTemplateColumns", "30px 30px 20px"},
        {"display:grid;height:auto;grid-template-rows:35px|gridTemplateRows", "35px"},
        {"|gridTemplateColumns", "none"},
    };
    Browser b(400, 300, true);
    b.load_html("<!doctype html><style>div{font:20px serif;width:100px;height:40px}</style><div id=d><i>x</i></div>", Url::parse("https://a.test/x/y"));
    for (const auto& [test, want] : cases) {
        const std::string_view t = test;
        const size_t bar = t.find('|');
        std::string got, err;
        b.js_engine().eval("d.setAttribute('style',\"" + std::string(t.substr(0, bar)) + "\");getComputedStyle(d)['" + std::string(t.substr(bar + 1)) + "']", &got, &err);
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "  %s\n  got:  %s %s\n  want: %s\n", test, got.c_str(), err.c_str(), want);
    }
}

void test_timing_functions() {
    auto at = [](const char* s, float t) {
        TimingFunction f;
        return parse_timing_function(s, f) ? f.at(t) : -100.0f;
    };
    auto near = [](double a, double b) { return std::fabs(a - b) < 0.002; };
    CHECK(near(at("linear", 0.3f), 0.3f) && near(at("ease", 0.5f), 0.8024f) && near(at("ease-in", 0.5f), 0.3154f) && near(at("ease-out", 0.5f), 0.6846f));
    CHECK(near(at("cubic-bezier(0.1, -0.6, 0.2, 0)", 0.5f), 0.3065f) && at("cubic-bezier(0.1, -0.6, 0.2, 0)", 0.05f) < 0.0f);
    CHECK(near(at("ease-in-out", 0.0f), 0.0f) && near(at("ease-in-out", 0.5f), 0.5f) && near(at("ease-in-out", 1.0f), 1.0f));
    CHECK(near(at("steps(4)", 0.3f), 0.25f) && near(at("steps(4, jump-start)", 0.3f), 0.5f) && near(at("steps(4, jump-none)", 0.3f), 1.0f / 3.0f));
    CHECK(near(at("steps(4, jump-both)", 0.3f), 0.4f) && near(at("step-start", 0.01f), 1.0f) && near(at("step-end", 0.99f), 0.0f));
    CHECK(near(at("linear(0, 0.5 20%, 1)", 0.1f), 0.25f) && near(at("linear(0, 0.5 20%, 1)", 0.6f), 0.75f) && near(at("linear(0, 1, 0)", 0.25f), 0.5f));
    for (const char* bad : {"", "fast", "steps(0)", "steps(1, jump-none)", "cubic-bezier(2, 0, 0, 1)", "cubic-bezier(0, 0, 1)", "linear(1)", "steps(2"})
        CHECK(at(bad, 0.5f) == -100.0f);
    double s = 0.0;
    CHECK(parse_seconds("250ms", s) && near(s, 0.25f) && parse_seconds("-1.5s", s) && near(s, -1.5f) && parse_seconds("calc(1s + 2 * 100ms)", s) && near(s, 1.2f));
    CHECK(!parse_seconds("3", s) && !parse_seconds("3px", s) && !parse_seconds("a1s", s) && !parse_seconds("", s));
}

void test_css_animations() {
    Browser b(400, 300, true);
    auto load = [&](const std::string& css, const std::string& body) {
        b.load_html("<!doctype html><style>body { margin: 0 } div { width: 100px; height: 20px }"
                    "@keyframes show { from { opacity: 0 } } @keyframes hide { to { opacity: 0 } } @keyframes move { to { transform: translateX(100%) } }" + css + "</style>" + body,
                    Url::parse("https://anim.test/"));
        b.update();
    };
    auto ticks = [&](int n) { while (n--) { b.tick_frame(false, 0.05f); b.update(); } };
    auto box = [&](const char* id) -> const LayoutBox& { return *b.layout_root()->find_box(b.document()->get_element_by_id(id)); };
    auto opacity = [&](const char* id) { return box(id).style->opacity; };
    auto run = [&](const char* js) { std::string out; CHECK(b.js_engine().eval(js, &out)); b.update(); return out; };
    auto near = [](float a, float b) { return std::fabs(a - b) < 0.02f; };

    // Fill modes: what is seen before, during and after
    load("div { opacity: .8 } .w { animation: show .2s linear .2s } .b { animation: show .2s linear .2s backwards } .f { animation: hide .2s linear .2s forwards }"
         ".n { animation: hide .2s linear .2s } .x { animation: hide .2s .1s none }",
         "<div class=w id=w>w</div><div class=b id=b>b</div><div class=f id=f>f</div><div class=n id=n>n</div>");
    CHECK(near(opacity("w"), 0.8f) && near(opacity("b"), 0.0f) && near(opacity("f"), 0.8f) && near(opacity("n"), 0.8f));
    ticks(6);
    for (const char* id : {"w", "b", "f", "n"}) CHECK(near(opacity(id), 0.4f));
    ticks(6);
    CHECK(near(opacity("w"), 0.8f) && near(opacity("b"), 0.8f) && near(opacity("f"), 0.0f) && near(opacity("n"), 0.8f));

    // An animation starts when its element gets it, and a change of the delay does not start it again
    load(".a { animation: show .4s linear 10s both } .now { animation-delay: 0s }", "<div class=a id=a>a</div><div id=late>late</div>");
    ticks(10);
    CHECK(near(opacity("a"), 0.0f) && opacity("late") == 1.0f);
    run("document.getElementById('a').className='a now';document.getElementById('late').style.animation='show .4s linear'");
    CHECK(opacity("a") == 1.0f && near(opacity("late"), 0.0f));
    ticks(4);
    CHECK(opacity("a") == 1.0f && near(opacity("late"), 0.5f));
    run("document.getElementById('late').title='restyled'");
    CHECK(near(opacity("late"), 0.5f));
    run("document.getElementById('late').style.animation=''");
    CHECK(opacity("late") == 1.0f);

    // Directions, iterations, steps, lists and the values between keyframes
    load("div { animation: hide .4s linear 3 both } .r { animation-direction: reverse } .a { animation-direction: alternate } .s { animation-timing-function: steps(2) }"
         "@keyframes mid { 50% { opacity: .2; animation-timing-function: step-end } } .m { animation: mid .4s linear } .l { animation: move .4s linear, hide .4s linear }"
         "@keyframes twice { 0%, 100% { height: 20px } 50% { height: 60px; margin-left: 40px } } .t { animation: twice .4s linear infinite }",
         "<div id=p>p</div><div class=r id=r>r</div><div class=a id=a>a</div><div class=s id=s>s</div><div class=m id=m>m</div><div class=l id=l>l</div><div class=t id=t>t</div>");
    ticks(2);
    CHECK(near(opacity("p"), 0.75f) && near(opacity("r"), 0.25f) && near(opacity("s"), 1.0f) && near(opacity("m"), 0.6f));
    CHECK(near(opacity("l"), 0.75f) && near(box("l").border_box.x, 25.0f) && near(box("t").border_box.h, 40.0f) && near(box("t").border_box.x, 20.0f));
    ticks(10);
    CHECK(near(opacity("p"), 0.5f) && near(opacity("a"), 0.5f) && near(opacity("s"), 0.5f) && opacity("m") == 1.0f);
    ticks(1);
    CHECK(near(opacity("p"), 0.375f) && near(opacity("a"), 0.625f));
    ticks(20);
    CHECK(near(opacity("p"), 0.0f) && near(opacity("r"), 1.0f) && near(opacity("a"), 0.0f));

    // Generated boxes, inherited values, variables, prefixed names, the transform properties
    load("@keyframes in { from { visibility: hidden; color: #f00 } to { color: #f00 } } .v { animation: in .2s step-end } @keyframes grow { to { width: var(--w); translate: 10px; scale: 2 } }"
         ".g::before { content: 'x'; display: block; width: 10px; height: 10px; --w: 50px; animation: grow .4s linear both } @-webkit-keyframes old { to { opacity: 0 } }"
         ".o { -webkit-animation: old .4s linear } .still { translate: 30px 5px; rotate: 90deg; scale: 50% 2 }",
         "<div class=v id=v>v <b id=c>child</b></div><div class=g id=g>g</div><div class=o id=o>o</div><div class=still id=still>s</div>");
    CHECK(run("getComputedStyle(document.getElementById('c')).visibility") == "hidden");
    ticks(2);
    CHECK(run("getComputedStyle(document.getElementById('c')).color") == "rgb(255, 0, 0)" && near(opacity("o"), 0.75f));
    ticks(3);
    CHECK(run("getComputedStyle(document.getElementById('c')).visibility") == "visible");
    const LayoutBox& before = *box("g").children.front();
    CHECK(near(before.style->width.value, 35.0f) && before.style->own_translate.size() == 1 && near(before.style->own_translate[0].tx.value, 6.25f) && near(before.style->own_scale[0].v[0], 1.625f));
    const Planar m(box("still").style->transform_matrix(0, 0, 100, 20));
    CHECK(near(m.v[0], 0.0f) && near(m.v[1], 0.5f) && near(m.v[2], -2.0f) && near(m.v[4], 50 + 30 + 20) && near(m.v[5], 10 + 5 - 25));

    // Paused, and events with their data
    load(".e { animation: hide .2s linear .1s 2 } .p { animation-play-state: paused }",
         "<div id=e>e</div><script>var log=[];for (const t of ['start','iteration','end','cancel']) document.addEventListener('animation'+t, e => "
         "log.push(t+' '+e.animationName+' '+e.elapsedTime.toFixed(1)+' '+(e instanceof AnimationEvent)+e.pseudoElement));</script>");
    run("document.getElementById('e').className='e'");
    ticks(1);
    CHECK(run("log.join()").empty());
    ticks(2);
    CHECK(run("log.join()") == "start hide 0.0 true" && near(opacity("e"), 0.75f));
    run("document.getElementById('e').className='e p'");
    ticks(10);
    CHECK(near(opacity("e"), 0.75f));
    run("document.getElementById('e').className='e'");
    ticks(10);
    CHECK(run("log.join()") == "start hide 0.0 true,iteration hide 0.2 true,end hide 0.4 true" && opacity("e") == 1.0f);
    run("log=[];document.getElementById('e').style.animation='show 1s'");
    ticks(2);
    run("document.getElementById('e').style.display='none'");
    ticks(2);
    CHECK(run("log.join()") == "start show 0.0 true,cancel show 0.1 true");
}

// Math functions stand wherever a number, percentage, angle or time does (CSS Values 4, 10)
void test_math_functions() {
    auto text = [](const char* s) -> std::string {
        CssNumber n;
        if (!parse_css_number(s, n)) return "invalid";
        const double v = std::fabs(n.value) > 1e30 ? std::copysign(1e30, n.value) : std::round(n.value * 1000.0) / 1000.0 + 0.0;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%g%s", v, n.type == CssNumber::Type::Percent ? "%" : n.type == CssNumber::Type::Angle ? "deg" : n.type == CssNumber::Type::Time ? "s" : "");
        return buf;
    };
    const std::pair<const char*, const char*> cases[] = {
        {" .5 ", "0.5"}, {"-1e2%", "-100%"}, {"0.5turn", "180deg"}, {"250MS", "0.25s"}, {"calc(1 + 2 * 3)", "7"}, {"calc((1 + 2) * 3 / 2)", "4.5"},
        {"calc(1*-22deg + 0*-23deg)", "-22deg"}, {"calc(2 * (10% - 5%))", "10%"}, {"calc(1deg * 2deg / 1deg)", "2deg"}, {"calc(-1 * calc(1s - 200ms))", "-0.8s"},
        {"min(3, 1, 2)", "1"}, {"MAX(10deg, 0.1turn)", "36deg"}, {"clamp(1, 5, 3)", "3"}, {"clamp(4, 5, 3)", "4"}, {"round(2.5)", "3"}, {"round(up, 11, 5)", "15"},
        {"round(to-zero, -7deg, 5deg)", "-5deg"}, {"mod(-7, 5)", "3"}, {"rem(-7, 5)", "-2"}, {"sin(30deg)", "0.5"}, {"cos(pi)", "-1"}, {"atan2(1, 1)", "45deg"},
        {"asin(1)", "90deg"}, {"pow(2, 10)", "1024"}, {"sqrt(hypot(3, 4) * 5)", "5"}, {"log(8, 2)", "3"}, {"exp(0)", "1"}, {"abs(-3s)", "3s"}, {"sign(-3deg)", "-1"},
        {"calc(1 / 0)", "1e+30"}, {"calc(-infinity)", "-1e+30"}, {"calc(0 / 0)", "0"}, {"max(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18)", "18"},
        {"", "invalid"}, {"1 2", "invalid"}, {"1px", "invalid"}, {"(1)", "invalid"}, {"pi", "invalid"}, {"calc()", "invalid"}, {"calc(1 +2)", "invalid"}, {"calc(1+ 2)", "invalid"},
        {"calc(1 + 2deg)", "invalid"}, {"calc(5% * 5%)", "invalid"}, {"calc(1 / 2deg)", "invalid"}, {"calc(1, 2)", "invalid"}, {"calc(1", "invalid"}, {"min(1, 2%)", "invalid"}, {"sin(1s)", "invalid"}, {"foo(1)", "invalid"},
    };
    for (const auto& [in, want] : cases) {
        const std::string got = text(in);
        if (got != want) std::fprintf(stderr, "  %s: %s, want %s\n", in, got.c_str(), want);
        CHECK(got == want);
    }
    std::string deep = "calc(";
    for (int i = 0; i < 100000; ++i) deep += '(';
    CHECK(text(deep.c_str()) == "invalid");

    Browser b(400, 300, true);
    b.load_html("<style>:root{--s:1}</style><p id=t style='transform:skewX(calc(var(--s)*-45deg + 0*3deg)) scale(calc(1/2))'></p><p id=o style='opacity:calc(1 - var(--s)/4)'></p><p id=q style='opacity:40%'></p>"
                "<p id=f style='filter:hue-rotate(calc(10deg*2)) brightness(calc(1/2))'></p><p id=g style='background:linear-gradient(calc(45deg*2),red,blue)'></p>"
                "<div style='display:flex;width:300px'><i id=x style='flex:calc(var(--s) * 2) 1 0px'></i><i id=y style='flex-grow:calc(1/1)'></i></div><p id=n style='flex-grow:2;flex-grow:-1'></p>", Url{});
    b.update();
    std::string got;
    const std::pair<const char*, const char*> styles[] = {
        {"getComputedStyle(t).transform", "matrix(0.5, 0, -0.5, 0.5, 0, 0)"}, {"getComputedStyle(o).opacity + ' ' + getComputedStyle(q).opacity", "0.75 0.4"},
        {"getComputedStyle(f).filter", "hue-rotate(20deg) brightness(0.5)"}, {"getComputedStyle(g).backgroundImage", "linear-gradient(90deg, rgb(255, 0, 0), rgb(0, 0, 255))"},
        {"x.offsetWidth + ' ' + y.offsetWidth + ' ' + getComputedStyle(n).flexGrow", "200 100 2"},
    };
    for (const auto& [js, want] : styles) {
        const bool ok = b.js_engine().eval(js, &got) && got == want;
        if (!ok) std::fprintf(stderr, "  %s: %s, want %s\n", js, got.c_str(), want);
        CHECK(ok);
    }
}

// Dialogs read where they are before anything else made a layout; the values are those of Chromium
void test_computed_transform() {
    Browser b(1280, 744, true);
    std::string got;
    CHECK(b.load_html("<body style='margin:0'><style>.d { position: fixed; top: 50%; left: 50%; width: 300px; height: 100px; transform: translate(-50%, -50%); transform-origin: 50% 25% }</style><div class=d id=a></div>"
                      "<div class=d id=b style='display:none'></div><div style='display:none'><div class=d id=c></div></div><span class=d id=s style='position:static'>i</span><div id=z style='display:contents' class=d></div>"
                      "<script>const o = [], g = (e) => { const s = getComputedStyle(e); o.push(s.transform + ' ' + s.transformOrigin); }; for (const k of 'abcsz') g(document.getElementById(k));"
                      "b.style.display = 'block'; g(b); b.style.width = '50%'; g(b); b.style.display = 'none'; g(b);</script></body>", Url{}));
    CHECK(b.js_engine().eval("o.join()", &got));
    const std::string want = "matrix(1, 0, 0, 1, -150, -50) 150px 25px,none 50% 25%,none 50% 25%,matrix(1, 0, 0, 1, 0, 0) 0px 0px,none 50% 25%,"
                             "matrix(1, 0, 0, 1, -150, -50) 150px 25px,matrix(1, 0, 0, 1, -320, -50) 320px 25px,none 50% 25%";
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    CHECK(got == want);
}

// Values of the reference engine
void test_scroll_positions() {
    const char* const page = R"_(<!DOCTYPE html><style>body{margin:0}#a{width:100px;height:50px;overflow:auto;padding:5px;border:3px solid;position:relative}
        #a>i{display:block;width:300.4px;height:400.6px}#h{overflow:hidden;width:50px;height:50px}#h i,#v i,#r i,#c i{display:block;width:90px;height:90px}
        #v{width:50px;height:50px}#c{overflow:clip;width:50px;height:50px}#r{direction:rtl;overflow:auto;width:50px;height:50px}#m{height:20px;width:20px;margin-top:100px;scroll-margin:7px}
        #p{scroll-padding:4px 3px;overflow:auto;width:80px;height:80px}#p i{display:block;width:200px;height:100px}</style>
        <div id=a><i></i></div><div id=h><i></i></div><div id=v><i></i></div><div id=c><i></i></div><div id=r><i></i></div>
        <div id=p><i></i><div id=m></div><i></i></div><div style="height:3000px;width:2000px"></div>)_";
    Browser b(1280, 800, true);
    b.load_html(page, Url::parse("https://scroll.test/"));
    b.update();
    const auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    const auto is = [&](const char* code, const std::string& want) {
        const std::string got = eval(code);
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "%s: %s\n", code, got.c_str());
    };
    eval("var $ = id => document.getElementById(id), at = e => e.scrollLeft + ' ' + e.scrollTop, all = e => [at(e), e.scrollWidth, e.scrollHeight, e.clientWidth, e.clientHeight].join(' '), a = $('a'), h = document.documentElement");
    is("all(a)", "0 0 310 411 110 60");
    is("[...'hvcr'].map(i => all($(i))).join()", "0 0 90 90 50 50,0 0 90 90 50 50,0 0 90 90 50 50,0 0 90 90 50 50");
    is("[10.4, 10.5, 10.6, -5, 1e9, '20', NaN, Infinity, null, undefined, 'x'].map(v => (a.scrollTop = v, a.scrollTop)).join()", "10,11,11,0,351,20,0,0,0,0,0");
    is("a.scrollLeft = 1e9; at(a)", "200 0");
    is("a.scrollTo(5, 6); at(a)", "5 6");
    is("a.scrollTo({top: 9}); at(a)", "5 9");
    is("a.scrollBy(3, -2); at(a)", "8 7");
    is("a.scrollBy({left: -100}); at(a)", "0 7");
    is("a.scroll(); a.scroll(null); a.scroll(5); at(a)", "0 7");
    is("a.firstChild.getBoundingClientRect().top + ' ' + a.firstChild.offsetTop", "1 5");
    // Only what is a scroll container moves; from right to left the positions are negative
    is("[...'hvc'].map(i => ($(i).scrollTop = 7, $(i).scrollLeft = 8, at($(i)))).join()", "8 7,0 0,0 0");
    is("[-10, 10, -1e9].map(x => ($('r').scrollLeft = x, at($('r')))).join()", "-10 0,0 0,-40 0");
    is("$('r').scrollLeft = 0; $('r').firstChild.getBoundingClientRect().left", "-40");
    is("var into = o => { $('p').scrollTo(0, 0); scrollTo(0, 0); $('m').scrollIntoView(o); return at($('p')) + ' ' + scrollY; };"
       "[undefined, true, false, {block: 'center'}, {block: 'nearest'}, {block: 'end', inline: 'end'}, {}].map(into).join()",
       "0 189 270,0 189 270,0 151 0,0 170 0,0 151 0,0 151 0,0 189 270");
    is("scrollTo(10.6, 20.4); [scrollX, scrollY, pageXOffset, pageYOffset, at(h), at(document.body)].join(' ')", "11 20 11 20 11 20 0 0");
    is("document.body.scrollTop = 5; h.scrollTop = 44; scrollBy(1, 1); scrollX + ' ' + scrollY + ' ' + h.getBoundingClientRect().top", "12 45 -45");
    is("scroll({top: 1e9, left: 1e9}); [h.scrollTop + h.clientHeight == h.scrollHeight, h.scrollLeft + h.clientWidth == h.scrollWidth, h.scrollWidth]", "true,true,2000");
    CHECK(b.scroll_x() == 720.0f && b.scroll_y() > 2000.0f);

    b.load_html(std::string(page).substr(15), Url::parse("https://quirks.test/"));
    b.update();
    is("h = document.documentElement; var d = document.body; scrollTo(0, 30); [h.scrollTop, d.scrollTop, d.clientHeight == innerHeight, d.scrollWidth].join()", "0,30,true,2000");
    is("d.scrollTop = 70; h.scrollTop = 5; scrollY", "70");
}

void test_scroll_events() {
    Browser b(400, 300, true);
    b.load_html(R"_(<!DOCTYPE html><style>#a{width:50px;height:50px;overflow:auto}p{height:2000px}</style><div id=a><p></p></div><p></p>
        <iframe id=f srcdoc="<!DOCTYPE html><body><p style='height:900px'></p><b id=t>x</b><script>addEventListener('scroll', () => parent.log.push('frame' + window.scrollY))</script>"></iframe>
        <script>var log = []; const a = document.getElementById('a');
        for (const [t, n] of [[a, 'a'], [document, 'doc'], [window, 'win']]) for (const e of ['scroll', 'scrollend'])
            t.addEventListener(e, x => log.push(n + ':' + e + x.bubbles + x.cancelable + x.eventPhase));</script>)_", Url::parse("https://events.test/"));
    b.update();
    const auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    CHECK(eval("log = []; a.scrollTop = 5; a.scrollTop = 9; scrollTo(0, 50); scrollTo(0, 60); log.push('sync')") == "1");
    b.update();
    b.update();
    CHECK(eval("log.join(' ')") == "sync a:scrollfalsefalse2 a:scrollendfalsefalse2 doc:scrolltruefalse2 win:scrolltruefalse3 doc:scrollendtruefalse2 win:scrollendtruefalse3");
    eval("log = []; a.scrollTop = 9; scrollTo(0, 60)");
    b.update();
    CHECK(eval("log.length") == "0");
    b.set_scroll_y(80.0f); // the user
    b.update();
    CHECK(eval("scrollY + log[0]") == "80doc:scrolltruefalse2");
    // In a frame, and the page around it
    eval("log = []; scrollTo(0, 0); const w = document.getElementById('f').contentWindow; w.scrollTo(0, 30); log.push(w.scrollY)");
    CHECK(eval("log[0] + ' ' + w.document.documentElement.scrollTop") == "30 30");
    b.update();
    b.update();
    CHECK(eval("log.includes('frame30')") == "true");
    eval("w.document.getElementById('t').scrollIntoView()");
    CHECK(eval("w.scrollY > 700 && scrollY > 1500") == "true");
}

void test_scroll_styles() {
    Browser b(400, 300, true);
    b.load_html(R"_(<!DOCTYPE html><style>html{scroll-padding-top:60px;scroll-behavior:smooth}body{margin:0}p{height:1000px;margin:0}#t{scroll-margin:1px 2px 3px}
        #e{scroll-padding:10% auto;scroll-margin:5%;scroll-margin:-4px}</style><p></p><b id=t style="display:block">x</b><p></p><div id=e></div><input id=i>)_", Url::parse("https://styles.test/#t"));
    b.update();
    const auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    CHECK(b.scroll_y() == 939.0f); // the fixed header does not cover it
    CHECK(eval("var cs = id => getComputedStyle(document.getElementById(id)); [cs('t').scrollMargin, cs('t').scrollMarginLeft, cs('e').scrollPadding, cs('e').scrollMargin,"
               "getComputedStyle(document.documentElement).scrollBehavior, cs('t').scrollBehavior, 'scrollMarginInline' in document.body.style].join('|')")
          == "1px 2px 3px|2px|10% auto|-4px|smooth|auto|true");
    // focus() shows the field
    CHECK(eval("scrollTo(0, 0); document.getElementById('i').focus({preventScroll: true}); const y = scrollY; document.getElementById('i').blur(); document.getElementById('i').focus(); y + ' ' + (scrollY > 1000)") == "0 true");
}

// CSS 2.1 9.5: floats in inline elements stand side by side and do not break the line; numbers of the reference engine
void test_floats_in_inline_elements() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px sans-serif}.o{float:left;clear:both}.i{float:left;width:80px;height:30px;margin:0 12px 0 0}.b{display:inline-block;width:20px;height:10px}</style>
        <div class=o id=a><div id=a1 style="width:50px;height:5px"></div><a><img class=i id=a2></a><a><img class=i id=a3></a></div>
        <div class=o id=b><span><i class=i></i><i class=i></i></span></div>
        <div class=o id=c><i class=b></i><span><i class=i></i></span><i class=b></i></div>
        <div class=o id=d><span><i class=i></i></span><p style="margin:0;width:100px;height:3px"></p><span><i class=i></i></span></div>
        <div class=o id=e><span><i class=i></i></span><span><i class=i style="clear:left;width:100px"></i></span></div>
        <div class=o id=f><span><i class=i></i><b class=b></b><br><i class=i></i></span></div>)_", Url::parse("https://floats-in-inlines.test/"));
    b.update();
    const struct { const char* id; Rect r; } want[] = {{"a", {0, 0, 184, 35}}, {"a2", {0, 5, 80, 30}}, {"a3", {92, 5, 80, 30}}, {"b", {0, 35, 184, 30}},
        {"c", {0, 65, 132, 30}}, {"d", {0, 95, 100, 60}}, {"e", {0, 155, 112, 60}}, {"f", {0, 215, 112, 60}}};
    for (const auto& w : want) {
        Rect r{-1, -1, -1, -1};
        b.layout_root()->node_rect(b.document()->get_element_by_id(w.id), r);
        const bool ok = r.x == w.r.x && r.y == w.r.y && r.w == w.r.w && r.h == w.r.h;
        if (!ok) std::fprintf(stderr, "floats_in_inline_elements %s: %g %g %g %g\n", w.id, r.x, r.y, r.w, r.h);
        CHECK(ok);
    }
}

// CSS Text 8.2: letter-spacing follows each character, and a label fits into a box of its own width
void test_letter_spacing() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>span{letter-spacing:5px}</style><span id=a>ii</span><br><i id=a0>ii</i><br><b id=l>a b</b><br><b id=l5 style="letter-spacing:5px">a b</b><p id=p></p>)_", Url::parse("https://spacing.test/"));
    b.update();
    std::string out, err;
    b.js_engine().eval(R"_(const p = document.getElementById('p'), w = i => document.getElementById(i).getBoundingClientRect().width, near = (a, b) => Math.abs(a - b) < 0.02;
        for (const f of ['sans-serif', 'serif', 'monospace']) for (const ls of ['-0.32px', '0.5px', '-0.02em', '.017em']) for (let s = 10; s < 22; s += 1.5) {
            const d = document.createElement('div'); d.style.cssText = `display:inline-flex;font:${s}px/20px ${f};letter-spacing:${ls}`; d.innerHTML = '<span>\n Go on now\n </span>'; p.append(d); }
        [near(w('a') - w('a0'), 10), near(w('l5') - w('l'), 15), [...p.children].filter(d => d.getBoundingClientRect().height > 30).length].join())_", &out, &err);
    CHECK(out == "true,true,0");
    if (out != "true,true,0") std::fprintf(stderr, "letter_spacing: %s %s\n", out.c_str(), err.c_str());
}

// The box of an inline element is as high as its font, whatever the line height is
void test_inline_rects() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px sans-serif}</style><span id=a>ii</span><br><span id=b style="line-height:40px">ii</span><div style="line-height:normal"><span id=c>ii</span></div>
        <div style="line-height:0"><span id=d>ii</span></div>)_", Url::parse("https://inline-rects.test/"));
    b.update();
    Rect r[4];
    for (size_t i = 0; i < 4; ++i) CHECK(b.layout_root()->node_rect(b.document()->get_element_by_id(std::string(1, static_cast<char>('a' + i))), r[i]));
    CHECK(r[0].h == r[2].h && r[1].h == r[2].h && r[3].h == r[2].h && r[2].h > 16.0f && r[2].h < 24.0f);
    CHECK(r[0].y == std::floor((20.0f - r[0].h) * 0.5f) && r[1].y == 20.0f + std::floor((40.0f - r[1].h) * 0.5f) && r[2].y == 60.0f);
}

// Positions and sizes of the reference engine: boxes out of flow stand where they would be in the line; an <svg> with only a ratio
void test_static_positions_and_svg() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/20px monospace}div{position:relative;width:200px}i{position:absolute;width:5px;height:5px}.c{text-align:center}
        b{display:block;height:7px;margin:3px 0}.k::after,.k::before{content:"";position:absolute;width:5px;height:5px;background:red}.r::after{left:auto;bottom:0}svg{display:block}.f{display:flex;width:400px}p{margin:0}</style>
        <div>Tech<i></i></div><div class=c><i></i>Tech</div><div class=c><i style="display:block"></i>Tech</div><div class=c>Tech<i style="display:block"></i></div>
        <div><b></b><i></i></div><div><b></b><i></i><b></b></div><div class=c><b></b><i></i><b></b></div><div class=c><i></i></div>
        <div class=k>Tech</div><div class="k c">Tech</div><div class=k><b></b></div><div class="k c"><b></b></div><div class="k r">Tech <u style="display:inline-block;width:20px"></u></div>
        <div style="width:119px"><svg viewBox="0 0 309 70" width="100%" height="100%"></svg></div><div><svg></svg></div><div><svg width=20></svg></div><div><svg height=20></svg></div><div><svg width="100%"></svg></div>
        <div><svg viewBox="0 0 30 10" height="50%"></svg></div><div style="height:40px"><svg viewBox="0 0 30 10" height="50%"></svg></div><div><svg viewBox="0 0 30 10" width="50%" height="20"></svg></div>
        <div style="display:inline-block;width:auto"><svg viewBox="0 0 30 10" width="100%" height="100%"></svg></div><br>
        <div class=f><svg viewBox="0 0 24 24"></svg><p>text</div><div class=f><svg viewBox="0 0 24 12" style="height:24px"></svg><p>text</div><div class=f><svg viewBox="0 0 24 12" style="max-width:30px"></svg></div>
        <div><svg style="width:50px"></svg></div><div><svg style="height:40px"></svg></div><div><svg width=20 height=10 style="height:20px"></svg></div><div style="float:left;width:auto"><svg height=30 style="height:40px"></svg></div>)_", Url::parse("https://static-positions.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('i,svg')].map(e => { const r = e.getBoundingClientRect(), p = e.closest('div').getBoundingClientRect();
        return e.tagName[0] + (e.tagName == 'I' ? [r.x - p.x, r.y - p.y] : [r.width, r.height]).map(v => Math.round(v)); }).join(' '))_", &r, &e);
    CHECK(r == "I48,0 I76,0 I0,0 I0,20 I0,10 I0,10 I100,10 I100,0 s119,27 s300,150 s20,150 s300,20 s200,150 s200,67 s60,20 s100,20 s300,100 s352,352 s48,24 s30,15 s50,150 s300,40 s20,20 s300,40");
    if (r.find("s20,20 s300,40") == std::string::npos) std::fprintf(stderr, "%s %s\n", r.c_str(), e.c_str());
    std::string red;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        if (box.style->background == Color::rgb(255, 0, 0)) red += std::to_string(static_cast<int>(std::lround(box.border_box.x))) + " ";
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    CHECK(red == "0 48 76 124 0 0 100 100 0 80 " || red == "48 0 124 76 0 0 100 100 80 0 ");
    if (red.find("48") == std::string::npos) std::fprintf(stderr, "%s\n", red.c_str());
}

// CSS Values 5.2 and Quirks Mode 3.2: numbers without a unit are lengths in quirks mode only, and for some properties
void test_unitless_lengths() {
    const std::string page = "<style>.a{width:70px;width:7}.b{border:3px solid;border:7 solid}.c{margin:1px;margin:7 8 px}.d{margin:1px;margin:7 8}.e{inline-size:70px;inline-size:7}"
                             ".f{--x:7;width:var(--x)}.g{line-height:1;line-height:2;font-size:10px}.h{height:9px;height:-0.0}.i{font:20px/1 serif;font:7 serif}</style>"
                             "<div class=a></div><div class=b></div><div class=c></div><div class=d></div><div class=e></div><div class=f></div><div class=g></div><div class=h></div><div class=i></div>"
                             "<img id=m width=5em height=' 7.5 '><table><tr><td id=t width=0 height=40%x></table><svg id=s width=2em height=30></svg><p id=j style='font-size:10px;width:50px'></p>";
    const char* script = "const cs = s => getComputedStyle(document.querySelector(s)); const p = document.querySelector('#j'); p.style.width = 5; p.style.setProperty('gap', '4');"
                         "[cs('.a').width, cs('.b').borderTopWidth, cs('.c').marginLeft, cs('.d').marginLeft, cs('.e').width, cs('.f').width == '7px', cs('.g').lineHeight, cs('.h').height, cs('.i').fontSize,"
                         " cs('#m').width, cs('#m').height, cs('#s').width, cs('#s').height, cs('#j').width, p.style.gap, CSS.supports('width', '7'), CSS.supports('width', '0')].join(' ')";
    for (const bool quirks : {false, true}) {
        Browser b(800, 600, true);
        b.load_html((quirks ? "" : "<!DOCTYPE html>") + page, Url::parse("https://units.test/"));
        b.update();
        std::string r, e;
        CHECK(b.js_engine().eval(script, &r, &e));
        const std::string want = quirks ? "7px 3px 1px 8px 70px true 20px 0px 20px 5px 7.5px 32px 30px 5px  false true" : "70px 3px 1px 1px 70px false 20px 0px 20px 5px 7.5px 32px 30px 50px  false true";
        CHECK(r == want);
        if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want.c_str());
    }
}

// Clipping hides what is outside and takes no room away; clip is for boxes out of flow only
void test_clip() {
    Browser b(300, 300, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0}div{width:100px;height:40px;background:red}.a{position:absolute;left:150px}</style>"
                "<div id=a style='clip-path:inset(100%)'></div><div id=b style='clip-path:inset(0 99% 0 0)'></div><div id=c style='clip:rect(0,0,0,0)'></div>"
                "<div id=d class=a style='top:0;clip:rect(0 50px 20px 0)'></div><div id=e class=a style='top:50px;clip:rect(1px,1px,1px,1px)'></div><div id=f class=a style='top:100px;clip:rect(auto,auto,auto,30px)'></div>", Url::parse("https://clip.test/"));
    b.update();
    std::string r, e;
    CHECK(b.js_engine().eval("[a, b, c, d, e].map(x => x.offsetWidth + 'x' + x.offsetHeight + '@' + x.offsetTop).join()", &r, &e));
    CHECK(r == "100x40@0,100x40@40,100x40@80,100x40@0,100x40@50");
    const auto at = [&](float x, float y) {
        const Node* n = b.layout_root()->hit_test(x, y);
        return n && n->is_element() ? std::string(n->id_attr()) : std::string();
    };
    CHECK(at(50, 20) != "a" && at(50, 100) == "c");
    CHECK(at(160, 10) == "d" && at(210, 10) != "d" && at(160, 30) != "d" && at(151, 51) != "e" && at(160, 110) != "f" && at(190, 110) == "f");
}

// ::placeholder, scrollbar-width and ::-webkit-scrollbar
void test_placeholder_and_scrollbars() {
    Browser b(400, 300, true);
    b.load_html(R"_(<!DOCTYPE html><style>.a::placeholder{color:red;opacity:.5}.b::-webkit-input-placeholder{color:blue}div{width:50px;height:50px;overflow:auto}p{height:200px}
        .n{scrollbar-width:none}.w::-webkit-scrollbar{display:none}.z::-webkit-scrollbar{width:0}.t{scrollbar-width:thin}.k::-webkit-scrollbar{width:8px}</style>
        <input class=a placeholder=x><input class=b placeholder=x><input class=c placeholder=x><input class=a value=v><div class=n><p></p></div><div class=w><p></p></div><div class=z><p></p></div><div class=t><p></p></div><div class=k><p></p></div>)_", Url::parse("https://bars.test/"));
    b.update();
    std::string colors, bars;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        char c[16];
        for (const auto& run : box.inline_runs) {
            std::snprintf(c, sizeof c, "%02x%02x%02x%02x ", run.color.r, run.color.g, run.color.b, run.color.a);
            if (!box.node->attr("class").empty()) colors += c;
        }
        if (box.node && box.node->tag == "div") bars += box.style->scrollbar_width == ScrollbarWidth::None || box.style->scrollbar_hidden ? "- " : "bar ";
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    CHECK(colors == "ff000080 0000ffff 757575ff 000000ff " && bars == "- - - bar bar ");
    if (colors != "ff000080 0000ffff 757575ff 000000ff ") std::fprintf(stderr, "  %s\n", colors.c_str());
    std::string r, e;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('div')].map(d => getComputedStyle(d).scrollbarWidth).join() + CSS.supports('scrollbar-width: wide') + CSS.supports('selector(::-webkit-scrollbar)')", &r, &e) && r == "none,auto,auto,thin,autofalsetrue");
}

// HTML 13.2.6.4.4 <template shadowrootmode>: the answers of the reference engine
void test_declared_shadow_roots() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><body><style>b{color:rgb(1,2,3)}</style><x-a id=a><template shadowrootmode="open" shadowrootdelegatesfocus><style>b{color:rgb(255,0,0)}:host{display:block;width:50px}</style><b>1</b><slot></slot></template><b>light</b></x-a>
<x-a id=b><template shadowrootmode=closed><b>2</b></template></x-a><x-a id=c><template shadowrootmode="open"><x-d><template shadowrootmode=OPEN><i>3</i></template></x-d></template><template shadowrootmode=open>second</template></x-a>
<a id=d><template shadowrootmode=open>no</template></a><template id=t><x-a><template shadowrootmode=open>4</template></x-a></template><x-a id=e></x-a>)_", Url::parse("https://shadow.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_((()=>{const o=[],q=i=>document.getElementById(i);const a=q('a').shadowRoot;o.push(a.mode,a.delegatesFocus,a.host===q('a'),a instanceof ShadowRoot,a.querySelectorAll('*').length,getComputedStyle(a.querySelector('b')).color,getComputedStyle(q('a').lastElementChild).color,getComputedStyle(q('a')).width,a.adoptedStyleSheets.length);
o.push(q('a').querySelectorAll('template').length,q('b').shadowRoot,q('b').childNodes.length,q('c').shadowRoot.firstChild.shadowRoot.innerHTML,q('c').shadowRoot.firstChild.shadowRoot.firstChild.getRootNode().host.localName,q('c').querySelectorAll('template').length,q('d').shadowRoot,q('d').children.length,q('t').content.firstChild.shadowRoot&&1);
const again=q('a').attachShadow({mode:'open'});o.push(again===a,a.childNodes.length);const no=(f)=>{try{return f()&&'none'}catch(e){return e.name}};o.push(no(()=>q('b').attachShadow({mode:'open'})));
q('e').innerHTML='<x-a><template shadowrootmode=open>5</template></x-a>';o.push(q('e').firstChild.shadowRoot,q('e').firstChild.firstChild.localName);
customElements.define('x-d',class extends HTMLElement{constructor(){super();this.had=!!this.shadowRoot}});o.push(q('c').shadowRoot.firstChild.had);return o.join(' ')})())_", &r, &e);
    const char* const want = "open true true true 3 rgb(255, 0, 0) rgb(1, 2, 3) 50px 0 0  0 <i>3</i> x-d 1  1 1 true 0 NotSupportedError  template true";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSSOM View 7: the rectangles of ranges are those of the reference engine
void test_range_rects() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/30px monospace;width:240px}p{margin:0}.l{letter-spacing:5px}.u{text-transform:uppercase}</style>
<p id=a>one   two
 three four <b>five</b> six</p><p id=b class=l>abcdef</p><p id=c class=u>strasse x</p><p id=d>äöü €uro</p><p id=e style="display:none">gone</p><p id=f><i></i></p><div id=g><p>in</p><p>ner</p></div>)_", Url::parse("https://range.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_((()=>{const o=[],q=s=>document.querySelector(s),f=(name,a,i,b,j)=>{const r=document.createRange();r.setStart(a,i);r.setEnd(b,j);const s=x=>[x.x,x.y,x.width,x.height].map(Math.round).join(',');o.push(name+' '+[...r.getClientRects()].map(s).join(' ')+' | '+s(r.getBoundingClientRect()))};
const a=q('#a'),t=a.firstChild;f('word1',t,0,t,3);f('word2',t,6,t,9);f('spaces',t,3,t,6);f('two-three',t,6,t,16);f('collapsed',t,7,t,7);f('all',a,0,a,a.childNodes.length);f('b',a,1,a,2);f('into b',t,11,a.querySelector('b').firstChild,2);
const b=q('#b').firstChild;f('spaced',b,1,b,3);const c=q('#c').firstChild;f('upper',c,4,c,8);const d=q('#d').firstChild;f('euro',d,1,d,5);const e=q('#e').firstChild;f('hidden',e,0,e,2);f('empty',q('#f'),0,q('#f'),1);f('divs',q('#g'),0,q('#g'),2);f('across',q('#g').firstChild.firstChild,1,q('#g').lastChild.firstChild,1);f('el collapsed',a,0,a,0);return o.join('\n')})())_", &r, &e);
    const char* const want = R"_(word1 0,3,36,24 | 0,3,36,24
word2 48,3,36,24 | 48,3,36,24
spaces 36,3,12,24 | 36,3,12,24
two-three 48,3,108,24 | 48,3,108,24
collapsed 60,3,0,24 | 60,3,0,24
all 0,3,217,24 0,33,48,24 0,33,48,24 48,33,48,24 | 0,3,217,54
b 0,33,48,24 0,33,48,24 | 0,33,48,24
into b 96,3,120,24 0,33,24,24 | 0,3,217,54
spaced 17,63,34,24 | 17,63,34,24
upper 48,93,48,24 | 48,93,48,24
euro 12,123,48,24 | 12,123,48,24
hidden  | 0,0,0,0
empty 0,150,0,0 | 0,150,0,0
divs 0,150,240,30 0,153,24,24 0,180,240,30 0,183,36,24 | 0,150,240,60
across 12,153,12,24 0,183,12,24 | 0,153,24,54
el collapsed  | 0,0,0,0)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Text 3 6.1, 6.3: the word places of the reference engine
void test_justified_text() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/30px monospace}div{width:250px;text-align:justify}</style><div>aaaa bbbb cccc dddd eeee ffff</div><div style="text-align-last:center">aaaa bbbb cccc dddd eeee ffff</div><div style="text-align-last:justify">aaaa bbbb cccc dddd eeee ffff</div><div>aaaa bbbb<br>cccc dddd</div><div style="white-space:pre-line">aaaa bbbb
cccc dddd eeee ffff gggg</div><div>aaaa <b style="padding:0 5px">bbbb cccc</b> dddd eeee ffff</div><div style="text-align:right;text-align-last:left">aaaa bbbb cccc dddd eeee ffff</div><div dir=rtl>aaaa bbbb cccc dddd eeee ffff</div><div style="white-space:pre-wrap">aaaa bbbb cccc    dddd eeee ffff</div><div style="white-space:pre-wrap;text-align:right">aaaa bbbb cccc    dddd  </div><div style="white-space:pre-wrap;text-align:right">aaaa bbbb cccc dddd      </div><div style="white-space:nowrap">aaaa bbbb</div><div>aaaaaaaaaaaaaaaaaaaa bbbb cccc</div>)_", Url::parse("https://justify.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_((()=>{const o=[];for(const e of document.querySelectorAll('div')){const r=[],w=document.createTreeWalker(e,4);for(let n;n=w.nextNode();)for(const m of n.data.matchAll(/\S+/g)){const g=document.createRange();g.setStart(n,m.index);g.setEnd(n,m.index+m[0].length);const q=g.getBoundingClientRect();r.push(Math.round(q.x)+','+(Math.round(q.y-e.getBoundingClientRect().y)-3)/30)}o.push(r.join(' '))}return o.join('\n')})())_", &r, &e);
    const char* const want = R"_(0,0 67,0 135,0 202,0 0,1 60,1
0,0 67,0 135,0 202,0 71,1 131,1
0,0 67,0 135,0 202,0 0,1 202,1
0,0 60,0 0,1 60,1
0,0 60,0 0,1 67,1 135,1 202,1 0,2
0,0 69,0 133,0 202,0 0,1 60,1
21,0 81,0 142,0 202,0 0,1 60,1
0,0 67,0 135,0 202,0 142,1 202,1
0,0 101,0 202,0 0,1 60,1 120,1
81,0 142,0 202,0 178,1
0,0 60,0 120,0 181,0
0,0 60,0
0,0 0,1 60,1)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Logical 1: borders, corners, margins, padding, left as in the reference engine
void test_logical_properties() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}div{position:relative}.v{writing-mode:vertical-rl}.w{writing-mode:vertical-lr}</style>
<div style="border:1px solid;border-start-start-radius:3px;border-end-end-radius:7px;border-inline-start-width:5px;border-block-color:red;border-inline:4px dashed blue;border-block-end-style:dotted"></div>
<div dir=rtl style="border:1px solid;border-start-start-radius:3px;border-end-start-radius:4px;border-inline-start-width:5px;margin-inline:3px 9px;padding-inline-start:11px;inset-inline-start:2px"></div>
<div class=v style="border:0 solid;border-start-start-radius:3px;border-start-end-radius:4px;margin-block:3px 9px;margin-inline-start:7px;border-inline-start-width:5px"></div>
<div class=w style="border:0 solid;border-start-start-radius:3px;border-start-end-radius:4px;margin-block:3px 9px;padding-inline:1px 2px;border-inline-width:5px 6px"></div>
<div class=v dir=rtl style="border:0 solid;border-start-start-radius:3px;border-end-end-radius:4px;margin-inline:3px 9px;border-block-width:1px 2px"></div>
<div style="margin-inline:5px;margin-left:8px;padding-left:8px;padding-inline:5px;border:0 solid;border-block:2px solid red"></div>
<div style="border:1px solid;border-inline-color:red blue;border-block-style:dashed dotted;margin:2px;margin-inline:inherit"></div>
<div style="margin-inline-start:4px;direction:rtl"></div>)_", Url::parse("https://logical.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map(e=>{const c=getComputedStyle(e),f=p=>['Top','Right','Bottom','Left'].map(s=>parseFloat(c[p.replace('*',s)])).join(),g=p=>['Top','Right','Bottom','Left'].map(s=>c['border'+s+p]).join(' ').replace(/rgb|, 0|[()]/g,'');return [f('border*Width'),['TopLeft','TopRight','BottomRight','BottomLeft'].map(s=>parseFloat(c['border'+s+'Radius'])).join(),f('margin*'),f('padding*'),c.left].join(' | ')}).join('\n'))_", &r, &e);
    const char* const want = R"_(1,4,1,4 | 3,0,7,0 | 0,0,0,0 | 0,0,0,0 | 0px
1,5,1,1 | 0,3,4,0 | 0,3,0,9 | 0,11,0,0 | -2px
5,0,0,0 | 0,3,4,0 | 7,3,0,9 | 0,0,0,0 | 0px
5,0,6,0 | 3,0,0,4 | 0,9,0,3 | 1,0,2,0 | 0px
0,1,0,2 | 4,0,3,0 | 9,0,3,0 | 0,0,0,0 | 0px
2,0,2,0 | 0,0,0,0 | 0,5,0,8 | 0,5,0,5 | 0px
1,1,1,1 | 0,0,0,0 | 2,0,2,0 | 0,0,0,0 | 0px
0,0,0,0 | 0,0,0,0 | 0,4,0,0 | 0,0,0,0 | 0px)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSSOM 9: top, right, bottom and left of positioned boxes
void test_used_insets() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}.c{position:relative;width:200px;height:100px;padding:10px;border:3px solid;margin:5px}.h{height:auto}p{margin:0;width:20px;height:10px}</style>
<div class="c"><p style="position:relative;"></p></div>
<div class="c"><p style="position:relative;left:10px"></p></div>
<div class="c"><p style="position:relative;right:10px;bottom:5px"></p></div>
<div class="c"><p style="position:relative;left:10%;top:10%"></p></div>
<div class="c"><p style="position:relative;margin:4px"></p></div>
<div class="c"><p style="position:relative;inset:auto 10% 20% auto"></p></div>
<div class="c"><p style="position:absolute;"></p></div>
<div class="c"><p style="position:absolute;left:10px"></p></div>
<div class="c"><p style="position:absolute;right:10px;bottom:5px"></p></div>
<div class="c"><p style="position:absolute;left:10%;top:10%"></p></div>
<div class="c"><p style="position:absolute;margin:4px"></p></div>
<div class="c"><p style="position:absolute;inset:auto 10% 20% auto"></p></div>
<div class="c h"><p style="position:relative;"></p></div>
<div class="c h"><p style="position:relative;left:10px"></p></div>
<div class="c h"><p style="position:relative;right:10px;bottom:5px"></p></div>
<div class="c h"><p style="position:relative;left:10%;top:10%"></p></div>
<div class="c h"><p style="position:relative;margin:4px"></p></div>
<div class="c h"><p style="position:relative;inset:auto 10% 20% auto"></p></div>
<div class="c h"><p style="position:absolute;"></p></div>
<div class="c h"><p style="position:absolute;left:10px"></p></div>
<div class="c h"><p style="position:absolute;right:10px;bottom:5px"></p></div>
<div class="c h"><p style="position:absolute;left:10%;top:10%"></p></div>
<div class="c h"><p style="position:absolute;margin:4px"></p></div>
<div class="c h"><p style="position:absolute;inset:auto 10% 20% auto"></p></div>
<div class=c><p style="position:sticky;right:10px;top:3px"></p></div>
<div class=c><p style="left:10%;top:5px"></p></div>
<div class=c style="transform:rotate(3deg)"><p style="position:fixed;right:10%"></p></div>
<div class=c><p style="position:absolute;display:none;left:10%"></p></div>
<div class=c><div><p style="position:relative;left:10%;top:10%"></p></div></div>
<p style="position:fixed;right:20px;bottom:10px"></p>)_", Url::parse("https://insets.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('p')].map(p=>{const c=getComputedStyle(p);return [c.top,c.right,c.bottom,c.left].join(' ')}).join('\n'))_", &r, &e);
    const char* const want = R"_(0px 0px 0px 0px
0px -10px 0px 10px
-5px 10px 5px -10px
10px -20px -10px 20px
0px 0px 0px 0px
-20px 20px 20px -20px
10px 190px 100px 10px
10px 190px 100px 10px
105px 10px 5px 190px
12px 178px 98px 22px
10px 182px 92px 10px
86px 22px 24px 178px
0px 0px 0px 0px
0px -10px 0px 10px
-5px 10px 5px -10px
1px -20px -1px 20px
0px 0px 0px 0px
-2px 20px 2px -20px
10px 190px 0px 10px
10px 190px 0px 10px
5px 10px 5px 190px
2px 178px 8px 22px
10px 182px -8px 10px
6px 22px 4px 178px
3px 10px auto auto
5px auto auto 10%
10px 22px 100px 178px
auto auto auto 10%
1px -20px -1px 20px
724px 20px 10px 1240px)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

void test_display_and_white_space_parts() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><div></div>)_", Url::parse("https://parts.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_((()=>{const d=document.querySelector('div'),o=[];for(const v of ['block flex','inline flow-root','list-item block','flex inline','block block','list-item flex','inline flow','grid block']){d.style.cssText='display:inline-grid;display:'+v;o.push(CSS.supports('display',v)+' '+getComputedStyle(d).display)}
for(const v of ['white-space-collapse:preserve','white-space-collapse:preserve;text-wrap-mode:nowrap','white-space:pre;white-space-collapse:collapse','white-space-collapse:preserve-breaks','text-wrap-mode:nowrap','white-space:nowrap;text-wrap-mode:wrap']){d.style.cssText=v;o.push(getComputedStyle(d).whiteSpace)}return o.join()})())_", &r, &e);
    const char* const want = "true flex,true inline-block,true list-item,true inline-flex,false inline-grid,false inline-grid,true inline,true grid,pre-wrap,pre,nowrap,pre-line,nowrap,normal";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Align 4.4, 5.3, CSS Flexbox 8, 9: places and scroll ranges of the reference engine
void test_alignment_without_room() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}.f{display:flex;height:50px;width:100px;margin:40px 60px;overflow:auto;scrollbar-width:none}i{height:40px;width:75px;flex:none}</style>
<div class="f" style="justify-content:flex-end"><i></i><i></i></div>
<div class="f" style="justify-content:center"><i></i><i></i></div>
<div class="f" style="justify-content:space-around"><i></i><i></i></div>
<div class="f" style="justify-content:space-between"><i></i><i></i></div>
<div class="f" style="justify-content:safe center"><i></i><i></i></div>
<div class="f" style="justify-content:right"><i></i><i></i></div>
<div class="f" style="gap:10px;justify-content:flex-end"><i></i><i></i></div>
<div class="f" style="padding:10px;justify-content:center"><i></i><i></i></div>
<div class="f" style="flex-direction:row-reverse;"><i></i><i></i></div>
<div class="f" style="flex-direction:row-reverse;justify-content:start"><i></i><i></i></div>
<div class="f" style="flex-direction:row-reverse;justify-content:end"><i></i><i></i></div>
<div class="f" style="flex-direction:row-reverse;justify-content:center"><i></i><i></i></div>
<div class="f" style="flex-direction:column;justify-content:flex-end"><i></i><i></i></div>
<div class="f" style="flex-direction:column;justify-content:center"><i></i><i></i></div>
<div class="f" style="flex-direction:column;justify-content:safe end"><i></i><i></i></div>
<div class="f" style="flex-direction:column;height:auto;max-height:50px;justify-content:flex-end"><i></i><i></i></div>
<div class="f" style="flex-direction:column-reverse;"><i></i><i></i></div>
<div class="f" style="flex-direction:column-reverse;justify-content:flex-end"><i></i><i></i></div>
<div class="f" style="flex-direction:column-reverse;justify-content:center"><i></i><i></i></div>
<div class="f" style="flex-direction:column-reverse;justify-content:space-around"><i></i><i></i></div>
<div class="f" style="flex-wrap:wrap;align-content:flex-end"><i></i><i></i></div>
<div class="f" style="flex-wrap:wrap;align-content:space-around"><i></i><i></i></div>
<div class="f" style="flex-wrap:wrap-reverse;"><i></i><i></i></div>
<div class="f" style="flex-wrap:wrap-reverse;align-content:start"><i></i><i></i></div>
<div class="f" style="flex-wrap:wrap-reverse;align-content:end"><i></i><i></i></div>
<div class="f" style="flex-wrap:wrap-reverse;align-content:center"><i></i><i></i></div>
<div class="f" style="direction:rtl;justify-content:center"><i></i><i></i></div>
<div class="f" style="direction:rtl;justify-content:flex-end"><i></i><i></i></div>
<div class="f" style="direction:rtl;flex-direction:row-reverse;"><i></i><i></i></div>
<div class="f" style="flex-direction:row-reverse;justify-content:left"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-direction:row-reverse;justify-content:end"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-direction:column-reverse;justify-content:space-between"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-direction:column-reverse;justify-content:start"><i style="width:30px;height:20px"></i></div>
<div class="f" style="direction:rtl;justify-content:left"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-wrap:wrap-reverse;align-items:start"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-wrap:wrap-reverse;align-items:end"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-direction:column;direction:rtl;align-items:start"><i style="width:30px;height:20px"></i></div>
<div class="f" style="flex-direction:column;direction:rtl;align-items:flex-end"><i style="width:30px;height:20px"></i></div>
<div class="f" style="align-items:right"><i style="width:30px;height:20px"></i></div>
<div class="f" style="align-items:last baseline"><i style="width:30px;height:20px"></i></div>
<div class="f" style="align-items:flex-end"><i style="width:150px;height:80px"></i></div>
<div class="f" style="align-items:safe flex-end"><i style="width:150px;height:80px"></i></div>
<div class="f" style="flex-direction:column;align-items:safe center"><i style="width:150px;height:80px"></i></div>
<div class="f" style="justify-content:flex-end"><i style="width:150px;height:80px;margin:auto"></i></div>
<div class="f" style=""><i style="width:150px;height:80px;margin:auto"></i></div>
<div class="f" style="display:grid;grid-template:80px/150px;justify-content:unsafe center;align-content:unsafe flex-end"><i style="width:150px;height:80px"></i></div>
<div class="f" style="display:grid;grid-template:80px/150px;justify-content:safe center"><i style="width:150px;height:80px"></i></div>
<div class="f" style="display:grid;grid-template:50px/100px;place-items:safe center"><i style="width:150px;height:80px"></i></div>
<div class="f" style="display:grid;grid-template:50px/100px;place-items:end center"><i style="width:150px;height:80px"></i></div>
<div class="f" style="display:grid;grid-template:50px/100px;place-items:safe end unsafe end"><i style="width:150px;height:80px"></i></div>)_", Url::parse("https://align.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.f')].map(p=>{const q=p.getBoundingClientRect(),a=[...p.children].map(e=>{const r=e.getBoundingClientRect();return (r.x-q.x)+','+(r.y-q.y)}).join(' ')+' | '+p.scrollWidth+'x'+p.scrollHeight;p.scrollTo(-999,-999);const l=p.scrollLeft+','+p.scrollTop;p.scrollTo(999,999);return a+' | '+l+' '+p.scrollLeft+','+p.scrollTop}).join('\n'))_", &r, &e);
    const char* const want = R"_(-50,0 25,0 | 100x50 | 0,0 0,0
-25,0 50,0 | 125x50 | 0,0 25,0
0,0 75,0 | 150x50 | 0,0 50,0
0,0 75,0 | 150x50 | 0,0 50,0
0,0 75,0 | 150x50 | 0,0 50,0
-50,0 25,0 | 100x50 | 0,0 0,0
-60,0 25,0 | 100x50 | 0,0 0,0
-15,10 60,10 | 145x70 | 0,0 25,0
25,0 -50,0 | 150x50 | -50,0 0,0
75,0 0,0 | 100x50 | 0,0 0,0
25,0 -50,0 | 150x50 | -50,0 0,0
50,0 -25,0 | 125x50 | -25,0 0,0
0,-30 0,10 | 100x50 | 0,0 0,0
0,-15 0,25 | 100x65 | 0,0 0,15
0,0 0,40 | 100x80 | 0,0 0,30
0,-30 0,10 | 100x50 | 0,0 0,0
0,10 0,-30 | 100x80 | 0,-30 0,0
0,40 0,0 | 100x50 | 0,0 0,0
0,25 0,-15 | 100x65 | 0,-15 0,0
0,40 0,0 | 100x50 | 0,0 0,0
0,-30 0,10 | 100x50 | 0,0 0,0
0,0 0,40 | 100x80 | 0,0 0,30
0,10 0,-30 | 100x80 | 0,-30 0,0
0,40 0,0 | 100x50 | 0,0 0,0
0,10 0,-30 | 100x80 | 0,-30 0,0
0,25 0,-15 | 100x65 | 0,-15 0,0
50,0 -25,0 | 125x50 | -25,0 0,0
75,0 0,0 | 100x50 | 0,0 0,0
0,0 75,0 | 150x50 | 0,0 50,0
0,0 | 100x50 | 0,0 0,0
70,0 | 100x50 | 0,0 0,0
0,30 | 100x50 | 0,0 0,0
0,0 | 100x50 | 0,0 0,0
0,0 | 100x50 | 0,0 0,0
0,0 | 100x50 | 0,0 0,0
0,30 | 100x50 | 0,0 0,0
70,0 | 100x50 | 0,0 0,0
0,0 | 100x50 | 0,0 0,0
0,0 | 100x50 | 0,0 0,0
0,30 | 100x50 | 0,0 0,0
0,-30 | 150x50 | 0,0 50,0
0,0 | 150x80 | 0,0 50,30
0,0 | 150x80 | 0,0 50,30
-50,0 | 100x80 | 0,0 0,30
0,0 | 150x80 | 0,0 50,30
-25,-30 | 125x50 | 0,0 25,0
0,0 | 150x80 | 0,0 50,30
0,0 | 150x80 | 0,0 50,30
-25,-30 | 125x50 | 0,0 25,0
-50,0 | 100x80 | 0,0 0,30)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Align 4: which values there are
void test_alignment_values() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><div></div>)_", Url::parse("https://avals.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_((()=>{const d=document.querySelector('div'),o=[];for(const [p,v] of [['justify-content','safe center'],['justify-content','right'],['justify-content','first baseline'],['justify-content','center center'],['align-content','last baseline'],['align-content','left'],['align-items','left'],['align-items','unsafe end'],['align-items','first baseline'],['align-self','safe self-end'],['justify-items','left'],['justify-self','auto'],['place-items','last baseline safe end'],['place-items','safe center'],['place-content','center'],['place-content','start right'],['place-self','auto end'],['place-self','end bogus']]){d.style.cssText=p+':'+v;const c=getComputedStyle(d);o.push(p+':'+v+' '+(d.style.length>0)+' '+[c.alignContent,c.justifyContent,c.alignSelf].join())}return o.join('\n')})())_", &r, &e);
    const char* const want = R"_(justify-content:safe center true normal,safe center,auto
justify-content:right true normal,right,auto
justify-content:first baseline false normal,normal,auto
justify-content:center center false normal,normal,auto
align-content:last baseline false normal,normal,auto
align-content:left false normal,normal,auto
align-items:left false normal,normal,auto
align-items:unsafe end true normal,normal,auto
align-items:first baseline true normal,normal,auto
align-self:safe self-end true normal,normal,safe self-end
justify-items:left true normal,normal,auto
justify-self:auto true normal,normal,auto
place-items:last baseline safe end true normal,normal,auto
place-items:safe center true normal,normal,auto
place-content:center true center,center,auto
place-content:start right true start,right,auto
place-self:auto end true normal,normal,auto
place-self:end bogus false normal,normal,auto)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Overflow 2.2: boxes without a size, padding, margins and transforms
void test_scrollable_overflow() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}.f{height:30px;width:200px;margin:20px;overflow:auto;scrollbar-width:none;position:relative}</style>
<div class="f" style=""><div style="width:0;margin-left:190px"><div style="width:48px;height:0"></div></div></div>
<div class="f" style=""><div style="width:0;margin-left:190px"><div style="width:48px;height:0"><div style="width:90px;height:5px"></div></div></div></div>
<div class="f" style=""><div style="position:absolute;left:250px;top:70px"></div></div>
<div class="f" style=""><div style="position:absolute;left:250px;top:10px;height:100px;width:0"></div></div>
<div class="f" style=""><div style="width:10px;height:0;margin-bottom:50px"></div></div>
<div class="f" style=""><div style="width:100px;height:0;position:relative;left:150px;top:80px"></div></div>
<div class="f" style=""><div style="width:100px;height:5px;transform:translateX(150px)"></div></div>
<div class="f" style=""><div style="width:100px;height:10px;transform-origin:0 0;transform:scale(3,8)"></div></div>
<div class="f" style=""><div style="overflow-x:clip;width:20px;height:5px"><div style="width:250px;height:60px"></div></div></div>
<div class="f" style=""><div style="width:20px;height:5px;overflow:hidden"><div style="width:300px;height:90px"></div></div></div>
<div class="f" style="padding:10px"><div style="width:250px;height:60px;margin:7px"></div></div>
<div class="f" style="padding:10px"><div style="width:250px;height:60px;position:absolute"></div></div>
<div class="f" style="padding:10px"><div style="height:5px;width:5px"><div style="width:250px;height:60px"></div></div></div>
<div class="f" style="padding:10px"><div style="width:250px;height:60px;position:relative;left:20px;top:30px"></div></div>
<div class="f" style="padding:10px"><div style="width:250px;height:60px;margin-bottom:-40px;margin-right:-30px"></div></div>
<div class="f" style="padding:10px"><div style="width:0;height:0;margin:0 0 50px 240px"></div></div>
<div class="f" style="padding:10px;display:flex"><div style="flex:none;width:250px;height:60px;margin:7px"></div></div>
<div class="f" style="overflow:visible;padding:10px"><div style="width:250px;height:60px;margin:7px"></div></div>
<div class="f" style="overflow:visible"><div style="width:0;height:0;margin:0 0 50px 240px"></div></div>
<div class="f" style="direction:rtl;padding:10px"><div style="height:5px;width:5px"><div style="width:250px;height:60px"></div></div></div>)_", Url::parse("https://overflow.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.f')].map(p=>p.scrollWidth+'x'+p.scrollHeight).join(' '))_", &r, &e);
    const char* const want = R"_(200x30 280x30 200x30 200x30 200x50 200x30 250x30 300x80 200x60 200x30 284x94 260x70 260x70 280x100 260x70 260x70 284x94 267x77 200x30 260x70)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Overflow 3, 2.2: boxes out of flow are overflow of their containing block, not of what lies between
void test_overflow_of_positioned_boxes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px monospace}.c{position:relative;width:500px;height:30px;margin:4px}.b{width:300px;height:20px}a{display:block;height:20px}i{position:absolute;inset:0}a::after{content:""}.p::after{position:absolute;inset:0}.f::after{position:fixed;left:0;top:0;width:900px;height:90px}s{position:absolute;left:0;top:0;width:700px;height:50px}</style>
<div class=c><div class=b><a><i></i></a></div></div>
<div class=c><div class=b><a class=p></a></div></div>
<div class=c><div class=b style="position:relative"><a class=p><s></s></a></div></div>
<div class=c><div class=b><a class=p style="overflow:hidden"></a></div></div>
<div class=c><div class=b><a class=f></a></div></div>
<div class=c><div class=b style="transform:scale(1)"><a class=f></a></div></div>
<div class=c><div class=b><a><u style="position:relative;left:320px;display:block;width:50px;height:20px"></u></a></div></div>
<div class=c><div class=b style="overflow:hidden"><a><s></s></a></div></div>
<div class=c><div class=b style="overflow:auto"><a style="position:relative"><s></s></a></div></div>
<div class=c><div class=b style="position:relative"><a style="overflow:hidden"><s></s></a></div></div>
<div class=c><div class=b style="position:relative;overflow:hidden"><a><s></s></a></div></div>
<div class=c><div class=b><a style="overflow:hidden;position:relative"><s></s></a></div></div>
<div class=c><div class=b style="filter:blur(0)"><a style="overflow:hidden;position:relative"><s style="position:fixed"></s></a></div></div>)_", Url::parse("https://overflow.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.c')].map(e=>{const b=e.firstElementChild,a=b.firstElementChild;return [e,b,a].map(x=>x.scrollWidth+'x'+x.scrollHeight).join(' ')}).join('|'))_", &r, &e);
    const char* const want = "500x30 300x20 300x20|500x30 300x20 300x20|700x50 700x50 300x20|500x30 300x20 300x20|500x30 300x20 300x20|900x90 900x90 300x20|500x30 370x20 370x20|"
                             "700x50 300x20 300x20|500x30 700x50 700x50|700x50 700x50 300x20|500x30 700x50 300x20|500x30 300x20 700x50|700x50 700x50 300x20";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS 2.2 9.2.1.1: blocks divide the inline element around them; the boxes of inline elements
void test_blocks_in_inline_elements() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:10px/20px monospace}.f{width:300px;margin:0 0 10px}b{display:block;font-weight:400}i{font-style:normal}.k::before{content:"";display:block;height:7px}.l::after{content:"zz";display:block;height:9px}</style>
<div class=f>x <span>before<b>block</b>after</span> y</div>
<div class=f><span> <b>block</b> </span></div>
<div class=f><span>a<b>1</b> <b>2</b>m<b>3</b></span></div>
<div class=f>x <span style="border:3px solid;padding:5px;margin:7px">before<b>block</b>after</span> y</div>
<div class=f><span style="border:3px solid;padding:5px;margin:7px"><b>block</b></span></div>
<div class=f><span style="position:relative">before<u style="position:absolute;inset:0"></u><b>block</b>after</span></div>
<div class=f><span style="position:relative"><u style="position:absolute;inset:0"></u><b>block</b></span></div>
<div class=f><span style="position:relative"><b style="margin:10px;padding:5px">block<u style="position:absolute;right:0;bottom:0;width:10px;height:10px"></u></b></span></div>
<div class=f><span style="position:relative;left:10px;top:5px">before<b>block</b>after</span></div>
<div class=f>x <span style="border-left:4px solid">a <i style="border:2px solid">b<b>block</b>c</i> d</span> y</div>
<div class=f><b style="margin:10px 0">p</b><span><b style="margin:15px 0">block</b></span><b style="margin:10px 0">n</b></div>
<div class=f><span>a<b style="margin:15px 0">block</b>c</span></div>
<div class=f><span><b style="margin:15px 0">block</b></span></div>
<div class=f><span>a<i style="float:left;width:20px;height:50px"></i><b>block</b>c</span></div>
<div class=f><span>a<i style="display:contents"><b>block</b></i>c</span></div>
<div class=f><span>a<br><b>block</b><br>c</span></div>
<div class=f><span style="width:50px;height:70px;overflow:hidden"><b>block</b></span></div>
<div class=f><span class="k l"><b>block</b></span></div>
<div class=f><span class=k>text</span> u</div>
<div class=f><div style="float:left"><span>long text here<b>block</b>z</span></div><div style="clear:both"></div></div>
<div class=f><div style="text-align:center"><span>aa<b style="width:100px">block</b>cc</span></div></div>
<div class=f><span style="position:relative">a<u style="position:absolute;inset:0"></u><br>mid<br>c</span></div>
<div class=f>x <span><i style="display:inline-block;width:20px;height:30px"></i></span> y</div>
<div class=f>x <span>a <i>b</i><br>c <i style="font-size:20px">d</i></span> y</div>
<div class=f>x<span></span> y <span><i></i></span></div>)_", Url::parse("https://divide.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.f')].map(p=>{p.scrollIntoView();const q=p.getBoundingClientRect(),f=r=>[r.x-q.x,r.y-q.y,r.width,r.height].map(Math.round).join(),s=p.querySelector('span'),o=[];for(let y=5;y<q.height;y+=10)o.push([3,290].map(x=>document.elementFromPoint(q.x+x,q.y+y).tagName[0]).join(''));return q.height+' '+f(s.getBoundingClientRect())+' ['+[...s.getClientRects()].filter(r=>r.width&&r.height).map(f).join(' ')+'] '+[...p.querySelectorAll('i,b,u')].map(e=>e.tagName+(e.getClientRects().length?f(e.getBoundingClientRect()):'')).join(' ')+' '+[s.offsetLeft,s.offsetWidth,s.offsetHeight]+' '+o.join(' ')}).join('\n'))_", &r, &e);
    const char* const want = R"_(60 0,4,300,51 [12,4,36,11 0,20,300,20 0,44,30,11] B0,20,300,20 12,300,51 DD DD BB BB SD DD
20 0,0,300,20 [0,0,300,20] B0,0,300,20 0,300,20 BB BB
100 0,4,300,96 [0,4,6,11 0,20,300,40 0,64,6,11 0,80,300,20] B0,20,300,20 B0,40,300,20 B0,80,300,20 0,300,96 SD DD BB BB BB BB SD DD BB BB
60 0,-4,300,67 [19,-4,44,27 0,20,300,20 0,36,38,27] B0,20,300,20 19,300,67 DD DD BB BB SD SD
60 0,-4,300,67 [7,-4,8,27 0,20,300,20 0,36,8,27] B0,20,300,20 7,300,67 DD DD BB BB SD SD
60 0,4,300,51 [0,4,36,11 0,20,300,20 0,44,30,11] U0,4,30,51 B0,20,300,20 0,300,51 UD UD UB UB UD DD
20 0,0,300,20 [0,0,300,20] U0,0,300,20 B0,0,300,20 0,300,20 UU UU
30 0,0,300,30 [0,0,300,30] B10,0,280,30 U290,20,10,10 0,300,30 SS SS SU
60 10,9,300,51 [10,9,36,11 10,25,300,20 10,49,30,11] B10,25,300,20 10,300,51 DD DD DB DB DD DD
60 0,4,300,51 [12,4,24,11 0,20,300,20 0,44,20,11] I0,2,300,55 B0,20,300,20 12,300,51 DD DD BB BB ID ID
90 0,35,300,20 [0,35,300,20] B0,0,300,20 B0,35,300,20 B0,70,300,20 0,300,20 BB BB DD BB BB DD DD BB BB
90 0,4,300,81 [0,4,6,11 0,35,300,20 0,74,6,11] B0,35,300,20 0,300,81 SD DD DD BB BB DD DD SD DD
20 0,0,300,20 [0,0,300,20] B0,0,300,20 0,300,20 BB BB
60 0,4,300,51 [20,4,6,11 0,20,300,20 20,44,6,11] I0,0,20,50 B0,20,300,20 20,300,51 ID ID IB IB ID DD
60 0,4,300,51 [0,4,6,11 0,20,300,20 0,44,6,11] I B0,20,300,20 0,300,51 SD DD BB BB SD DD
80 0,4,300,71 [0,4,6,11 0,20,300,20 0,64,6,11] B0,20,300,20 0,300,71 SD DD BB BB DD DD SD DD
20 0,0,300,20 [0,0,300,20] B0,0,300,20 0,300,20 BB BB
36 0,0,300,36 [0,0,300,36] B0,7,300,20 0,300,36 SS BB BB SS
27 0,0,300,22 [0,0,300,7 0,11,24,11]  0,300,22 SS SD DD
60 0,4,84,51 [0,4,84,11 0,20,84,20 0,44,6,11] B0,20,84,20 0,84,51 SD DD BD BD SD DD
60 0,4,300,51 [144,4,12,11 0,20,300,20 144,44,12,11] B0,20,100,20 144,300,51 DD DD BS BS DD DD
60 0,4,18,51 [0,4,6,11 0,24,18,11 0,44,6,11] U0,4,6,51 0,18,51 UD UD UD UD UD DD
37 12,21,20,11 [12,21,20,11] I12,0,20,30 12,20,11 DD DD DD DD
44 0,4,30,35 [12,4,18,11 0,28,24,11] I24,4,6,11 I12,18,12,24 12,30,35 DD DD DD SD
20 6,4,0,11 [] I18,4,0,11 6,0,11 DD DD)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Text 3 4.2, CSS 2.1 17.4.1: places of the reference engine
void test_tabs_and_captions() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/30px monospace}pre{margin:0;font:inherit}table{border-spacing:0}td,caption{padding:0}</style>
<pre>a	b	cc	d</pre><pre style="tab-size:4">a	b	abcd	d</pre><pre style="tab-size:50px">a	b	abcd	d</pre><pre style="tab-size:4">ab<b>c	d</b>	e</pre><pre style="tab-size:0">a	b</pre><pre style="tab-size:4">	x
		y</pre><div style="white-space:pre-wrap;tab-size:4;width:100px">abc	def	ghi	jkl</div><pre style="tab-size:4;padding-left:7px">a	b</pre><pre style="tab-size:4;letter-spacing:2px">a	b</pre>
<table><caption style="caption-side:bottom">below</caption><caption>above</caption><tr><td>cell</table><p>after
<table style="margin:0 0 40px"><caption style="caption-side:bottom;margin-top:5px">b</caption><tr><td>c</table><p>d<div style="float:left;white-space:pre;tab-size:4">ab	c</div>)_", Url::parse("https://tabs.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_((()=>{const o=[];for(const e of document.querySelectorAll('pre,div,td,caption,table,p')){const r=[],w=document.createTreeWalker(e,4),t=e.getBoundingClientRect();if(e.tagName!='TABLE')for(let n;n=w.nextNode();)for(const m of n.data.matchAll(/\S+/g)){const g=document.createRange();g.setStart(n,m.index);g.setEnd(n,m.index+m[0].length);const q=g.getBoundingClientRect();r.push(Math.round(q.x)+','+Math.round((q.y-t.y-3)/30))}o.push(e.tagName+' '+Math.round(t.y)+' '+Math.round(t.height)+' | '+r.join(' '))}return o.join('\n')})())_", &r, &e);
    const char* const want = R"_(PRE 0 30 | 0,0 96,0 193,0 289,0
PRE 30 30 | 0,0 48,0 96,0 193,0
PRE 60 30 | 0,0 50,0 100,0 200,0
PRE 90 30 | 0,0 24,0 48,0 96,0
PRE 120 30 | 0,0 12,0
PRE 150 60 | 48,0 96,1
DIV 210 60 | 0,0 48,0 0,1 48,1
PRE 270 30 | 7,0 55,0
PRE 300 30 | 0,0 56,0
TABLE 330 90 | 
CAPTION 390 30 | 0,0
CAPTION 330 30 | 0,0
TD 360 30 | 0,0
P 440 30 | 0,0
TABLE 490 65 | 
CAPTION 525 30 | 0,0
TD 490 30 | 0,0
P 595 30 | 0,0
DIV 645 30 | 0,0 48,0)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSS Text 4 6.2: the lines of the reference engine
void test_balanced_lines() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;width:600px;font:16px monospace}p{text-wrap:balance}</style><p>over while every a sleeping a over a animal while the other in over jumps dog</p>
        <p>while other sleeping dog forest dog while every over quietly the forest sleeping dog every dog the while continues other other dog other in other over the other every continues jumps continues over a</p>
        <p>brown quietly a lazy other the other animal dog in fox sleeping other quick sleeping while fox while sleeping continues every quietly while other jumps in in quietly sleeping other the jumps over animal quietly forest a jumps brown other</p>
        <p>the animal fox every quietly sleeping jumps every quietly animal in in lazy forest while forest animal animal over dog while forest dog in the every while forest while jumps forest the fox the lazy while quick jumps animal the forest sleeping sleeping</p>
        <p>the the fox a jumps over brown other animal forest jumps sleeping dog fox dog over while lazy quick forest quick other other every quick the the forest jumps fox every while the lazy over quick a the quietly lazy brown animal other while over the other while brown the over lazy over a quick in dog the</p>
        <p>fox the a over fox brown every jumps other fox quietly the every over sleeping quietly fox other fox brown a a every other over the brown lazy animal sleeping the animal the fox other jumps the forest animal every brown forest while the fox forest other a every animal jumps while forest brown quietly fox while in every brown continues in quick lazy in lazy dog brown jumps dog fox sleeping forest in over sleeping</p>)_", Url::parse("https://balance.test/"));
    b.update();
    std::string r;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        float y = -1e9f;
        size_t n = 0;
        std::string ends;
        for (const auto& run : box.inline_runs) {
            if (run.rect.y > y + 5.0f) { ++n; y = run.rect.y; ends += "/"; }
            else ends.erase(ends.rfind('/') + 1);
            ends += std::to_string(std::lround(run.rect.x + run.rect.w));
        }
        if (n) r += (r.empty() ? "" : " ") + std::to_string(n) + ":" + ends.substr(1);
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    const char* const want = "2:347/385 4:453/482/491/462 5:453/443/482/424/443 5:472/501/491/462/453 6:482/462/491/453/501/472 7:559/549/578/597/578/578/501";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", r.c_str(), want);
}

// CSS 2.1 10.8.1: fonts that stand in for missing characters make a line of normal height larger
void test_extent_of_other_fonts() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><meta charset=utf-8><style>body{margin:0;font-family:serif}</style><p>abc</p><p>abc 天地</p><p style="line-height:20px">天地</p><p>abc<br>天地<br>abc</p>)_", Url::parse("https://extent.test/"));
    b.update();
    std::vector<float> h;
    std::vector<Rect> first; // run of each box, drawn in the middle of its rectangle
    const ComputedStyle* st = nullptr;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        if (!box.inline_runs.empty()) {
            h.push_back(box.border_box.h);
            first.push_back(box.inline_runs[0].rect);
            if (!st) st = &*box.style;
        }
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    CHECK(h.size() == 4 && st);
    if (h.size() != 4 || !st) return;
    FontEngine fonts;
    const FontMetrics m = fonts.metrics(st->font_family, st->font_size, st->font_weight, st->font_italic, st->font_families.get());
    TextExtent e = fonts.extent("天地", st->font_family, st->font_size, st->font_weight, st->font_italic, st->font_families.get());
    e.add({m.ascent, m.descent});
    CHECK(h[0] == m.line_height);
    CHECK(h[1] == std::max(h[0], e.above + e.below));
    CHECK(h[2] == 20.0f);
    CHECK(first[0].h == m.line_height && first[1].h == m.line_height && first[2].h == 20.0f);
    CHECK(h[3] == h[0] * 2.0f + h[1]);
    CHECK(fonts.extent("abc", st->font_family, st->font_size, st->font_weight, st->font_italic, nullptr).above == 0.0f);
}

// CSS Pseudo 4 2.2: numbers of the reference engine
void test_first_letter() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/20px monospace}p,div{margin:0;width:200px}.a::first-letter{font-size:40px;line-height:40px}.b::first-letter{float:left;font-size:60px;line-height:40px;padding-right:8px}
        .c::first-letter{color:red;margin-left:12px}.d:first-letter{text-transform:uppercase}</style>
        <p class=a>Once <b>x</b></p><p class=b>It was <b>x</b> a b c d e f g h</p><div class=c><p>
 “Who”<b>x</b></p>yy</div><p class=d><i>so</i><b>x</b></p><div class=a><p><b></b></p></div><p>Or <b>x</b></p>)_", Url::parse("https://letter.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval("[...document.querySelectorAll('p,b')].map(e=>{const r=e.getBoundingClientRect();return e.tagName+[r.x,r.y,r.height].map(Math.round)}).join(' ')", &r, &e);
    const char* const want = "P0,0,40 B72,15,24 P0,40,40 B116,38,24 P0,80,20 B72,78,24 P0,120,20 B24,118,24 P0,140,0 B0,140,0 P0,140,20 B36,138,24";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", r.c_str(), want);
    std::string red;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        for (const auto& run : box.inline_runs) if (run.color == Color::rgb(255, 0, 0)) red += run.text + "|";
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    CHECK(red == "\xe2\x80\x9cW|");
}

// ::before and ::after have every kind of layout that elements have; numbers of the reference engine
void test_generated_layout() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/20px monospace}div{position:relative;width:200px;overflow:hidden}
.a::before{background:red;content:"";position:absolute;width:100%;height:10px;max-width:50%}.b::before{background:red;content:"";display:block;width:100%;max-width:40px;height:30px;max-height:12px}
.c::before{background:red;content:"ab";display:inline-block;width:100px;text-align:center}.d::before{background:red;content:"ab";display:flex;width:100px;height:40px;align-items:center;justify-content:center}
.e::before{background:red;content:"";float:left;width:30px;height:30px}.f::after{background:red;content:"";float:right;width:30px;height:15px}.g::before,.g::after{background:red;content:" ";display:table}.g::after{clear:both}
.h::before{background:red;content:"aa bb cc dd ee ff gg hh";display:block}.i::after{background:red;content:"";display:inline-block;width:10px;height:10px;position:relative;left:5px;top:3px}
.j::before{background:red;content:"";display:block;aspect-ratio:2;width:50%}.k::after{background:red;content:"a b";position:absolute;right:0;top:0;padding:0 5px}.l{display:flex;justify-content:center;height:40px;align-items:center}.l::before{background:red;content:"";position:absolute;width:20px;height:20px}
.m::before{background:red;content:"x";position:absolute;inset:0;display:grid;place-items:center}.m{height:60px}.n::before{background:red;content:"a\A b";white-space:pre;display:inline-block}.o::before{background:red;content:"";display:inline-block;height:100%;vertical-align:middle}.o{height:60px}</style>
<div class=a>x</div><div class=b>x</div><div class=c>x<b>x</b></div><div class=d>x</div><div class=e>x<b>x</b></div><div class=f>x</div><div class=g><b style="float:left">x</b></div><div class=h>x</div><div class=i>x<b>x</b></div><div class=j>x</div><div class=k>x</div><div class=l><b>x</b></div><div class=m>x</div><div class=n><b>x</b></div><div class=o><b>x</b></div>)_", Url::parse("https://generated.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval("[...document.querySelectorAll('div,b')].map(e=>{const r=e.getBoundingClientRect(),p=(e.closest('div')).getBoundingClientRect();return e.tagName=='DIV'?e.className+r.height:[r.x-p.x,r.y-p.y].map(v=>Math.round(v-.01))}).join(' ')", &r, &e);
    const char* const want = "a20 b32 c20 112,-2 d60 e30 42,-2 f20 g20 0,0 h60 i20 12,-2 j70 k20 l40 94,10 m60 n40 12,18 o60 0,16";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", r.c_str(), want);
    // Those out of flow: max-width, centred by the flex container, stretched between the insets
    std::string red;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        const Rect& at = box.border_box;
        if (box.style->position == Position::Absolute && box.style->background == Color::rgb(255, 0, 0))
            for (const float v : {at.x, at.w, at.h}) red += std::to_string(std::lround(v)) + " ";
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    CHECK(red == "0 100 10 154 46 20 90 20 20 0 200 60 ");
    if (red.find("90 20 20") == std::string::npos) std::fprintf(stderr, "  %s\n", red.c_str());
}

// CSS 2.1 9.4.3: position: relative moves a box from its place in every kind of layout; numbers of the reference engine
void test_relative_places() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px sans-serif}i{position:relative;left:10px;top:5px;width:20px;height:20px;display:block}.x{width:200px;height:40px}</style>
<div class=x style="display:flex"><i></i></div><div class=x style="display:flex;flex-direction:column"><i></i><i style="left:auto;right:3px"></i></div><div class=x style="display:grid"><i></i></div><div class=x><i style="float:left"></i></div><div class=x><i style="display:inline-block"></i></div>
<div class=x><i style="display:inline-flex"></i></div><div class=x style="display:flex;align-items:center;justify-content:center"><i style="top:10%"></i></div><div class=x><i style="display:table"></i></div><table class=x cellpadding=0 cellspacing=0><tr><td><i style="display:table-cell;width:auto"></i><tr><td style="position:relative;left:7px" class=t>x</table><div class=x><span><i style="float:left"></i></span></div><div class=x style="columns:2"><i></i><i></i></div>)_", Url::parse("https://relative.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval("[...document.querySelectorAll('i,.t')].map(e=>{const r=e.getBoundingClientRect(),p=(e.closest('.x')).getBoundingClientRect();return [r.x-p.x,r.y-p.y].map(Math.round)}).join(' ')", &r, &e);
    const char* const want = "10,5 10,5 -3,25 10,5 10,5 10,5 10,5 100,14 10,5 10,5 7,20 10,5 10,5 118,5";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", r.c_str(), want);
}

// CSS Flexbox 9.4: also controls, images and tables are stretched in a column; numbers of the reference engine
void test_column_stretch() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px sans-serif}.f{display:flex;flex-direction:column;width:300px}.f>*{padding:0;border:0;min-height:0}button{width:auto}</style>
        <div class=f><button>x</button><input><textarea rows=1></textarea><button style="max-width:100px">x</button><button style="margin:0 20px">x</button><button style="min-width:400px">x</button></div>
        <div class=f><svg width=20 height=10></svg><svg viewBox="0 0 20 10"></svg><canvas width=30 height=10></canvas></div>
        <div class=f style="height:100px"><button style="flex:1">x</button></div><div class=f><table><td>x</table></div><div class=f style="width:30px"><button style="align-self:start;padding:0 5px">xxxxxxxxxxxxxx</button></div>)_", Url::parse("https://stretch.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval("[...document.querySelectorAll('.f>*')].map(e=>{const r=e.getBoundingClientRect();return e.tagName.slice(0,4)+[r.x,r.width].map(Math.round)}).join(' ') + ' ' + document.querySelector('canvas').offsetHeight", &r, &e);
    const char* const want = "BUTT0,300 INPU0,300 TEXT0,300 BUTT0,100 BUTT20,260 BUTT0,400 svg0,20 svg0,300 CANV0,300 BUTT0,300 TABL0,300 BUTT0,103 100";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", r.c_str(), want);
}

// CSSOM 9: elements without a box have computed styles, too; those outside of the document have none
void test_hidden_computed_styles() {
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0;width:400px}.h{display:none}.h i{color:red;width:50%}.h u{display:flex;width:50px;height:2em}b{width:77px}</style>"
                "<div class=h id=h><i id=i>x<b id=b>y</b></i><u id=u><s id=s></s></u></div><span id=p>text</span><div id=d></div><div id=g style='width:50%'></div>"
                "<p id=q style='display:none;width:25%;height:10%'></p>", Url::parse("https://hidden.test/"));
    b.update();
    std::string r, e;
    const char* want = "inline rgb(255, 0, 0) 50%|inline rgb(255, 0, 0) 77px auto|flex 50px 32px|block auto|none|auto auto|auto auto|400px 0px|200px|25% 10%|[  ]|inline rgb(0, 0, 255)";
    CHECK(b.js_engine().eval("(()=>{const c=(e,...p)=>p.map(k=>getComputedStyle(e)[k]).join(' '), n=document.createElement('div');n.style.color='red';"
        "const o=[c(i,'display','color','width'),c(b,'display','color','width','height'),c(u,'display','width','height'),c(s,'display','width'),c(document.querySelector('style'),'display'),"
        "c(h,'width','height'),c(p,'width','height'),c(d,'width','height'),c(g,'width'),c(q,'width','height'),'['+c(n,'color','display','width')+']'];"
        "i.style.color='blue';o.push(c(b,'display','color'));return o.join('|')})()", &r, &e));
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// CSSOM View 5: the element that is drawn on top, not the last one in the tree
void test_element_from_point() {
    Browser b(300, 300, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0;height:2000px}div{width:100px;height:40px}</style><div id=a style='position:relative;z-index:1'><b id=t>x</b></div><div id=b style='margin-top:-40px'></div>"
                "<div id=c></div><div id=d style='margin-top:-40px;pointer-events:none'></div><div id=h></div><script>h.attachShadow({mode:'open'}).innerHTML='<p id=s style=\"margin:0;height:40px\"></p>'</script>", Url::parse("https://point.test/"));
    b.update();
    auto is = [&](const char* js, const char* want) {
        std::string r, e;
        const bool ok = b.js_engine().eval(js, &r, &e) && r == want;
        if (!ok) std::fprintf(stderr, "  %s: %s %s, want %s\n", js, r.c_str(), e.c_str(), want);
        CHECK(ok);
    };
    is("var at = (x, y, d = document) => { const e = d.elementFromPoint(x, y); return e && (e.id || e.tagName); }; [at(50, 20), at(3, 10), at(50, 60), at(50, 100), at(50, 100, h.shadowRoot), at(200, 200), at(-1, 5), at(500, 5)].join()", "a,t,c,h,s,BODY,,");
    is("document.elementsFromPoint(3, 10).slice(0, 2).map(e => e.id).join() + document.elementsFromPoint(3, 10).pop().tagName", "t,aHTML");
    is("scrollTo(0, 60); at(50, 10)", "c");
}

// CSSOM View 6: one rectangle for each line, none without a box; jQuery's :visible asks for them
void test_client_rects() {
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0;font:20px/30px monospace}i{padding:0 5px;border:1px solid}</style><p style='margin:0;width:200px'>ab <i id=i>cde <b>fgh</b> ijk lmn<br>op</i> qr</p>"
                "<div id=d style='width:50px;height:0'></div><div id=n style='display:none'><u id=u>x</u></div><table id=t><caption>c</caption><tr><td>x</table>", Url::parse("https://rects.test/"));
    b.update();
    auto is = [&](const char* js, const char* want) {
        std::string r, e;
        const bool ok = b.js_engine().eval(js, &r, &e) && r == want;
        if (!ok) std::fprintf(stderr, "  %s: %s %s, want %s\n", js, r.c_str(), e.c_str(), want);
        CHECK(ok);
    };
    is("var r = i.getClientRects(), u = i.getBoundingClientRect(); [r.length, r[0].top < r[1].top, r[1].left, r[2].bottom == u.bottom, r[0].right == u.right, r.item(3)].join()", "3,true,0,true,true,");
    is("[d, n, u = document.getElementById('u'), t, document.createElement('p')].map(e => e.getClientRects().length).join()", "1,0,0,1,0");
}

// CSSOM 6.7.2: scripts get declarations in one form (all values as in Chromium)
void test_declaration_text() {
    const std::pair<const char*, const char*> cases[] = {
        {"opacity: .55", "0.55"}, {"opacity: +.5", "0.5"}, {"opacity: 1.0", "1"}, {"opacity: 5E1", "50"}, {"opacity: 50%", "0.5"}, {"opacity: -.0", "0"}, {"opacity: 0.123456789", "0.123457"},
        {"margin-left: .5em", "0.5em"}, {"margin-left: +5PX", "5px"}, {"margin-left: 1.50Rem", "1.5rem"}, {"margin-left: 00.0", "0px"}, {"margin-left: 1e3px", "1000px"},
        {"margin: .5em  1.0px", "0.5em 1px"}, {"color: RED", "red"}, {"color: #FFF", "rgb(255, 255, 255)"}, {"color: rgba(0,0,0,.5)", "rgba(0, 0, 0, 0.5)"}, {"color: #0000ff34", "rgba(0, 0, 255, 0.204)"},
        {"display: BLOCK", "block"}, {"transform: translate(.5px,1.0px)  scale(.5)", "translate(0.5px, 1px) scale(0.5)"}, {"transition-duration: .3s", "0.3s"},
        {"background-image: url(a.5.png)", "url(\"a.5.png\")"}, {"background-image: linear-gradient(red .5%,blue)", "linear-gradient(red 0.5%, blue)"}, {"font-family: 'Foo .5',Arial", "\"Foo .5\", Arial"},
        {"font: 1.0em/1.50 a", "1em / 1.5 a"}, {"line-height: 1.50", "1.5"}, {"z-index: 010", "10"}, {"z-index: 2147483647", "2147483647"}, {"content: \".50\"", "\".50\""}, {"--x:  .50 ", ".50"},
        {"grid-template-columns: 1.0fr  .5fr", "1fr 0.5fr"}, {"left: var(--x, .50px)", "var(--x, .50px)"}, {"aspect-ratio: 1.0/.5", "1 / 0.5"},
    };
    for (const auto& [in, want] : cases) {
        const std::string_view text = in;
        const size_t colon = text.find(':');
        const std::string got = css_value_text(text.substr(0, colon), text.substr(colon + 1));
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "  %s: %s, want %s\n", in, got.c_str(), want);
    }

    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><p id=p style='margin:1px 2px;Width:.5em ;--Y: a ; foo:bar;height : 1px ! important'>x</p>", Url::parse("https://text.test/"));
    b.update();
    auto is = [&](const char* js, const char* want) {
        std::string r, e;
        const bool ok = b.js_engine().eval(js, &r, &e) && r == want;
        if (!ok) std::fprintf(stderr, "  %s: %s %s, want %s\n", js, r.c_str(), e.c_str(), want);
        CHECK(ok);
    };
    is("var s = p.style; [s.getPropertyPriority('height'), s.getPropertyPriority('HEIGHT'), s.getPropertyPriority('width'), s.getPropertyPriority('nope'), s.marginLeft, s.marginBottom, s.width].join()", "important,important,,,2px,1px,0.5em");
    is("s.cssText.replace(' foo: bar;', '')", "margin: 1px 2px; width: 0.5em; --Y: a; height: 1px !important;");
    is("s.setProperty('width', '2.50em', 'important'); [s.width, s.getPropertyPriority('width'), s.removeProperty('width'), '[' + s.removeProperty('width') + ']', s.removeProperty('--Y')].join()", "2.5em,important,2.5em,[],a");
    is("s.removeProperty('margin-top') + ' ' + s.marginTop + s.marginLeft + ' ' + s.margin", "1px 2px ");
    is("s.cssText = 'margin:1px;margin-top:5px;;color:RED'; s.margin = '2px'; s.cssText + getComputedStyle(p).marginTop", "margin: 2px; color: red;2px");
    is("s.setProperty('color', 'blue', 'bogus'); s.color = 'nonsense'; s.opacity = '.5'; s.setProperty('color', ''); p.getAttribute('style')", "margin: 2px; opacity: 0.5;");
    is("var c = getComputedStyle(p), n = []; for (const f of [() => c.removeProperty('top'), () => c.setProperty('top', '1px')]) try { f(); } catch (e) { n.push(e.name); } n.join() + '[' + c.getPropertyPriority('opacity') + ']'",
       "NoModificationAllowedError,NoModificationAllowedError[]");
}

// CSS 2.1 10.7: the smallest height wins over the largest one
void test_min_max_height() {
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><div id=a style='max-height:10px;min-height:20px'>x<br>y<br>z</div><div id=b style='height:50px;max-height:30px;min-height:40px;box-sizing:border-box;padding:5px'></div>", Url{});
    b.update();
    std::string r, e;
    CHECK(b.js_engine().eval("a.offsetHeight + ' ' + b.offsetHeight", &r, &e) && r == "20 40");
}

// CSS Conditional 3: sheets and scripts get the same answer, and only what is known is supported
void test_supports() {
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><p>x</p>", Url::parse("https://supports.test/"));
    const auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    for (const char* yes : {"display: grid", "width: 100dvh", "width: fit-content", "color: color-mix(in lab, red, red)", "--x: 1", "float: inherit", "width: var(--x)", "-webkit-line-clamp: 2",
                            "grid-template-rows: subgrid", "text-wrap: balance", "container-type: size", "font: 1px a", "anchor-scope: --a", "top: anchor(bottom)"}) {
        CHECK(eval_supports_condition("(" + std::string(yes) + ")"));
        CHECK(eval("CSS.supports('" + std::string(yes) + "') && CSS.supports('(" + yes + ")') && CSS.supports(...'" + yes + "'.split(': '))") == "true");
    }
    for (const char* no : {"color: nonsense", "-webkit-backdrop-filter: blur(1px)", "float: sideways", "width: 1foo", "display: masonry", "anchor-scope: a", "margin-trim: inline", "-webkit-hyphens: none", "-moz-orient: inline",
                           "color: anchor(bottom)", "font: -apple-system-body", "position: -webkit-sticky", "grid-template-rows: masonry", "nonsense: 1"}) {
        CHECK(!eval_supports_condition("(" + std::string(no) + ")") && eval_supports_condition("not (" + std::string(no) + ")"));
        CHECK(eval("CSS.supports('" + std::string(no) + "')") == "false");
    }
    CHECK(eval("[CSS.supports('(display: grid) and (not (display: masonry))'), CSS.supports('selector(:has(a))'), CSS.supports('selector(:nonsense)'), CSS.supports('')].join()") == "true,true,false,false");
}

// CSS Namespaces 3: an undeclared prefix makes the selector invalid; a namespace weighs nothing
void test_namespaces() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!DOCTYPE html><style>#h :not(svg|*){color:red}</style><style>@namespace svg "http://www.w3.org/2000/svg";#h :not(svg|*){color:red}#h b{color:blue}svg|a{color:lime}*|u{color:lime}</style>
        <style>@namespace url(http://www.w3.org/2000/svg);a,.s{color:blue}</style><div id=h><b>x</b><i class=s>x</i></div><u>x</u><a>x</a><svg><a class=s>x</a></svg>)_", Url::parse("https://ns.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval("[...document.querySelectorAll('b,i,u,a')].map(e => getComputedStyle(e).color.slice(4, -1)).join(' ')", &r, &e);
    CHECK(r == "0, 0, 255 255, 0, 0 0, 255, 0 0, 0, 0 0, 0, 255");
    if (r != "0, 0, 255 255, 0, 0 0, 255, 0 0, 0, 0 0, 0, 255") std::fprintf(stderr, "%s %s\n", r.c_str(), e.c_str());
}

// HTML 6.6: what can take the focus, and what loses it; answers of the reference engine
void test_focusable() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><style>.h{display:none}.v{visibility:hidden}</style><input id=a><input id=b><input id=c><div id=d>x</div><p class=h><input id=e></p>
        <input id=k disabled><fieldset id=fs disabled><legend><input id=g></legend><input id=l></fieldset><div inert><input id=m></div><p style="display:contents" tabindex=0 id=o>x</p><input id=v class=v>)_", Url::parse("https://focus.test/"));
    b.update();
    const auto eval = [&](const char* code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    CHECK(eval("var log = [], $ = i => document.getElementById(i), at = () => document.activeElement.id || document.activeElement.tagName;"
               "for (const x of 'abc') $(x).addEventListener('blur', () => log.push('blur ' + x)); $('a').focus();"
               "[...'deklmov'].map(x => ($(x).focus(), at())).join('') + log") == "aaaaaaa");
    CHECK(eval("$('g').focus(); at()") == "g");
    CHECK(eval("[...document.querySelectorAll(':disabled')].map(e => e.id) + ' ' + document.querySelectorAll('div:enabled').length") == "k,fs,l 0");
    eval("$('a').focus(); log = []; $('a').className = 'h'");
    b.update();
    CHECK(eval("at() + log") == "BODYblur a");
    eval("$('b').focus(); $('b').className = 'v'");
    b.update();
    CHECK(eval("at()") == "BODY");
    eval("$('c').focus(); $('c').disabled = true");
    b.update();
    CHECK(eval("at() + log") == "BODYblur a,blur b,blur c");
}

// CSS Text 4 6.2: lines of the reference engine
void test_text_balance() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/20px monospace}div{width:400px;text-wrap:balance}</style>
        <div>You're the writer. Grammarly's here to help.<br></div><div><b>You're the writer.</b> Grammarly's <i>here to</i> help.</div>
        <div>aa bb cc dd ee ff gg hh<br>ii jj kk ll mm nn oo pp qq rr ss tt uu vv</div>
        <div style="text-indent:60px">aa bb cc dd ee ff gg hh ii jj kk ll mm nn oo pp</div><div>supercalifragilisticexpialidociousness aa bb cc dd</div>
        <div style="text-wrap-style:auto">You're the writer. Grammarly's here to help.</div><div style="text-align:center">You're the writer. Grammarly's here to help.</div>)_", Url::parse("https://balance.test/"));
    b.update();
    std::string lines;
    float y = -1.0f, x = 0.0f;
    const std::function<void(const LayoutBox&)> walk = [&](const LayoutBox& box) {
        for (const auto& r : box.inline_runs) {
            if (r.rect.y != y) lines += lines.empty() ? "" : "|";
            x = r.rect.y != y ? r.rect.x : x;
            y = r.rect.y;
            lines += r.text;
        }
        for (const auto& ch : box.children) walk(*ch);
    };
    walk(*b.layout_root());
    CHECK(lines == "You're the writer.|Grammarly's here to help.|You're the writer.|Grammarly's here to help.|aa bb cc dd ee ff gg hh|ii jj kk ll mm nn oo pp qq rr ss|tt uu vv|"
                   "aa bb cc dd ee ff gg|hh ii jj kk ll mm nn oo pp|supercalifragilisticexpialidociousness|aa bb cc dd|You're the writer. Grammarly's|here to help.|You're the writer.|Grammarly's here to help.");
    if (lines.find("|aa bb cc dd ee ff gg|hh") == std::string::npos) std::fprintf(stderr, "%s\n", lines.c_str());
    CHECK(x > 40.0f); // the last line is centred in the whole width
}

// CSS Containment 3: @container and cqw follow the size of the containers. Widths of the reference engine
void test_container_queries() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><style>
        body{margin:0;font:16px/20px sans-serif} .w{container-type:inline-size;width:400px} .n{container:side / inline-size;width:300px}
        p{margin:0;width:10px;height:10px;font-size:16px}
        @container (max-width: 448px){.a{width:20px}} @container (min-width: 500px){.a{width:99px}}
        @container side (width > 250px){.b{width:30px}} @container other (width > 1px){.b{width:99px}}
        @container (min-height: 1px){.c{width:99px}} @container style(--k: v){.d{width:40px}} @container style(--k: w){.d{width:99px}}
        .w{--k:v} .e{width:10cqw;height:10cqh} .f{width:calc(5cqi + 1px)}
        @container (max-width: 20em){.g{width:50px}} .em{font-size:20px}
        .s{container-type:size;width:200px;height:100px} @container (orientation: landscape) and (height = 100px){.h{width:60px}} .i{width:50cqmin;height:50cqmax}
        .auto{container-type:size} .auto p{height:50px}
        .fl{display:inline-block;container-type:inline-size;padding:3px}
        .ps{container-type:inline-size;width:320px} @container (width = 320px){.ps::before{content:"";display:block;width:70px;height:7px}}
        .out{container-type:inline-size;width:500px} .in{container-type:inline-size;width:50%} @container (width = 500px){.in{width:60%}} @container (width = 300px){.j{width:80px}}
        .k{width:10px} @container not (width < 100px){.k{width:90px}} @container (width < 100px) or (width > 390px){.l{width:15px}}
        .nest{width:10px;@container (width = 400px){width:25px}}
        </style>
        <p class="a o"></p>
        <div class=w><p class=a></p><p class=b></p><p class=c></p><p class=d></p><p class=e></p><p class=f></p><p class=l></p><p class=nest></p>
        <div class=n><p class=a></p><p class=b></p><p class=k></p></div></div>
        <div class="w em"><p class=g></p></div>
        <div class=s><p class=h></p><p class=i></p></div>
        <div class=auto><p></p></div><span class=fl>text</span>
        <div class=ps></div><div class=out><div class=in><p class=j></p></div></div><p class=e></p>)_", Url::parse("https://containers.test/"));
    b.update();
    auto eval = [&b](const char* js) {
        std::string r, e;
        b.js_engine().eval(js, &r, &e);
        if (!e.empty()) std::fprintf(stderr, "%s\n", e.c_str());
        return r;
    };
    const char* const widths = "[...document.querySelectorAll('p,div,span')].map(e => (e.className || e.tagName) + ' ' + Math.round(e.getBoundingClientRect().width)).join()";
    const std::string all = eval(widths);
    CHECK(all == "a o 10,w 400,a 20,b 10,c 10,d 40,e 40,f 21,l 15,nest 25,n 300,a 20,b 30,k 90,w em 400,g 50,s 200,h 60,i 50,auto 1280,P 10,fl 6,ps 320,out 500,in 300,j 80,e 128");
    if (all.find("w 400") == std::string::npos) std::fprintf(stderr, "%s\n", all.c_str());
    CHECK(eval("[...document.querySelectorAll('.s,.i,.auto,.ps')].map(e => e.offsetHeight).join()") == "100,100,0,7");
    CHECK(eval("const w = document.querySelector('.w'); w.style.width = '600px'; [...w.children].slice(0, 6).map(e => e.offsetWidth).join()") == "99,10,10,40,60,31");
    CHECK(eval("getComputedStyle(document.querySelector('.n')).containerType + ' ' + getComputedStyle(document.querySelector('.n')).containerName") == "inline-size side");
}

// HTML 6.6.7: the first element with a box gets the focus and is shown, but not if the address points into the page
void test_autofocus() {
    const char* page = "<!DOCTYPE html><style>body{margin:0}p{height:1000px;margin:0}</style><input id=a autofocus style='display:none'><p id=t></p><input id=b autofocus><input id=c autofocus>"
                       "<script>var log = ''; addEventListener('focusin', e => log += e.target.id)</script>";
    for (const char* url : {"https://autofocus.test/", "https://autofocus.test/#t"}) {
        Browser b(400, 300, true);
        b.load_html(page, Url::parse(url));
        b.update();
        std::string r, e;
        b.js_engine().eval("document.activeElement.tagName + ' ' + document.activeElement.id + ' ' + log + ' ' + (scrollY > 700)", &r, &e);
        CHECK(r == (std::string_view(url).ends_with("#t") ? "BODY   false" : "INPUT b b true"));
        if (!e.empty()) std::fprintf(stderr, "%s\n", e.c_str());
    }
}

// Values of the reference engine
void test_offsets() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:10px}#w{position:relative;border:4px solid;padding:3px;width:200px;height:90px;overflow:auto}
        #in{margin:5.5px;width:100.6px;height:40.4px;border:2px solid;border-left-width:6px;padding:1px}table{border-spacing:2px}td{width:50px;height:20px;padding:0;border:1px solid}
        #ab{position:absolute;left:30px;top:20px;width:10px;height:10px}#tr{transform:translate(20px,30px);width:30px;height:30px}#rel{position:relative;left:5px;top:6px}#n{display:none}</style>
        <div id=w><div id=in></div><div id=big style="height:300px"></div></div><table id=t><tr id=r><td id=d1><i id=i1>x</i><td id=d2></table><div id=ab></div>
        <div id=tr><u id=u>k</u></div><div id=rel><em id=e>q</em></div><div id=n></div><button id=b style="border:3px solid;width:80px;height:30px">b</button>)_", Url::parse("https://offsets.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_(scrollTo(0, 5); const all = {}; for (const e of document.querySelectorAll('[id]'))
        all[e.id] = [e.offsetLeft, e.offsetTop, e.clientLeft, e.clientTop, e.clientWidth, e.clientHeight, e.offsetParent && (e.offsetParent.id || e.offsetParent.tagName)].join(' ');
        document.getElementById('w').scrollTop = 50; all.moved = document.getElementById('in').offsetTop; JSON.stringify(all))_", &r, &e);
    const char* const want[] = {
        R"("w":"10 10 4 4 206 96 BODY")", R"("in":"9 9 6 2 103 42 w")", R"("big":"3 60 0 0 200 300 w")", R"("t":"10 114 0 0 110 26 BODY")",
        R"("d1":"2 2 1 1 50 20 t")", R"("d2":"56 2 1 1 50 20 t")", R"("ab":"30 20 0 0 10 10 BODY")", R"("tr":"10 140 0 0 30 30 BODY")",
        R"("n":"0 0 0 0 0 0 ")", R"("moved":9)"};
    for (const char* w : want) CHECK(r.find(w) != std::string::npos);
    CHECK(r.find(R"("i1":"0 )") != std::string::npos && r.find(R"("u":"0 0 0 0 0 0 tr")") != std::string::npos && r.find(R"("rel":"15 176 )") != std::string::npos);
    for (const char* w : want) if (r.find(w) == std::string::npos) return void(std::fprintf(stderr, "%s\nnot in %s\n", w, r.c_str()));
}

// Values of the reference engine
void test_width_by_ratio() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;width:600px}div{margin-bottom:4px}.r{aspect-ratio:2/1;height:24px;background:red}</style>
        <div id=b1 class=r></div>
        <div id=b2 class=r style="padding:5px;box-sizing:border-box"></div>
        <div id=b3 class=r style="padding:5px"></div>
        <div><span id=ib class=r style="display:inline-block"></span><span id=ib2 class=r style="display:inline-block;padding:3px;border:1px solid">x</span></div>
        <div id=fl style="float:left" class=r></div><div style="clear:both"></div>
        <div style="display:flex"><a id=fa style="display:flex"><span id=f1 class=r></span></a><span id=f2 class=r></span><span id=f3 style="aspect-ratio:3;height:auto;width:30px"></span></div>
        <div style="display:flex;height:40px"><span id=f4 style="aspect-ratio:2"></span><span id=f5 style="aspect-ratio:2;height:50%"></span><span id=f6 class=r style="flex:1"></span></div>
        <div style="display:grid;grid-template-columns:200px 200px"><span id=g1 class=r></span><span id=g2 class=r style="justify-self:start"></span></div>
        <div style="display:grid;grid-template-columns:auto auto;justify-content:start"><span id=g3 class=r></span><span id=g4>xx</span></div>
        <div style="position:relative;height:50px"><i id=p1 class=r style="position:absolute;left:10px"></i><i id=p2 style="position:absolute;left:100px;top:5px;bottom:5px;aspect-ratio:2"></i></div>
        <div id=m1 class=r style="max-width:30px"></div>
        <div id=m2 class=r style="min-width:80px"></div>
        <div id=m3 style="aspect-ratio:2;height:50px;max-height:20px"></div>
        <div style="width:max-content"><div id=w1 class=r></div></div>
        <div id=w2 style="aspect-ratio:2;height:20px"><div style="width:90px;height:4px"></div></div>
        <div style="height:60px"><div id=w3 style="aspect-ratio:2;height:50%"></div></div>)_", Url::parse("https://ratio.test/"));
    b.update();
    const struct { const char* id; float w, h; } want[] = {
        {"b1", 48, 24}, {"b2", 48, 24}, {"b3", 58, 34}, {"fl", 48, 24}, {"f1", 48, 24}, {"f2", 48, 24}, {"f3", 30, 24},
        {"f4", 80, 40}, {"f5", 40, 20}, {"f6", 480, 24}, {"g1", 48, 24}, {"g2", 48, 24}, {"g3", 48, 24}, {"p1", 48, 24}, {"p2", 80, 40},
        {"m1", 30, 24}, {"m2", 80, 24}, {"m3", 40, 20}, {"w1", 48, 24}, {"w3", 60, 30}};
    for (const auto& w : want) {
        const LayoutBox* box = b.layout_root()->find_box(b.document()->get_element_by_id(w.id));
        const Rect r = box ? box->border_box : Rect{};
        CHECK(std::fabs(r.w - w.w) < 0.6f && std::fabs(r.h - w.h) < 0.6f);
        if (std::fabs(r.w - w.w) >= 0.6f || std::fabs(r.h - w.h) >= 0.6f) std::fprintf(stderr, "%s: %g %g, not %g %g\n", w.id, r.w, r.h, w.w, w.h);
    }
}

// UAX 14, also through inline elements; no line begins with a comma
void test_line_breaks() {
    Browser b(1280, 800, true);
    b.load_html(R"_(<!DOCTYPE html><meta charset=utf-8><style>div{font-size:16px;white-space:normal}</style>
        <div id=a style="width:49px">你好，世界</div><div id=b style="width:33px">你好，世界</div>
        <div id=c style="width:17px">漢<b>字</b>漢</div><div id=d style="width:17px;word-break:keep-all">你好 世界</div>
        <div id=e style="width:1px">café—bar a b “x”</div><div id=f style="width:1px;word-break:break-all">éa</div>
        <div id=g style="width:1px">Do­nau</div><div id=h>Do­nau</div>)_", Url::parse("https://lines.test/"));
    b.update();
    const auto lines = [&](const char* id) {
        std::string out;
        float y = -1.0f;
        std::vector<const LayoutBox*> todo{b.layout_root()->find_box(b.document()->get_element_by_id(id))};
        if (!todo[0]) return out;
        for (const auto& run : todo[0]->inline_runs) {
            const float base = run.rect.y + run.rect.h;
            if (y >= 0.0f && base > y + 4.0f) out += '|';
            y = base;
            out += run.text;
        }
        return out;
    };
    const char* const want[][2] = {{"a", "你好，|世界"}, {"b", "你|好，|世界"}, {"c", "漢|字|漢"},
                                   {"d", "你好|世界"}, {"e", "café|—|bar|a b|“x”"}, {"f", "é|a"}, {"g", "Do­-|nau"}, {"h", "Do­nau"}};
    for (const auto& w : want) {
        CHECK(lines(w[0]) == w[1]);
        if (lines(w[0]) != w[1]) std::fprintf(stderr, "%s: %s\n", w[0], lines(w[0]).c_str());
    }
}

// Media queries of a frame follow its size
void test_frame_media_queries() {
    Browser b(1600, 700, true);
    std::string out, err;
    b.load_html(R"(<!doctype html><style>body{margin:0}iframe{border:0;display:block}</style>
        <iframe id=f style="width:300px;height:200px" srcdoc="<style>body{margin:0}@media (min-width:599px){p{margin-left:9px}}@media (min-width:1400px){p{margin-left:20px}}</style><style media='(max-width:400px)'>p{margin-top:7px}</style><p id=p>x</p>"></iframe>)", Url::parse("https://frames.test/"));
    auto margins = [&](std::string_view width) {
        CHECK(b.js_engine().eval("document.getElementById('f').style.width = '" + std::string(width) + "'; 0", &out, &err));
        b.update();
        out.clear();
        CHECK(b.js_engine().eval("(() => { const w = document.getElementById('f').contentWindow, s = w.getComputedStyle(w.document.getElementById('p')); return s.marginLeft + ' ' + s.marginTop; })()", &out, &err));
        return out;
    };
    CHECK(margins("300px") == "0px 7px");
    CHECK(margins("700px") == "9px 16px");
    CHECK(margins("1500px") == "20px 16px");
    CHECK(margins("350px") == "0px 7px");
}

} // namespace

// CSS Sizing 3, 5.2.1: a percentage in min-width is nothing and in max-width no limit when a box is measured for its parent
void test_relative_limits_by_content() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:10px/10px monospace;width:420px}.g{display:flex;flex-flow:wrap;gap:8px;width:fit-content;border:1px solid}.g>*{flex:1 1 auto;height:10px;background:#ccc}.g i{display:block;width:80px}</style><body>
<div class=g style="min-width:300px"><b style="min-width:calc(50% - 4px)"><i></i></b><b style="min-width:calc(50% - 4px)"><i></i></b></div>
<div class=g><b style="min-width:calc(50% - 4px)"><i></i></b><b style="min-width:calc(50% - 4px)"><i></i></b></div>
<div class=g><b style="min-width:50%"><i></i></b><b style="min-width:50%"><i></i></b></div>
<div class=g><b style="min-width:calc(10% + 100px)"><i></i></b><b><i></i></b></div>
<div class=g><b style="max-width:50%"><i></i></b><b><i></i></b></div>
<div class=g><b style="max-width:calc(10% + 20px)"><i></i></b><b><i></i></b></div>
<div class=g style="flex-wrap:nowrap"><b style="min-width:calc(50% - 4px)"><i></i></b><b style="min-width:calc(50% + 4px)"><i></i></b></div>
<div class=g style="display:block"><b style="display:block;min-width:calc(50% + 100px)"><i></i></b></div>
<div class=g style="display:block"><b style="display:inline-block;min-width:calc(50% + 100px)"><i></i></b></div>
<div class=g style="display:inline-block"><b style="display:inline-block;min-width:calc(50% - 4px)"><i></i></b><b style="display:inline-block;min-width:50%"><i></i></b></div>
<div class=g style="display:grid"><b style="min-width:calc(50% + 100px)"><i></i></b></div>
<div class=g><b style="width:50%"><i></i></b><b style="width:calc(50% + 10px)"><i></i></b></div>
<div class=g><b style="flex-basis:50%"><i></i></b><b style="flex-basis:calc(50% + 10px)"><i></i></b></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.g')].map((e,i)=>i+': '+[e,...e.children].map(x=>x.offsetLeft+','+(x.offsetTop-e.offsetTop)+' '+x.getBoundingClientRect().width.toFixed(1)+'x'+x.offsetHeight).join(' | ')).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0: 0,0 302.0x12 | 1,1 146.0x10 | 155,1 146.0x10
1: 0,0 170.0x12 | 1,1 80.0x10 | 89,1 80.0x10
2: 0,0 170.0x30 | 1,1 168.0x10 | 1,19 168.0x10
3: 0,0 190.0x30 | 1,1 188.0x10 | 1,19 188.0x10
4: 0,0 170.0x12 | 1,1 80.0x10 | 89,1 80.0x10
5: 0,0 170.0x12 | 1,1 36.8x10 | 46,1 123.2x10
6: 0,0 170.0x12 | 1,1 80.0x10 | 89,1 88.0x10
7: 0,0 102.0x12 | 1,1 150.0x10
8: 0,0 102.0x14 | 1,1 150.0x10
9: 0,0 162.0x14 | 1,1 80.0x10 | 81,1 80.0x10
10: 0,0 102.0x12 | 1,1 150.0x10
11: 0,0 170.0x30 | 1,1 168.0x10 | 1,19 168.0x10
12: 0,0 170.0x30 | 1,1 168.0x10 | 1,19 168.0x10)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// A button without text stands on the lower edge of its content, other controls where their text would be
void test_empty_button_baseline() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/30px serif}p{margin:0}</style><p>x<button></button></p><p>x<button style="height:20px"></button></p><p>x<button style="padding:5px 0 9px;border:0"></button></p><p>x<button><i style="display:block;height:9px"></i></button></p><p>x<button><i style="display:inline-block;height:9px"></i></button></p><p>x<input type=submit value=""></p><p>x<input type=button></p><p>x<select></select></p><p>x<button><svg width=9 height=9></svg></button></p><p>x<button style="height:40px"><i style="display:block;height:9px"></i></button></p><p>x<button style="overflow:hidden">x</button></p>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('p')].map(p=>{const r=p.getBoundingClientRect(),q=p.children[0].getBoundingClientRect();return r.height+' '+(q.y-r.y).toFixed(1)+' '+q.height.toFixed(1)}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(30 17.0 6.0
30 3.0 20.0
30 15.0 14.0
30 8.0 15.0
30 5.0 21.0
30 5.0 21.0
30 5.0 21.0
30 6.0 19.0
30 5.0 21.0
47 0.0 40.0
30 5.0 21.0)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// env(): the safe areas of a window are 0, unknown names give the fallback
void test_env_values() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;--a:env(safe-area-inset-top);--b:max(env(safe-area-inset-left),3px);--c:env(nope,7px);--d:env(nope);--e:env( safe-area-inset-top , 9px );--f:env(nope,var(--b));--g:env(titlebar-area-width,5px)} div{padding-left:1px}</style>
<div style="padding-left:env(safe-area-inset-top)"></div><div style="padding-left:env(safe-area-inset-top,4px)"></div><div style="padding-left:env(nope,4px)"></div><div style="padding-left:env(nope)"></div><div style="padding-left:max(env(safe-area-inset-left),3px)"></div><div style="padding-left:calc(env(safe-area-inset-left) + 3px)"></div><div style="padding-left:var(--a)"></div><div style="padding-left:var(--b)"></div><div style="padding-left:var(--c)"></div><div style="padding-left:var(--d)"></div><div style="padding-left:var(--e)"></div><div style="padding-left:var(--f)"></div><div style="padding-left:var(--g)"></div><div style="padding-left:env(nope,var(--b))"></div><div style="padding-left:env(nope,env(nope2,6px))"></div><div style="padding-left:env(keyboard-inset-height,6px)"></div><div style="padding-left:env(safe-area-max-inset-bottom,6px)"></div><div style="padding-left:ENV(Safe-area-inset-top,6px)"></div><div style="padding-left:env(safe-area-inset-top 1,6px)"></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map(e=>e.getAttribute('style')+' -> '+e.style.paddingLeft+' -> '+getComputedStyle(e).paddingLeft).join('\n')+'\n'+['a','b','c','d','e','f','g'].map(p=>p+'='+getComputedStyle(document.body).getPropertyValue('--'+p)).join('\n')+'\n'+['safe-area-inset-top','safe-area-inset-right','viewport-segment-width 0 0','safe-area-max-inset-top','keyboard-inset-top','keyboard-inset-width','titlebar-area-x','preferred-text-scale'].map(n=>{document.body.style.setProperty('--x','env('+n+',none)');return n+': '+getComputedStyle(document.body).getPropertyValue('--x')}).join('\n')+CSS.supports('padding','env(x)')+CSS.supports('padding-left','max(env(x),1px)'))_", &got, &e);
    const std::string_view want = R"_(padding-left:env(safe-area-inset-top) -> env(safe-area-inset-top) -> 0px
padding-left:env(safe-area-inset-top,4px) -> env(safe-area-inset-top,4px) -> 0px
padding-left:env(nope,4px) -> env(nope,4px) -> 4px
padding-left:env(nope) -> env(nope) -> 0px
padding-left:max(env(safe-area-inset-left),3px) -> max(env(safe-area-inset-left),3px) -> 3px
padding-left:calc(env(safe-area-inset-left) + 3px) -> calc(env(safe-area-inset-left) + 3px) -> 3px
padding-left:var(--a) -> var(--a) -> 0px
padding-left:var(--b) -> var(--b) -> 3px
padding-left:var(--c) -> var(--c) -> 7px
padding-left:var(--d) -> var(--d) -> 0px
padding-left:var(--e) -> var(--e) -> 0px
padding-left:var(--f) -> var(--f) -> 3px
padding-left:var(--g) -> var(--g) -> 5px
padding-left:env(nope,var(--b)) -> env(nope,var(--b)) -> 3px
padding-left:env(nope,env(nope2,6px)) -> env(nope,env(nope2,6px)) -> 6px
padding-left:env(keyboard-inset-height,6px) -> env(keyboard-inset-height,6px) -> 0px
padding-left:env(safe-area-max-inset-bottom,6px) -> env(safe-area-max-inset-bottom,6px) -> 0px
padding-left:ENV(Safe-area-inset-top,6px) -> ENV(Safe-area-inset-top,6px) -> 6px
padding-left:env(safe-area-inset-top 1,6px) -> env(safe-area-inset-top 1,6px) -> 6px
a=0px
b=max(0px,3px)
c=7px
d=
e=0px
f=max(0px,3px)
g=5px
safe-area-inset-top: 0px
safe-area-inset-right: 0px
viewport-segment-width 0 0: none
safe-area-max-inset-top: 0px
keyboard-inset-top: 0px
keyboard-inset-width: 0px
titlebar-area-x: none
preferred-text-scale: 1truetrue)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Percentages in gaps: of the content box, and 0 while its size is not known
void test_gap_percentages() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;width:800px}.f{display:flex}.g{display:grid;grid-template-columns:1fr 1fr}i{display:block;width:20px;height:20px}.w{flex-wrap:wrap;width:100px}.c{flex-direction:column}.p{padding:10px}</style>
<div class=f style="gap:5%"><i></i><i></i></div><div class=f style="column-gap:calc(1% + 2px)"><i></i><i></i></div><div class="f w" style="gap:10%"><i></i><i></i><i></i><i></i></div><div class="f w" style="gap:10%;height:200px;align-content:start"><i></i><i></i><i></i><i></i></div>
<div class="f c" style="gap:10%"><i></i><i></i></div><div class="f c" style="gap:10%;height:200px"><i></i><i></i></div><div class="f c" style="gap:10%;min-height:200px"><i></i><i></i></div>
<div class=g style="gap:5%"><i></i><i></i><i></i></div><div class=g style="gap:5%;height:200px"><i></i><i></i><i></i></div><div class=g style="gap:5%;min-height:200px"><i></i><i></i><i></i></div><div class="g p" style="gap:2% 10%;box-sizing:border-box"><i></i><i></i><i></i></div>
<div style="float:left"><div class=f style="gap:50%"><i></i><i></i></div></div><div style="float:left"><div class=g style="gap:50%"><i></i><i></i><i></i></div></div><div style="float:left"><div class=g style="gap:50%;grid-template-columns:20px 20px"><i></i><i></i><i></i></div></div>
<div style="clear:both;columns:2;column-gap:10%"><i style="height:10px"></i><i style="height:10px"></i></div><div class=g style="grid-template-columns:repeat(auto-fill,20px);column-gap:10%"><i></i><i></i><i></i><i></i><i></i><i></i><i></i></div>
<div class=g style="gap:10%"><div class=g style="grid-column:span 2;grid-template-columns:subgrid"><i></i><i></i></div></div><div class=g style="gap:10%"><div class=g style="grid-column:span 2;grid-template-columns:subgrid;gap:5%"><i></i><i></i></div></div><div class=g style="gap:10px;grid-template-columns:200px 200px;height:100px"><div class=f style="gap:10%"><i></i><i></i></div><div class="f c" style="gap:10%"><i></i><i></i></div></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map(e=>{const r=e.getBoundingClientRect(),s=getComputedStyle(e);return (e.getAttribute('style')||e.className)+' | '+[r.width,r.height].map(x=>Math.round(x*10)/10)+' | '+[...e.children].map(c=>{const q=c.getBoundingClientRect();return Math.round((q.x-r.x)*10)/10+','+Math.round((q.y-r.y)*10)/10}).join(' ')+' | '+s.rowGap+' '+s.columnGap+' '+s.gap}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(gap:5% | 800,20 | 0,0 60,0 | 5% 5% 5%
column-gap:calc(1% + 2px) | 800,20 | 0,0 30,0 | normal calc(1% + 2px) normal calc(1% + 2px)
gap:10% | 100,40 | 0,0 30,0 60,0 0,20 | 10% 10% 10%
gap:10%;height:200px;align-content:start | 100,200 | 0,0 30,0 60,0 0,40 | 10% 10% 10%
gap:10% | 800,40 | 0,0 0,20 | 10% 10% 10%
gap:10%;height:200px | 800,200 | 0,0 0,40 | 10% 10% 10%
gap:10%;min-height:200px | 800,200 | 0,0 0,20 | 10% 10% 10%
gap:5% | 800,40 | 0,0 420,0 0,22 | 5% 5% 5%
gap:5%;height:200px | 800,200 | 0,0 420,0 0,105 | 5% 5% 5%
gap:5%;min-height:200px | 800,200 | 0,0 420,0 0,105 | 5% 5% 5%
gap:2% 10%;box-sizing:border-box | 800,60 | 10,10 439,10 10,30.8 | 2% 10% 2% 10%
float:left | 40,20 | 0,0 | normal normal normal
gap:50% | 40,20 | 0,0 30,0 | 50% 50% 50%
float:left | 40,40 | 0,0 | normal normal normal
gap:50% | 40,40 | 0,0 40,0 0,40 | 50% 50% 50%
float:left | 40,40 | 0,0 | normal normal normal
gap:50%;grid-template-columns:20px 20px | 40,40 | 0,0 40,0 0,40 | 50% 50% 50%
clear:both;columns:2;column-gap:10% | 800,10 | 0,0 440,0 | normal 10% normal 10%
grid-template-columns:repeat(auto-fill,20px);column-gap:10% | 800,20 | 0,0 100,0 200,0 300,0 400,0 500,0 600,0 | normal 10% normal 10%
gap:10% | 800,20 | 0,0 | 10% 10% 10%
grid-column:span 2;grid-template-columns:subgrid | 800,20 | 0,0 440,0 | normal normal normal
gap:10% | 800,20 | 0,0 | 10% 10% 10%
grid-column:span 2;grid-template-columns:subgrid;gap:5% | 800,20 | 0,0 420,0 | 5% 5% 5%
gap:10px;grid-template-columns:200px 200px;height:100px | 800,100 | 0,0 210,0 | 10px 10px 10px
gap:10% | 200,100 | 0,0 40,0 | 10% 10% 10%
gap:10% | 200,100 | 0,0 0,30 | 10% 10% 10%)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Presentation attributes of SVG are author rules without specificity (SVG 2, 6.6)
void test_svg_attributes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;color:#123456;font:16px serif} .f path{fill:#00f} #w *{fill:#0a0} :where(#z){fill:#0f0} @layer l{#ly{fill:#0ff}} #rv{fill:revert} #rl{fill:revert-layer} #un{fill:unset} u{fill:#111}</style>
<svg id=a fill="#FF6200" width=20 height=20 stroke="red" stroke-width="3" color="#abc"><g id=b><path id=c d="M0 0h9v9z"/><path id=d fill="currentColor"/><path id=e fill="none" stroke="none"/></g></svg>
<svg class=f><path id=f fill="red"/></svg><svg id=w><path id=g fill="red" style="stroke:blue"/></svg>
<svg fill=red><path id=z fill="red"/><path id=ly fill="red"/><path id=rv fill="lime"/><path id=rl fill="lime"/><path id=un fill="lime"/><path id=bad fill="nonsense"/><path id=inh fill="inherit"/><path id=sty fill=lime style="fill:#010203"/><path id=var fill="var(--q,#040506)"/></svg>
<svg id=dn display=none></svg><svg id=op opacity=.5></svg><svg id=vi visibility=hidden><g id=vc></g></svg>
<svg><text id=t font-size="20" font-weight="700" font-family="monospace" letter-spacing="2" text-anchor="middle" font-style="italic" text-decoration="underline">x</text><text id=t2 font-size="2em" font-size="5">x</text><g id=m fill-opacity=".3" fill-rule="evenodd" stroke-dasharray="1 2" stroke-linecap="round" stroke-linejoin="bevel" stroke-miterlimit="7" stroke-dashoffset="3" stroke-opacity="40%" clip-rule="evenodd" opacity=".2" pointer-events="none" cursor="pointer" overflow="hidden" stop-color="red" stop-opacity=".5" flood-color="blue" paint-order="stroke" vector-effect="non-scaling-stroke" mask="url(#q)" filter="url(#q)" clip-path="url(#q)" marker-end="url(#q)" shape-rendering="crispEdges" transform="translate(3 4)" dominant-baseline="middle"><path id=mc /></g>
<linearGradient><stop id=st stop-color="#123" offset=1 /></linearGradient><foreignObject><p id=fo fill=red color=red>x<u id=u fill=red>y</u></p></foreignObject><rect id=r /><g id=gw width=30 x=4></g></svg>
<div id=h fill=red color=red display=none opacity=.5>x</div><svg id=s1 width=50 font-size=30><g id=s2 font-size="1.5em"></g><g id=s3 color="red"><path id=s4 fill=currentColor /></g></svg>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const P=['fill','stroke','stroke-width','color','opacity','visibility','font-size','font-weight','font-family','letter-spacing','text-anchor','font-style','text-decoration-line','fill-opacity','fill-rule','stroke-dasharray','stroke-linecap','stroke-linejoin','stroke-miterlimit','stroke-dashoffset','stroke-opacity','clip-rule','pointer-events','stop-color','stop-opacity','flood-color','flood-opacity','paint-order','vector-effect','marker-end','shape-rendering','dominant-baseline'];
const base={};const q=document.createElementNS('http://www.w3.org/2000/svg','svg');const g=q.appendChild(document.createElementNS('http://www.w3.org/2000/svg','path'));document.body.append(q);const cs=getComputedStyle(g);for(const p of P)base[p]=cs.getPropertyValue(p);
const o=['base '+P.map(p=>p+'='+base[p]).join('; ')];q.remove();
for(const e of document.querySelectorAll('[id]')){const c=getComputedStyle(e);o.push(e.id+' '+P.filter(p=>c.getPropertyValue(p)!==base[p]).map(p=>p+'='+c.getPropertyValue(p)).join('; '))}return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(base fill=rgb(0, 0, 0); stroke=none; stroke-width=1px; color=rgb(18, 52, 86); opacity=1; visibility=visible; font-size=16px; font-weight=400; font-family=serif; letter-spacing=normal; text-anchor=start; font-style=normal; text-decoration-line=none; fill-opacity=1; fill-rule=nonzero; stroke-dasharray=none; stroke-linecap=butt; stroke-linejoin=miter; stroke-miterlimit=4; stroke-dashoffset=0px; stroke-opacity=1; clip-rule=nonzero; pointer-events=auto; stop-color=rgb(0, 0, 0); stop-opacity=1; flood-color=rgb(0, 0, 0); flood-opacity=1; paint-order=normal; vector-effect=none; marker-end=none; shape-rendering=auto; dominant-baseline=auto
a fill=rgb(255, 98, 0); stroke=rgb(255, 0, 0); stroke-width=3px; color=rgb(170, 187, 204)
b fill=rgb(255, 98, 0); stroke=rgb(255, 0, 0); stroke-width=3px; color=rgb(170, 187, 204)
c fill=rgb(255, 98, 0); stroke=rgb(255, 0, 0); stroke-width=3px; color=rgb(170, 187, 204)
d fill=rgb(170, 187, 204); stroke=rgb(255, 0, 0); stroke-width=3px; color=rgb(170, 187, 204)
e fill=none; stroke-width=3px; color=rgb(170, 187, 204)
f fill=rgb(0, 0, 255)
w 
g fill=rgb(0, 170, 0); stroke=rgb(0, 0, 255)
z fill=rgb(0, 255, 0)
ly fill=rgb(0, 255, 255)
rv fill=rgb(255, 0, 0)
rl fill=rgb(0, 255, 0)
un fill=rgb(255, 0, 0)
bad fill=rgb(255, 0, 0)
inh fill=rgb(255, 0, 0)
sty fill=rgb(1, 2, 3)
var fill=rgb(4, 5, 6)
dn 
op opacity=0.5
vi visibility=hidden
vc visibility=hidden
t font-size=20px; font-weight=700; font-family=monospace; letter-spacing=2px; text-anchor=middle; font-style=italic; text-decoration-line=underline
t2 font-size=32px
m opacity=0.2; fill-opacity=0.3; fill-rule=evenodd; stroke-dasharray=1px, 2px; stroke-linecap=round; stroke-linejoin=bevel; stroke-miterlimit=7; stroke-dashoffset=3px; stroke-opacity=0.4; clip-rule=evenodd; pointer-events=none; stop-color=rgb(255, 0, 0); stop-opacity=0.5; flood-color=rgb(0, 0, 255); paint-order=stroke; vector-effect=non-scaling-stroke; marker-end=url("#q"); shape-rendering=crispedges; dominant-baseline=middle
mc fill-opacity=0.3; fill-rule=evenodd; stroke-dasharray=1px, 2px; stroke-linecap=round; stroke-linejoin=bevel; stroke-miterlimit=7; stroke-dashoffset=3px; stroke-opacity=0.4; clip-rule=evenodd; pointer-events=none; paint-order=stroke; marker-end=url("#q"); shape-rendering=crispedges; dominant-baseline=middle
st stop-color=rgb(17, 34, 51)
fo 
u fill=rgb(17, 17, 17); text-decoration-line=underline
r 
gw 
h 
s1 font-size=30px
s2 font-size=45px
s3 color=rgb(255, 0, 0); font-size=30px
s4 fill=rgb(255, 0, 0); color=rgb(255, 0, 0); font-size=30px)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Valid values and computed text of the properties of SVG
void test_svg_values() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{color:#123456}</style>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[];const e=document.createElementNS('http://www.w3.org/2000/svg','path');document.body.append(e);const t=(p,...v)=>{for(const x of v){e.setAttribute('style','');e.style.setProperty(p,x);o.push(p+': '+x+' -> '+getComputedStyle(e).getPropertyValue(p)+' '+CSS.supports(p,x))}};
t('paint-order','fill','stroke','markers','fill stroke','fill markers','stroke fill','stroke markers','markers fill','markers stroke','fill stroke markers','fill markers stroke','stroke fill markers','stroke markers fill','markers fill stroke','markers stroke fill','fill fill','normal','normal fill');
t('stroke','red','RED','none','currentColor','url(#a)','url(#a) red','url("#a") none','url( #a )','context-fill','transparent','foo','rgb(1 2 3 / .5)');
t('stroke-width','3','3px','2em','10%','-1','calc(1px + 2px)','.5','1foo','0');t('stroke-dasharray','1','1 2','1,2','1, 2 3','none','5%','-1','1,,2','1,','0','1em 2');t('stroke-dashoffset','-3','3','5%','2em');
t('stroke-miterlimit','0','1','2.5','-1','4px');t('stroke-opacity','.5','50%','2','-1','1px');t('fill-rule','evenodd','EvenOdd','x');t('color-interpolation','linearRGB','auto','sRGB');t('color-interpolation-filters','sRGB','auto');
t('text-rendering','optimizeLegibility','geometricPrecision','auto');t('image-rendering','-webkit-optimize-contrast','crisp-edges','pixelated','smooth');t('shape-rendering','crispEdges');t('vector-effect','non-scaling-stroke','fixed-position');
t('alignment-baseline','middle','central','baseline','text-top','hanging','bottom','center');t('dominant-baseline','middle','central','text-top','hanging','ideographic','use-script','baseline');t('marker-start','url(#a)','none','x');t('marker','url(#a)','none');t('stop-color','currentColor','red','none');t('flood-color','currentColor');t('lighting-color','initial','red');
t('clip-rule','evenodd');t('text-anchor','middle','center');t('mask-type','alpha','luminance');t('baseline-shift','sub','super','3px','baseline');t('fill','red','url(#a)','url(#a) red','none','currentcolor','foo');
return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(paint-order: fill -> fill true
paint-order: stroke -> stroke true
paint-order: markers -> markers true
paint-order: fill stroke -> fill true
paint-order: fill markers -> fill markers true
paint-order: stroke fill -> stroke true
paint-order: stroke markers -> stroke markers true
paint-order: markers fill -> markers true
paint-order: markers stroke -> markers stroke true
paint-order: fill stroke markers -> fill true
paint-order: fill markers stroke -> fill markers true
paint-order: stroke fill markers -> stroke true
paint-order: stroke markers fill -> stroke markers true
paint-order: markers fill stroke -> markers true
paint-order: markers stroke fill -> markers stroke true
paint-order: fill fill -> normal false
paint-order: normal -> normal true
paint-order: normal fill -> normal false
stroke: red -> rgb(255, 0, 0) true
stroke: RED -> rgb(255, 0, 0) true
stroke: none -> none true
stroke: currentColor -> rgb(18, 52, 86) true
stroke: url(#a) -> url("#a") true
stroke: url(#a) red -> url("#a") rgb(255, 0, 0) true
stroke: url("#a") none -> url("#a") none true
stroke: url( #a ) -> url("#a") true
stroke: context-fill -> context-fill true
stroke: transparent -> rgba(0, 0, 0, 0) true
stroke: foo -> none false
stroke: rgb(1 2 3 / .5) -> rgba(1, 2, 3, 0.5) true
stroke-width: 3 -> 3px true
stroke-width: 3px -> 3px true
stroke-width: 2em -> 32px true
stroke-width: 10% -> 10% true
stroke-width: -1 -> 1px false
stroke-width: calc(1px + 2px) -> 3px true
stroke-width: .5 -> 0.5px true
stroke-width: 1foo -> 1px false
stroke-width: 0 -> 0px true
stroke-dasharray: 1 -> 1px true
stroke-dasharray: 1 2 -> 1px, 2px true
stroke-dasharray: 1,2 -> 1px, 2px true
stroke-dasharray: 1, 2 3 -> 1px, 2px, 3px true
stroke-dasharray: none -> none true
stroke-dasharray: 5% -> 5% true
stroke-dasharray: -1 -> none false
stroke-dasharray: 1,,2 -> none false
stroke-dasharray: 1, -> none false
stroke-dasharray: 0 -> 0px true
stroke-dasharray: 1em 2 -> 16px, 2px true
stroke-dashoffset: -3 -> -3px true
stroke-dashoffset: 3 -> 3px true
stroke-dashoffset: 5% -> 5% true
stroke-dashoffset: 2em -> 32px true
stroke-miterlimit: 0 -> 0 true
stroke-miterlimit: 1 -> 1 true
stroke-miterlimit: 2.5 -> 2.5 true
stroke-miterlimit: -1 -> 4 false
stroke-miterlimit: 4px -> 4 false
stroke-opacity: .5 -> 0.5 true
stroke-opacity: 50% -> 0.5 true
stroke-opacity: 2 -> 1 true
stroke-opacity: -1 -> 0 true
stroke-opacity: 1px -> 1 false
fill-rule: evenodd -> evenodd true
fill-rule: EvenOdd -> evenodd true
fill-rule: x -> nonzero false
color-interpolation: linearRGB -> linearrgb true
color-interpolation: auto -> auto true
color-interpolation: sRGB -> srgb true
color-interpolation-filters: sRGB -> srgb true
color-interpolation-filters: auto -> auto true
text-rendering: optimizeLegibility -> optimizelegibility true
text-rendering: geometricPrecision -> geometricprecision true
text-rendering: auto -> auto true
image-rendering: -webkit-optimize-contrast -> -webkit-optimize-contrast true
image-rendering: crisp-edges -> auto false
image-rendering: pixelated -> pixelated true
image-rendering: smooth -> auto false
shape-rendering: crispEdges -> crispedges true
vector-effect: non-scaling-stroke -> non-scaling-stroke true
vector-effect: fixed-position -> none false
alignment-baseline: middle -> middle true
alignment-baseline: central -> central true
alignment-baseline: baseline -> baseline true
alignment-baseline: text-top -> auto false
alignment-baseline: hanging -> hanging true
alignment-baseline: bottom -> auto false
alignment-baseline: center -> auto false
dominant-baseline: middle -> middle true
dominant-baseline: central -> central true
dominant-baseline: text-top -> auto false
dominant-baseline: hanging -> hanging true
dominant-baseline: ideographic -> ideographic true
dominant-baseline: use-script -> use-script true
dominant-baseline: baseline -> auto false
marker-start: url(#a) -> url("#a") true
marker-start: none -> none true
marker-start: x -> none false
marker: url(#a) -> url("#a") true
marker: none -> none true
stop-color: currentColor -> rgb(18, 52, 86) true
stop-color: red -> rgb(255, 0, 0) true
stop-color: none -> rgb(0, 0, 0) false
flood-color: currentColor -> rgb(18, 52, 86) true
lighting-color: initial -> rgb(255, 255, 255) true
lighting-color: red -> rgb(255, 0, 0) true
clip-rule: evenodd -> evenodd true
text-anchor: middle -> middle true
text-anchor: center -> start false
mask-type: alpha -> alpha true
mask-type: luminance -> luminance true
baseline-shift: sub -> sub true
baseline-shift: super -> super true
baseline-shift: 3px -> 3px true
baseline-shift: baseline -> 0px true
fill: red -> rgb(255, 0, 0) true
fill: url(#a) -> url("#a") true
fill: url(#a) red -> url("#a") rgb(255, 0, 0) true
fill: none -> none true
fill: currentcolor -> rgb(18, 52, 86) true
fill: foo -> rgb(0, 0, 0) false)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Elements of HTML hand the values of SVG on, also those from var()
void test_svg_from_html() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;color:rgb(1,2,3)}
.x{--c:rgb(0,0,255);--bg:transparent;--st:var(--c);color:var(--st);background-color:var(--bg);border-color:var(--bg);border-style:solid;border-width:2px;stroke:var(--st);stroke-width:1px}
.y{color:rgb(0,0,255);border:2px solid;border-color:transparent;stroke:red;stroke-width:3px}
#w{display:flex;width:1280px}#f{flex-basis:calc(50% - 4px);max-width:100%}</style>
<button class=x id=a><svg id=as width=20 height=20><line id=al x1=0 y1=10 x2=20 y2=10 /></svg></button>
<button class=y id=b><svg id=bs width=20 height=20><line id=bl x1=0 y1=10 x2=20 y2=10 /></svg></button>
<div class=x id=c style="--bg:red;border-color:var(--bg) var(--c)"></div><div id=w><div id=f>x</div></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[];for(const i of ['a','as','al','b','bs','bl','c','f'])for(const p of ['color','border-top-color','border-right-color','border-top-width','stroke','stroke-width','background-color','flex-basis','max-width'])o.push(i+' '+p+': '+getComputedStyle(document.getElementById(i)).getPropertyValue(p));return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(a color: rgb(0, 0, 255)
a border-top-color: rgba(0, 0, 0, 0)
a border-right-color: rgba(0, 0, 0, 0)
a border-top-width: 2px
a stroke: rgb(0, 0, 255)
a stroke-width: 1px
a background-color: rgba(0, 0, 0, 0)
a flex-basis: auto
a max-width: none
as color: rgb(0, 0, 255)
as border-top-color: rgb(0, 0, 255)
as border-right-color: rgb(0, 0, 255)
as border-top-width: 0px
as stroke: rgb(0, 0, 255)
as stroke-width: 1px
as background-color: rgba(0, 0, 0, 0)
as flex-basis: auto
as max-width: none
al color: rgb(0, 0, 255)
al border-top-color: rgb(0, 0, 255)
al border-right-color: rgb(0, 0, 255)
al border-top-width: 0px
al stroke: rgb(0, 0, 255)
al stroke-width: 1px
al background-color: rgba(0, 0, 0, 0)
al flex-basis: auto
al max-width: none
b color: rgb(0, 0, 255)
b border-top-color: rgba(0, 0, 0, 0)
b border-right-color: rgba(0, 0, 0, 0)
b border-top-width: 2px
b stroke: rgb(255, 0, 0)
b stroke-width: 3px
b background-color: rgb(239, 239, 239)
b flex-basis: auto
b max-width: none
bs color: rgb(0, 0, 255)
bs border-top-color: rgb(0, 0, 255)
bs border-right-color: rgb(0, 0, 255)
bs border-top-width: 0px
bs stroke: rgb(255, 0, 0)
bs stroke-width: 3px
bs background-color: rgba(0, 0, 0, 0)
bs flex-basis: auto
bs max-width: none
bl color: rgb(0, 0, 255)
bl border-top-color: rgb(0, 0, 255)
bl border-right-color: rgb(0, 0, 255)
bl border-top-width: 0px
bl stroke: rgb(255, 0, 0)
bl stroke-width: 3px
bl background-color: rgba(0, 0, 0, 0)
bl flex-basis: auto
bl max-width: none
c color: rgb(0, 0, 255)
c border-top-color: rgb(255, 0, 0)
c border-right-color: rgb(0, 0, 255)
c border-top-width: 2px
c stroke: rgb(0, 0, 255)
c stroke-width: 1px
c background-color: rgb(255, 0, 0)
c flex-basis: auto
c max-width: none
f color: rgb(1, 2, 3)
f border-top-color: rgb(1, 2, 3)
f border-right-color: rgb(1, 2, 3)
f border-top-width: 0px
f stroke: none
f stroke-width: 1px
f background-color: rgba(0, 0, 0, 0)
f flex-basis: calc(50% - 4px)
f max-width: 100%)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Transparent lines are not lines without a color
void test_transparent_lines() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{color:rgb(1,2,3)}div,button{--bg:transparent;--r:red;--z:rgba(0,0,0,0);border:2px solid}
#a{border-color:var(--bg)}#b{border-top-color:var(--bg)}#c{border-color:var(--z)}#d{border-color:var(--bg) var(--r)}#e{border:2px solid var(--bg)}#f{outline:2px solid var(--bg)}#g{border-color:transparent}#h{border-color:var(--r)}#i{border-color:var(--bg);color:red}#j{border-color:var(--none,transparent)}#k{border-color:var(--none)}#l{border-color:rgba(0,0,0,0)}#m{border-color:#0000}</style>
<div id=a></div><div id=b></div><div id=c></div><div id=d></div><div id=e></div><div id=f></div><div id=g></div><div id=h></div><div id=i></div><div id=j></div><div id=k></div><button id=l></button><div id=m></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('[id]')].map(e=>{const s=getComputedStyle(e);return e.id+' '+s.borderTopColor+' '+s.borderRightColor+' '+s.outlineColor}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(a rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(1, 2, 3)
b rgba(0, 0, 0, 0) rgb(1, 2, 3) rgb(1, 2, 3)
c rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(1, 2, 3)
d rgba(0, 0, 0, 0) rgb(255, 0, 0) rgb(1, 2, 3)
e rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(1, 2, 3)
f rgb(1, 2, 3) rgb(1, 2, 3) rgba(0, 0, 0, 0)
g rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(1, 2, 3)
h rgb(255, 0, 0) rgb(255, 0, 0) rgb(1, 2, 3)
i rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(255, 0, 0)
j rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(1, 2, 3)
k rgb(1, 2, 3) rgb(1, 2, 3) rgb(1, 2, 3)
l rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(0, 0, 0)
m rgba(0, 0, 0, 0) rgba(0, 0, 0, 0) rgb(1, 2, 3))_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Dialogs and popovers in the top layer, with their backdrop and what a click finds
void test_top_layer() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>::-webkit-scrollbar{display:none} body{margin:0;height:3000px} .abs{position:absolute} .st{position:static} .rel{position:relative} #t{transform:translate(50px,60px);opacity:.5;overflow:hidden;width:200px;height:100px;margin:100px 0 0 70px;padding:9px}
#d2::backdrop{background:#0f08;opacity:.5} #d3::backdrop{display:none} .ia{inset:auto;margin:0} #p1::backdrop{background:#00f4;inset:10px 20px} dialog,[popover]{width:50px;height:20px}</style>
<div id=t>x<dialog id=d1 class=abs>1</dialog><dialog id=d2>2</dialog><dialog id=d3 class=st>3</dialog><dialog id=d4 class=ia>4</dialog><dialog id=d5 class="ia abs">5</dialog><div id=p1 popover=manual>p</div><div id=p2 popover=manual class=ia>p</div><div id=p3 popover=manual class="abs ia">p</div><span id=p4 popover=manual class="rel">p</span><div id=p5 popover=manual style="position:absolute;top:400px;left:300px;margin:0">p</div><dialog id=n1 open>n</dialog></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[];const f=(e,ps)=>{scrollTo(0,40);const c=getComputedStyle(e,ps),r=ps?0:e.getBoundingClientRect();o.push(e.id+(ps||'')+' '+['display','position','top','right','bottom','left','z-index','background-color','opacity','width','height','overflow','max-width'].filter(p=>!ps||p[0]!='w'&&p!='height').map(p=>c.getPropertyValue(p)).join('|')+(r?' '+[r.x,r.y,r.width,r.height].join():'')+' style='+e.getAttribute('style'))};
scrollTo(0,40);for(const e of document.querySelectorAll('dialog:not([open]),[popover]')){f(e);e.showModal?e.showModal():e.showPopover();f(e);f(e,'::backdrop');o.push('hit '+[[640,372],[5,5],[130,170]].map(p=>{const h=document.elementFromPoint(...p);return h&&(h.id||h.tagName)}).join());if(e.id[1]<'5'&&e.id[0]=='d'){e.close()}else if(e.id[0]=='p'&&e.id!='p1')e.hidePopover()}f(n1);return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(d1 none|absolute|auto|0px|auto|0px|auto|rgb(255, 255, 255)|1|50px|20px|visible|none 0,0,0,0 style=null
d1 block|absolute|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|calc(100% - 38px) 596,303,88,58 style=null
d1::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0.1)|1|visible|none style=null
hit d1,d1,d1
d2 none|absolute|auto|0px|auto|0px|auto|rgb(255, 255, 255)|1|50px|20px|visible|none 0,0,0,0 style=null
d2 block|fixed|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|calc(100% - 38px) 596,343,88,58 style=null
d2::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 255, 0, 0.533)|0.5|visible|none style=null
hit d2,d2,d2
d3 none|static|auto|0px|auto|0px|auto|rgb(255, 255, 255)|1|50px|20px|visible|none 0,0,0,0 style=null
d3 block|absolute|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|calc(100% - 38px) 596,303,88,58 style=null
d3::backdrop none|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0.1)|1|visible|none style=null
hit HTML,HTML,HTML
d4 none|absolute|auto|auto|auto|auto|auto|rgb(255, 255, 255)|1|50px|20px|visible|none 0,0,0,0 style=null
d4 block|fixed|0px|1192px|686px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|calc(100% - 38px) 0,0,88,58 style=null
d4::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0.1)|1|visible|none style=null
hit d4,d4,d4
d5 none|absolute|auto|auto|auto|auto|auto|rgb(255, 255, 255)|1|50px|20px|visible|none 0,0,0,0 style=null
d5 block|absolute|0px|1192px|686px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|calc(100% - 38px) 0,-40,88,58 style=null
d5::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0.1)|1|visible|none style=null
hit d5,d5,d5
p1 none|fixed|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,0,0,0 style=null
p1 block|fixed|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 608,355,64,34 style=null
p1::backdrop block|fixed|10px|20px|10px|20px|auto|rgba(0, 0, 255, 0.267)|1|visible|none style=null
hit d5,d5,d5
p2 none|fixed|auto|auto|auto|auto|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,0,0,0 style=null
p2 block|fixed|0px|1216px|710px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,0,64,34 style=null
p2::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0)|1|visible|none style=null
hit d5,d5,d5
p3 none|absolute|auto|auto|auto|auto|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,0,0,0 style=null
p3 block|absolute|0px|1216px|710px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,-40,64,34 style=null
p3::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0)|1|visible|none style=null
hit d5,d5,d5
p4 none|relative|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,0,0,0 style=null
p4 block|absolute|0px|0px|0px|0px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 608,315,64,34 style=null
p4::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0)|1|visible|none style=null
hit d5,d5,d5
p5 none|absolute|400px|0px|0px|300px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 0,0,0,0 style=position:absolute;top:400px;left:300px;margin:0
p5 block|absolute|400px|0px|0px|300px|auto|rgb(255, 255, 255)|1|50px|20px|auto|none 300,360,64,34 style=position:absolute;top:400px;left:300px;margin:0
p5::backdrop block|fixed|0px|0px|0px|0px|auto|rgba(0, 0, 0, 0)|1|visible|none style=position:absolute;top:400px;left:300px;margin:0
hit d5,d5,d5
n1 block|absolute|28px|0px|32px|0px|auto|rgb(255, 255, 255)|1|50px|20px|visible|none 185,148,88,58 style=null)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// What is drawn by attributes, by values from HTML elements, and behind a modal dialog
void test_svg_attribute_painting() {
    Browser b(200, 100, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;background:#fff} svg{position:absolute;top:0} #b{stroke:#00f;stroke-width:6px;fill:none} #c{stroke:currentcolor;color:#080;stroke-width:6} #c svg{color:#f0f}</style>
<svg style="left:0" width=20 height=20 opacity=.5><rect width=20 height=20 /></svg>
<div id=b><svg style="left:30px" width=20 height=20><rect x=3 y=3 width=14 height=14 /></svg></div>
<div id=c><svg style="left:60px" width=20 height=20><rect x=3 y=3 width=14 height=14 /></svg></div>
<svg style="left:90px" width=20 height=20 visibility=hidden><rect width=20 height=20 /></svg><svg style="left:120px" width=20 height=20 display=none><rect width=20 height=20 /></svg>
<svg style="left:150px" width=20 height=20 fill=red><g fill="#0f0"><rect width=20 height=20 /></g></svg><dialog style="margin:60px 0 0 20px;padding:0;border:0;width:30px;height:20px;background:#0f0"></dialog>)_", Url::parse("https://css.test/"));
    b.update();
    b.render_software();
    const auto at = [&](int x, int y) { const uint8_t* p = b.software_renderer().pixels() + (y * 200 + x) * 4; return p[0] << 16 | p[1] << 8 | p[2]; };
    const auto near = [&](int x, int y, int v) { const int d = (at(x, y) & 255) - v; return d >= -1 && d <= 1; };
    CHECK(near(10, 10, 127) && at(33, 10) == 0x0000ff && at(40, 10) == 0xffffff && at(63, 10) == 0xff00ff && at(70, 10) == 0);
    CHECK(at(100, 10) == 0xffffff && at(130, 10) == 0xffffff && at(160, 10) == 0x00ff00 && at(30, 70) == 0xffffff);
    std::string got, e;
    b.js_engine().eval("document.querySelector('dialog').showModal()", &got, &e);
    b.update();
    b.render_software();
    CHECK(near(100, 50, 230) && near(190, 95, 230) && at(30, 70) == 0x00ff00);
    b.js_engine().eval("document.querySelector('dialog').close()", &got, &e);
    b.update();
    b.render_software();
    CHECK(at(100, 50) == 0xffffff && at(30, 70) == 0xffffff);
}

// All math functions in lengths and integers, and the computed text of lengths
void test_length_functions() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>html{font-size:20px}body{margin:0;font:16px/24px serif}#p{width:400px;height:300px;position:relative}</style><div id=p><div id=e></div></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[];const t=(p,...vs)=>{for(const v of vs){e.setAttribute('style','');e.style.setProperty(p,v);const c=getComputedStyle(e).getPropertyValue(p);o.push(p+': '+v+' -> '+(parseFloat(c)+'px'==c?Math.round(parseFloat(c)*10)/10:c)+' '+CSS.supports(p,v))}};
t('width','1ic','1lh','1ric','calc((100% - 20px) / 3)','round(12px, 5px)','round(up, 12px, 5px)','round(down, 12px, 5px)','round(to-zero, -12px, 5px)','round(nearest, 50%, 7px)','round(up, 50%, 7px)','round(5px)','mod(18px, 5px)','mod(50%, 30px)','rem(-18px, 5px)','abs(-5px)','abs(50% - 300px)','calc(sign(-5px) * -7px)','calc(sign(50% - 300px) * -7px)','calc(sin(90deg) * 10px)','calc(cos(0) * 10px)','calc(tan(45deg) * 10px)','calc(asin(1) / 1deg * 1px)','calc(atan2(1px,1px) / 1deg * 1px)','calc(pow(2,3) * 1px)','calc(sqrt(16) * 1px)','hypot(3px,4px)','hypot(50%,150px)','calc(log(8,2) * 1px)','calc(exp(0) * 1px)','calc(pi * 10px)','calc(-infinity * 1px)','calc(NaN * 1px)','calc( 1px+2px )','calc(1px +2px)','calc(1px + 2)','calc(2 * 3)','calc(1px * 2px)','calc(4px / 2px * 3px)','calc(2px * 3px / 2px)','calc(1 / 2px)','calc(50% + min(10px,1em))','min(50%, 10em, 300px)','tan(45deg)','calc(1foo)','calc()','min()','calc(1px,2px)','calc(2 * (50% + 1px) - 3px)','calc(-1 * max(1px, 2em))');
t('max-width','100%','calc(50% - 4px)','calc(4px + 50%)','min(100%,70px)','max(1em,min(50%,9px))','calc(2 * min(1%,3px))','none','fit-content','2em','round(up,50%,7px)','calc(1% + min(2%,3px))');
t('min-height','50%','calc(1px + 1%)','min-content');t('flex-basis','calc(50% - 4px)','content','auto','10%','2em');t('text-indent','calc(1% + 2px)','10%');
t('z-index','calc(1 + 2)','calc(2.6)','calc(5 / 2)','round(2.5,1)','2.5','calc(1px)');t('order','calc(1 + 1)','max(1,3)');t('font-weight','calc(300 + 50)','calc(2000)');
t('line-height','2lh','calc(1lh + 1px)');e.setAttribute('style','height:2lh;line-height:10px');o.push(getComputedStyle(e).height);e.setAttribute('style','line-height:2;font-size:30px;height:1lh');o.push(getComputedStyle(e).height);
e.setAttribute('style','font:20px/3 serif;height:1lh;--x:7px');o.push(getComputedStyle(e).height);e.setAttribute('style','--x:7px;height:1lh;line-height:var(--x)');o.push(getComputedStyle(e).height);
e.setAttribute('style','outline:2px solid transparent');o.push(getComputedStyle(e).outlineColor);e.setAttribute('style','display:none;margin:5% calc(1px + 2%);padding:calc(1% + 1px);top:calc(1% - 1px);width:calc(50% - 1px)');const c=getComputedStyle(e);o.push([c.marginTop,c.marginLeft,c.paddingTop,c.top,c.width,c.minWidth].join());
return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(width: 1ic -> 16 true
width: 1lh -> 24 true
width: 1ric -> 20 true
width: calc((100% - 20px) / 3) -> 126.7 true
width: round(12px, 5px) -> 10 true
width: round(up, 12px, 5px) -> 15 true
width: round(down, 12px, 5px) -> 10 true
width: round(to-zero, -12px, 5px) -> 0 true
width: round(nearest, 50%, 7px) -> 203 true
width: round(up, 50%, 7px) -> 203 true
width: round(5px) -> 400 false
width: mod(18px, 5px) -> 3 true
width: mod(50%, 30px) -> 20 true
width: rem(-18px, 5px) -> 0 true
width: abs(-5px) -> 5 true
width: abs(50% - 300px) -> 100 true
width: calc(sign(-5px) * -7px) -> 7 true
width: calc(sign(50% - 300px) * -7px) -> 7 true
width: calc(sin(90deg) * 10px) -> 10 true
width: calc(cos(0) * 10px) -> 10 true
width: calc(tan(45deg) * 10px) -> 10 true
width: calc(asin(1) / 1deg * 1px) -> 90 true
width: calc(atan2(1px,1px) / 1deg * 1px) -> 45 true
width: calc(pow(2,3) * 1px) -> 8 true
width: calc(sqrt(16) * 1px) -> 4 true
width: hypot(3px,4px) -> 5 true
width: hypot(50%,150px) -> 250 true
width: calc(log(8,2) * 1px) -> 3 true
width: calc(exp(0) * 1px) -> 1 true
width: calc(pi * 10px) -> 31.4 true
width: calc(-infinity * 1px) -> 0 true
width: calc(NaN * 1px) -> 0 true
width: calc( 1px+2px ) -> 400 false
width: calc(1px +2px) -> 400 false
width: calc(1px + 2) -> 400 false
width: calc(2 * 3) -> 400 false
width: calc(1px * 2px) -> 400 false
width: calc(4px / 2px * 3px) -> 6 true
width: calc(2px * 3px / 2px) -> 3 true
width: calc(1 / 2px) -> 400 false
width: calc(50% + min(10px,1em)) -> 210 true
width: min(50%, 10em, 300px) -> 160 true
width: tan(45deg) -> 400 false
width: calc(1foo) -> 400 false
width: calc() -> 400 false
width: min() -> 400 false
width: calc(1px,2px) -> 400 false
width: calc(2 * (50% + 1px) - 3px) -> 399 true
width: calc(-1 * max(1px, 2em)) -> 0 true
max-width: 100% -> 100% true
max-width: calc(50% - 4px) -> calc(50% - 4px) true
max-width: calc(4px + 50%) -> calc(50% + 4px) true
max-width: min(100%,70px) -> min(100%, 70px) true
max-width: max(1em,min(50%,9px)) -> max(16px, min(50%, 9px)) true
max-width: calc(2 * min(1%,3px)) -> calc(2 * min(1%, 3px)) true
max-width: none -> none true
max-width: fit-content -> fit-content true
max-width: 2em -> 32 true
max-width: round(up,50%,7px) -> round(up, 50%, 7px) true
max-width: calc(1% + min(2%,3px)) -> calc(1% + min(2%, 3px)) true
min-height: 50% -> 50% true
min-height: calc(1px + 1%) -> calc(1% + 1px) true
min-height: min-content -> min-content true
flex-basis: calc(50% - 4px) -> calc(50% - 4px) true
flex-basis: content -> content true
flex-basis: auto -> auto true
flex-basis: 10% -> 10% true
flex-basis: 2em -> 32 true
text-indent: calc(1% + 2px) -> calc(1% + 2px) true
text-indent: 10% -> 10% true
z-index: calc(1 + 2) -> 3 true
z-index: calc(2.6) -> 3 true
z-index: calc(5 / 2) -> 3 true
z-index: round(2.5,1) -> 3 true
z-index: 2.5 -> auto false
z-index: calc(1px) -> auto false
order: calc(1 + 1) -> 2 true
order: max(1,3) -> 3 true
font-weight: calc(300 + 50) -> 350 true
font-weight: calc(2000) -> 1000 true
line-height: 2lh -> 48 true
line-height: calc(1lh + 1px) -> 25 true
20px
60px
60px
7px
rgba(0, 0, 0, 0)
5%,calc(2% + 1px),calc(1% + 1px),calc(1% - 1px),calc(50% - 1px),0px)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The text of fields has the font, spacing, case, alignment and indent of its style, a textarea breaks its lines
void test_field_text() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}input,textarea{display:block;box-sizing:content-box;margin:0;border:0;padding:0;width:200px;height:20px;font:16px/20px Arial}</style>
        <input id=plain value="Find it"><input id=font value="Find it" style="font-weight:700;font-style:italic;letter-spacing:3px;text-transform:uppercase">
        <input id=center value="Find it" style="text-align:center"><input id=right value="Find it" style="text-align:right"><input id=indent value="Find it" style="text-indent:36px">
        <style>#hint::placeholder{font-style:italic;font-size:12px;text-transform:uppercase}</style><input id=hint placeholder="Find it"><input id=secret type=password value="a&#x0308;b">
        <input id=go type=submit value="Find it" style="width:auto;text-indent:36px;text-transform:uppercase"><input id=long value="The quick brown fox jumps over the lazy dog">
        <textarea id=area style="height:100px">The quick brown fox jumps over the lazy dog

end</textarea><textarea id=off wrap=off style="height:40px">The quick brown fox jumps over the lazy dog</textarea><textarea id=tail style="height:60px;text-align:right">averyveryveryverylongwordwithoutspaces</textarea><textarea id=hang style="width:160px;height:60px;text-align:right">The quick brown fox averyveryverylongwordhere a</textarea>)_", Url::parse("https://fields.test/"));
    b.update();
    auto box = [&](const char* id) { return b.layout_root()->find_box(b.document()->get_element_by_id(id)); };
    auto run = [&](const char* id) { const LayoutBox* f = box(id); return f->inline_runs.empty() ? InlineRun{} : f->inline_runs[0]; };
    auto near = [](float a, float c) { return std::fabs(a - c) < 1.0f; };
    const float w = run("plain").rect.w;
    CHECK(run("plain").text == "Find it" && near(run("plain").rect.x, 0.0f) && w > 30.0f);
    CHECK(run("font").text == "FIND IT" && run("font").font_weight == 700 && run("font").font_italic && run("font").letter_spacing == 3.0f);
    CHECK(near(run("center").rect.x, 100.0f - w * 0.5f) && near(run("right").rect.x, 200.0f - w) && near(run("indent").rect.x, 36.0f));
    CHECK(run("hint").text == "FIND IT" && run("hint").font_italic && run("hint").font_size == 12.0f);
    CHECK(run("secret").text == "\xE2\x80\xA2\xE2\x80\xA2");
    CHECK(run("go").text == "FIND IT" && near(run("go").rect.x, 36.0f) && near(box("go")->border_box.w, 36.0f + run("go").rect.w));
    CHECK(box("long")->inline_runs.size() == 1);
    std::vector<float> lines;
    for (const InlineRun& r : box("area")->inline_runs) {
        CHECK(r.rect.x + r.rect.w <= 201.0f);
        if (lines.empty() || lines.back() != r.rect.y) lines.push_back(r.rect.y);
    }
    CHECK(lines.size() == 3 && near(lines[1] - lines[0], 20.0f) && near(lines[2] - lines[1], 40.0f));
    CHECK(box("off")->inline_runs.size() == 1 && box("tail")->inline_runs.size() == 2);
    CHECK(near(box("hang")->scroll_w, 160.0f)); // spaces at the end of a line do not scroll
    CHECK(near(box("tail")->inline_runs.back().rect.x + box("tail")->inline_runs.back().rect.w, 200.0f));

    // The caret goes where the click was, and is drawn there
    struct { const char* id; float x, y; size_t at; float caret; } const clicks[] = {
        {"plain", 1, 5, 0, 0}, {"plain", 190, 5, 7, w}, {"center", 5, 5, 0, 100.0f - w * 0.5f}, {"right", 199, 5, 7, 200}, {"indent", 10, 5, 0, 36},
        {"hint", 90, 5, 0, 0}, {"secret", 190, 5, 4, -1}, {"area", 1, 5, 0, 0}, {"area", 1, 45, 44, 0}, {"area", 1, 65, 45, 0}, {"area", 190, 65, 48, -1}, {"area", 190, 95, 48, -1}};
    for (const auto& c : clicks) {
        const Rect r = box(c.id)->border_box;
        b.click_at(static_cast<int>(r.x + c.x), static_cast<int>(r.y + c.y));
        b.update();
        const size_t at = b.document()->get_element_by_id(c.id)->caret;
        const LayoutBox* f = box(c.id);
        const Rect caret = f->marks ? f->marks->caret : Rect{};
        const bool ok = at == c.at && caret.w > 0.0f && (c.caret < 0.0f || near(caret.x, std::min(c.caret, 198.5f)) || near(caret.x, c.caret));
        if (!ok) std::fprintf(stderr, "  %s %g,%g: %zu %g, not %zu %g\n", c.id, c.x, c.y, at, caret.x, c.at, c.caret);
        CHECK(ok);
        if (std::string_view(c.id) == "area") CHECK(near(caret.y - r.y, c.y < 20 ? 1.0f : c.y < 60 ? 41.0f : 61.0f));
    }
}

// Text in a slot has the style of the slot
void test_slotted_text() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial;color:#333}section{width:max-content}</style><section id=h1>slotted text</section><section id=h2>slotted <i>text</i> here</section><section id=h3>slotted text</section><section id=h4 style="font-size:10px">slotted text</section><section id=h5>slotted text</section><section id=h6>slotted text</section><script>
const S={h1:'<style>b{font-size:30px;line-height:40px;color:#0a0}</style><b><slot></slot></b>',h2:'<style>b{letter-spacing:4px;text-transform:uppercase}</style><b><slot></slot></b>',h3:'<style>slot{font-size:24px}</style><slot></slot>',h4:'<div style="display:flex;font-size:20px"><slot></slot></div>',h5:'<button style="font-size:30px;border:0;padding:0"><slot></slot></button>',h6:'<style>p{margin:0;font-weight:700;white-space:pre;letter-spacing:2px;width:min-content}</style><p><slot name=x></slot><slot></slot></p>'};
for (const k in S) document.getElementById(k).attachShadow({mode:'open'}).innerHTML=S[k];</script>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_(['h1','h2','h3','h4','h5','h6'].map(i=>{const h=document.getElementById(i),r=h.getBoundingClientRect(),g=document.createRange();g.selectNodeContents(h);const t=g.getBoundingClientRect();return [i,r.width.toFixed(0),r.height.toFixed(0),t.width.toFixed(0),t.height.toFixed(0),document.elementFromPoint(r.x+5,r.y+5).id].join(' ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(h1 160 40 160 33 h1
h2 237 20 237 17 h2
h3 116 23 116 27 h3
h4 97 20 97 22 h4
h5 145 34 145 33 h5
h6 109 20 109 17 h6)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Text in SVG: fonts, parts, anchors, baselines, lists of positions, strokes, gradients, also in files of their own
void test_svg_text() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;background:#fff;font:16px Arial}svg{display:block;position:absolute}.b{font-weight:700;fill:#00f;letter-spacing:2px}</style>
<svg width=300 height=300 style="left:0;top:0"><text x=10 y=20>Plain Arial</text><text x=10 y=45 font-family="serif" font-size=20>Serif <tspan fill=red font-weight=bold>bold red</tspan> end</text><text x=150 y=70 text-anchor=middle>middle <tspan font-style=italic>of it</tspan></text><text x=290 y=95 text-anchor=end class=b>At the end</text><text x="10 30 50" y="120 125 130" font-family=monospace>abcdef</text><text x=10 y=150><tspan x=10 dy=0>Line one</tspan><tspan x=10 dy=1.2em>Line two</tspan></text><line x1=0 x2=300 y1=200 y2=200 stroke=#ccc /><text x=10 y=200 dominant-baseline=middle>middle</text><text x=70 y=200 dominant-baseline=central>central</text><text x=140 y=200 dominant-baseline=hanging>hang</text><text x=190 y=200>alpha</text><text x=240 y=200 font-size=30 fill=none stroke=red>Ag</text><text transform="translate(20 290) rotate(-60)">rotated</text><text x=100 y=270 font-size=40 fill="url(#g)">Grad</text><linearGradient id=g><stop stop-color=red /><stop offset=1 stop-color=blue /></linearGradient><text x=200 y=270 opacity=.3>faded<tspan opacity=.5> more</tspan></text></svg>
<svg viewBox="0 0 100 50" width=400 height=200 style="left:320px;top:0"><g font-size=10 font-family="Georgia, serif" text-anchor=middle><text x=50 y=20>Scaled text</text><text x=50 y=40 style="font:bold 8px Arial">Style attribute</text></g></svg>
<img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='300' height='100'><style>.c{font:bold 20px Arial}</style><g font-family='sans-serif' font-size='24'><text x='5' y='30'>In a file</text><text x='5' y='60' class='c'>In a <tspan fill='red'>class</tspan></text></g><text x='5' y='90'>Default font</text></svg>" style="position:absolute;left:320px;top:200px">)_", Url::parse("https://css.test/"));
    b.render_software();
    const auto& sw = b.software_renderer();
    // An area of the page, and the box of what is drawn in it
    constexpr int kInk[][8] = {{0, 0, 300, 25, 11, 8, 69, 12}, {0, 25, 300, 27, 11, 29, 191, 16}, {0, 53, 300, 25, 112, 58, 77, 12}, {0, 79, 300, 23, 192, 83, 95, 12},
                               {0, 105, 300, 30, 11, 111, 77, 19}, {0, 137, 300, 17, 11, 138, 60, 12}, {0, 155, 300, 17, 11, 157, 58, 12}, {0, 188, 65, 12, 11, 192, 46, 8},
                               {66, 202, 65, 17, 70, 202, 47, 4}, {136, 202, 60, 16, 141, 202, 34, 12}, {188, 186, 48, 12, 190, 188, 38, 10}, {236, 176, 48, 32, 239, 179, 37, 28},
                               {0, 236, 60, 58, 13, 242, 31, 47}, {98, 232, 92, 50, 102, 240, 85, 30}, {198, 255, 44, 20, 200, 258, 39, 12}, {360, 40, 320, 50, 410, 50, 223, 31},
                               {360, 125, 320, 50, 414, 137, 212, 30}, {320, 205, 300, 35, 327, 211, 86, 19}, {320, 240, 300, 26, 326, 245, 89, 15}, {320, 268, 300, 28, 326, 277, 96, 13}};
    for (const auto& r : kInk) {
        int x0 = 9999, y0 = 9999, x1 = -1, y1 = -1;
        for (int y = r[1]; y < r[1] + r[3]; ++y) for (int x = r[0]; x < r[0] + r[2]; ++x) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + static_cast<size_t>(x)) * 4u;
            if (std::min({p[0], p[1], p[2]}) > 224) continue;
            x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x + 1), y1 = std::max(y1, y + 1);
        }
        const bool ok = std::abs(x0 - r[4]) <= 2 && std::abs(y0 - r[5]) <= 2 && std::abs(x1 - x0 - r[6]) <= 3 && std::abs(y1 - y0 - r[7]) <= 3;
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  area %d,%d: %d,%d to %d,%d\n", r[0], r[1], x0, y0, x1, y1);
    }
}

// What an <svg> with overflow: visible draws outside of its box
void test_open_svg() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;background:#fff}svg{position:absolute;top:20px;width:40px;height:40px;background:#eee}</style><svg style="left:20px" viewBox="0 0 10 10"><rect x=-3 y=4 width=16 height=2 fill="red"/></svg><svg style="left:120px;overflow:visible" viewBox="0 0 10 10"><rect x=-3 y=4 width=16 height=2 fill="red"/></svg><svg overflow=visible style="left:220px" viewBox="0 0 10 10"><rect x=-3 y=4 width=16 height=2 fill="red"/></svg><svg style="left:320px;border-radius:50%" viewBox="0 0 10 10"><rect width=10 height=10 fill="red"/></svg><svg style="left:420px;border-radius:50%;overflow:visible;padding:5px" viewBox="0 0 10 10"><rect width=10 height=10 fill="red"/></svg><svg style="left:520px;overflow:visible" viewBox="0 0 10 10"><circle cx=5 cy=5 r=7 fill=none stroke=red /><text x=8 y=9 font-size=6>text</text></svg>
<svg style="left:620px;padding:8px;border:2px solid" viewBox="0 0 10 10"><rect x=-3 y=4 width=16 height=2 fill="red"/></svg><svg style="left:20px;top:100px;" viewBox="0 0 10 10"><svg x=5 y=5 width=5 height=5><rect width=10 height=2 fill=red /></svg></svg><svg style="left:120px;top:100px;" viewBox="0 0 10 10"><svg x=2 y=2 width=5 height=5 overflow=visible><rect width=7 height=2 fill=red /></svg></svg><svg style="left:220px;top:100px;" viewBox="0 0 10 10"><svg x=2 y=2 width=5 height=5 style="overflow:visible"><rect width=7 height=2 fill=red /></svg></svg>)_", Url::parse("https://css.test/"));
    b.render_software();
    const auto& sw = b.software_renderer();
    // Every seventh pixel of some rows: red, white, grey, black, ? for an edge
    const std::pair<int, std::string_view> rows[] = {{12, "wwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwww?rrr?wwwwwwwwwwwwwwwwwwwwwww"},
                                                         {24, "wwwggggggwwwwwwwwggggggwwwwwwwwwgggggwwwwwwwwwwrrr?wwwwwwwwwwwggggwwwwwwwwggggggrwwwwwwwwggggggggwwwwww"},
                                                         {39, "wwwrrrrrrwwwwwwwrrrrrrrrrwwwwwrrrrrrrrrwwwwwwwrrrrrrwwwwwwwwgrrrrrrwwwwwwrgg?????r??wwwwwggggggggwwwwww"},
                                                         {42, "wwwrrrrrrwwwwwwwrrrrrrrrrwwwwwrrrrrrrrrwwwwwwwrrrrr?wwwwwwwwgrrrrrrwwwwwwrgg??????????wwwggggggggwwwwww"},
                                                         {50, "wwwggggggwwwwwwwwggggggwwwwwwwwwgggggwwwwwwwwwrrrrrwwwwwwwwwgrrrrrrwwwwwwrgg????????????wgrrrrrrgwwwwww"},
                                                         {63, "wwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwrrrrrrwwwwwwwwrwwwrwwwwwwwwwggggggggwwwwww"},
                                                         {75, "wwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwggggggggwwwwww"},
                                                         {109, "wwwggggggwwwwwwwwgrrrrgwwwwwwwwwgrrrrwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwww"},
                                                         {122, "wwwgggrrrwwwwwwwwggggggwwwwwwwwwgggggwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwwww"}};
    for (const auto& [y, want] : rows) {
        std::string got;
        for (size_t i = 0; i < want.size(); ++i) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + 2u + i * 7u) * 4u;
            const int lo = std::min({p[0], p[1], p[2]}), hi = std::max({p[0], p[1], p[2]});
            got += want[i] == '?' ? '?' : p[0] > 240 && p[1] < 15 ? 'r' : lo > 250 ? 'w' : hi < 10 ? 'k' : lo == 238 && hi == 238 ? 'g' : '-';
        }
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "  row %d\n  %s\n  %s\n", y, got.c_str(), std::string(want).c_str());
    }
}

// The height that aspect-ratio gives to grid and flex boxes
void test_ratio_in_boxes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}body>div{margin-bottom:10px;width:300px;aspect-ratio:3/2}.g{display:grid;align-items:center}.f{display:flex;align-items:center}</style>
<div class=g><b>x</b></div><div class=g style="max-height:150px"><b>x</b></div><div class=g style="min-height:250px"><b>x</b></div><div class=g style="max-height:150px;min-height:50px;container-type:size"><b>x</b></div><div class=g style="grid-template-rows:1fr auto"><b>x</b><b>y</b></div><div class=g style="grid-template-rows:50% 1fr"><b>x</b><b>y</b></div><div class=f><b>x</b></div><div class=f style="max-height:150px"><b>x</b></div><div class=f style="flex-direction:column;justify-content:center;max-height:100px"><b>x</b></div><div class=f style="flex-direction:column"><b style="flex:1">x</b></div><div class=f style="flex-wrap:wrap;align-content:center"><b>x</b></div><div class=g style="aspect-ratio:30/1"><b style="height:50px">x</b></div><div class=g style="aspect-ratio:30/1;min-height:0"><b style="height:50px">x</b></div><div class=g style="box-sizing:border-box;padding:10px;max-height:150px"><b>x</b></div><div class=g style="max-height:100px"><b style="height:50%">x</b></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('body>div')].map(e=>{const r=e.getBoundingClientRect(),b=e.firstChild.getBoundingClientRect();return e.className+(e.getAttribute('style')||'')+' '+r.height.toFixed(0)+' '+getComputedStyle(e).gridTemplateRows+' '+(b.y-r.y).toFixed(0)+' '+b.height}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(g 200 200px 90 20
gmax-height:150px 150 150px 65 20
gmin-height:250px 250 250px 115 20
gmax-height:150px;min-height:50px;container-type:size 150 150px 65 20
ggrid-template-rows:1fr auto 200 180px 20px 80 20
ggrid-template-rows:50% 1fr 200 100px 100px 40 20
f 200 none 90 20
fmax-height:150px 150 none 65 20
fflex-direction:column;justify-content:center;max-height:100px 100 none 40 20
fflex-direction:column 200 none 0 200
fflex-wrap:wrap;align-content:center 200 none 90 20
gaspect-ratio:30/1 50 50px 0 50
gaspect-ratio:30/1;min-height:0 10 50px 0 50
gbox-sizing:border-box;padding:10px;max-height:150px 150 130px 65 20
gmax-height:100px 100 100px 25 50)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Automatic minimum size of images, fields and <svg> in flex boxes
void test_replaced_in_flex() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px Arial}div{display:flex;width:16px;height:16px;margin:0 0 10px 100px}div>*{width:24px;height:24px;border:0;padding:0}</style>
<div><svg viewBox="0 0 24 24"></svg></div><div><svg></svg></div><div><svg width=24 height=24 viewBox="0 0 24 24"></svg></div><div><svg width=24 height=24 viewBox="0 0 24 24" style="width:auto;height:auto"></svg></div><div><svg viewBox="0 0 24 24" style="height:auto"></svg></div><div><svg viewBox="0 0 24 24" style="width:auto"></svg></div><div><svg viewBox="0 0 24 24" style="width:auto;height:auto"></svg></div>
<div><img></div><div><img src="data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7"></div><div><img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='50' height='50'/>"></div><div><img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 50 50'/>"></div><div><img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='50' height='50'/>" style="width:auto"></div><div><img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='20' height='50'/>"></div>
<div><canvas></canvas></div><div><canvas width=5 height=5></canvas></div><div><video></video></div><div><iframe></iframe></div><div><input></div><div><button>abcdefgh</button></div><div><select><option>abcdefgh</select></div><div><textarea></textarea></div><div><progress></progress></div>
<div style="flex-direction:column"><svg viewBox="0 0 24 24"></svg></div><div style="flex-direction:column"><img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='50' height='50'/>"></div><div style="flex-direction:column"><svg width=24 height=24></svg></div><div style="flex-direction:column"><svg viewBox="0 0 24 24" style="height:auto"></svg></div>
<div><svg viewBox="0 0 24 24" style="min-width:20px"></svg></div><div><svg viewBox="0 0 24 24" style="width:150%"></svg></div><div><svg width=24 height=24 style="max-width:100%"></svg></div><div><svg width=24 height=24 style="width:1.5em"></svg></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div>*')].map((e,i)=>{const r=e.getBoundingClientRect();return i+' '+e.localName+' '+r.width.toFixed(1)+' '+r.height.toFixed(1)}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 svg 16.0 24.0
1 svg 16.0 24.0
2 svg 16.0 24.0
3 svg 16.0 16.0
4 svg 16.0 16.0
5 svg 16.0 24.0
6 svg 16.0 16.0
7 img 16.0 24.0
8 img 24.0 24.0
9 img 24.0 24.0
10 img 24.0 24.0
11 img 24.0 24.0
12 img 16.0 24.0
13 canvas 24.0 24.0
14 canvas 24.0 24.0
15 video 24.0 24.0
16 iframe 24.0 24.0
17 input 24.0 24.0
18 button 24.0 24.0
19 select 24.0 24.0
20 textarea 16.0 24.0
21 progress 16.0 24.0
22 svg 24.0 16.0
23 img 24.0 24.0
24 svg 24.0 16.0
25 svg 24.0 16.0
26 svg 20.0 24.0
27 svg 16.0 24.0
28 svg 16.0 24.0
29 svg 16.0 24.0)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Without a box there are no sizes, whatever the attributes say
void test_no_size_hidden() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px Arial}</style><div id=a style="display:none"><p style="width:30px;height:20px">x</p><img width=12 height=12><svg width=12 height=12><rect width=5 height=5 /></svg><input><button>b</button><canvas width=9 height=8></canvas><iframe width=50 height=40></iframe><video width=20 height=10></video><select><option>a</select><textarea></textarea><span>t</span><b style="position:fixed;width:5px;height:5px"></b></div><div style="display:contents"><img width=12 height=12></div><div hidden><img width=7 height=7></div><div style="visibility:hidden"><img width=7 height=7></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('body *')].map(e=>{const r=e.getBoundingClientRect();return [e.tagName,r.width>0,r.height>0,e.getClientRects().length,e.offsetWidth>0,e.clientWidth>0,e.offsetParent&&e.offsetParent.tagName].join(' ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(DIV false false 0 false false 
P false false 0 false false 
IMG false false 0 false false 
svg false false 0 false false 
rect false false 0 false false 
INPUT false false 0 false false 
BUTTON false false 0 false false 
CANVAS false false 0 false false 
IFRAME false false 0 false false 
VIDEO false false 0 false false 
SELECT false false 0 false false 
OPTION false false 0 false false 
TEXTAREA false false 0 false false 
SPAN false false 0 false false 
B false false 0 false false 
DIV false false 0 false false 
IMG true true 1 true true BODY
DIV false false 0 false false 
IMG false false 0 false false 
DIV true true 1 true true BODY
IMG true true 1 true true BODY)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// What an <svg> element creates
void test_svg_objects() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><svg id=s><g id='a"b\c'></g></svg>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const r=s.createSVGRect(),p=s.createSVGPoint();p.x=3;p.y=4;const q=p.matrixTransform(s.createSVGMatrix().translate(10,20));return [r.x,r.width,q.x,q.y,s.getElementById('a"b\\c')===s.firstChild,s.getElementById('x'),new DOMPoint(1,2).matrixTransform({a:2,f:5}).x,new DOMPoint(1,2).matrixTransform({m11:2,m42:5}).y].join()})())_", &got, &e);
    const std::string_view want = R"_(0,0,13,24,true,,2,7)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// text-box-trim and text-box-edge: the height of a box ends at the letters
void test_text_box_trim() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:40px/60px Arial}div{margin:0 0 10px;width:300px;background:#eee}</style>
<div>Ag</div><div style="text-box-trim:trim-both;text-box-edge:cap alphabetic">Ag</div><div style="text-box-trim:trim-start;text-box-edge:cap alphabetic">Ag</div><div style="text-box-trim:trim-end;text-box-edge:cap alphabetic">Ag</div><div style="text-box:trim-both cap alphabetic">Ag<br>Ag</div><div style="text-box:trim-both ex alphabetic">Ag</div><div style="text-box:trim-both text">Ag</div><div style="text-box:trim-both">Ag</div><div style="text-box:trim-both cap">Ag</div><div style="text-box:cap alphabetic">Ag</div><div style="text-box:normal">Ag</div><div style="text-box:trim-both cap alphabetic"><p style="margin:0">Ag</p><p style="margin:0">Ag</p></div><div style="text-box:trim-both cap alphabetic"><p style="margin:20px 0">Ag</p></div><div style="text-box:trim-both cap alphabetic;padding:5px">Ag</div><div style="text-box:trim-both cap alphabetic;display:flex"><p style="margin:0">Ag</p></div><div style="text-box:trim-both cap alphabetic"><span style="font-size:60px">Ag</span></div><div style="text-box-edge:cap alphabetic"><p style="margin:0;text-box-trim:trim-both">Ag</p></div><div style="display:flex"><p style="margin:0;text-box:trim-both cap alphabetic">Ag</p><b>b</b></div><div style="text-box:trim-both cap alphabetic;line-height:20px">Ag</div><div><span style="display:inline-block;text-box:trim-both cap alphabetic">Ag</span></div><div><span style="text-box:trim-both cap alphabetic;background:#fc0">Ag</span></div><div style="text-box:trim-both cap alphabetic;height:50px">Ag</div><div style="text-box:trim-both cap alphabetic;overflow:auto">Ag</div><div style="text-box:trim-both cap alphabetic"><p style="display:none">x</p><p style="margin:0">Ag</p> <b style="position:absolute">x</b></div><div style="text-box:trim-both cap alphabetic">Ag<p style="margin:0">Ag</p></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map((e,i)=>{const r=e.getBoundingClientRect(),g=document.createRange();g.selectNodeContents(e);const t=g.getBoundingClientRect(),c=getComputedStyle(e),k=e.firstElementChild,q=k&&k.getClientRects().length&&k.localName!=='br'&&k.getBoundingClientRect();return [i,r.height.toFixed(1),(t.y-r.y).toFixed(1),t.height.toFixed(1),q?(q.y-r.y).toFixed(1)+' '+q.height.toFixed(1):'-',c.textBoxTrim,c.textBoxEdge,c.textBox].join(' ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 60.0 8.0 44.0 - none auto normal
1 27.5 -8.5 44.0 - trim-both cap alphabetic cap alphabetic
2 43.5 -8.5 44.0 - trim-start cap alphabetic trim-start cap alphabetic
3 44.0 8.0 44.0 - trim-end cap alphabetic trim-end cap alphabetic
4 87.5 -8.5 104.0 - trim-both cap alphabetic cap alphabetic
5 21.1 -14.9 44.0 - trim-both ex alphabetic ex alphabetic
6 44.0 0.0 44.0 - trim-both text text
7 44.0 0.0 44.0 - trim-both auto trim-both
8 60.0 8.0 44.0 - none auto normal
9 27.5 -8.5 44.0 - trim-both cap alphabetic cap alphabetic
10 60.0 8.0 44.0 - none auto normal
11 87.5 -8.5 104.0 0.0 43.5 trim-both cap alphabetic cap alphabetic
12 27.5 -8.5 44.0 0.0 27.5 trim-both cap alphabetic cap alphabetic
13 37.5 -3.5 44.0 - trim-both cap alphabetic cap alphabetic
14 60.0 0.0 60.0 0.0 60.0 trim-both cap alphabetic cap alphabetic
15 27.5 -26.5 67.0 -26.5 67.0 trim-both cap alphabetic cap alphabetic
16 27.5 -8.5 44.0 0.0 27.5 none cap alphabetic none cap alphabetic
17 60.0 -8.5 68.5 0.0 60.0 none auto normal
18 27.5 -8.5 44.0 - trim-both cap alphabetic cap alphabetic
19 60.0 8.0 44.0 16.5 27.5 none auto normal
20 60.0 8.0 44.0 8.0 44.0 none auto normal
21 50.0 -8.5 44.0 - trim-both cap alphabetic cap alphabetic
22 27.5 -8.5 44.0 - trim-both cap alphabetic cap alphabetic
23 27.5 -8.5 96.0 - trim-both cap alphabetic cap alphabetic
24 87.5 -8.5 104.0 43.5 44.0 trim-both cap alphabetic cap alphabetic)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Pseudo-elements inherit every inherited property, and their lengths are of themselves
void test_pseudo_inheritance() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}
#a{color:#123456;font:italic 700 18px/24px Arial;letter-spacing:2px;text-transform:uppercase;text-indent:7px;white-space:pre-wrap;word-break:break-all;overflow-wrap:anywhere;direction:rtl;text-align:right;text-align-last:center;tab-size:3;visibility:hidden;pointer-events:none;list-style:square inside;border-collapse:collapse;caption-side:bottom;text-underline-offset:3px;fill:#00ff00;stroke-width:4px;--x:5px}
#a::before{content:"ab"}#a::after{content:"cd";display:block;padding-left:var(--x);height:1lh;margin-top:1em}
#b{letter-spacing:5px;display:inline-block}#b::before{content:"word"}
#c{letter-spacing:5px;display:inline-block}#c::before{content:"word";letter-spacing:0}
#d{text-indent:30px;display:inline-block}#d::before{content:"word";display:block}
#e{width:50px;word-break:break-all}#e::after{content:"abcdefghijklmnopqrst"}
#f{line-height:30px}#f::before{content:"";display:block;height:2lh;line-height:10px}
</style><div id=a>x</div><div><span id=b></span></div><div><span id=c></span></div><div><span id=d></span></div><div id=e></div><div id=f></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((() => { const P=['color','fontStyle','fontWeight','fontSize','lineHeight','letterSpacing','textTransform','textIndent','whiteSpace','direction','textAlign','tabSize','visibility','pointerEvents','listStyleType','borderCollapse','captionSide','textUnderlineOffset','fill','strokeWidth','paddingLeft','marginTop'];
const out=[]; for (const pe of ['::before','::after']) { const c=getComputedStyle(a,pe); out.push(pe+' '+P.map(p=>p+':'+c[p]).join('; ')); }
for (const e of [b,c,d,window.e||document.getElementById('e'),f]) { const r=e.getBoundingClientRect(); out.push(e.id+' '+r.width.toFixed(0)+','+r.height.toFixed(0)); }
return out.join('\n'); })())_", &got, &e);
    const std::string_view want = R"_(::before color:rgb(18, 52, 86); fontStyle:italic; fontWeight:700; fontSize:18px; lineHeight:24px; letterSpacing:2px; textTransform:uppercase; textIndent:7px; whiteSpace:pre-wrap; direction:rtl; textAlign:right; tabSize:3; visibility:hidden; pointerEvents:none; listStyleType:square; borderCollapse:collapse; captionSide:bottom; textUnderlineOffset:3px; fill:rgb(0, 255, 0); strokeWidth:4px; paddingLeft:0px; marginTop:0px
::after color:rgb(18, 52, 86); fontStyle:italic; fontWeight:700; fontSize:18px; lineHeight:24px; letterSpacing:2px; textTransform:uppercase; textIndent:7px; whiteSpace:pre-wrap; direction:rtl; textAlign:right; tabSize:3; visibility:hidden; pointerEvents:none; listStyleType:square; borderCollapse:collapse; captionSide:bottom; textUnderlineOffset:3px; fill:rgb(0, 255, 0); strokeWidth:4px; paddingLeft:5px; marginTop:18px
b 55,20
c 35,20
d 65,20
e 50,80
f 1280,20)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The indent counts in the width by content, as in the reference engine
void test_indent_by_content() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px Arial}div,button,p{float:left;clear:left;margin:0;padding:0;border:0}p{float:none}</style><div style="text-indent:-9999px">two words</div><div style="text-indent:-20px;width:min-content">two words</div><div style="text-indent:20px;width:min-content;overflow-wrap:anywhere">two words</div><div style="text-indent:20px"><b style="float:left">xy</b></div><div style="text-indent:20px"><b style="float:left">xy</b>Find</div><div style="text-indent:20px"><br>Find</div><div style="text-indent:20px;white-space:pre">a&#10;Find</div><div style="text-indent:36px">Find</div><button style="text-indent:36px">Find</button><div style="text-indent:36px"><p>Find</p></div><div style="text-indent:36px">Find<p>Findings are</p></div><div style="text-indent:36px"><p>Find</p>Findings are</div><div style="text-indent:-9px">Find</div><div style="text-indent:36px">Find<br>Find it all</div><div style="text-indent:36px;width:min-content">Find all</div><div style="text-indent:36px"><b style="display:inline-block">Find</b></div><div style="text-indent:36px"><img width=5 height=5></div><div style="text-indent:10%">Find</div><div style="text-indent:36px"><p style="text-indent:0">Find</p></div><div style="text-indent:-99px">Find</div><div style="text-indent:36px"></div><div style="text-indent:36px;width:min-content">Find<br>wonderful</div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div,button,b')].map(e=>{const r=e.getBoundingClientRect();return e.outerHTML.slice(0,70)+' '+r.x.toFixed(0)+' '+r.width.toFixed(0)}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(<div style="text-indent:-9999px">two words</div> 0 0
<div style="text-indent:-20px;width:min-content">two words</div> 0 43
<div style="text-indent:20px;width:min-content;overflow-wrap:anywhere" 0 24
<div style="text-indent:20px"><b style="float:left">xy</b></div> 0 38
<b style="float:left">xy</b> 0 38
<div style="text-indent:20px"><b style="float:left">xy</b>Find</div> 0 89
<b style="float:left">xy</b> 0 38
<div style="text-indent:20px"><br>Find</div> 0 31
<div style="text-indent:20px;white-space:pre">a
Find</div> 0 31
<div style="text-indent:36px">Find</div> 0 67
<button style="text-indent:36px">Find</button> 0 62
<div style="text-indent:36px"><p>Find</p></div> 0 67
<div style="text-indent:36px">Find<p>Findings are</p></div> 0 124
<div style="text-indent:36px"><p>Find</p>Findings are</div> 0 88
<div style="text-indent:-9px">Find</div> 0 22
<div style="text-indent:36px">Find<br>Find it all</div> 0 67
<div style="text-indent:36px;width:min-content">Find all</div> 0 67
<div style="text-indent:36px"><b style="display:inline-block">Find</b> 0 106
<b style="display:inline-block">Find</b> 36 70
<div style="text-indent:36px"><img width="5" height="5"></div> 0 41
<div style="text-indent:10%">Find</div> 0 31
<div style="text-indent:36px"><p style="text-indent:0">Find</p></div> 0 31
<div style="text-indent:-99px">Find</div> 0 0
<div style="text-indent:36px"></div> 0 0
<div style="text-indent:36px;width:min-content">Find<br>wonderful</div 0 69)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Spaces at the ends of nowrap text are not at the ends of a line
void test_nowrap_ends() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}div{margin-bottom:4px}span,.n{white-space:nowrap}.w{width:max-content}.e{overflow:hidden;text-overflow:ellipsis}</style>
<div class="n w"> Mein Konto </div><div class="n w e"> Mein Konto </div><div class="n w e" style="text-align:center">
Mein Konto
</div><div class="n w"> Mein <b> Konto </b> </div><div class="n w"><b> Mein </b> Konto</div><div class="n" style="width:60px"> Mein Konto </div>
<div style="width:72px">aaaa <span>bbbb </span>cccc</div><div style="width:72px">aaaa <span> bbbb </span></div><div style="width:72px">aaaa<span> bbbb </span>cc</div><div style="width:110px">aaaa <span>bbbb </span>cccc</div><div style="width:74px">aaaa <span>bbbb </span> cccc</div>
<div style="width:40px"><span> </span>aaaa<span> </span>bbbb</div><div style="width:40px">aaaa<span> </span>bbbb</div><div style="width:60px;text-align:right"><span> aaaa bb cc </span></div><div class="n w">a <br> b </div><div class="n w"> </div><div class="n w">a<i> </i><i> </i>b</div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map((e,i)=>{const r=document.createRange();r.selectNodeContents(e);const a=e.getBoundingClientRect(),b=r.getBoundingClientRect();return [i,a.width.toFixed(0),a.height.toFixed(0),b.x.toFixed(0),b.width.toFixed(0),e.scrollWidth].join(' ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 81 20 0 81 81
1 81 20 0 81 81
2 81 20 0 81 81
3 85 20 0 85 85
4 83 20 0 83 83
5 60 20 0 81 81
6 72 40 0 72 72
7 72 40 0 36 72
8 72 20 0 96 96
9 110 40 0 72 110
10 74 40 0 72 74
11 40 20 0 76 76
12 40 20 0 76 76
13 60 20 0 78 78
14 9 40 0 9 9
15 0 0 0 0 0
16 22 20 0 22 22)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Syntax 3: values without spaces between their tokens
void test_joined_tokens() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>@counter-style z{system:cyclic;symbols:"x"}div{width:300px}</style><div id=t></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const T=[['border','1px solid#fff'],['border','1px solid#123'],['box-shadow','0 0 3px#000'],['background','#fff url(a%20b.png)repeat-x'],['background-image','url(a#b.png)'],['margin','calc(1px)-2px'],['margin','calc((4px) - 2px)'],['width','calc((1px)-2px)'],['width','calc(10%+2px)'],['background','url("a)b.png")no-repeat'],['background','conic-gradient(red 20%,blue 20%30%)'],['background-image','linear-gradient(90deg,red 10%,#fff0 20%)'],['content','"a%b"'],['font','400 16px/24px"Macan",Arial'],['font','italic 16px"M"'],['font','bold calc(10px + 6px)/calc(20px)Arial'],['font','16px/1.5Arial'],['font','12px/normal"A"'],['font','oblique 10deg 12px/2 "A"'],['background','url(x.png)no-repeat'],['background','url(x.png)0 0/cover red'],['background','linear-gradient(red,blue)fixed'],['background','rgb(1,2,3)url(x.png)'],['background','url("x.png")center/10px 20px no-repeat,#fff'],['margin','calc(1px)2px'],['padding','calc(1px)calc(2px)'],['inset','calc(1px)2px'],['border','1px solid rgb(1,2,3)'],['border','rgb(1,2,3)1px solid'],['border-color','rgb(1,2,3)red'],['border-width','calc(1px)2px'],['outline','rgb(1,2,3)solid 1px'],['animation','x 1s cubic-bezier(0,0,1,1)infinite'],['animation','x 1s steps(2)2s'],['transition','all .3s cubic-bezier(0,0,1,1).1s'],['transition','opacity 1s,transform 2s ease-in'],['grid-template-columns','minmax(0,1fr)20px'],['grid-template-columns','repeat(2,1fr)10px'],['grid-template-rows','fit-content(10px)auto'],['box-shadow','rgba(0,0,0,.5)0 0 3px'],['box-shadow','0 0 3px rgba(0,0,0,.5),inset 0 1px rgb(1,2,3)'],['box-shadow','inset 0 0 calc(3px)red'],['filter','blur(1px)brightness(2)'],['filter','drop-shadow(0 0 3px rgb(1,2,3))blur(2px)'],['transform','translate(1px)scale(2)'],['content','"a""b"'],['content','attr(id)"b"'],['flex','1 1 calc(10px)'],['flex','calc(1)calc(2)10px'],['gap','calc(1px)2px'],['background-position','calc(1px)2px'],['background-size','calc(1px)2px'],['object-position','calc(1px)2px'],['transform-origin','calc(1px)2px'],['mask','url(x.png)0 0/cover'],['clip-path','polygon(0 0,1px 1px,0 3px)'],['aspect-ratio','calc(2)/1'],['translate','calc(1px)2px'],['scale','calc(1)2'],['font-family','"a",b'],['overflow','hidden/**/auto'],['margin','1px/**/2px'],['background','#fff url(x.png)repeat-x 0 0'],['background-image','url(a.png),linear-gradient(red,blue)'],['color','rgb(1 2 3/.5)'],['color','rgb(1 2 3/50%)'],['color','hsl(10deg 20%30%)'],['color','rgb(10%20%30%)'],['width','calc((1px + 2px)*3)'],['width','calc(2*(3px))'],['width','min(1px,2px)']];
const P={font:['fontWeight','fontSize','lineHeight'],animation:['animationName','animationDuration','animationDelay','animationTimingFunction','animationIterationCount'],transition:['transitionProperty','transitionDuration','transitionDelay','transitionTimingFunction'],background:['backgroundImage','backgroundRepeat','backgroundPosition','backgroundSize','backgroundColor'],'border-image':['borderImageSlice','borderImageWidth','borderImageRepeat'],border:['borderTopWidth','borderTopStyle','borderTopColor'],outline:['outlineWidth','outlineStyle','outlineColor'],'list-style':['listStyleType','listStyleImage','listStylePosition'],flex:['flexGrow','flexShrink','flexBasis'],columns:['columnCount','columnWidth'],'column-rule':['columnRuleWidth','columnRuleColor'],'grid-template':['gridTemplateAreas','gridTemplateRows','gridTemplateColumns'],mask:['maskImage','maskPosition','maskSize'],'text-decoration':['textDecorationLine','textDecorationStyle','textDecorationColor']};
return T.map(([p,v])=>{const s=document.createElement('style');s.textContent='#t{display:'+(/^(grid|gap|place)/.test(p)?'grid':'block')+';position:relative;border-style:solid;'+p+':'+v+'}';document.head.append(s);const c=getComputedStyle(t);const r=p+':'+v+' | '+(P[p]||[p]).map(k=>c[k]).join(' ; ').replace(/(file|https):[^")]*\//g,'')+' | '+CSS.supports(p,v);s.remove();return r}).join('\n')})())_", &got, &e);
    const std::string_view want = R"_(border:1px solid#fff | 1px ; solid ; rgb(255, 255, 255) | true
border:1px solid#123 | 1px ; solid ; rgb(17, 34, 51) | true
box-shadow:0 0 3px#000 | rgb(0, 0, 0) 0px 0px 3px 0px | true
background:#fff url(a%20b.png)repeat-x | url("a%20b.png") ; repeat-x ; 0% 0% ; auto ; rgb(255, 255, 255) | true
background-image:url(a#b.png) | url("a#b.png") | true
margin:calc(1px)-2px | 1px -2px | true
margin:calc((4px) - 2px) | 2px | true
width:calc((1px)-2px) | 300px | false
width:calc(10%+2px) | 300px | false
background:url("a)b.png")no-repeat | url("a)b.png") ; no-repeat ; 0% 0% ; auto ; rgba(0, 0, 0, 0) | true
background:conic-gradient(red 20%,blue 20%30%) | conic-gradient(rgb(255, 0, 0) 20%, rgb(0, 0, 255) 20%, rgb(0, 0, 255) 30%) ; repeat ; 0% 0% ; auto ; rgba(0, 0, 0, 0) | true
background-image:linear-gradient(90deg,red 10%,#fff0 20%) | linear-gradient(90deg, rgb(255, 0, 0) 10%, rgba(255, 255, 255, 0) 20%) | true
content:"a%b" | "a%b" | true
font:400 16px/24px"Macan",Arial | 400 ; 16px ; 24px | true
font:italic 16px"M" | 400 ; 16px ; normal | true
font:bold calc(10px + 6px)/calc(20px)Arial | 700 ; 16px ; 20px | true
font:16px/1.5Arial | 400 ; 16px ; normal | false
font:12px/normal"A" | 400 ; 12px ; normal | true
font:oblique 10deg 12px/2 "A" | 400 ; 12px ; 24px | true
background:url(x.png)no-repeat | url("x.png") ; no-repeat ; 0% 0% ; auto ; rgba(0, 0, 0, 0) | true
background:url(x.png)0 0/cover red | url("x.png") ; repeat ; 0px 0px ; cover ; rgb(255, 0, 0) | true
background:linear-gradient(red,blue)fixed | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) ; repeat ; 0% 0% ; auto ; rgba(0, 0, 0, 0) | true
background:rgb(1,2,3)url(x.png) | url("x.png") ; repeat ; 0% 0% ; auto ; rgb(1, 2, 3) | true
background:url("x.png")center/10px 20px no-repeat,#fff | url("x.png"), none ; no-repeat, repeat ; 50% 50%, 0% 0% ; 10px 20px, auto ; rgb(255, 255, 255) | true
margin:calc(1px)2px | 1px 2px | true
padding:calc(1px)calc(2px) | 1px 2px | true
inset:calc(1px)2px | 1px 2px | true
border:1px solid rgb(1,2,3) | 1px ; solid ; rgb(1, 2, 3) | true
border:rgb(1,2,3)1px solid | 1px ; solid ; rgb(1, 2, 3) | true
border-color:rgb(1,2,3)red | rgb(1, 2, 3) rgb(255, 0, 0) | true
border-width:calc(1px)2px | 1px 2px | true
outline:rgb(1,2,3)solid 1px | 1px ; solid ; rgb(1, 2, 3) | true
animation:x 1s cubic-bezier(0,0,1,1)infinite | x ; 1s ; 0s ; cubic-bezier(0, 0, 1, 1) ; infinite | true
animation:x 1s steps(2)2s | x ; 1s ; 2s ; steps(2) ; 1 | true
transition:all .3s cubic-bezier(0,0,1,1).1s | all ; 0.3s ; 0.1s ; cubic-bezier(0, 0, 1, 1) | true
transition:opacity 1s,transform 2s ease-in | opacity, transform ; 1s, 2s ; 0s, 0s ; ease, ease-in | true
grid-template-columns:minmax(0,1fr)20px | 280px 20px | true
grid-template-columns:repeat(2,1fr)10px | 145px 145px 10px | true
grid-template-rows:fit-content(10px)auto | 0px 0px | true
box-shadow:rgba(0,0,0,.5)0 0 3px | rgba(0, 0, 0, 0.5) 0px 0px 3px 0px | true
box-shadow:0 0 3px rgba(0,0,0,.5),inset 0 1px rgb(1,2,3) | rgba(0, 0, 0, 0.5) 0px 0px 3px 0px, rgb(1, 2, 3) 0px 1px 0px 0px inset | true
box-shadow:inset 0 0 calc(3px)red | rgb(255, 0, 0) 0px 0px 3px 0px inset | true
filter:blur(1px)brightness(2) | blur(1px) brightness(2) | true
filter:drop-shadow(0 0 3px rgb(1,2,3))blur(2px) | drop-shadow(rgb(1, 2, 3) 0px 0px 3px) blur(2px) | true
transform:translate(1px)scale(2) | matrix(2, 0, 0, 2, 1, 0) | true
content:"a""b" | "ab" | true
content:attr(id)"b" | "tb" | true
flex:1 1 calc(10px) | 1 ; 1 ; 10px | true
flex:calc(1)calc(2)10px | 1 ; 2 ; 10px | true
gap:calc(1px)2px | 1px 2px | true
background-position:calc(1px)2px | 1px 2px | true
background-size:calc(1px)2px | 1px 2px | true
object-position:calc(1px)2px | 1px 2px | true
transform-origin:calc(1px)2px | 1px 2px | true
mask:url(x.png)0 0/cover | url("x.png") ; 0px 0px ; cover | true
clip-path:polygon(0 0,1px 1px,0 3px) | polygon(0px 0px, 1px 1px, 0px 3px) | true
aspect-ratio:calc(2)/1 | 2 / 1 | true
translate:calc(1px)2px | 1px 2px | true
scale:calc(1)2 | 1 2 | true
font-family:"a",b | a, b | true
overflow:hidden/**/auto | hidden auto | true
margin:1px/**/2px | 1px 2px | true
background:#fff url(x.png)repeat-x 0 0 | url("x.png") ; repeat-x ; 0px 0px ; auto ; rgb(255, 255, 255) | true
background-image:url(a.png),linear-gradient(red,blue) | url("a.png"), linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | true
color:rgb(1 2 3/.5) | rgba(1, 2, 3, 0.5) | true
color:rgb(1 2 3/50%) | rgba(1, 2, 3, 0.5) | true
color:hsl(10deg 20%30%) | rgb(92, 66, 61) | true
color:rgb(10%20%30%) | rgb(26, 51, 77) | true
width:calc((1px + 2px)*3) | 9px | true
width:calc(2*(3px)) | 6px | true
width:min(1px,2px) | 1px | true)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Tokens after var(), comments in values and in the heads of at-rules
void test_joined_tokens_in_sheets() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>@font-face{font-family:F;src:url(a%20b.woff2)format("woff2"),url(b.woff)format("woff")}body{margin:0;font:16px/20px Arial}:root{--b:url(x.png)no-repeat;--s:1px;--q:"Arial";--c:#f00;--p:20%;--t:a/**/b}
#a{background:var(--b)red;margin:var(--s)var(--s)}#b{font:16px/24px var(--q)}#c{border:var(--s)solid var(--c)}#d{/*x*/color/**/:/**/lime/**/;width:1px/**/;height:/* ; */7px}#e/**/.f{color:red}#e{margin:1px/**/2px;&:not(/**/.g){padding:3px}}#g{width:var(--p)}@media screen/**/and (min-width:1px){#g{height:9px}}</style><div id=a>a</div><div id=b>b</div><div id=c>c</div><div id=d>d</div><div id=e class=f>e</div><div id=g></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const g=(e,...p)=>e.id+' '+p.map(k=>getComputedStyle(e)[k]).join(' ; ').replace(/(file|https):[^")]*\//g,'');return [g(a,'backgroundImage','backgroundRepeat','backgroundColor','marginTop','marginLeft'),g(b,'fontSize','lineHeight'),g(c,'borderTopWidth','borderTopStyle','borderTopColor'),g(d,'color','width','height'),g(e,'color','marginTop','marginLeft','paddingTop'),g(document.getElementById('g'),'width','height'),[...document.fonts].map(f=>f.family+f.status).join()].join('\n')})())_", &got, &e);
    const std::string_view want = R"_(a url("x.png") ; no-repeat ; rgb(255, 0, 0) ; 1px ; 1px
b 16px ; 24px
c 1px ; solid ; rgb(255, 0, 0)
d rgb(0, 255, 0) ; 1px ; 7px
e rgb(255, 0, 0) ; 1px ; 2px ; 3px
g 256px ; 9px
Funloaded)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS 2.1 10.3.7, 10.6.4: a box between two insets leaves room for its margins
void test_absolute_margins() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.r{position:relative;width:200px}.a{position:absolute;top:0;bottom:0;right:0;width:1px;margin:16px 0}.w{position:absolute;left:0;right:0;top:0;height:4px;margin:0 16px}p{margin:0}</style>
<div class=r style="height:100px"><div class=a></div><div class=w></div></div>
<div class=r><p>a<br>b<br>c</p><div class=a></div><div class=w></div></div>
<div style="display:flex;width:400px"><div class=r><p>a<br>b<br>c</p><div class=a></div><div class=w></div></div><div style="height:100px;width:10px"></div></div>
<div style="display:flex;width:400px"><div class=r><p>a<br>b<br>c</p><div class=a></div><div class=w></div></div><div class=r><p>a<br>b<br>c<br>d<br>e</p><div class=a></div></div></div>
<div style="display:grid;width:400px;grid-template-columns:1fr 1fr"><div class=r><p>a</p><div class=a></div><div class=w></div></div><div class=r><p>a<br>b<br>c<br>d<br>e</p><div class=a></div></div></div>
<div style="display:flex;height:120px"><div class=r><div class=a style="border:1px solid;padding:3px"></div><div class=a style="min-height:95px"></div><div class=a style="max-height:30px"></div><div class=a style="margin:auto 0;height:20px"></div><div class=a style="margin:10px 0 auto"></div><div class=a style="margin:10%"></div><div class=a style="display:flex;margin:5px 0"><i style="width:3px"></i></div></div></div>
<div style="display:flex;width:400px;overflow:auto;height:80px"><div class=r><p>a<br>b<br>c</p><div class=a></div></div></div>
<div style="display:flex;align-items:stretch;height:90px"><div class=r style="display:flex;flex-direction:column"><div class=a></div></div><div style="position:relative;width:50px"><div style="height:100%"><div class=a><b style="display:block;height:100%;width:1px"></b></div></div></div></div>
<div class=r style="display:flex;height:60px"><div class=a></div></div><div class=r style="display:grid;height:60px"><div class=a></div></div>
<div class=r style="height:60px;transform:scale(1)"><div class=a style="position:fixed"></div></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.a,.w,b')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('.r')?.getBoundingClientRect()||r;return i+e.className+' '+[r.x-p.x,r.y-p.y,r.width,r.height,p.height]+' '+e.parentElement.scrollHeight}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0a 199,16,1,68,100 100
1w 16,0,168,4,100 100
2a 199,16,1,28,60 60
3w 16,0,168,4,60 60
4a 199,16,1,68,100 100
5w 16,0,168,4,100 100
6a 199,16,1,68,100 100
7w 16,0,168,4,100 100
8a 199,16,1,68,100 100
9a 199,16,1,68,100 100
10w 16,0,168,4,100 100
11a 199,16,1,68,100 100
12a 191,16,9,88,120 120
13a 199,16,1,95,120 120
14a 199,16,1,30,120 120
15a 199,50,1,20,120 120
16a 199,10,1,110,120 120
17a 179,20,1,80,120 120
18a 199,5,1,110,120 120
19a 199,16,1,48,80 80
20a 199,16,1,58,90 90
21a 0,0,1,58,58 90
22 0,0,1,58,58 58
23a 199,16,1,28,60 60
24a 199,16,1,28,60 60
25a 199,16,1,28,60 60)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Position 3: room, automatic margins and alignment of absolute boxes
void test_absolute_sizes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.r{position:relative;width:200px;height:100px}.a{position:absolute}i{display:inline-block;width:60px;height:10px;vertical-align:top}</style>
<div class=r><div class=a style="left:50px"><i></i><i></i><i></i><i></i></div><div class=a style="right:50px"><i></i><i></i><i></i><i></i></div><div class=a style="left:50px;margin:0 20px"><i></i><i></i><i></i></div><div class=a style="top:0;margin-left:90px"><i></i><i></i><i></i></div><div class=a style="left:150px"><i></i><i></i></div>
<div class=a style="left:10px;right:20px;width:50px;margin-left:auto">a</div><div class=a style="left:10px;right:20px;width:50px;margin-right:auto">a</div><div class=a style="left:10px;right:20px;width:50px;margin:0 auto 0 5px">a</div><div class=a style="left:10px;right:20px;width:50px;margin:0 5px 0 auto">a</div><div class=a style="left:10px;right:20px;width:300px;margin:0 auto">a</div>
<div class=a style="top:10px;bottom:20px;height:30px;margin-top:auto">a</div><div class=a style="top:10px;bottom:20px;height:30px;margin:auto 0 5px">a</div><div class=a style="top:10px;bottom:20px;height:300px;margin:auto 0">a</div>
<div class=a style="inset:0;width:fit-content;height:fit-content;margin:auto">abc</div><div class=a style="inset:10px;max-width:50px;max-height:30px;margin:auto"></div><div class=a style="inset:10px;max-width:50px;margin-left:auto"></div><div class=a style="inset:0;min-width:250px;margin:0 10px"></div>
<div class=a style="left:0;right:0;margin:0 10px;aspect-ratio:2"></div><div class=a style="top:0;bottom:0;margin:10px 0;aspect-ratio:1"></div><div class=a style="inset:10px;margin:5px;box-sizing:border-box;padding:5px;border:1px solid"><div style="height:100%">a</div></div>
<div class=a style="inset:0;margin:-10px"></div><div class=a style="inset:60px 120px;margin:30px 60px"></div><table class=a style="left:0;right:0;margin:0 10px"><tr><td>a</table><button class=a style="left:0;right:0;top:0;bottom:0;margin:10px">a</button><div class=a style="left:0;right:0;margin:0 10px;display:flex"><b style="flex:1">b</b></div><div class=a style="left:150px;white-space:nowrap">long text here</div><div class=a style="left:150px">long text here</div><div class=a style="right:-20px;max-width:100px">some long text here</div></div>
<div class=r style="padding-left:30px;box-sizing:border-box"><i></i><span class=a>text that is long enough to wrap in the box</span></div>
<div class=r style="padding-left:30px;box-sizing:border-box"><div style="margin-left:60px"><div class=a>text that is long enough to wrap in the box</div></div></div>
<div class=r><div class=a style="inset:10px;place-self:center">abc</div><div class=a style="inset:10px;align-self:end;justify-self:end;width:30px;height:20px"></div><div class=a style="inset:10px;justify-self:start">ab</div><div class=a style="inset:10px;align-self:center">ab</div><div class=a style="inset:10px;max-height:50%"></div><div class=a style="inset:10px;max-height:50%;max-width:50%;margin:auto"></div><div class=a style="inset:10px;height:50%;width:50%;margin:auto 0 0 auto"></div><div class=a style="inset:10px;align-self:stretch;justify-self:stretch"></div><div class=a style="left:10px;justify-self:center;width:30px">a</div>
<svg class=a style="left:40px" viewBox="0 0 2 1"></svg><svg class=a style="left:40px;right:30px;margin:0 5px" viewBox="0 0 2 1"></svg><svg class=a style="inset:0;margin:auto;width:20px;height:20px"></svg><div class=a style="left:120%">long text</div><div class=a style="left:50%;transform:translateX(-50%)">text that is long enough to wrap in the box</div><input class=a style="left:0;right:0;margin:0 10px"><div class=a style="left:150px;width:fit-content">long text here</div><div class=a style="left:150px;width:max-content">long text here</div><div class=a style="left:150px;min-width:80px">long text here</div><div class=a style="left:150px;max-width:max-content">long text here</div></div>
<div class=r style="display:flex;justify-content:center;align-items:center;padding:0 20px;box-sizing:border-box"><div class=a>text that is long enough to wrap in the box</div><div class=a style="left:0">abc</div></div>
<div class=r style="display:flex;justify-content:flex-end;padding:0 20px;box-sizing:border-box"><div class=a>text that is long enough to wrap in the box</div></div>
<div class=r style="display:flex;flex-direction:column;padding:0 20px;box-sizing:border-box"><div class=a>text that is long enough to wrap in the box</div></div>
<div class=r style="display:grid;padding:0 20px;box-sizing:border-box"><div class=a>text that is long enough to wrap in the box</div><div class=a style="justify-self:center">ab</div></div>
<div class=r><p style="margin:0 0 0 250px"><span class=a>long text here</span></p></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.a')].map((e,i)=>{const r=e.getBoundingClientRect(),p=e.closest('.r').getBoundingClientRect();return i+' '+(e.getAttribute('style')||'').slice(0,60)+' '+[r.x-p.x,r.y-p.y,r.width,r.height].map(v=>Math.round(v*10)/10)}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 left:50px 50,0,150,40
1 right:50px 0,0,150,40
2 left:50px;margin:0 20px 70,0,110,60
3 top:0;margin-left:90px 90,0,110,60
4 left:150px 150,0,60,40
5 left:10px;right:20px;width:50px;margin-left:auto 130,0,50,20
6 left:10px;right:20px;width:50px;margin-right:auto 10,0,50,20
7 left:10px;right:20px;width:50px;margin:0 auto 0 5px 15,0,50,20
8 left:10px;right:20px;width:50px;margin:0 5px 0 auto 125,0,50,20
9 left:10px;right:20px;width:300px;margin:0 auto 10,0,300,20
10 top:10px;bottom:20px;height:30px;margin-top:auto 0,50,8.9,30
11 top:10px;bottom:20px;height:30px;margin:auto 0 5px 0,45,8.9,30
12 top:10px;bottom:20px;height:300px;margin:auto 0 0,-105,8.9,300
13 inset:0;width:fit-content;height:fit-content;margin:auto 87.1,40,25.8,20
14 inset:10px;max-width:50px;max-height:30px;margin:auto 75,35,50,30
15 inset:10px;max-width:50px;margin-left:auto 140,10,50,80
16 inset:0;min-width:250px;margin:0 10px 10,0,250,100
17 left:0;right:0;margin:0 10px;aspect-ratio:2 10,0,180,90
18 top:0;bottom:0;margin:10px 0;aspect-ratio:1 0,10,80,80
19 inset:10px;margin:5px;box-sizing:border-box;padding:5px;bord 15,15,170,70
20 inset:0;margin:-10px -10,-10,220,120
21 inset:60px 120px;margin:30px 60px 180,90,0,0
22 left:0;right:0;margin:0 10px 10,0,14.9,26
23 left:0;right:0;top:0;bottom:0;margin:10px 10,10,180,80
24 left:0;right:0;margin:0 10px;display:flex 10,0,180,20
25 left:150px;white-space:nowrap 150,0,97,20
26 left:150px 150,0,50,60
27 right:-20px;max-width:100px 120,0,100,40
28  90,0,110,60
29  90,0,110,60
30 inset:10px;place-self:center 87.1,40,25.8,20
31 inset:10px;align-self:end;justify-self:end;width:30px;height 160,70,30,20
32 inset:10px;justify-self:start 10,10,17.8,80
33 inset:10px;align-self:center 10,40,180,20
34 inset:10px;max-height:50% 10,10,180,50
35 inset:10px;max-height:50%;max-width:50%;margin:auto 50,25,100,50
36 inset:10px;height:50%;width:50%;margin:auto 0 0 auto 90,40,100,50
37 inset:10px;align-self:stretch;justify-self:stretch 10,10,180,80
38 left:10px;justify-self:center;width:30px 10,0,30,20
39 left:40px 40,0,160,80
40 left:40px;right:30px;margin:0 5px 45,0,120,60
41 inset:0;margin:auto;width:20px;height:20px 90,40,20,20
42 left:120% 240,0,30.3,40
43 left:50%;transform:translateX(-50%) 50,0,100,80
44 left:0;right:0;margin:0 10px 10,0,180,21
45 left:150px;width:fit-content 150,0,50,60
46 left:150px;width:max-content 150,0,97,20
47 left:150px;min-width:80px 150,0,80,40
48 left:150px;max-width:max-content 150,0,50,60
49  0,30,200,40
50 left:0 0,40,25.8,20
51  0,0,180,40
52  20,0,180,40
53  0,0,200,40
54 justify-self:center 91.1,0,17.8,20
55  250,0,32,60)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Only the shapes of a <clipPath> count, not their paint; clip-rule, clipped clips and hidden ones
void test_svg_clip_shapes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;background:#fff}svg{display:block;float:left;width:40px;height:40px;margin:0}</style>
<svg viewBox="0 0 10 10"><defs><clipPath id="a"><path fill="none" d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#a)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="b"><path d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#b)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="c"><path opacity="0" fill-opacity="0" stroke="red" stroke-width="9" d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#c)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="d" fill="none"><path d="M0 0h5v10H0z"/></clipPath></defs><g fill="none" clip-path="url(#d)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="e"><path visibility="hidden" d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#e)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="f"><path display="none" d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#f)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="g"><path fill="none" d="M0 0h10v10H0z"/></clipPath><clipPath id="h"><path fill="none" d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#g)"><g fill="none" clip-path="url(#h)"><path fill="red" d="M0 0h10v10H0z"/></g></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="i"><path fill="none" fill-rule="evenodd" clip-rule="evenodd" d="M0 0h5v10H0zM1 1h3v8H1z"/></clipPath></defs><g clip-path="url(#i)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10" clip-rule="evenodd"><defs><clipPath id="j"><path d="M0 0h5v10H0zM1 1h3v8H1z"/></clipPath></defs><g clip-path="url(#j)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="k"><g><path d="M0 0h5v10H0z"/></g><path d="M0 0h2v10H0z"/></clipPath></defs><g clip-path="url(#k)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><path id="q" fill="none" d="M0 0h5v10H0z"/><clipPath id="l"><use href="#q"/></clipPath></defs><g clip-path="url(#l)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="n"><path d="M0 0h10v5H0z"/></clipPath><clipPath id="m" clip-path="url(#n)"><path d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#m)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="o" style="display:none"><path class="x" d="M0 0h5v10H0z"/></clipPath><style>.x{fill:none}</style></defs><g clip-path="url(#o)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="p"><path d="M0 5h5"/><line x1="0" y1="5" x2="10" y2="5" stroke="red" stroke-width="4"/></clipPath></defs><g clip-path="url(#p)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><clipPath id="r"><path opacity="0.2" d="M0 0h5v10H0z"/></clipPath></defs><g clip-path="url(#r)" opacity="0.5"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><g visibility="hidden"><clipPath id="s"><path d="M0 0h5v10H0z"/></clipPath></g></defs><g clip-path="url(#s)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg style="display:none"><defs><clipPath id="t1"><path d="M0 0h20v40H0z"/></clipPath></defs></svg><div style="display:none"><svg><defs><clipPath id="t2"><path d="M0 0h20v40H0z"/></clipPath></defs></svg></div><svg width="0" height="0" style="width:0;height:0;position:absolute"><defs><clipPath id="t3"><path fill="none" d="M0 0h5v10H0z"/></clipPath></defs></svg>
<svg viewBox="0 0 10 10"><g clip-path="url(#t1)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><g clip-path="url(#t2)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><g clip-path="url(#t3)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>
<svg viewBox="0 0 10 10"><defs><g style="display:none"><clipPath id="t4"><path d="M0 0h5v10H0z"/></clipPath></g></defs><g clip-path="url(#t4)"><path fill="red" d="M0 0h10v10H0z"/></g></svg>)_", Url::parse("https://css.test/"));
    b.render_software();
    const auto& sw = b.software_renderer();
    // Every 5 pixels of some rows: red, green, blue, white, black, ? for others
    const std::pair<int, std::string_view> rows[] = {{4, "rrrrwwwwrrrrwwwwrrrrwwwwrrrrwwwwwwwwwwwwwwwwwwwwrrrrwwwwrwwrwwwwrwwrwwwwrrwwwwwwrrrrwwwwrrrrwwwwrrrrrrrrwwwwwwww????wwwwwwwwwwwwrrrrrrrrrrrrrrrrrrrrwwwwrrrrwwwwwwwwwwww"}, {8, "rrrrwwwwrrrrwwwwrrrrwwwwrrrrwwwwwwwwwwwwwwwwwwwwrrrrwwwwrwwrwwwwrwwrwwwwrrwwwwwwrrrrwwwwrrrrwwwwrrrrrrrrwwwwwwww????wwwwwwwwwwwwrrrrrrrrrrrrrrrrrrrrwwwwrrrrwwwwwwwwwwww"}, {30, "rrrrwwwwrrrrwwwwrrrrwwwwrrrrwwwwwwwwwwwwwwwwwwwwrrrrwwwwrwwrwwwwrwwrwwwwrrwwwwwwrrrrwwwwwwwwwwwwrrrrrrrrwwwwwwww????wwwwwwwwwwwwrrrrrrrrrrrrrrrrrrrrwwwwrrrrwwwwwwwwwwww"}};
    for (const auto& [y, want] : rows) {
        std::string got;
        for (size_t i = 0; i < want.size(); ++i) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + i * 5 + 2) * 4u;
            const auto is = [&](int r, int g, int b) { return std::abs(p[0] - r) < 64 && std::abs(p[1] - g) < 64 && std::abs(p[2] - b) < 64; };
            got += want[i] == '?' ? '?' : is(255, 255, 255) ? 'w' : is(255, 0, 0) ? 'r' : is(0, 255, 0) ? 'g' : is(0, 0, 255) ? 'b' : is(0, 0, 0) ? 'k' : '-';
        }
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "  row %d\n  %s\n  %s\n", y, got.c_str(), std::string(want).c_str());
    }
}

// Percentage heights of the items of a flex box with aspect-ratio
void test_percent_in_ratio_flex() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.b{width:150px;aspect-ratio:3;display:flex}i{display:block;width:30px;height:100%}b{display:block;width:20px;height:80px}.c{flex-direction:column}</style>
<div class=b><svg width="100%" height="100%"></svg></div><div class=b><i></i></div><div class=b><i></i><b></b></div><div class=b style="align-items:center"><i style="height:40%"></i></div>
<div class="b c"><i></i></div><div class="b c"><i style="height:50%"></i><i style="flex:1"></i></div><div class="b c"><i style="height:50%"></i><b></b></div><div class=b style="max-height:30px"><i></i></div><div class=b style="min-height:70px"><i></i></div>
<div class=b style="box-sizing:border-box;padding:10px"><i></i></div><div class=b style="padding:10px"><i></i></div><div class=b style="flex-wrap:wrap"><i></i><i style="width:140px;height:50%"></i></div><div class=b style="height:20px"><i></i></div>
<div class=b><div style="height:100%"><i></i></div></div><div class=b><div><i></i></div></div><div class=b style="align-items:start"><div><i></i></div></div><div class="b c"><i style="flex:0 0 50%"></i></div><div class="b c"><div style="flex:1"><i></i></div></div>
<div class=b><i style="min-height:50%;height:auto"></i></div><div class=b style="align-items:start"><i style="min-height:50%;height:auto"></i></div><div class=b style="align-items:start"><b style="max-height:50%"></b></div><div class="b c" style="row-gap:20%"><i style="height:10px"></i><i style="height:10px"></i></div>
<div class=b style="display:inline-flex"><i></i></div><div style="display:flex;width:400px"><div class=b style="width:auto;flex:0 0 150px"><svg width="100%" height="100%"></svg></div></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.b')].map((e,i)=>[i,e.getBoundingClientRect().height,...[...e.querySelectorAll('*')].map(c=>{const r=c.getBoundingClientRect();return [r.y-e.getBoundingClientRect().y,r.width,r.height].map(x=>x.toFixed(0)).join()})].join(' ')).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 50 0,150,50
1 50 0,30,50
2 80 0,30,50 0,20,80
3 50 15,30,20
4 50 0,30,50
5 50 0,30,25 25,30,25
6 105 0,30,25 25,20,80
7 30 0,30,30
8 70 0,30,70
9 50 10,30,30
10 70 10,30,50
11 75 0,30,50 50,140,25
12 20 0,30,20
13 50 0,30,50 0,30,50
14 50 0,30,50 0,30,50
15 50 0,30,0 0,30,0
16 50 0,30,25
17 50 0,150,50 0,30,50
18 50 0,30,50
19 50 0,30,25
20 50 0,20,25
21 50 0,30,10 20,30,10
22 50 0,30,50
23 50 0,150,50)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Content 3: an element with content: url() is an image
void test_element_as_image() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.u{content:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='40' height='20'><rect width='40' height='20' fill='red'/></svg>")}</style>
<div class=u>text</div><div class=u style="width:80px"></div><div class=u style="width:80px;height:10px">x<b>y</b></div><div>a<span class=u>zz</span>b</div><div style="display:flex"><div class=u></div><p style="margin:0">t</p></div><div class=u style="position:absolute;left:300px;top:0;width:100%;max-width:100px"></div><div class=u style="float:left"></div><div class=u style="float:right;height:50px"></div><div class=u style="padding:5px;border:1px solid #00f"></div><div style="width:max-content"><i class=u></i></div><div class=u style="content:url(data:image/png,x)">alt</div><div class=u style="content:normal">norm</div><div class=u style="content:'str'">str?</div><div class=u style="content:none">none</div><button class=u>btn</button><svg class=u width=30 height=30></svg>
<div class=u style="display:grid"><i>c</i></div><div class=u style="display:none"></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.u')].map((e,i)=>{const r=e.getBoundingClientRect(),c=e.firstElementChild?.getBoundingClientRect();return [i,e.localName,r.x.toFixed(0),r.y.toFixed(0),r.width.toFixed(0),r.height.toFixed(0),c?c.width.toFixed(0):'-'].join(' ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 div 0 0 40 20 -
1 div 0 20 80 40 -
2 div 0 60 80 10 0
3 span 9 70 40 20 -
4 div 0 95 40 20 -
5 div 300 0 100 50 -
6 div 0 115 40 20 -
7 div 1180 115 100 50 -
8 div 40 115 52 32 -
9 i 0 147 40 20 -
10 div 0 172 0 0 -
11 div 0 172 1280 20 -
12 div 0 192 1280 20 -
13 div 0 212 1280 20 -
14 button 0 247 35 21 -
15 svg 35 232 30 30 -
16 div 0 268 40 20 0
17 div 0 0 0 0 -)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Images 4: a gradient has no size of its own. In ::before it fills the box, as the image of a list it is half as high as the letters
void test_gradients_as_content() {
    Browser b(1000, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:20px/30px Arial;width:900px}ul{margin:0;padding:0}.p::before{content:linear-gradient(red,blue)}.q::before{width:40px;height:20px;display:inline-block}li{list-style-image:linear-gradient(red,blue);margin-left:40px}</style>
<div class=p>a</div><div class="p q">b</div><div style="content:linear-gradient(red,blue);width:60px;height:30px">text</div>
<div style="content:linear-gradient(red,blue)">text</div><div id=c>c</div><div id=k style="position:relative">k</div><ul><li>g<li style="list-style-position:inside">h<li style="font-size:40px;line-height:60px">i</ul><ul><li id=m>m</ul>
<style>#c{color:lime}#c::before{content:"x" radial-gradient(currentcolor,blue 1em) "y";display:block;width:50px;height:25px;border:2px solid;padding:3px}#k::before{content:conic-gradient(red,blue);position:absolute;width:30px;height:30px;right:0}#m{list-style:none}#m::marker{content:"7"}</style>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div,li')].map(e=>{const r=e.getBoundingClientRect(),s=getComputedStyle(e),p=getComputedStyle(e,'::before').content;return [r.x,r.y,r.width,r.height]+' '+(p=='none'?s.content:p)+' '+s.listStyleImage}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0,0,900,60 linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) none
0,60,900,30 linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) none
0,90,60,30 linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) none
0,120,0,0 linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) none
0,120,900,65 "x" radial-gradient(rgb(0, 255, 0), rgb(0, 0, 255) 20px) "y" none
0,185,900,30 conic-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) none
40,215,860,30 normal linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255))
40,245,860,30 normal linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255))
40,275,860,60 normal linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255))
40,335,860,30 normal none)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());

    DisplayList dl;
    build_display_list(b.layout_root(), dl, false);
    std::vector<std::string> drawn;
    const auto look = [&](const std::vector<DrawCmd>& cmds) {
        for (const DrawCmd& c : cmds)
            if (c.op == DrawOp::Gradient) drawn.push_back(std::to_string(std::lround(c.rect.x)) + "," + std::to_string(std::lround(c.rect.y)) + " " + std::to_string(std::lround(c.rect.w)) + "x" + std::to_string(std::lround(c.rect.h)));
    };
    look(dl.cmds);
    for (const MovingLayer& l : dl.layers) look(l.cmds);
    std::sort(drawn.begin(), drawn.end());
    std::string all;
    for (const std::string& d : drawn) all += d + "\n";
    const std::string_view places = "0,62 40x20\n0,90 60x30\n15,301 18x18\n24,228 9x9\n40,258 9x9\n5,155 50x25\n870,185 30x30\n";
    CHECK(all == places);
    if (all != places) std::fprintf(stderr, "%s", all.c_str());
}

// Old names of properties and values (Compatibility Standard 3)
void test_standard_names() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}#u>div{outline:1px solid}</style><div id=t></div>
<div id=u><div style="display:-webkit-flex;-webkit-justify-content:center;-webkit-align-items:center;height:60px;width:200px"><i style="-webkit-order:2">a</i><b style="-webkit-flex:0 0 50px">b</b></div>
<div style="display:-webkit-inline-flex;-webkit-flex-direction:column">c<i>d</i></div><div style="-webkit-box-sizing:border-box;width:100px;padding:10px"></div><div style="width:-webkit-max-content;-webkit-padding-start:7px">two words</div>
<div style="width:-webkit-min-content;-webkit-margin-start:9px">two words</div><div style="width:-webkit-calc(10px + 20px)"></div><div style="-webkit-logical-width:33px;-webkit-padding-before:5px"></div><div style="-webkit-columns:2;width:200px;-webkit-column-gap:10px">x<br>y<br>x<br>y</div>
<div style="display:flex;display:-webkit-flex;width:100px"><i style="-webkit-flex-grow:1">z</i></div><div style="box-sizing:content-box;-webkit-box-sizing:border-box;width:50px;padding:5px"></div><div style="-webkit-box-sizing:border-box;box-sizing:content-box;width:50px;padding:5px"></div></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const T=[['display','-webkit-flex'],['display','-webkit-inline-flex'],['display','-ms-flexbox'],['display','-moz-box'],['-webkit-align-items','center'],['-webkit-flex','1 2 30px'],['-webkit-flex-flow','column wrap'],['-webkit-box-sizing','border-box'],['-webkit-border-radius','4px'],['-webkit-border-top-left-radius','4px'],['-webkit-box-shadow','1px 1px red'],['-webkit-transform','scale(2)'],['-webkit-transition-duration','2s'],['-webkit-animation-name','y'],['-webkit-background-size','10px'],['-webkit-background-clip','text'],['-webkit-filter','blur(1px)'],['-webkit-opacity','0.5'],['-webkit-clip-path','circle(5px)'],['-webkit-mask-size','10px'],['-webkit-appearance','none'],['-webkit-column-count','2'],['-webkit-margin-before','3px'],['-webkit-margin-after','3px'],['-webkit-padding-end','4px'],['-webkit-border-start','1px solid red'],['-webkit-logical-height','44px'],['-webkit-max-logical-width','44px'],['-webkit-text-fill-color','red'],['-webkit-line-clamp','2'],['width','-webkit-fit-content'],['width','-webkit-max-content'],['width','-webkit-calc(1px + 2px)'],['text-align','-webkit-auto'],['-moz-box-sizing','border-box'],['-ms-flex','1'],['-webkit-grid-gap','1px'],['word-wrap','break-word'],['grid-gap','1px'],['page-break-inside','avoid'],['-epub-word-break','break-all']];
const o=T.map(([p,v])=>{t.style.cssText='';t.style.setProperty(p,v);return p+': '+v+' | '+CSS.supports(p,v)+' | '+(CSS.supports(p,v)?t.style.cssText.split(':')[0]+' '+(t.style.getPropertyValue(p)!==''):'')});
t.style.cssText='-webkit-filter:blur(1px);-webkit-box-sizing:border-box';o.push([t.style.filter,t.style.webkitFilter,t.style.length,getComputedStyle(t).webkitBoxSizing,getComputedStyle(t).getPropertyValue('-webkit-filter'),'webkitAlignItems' in t.style].join(' '));
t.style.removeProperty('-webkit-filter');o.push(t.style.cssText);t.style.webkitTransform='none';o.push(t.style.transform+t.style.length);
for(const e of document.querySelectorAll('#u div, #u i, #u b')){const r=e.getBoundingClientRect();o.push(e.localName+' '+[r.x,r.width,r.height].map(x=>x.toFixed(0)).join())}
return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(display: -webkit-flex | true | display true
display: -webkit-inline-flex | true | display true
display: -ms-flexbox | false | 
display: -moz-box | false | 
-webkit-align-items: center | true | align-items true
-webkit-flex: 1 2 30px | true | flex true
-webkit-flex-flow: column wrap | true | flex-flow true
-webkit-box-sizing: border-box | true | box-sizing true
-webkit-border-radius: 4px | true | border-radius true
-webkit-border-top-left-radius: 4px | true | border-top-left-radius true
-webkit-box-shadow: 1px 1px red | true | box-shadow true
-webkit-transform: scale(2) | true | transform true
-webkit-transition-duration: 2s | true | transition-duration true
-webkit-animation-name: y | true | animation-name true
-webkit-background-size: 10px | true | background-size true
-webkit-background-clip: text | true | background-clip true
-webkit-filter: blur(1px) | true | filter true
-webkit-opacity: 0.5 | true | opacity true
-webkit-clip-path: circle(5px) | true | clip-path true
-webkit-mask-size: 10px | true | mask-size true
-webkit-appearance: none | true | appearance true
-webkit-column-count: 2 | true | column-count true
-webkit-margin-before: 3px | true | margin-block-start true
-webkit-margin-after: 3px | true | margin-block-end true
-webkit-padding-end: 4px | true | padding-inline-end true
-webkit-border-start: 1px solid red | true | border-inline-start true
-webkit-logical-height: 44px | true | block-size true
-webkit-max-logical-width: 44px | true | max-inline-size true
-webkit-text-fill-color: red | true | -webkit-text-fill-color true
-webkit-line-clamp: 2 | true | -webkit-line-clamp true
width: -webkit-fit-content | true | width true
width: -webkit-max-content | true | width true
width: -webkit-calc(1px + 2px) | true | width true
text-align: -webkit-auto | true | text-align true
-moz-box-sizing: border-box | false | 
-ms-flex: 1 | false | 
-webkit-grid-gap: 1px | false | 
word-wrap: break-word | true | overflow-wrap true
grid-gap: 1px | true | gap true
page-break-inside: avoid | true | break-inside true
-epub-word-break: break-all | true | word-break true
blur(1px) blur(1px) 2 border-box blur(1px) true
box-sizing: border-box;
none2
div 0,200,60
i 121,9,20
b 71,50,20
div 0,9,40
i 0,9,20
div 0,100,20
div 0,79,20
div 9,43,40
div 0,30,0
div 0,33,5
div 0,200,40
div 0,100,20
i 0,100,20
div 0,50,10
div 0,60,10)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Pictures by their height in flex boxes; the scrolled height of text areas is that of the text
void test_textarea_scroll_size() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.c{display:flex;justify-content:center;width:600px}.a{display:flex}svg{display:block}textarea{display:block;box-sizing:border-box;border:0;padding:8px 5px;font:16px/22px Arial;width:200px;resize:none}</style>
<div class=c><a class=a><svg id=s1 viewBox="0 0 295 45" style="height:45px"><path d="M0 0h9v9z"/></svg></a></div>
<div class=c><a class=a><svg id=s2 viewBox="0 0 295 45" height=45><path d="M0 0h9v9z"/></svg></a></div>
<div class=c><a class=a><svg id=s3 viewBox="0 0 295 45" style="height:45px;max-width:100%"><path d="M0 0h9v9z"/></svg></a></div>
<div class=c><a class=a><svg id=s4 viewBox="0 0 295 45" style="height:45px;width:auto;flex-shrink:0"><path d="M0 0h9v9z"/></svg></a></div>
<div class=c id=h></div>
<textarea id=t1 style="height:38px"></textarea><textarea id=t2 style="height:38px" rows=1></textarea><textarea id=t3 style="height:38px" placeholder="a b"></textarea><textarea id=t4 style="height:38px">a
b
c</textarea><textarea id=t5></textarea><textarea id=t6 style="height:20px"></textarea><textarea id=t7 style="height:38px">a
</textarea><textarea id=t8 style="height:38px" placeholder="long words that wrap in the field for sure yes"></textarea>
<div class=c><a class=a style="display:inline-flex;height:45px"><svg id=s7 viewBox="0 0 295 45" style="height:100%;object-fit:contain"><path d="M0 0h9v9z"/></svg></a></div>
<div style="display:flex;align-items:center;flex-direction:column"><a class=a style="display:inline-flex;height:45px;margin:10px 0 25px;align-items:center;justify-content:center"><svg id=s8 viewBox="0 0 295 45" style="height:100%"><path d="M0 0h9v9z"/></svg></a></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{h.innerHTML='<a class=a><svg id=s5 viewBox="0 0 295 45" style="height:45px"><path d="M0 0h9v9z"/></svg></a>';
const s=document.createElementNS('http://www.w3.org/2000/svg','svg');s.id='s6';s.setAttribute('viewBox','0 0 295 45');s.style.height='45px';const a=document.createElement('a');a.className='a';a.append(s);h.append(a);
const o=[];for(const e of document.querySelectorAll('svg')){const r=e.getBoundingClientRect();o.push(e.id+' '+[r.x,r.width,r.height])}
for(const e of document.querySelectorAll('textarea'))o.push(e.id+' '+[e.offsetHeight,e.clientHeight,e.scrollHeight]);return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(s1 152.5,295,45
s2 152.5,295,45
s3 152.5,295,45
s4 152.5,295,45
s5 5,295,45
s6 300,295,45
s7 152.5,295,45
s8 492.5,295,45
t1 38,38,38
t2 38,38,38
t3 38,38,38
t4 38,38,82
t5 60,60,60
t6 20,20,38
t7 38,38,60
t8 38,38,60)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The content width of pictures by their height
void test_picture_by_height() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}div{display:flex}span{display:block;flex:none}.a svg{height:20px;width:auto}.b svg{height:20px;width:20px}.c svg{height:100%;width:auto}.c span{height:20px}.d svg{width:auto}.e svg{height:20px}.f svg{max-height:20px;width:auto}.g svg{height:20px;max-width:100%}.h span{width:max-content}.h svg{height:20px;width:auto}.i span{width:min-content}.i svg{height:20px;width:auto}</style><div class=a><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=a><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=a><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=a><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=a><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=a><span><svg width="50px"></svg></span><i>x</i></div><div class=b><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=b><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=b><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=b><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=b><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=b><span><svg width="50px"></svg></span><i>x</i></div><div class=c><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=c><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=c><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=c><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=c><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=c><span><svg width="50px"></svg></span><i>x</i></div><div class=d><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=d><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=d><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=d><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=d><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=d><span><svg width="50px"></svg></span><i>x</i></div><div class=e><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=e><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=e><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=e><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=e><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=e><span><svg width="50px"></svg></span><i>x</i></div><div class=f><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=f><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=f><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=f><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=f><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=f><span><svg width="50px"></svg></span><i>x</i></div><div class=g><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=g><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=g><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=g><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=g><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=g><span><svg width="50px"></svg></span><i>x</i></div><div class=h><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=h><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=h><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=h><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=h><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=h><span><svg width="50px"></svg></span><i>x</i></div><div class=i><span><svg viewBox="0 0 24 24" width="50px"></svg></span><i>x</i></div><div class=i><span><svg viewBox="0 0 24 12" width="50" height="10"></svg></span><i>x</i></div><div class=i><span><svg viewBox="0 0 24 24" height="50"></svg></span><i>x</i></div><div class=i><span><svg viewBox="0 0 24 12"></svg></span><i>x</i></div><div class=i><span><svg width="50" height="10"></svg></span><i>x</i></div><div class=i><span><svg width="50px"></svg></span><i>x</i></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_(([...document.querySelectorAll('div')].map(d=>{const a=d.firstChild.getBoundingClientRect(),b=d.firstChild.firstChild.getBoundingClientRect();return d.className+' '+[a.width,b.width,b.height].map(v=>v.toFixed(0)).join()}).join('\n')).split('\n').filter((_,i)=>![21,33].includes(i)).join('\n'))_", &got, &e);
    const std::string_view want = R"_(a 20,20,20
a 100,100,20
a 20,20,20
a 40,40,20
a 100,100,20
a 50,50,20
b 20,20,20
b 20,20,20
b 20,20,20
b 20,20,20
b 20,20,20
b 20,20,20
c 20,20,20
c 100,100,20
c 20,20,20
c 40,40,20
c 100,100,20
c 50,50,20
d 50,50,50
d 50,50,10
d 50,50,50
d 50,50,10
d 50,50,150
e 50,50,20
e 50,50,20
e 20,20,20
e 40,40,20
e 50,50,20
e 50,50,20
f 20,20,20
f 50,50,10
f 20,20,20
f 50,50,10
f 50,50,20
g 50,50,20
g 50,50,20
g 20,20,20
g 40,40,20
g 50,50,20
g 50,50,20
h 20,20,20
h 100,100,20
h 20,20,20
h 40,40,20
h 100,100,20
h 50,50,20
i 20,20,20
i 100,100,20
i 20,20,20
i 40,40,20
i 100,100,20
i 50,50,20)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS 2.1 10.7: the minimum wins over the maximum, also for the width that a picture in a flex box gets by its ratio
void test_picture_minimum_wins() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}section{width:160px;height:90px;display:flex}img,svg{min-height:20px;max-height:10px}</style><section><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'/%3E"></section><section><svg width="200" height="100" viewBox="0 0 200 100"></svg></section><section><svg viewBox="0 0 200 100"></svg></section>)_", Url::parse("http://127.0.0.1:1/page"));
    b.update();
    std::string got;
    CHECK(b.js_engine().eval(R"_([...document.querySelectorAll('img, svg')].map(e => { const r = e.getBoundingClientRect(); return r.width + ',' + r.height; }).join(' '))_", &got) && got == "40,20 160,20 40,20");
}

// CSS 2.1 10.4: limits of the width and the height of pictures
void test_picture_limits() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}section{width:160px;height:90px;overflow:hidden}img,svg{vertical-align:top}.f{display:flex}.b img,.b svg{display:block}.s{float:left}.s div{float:left}.a{position:relative}.a img,.a svg{position:absolute}.g{display:grid;justify-items:start;align-items:start}</style>
<section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-height:50px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-width:50px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px;max-height:40px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px;max-height:40px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-width:50px;max-height:40px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:60px;max-height:10px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:60px;max-height:10px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-width:60px;max-height:10px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="min-width:300px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:300px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:300px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="min-height:300px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px;max-height:120px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px;max-height:120px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="min-width:300px;max-height:120px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:120px;max-width:180px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:120px;max-width:180px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="min-height:120px;max-width:180px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:210px;min-height:130px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:210px;min-height:130px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="min-width:210px;min-height:130px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50%"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50%"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-width:50%"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px;box-sizing:border-box"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:100%;max-height:50px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="width:100%;max-height:50px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="width:100%;max-height:50px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:30px;max-width:20px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="height:30px;max-width:20px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="height:30px;max-width:20px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50%"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50%"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-height:50%"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:auto;height:auto;max-width:100%;max-height:100%"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=i><svg viewBox="0 0 4 2" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;min-width:150px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;min-width:150px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="max-height:50px;min-width:150px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:20px;max-height:10px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:20px;max-height:10px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="min-height:20px;max-height:10px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:80px;max-height:10px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="width:80px;max-height:10px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="width:80px;max-height:10px"></svg></section><section class=i><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:150px;max-height:70px"></section><section class=i><svg viewBox="0 0 4 2" width="200" height="100" style="height:150px;max-height:70px"></svg></section><section class=i><svg viewBox="0 0 4 2" style="height:150px;max-height:70px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-height:50px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-width:50px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px;max-height:40px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px;max-height:40px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-width:50px;max-height:40px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:60px;max-height:10px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:60px;max-height:10px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-width:60px;max-height:10px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="min-width:300px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:300px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:300px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="min-height:300px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px;max-height:120px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px;max-height:120px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="min-width:300px;max-height:120px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:120px;max-width:180px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:120px;max-width:180px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="min-height:120px;max-width:180px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:210px;min-height:130px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:210px;min-height:130px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="min-width:210px;min-height:130px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50%"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50%"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-width:50%"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px;box-sizing:border-box"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:100%;max-height:50px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="width:100%;max-height:50px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="width:100%;max-height:50px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:30px;max-width:20px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="height:30px;max-width:20px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="height:30px;max-width:20px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50%"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50%"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-height:50%"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:auto;height:auto;max-width:100%;max-height:100%"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=b><svg viewBox="0 0 4 2" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;min-width:150px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;min-width:150px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="max-height:50px;min-width:150px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:20px;max-height:10px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:20px;max-height:10px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="min-height:20px;max-height:10px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:80px;max-height:10px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="width:80px;max-height:10px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="width:80px;max-height:10px"></svg></section><section class=b><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:150px;max-height:70px"></section><section class=b><svg viewBox="0 0 4 2" width="200" height="100" style="height:150px;max-height:70px"></svg></section><section class=b><svg viewBox="0 0 4 2" style="height:150px;max-height:70px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-height:50px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-width:50px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px;max-height:40px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px;max-height:40px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-width:50px;max-height:40px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:60px;max-height:10px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:60px;max-height:10px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-width:60px;max-height:10px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="min-width:300px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:300px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:300px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="min-height:300px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px;max-height:120px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px;max-height:120px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="min-width:300px;max-height:120px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:120px;max-width:180px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:120px;max-width:180px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="min-height:120px;max-width:180px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:210px;min-height:130px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:210px;min-height:130px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="min-width:210px;min-height:130px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50%"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50%"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-width:50%"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px;box-sizing:border-box"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:100%;max-height:50px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="width:100%;max-height:50px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="width:100%;max-height:50px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:30px;max-width:20px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="height:30px;max-width:20px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="height:30px;max-width:20px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50%"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50%"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-height:50%"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:auto;height:auto;max-width:100%;max-height:100%"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=f><svg viewBox="0 0 4 2" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;min-width:150px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;min-width:150px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="max-height:50px;min-width:150px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:20px;max-height:10px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:20px;max-height:10px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="min-height:20px;max-height:10px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:80px;max-height:10px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="width:80px;max-height:10px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="width:80px;max-height:10px"></svg></section><section class=f><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:150px;max-height:70px"></section><section class=f><svg viewBox="0 0 4 2" width="200" height="100" style="height:150px;max-height:70px"></svg></section><section class=f><svg viewBox="0 0 4 2" style="height:150px;max-height:70px"></svg></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-height:50px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-width:50px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px;max-height:40px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px;max-height:40px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-width:50px;max-height:40px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:60px;max-height:10px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:60px;max-height:10px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-width:60px;max-height:10px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="min-width:300px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:300px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:300px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="min-height:300px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px;max-height:120px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px;max-height:120px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="min-width:300px;max-height:120px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:120px;max-width:180px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:120px;max-width:180px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="min-height:120px;max-width:180px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:210px;min-height:130px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:210px;min-height:130px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="min-width:210px;min-height:130px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50%"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50%"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-width:50%"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px;box-sizing:border-box"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:100%;max-height:50px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="width:100%;max-height:50px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="width:100%;max-height:50px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:30px;max-width:20px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="height:30px;max-width:20px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="height:30px;max-width:20px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50%"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50%"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-height:50%"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:auto;height:auto;max-width:100%;max-height:100%"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;min-width:150px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;min-width:150px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="max-height:50px;min-width:150px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:20px;max-height:10px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:20px;max-height:10px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="min-height:20px;max-height:10px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:80px;max-height:10px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="width:80px;max-height:10px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="width:80px;max-height:10px"></svg></div></section><section class=s><div><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:150px;max-height:70px"></div></section><section class=s><div><svg viewBox="0 0 4 2" width="200" height="100" style="height:150px;max-height:70px"></svg></div></section><section class=s><div><svg viewBox="0 0 4 2" style="height:150px;max-height:70px"></svg></div></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-height:50px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-width:50px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px;max-height:40px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px;max-height:40px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-width:50px;max-height:40px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:60px;max-height:10px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:60px;max-height:10px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-width:60px;max-height:10px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="min-width:300px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:300px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:300px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="min-height:300px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px;max-height:120px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px;max-height:120px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="min-width:300px;max-height:120px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:120px;max-width:180px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:120px;max-width:180px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="min-height:120px;max-width:180px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:210px;min-height:130px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:210px;min-height:130px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="min-width:210px;min-height:130px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50%"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50%"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-width:50%"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px;box-sizing:border-box"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:100%;max-height:50px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="width:100%;max-height:50px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="width:100%;max-height:50px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:30px;max-width:20px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="height:30px;max-width:20px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="height:30px;max-width:20px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50%"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50%"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-height:50%"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:auto;height:auto;max-width:100%;max-height:100%"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=a><svg viewBox="0 0 4 2" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;min-width:150px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;min-width:150px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="max-height:50px;min-width:150px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:20px;max-height:10px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:20px;max-height:10px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="min-height:20px;max-height:10px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:80px;max-height:10px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="width:80px;max-height:10px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="width:80px;max-height:10px"></svg></section><section class=a><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:150px;max-height:70px"></section><section class=a><svg viewBox="0 0 4 2" width="200" height="100" style="height:150px;max-height:70px"></svg></section><section class=a><svg viewBox="0 0 4 2" style="height:150px;max-height:70px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-height:50px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-width:50px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50px;max-height:40px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50px;max-height:40px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-width:50px;max-height:40px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:60px;max-height:10px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:60px;max-height:10px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-width:60px;max-height:10px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="min-width:300px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:300px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:300px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="min-height:300px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:300px;max-height:120px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:300px;max-height:120px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="min-width:300px;max-height:120px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:120px;max-width:180px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:120px;max-width:180px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="min-height:120px;max-width:180px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-width:210px;min-height:130px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="min-width:210px;min-height:130px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="min-width:210px;min-height:130px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-width:50%"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-width:50%"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-width:50%"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px;box-sizing:border-box"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px;box-sizing:border-box"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;padding:5px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;padding:5px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-height:50px;padding:5px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:100%;max-height:50px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="width:100%;max-height:50px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="width:100%;max-height:50px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:30px;max-width:20px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="height:30px;max-width:20px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="height:30px;max-width:20px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50%"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50%"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-height:50%"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:auto;height:auto;max-width:100%;max-height:100%"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=g><svg viewBox="0 0 4 2" style="width:auto;height:auto;max-width:100%;max-height:100%"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="max-height:50px;min-width:150px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="max-height:50px;min-width:150px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="max-height:50px;min-width:150px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="min-height:20px;max-height:10px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="min-height:20px;max-height:10px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="min-height:20px;max-height:10px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="width:80px;max-height:10px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="width:80px;max-height:10px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="width:80px;max-height:10px"></svg></section><section class=g><img src="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='200' height='100'%3E%3Crect width='200' height='100' fill='red'/%3E%3C/svg%3E" style="height:150px;max-height:70px"></section><section class=g><svg viewBox="0 0 4 2" width="200" height="100" style="height:150px;max-height:70px"></svg></section><section class=g><svg viewBox="0 0 4 2" style="height:150px;max-height:70px"></svg></section>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_(([...document.querySelectorAll('section')].map((d,i)=>{const e=d.querySelector('img,svg'),a=e.getBoundingClientRect(),b=e.parentElement.getBoundingClientRect();return d.className+' '+e.localName+(i%3)+' '+[a.width,a.height,d.className=='s'?b.width:0].map(v=>v.toFixed(0)).join()+' '+e.style.cssText.replace(/ /g,'')}).join('\n')))_", &got, &e);
    const std::string_view want = R"_(i img0 100,50,0 max-height:50px;
i svg1 200,50,0 max-height:50px;
i svg2 100,50,0 max-height:50px;
i img0 50,25,0 max-width:50px;
i svg1 50,100,0 max-width:50px;
i svg2 50,25,0 max-width:50px;
i img0 50,25,0 max-width:50px;max-height:40px;
i svg1 50,40,0 max-width:50px;max-height:40px;
i svg2 50,25,0 max-width:50px;max-height:40px;
i img0 20,10,0 max-width:60px;max-height:10px;
i svg1 60,10,0 max-width:60px;max-height:10px;
i svg2 20,10,0 max-width:60px;max-height:10px;
i img0 300,150,0 min-width:300px;
i svg1 300,100,0 min-width:300px;
i svg2 300,150,0 min-width:300px;
i img0 600,300,0 min-height:300px;
i svg1 200,300,0 min-height:300px;
i svg2 600,300,0 min-height:300px;
i img0 300,120,0 min-width:300px;max-height:120px;
i svg1 300,100,0 min-width:300px;max-height:120px;
i svg2 300,120,0 min-width:300px;max-height:120px;
i img0 180,120,0 min-height:120px;max-width:180px;
i svg1 180,120,0 min-height:120px;max-width:180px;
i svg2 180,120,0 min-height:120px;max-width:180px;
i img0 260,130,0 min-width:210px;min-height:130px;
i svg1 210,130,0 min-width:210px;min-height:130px;
i svg2 260,130,0 min-width:210px;min-height:130px;
i img0 80,40,0 max-width:50%;
i svg1 80,100,0 max-width:50%;
i svg2 80,40,0 max-width:50%;
i img0 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
i svg1 200,50,0 max-height:50px;padding:5px;box-sizing:border-box;
i svg2 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
i img0 110,60,0 max-height:50px;padding:5px;
i svg1 210,60,0 max-height:50px;padding:5px;
i svg2 110,60,0 max-height:50px;padding:5px;
i img0 160,50,0 width:100%;max-height:50px;
i svg1 160,50,0 width:100%;max-height:50px;
i svg2 160,50,0 width:100%;max-height:50px;
i img0 20,30,0 height:30px;max-width:20px;
i svg1 20,30,0 height:30px;max-width:20px;
i svg2 20,30,0 height:30px;max-width:20px;
i img0 90,45,0 max-height:50%;
i svg1 200,45,0 max-height:50%;
i svg2 90,45,0 max-height:50%;
i img0 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
i svg1 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
i svg2 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
i img0 150,50,0 max-height:50px;min-width:150px;
i svg1 200,50,0 max-height:50px;min-width:150px;
i svg2 150,50,0 max-height:50px;min-width:150px;
i img0 40,20,0 min-height:20px;max-height:10px;
i svg1 200,20,0 min-height:20px;max-height:10px;
i svg2 40,20,0 min-height:20px;max-height:10px;
i img0 80,10,0 width:80px;max-height:10px;
i svg1 80,10,0 width:80px;max-height:10px;
i svg2 80,10,0 width:80px;max-height:10px;
i img0 140,70,0 height:150px;max-height:70px;
i svg1 200,70,0 height:150px;max-height:70px;
i svg2 140,70,0 height:150px;max-height:70px;
b img0 100,50,0 max-height:50px;
b svg1 200,50,0 max-height:50px;
b svg2 100,50,0 max-height:50px;
b img0 50,25,0 max-width:50px;
b svg1 50,100,0 max-width:50px;
b svg2 50,25,0 max-width:50px;
b img0 50,25,0 max-width:50px;max-height:40px;
b svg1 50,40,0 max-width:50px;max-height:40px;
b svg2 50,25,0 max-width:50px;max-height:40px;
b img0 20,10,0 max-width:60px;max-height:10px;
b svg1 60,10,0 max-width:60px;max-height:10px;
b svg2 20,10,0 max-width:60px;max-height:10px;
b img0 300,150,0 min-width:300px;
b svg1 300,100,0 min-width:300px;
b svg2 300,150,0 min-width:300px;
b img0 600,300,0 min-height:300px;
b svg1 200,300,0 min-height:300px;
b svg2 600,300,0 min-height:300px;
b img0 300,120,0 min-width:300px;max-height:120px;
b svg1 300,100,0 min-width:300px;max-height:120px;
b svg2 300,120,0 min-width:300px;max-height:120px;
b img0 180,120,0 min-height:120px;max-width:180px;
b svg1 180,120,0 min-height:120px;max-width:180px;
b svg2 180,120,0 min-height:120px;max-width:180px;
b img0 260,130,0 min-width:210px;min-height:130px;
b svg1 210,130,0 min-width:210px;min-height:130px;
b svg2 260,130,0 min-width:210px;min-height:130px;
b img0 80,40,0 max-width:50%;
b svg1 80,100,0 max-width:50%;
b svg2 80,40,0 max-width:50%;
b img0 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
b svg1 200,50,0 max-height:50px;padding:5px;box-sizing:border-box;
b svg2 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
b img0 110,60,0 max-height:50px;padding:5px;
b svg1 210,60,0 max-height:50px;padding:5px;
b svg2 110,60,0 max-height:50px;padding:5px;
b img0 160,50,0 width:100%;max-height:50px;
b svg1 160,50,0 width:100%;max-height:50px;
b svg2 160,50,0 width:100%;max-height:50px;
b img0 20,30,0 height:30px;max-width:20px;
b svg1 20,30,0 height:30px;max-width:20px;
b svg2 20,30,0 height:30px;max-width:20px;
b img0 90,45,0 max-height:50%;
b svg1 200,45,0 max-height:50%;
b svg2 90,45,0 max-height:50%;
b img0 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
b svg1 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
b svg2 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
b img0 150,50,0 max-height:50px;min-width:150px;
b svg1 200,50,0 max-height:50px;min-width:150px;
b svg2 150,50,0 max-height:50px;min-width:150px;
b img0 40,20,0 min-height:20px;max-height:10px;
b svg1 200,20,0 min-height:20px;max-height:10px;
b svg2 40,20,0 min-height:20px;max-height:10px;
b img0 80,10,0 width:80px;max-height:10px;
b svg1 80,10,0 width:80px;max-height:10px;
b svg2 80,10,0 width:80px;max-height:10px;
b img0 140,70,0 height:150px;max-height:70px;
b svg1 200,70,0 height:150px;max-height:70px;
b svg2 140,70,0 height:150px;max-height:70px;
f img0 100,50,0 max-height:50px;
f svg1 160,50,0 max-height:50px;
f svg2 100,50,0 max-height:50px;
f img0 50,90,0 max-width:50px;
f svg1 50,100,0 max-width:50px;
f svg2 50,90,0 max-width:50px;
f img0 50,40,0 max-width:50px;max-height:40px;
f svg1 50,40,0 max-width:50px;max-height:40px;
f svg2 50,40,0 max-width:50px;max-height:40px;
f img0 20,10,0 max-width:60px;max-height:10px;
f svg1 60,10,0 max-width:60px;max-height:10px;
f svg2 20,10,0 max-width:60px;max-height:10px;
f img0 300,90,0 min-width:300px;
f svg1 300,100,0 min-width:300px;
f svg2 300,90,0 min-width:300px;
f img0 600,300,0 min-height:300px;
f svg1 160,300,0 min-height:300px;
f svg2 160,300,0 min-height:300px;
f img0 300,90,0 min-width:300px;max-height:120px;
f svg1 300,100,0 min-width:300px;max-height:120px;
f svg2 300,90,0 min-width:300px;max-height:120px;
f img0 180,120,0 min-height:120px;max-width:180px;
f svg1 160,120,0 min-height:120px;max-width:180px;
f svg2 160,120,0 min-height:120px;max-width:180px;
f img0 210,130,0 min-width:210px;min-height:130px;
f svg1 210,130,0 min-width:210px;min-height:130px;
f svg2 210,130,0 min-width:210px;min-height:130px;
f img0 80,90,0 max-width:50%;
f svg1 80,100,0 max-width:50%;
f svg2 80,90,0 max-width:50%;
f img0 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
f svg1 160,50,0 max-height:50px;padding:5px;box-sizing:border-box;
f svg2 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
f img0 110,60,0 max-height:50px;padding:5px;
f svg1 160,60,0 max-height:50px;padding:5px;
f svg2 110,60,0 max-height:50px;padding:5px;
f img0 160,50,0 width:100%;max-height:50px;
f svg1 160,50,0 width:100%;max-height:50px;
f svg2 160,50,0 width:100%;max-height:50px;
f img0 20,30,0 height:30px;max-width:20px;
f svg1 20,30,0 height:30px;max-width:20px;
f svg2 20,30,0 height:30px;max-width:20px;
f img0 90,45,0 max-height:50%;
f svg1 160,45,0 max-height:50%;
f svg2 90,45,0 max-height:50%;
f img0 160,90,0 width:auto;height:auto;max-width:100%;max-height:100%;
f svg1 160,90,0 width:auto;height:auto;max-width:100%;max-height:100%;
f svg2 160,90,0 width:auto;height:auto;max-width:100%;max-height:100%;
f img0 150,50,0 max-height:50px;min-width:150px;
f svg1 160,50,0 max-height:50px;min-width:150px;
f svg2 150,50,0 max-height:50px;min-width:150px;
f img0 40,20,0 min-height:20px;max-height:10px;
f svg1 160,20,0 min-height:20px;max-height:10px;
f svg2 40,20,0 min-height:20px;max-height:10px;
f img0 80,10,0 width:80px;max-height:10px;
f svg1 80,10,0 width:80px;max-height:10px;
f svg2 80,10,0 width:80px;max-height:10px;
f img0 140,70,0 height:150px;max-height:70px;
f svg1 160,70,0 height:150px;max-height:70px;
f svg2 140,70,0 height:150px;max-height:70px;
s img0 100,50,100 max-height:50px;
s svg1 200,50,200 max-height:50px;
s svg2 0,0,0 max-height:50px;
s img0 50,25,50 max-width:50px;
s svg1 50,100,50 max-width:50px;
s svg2 0,0,0 max-width:50px;
s img0 50,25,50 max-width:50px;max-height:40px;
s svg1 50,40,50 max-width:50px;max-height:40px;
s svg2 0,0,0 max-width:50px;max-height:40px;
s img0 20,10,20 max-width:60px;max-height:10px;
s svg1 60,10,60 max-width:60px;max-height:10px;
s svg2 0,0,0 max-width:60px;max-height:10px;
s img0 300,150,300 min-width:300px;
s svg1 300,100,300 min-width:300px;
s svg2 300,150,300 min-width:300px;
s img0 600,300,600 min-height:300px;
s svg1 200,300,200 min-height:300px;
s svg2 600,300,600 min-height:300px;
s img0 300,120,300 min-width:300px;max-height:120px;
s svg1 300,100,300 min-width:300px;max-height:120px;
s svg2 300,120,300 min-width:300px;max-height:120px;
s img0 180,120,180 min-height:120px;max-width:180px;
s svg1 180,120,180 min-height:120px;max-width:180px;
s svg2 180,120,180 min-height:120px;max-width:180px;
s img0 260,130,260 min-width:210px;min-height:130px;
s svg1 210,130,210 min-width:210px;min-height:130px;
s svg2 260,130,260 min-width:210px;min-height:130px;
s img0 80,40,160 max-width:50%;
s svg1 80,100,160 max-width:50%;
s svg2 0,0,0 max-width:50%;
s img0 90,50,90 max-height:50px;padding:5px;box-sizing:border-box;
s svg1 200,50,200 max-height:50px;padding:5px;box-sizing:border-box;
s svg2 10,10,10 max-height:50px;padding:5px;box-sizing:border-box;
s img0 110,60,110 max-height:50px;padding:5px;
s svg1 210,60,210 max-height:50px;padding:5px;
s svg2 10,10,10 max-height:50px;padding:5px;
s img0 100,50,100 width:100%;max-height:50px;
s svg1 100,50,100 width:100%;max-height:50px;
s svg2 100,50,100 width:100%;max-height:50px;
s img0 20,30,20 height:30px;max-width:20px;
s svg1 20,30,20 height:30px;max-width:20px;
s svg2 20,30,20 height:30px;max-width:20px;
s img0 200,100,200 max-height:50%;
s svg1 200,100,200 max-height:50%;
s svg2 0,0,0 max-height:50%;
s img0 160,80,160 width:auto;height:auto;max-width:100%;max-height:100%;
s svg1 160,80,160 width:auto;height:auto;max-width:100%;max-height:100%;
s svg2 0,0,0 width:auto;height:auto;max-width:100%;max-height:100%;
s img0 150,50,150 max-height:50px;min-width:150px;
s svg1 200,50,200 max-height:50px;min-width:150px;
s svg2 150,50,150 max-height:50px;min-width:150px;
s img0 40,20,40 min-height:20px;max-height:10px;
s svg1 200,20,200 min-height:20px;max-height:10px;
s svg2 40,20,40 min-height:20px;max-height:10px;
s img0 80,10,80 width:80px;max-height:10px;
s svg1 80,10,80 width:80px;max-height:10px;
s svg2 80,10,80 width:80px;max-height:10px;
s img0 140,70,140 height:150px;max-height:70px;
s svg1 200,70,200 height:150px;max-height:70px;
s svg2 140,70,140 height:150px;max-height:70px;
a img0 100,50,0 max-height:50px;
a svg1 200,50,0 max-height:50px;
a svg2 100,50,0 max-height:50px;
a img0 50,25,0 max-width:50px;
a svg1 50,100,0 max-width:50px;
a svg2 50,25,0 max-width:50px;
a img0 50,25,0 max-width:50px;max-height:40px;
a svg1 50,40,0 max-width:50px;max-height:40px;
a svg2 50,25,0 max-width:50px;max-height:40px;
a img0 20,10,0 max-width:60px;max-height:10px;
a svg1 60,10,0 max-width:60px;max-height:10px;
a svg2 20,10,0 max-width:60px;max-height:10px;
a img0 300,150,0 min-width:300px;
a svg1 300,100,0 min-width:300px;
a svg2 300,150,0 min-width:300px;
a img0 600,300,0 min-height:300px;
a svg1 200,300,0 min-height:300px;
a svg2 600,300,0 min-height:300px;
a img0 300,120,0 min-width:300px;max-height:120px;
a svg1 300,100,0 min-width:300px;max-height:120px;
a svg2 300,120,0 min-width:300px;max-height:120px;
a img0 180,120,0 min-height:120px;max-width:180px;
a svg1 180,120,0 min-height:120px;max-width:180px;
a svg2 180,120,0 min-height:120px;max-width:180px;
a img0 260,130,0 min-width:210px;min-height:130px;
a svg1 210,130,0 min-width:210px;min-height:130px;
a svg2 260,130,0 min-width:210px;min-height:130px;
a img0 80,40,0 max-width:50%;
a svg1 80,100,0 max-width:50%;
a svg2 80,40,0 max-width:50%;
a img0 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
a svg1 200,50,0 max-height:50px;padding:5px;box-sizing:border-box;
a svg2 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
a img0 110,60,0 max-height:50px;padding:5px;
a svg1 210,60,0 max-height:50px;padding:5px;
a svg2 110,60,0 max-height:50px;padding:5px;
a img0 160,50,0 width:100%;max-height:50px;
a svg1 160,50,0 width:100%;max-height:50px;
a svg2 160,50,0 width:100%;max-height:50px;
a img0 20,30,0 height:30px;max-width:20px;
a svg1 20,30,0 height:30px;max-width:20px;
a svg2 20,30,0 height:30px;max-width:20px;
a img0 90,45,0 max-height:50%;
a svg1 200,45,0 max-height:50%;
a svg2 90,45,0 max-height:50%;
a img0 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
a svg1 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
a svg2 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
a img0 150,50,0 max-height:50px;min-width:150px;
a svg1 200,50,0 max-height:50px;min-width:150px;
a svg2 150,50,0 max-height:50px;min-width:150px;
a img0 40,20,0 min-height:20px;max-height:10px;
a svg1 200,20,0 min-height:20px;max-height:10px;
a svg2 40,20,0 min-height:20px;max-height:10px;
a img0 80,10,0 width:80px;max-height:10px;
a svg1 80,10,0 width:80px;max-height:10px;
a svg2 80,10,0 width:80px;max-height:10px;
a img0 140,70,0 height:150px;max-height:70px;
a svg1 200,70,0 height:150px;max-height:70px;
a svg2 140,70,0 height:150px;max-height:70px;
g img0 100,50,0 max-height:50px;
g svg1 200,50,0 max-height:50px;
g svg2 100,50,0 max-height:50px;
g img0 50,25,0 max-width:50px;
g svg1 50,100,0 max-width:50px;
g svg2 50,25,0 max-width:50px;
g img0 50,25,0 max-width:50px;max-height:40px;
g svg1 50,40,0 max-width:50px;max-height:40px;
g svg2 50,25,0 max-width:50px;max-height:40px;
g img0 20,10,0 max-width:60px;max-height:10px;
g svg1 60,10,0 max-width:60px;max-height:10px;
g svg2 20,10,0 max-width:60px;max-height:10px;
g img0 300,150,0 min-width:300px;
g svg1 300,100,0 min-width:300px;
g svg2 300,150,0 min-width:300px;
g img0 600,300,0 min-height:300px;
g svg1 200,300,0 min-height:300px;
g svg2 600,300,0 min-height:300px;
g img0 300,120,0 min-width:300px;max-height:120px;
g svg1 300,100,0 min-width:300px;max-height:120px;
g svg2 300,120,0 min-width:300px;max-height:120px;
g img0 180,120,0 min-height:120px;max-width:180px;
g svg1 180,120,0 min-height:120px;max-width:180px;
g svg2 180,120,0 min-height:120px;max-width:180px;
g img0 260,130,0 min-width:210px;min-height:130px;
g svg1 210,130,0 min-width:210px;min-height:130px;
g svg2 260,130,0 min-width:210px;min-height:130px;
g img0 80,40,0 max-width:50%;
g svg1 80,100,0 max-width:50%;
g svg2 80,40,0 max-width:50%;
g img0 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
g svg1 200,50,0 max-height:50px;padding:5px;box-sizing:border-box;
g svg2 90,50,0 max-height:50px;padding:5px;box-sizing:border-box;
g img0 110,60,0 max-height:50px;padding:5px;
g svg1 210,60,0 max-height:50px;padding:5px;
g svg2 110,60,0 max-height:50px;padding:5px;
g img0 160,50,0 width:100%;max-height:50px;
g svg1 160,50,0 width:100%;max-height:50px;
g svg2 160,50,0 width:100%;max-height:50px;
g img0 20,30,0 height:30px;max-width:20px;
g svg1 20,30,0 height:30px;max-width:20px;
g svg2 20,30,0 height:30px;max-width:20px;
g img0 100,50,0 max-height:50%;
g svg1 200,50,0 max-height:50%;
g svg2 90,45,0 max-height:50%;
g img0 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
g svg1 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
g svg2 160,80,0 width:auto;height:auto;max-width:100%;max-height:100%;
g img0 150,50,0 max-height:50px;min-width:150px;
g svg1 200,50,0 max-height:50px;min-width:150px;
g svg2 150,50,0 max-height:50px;min-width:150px;
g img0 40,20,0 min-height:20px;max-height:10px;
g svg1 200,20,0 min-height:20px;max-height:10px;
g svg2 40,20,0 min-height:20px;max-height:10px;
g img0 80,10,0 width:80px;max-height:10px;
g svg1 80,10,0 width:80px;max-height:10px;
g svg2 80,10,0 width:80px;max-height:10px;
g img0 140,70,0 height:150px;max-height:70px;
g svg1 200,70,0 height:150px;max-height:70px;
g svg2 140,70,0 height:150px;max-height:70px;)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Grid 7.3: the strings of grid-template-areas
void test_grid_area_strings() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}div{display:grid;width:300px;grid-template-columns:20px 1fr 30px;grid-template-rows:20px 30px 40px}i{grid-area:pick}b{grid-area:text}</style><div style="grid-template-areas:&quot;. . .&quot;&quot;.text.&quot;&quot;..pick pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;.pick.&quot;&quot;text text text&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text...pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&#x27;text . pick&#x27; &#x27;text . pick&#x27;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text pick&quot; &quot;pick text&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text text&quot; &quot;pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;&quot; &quot;. pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text pick&quot;&quot;text .&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:none"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text/pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;tëxt pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&#x27;text&quot;pick&#x27;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text pick pick&quot; &quot;. pick pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text text .&quot; &quot;text . .&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;... text&quot; &quot;. pick&quot;"><b>t</b><i>p</i></div><div style="grid-template-areas:&quot;text	pick&quot;"><b>t</b><i>p</i></div><div style="grid-template:&quot;.text.&quot;30px&quot;pick..&quot;/50px 60px 70px"><b>t</b><i>p</i></div><div style="grid-template:&quot;.text.&quot;30px&quot;pick. .&quot;/50px 60px 70px"><b>t</b><i>p</i></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map(d=>[...d.children].map(e=>{const r=e.getBoundingClientRect(),q=d.getBoundingClientRect();return [r.x,r.y-q.y,r.width,r.height].map(v=>v.toFixed(0)).join()}).join(' ')+' '+d.offsetHeight+' '+CSS.supports('grid-template-areas',(d.getAttribute('style').match(/areas:(.*)/)||['','none'])[1])).join('\n'))_", &got, &e);
    const std::string_view want = R"_(20,20,250,30 20,50,280,40 90 true
0,20,300,30 20,0,250,20 90 true
0,0,20,20 270,0,30,20 90 true
0,0,20,50 270,0,30,50 90 true
291,90,9,20 291,90,9,20 110 false
291,90,9,20 291,90,9,20 110 false
291,90,9,20 291,90,9,20 110 false
0,0,20,50 20,0,250,20 90 true
291,90,9,20 291,90,9,20 110 true
291,90,9,20 291,90,9,20 110 false
295,90,5,20 20,0,245,20 110 true
291,90,9,20 291,90,9,20 110 false
0,0,20,20 20,0,280,50 90 true
291,90,9,20 291,90,9,20 110 false
20,0,250,20 20,20,250,30 90 true
0,0,20,20 20,0,250,20 90 true
291,90,9,20 291,90,9,20 110 true
50,0,60,30 0,30,50,20 50 true)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Grid 8.3: a name that no line has is that of the implicit lines
void test_unknown_grid_areas() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}div{display:grid;width:300px}.c{grid-template-columns:20px 30px}i,b,u{width:10px}</style>
<div><i style="grid-area:foo">a</i><b style="grid-area:bar">b</b></div>
<div class=c><i style="grid-area:foo">a</i><b style="grid-area:bar">b</b><u>c</u></div>
<div class=c><i style="grid-column:foo">a</i><b style="grid-column:foo/span 2">b</b><u style="grid-column:1/foo">c</u></div>
<div class=c><i style="grid-column:foo 2">a</i><b style="grid-column:span 2/foo">b</b><u style="grid-row:foo">c</u></div>
<div class=c style="gap:4px"><i style="grid-column-start:foo">a</i><b style="grid-column-end:foo">b</b><u style="grid-column:foo/bar">c</u></div>
<div class=c style="grid-auto-flow:column"><i style="grid-row:foo">a</i><b>b</b><u style="grid-area:x/y">c</u></div>
<div class=c><i style="grid-column:auto/foo">a</i><b style="grid-column:foo/2">b</b><u style="grid-column:-1/foo">c</u></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map(d=>[...d.children].map(e=>{const r=e.getBoundingClientRect(),q=d.getBoundingClientRect();return [r.x,r.y-q.y].map(v=>v.toFixed(0)).join()}).join(' ')+' '+d.offsetHeight+' '+getComputedStyle(d).gridTemplateColumns).join('\n'))_", &got, &e);
    const std::string_view want = R"_(145,0 145,0 20 145px 155px
170,20 170,20 0,0 40 20px 30px 120px 130px
130,0 130,20 0,40 60 20px 30px 80px 90px 80px
210,0 20,20 0,20 40 20px 30px 80px 80px 90px
181,0 58,24 181,24 44 20px 30px 119px 119px
0,20 20,0 170,20 40 20px 30px 120px 130px
50,0 20,20 50,40 60 20px 30px 250px)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// HTML 4.11.4: what a dialog focuses, and where the focus goes back to
void test_dialog_focus() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}</style><input id=out>
<dialog id=d1><p>text</p></dialog>
<dialog id=d2><a id=no>no</a><button id=dis disabled>x</button><div style="display:none"><button>y</button></div><p tabindex=-1 id=p2>p</p><button id=b2>b</button></dialog>
<dialog id=d3><button>a</button><div><input id=i3 autofocus></div></dialog>
<dialog id=d4 autofocus><button>a</button></dialog>
<dialog id=d5><div id=h5></div><button>z</button></dialog>
<dialog id=d6 tabindex=0><button id=b6>z</button></dialog>
<dialog id=d7><div id=e7 contenteditable>q</div></dialog>
<dialog id=d8><button id=b8 autofocus style="display:none">z</button><button id=c8>z</button></dialog>
<dialog id=d9><details><summary id=s9>s</summary><button>in</button></details></dialog>
<div id=x1></div><div id=x2></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_(((()=>{const r=h5.attachShadow({mode:'open'});r.innerHTML='<i>t</i><button id=in5>s</button>';
const o=[],ev=[],A=()=>{const a=document.activeElement;return (a.id||a.localName)+(a.shadowRoot&&a.shadowRoot.activeElement?'>'+a.shadowRoot.activeElement.id:'')};
document.addEventListener('focusin',e=>ev.push('+'+e.target.id));document.addEventListener('focusout',e=>ev.push('-'+e.target.id));
for(const how of ['showModal','show']){for(let i=1;i<10;i++){const d=document.getElementById('d'+i);out.focus();ev.length=0;d[how]();const a=A();d.close();o.push(how+' '+d.id+' '+a+' '+A()+' '+ev.join())}}
out.focus();d2.showModal();out.focus();o.push('modal, outside '+A());d2.close();o.push(A());
out.blur();d2.show();o.push(A());d2.close();o.push(A());
out.focus();d2.show();out.blur();d2.close();o.push('away '+A());out.focus();d2.showModal();document.activeElement.blur();d2.close();o.push('modal away '+A());
d1.show();d1.focus();o.push('own '+A());d1.close();d2.show();d2.focus();o.push('own '+A());d2.close();
for(const [x,del,h] of [[x1,true,'<i>t</i><button id=q disabled>1</button><button id=w>2</button>'],[x2,false,'<button id=w>2</button>']]){x.attachShadow({mode:'open',delegatesFocus:del}).innerHTML=h;out.focus();x.focus();o.push('host '+A()+' '+x.matches(':focus')+' '+x.matches(':focus-within'));}
return o.join('\n')})()).split('\n').filter((_,i)=>![3,4,9,12,13].includes(i)).join('\n'))_", &got, &e);
    const std::string_view want = R"_(showModal d1 d1 out -out,+d1,-d1,+out
showModal d2 p2 out -out,+p2,-p2,+out
showModal d3 i3 out -out,+i3,-i3,+out
showModal d6 b6 out -out,+b6,-b6,+out
showModal d7 e7 out -out,+e7,-e7,+out
showModal d8 c8 out -out,+c8,-c8,+out
showModal d9 s9 out -out,+s9,-s9,+out
show d2 p2 out -out,+p2,-p2,+out
show d3 i3 out -out,+i3,-i3,+out
show d6 b6 out -out,+b6,-b6,+out
show d7 e7 out -out,+e7,-e7,+out
show d8 c8 out -out,+c8,-c8,+out
show d9 s9 out -out,+s9,-s9,+out
modal, outside p2
out
p2
p2
away out
modal away out
own d1
own d2
host x1>w true true
host out false false)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The focused element as seen from each tree; :focus and :focus-within of hosts
void test_focus_in_shadow_trees() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;height:4000px}#a:focus-within{outline:3px solid red}#a:focus{color:blue}#c:focus{color:blue}</style><x-a id=a></x-a><x-a id=c></x-a><input id=o>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[],R=(h,d,m)=>{const r=h.attachShadow({mode:m,delegatesFocus:d});r.innerHTML='<style>:host(:focus-within){width:9px;display:block}</style><p>t</p><input id=i value=v><x-b id=n></x-b>';const q=r.getElementById('n').attachShadow({mode:'open',delegatesFocus:d});q.innerHTML='<button id=b>b</button>';return [r,q]};
const [r,q]=R(a,false,'open'),[s,t]=R(c,true,'closed'),d=x=>x?x.id||x.localName:'null',S=w=>o.push([w,d(document.activeElement),d(r.activeElement),d(q.activeElement),d(s.activeElement),d(t.activeElement),[a,c,r.getElementById('n'),s.getElementById('n')].map(e=>(e.matches(':focus')?'F':'-')+(e.matches(':focus-within')?'W':'-')+(e.matches(':focus-visible')?'V':'-')).join(' '),getComputedStyle(a).width].join(' '));
S('none');r.getElementById('i').focus();S('a>i');q.getElementById('b').focus();S('a>n>b');s.getElementById('i').focus();S('c>i');t.getElementById('b').focus();S('c>n>b');
o.push(document.activeElement===c);c.blur();S('host blur');t.getElementById('b').blur();S('blur');c.focus();S('c');a.focus();S('a no');document.activeElement.blur();S('active blur');s.getElementById('n').focus();S('c>n');o.focus;document.getElementById('o').focus();S('out');return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(none body null null null null --- --- --- --- auto
a>i a i null null null FW- --- --- --- 9px
a>n>b a n b null null FW- --- FW- --- 9px
c>i c null null i null --- FW- --- --- auto
c>n>b c null null n b --- FW- --- FW- auto
true
host blur body null null null null --- --- --- --- auto
blur body null null null null --- --- --- --- auto
c c null null i null --- FW- --- --- auto
a no c null null i null --- FW- --- --- auto
active blur body null null null null --- --- --- --- auto
c>n c null null n b --- FW- --- FW- auto
out o null null null null --- --- --- --- auto)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Styles that scripts read while the page is parsed
void test_growing_document() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><html><head><meta charset=utf-8><script>var O=[];function S(w,...q){O.push(w+': '+q.map(([s,p,x])=>{const e=document.querySelector(s);return e?getComputedStyle(e,x)[p]:'-'}).join(' ')+' | '+document.styleSheets.length)}</script>
<style>body{margin:0;font:16px/20px Arial} li:last-of-type{color:red} li:nth-last-of-type(2){color:lime} li:only-of-type{color:blue} #e:empty{width:10px} #h:has(b){color:red} p+p{color:red} #n:not(:has(+p)){color:blue} ul{counter-reset:c} .r{fill:red} #s rect:last-child{fill:blue} #t>i:nth-last-of-type(1){width:7px;display:block}</style>
<script>S('head',['html','color'],['body','margin'])</script></head><body>
<ul><li id=a>a</li><script>S('one',['#a','color'])</script><li id=b>b</li><script>S('two',['#a','color'],['#b','color'])</script><li id=c>c</li></ul><script>S('three',['#a','color'],['#b','color'],['#c','color'])</script>
<div id=e><script>S('empty?',['#e','width'])</script></div><div id=h>t<script>S('has',['#h','color'])</script><b>x</b><script>S('has b',['#h','color'])</script></div>
<p id=n>n</p><script>S('next',['#n','color'])</script><p id=m>m</p><script>S('next p',['#n','color'],['#m','color'])</script>
<p id=q>q</p><p id=q2>q2</p><style>#q{color:lime}@media all{#n{width:33px}}</style><script>S('late sheet',['#q','color'],['#n','width'],['#q2','color'])</script>
<svg id=s width=20 height=20><rect id=r1 class=r width=9 height=9 fill=green /><script>S('svg',['#r1','fill'])</script><rect id=r2 class=r width=9 height=9 /><script>S('svg 2',['#r1','fill'],['#r2','fill'])</script></svg>
<style id=y>#w{width:5px}</style><script>y.sheet.insertRule('#w{height:6px}',0);y.append('#w{width:8px}');</script><div id=w></div><script>S('own rules',['#w','width'],['#w','height'])</script>
<div id=t><i>1</i><script>S('of type',['#t>i','width'])</script>text<script>S('text',['#t>i','width'])</script> more<i>2</i></div><script>S('of type 2',['#t>i','width'],['#t>i:last-child','width'])</script>
<div id=f style="display:flex;width:90px"><i style="flex:1" id=f1>x</i><script>O.push('flex '+f1.offsetWidth)</script><i style="flex:1">y</i><script>O.push('flex '+f1.offsetWidth+' '+f.children.length)</script></div>
<div id=host><template shadowrootmode=open><style>:host{width:44px;display:block}::slotted(b){color:red}</style><slot></slot></template><script>S('host',['#host','width'])</script><b id=hb>x</b><script>S('slotted',['#host','width'],['#hb','color'])</script></div>
<script>document.write('<style>#dw{color:lime}</style><u id=dw>w</u>');S('written',['#dw','color'])</script><style media="(min-width:1px)">#dw{color:red}</style>
<table><tr><td id=c1>a<script>S('cell',['#c1','display'])</script><style>td{padding:3px}</style><td id=c2>b<script>S('cells',['#c1','paddingLeft'],['#c2','paddingLeft'])</script></table>
<dialog id=d open><script>S('dialog',['#d','display'],['#d','position'])</script></dialog></body></html>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_(((()=>{S('end',['#a','color'],['#b','color'],['#c','color'],['#h','color'],['#n','color'],['#r1','fill'],['#r2','fill'],['#w','width'],['#dw','color'],['#e','width'],['#c1','paddingLeft']);return O.join('\n')})()).split('\n').filter((_,i)=>![1,2,12,13,14].includes(i)).join('\n'))_", &got, &e);
    const std::string_view want = R"_(head: rgb(0, 0, 0) - | 1
three: rgb(0, 0, 0) rgb(0, 255, 0) rgb(255, 0, 0) | 1
empty?: 1280px | 1
has: rgb(0, 0, 0) | 1
has b: rgb(255, 0, 0) | 1
next: rgb(0, 0, 255) | 1
next p: rgb(0, 0, 255) rgb(0, 0, 0) | 1
late sheet: rgb(0, 255, 0) 33px rgb(255, 0, 0) | 2
svg: rgb(255, 0, 0) | 2
svg 2: rgb(255, 0, 0) rgb(255, 0, 0) | 2
of type 2: auto 7px | 3
flex 90
flex 45 4
host: 44px | 3
slotted: 44px rgb(255, 0, 0) | 3
written: rgb(0, 255, 0) | 4
cell: table-cell | 5
cells: 3px 3px | 6
dialog: block absolute | 6
end: rgb(0, 0, 0) rgb(0, 255, 0) rgb(255, 0, 0) rgb(255, 0, 0) rgb(0, 0, 255) rgb(255, 0, 0) rgb(255, 0, 0) 8px rgb(255, 0, 0) 1280px 3px | 6)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Sizing 4: aspect-ratio with and without auto on pictures, and with which box it counts
void test_ratio_of_replaced() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.f{display:flex;height:60px;width:300px}.g{display:grid;grid-template-columns:60px 60px;width:300px}img,svg,canvas,video,iframe{border:0;vertical-align:top}.p{padding:5px;box-sizing:border-box}</style><section></section>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const I="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='40' height='20'/%3E",G='data:image/gif;base64,R0lGODlhAgABAIAAAAAAAP///yH5BAAAAAAALAAAAAACAAEAAAICBAoAOw==';const o=[],S=document.querySelector('section');
const E=[`<div></div>`,`<div class=p></div>`,`<img src="${G}">`,`<img>`,`<svg viewBox="0 0 4 1"></svg>`,`<svg width=40 height=20></svg>`,`<canvas width=40 height=20></canvas>`,`<iframe></iframe>`,`<video></video>`];
const R=['auto','2','1/2','auto 1/2','1/2 auto','0/1','1/0','2/1 1','auto auto','calc(1 + 1)/1','auto 3'],D=['width:30px','height:30px;width:auto','width:30px;max-height:20px;height:auto'];
return E.flatMap((e,i)=>R.map(r=>i+' '+r+': '+D.map(d=>{S.innerHTML=e;const n=S.firstChild;n.style.cssText=d+';aspect-ratio:'+r+(n.localName=='div'&&/^h/.test(d)?';float:left':'');const b=n.getBoundingClientRect();return [b.width,b.height].map(v=>+v.toFixed(1)).join('x')}).join(' ')+' '+CSS.supports('aspect-ratio',r))).join('\n')})())_", &got, &e);
    const std::string_view want = R"_(0 auto: 30x0 0x30 30x0 true
0 2: 30x15 60x30 30x15 true
0 1/2: 30x60 15x30 30x20 true
0 auto 1/2: 30x60 15x30 30x20 true
0 1/2 auto: 30x60 15x30 30x20 true
0 0/1: 30x0 0x30 30x0 true
0 1/0: 30x0 0x30 30x0 true
0 2/1 1: 30x0 0x30 30x0 false
0 auto auto: 30x0 0x30 30x0 false
0 calc(1 + 1)/1: 30x15 60x30 30x15 true
0 auto 3: 30x10 90x30 30x10 true
1 auto: 30x10 10x30 30x10 true
1 2: 30x15 60x30 30x15 true
1 1/2: 30x60 15x30 30x20 true
1 auto 1/2: 30x50 20x30 30x20 true
1 1/2 auto: 30x50 20x30 30x20 true
1 0/1: 30x10 10x30 30x10 true
1 1/0: 30x10 10x30 30x10 true
1 2/1 1: 30x10 10x30 30x10 false
1 auto auto: 30x10 10x30 30x10 false
1 calc(1 + 1)/1: 30x15 60x30 30x15 true
1 auto 3: 30x16.7 70x30 30x16.7 true
2 auto: 30x0 0x30 30x0 true
2 2: 30x15 60x30 30x15 true
2 1/2: 30x60 15x30 30x20 true
2 auto 1/2: 30x60 15x30 30x20 true
2 1/2 auto: 30x60 15x30 30x20 true
2 0/1: 30x0 0x30 30x0 true
2 1/0: 30x0 0x30 30x0 true
2 2/1 1: 30x0 0x30 30x0 false
2 auto auto: 30x0 0x30 30x0 false
2 calc(1 + 1)/1: 30x15 60x30 30x15 true
2 auto 3: 30x10 90x30 30x10 true
3 auto: 30x0 0x30 30x0 true
3 2: 30x15 60x30 30x15 true
3 1/2: 30x60 15x30 30x20 true
3 auto 1/2: 30x60 15x30 30x20 true
3 1/2 auto: 30x60 15x30 30x20 true
3 0/1: 30x0 0x30 30x0 true
3 1/0: 30x0 0x30 30x0 true
3 2/1 1: 30x0 0x30 30x0 false
3 auto auto: 30x0 0x30 30x0 false
3 calc(1 + 1)/1: 30x15 60x30 30x15 true
3 auto 3: 30x10 90x30 30x10 true
4 auto: 30x7.5 120x30 30x7.5 true
4 2: 30x15 60x30 30x15 true
4 1/2: 30x60 15x30 30x20 true
4 auto 1/2: 30x7.5 120x30 30x7.5 true
4 1/2 auto: 30x7.5 120x30 30x7.5 true
4 0/1: 30x7.5 120x30 30x7.5 true
4 1/0: 30x7.5 120x30 30x7.5 true
4 2/1 1: 30x7.5 120x30 30x7.5 false
4 auto auto: 30x7.5 120x30 30x7.5 false
4 calc(1 + 1)/1: 30x15 60x30 30x15 true
4 auto 3: 30x7.5 120x30 30x7.5 true
5 auto: 30x20 60x30 30x15 true
5 2: 30x20 60x30 30x15 true
5 1/2: 30x20 15x30 30x20 true
5 auto 1/2: 30x20 60x30 30x15 true
5 1/2 auto: 30x20 60x30 30x15 true
5 0/1: 30x20 60x30 30x15 true
5 1/0: 30x20 60x30 30x15 true
5 2/1 1: 30x20 60x30 30x15 false
5 auto auto: 30x20 60x30 30x15 false
5 calc(1 + 1)/1: 30x20 60x30 30x15 true
5 auto 3: 30x20 60x30 30x15 true
6 auto: 30x15 60x30 30x15 true
6 2: 30x15 60x30 30x15 true
6 1/2: 30x60 15x30 30x20 true
6 auto 1/2: 30x15 60x30 30x15 true
6 1/2 auto: 30x15 60x30 30x15 true
6 0/1: 30x15 60x30 30x15 true
6 1/0: 30x15 60x30 30x15 true
6 2/1 1: 30x15 60x30 30x15 false
6 auto auto: 30x15 60x30 30x15 false
6 calc(1 + 1)/1: 30x15 60x30 30x15 true
6 auto 3: 30x15 60x30 30x15 true
7 auto: 30x150 300x30 30x20 true
7 2: 30x15 60x30 30x15 true
7 1/2: 30x60 15x30 30x20 true
7 auto 1/2: 30x60 15x30 30x20 true
7 1/2 auto: 30x60 15x30 30x20 true
7 0/1: 30x150 300x30 30x20 true
7 1/0: 30x150 300x30 30x20 true
7 2/1 1: 30x150 300x30 30x20 false
7 auto auto: 30x150 300x30 30x20 false
7 calc(1 + 1)/1: 30x15 60x30 30x15 true
7 auto 3: 30x10 90x30 30x10 true
8 auto: 30x150 300x30 30x20 true
8 2: 30x15 60x30 30x15 true
8 1/2: 30x60 15x30 30x20 true
8 auto 1/2: 30x60 15x30 30x20 true
8 1/2 auto: 30x60 15x30 30x20 true
8 0/1: 30x150 300x30 30x20 true
8 1/0: 30x150 300x30 30x20 true
8 2/1 1: 30x150 300x30 30x20 false
8 auto auto: 30x150 300x30 30x20 false
8 calc(1 + 1)/1: 30x15 60x30 30x15 true
8 auto 3: 30x10 90x30 30x10 true)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS 2.2 17.6.1: one distance between columns, one between rows
void test_two_border_spacings() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.b{width:100px;height:60px;background:red}table{border-collapse:separate}td{padding:0;width:10px;height:10px}</style>
<div class=b id=r1 style="border-radius:50px/10px"></div><div class=b id=r2 style="border-radius:50%/20% 0"></div><div class=b id=r3 style="border-top-left-radius:40px 10px"></div>
<div id=a1 style="aspect-ratio:auto 1/2;width:30px"></div><div id=a2 style="aspect-ratio:1/2 auto;width:30px"></div><img id=a3 style="aspect-ratio:auto 1/2;width:30px"><div id=a4 style="aspect-ratio:auto;width:30px"></div><div id=a5 style="aspect-ratio:0/1;width:30px"></div>
<table id=t1 style="border-spacing:3px 7px"><tr><td><td><tr><td><td></table>
<div id=c1 style="columns:2 100px;width:300px;column-gap:0">a b c d e f g h i</div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[];for(const e of document.querySelectorAll('[id]')){const r=e.getBoundingClientRect(),c=getComputedStyle(e);o.push(e.id+' '+[r.width,r.height]+' '+c.borderTopLeftRadius+' '+c.borderTopRightRadius+' '+c.borderSpacing)}
o.push([[2,2],[10,2],[2,12],[45,1],[98,58]].map(([x,y])=>{const q=r1.getBoundingClientRect();return document.elementFromPoint(q.x+x,q.y+y)===r1}).join());return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(r1 100,60 50px 10px 50px 10px 0px
r2 100,60 50% 20% 50% 0px 0px
r3 100,60 40px 10px 0px 0px
a1 30,60 0px 0px 0px
a2 30,60 0px 0px 0px
a3 30,60 0px 0px 0px
a4 30,0 0px 0px 0px
a5 30,0 0px 0px 0px
t1 29,41 0px 0px 3px 7px
c1 300,20 0px 0px 0px
false,false,true,true,false)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// An <html> in a shadow tree is not the root: rem and :root
void test_html_in_shadow_tree() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>html{font-size:20px}body{font-size:15px}</style><x-a id=a></x-a><x-a id=b></x-a><div id=c></div><x-a id=d></x-a>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[],F=e=>{const c=getComputedStyle(e);return e.localName+' '+c.fontSize+' '+c.lineHeight+' '+c.width};
const mk=(h,css,tag,root)=>{const r=h.id!='c'?h.attachShadow({mode:'open'}):h;const x=document.createElement(tag),b=document.createElement('body'),p=document.createElement('p'),s=document.createElement('style');s.textContent=css;x.append(s,b);b.append(p);p.textContent='x';r.append(x);return [x,b,p].map(F).join(' | ')};
o.push(mk(a,'html{font-size:62.5%}p{font-size:1.8rem;line-height:2rem;width:3rem}','html'));
o.push(mk(b,'html,body{font-size:80%}p{font-size:1.8rem;width:10em}','html'));
o.push(mk(c,'#c html{font-size:50%}#c p{font-size:2rem}','html'));
o.push(mk(d,'div{font-size:62.5%}p{font-size:1.8rem}:root{color:red;font-size:3px}','div'));
document.documentElement.style.fontSize='10px';o.push(['a','b','d'].map(i=>F(document.getElementById(i).shadowRoot.querySelector('p'))).join(' | '),F(c.querySelector('p')));
o.push([a,b].map(h=>h.shadowRoot.querySelector('html').matches(':root')).join());return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(html 9.375px normal 1264px | body 9.375px normal 1248px | p 36px 40px 60px
html 12px normal 1264px | body 9.6px normal 1248px | p 36px normal 360px
html 7.5px normal 1264px | body 15px normal 1248px | p 40px normal 1248px
div 9.375px normal 1264px | body 9.375px normal 1248px | p 36px normal 1248px
p 18px 20px 30px | p 18px normal 180px | p 18px normal 1248px
p 20px normal 1248px
false,false)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Backgrounds 4.1: border-radius with two radii for each corner
void test_elliptical_radius_values() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:10px;background:#fff}i{display:inline-block;width:120px;height:60px;margin:8px;background:#06c;vertical-align:top}
.b{border:8px solid #c30}.w{border:solid #c30;border-width:2px 20px 14px 6px}.c{border-style:solid;border-width:10px;border-color:#c30 #090 #906 #c90}.o{overflow:hidden}.o b{display:block;width:200px;height:100px;background:#fc0}</style>
<i style="border-radius:50%"></i><i style="border-radius:40px/20px"></i><i style="border-radius:100% 0 0 0"></i><i style="border-radius:100% 0"></i><i style="border-radius:10px 20px 30px 40px/20px 5px"></i><i style="border-radius:60px 10px/50%"></i><br>
<i class=b style="border-radius:50%"></i><i class=b style="border-radius:40px/20px"></i><i class=w style="border-radius:30px"></i><i class=w style="border-radius:50%"></i><i class=c style="border-radius:50%/30px"></i><i class=c style="border-radius:100% 0 0 0"></i><br>
<i class=o style="border-radius:50%"><b></b></i><i class="o w" style="border-radius:50%"><b></b></i><i style="border-radius:50%;background:linear-gradient(90deg,red,blue)"></i><i style="border-radius:50%;box-shadow:0 0 0 6px #0a0"></i><i style="border-radius:60px/20px;box-shadow:4px 6px 12px #000"></i><i style="border-radius:50%;box-shadow:inset 0 0 10px 6px #000"></i><br>
<i style="border-radius:50%;outline:4px solid #c0c;outline-offset:3px"></i><i style="border-radius:50%;border:6px dashed #c30"></i><i style="border-radius:50%;border:12px double #c30"></i><i style="border-radius:calc(50% - 10px)"></i><i style="border-top-left-radius:80px 30px;border-bottom-right-radius:20% 100%"></i><i style="border-radius:2em/1em 3em"></i>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const r=[];for(const e of document.querySelectorAll('i')){const c=getComputedStyle(e);r.push(c.borderRadius+' | '+c.borderTopLeftRadius+' | '+c.borderBottomRightRadius)}
const d=document.createElement('p');document.body.append(d);for(const v of ['1px / 2px','1px 2px 3px 4px/5px','1px /','/ 1px','1px / 2px / 3px','-1px','1px 2px 3px 4px 5px','calc(10px - 20px)','auto','5%/1em']){d.style.cssText='';d.style.borderRadius=v;r.push(v+' -> '+getComputedStyle(d).borderRadius+' '+CSS.supports('border-radius',v))}
for(const v of ['1px 2px','1px / 2px','3px','1px 2px 3px']){d.style.cssText='';d.style.borderTopLeftRadius=v;r.push(v+' -> '+getComputedStyle(d).borderTopLeftRadius+' '+CSS.supports('border-top-left-radius',v))}d.remove();return r.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(50% | 50% | 50%
40px / 20px | 40px 20px | 40px 20px
100% 0px 0px | 100% | 0px
100% 0px | 100% | 100%
10px 20px 30px 40px / 20px 5px | 10px 20px | 30px 20px
60px 10px / 50% | 60px 50% | 60px 50%
50% | 50% | 50%
40px / 20px | 40px 20px | 40px 20px
30px | 30px | 30px
50% | 50% | 50%
50% / 30px | 50% 30px | 50% 30px
100% 0px 0px | 100% | 0px
50% | 50% | 50%
50% | 50% | 50%
50% | 50% | 50%
50% | 50% | 50%
60px / 20px | 60px 20px | 60px 20px
50% | 50% | 50%
50% | 50% | 50%
50% | 50% | 50%
50% | 50% | 50%
calc(50% - 10px) | calc(50% - 10px) | calc(50% - 10px)
80px 0px 20% / 30px 0px 100% | 80px 30px | 20% 100%
32px / 16px 48px | 32px 16px | 32px 16px
1px / 2px -> 1px / 2px true
1px 2px 3px 4px/5px -> 1px 2px 3px 4px / 5px true
1px / -> 0px false
/ 1px -> 0px false
1px / 2px / 3px -> 0px false
-1px -> 0px false
1px 2px 3px 4px 5px -> 0px false
calc(10px - 20px) -> 0px true
auto -> 0px false
5%/1em -> 5% / 16px true
1px 2px -> 1px 2px true
1px / 2px -> 0px false
3px -> 3px true
1px 2px 3px -> 0px false)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Backgrounds 5: values of border-image and its parts
void test_border_image_values() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const r=[],P=['border-image-source','border-image-slice','border-image-width','border-image-outset','border-image-repeat','border-image'];const d=document.createElement('p');document.body.append(d);
const t=(k,v)=>{d.style.cssText='';d.style.setProperty(k,v);const c=getComputedStyle(d);r.push(k+': '+v+' -> '+(CSS.supports(k,v)?P.map(p=>c.getPropertyValue(p)).join(' | '):'no'))};
const u='linear-gradient(red, blue)';
for(const v of [u+' 1',u+' 10% fill',u+' fill 10% 20',u+' 1 / 2',u+' 1 / 2 / 3',u+' 1 / / 3px',u+' / 2',u+' 1 round stretch','round 1 '+u,'none','1','stretch','1 / auto','1 / 10% / 1em',u+' '+u,'1 / 2 / 10%','-1','1px','fill',u+' 1 / 2 fill','1 repeat 2','1 round round round'])t('border-image',v);
for(const v of ['1 2 3 4','1 2 3 2','fill 1','1 fill 2','50% fill','1px','auto'])t('border-image-slice',v);
for(const v of ['1 2px auto 10%','-1','1 2 3 4 5','calc(10% + 2px)'])t('border-image-width',v);
for(const v of ['1 2px','10%','auto'])t('border-image-outset',v);
for(const v of ['round','space repeat','round round','foo'])t('border-image-repeat',v);
d.remove();return r.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(border-image: linear-gradient(red, blue) 1 -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 1 | 1 | 0 | stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 1 / 1 / 0 stretch
border-image: linear-gradient(red, blue) 10% fill -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 10% fill | 1 | 0 | stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 10% fill / 1 / 0 stretch
border-image: linear-gradient(red, blue) fill 10% 20 -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 10% 20 fill | 1 | 0 | stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 10% 20 fill / 1 / 0 stretch
border-image: linear-gradient(red, blue) 1 / 2 -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 1 | 2 | 0 | stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 1 / 2 / 0 stretch
border-image: linear-gradient(red, blue) 1 / 2 / 3 -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 1 | 2 | 3 | stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 1 / 2 / 3 stretch
border-image: linear-gradient(red, blue) 1 / / 3px -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 1 | 1 | 3px | stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 1 / 1 / 3px stretch
border-image: linear-gradient(red, blue) / 2 -> no
border-image: linear-gradient(red, blue) 1 round stretch -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 1 | 1 | 0 | round stretch | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 1 / 1 / 0 round stretch
border-image: round 1 linear-gradient(red, blue) -> linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 1 | 1 | 0 | round | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 1 / 1 / 0 round
border-image: none -> none | 100% | 1 | 0 | stretch | none
border-image: 1 -> none | 1 | 1 | 0 | stretch | none
border-image: stretch -> none | 100% | 1 | 0 | stretch | none
border-image: 1 / auto -> none | 1 | auto | 0 | stretch | none
border-image: 1 / 10% / 1em -> none | 1 | 10% | 16px | stretch | none
border-image: linear-gradient(red, blue) linear-gradient(red, blue) -> no
border-image: 1 / 2 / 10% -> no
border-image: -1 -> no
border-image: 1px -> no
border-image: fill -> no
border-image: linear-gradient(red, blue) 1 / 2 fill -> no
border-image: 1 repeat 2 -> no
border-image: 1 round round round -> no
border-image-slice: 1 2 3 4 -> none | 1 2 3 4 | 1 | 0 | stretch | none
border-image-slice: 1 2 3 2 -> none | 1 2 3 | 1 | 0 | stretch | none
border-image-slice: fill 1 -> none | 1 fill | 1 | 0 | stretch | none
border-image-slice: 1 fill 2 -> no
border-image-slice: 50% fill -> none | 50% fill | 1 | 0 | stretch | none
border-image-slice: 1px -> no
border-image-slice: auto -> no
border-image-width: 1 2px auto 10% -> none | 100% | 1 2px auto 10% | 0 | stretch | none
border-image-width: -1 -> no
border-image-width: 1 2 3 4 5 -> no
border-image-width: calc(10% + 2px) -> none | 100% | calc(10% + 2px) | 0 | stretch | none
border-image-outset: 1 2px -> none | 100% | 1 | 1 2px | stretch | none
border-image-outset: 10% -> no
border-image-outset: auto -> no
border-image-repeat: round -> none | 100% | 1 | 0 | round | none
border-image-repeat: space repeat -> none | 100% | 1 | 0 | space repeat | none
border-image-repeat: round round -> none | 100% | 1 | 0 | round | none
border-image-repeat: foo -> no)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Cascade 5, 2: @import into a layer, and the order of the layers
void test_import_layers() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>@layer low, high;
@import url("data:text/css,%23a{width:10px}%23b{width:10px}%23c{width:10px}%23d{width:10px}") layer(high);
@import url("data:text/css,%23a{width:20px}%23b{width:20px}@layer in{%23c{width:20px}}%23e{width:20px}") layer(low);
@import url("data:text/css,%23e{width:30px}%23f{width:30px}") layer;
@import url("data:text/css,%23g{width:40px}@import url(nothing)") layer(high.sub);
@import url("data:text/css,%23h{width:50px}%23g{width:50px}@layer low{%23i{width:50px}}");
#b{width:1px}@layer high{#d{width:2px}#i{width:2px}}@layer low{#f{width:3px}}</style><i id=a></i><i id=b></i><i id=c></i><i id=d></i><i id=e></i><i id=f></i><i id=g></i><i id=h></i><i id=i></i>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('i')].map(e=>{e.style.display='block';return e.id+' '+getComputedStyle(e).width}).join(', '))_", &got, &e);
    const std::string_view want = R"_(a 10px, b 1px, c 10px, d 2px, e 30px, f 30px, g 50px, h 50px, i 2px)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// @import and <link> in the document, in frames and in shadow trees, and the events of their elements
void test_sheets_of_all_trees() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><script>window.o=[];const T=document;T.addEventListener('load',e=>o.push('+'+e.target.id),true);T.addEventListener('error',e=>o.push('-'+e.target.id),true)</script><style id=m1>@import "data:text/css,p{color:rgb(1,2,3)}";@import "data:text/css,p{top:1px}" print;p{left:3px}</style><style id=m2></style><style id=m3 type=text/x>p{color:red}</style><style id=m4>@import "file:///none.css";</style>
<p id=p>p</p><x-a id=h1></x-a><x-a id=h2></x-a><x-a id=h3><template shadowrootmode=open><link rel=stylesheet href="data:text/css,p{color:rgb(4,5,6)}"><p>x</p></template></x-a><x-a id=h4></x-a>
<iframe id=f srcdoc="<!DOCTYPE html><script>window.seen=[];document.addEventListener('load',e=>seen.push('+'+e.target.id),true)</script><style id=s>@import 'data:text/css,p{color:rgb(7,8,9)}';p{left:4px}</style><link id=l rel=stylesheet href='data:text/css,p{top:5px}'><p id=p>p</p>"></iframe>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_(((()=>{const S=(h,t)=>h.attachShadow({mode:'open'}).innerHTML=t;S(h1,'<style>@import "data:text/css,p{color:rgb(10,11,12)}p{left:1px}";p{left:6px}</style><p>x</p>');
S(h2,'<link rel=stylesheet href="data:text/css,@import %22data:text/css,p{color:rgb(13,14,15)}%22;p{left:7px}"><link rel=stylesheet media=print href="data:text/css,p{left:8px}"><style media=print>p{left:8px}</style><p>x</p>');
S(h4,'<style>p{left:9px}</style><link rel=stylesheet href="data:text/css,p{left:10px}"><style>p{color:rgb(1,1,1)}</style><p>x</p>');
const d=f.contentDocument,s=d.createElement('style');s.id='late';s.textContent='@import "data:text/css,p{bottom:11px}";';d.body.append(s);
const k=document.createElement('style');k.id='k';k.textContent='u{}';document.head.append(k)})(),0))_", &got, &e);
    const std::string_view want = R"_(rgb(1, 2, 3) 3px auto auto
rgb(10, 11, 12) 6px auto auto
rgb(13, 14, 15) 7px auto auto
rgb(4, 5, 6) auto auto auto
rgb(1, 1, 1) 10px auto auto
rgb(7, 8, 9) 4px 5px 11px
+m1,+m2,-m4,+k
+s,+l,+late)_";
    for (int i = 0; i < 10 && got != want; ++i) {
        b.tick_frame(false, 0.05f);
        b.update();
        b.js_engine().eval(R"_(((()=>{const G=e=>{const c=e.ownerDocument.defaultView.getComputedStyle(e);return [c.color,c.left,c.top,c.bottom].join(' ')};const r=[G(p),...[h1,h2,h3,h4].map(h=>G(h.shadowRoot.querySelector('p'))),G(f.contentDocument.getElementById('p'))];
r.push(o.filter(x=>x!='+f'&&x!='-f').join(),f.contentWindow.seen.join());return r.join('\n')})()))_", &got, &e);
    }
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// What a script changes in the sheet of a <link>, or of a <style> that imports one, counts in a shadow tree as well
void test_changed_sheets_of_shadow_trees() {
    Browser b(1280, 744, true);
    b.load_html("<!DOCTYPE html><x-a id=h1></x-a><x-a id=h2></x-a>", Url::parse("https://css.test/"));
    std::string got, e;
    const auto expect = [&](const char* code, std::string_view want) {
        for (int i = 0; i < 10 && (!i || got != want); ++i) {
            b.update();
            b.js_engine().eval(code, &got, &e);
            b.tick_frame(false, 0.05f);
        }
        CHECK(got == want);
        if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
    };
    b.js_engine().eval(R"_(h1.attachShadow({mode:'open'}).innerHTML='<link rel=stylesheet href="data:text/css,p{width:3px}p{top:1px}"><p>x</p>';
h2.attachShadow({mode:'open'}).innerHTML='<style>@import "data:text/css,p{width:4px}";p{top:2px}</style><p>x</p>';
window.G=()=>[h1,h2].map(h=>{const c=getComputedStyle(h.shadowRoot.querySelector('p'));return [c.width,c.top,c.left].join()}).join(' ');window.S=h=>h.shadowRoot.styleSheets[0];0)_", &got, &e);
    expect("G()", "3px,1px,auto 4px,2px,auto");
    b.js_engine().eval("for(const h of [h1,h2]){S(h).insertRule('p{left:5px}',S(h).cssRules.length)}S(h1).deleteRule(0);S(h1).cssRules[0].style.top='7px';0", &got, &e);
    expect("G().replace(/^[\\d.]+px/,'free')", "free,7px,5px 4px,2px,5px");
    b.js_engine().eval("S(h1).disabled=S(h2).disabled=true;0", &got, &e);
    expect("G().replace(/[\\d.]+px/g,'free')", "free,auto,auto free,auto,auto");
    b.js_engine().eval("S(h1).disabled=S(h2).disabled=false;0", &got, &e);
    expect("G().replace(/^[\\d.]+px/,'free')", "free,7px,5px 4px,2px,5px");
}

// CSS Shadow Parts 1: ::part(), exportparts, the order of the trees in the cascade, and what a change restyles
void test_shadow_parts() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>x-a::part(label){color:red;width:0}x-a::part(one two){color:blue}x-a.on::part(label){color:lime}x-b::part(deep){color:green}x-a::part(label)::before{content:"z"}
x-a::part(off):first-child{color:teal}x-a::part(off).x{color:teal}x-a::part(off) b{color:teal}x-a::part(off):not(:hover){top:1px}#a::part(imp){left:2px!important;top:3px;right:4px}
.w x-a::part(label){bottom:5px}.v > x-a::part(label){bottom:6px}::part(any){top:7px}x-b{&::part(nest){top:8px}}x-b::part(deep)::part(in){top:9px}x-b::part(){top:10px}x-b::part(renamed){left:11px}x-b::part(twice){right:12px}
x-h{color:red;left:20px}x-h::before{content:"out"}@media all{x-a::part(off){bottom:13px}}:is(x-a::part(off)){bottom:14px}</style>
<div class=w><x-a id=a></x-a></div><x-b id=b></x-b><x-h id=h class="c d"></x-h><p id=q part=any>q</p>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const S=(h,t)=>{const r=h.attachShadow({mode:'open'});r.innerHTML=t;return r},o=[],G=e=>{const c=getComputedStyle(e),b=getComputedStyle(e,'::before').content;return [c.color,c.left,c.top,c.right,c.bottom,c.width,b].join(' ')};
const s=S(a,'<style>.l{color:gray;width:50px;display:block}.i{left:30px!important;top:31px}:host::part(mine){left:32px}</style><span part=off>0</span><span class=l part="label">1</span><span part="one two">2</span><span part=one>3</span><span class=i part="imp" style="right:33px;top:34px">4</span><span part="any mine">5</span>');
const t=S(b,'<style>x-c::part(in){color:purple}</style><x-c exportparts="in: deep, in:renamed,in : twice , out"></x-c><x-c></x-c><u part=nest>n</u>');for(const c of t.querySelectorAll('x-c'))S(c,'<i part=in>x</i><i part=out>y</i>');
S(h,'<style>:host(.c.d.c){color:blue;left:21px;top:22px!important}:host::before{content:"in";color:teal}:host(.c)::after{content:"after"}</style>');
const A=(w)=>{o.push('--'+w);for(const e of [...s.querySelectorAll('span'),...[...t.querySelectorAll('x-c')].map(c=>c.shadowRoot.firstChild),t.querySelector('u'),h,q])o.push((e.getAttribute('part')||e.id)+' '+G(e))};
A('start');o.push(getComputedStyle(h,'::before').color+getComputedStyle(h,'::after').content);
const l=s.querySelector('.l');const C=w=>o.push(w+' '+G(l)+' | '+G(t.querySelectorAll('x-c')[1].shadowRoot.firstChild));
a.className='on';C('class of the host');a.parentNode.className='';C('class around');a.parentNode.className='v';C('child');l.setAttribute('part','one two');C('part');l.part.remove('one');C('part less');l.removeAttribute('part');C('none');
t.querySelectorAll('x-c')[1].setAttribute('exportparts','in:deep');C('exportparts');
o.push(['x::part(a)','x::part(a b)','::part(a)','x::part()','x::part(a):hover','x::part(a)::before','x::part(a):first-child','x::part(a):empty','x::part(a).c','x::part(a) b','x::part(a)>b','x::part(a)::part(b)','x::part(a):not(:hover)','x::part(a):is(:focus)','x::part(a):not(.b)',':not(x::part(a))','x::part(a,b)','x::part(1)','x::PART(a)','x ::part(a)','x:part(a)','x::part(a):has(b)','x::part(a)::placeholder','x::part(a)[b]'].map(v=>v+' '+CSS.supports('selector('+v+')')).join('\n'));
o.push(s.querySelectorAll('x-a::part(label)').length,l.matches('::part(label)'));return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(--start
off rgb(0, 0, 0) auto 1px auto 13px auto none
label rgb(255, 0, 0) auto auto auto 5px 0px "z"
one two rgb(0, 0, 255) auto auto auto auto auto none
one rgb(0, 0, 0) auto auto auto auto auto none
imp rgb(0, 0, 0) 30px 3px 4px auto auto none
any mine rgb(0, 0, 0) 32px 7px auto auto auto none
in rgb(0, 128, 0) 11px auto 12px auto auto none
in rgb(128, 0, 128) auto auto auto auto auto none
nest rgb(0, 0, 0) auto 8px auto auto auto none
h rgb(255, 0, 0) 20px 22px auto auto auto "out"
any rgb(0, 0, 0) auto auto auto auto 1264px none
rgb(0, 128, 128)"after"
class of the host rgb(0, 255, 0) auto auto auto 5px 0px "z" | rgb(128, 0, 128) auto auto auto auto auto none
class around rgb(0, 255, 0) auto auto auto auto 0px "z" | rgb(128, 0, 128) auto auto auto auto auto none
child rgb(0, 255, 0) auto auto auto 6px 0px "z" | rgb(128, 0, 128) auto auto auto auto auto none
part rgb(0, 0, 255) auto auto auto auto 50px none | rgb(128, 0, 128) auto auto auto auto auto none
part less rgb(128, 128, 128) auto auto auto auto 50px none | rgb(128, 0, 128) auto auto auto auto auto none
none rgb(128, 128, 128) auto auto auto auto 50px none | rgb(128, 0, 128) auto auto auto auto auto none
exportparts rgb(128, 128, 128) auto auto auto auto 50px none | rgb(0, 128, 0) auto auto auto auto auto none
x::part(a) true
x::part(a b) true
::part(a) true
x::part() false
x::part(a):hover true
x::part(a)::before true
x::part(a):first-child false
x::part(a):empty false
x::part(a).c false
x::part(a) b false
x::part(a)>b false
x::part(a)::part(b) false
x::part(a):not(:hover) true
x::part(a):is(:focus) true
x::part(a):not(.b) false
:not(x::part(a)) false
x::part(a,b) false
x::part(1) false
x::PART(a) true
x ::part(a) true
x:part(a) false
x::part(a):has(b) false
x::part(a)::placeholder true
x::part(a)[b] false
0
false)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Syntax 3, 5.4: the end of a sheet closes what is open; a semicolon in parentheses or an unquoted URL ends no rule
void test_ends_of_sheets() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style id=s1>@import url(data:text/css;charset=utf-8,.a%7Bleft:1px%7D);.a{top:1px}</style><style>@import "data:text/css,.b{left:2px}"</style><style>.c{top:3px}@layer x,y</style><style>@layer y{.c{left:3px}}@layer x{.c{left:4px}}</style><style>@media (min-width:1px){.d{left:5px}</style>
<style>@import url( data:text/css;x=1,.e%7Bleft:6px%7D ) (min-width:1px);.e{top:6px}</style><style>@supports (color:red;){.f{left:7px}}.f{top:7px}</style><style>.g{left:8px;top:8px</style><style>.h{&:is(i){left:9px;top:9px</style><style>.g{bottom:1px;right:</style><i class=a></i><i class=b></i><i class=c></i><i class=d></i><i class=e></i><i class=f></i><i class=g></i><i class=h></i>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('i')].map(e=>{const c=getComputedStyle(e);return e.className+' '+c.left+' '+c.top}).join(', '))_", &got, &e);
    const std::string_view want = R"_(a 1px 1px, b 2px auto, c 3px 3px, d 5px auto, e 6px 6px, f auto 7px, g 8px 8px, h 9px 9px)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Scoping 3.5: @keyframes of a shadow tree are for the rules of that tree
void test_scoped_keyframes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>@keyframes page{to{opacity:.5}}@keyframes wide{to{width:10px}}.o{animation:in .01s forwards,wide .01s forwards}</style>
<x-a id=a></x-a><x-a id=b></x-a><div class=o id=o>o</div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const css='@keyframes in{from{opacity:0}to{opacity:.25}}@keyframes wide{to{width:20px}}:host{display:block;animation:wide .01s forwards}'+
'#s{opacity:0;animation:in .01s forwards}#s::before{content:"x";display:block;animation:wide .01s forwards}';
window.r=a.attachShadow({mode:'open'});r.innerHTML='<style>'+css+'</style><section id=s>x</section>';
window.q=document.getElementById('b').attachShadow({mode:'open'});const c=new CSSStyleSheet();c.replaceSync(css);q.adoptedStyleSheets=[c];q.innerHTML='<section id=s>x</section>'})())_", &got, &e);
    const std::string_view want = "0.25 20px 20px|0.25 20px 20px|1 10px";
    for (int i = 0; i < 10 && got != want; ++i) {
        b.tick_frame(false, 0.05f);
        b.update();
        b.js_engine().eval(R"_([r,q].map(t=>{const s=t.getElementById('s');return [getComputedStyle(s).opacity,getComputedStyle(s,'::before').width,getComputedStyle(t.host).width].join(' ')}).join('|')+'|'+
getComputedStyle(o).opacity+' '+getComputedStyle(o).width)_", &got, &e);
    }
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Scoping 3.3: the names of an animation are those of the tree of its rule (Chromium: 20 19 w for the first two, where the rule of the page wins over :host)
void test_keyframes_by_tree_of_rule() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>@keyframes w{to{width:10px}}@keyframes d{to{height:10px}}x-a{display:block;animation:w 1s paused -0.99999s linear}x-c::part(p){animation:w 1s paused -0.99999s linear,d 1s paused -0.99999s linear}</style><x-a id=a></x-a><x-a id=b></x-a><x-c id=c></x-c><x-d id=d></x-d>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const K='<style>@keyframes w{to{width:20px}}',S=(h,t)=>h.attachShadow({mode:'open'}).innerHTML=t,G=(e,p)=>{const c=getComputedStyle(e,p);return Math.round(parseFloat(c.width))+' '+Math.round(parseFloat(c.height))+' '+c.animationName};
S(a,K+'</style>x');S(b,K+':host{animation:w 1s paused -0.99999s linear}</style>x');S(c,K+'</style><div part=p>x</div>');S(d,K+':host{display:block;animation:w 1s paused -0.99999s linear,d 1s paused -0.99999s linear}</style>x');
return [G(a),G(b),G(c.shadowRoot.querySelector('div')),G(d)].join('\n')})())_", &got, &e);
    const std::string_view want = R"_(10 19 w
10 19 w
10 10 w, d
20 10 w, d)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Text 3, 8.1: children inherit the used length of text-indent, not its em
void test_inherited_text_indent() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>html{font-size:10px}body{margin:10px;font:16px/20px Arial}.a{font-size:20px;text-indent:2em}.b{text-indent:3rem}.c{text-indent:calc(1em + 1rem);font-size:20px}.d{text-indent:10%;width:200px}p{margin:0;font-size:10px;width:100px}</style><div class=a><span>x</span><p><span>y</span></p></div><div class=b><span>x</span><p><span>y</span></p></div><div class=c><span>x</span><p><span>y</span></p></div><div class=d><span>x</span><p><span>y</span></p></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('span')].map(e=>e.getBoundingClientRect().x.toFixed(1)+' '+getComputedStyle(e).textIndent).join(', '))_", &got, &e);
    const std::string_view want = R"_(50.0 40px, 50.0 40px, 40.0 30px, 40.0 30px, 40.0 30px, 40.0 30px, 30.0 10%, 20.0 10%)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// min-content, max-content and fit-content as limits of width and height, as Chromium has them
void test_limits_by_content() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;width:400px;font:16px/20px Arial}.f{display:flex}.c{display:flex;flex-direction:column}.g{display:grid}i{display:inline-block;width:50px;height:10px}</style><div id=r></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[],r=document.getElementById('r');const kinds={block:'',flex:'f',col:'c',grid:'g'},decl=[];for(const k of ['min-content','max-content','fit-content'])for(const p of ['max-width:K','min-width:K;width:10px','max-width:K;flex:1 1 0','min-width:K;flex:0 1 0','max-width:K;width:390px','max-height:K;height:200px','min-height:K;height:1px','max-width:K;float:left','max-width:K;position:absolute;left:0;right:0','max-width:K;display:flex','max-width:K;padding:0 5px;box-sizing:border-box'])decl.push(p.replace('K',k));
for(const [n,c] of Object.entries(kinds))for(const d of decl){r.innerHTML=`<div class="${c}"><div style="${d}"><i></i> <i></i></div></div>`;const b=r.firstChild.firstChild.getBoundingClientRect();const t=n+' '+d+' = '+Math.round(b.width)+'x'+Math.round(b.height);o.push(t)}r.innerHTML='';return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(block max-width:min-content = 50x40
block min-width:min-content;width:10px = 50x40
block max-width:min-content;flex:1 1 0 = 50x40
block min-width:min-content;flex:0 1 0 = 400x20
block max-width:min-content;width:390px = 50x40
block max-height:min-content;height:200px = 400x20
block min-height:min-content;height:1px = 400x20
block max-width:min-content;float:left = 50x40
block max-width:min-content;position:absolute;left:0;right:0 = 50x40
block max-width:min-content;display:flex = 100x10
block max-width:min-content;padding:0 5px;box-sizing:border-box = 60x40
block max-width:max-content = 104x20
block min-width:max-content;width:10px = 104x20
block max-width:max-content;flex:1 1 0 = 104x20
block min-width:max-content;flex:0 1 0 = 400x20
block max-width:max-content;width:390px = 104x20
block max-height:max-content;height:200px = 400x20
block min-height:max-content;height:1px = 400x20
block max-width:max-content;float:left = 104x20
block max-width:max-content;position:absolute;left:0;right:0 = 104x20
block max-width:max-content;display:flex = 100x10
block max-width:max-content;padding:0 5px;box-sizing:border-box = 114x20
block max-width:fit-content = 104x20
block min-width:fit-content;width:10px = 104x20
block max-width:fit-content;flex:1 1 0 = 104x20
block min-width:fit-content;flex:0 1 0 = 400x20
block max-width:fit-content;width:390px = 104x20
block max-height:fit-content;height:200px = 400x20
block min-height:fit-content;height:1px = 400x20
block max-width:fit-content;float:left = 104x20
block max-width:fit-content;position:absolute;left:0;right:0 = 104x20
block max-width:fit-content;display:flex = 100x10
block max-width:fit-content;padding:0 5px;box-sizing:border-box = 114x20
flex max-width:min-content = 50x40
flex min-width:min-content;width:10px = 50x40
flex max-width:min-content;flex:1 1 0 = 50x40
flex min-width:min-content;flex:0 1 0 = 50x40
flex max-width:min-content;width:390px = 50x40
flex max-height:min-content;height:200px = 104x20
flex min-height:min-content;height:1px = 104x20
flex max-width:min-content;float:left = 50x40
flex max-width:min-content;position:absolute;left:0;right:0 = 50x40
flex max-width:min-content;display:flex = 100x10
flex max-width:min-content;padding:0 5px;box-sizing:border-box = 60x40
flex max-width:max-content = 104x20
flex min-width:max-content;width:10px = 104x20
flex max-width:max-content;flex:1 1 0 = 104x20
flex min-width:max-content;flex:0 1 0 = 104x20
flex max-width:max-content;width:390px = 104x20
flex max-height:max-content;height:200px = 104x20
flex min-height:max-content;height:1px = 104x20
flex max-width:max-content;float:left = 104x20
flex max-width:max-content;position:absolute;left:0;right:0 = 104x20
flex max-width:max-content;display:flex = 100x10
flex max-width:max-content;padding:0 5px;box-sizing:border-box = 114x20
flex max-width:fit-content = 104x20
flex min-width:fit-content;width:10px = 104x20
flex max-width:fit-content;flex:1 1 0 = 104x20
flex min-width:fit-content;flex:0 1 0 = 104x20
flex max-width:fit-content;width:390px = 104x20
flex max-height:fit-content;height:200px = 104x20
flex min-height:fit-content;height:1px = 104x20
flex max-width:fit-content;float:left = 104x20
flex max-width:fit-content;position:absolute;left:0;right:0 = 104x20
flex max-width:fit-content;display:flex = 100x10
flex max-width:fit-content;padding:0 5px;box-sizing:border-box = 114x20
col max-width:min-content = 50x40
col min-width:min-content;width:10px = 50x40
col max-width:min-content;flex:1 1 0 = 50x40
col min-width:min-content;flex:0 1 0 = 400x20
col max-width:min-content;width:390px = 50x40
col max-height:min-content;height:200px = 400x20
col min-height:min-content;height:1px = 400x20
col max-width:min-content;float:left = 50x40
col max-width:min-content;position:absolute;left:0;right:0 = 50x40
col max-width:min-content;display:flex = 100x10
col max-width:min-content;padding:0 5px;box-sizing:border-box = 60x40
col max-width:max-content = 104x20
col min-width:max-content;width:10px = 104x20
col max-width:max-content;flex:1 1 0 = 104x20
col min-width:max-content;flex:0 1 0 = 400x20
col max-width:max-content;width:390px = 104x20
col max-height:max-content;height:200px = 400x20
col min-height:max-content;height:1px = 400x20
col max-width:max-content;float:left = 104x20
col max-width:max-content;position:absolute;left:0;right:0 = 104x20
col max-width:max-content;display:flex = 100x10
col max-width:max-content;padding:0 5px;box-sizing:border-box = 114x20
col max-width:fit-content = 104x20
col min-width:fit-content;width:10px = 104x20
col max-width:fit-content;flex:1 1 0 = 104x20
col min-width:fit-content;flex:0 1 0 = 400x20
col max-width:fit-content;width:390px = 104x20
col max-height:fit-content;height:200px = 400x20
col min-height:fit-content;height:1px = 400x20
col max-width:fit-content;float:left = 104x20
col max-width:fit-content;position:absolute;left:0;right:0 = 104x20
col max-width:fit-content;display:flex = 100x10
col max-width:fit-content;padding:0 5px;box-sizing:border-box = 114x20
grid max-width:min-content = 50x40
grid min-width:min-content;width:10px = 50x40
grid max-width:min-content;flex:1 1 0 = 50x40
grid min-width:min-content;flex:0 1 0 = 400x20
grid max-width:min-content;width:390px = 50x40
grid max-height:min-content;height:200px = 400x20
grid min-height:min-content;height:1px = 400x20
grid max-width:min-content;float:left = 50x40
grid max-width:min-content;position:absolute;left:0;right:0 = 50x40
grid max-width:min-content;display:flex = 100x10
grid max-width:min-content;padding:0 5px;box-sizing:border-box = 60x40
grid max-width:max-content = 104x20
grid min-width:max-content;width:10px = 104x20
grid max-width:max-content;flex:1 1 0 = 104x20
grid min-width:max-content;flex:0 1 0 = 400x20
grid max-width:max-content;width:390px = 104x20
grid max-height:max-content;height:200px = 400x20
grid min-height:max-content;height:1px = 400x20
grid max-width:max-content;float:left = 104x20
grid max-width:max-content;position:absolute;left:0;right:0 = 104x20
grid max-width:max-content;display:flex = 100x10
grid max-width:max-content;padding:0 5px;box-sizing:border-box = 114x20
grid max-width:fit-content = 104x20
grid min-width:fit-content;width:10px = 104x20
grid max-width:fit-content;flex:1 1 0 = 104x20
grid min-width:fit-content;flex:0 1 0 = 400x20
grid max-width:fit-content;width:390px = 104x20
grid max-height:fit-content;height:200px = 400x20
grid min-height:fit-content;height:1px = 400x20
grid max-width:fit-content;float:left = 104x20
grid max-width:fit-content;position:absolute;left:0;right:0 = 104x20
grid max-width:fit-content;display:flex = 100x10
grid max-width:fit-content;padding:0 5px;box-sizing:border-box = 114x20)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// fr tracks of a grid whose width comes from its content
void test_fr_grids_by_content() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;width:400px;font:16px/20px Arial}.f{display:flex}.g{display:grid}i{display:inline-block;width:100px;height:10px}</style><div id=r></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[],r=document.getElementById('r');for(const wrap of ['display:flex','display:block;float:left','display:inline-block'])for(const c of ['0fr','0.5fr','1fr','2fr','0fr 1fr','minmax(0,1fr)','minmax(0,0fr)','0fr 0fr','0.25fr 0.25fr'])for(const it of ['','min-width:0','overflow:hidden','overflow:hidden;min-width:0;padding:0 3px']){r.innerHTML=`<div style="${wrap}"><div class=g style="grid-template-columns:${c}"><div style="${it}"><i></i></div></div></div>`;const g=r.firstChild.firstChild,b=g.getBoundingClientRect(),x=g.firstChild.getBoundingClientRect();const t=[wrap,c,it,'=',b.width,x.width,getComputedStyle(g).gridTemplateColumns].join(' ');o.push(t)}
for(const c of ['0fr','1fr'])for(const it of ['','min-height:0','overflow:hidden']){r.innerHTML=`<div class=g style="grid-template-rows:${c}"><div style="${it}"><i></i></div></div>`;const t='rows '+c+' '+it+' = '+r.firstChild.offsetHeight;o.push(t)}r.innerHTML='';return o.join('\n')})())_", &got, &e);
    const std::string_view want = R"_(display:flex 0fr  = 100 100 100px
display:flex 0fr min-width:0 = 0 0 0px
display:flex 0fr overflow:hidden = 0 0 0px
display:flex 0fr overflow:hidden;min-width:0;padding:0 3px = 6 6 6px
display:flex 0.5fr  = 100 100 100px
display:flex 0.5fr min-width:0 = 50 25 25px
display:flex 0.5fr overflow:hidden = 50 25 25px
display:flex 0.5fr overflow:hidden;min-width:0;padding:0 3px = 53 26.5 26.5px
display:flex 1fr  = 100 100 100px
display:flex 1fr min-width:0 = 100 100 100px
display:flex 1fr overflow:hidden = 100 100 100px
display:flex 1fr overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:flex 2fr  = 100 100 100px
display:flex 2fr min-width:0 = 100 100 100px
display:flex 2fr overflow:hidden = 100 100 100px
display:flex 2fr overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:flex 0fr 1fr  = 200 100 100px 100px
display:flex 0fr 1fr min-width:0 = 0 0 0px 0px
display:flex 0fr 1fr overflow:hidden = 0 0 0px 0px
display:flex 0fr 1fr overflow:hidden;min-width:0;padding:0 3px = 12 6 6px 6px
display:flex minmax(0,1fr)  = 100 100 100px
display:flex minmax(0,1fr) min-width:0 = 100 100 100px
display:flex minmax(0,1fr) overflow:hidden = 100 100 100px
display:flex minmax(0,1fr) overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:flex minmax(0,0fr)  = 0 0 0px
display:flex minmax(0,0fr) min-width:0 = 0 0 0px
display:flex minmax(0,0fr) overflow:hidden = 0 0 0px
display:flex minmax(0,0fr) overflow:hidden;min-width:0;padding:0 3px = 0 6 0px
display:flex 0fr 0fr  = 100 100 100px 0px
display:flex 0fr 0fr min-width:0 = 0 0 0px 0px
display:flex 0fr 0fr overflow:hidden = 0 0 0px 0px
display:flex 0fr 0fr overflow:hidden;min-width:0;padding:0 3px = 6 6 6px 0px
display:flex 0.25fr 0.25fr  = 125 100 100px 6.25px
display:flex 0.25fr 0.25fr min-width:0 = 50 12.5 12.5px 12.5px
display:flex 0.25fr 0.25fr overflow:hidden = 50 12.5 12.5px 12.5px
display:flex 0.25fr 0.25fr overflow:hidden;min-width:0;padding:0 3px = 53 13.25 13.25px 13.25px
display:block;float:left 0fr  = 100 100 100px
display:block;float:left 0fr min-width:0 = 0 0 0px
display:block;float:left 0fr overflow:hidden = 0 0 0px
display:block;float:left 0fr overflow:hidden;min-width:0;padding:0 3px = 6 6 6px
display:block;float:left 0.5fr  = 100 100 100px
display:block;float:left 0.5fr min-width:0 = 50 25 25px
display:block;float:left 0.5fr overflow:hidden = 50 25 25px
display:block;float:left 0.5fr overflow:hidden;min-width:0;padding:0 3px = 53 26.5 26.5px
display:block;float:left 1fr  = 100 100 100px
display:block;float:left 1fr min-width:0 = 100 100 100px
display:block;float:left 1fr overflow:hidden = 100 100 100px
display:block;float:left 1fr overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:block;float:left 2fr  = 100 100 100px
display:block;float:left 2fr min-width:0 = 100 100 100px
display:block;float:left 2fr overflow:hidden = 100 100 100px
display:block;float:left 2fr overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:block;float:left 0fr 1fr  = 200 100 100px 100px
display:block;float:left 0fr 1fr min-width:0 = 0 0 0px 0px
display:block;float:left 0fr 1fr overflow:hidden = 0 0 0px 0px
display:block;float:left 0fr 1fr overflow:hidden;min-width:0;padding:0 3px = 12 6 6px 6px
display:block;float:left minmax(0,1fr)  = 100 100 100px
display:block;float:left minmax(0,1fr) min-width:0 = 100 100 100px
display:block;float:left minmax(0,1fr) overflow:hidden = 100 100 100px
display:block;float:left minmax(0,1fr) overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:block;float:left minmax(0,0fr)  = 0 0 0px
display:block;float:left minmax(0,0fr) min-width:0 = 0 0 0px
display:block;float:left minmax(0,0fr) overflow:hidden = 0 0 0px
display:block;float:left minmax(0,0fr) overflow:hidden;min-width:0;padding:0 3px = 0 6 0px
display:block;float:left 0fr 0fr  = 100 100 100px 0px
display:block;float:left 0fr 0fr min-width:0 = 0 0 0px 0px
display:block;float:left 0fr 0fr overflow:hidden = 0 0 0px 0px
display:block;float:left 0fr 0fr overflow:hidden;min-width:0;padding:0 3px = 6 6 6px 0px
display:block;float:left 0.25fr 0.25fr  = 125 100 100px 6.25px
display:block;float:left 0.25fr 0.25fr min-width:0 = 50 12.5 12.5px 12.5px
display:block;float:left 0.25fr 0.25fr overflow:hidden = 50 12.5 12.5px 12.5px
display:block;float:left 0.25fr 0.25fr overflow:hidden;min-width:0;padding:0 3px = 53 13.25 13.25px 13.25px
display:inline-block 0fr  = 100 100 100px
display:inline-block 0fr min-width:0 = 0 0 0px
display:inline-block 0fr overflow:hidden = 0 0 0px
display:inline-block 0fr overflow:hidden;min-width:0;padding:0 3px = 6 6 6px
display:inline-block 0.5fr  = 100 100 100px
display:inline-block 0.5fr min-width:0 = 50 25 25px
display:inline-block 0.5fr overflow:hidden = 50 25 25px
display:inline-block 0.5fr overflow:hidden;min-width:0;padding:0 3px = 53 26.5 26.5px
display:inline-block 1fr  = 100 100 100px
display:inline-block 1fr min-width:0 = 100 100 100px
display:inline-block 1fr overflow:hidden = 100 100 100px
display:inline-block 1fr overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:inline-block 2fr  = 100 100 100px
display:inline-block 2fr min-width:0 = 100 100 100px
display:inline-block 2fr overflow:hidden = 100 100 100px
display:inline-block 2fr overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:inline-block 0fr 1fr  = 200 100 100px 100px
display:inline-block 0fr 1fr min-width:0 = 0 0 0px 0px
display:inline-block 0fr 1fr overflow:hidden = 0 0 0px 0px
display:inline-block 0fr 1fr overflow:hidden;min-width:0;padding:0 3px = 12 6 6px 6px
display:inline-block minmax(0,1fr)  = 100 100 100px
display:inline-block minmax(0,1fr) min-width:0 = 100 100 100px
display:inline-block minmax(0,1fr) overflow:hidden = 100 100 100px
display:inline-block minmax(0,1fr) overflow:hidden;min-width:0;padding:0 3px = 106 106 106px
display:inline-block minmax(0,0fr)  = 0 0 0px
display:inline-block minmax(0,0fr) min-width:0 = 0 0 0px
display:inline-block minmax(0,0fr) overflow:hidden = 0 0 0px
display:inline-block minmax(0,0fr) overflow:hidden;min-width:0;padding:0 3px = 0 6 0px
display:inline-block 0fr 0fr  = 100 100 100px 0px
display:inline-block 0fr 0fr min-width:0 = 0 0 0px 0px
display:inline-block 0fr 0fr overflow:hidden = 0 0 0px 0px
display:inline-block 0fr 0fr overflow:hidden;min-width:0;padding:0 3px = 6 6 6px 0px
display:inline-block 0.25fr 0.25fr  = 125 100 100px 6.25px
display:inline-block 0.25fr 0.25fr min-width:0 = 50 12.5 12.5px 12.5px
display:inline-block 0.25fr 0.25fr overflow:hidden = 50 12.5 12.5px 12.5px
display:inline-block 0.25fr 0.25fr overflow:hidden;min-width:0;padding:0 3px = 53 13.25 13.25px 13.25px
rows 0fr  = 20
rows 0fr min-height:0 = 0
rows 0fr overflow:hidden = 0
rows 1fr  = 20
rows 1fr min-height:0 = 20
rows 1fr overflow:hidden = 20)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Cascade 5 2: which rules may stand before @import
void test_head_of_sheet() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>a{}@import "data:text/css,.a{left:1px}";</style><style>@layer x;@import "data:text/css,.b{left:2px}";</style><style>:foo(1){color:red}@import "data:text/css,.c{left:3px}";</style><style>@media print{}@import "data:text/css,.d{left:4px}";</style>
<style>@foo x;@import "data:text/css,.e{left:5px}";</style><style>@layer x{}@import "data:text/css,.f{left:6px}";</style><style>/*c*/@charset "x";<!-- @import "data:text/css,.g{left:7px}"; --></style><style>@foo{a{}}@import "data:text/css,.h{left:8px}";</style><style>@namespace x "y";@import "data:text/css,.i{left:9px}";</style><style>@font-face{}@import "data:text/css,.j{left:10px}";</style><style>@import "data:text/css,.k{left:11px}";@layer z;@import "data:text/css,.l{left:12px}";</style>
<i class=a></i><i class=b></i><i class=c></i><i class=d></i><i class=e></i><i class=f></i><i class=g></i><i class=h></i><i class=i></i><i class=j></i><i class=k></i><i class=l></i>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('i')].map(e=>e.className+' '+getComputedStyle(e).left).join(', '))_", &got, &e);
    const std::string_view want = R"_(a auto, b 2px, c 3px, d auto, e 5px, f auto, g 7px, h 8px, i auto, j auto, k 11px, l auto)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Multi-column 1, CSS Fragmentation 3: lists, blocks, tables and floats go on in the next column
void test_divided_columns() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.c{width:210px;column-count:2;column-gap:10px;margin-bottom:10px}ul,ol{margin:0;padding:0 0 0 20px}p{margin:10px 0}</style>
<div class=c><ul><li>a<li>b<li>c<li>d</ul></div>
<div class=c><ol><li>a<br>b<li>c<br>d<li>e<br>f</ol></div>
<div class=c><section style="background:#ddd;border:2px solid red;padding:5px"><p>a<p>b<p>c<p>d</section></div>
<div class=c><p>a<br>b<br>c<br>d<br>e<br>f<p>g</div>
<div class=c><p>a<p>b<p>c<p>d<p>e</div>
<div class=c><div><div><p>a<p>b</div><p>c</div><p>d<p>e</div>
<div class=c style="height:60px"><p>a<p>b<p>c<p>d<p>e<p>f<p>g<p>h</div>
<div class=c style="column-count:3"><div style="height:100px;background:red"></div></div>
<div class=c><div style="height:30px;background:red"></div><div style="height:70px;break-inside:avoid;background:blue"></div><div style="height:20px"></div></div>
<div class=c><p>a<h2 style="column-span:all;margin:5px 0;font-size:20px;line-height:24px">T</h2><p>b<p>c<p>d</div>
<div class=c><table cellspacing=0 cellpadding=0><tr><td>a<tr><td>b<tr><td>c<tr><td>d</table></div>
<div class=c><div style="float:left;width:30px;height:50px;background:red"></div>a<br>b<br>c<br>d<br>e<br>f</div>
<div class=c><p style="break-before:column">a<p>b<p style="break-before:column">c</div>
<div class=c><p style="break-after:avoid">a<p>b<p>c</div>
<div class=c style="column-fill:auto;height:60px"><p>a<p>b<p>c<p>d</div>
<div class=c style="max-height:50px"><p>a<p>b<p>c<p>d<p>e</div>
<div class=c><div style="display:flex"><span>a</span><span>b<br>c<br>d</span></div>x<br>y</div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.c')].map((c,n)=>{const o=c.getBoundingClientRect(),f=r=>[r.x-o.x,r.y-o.y,r.width,r.height].map(v=>+v.toFixed(1)).join(',');return n+' h'+o.height+' '+c.scrollWidth+' '+[...c.querySelectorAll('*')].filter(e=>e.localName!='br').map(e=>e.localName+':'+[...e.getClientRects()].map(f).join(' ')+(e.getClientRects().length>1?' ='+f(e.getBoundingClientRect())+' '+e.offsetHeight:'')).join('; ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 h40 210 ul:0,0,100,40 110,0,100,40 =0,0,210,40 40; li:20,0,80,20; li:20,20,80,20; li:130,0,80,20; li:130,20,80,20
1 h80 210 ol:0,0,100,80 110,0,100,40 =0,0,210,80 80; li:20,0,80,40; li:20,40,80,40; li:130,0,80,40
2 h72 210 section:0,0,100,72 110,0,100,67 =0,0,210,72 72; p:7,17,86,20; p:7,47,86,20; p:117,0,86,20; p:117,30,86,20
3 h90 210 p:0,10,100,80 110,0,100,40 =0,0,210,90 90; p:110,50,100,20
4 h80 210 p:0,10,100,20; p:0,40,100,20; p:110,0,100,20; p:110,30,100,20; p:110,60,100,20
5 h80 210 div:0,10,100,70 110,0,100,20 =0,0,210,80 80; div:0,10,100,50; p:0,10,100,20; p:0,40,100,20; p:110,0,100,20; p:110,30,100,20; p:110,60,100,20
6 h60 430 p:0,10,100,20; p:0,40,100,20; p:110,0,100,20; p:110,30,100,20; p:220,0,100,20; p:220,30,100,20; p:330,0,100,20; p:330,30,100,20
7 h33.34375 210 div:0,0,63.3,33.3 73.3,0,63.3,33.3 146.7,0,63.3,33.3 =0,0,210,33.3 33
8 h90 210 div:0,0,100,30; div:110,0,100,70; div:110,70,100,20
9 h114 210 p:0,10,100,20; h2:0,35,210,24; p:0,74,100,20; p:110,64,100,20; p:110,94,100,20
10 h40 210 table:0,0,8.9,40 110,0,8.9,40 =0,0,118.9,40 40; tbody:0,0,8.9,40 110,0,8.9,40 =0,0,118.9,40 40; tr:0,0,8.9,20; td:0,0,8.9,20; tr:0,20,8.9,20; td:0,20,8.9,20; tr:110,0,8.9,20; td:110,0,8.9,20; tr:110,20,8.9,20; td:110,20,8.9,20
11 h60 210 div:0,0,30,50
12 h70 210 p:0,10,100,20; p:0,40,100,20; p:110,10,100,20
13 h60 210 p:0,10,100,20; p:0,40,100,20; p:110,0,100,20
14 h60 210 p:0,10,100,20; p:0,40,100,20; p:110,0,100,20; p:110,30,100,20
15 h50 320 p:0,10,100,20; p:110,0,100,20; p:110,30,100,20; p:220,0,100,20; p:220,30,100,20
16 h60 210 div:0,0,100,60; span:0,0,8.9,60; span:8.9,0,8.9,60)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Elements across all columns at any depth, and what else is between two breaks
void test_column_rows() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.c{width:210px;column-count:2;column-gap:10px;margin-bottom:10px}ul,ol{margin:0;padding:0 0 0 20px}p{margin:10px 0}</style>
<div class=c dir=rtl><p>a<p>b<p>c<p>d</div>
<div class=c><div style="position:relative;padding:4px"><p>a<p>b<b style="position:absolute;right:0;bottom:0;width:10px;height:10px"></b><p>c<p>d</div></div>
<div class=c><p>a<br>b<br>c<br>d<br>e</div>
<div class=c style="orphans:1;widows:1"><p>a<br>b<br>c</div>
<div class=c><p>a<br>b<br>c</div>
<div class=c><ol style="border-left:3px solid"><li><p>a<p>b<li><p>c<p>d<li><p>e</ol></div>
<div class=c><div style="display:grid;grid-template-columns:1fr 1fr"><i>a</i><i>b</i><i>c</i><i>d</i><i>e</i><i>f</i></div></div>
<div class=c><div style="height:50px;overflow:auto;border:1px solid"></div><div style="height:50px;overflow:hidden;border:1px solid"></div><p>x</div>
<div class=c><div style="break-inside:avoid"><p>a<p>b</div><div style="break-inside:avoid"><p>c<p>d</div><div style="break-inside:avoid"><p>e<p>f</div></div>
<div class=c><p style="break-before:avoid">a<p style="break-before:avoid">b<p style="break-before:avoid">c<p>d</div>
<div class=c style="columns:60px"><p>a<p>b<p>c<p>d<p>e</div>
<div class=c><div style="padding:10px;min-height:80px;background:#ddd">a</div></div>
<div class=c><section><div style="column-span:all;height:10px"></div><p>a<p>b</section></div>
<div class=c><span style="display:inline-block;width:90px;height:30px"></span> <span style="display:inline-block;width:90px;height:30px"></span> <span style="display:inline-block;width:90px;height:30px"></span></div>
<div class=c><p style="position:relative;top:5px">a<p style="position:relative;left:3px">b<p>c</div>
<div class=c><div style="column-count:2;column-gap:0"><p>a<p>b<p>c</div><p>d</div>
<div class=c style="border:3px solid;padding:5px;min-height:90px"><p>a<p>b</div>
<div class=c style="column-fill:auto"><p>a<p>b</div>
<div class=c><div><p style="column-span:all">only</div></div>
<div class=c><p>a<p>b<u style="position:absolute;width:5px;height:5px"></u><p>c<p>d</div>
<div class=c><section style="padding:5px 0"><p>a<article style="column-span:all;margin:4px 0;height:9px"></article><p>b<p>c<article style="column-span:all;height:9px"></article></section><p>d<p>e</div>
<div class=c><section style="overflow:hidden"><div style="column-span:all;height:10px"></div><p>a</section></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.c')].map((c,n)=>{const o=c.getBoundingClientRect(),f=r=>[r.x-o.x,r.y-o.y,r.width,r.height].map(v=>+v.toFixed(1)).join(',');return n+' h'+o.height+' '+c.scrollWidth+' '+[...c.querySelectorAll('*')].filter(e=>e.localName!='br').map(e=>e.localName+':'+[...e.getClientRects()].map(f).join(' ')+(e.getClientRects().length>1?' ='+f(e.getBoundingClientRect()):'')).join('; ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 h65 210 p:110,10,100,20; p:110,40,100,20; p:0,0,100,20; p:0,30,100,20
1 h69 210 div:0,0,100,69 110,0,100,64 =0,0,210,69; p:4,14,92,20; p:4,44,92,20; b:200,54,10,10; p:114,0,92,20; p:114,30,92,20
2 h60 210 p:0,10,100,50 110,0,100,60 =0,0,210,60
3 h40 210 p:0,10,100,30 110,0,100,40 =0,0,210,40
4 h50 210 p:0,10,100,40 110,0,100,20 =0,0,210,50
5 h80 210 ol:0,10,100,70 110,0,100,80 =0,0,210,80; li:23,10,77,50; p:23,10,77,20; p:23,40,77,20; li:133,0,77,50; p:133,0,77,20; p:133,30,77,20; li:133,60,77,20; p:133,60,77,20
6 h40 210 div:0,0,100,40 110,0,100,20 =0,0,210,40; i:0,0,50,20; i:50,0,50,20; i:0,20,50,20; i:50,20,50,20; i:110,0,50,20; i:160,0,50,20
7 h82 210 div:0,0,100,52; div:110,0,100,52; p:110,62,100,20
8 h110 210 div:0,10,100,50; p:0,10,100,20; p:0,40,100,20; div:110,0,100,50; p:110,0,100,20; p:110,30,100,20; div:110,60,100,50; p:110,60,100,20; p:110,90,100,20
9 h90 210 p:0,10,100,20; p:0,40,100,20; p:0,70,100,20; p:110,0,100,20
10 h53.34375 210 p:0,10,63.3,20; p:73.3,0,63.3,20; p:73.3,30,63.3,20; p:146.7,0,63.3,20; p:146.7,30,63.3,20
11 h50 210 div:0,0,100,50 110,0,100,50 =0,0,210,50
12 h45 210 section:0,0,100,0 0,10,100,35 110,10,100,20 =0,10,210,35; div:0,0,210,10; p:0,20,100,20; p:110,10,100,20
13 h70 210 span:0,0,90,30; span:0,35,90,30; span:110,0,90,30
14 h50 213 p:0,15,100,20; p:113,0,100,20; p:110,30,100,20
15 h50 210 div:0,0,100,50; p:0,10,50,20; p:50,0,50,20; p:50,30,50,20; p:110,0,100,20
16 h106 220 p:8,18,100,20; p:118,8,100,20
17 h70 210 p:0,10,100,20; p:0,40,100,20
18 h40 210 div:0,0,100,0 0,40,100,0 =0,40,100,0; p:0,10,210,20
19 h65 210 p:0,10,100,20; p:0,40,100,20; u:8.9,40,5,5; p:110,0,100,20; p:110,30,100,20
20 h133.5 210 section:0,0,100,35 0,52,100,35 110,52,100,30 0,96,100,5 =0,0,210,101; p:0,15,100,20; article:0,39,210,9; p:0,62,100,20; p:110,52,100,20; article:0,87,210,9; p:0,111,100,20; p:110,96,100,20
21 h50 210 section:0,0,100,50; div:0,0,100,10; p:0,20,100,20)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Scrollers are not divided; orphans come before widows
void test_whole_boxes_in_columns() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.c{width:210px;column-count:2;column-gap:10px;margin-bottom:10px}p{margin:0}</style>
<div class=c><p style="overflow:hidden">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="overflow:clip">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="overflow:hidden;max-height:200px">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="overflow-x:auto">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="overflow:hidden;height:100px">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="contain:paint">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="contain:size;height:100px">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p style="transform:rotate(0)">a<br>b<br>c<br>d<br>e<br>f</p></div>
<div class=c><p>a<br>b<br>c<br>d<br>e</p><p>a<br>b<br>c</p></div>
<div class=c><p style="orphans:3;widows:3">a<br>b<br>c<br>d<br>e</p></div>
<div class=c><p style="widows:4">a<br>b<br>c<br>d<br>e</p></div>
<div class=c><p>a<br>b</p><p>c<br>d</p><p>e<br>f</p></div>
<div class=c><p style="display:table;width:100%">a<br>b<br>c<br>d</p></div>
<div class=c><p style="display:inline-block;width:100%">a<br>b<br>c<br>d</p></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.c')].map((c,n)=>{const o=c.getBoundingClientRect(),f=r=>[r.x-o.x,r.y-o.y,r.width,r.height].map(v=>+v.toFixed(1)).join(',');return n+' h'+o.height+' '+c.scrollWidth+' '+[...c.querySelectorAll('*')].filter(e=>e.localName!='br').map(e=>e.localName+':'+[...e.getClientRects()].map(f).join(' ')+(e.getClientRects().length>1?' ='+f(e.getBoundingClientRect())+' '+e.offsetHeight:'')).join('; ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 h120 210 p:0,0,100,120
1 h60 210 p:0,0,100,60 110,0,100,60 =0,0,210,60 60
2 h120 210 p:0,0,100,120
3 h120 210 p:0,0,100,120
4 h100 210 p:0,0,100,100
5 h60 210 p:0,0,100,60 110,0,100,60 =0,0,210,60 60
6 h100 210 p:0,0,100,100
7 h60 210 p:0,0,100,60 110,0,100,60 =0,0,210,60 60
8 h100 210 p:0,0,100,100; p:110,0,100,60
9 h60 210 p:0,0,100,60 110,0,100,40 =0,0,210,60 60
10 h60 210 p:0,0,100,60 110,0,100,60 =0,0,210,60 60
11 h80 210 p:0,0,100,40; p:0,40,100,40; p:110,0,100,40
12 h40 210 p:0,0,100,40 110,0,100,40 =0,0,210,40 40
13 h80 210 p:0,0,100,80)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Computed values of the break properties, and their old names
void test_break_properties() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>p{break-before:column;break-after:avoid-column;break-inside:avoid-page;column-fill:auto;orphans:3;widows:4}p b{}</style><p><b></b></p>
<p style="page-break-before:always;page-break-after:avoid;page-break-inside:avoid;orphans:0;widows:1.5"></p><p style="-webkit-column-break-before:always;-webkit-column-break-after:avoid;orphans:calc(1.6);widows:-1"></p><p style="break-before:always;break-after:foo;column-fill:none;orphans:1e1"></p><p style="all:initial"></p>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('p,b')].map(e=>{const s=getComputedStyle(e);return ['break-before','break-after','break-inside','column-fill','orphans','widows'].map(p=>s.getPropertyValue(p)).join(' ')+' | '+e.style.cssText}).join('\n')+'\n'+[['page-break-before','always'],['-webkit-column-break-before','always'],['break-before','always'],['break-before','recto'],['orphans','0'],['column-fill','balance']].map(a=>CSS.supports(...a)).join()+' '+(()=>{const e=document.createElement('p');e.style.pageBreakBefore='always';e.style.setProperty('-webkit-column-break-after','always');return e.style.cssText})())_", &got, &e);
    const std::string_view want = R"_(column avoid-column avoid-page auto 3 4 | 
auto auto auto balance 3 4 | 
page avoid avoid auto 3 4 | break-before: page; break-after: avoid; break-inside: avoid;
column avoid avoid-page auto 2 4 | break-before: column; break-after: avoid; orphans: calc(1.6);
column avoid-column avoid-page auto 3 4 | 
auto auto auto balance 2 2 | all: initial;
true,true,false,true,false,true break-before: page; break-after: column;)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Grid 6.2: percentages refer to the row, which is as high as the content asks
void test_percent_heights_in_grid() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.g{display:grid;width:200px;margin-bottom:5px}.h{height:90px}b{display:block;height:100px;width:20px}i{display:block}</style>
<div class="g h"><i style="height:50%"><b></b></i></div><div class="g h"><i style="height:100%"><b></b></i></div><div class="g h"><i style="max-height:50%"><b></b></i></div><div class="g h"><i style="min-height:100%"></i></div><div class="g h"><i style="height:100%"></i></div>
<div class="g h" style="grid-template-rows:1fr"><i style="height:100%"><b></b></i></div><div class="g h" style="grid-template-rows:minmax(0,1fr)"><i style="height:100%"><b></b></i></div><div class="g h" style="grid-template-rows:100%"><i style="height:50%"><b></b></i></div>
<div class="g h"><i style="height:100%;overflow:auto"><b></b></i></div><div class="g h" style="grid-template-rows:1fr"><i style="height:100%;overflow:auto"><b></b></i></div><div class="g h"><i><u style="display:block;height:100%"><b></b></u></i></div><div class="g h" style="align-items:start"><i style="height:50%"><b></b></i></div><div class="g h" style="align-content:start"><i style="height:50%"><b></b></i></div><div class="g"><i style="height:50%"><b></b></i></div>
<div class="g h"><i style="height:100%"><u style="display:block;height:100%"></u></i></div><div class="g h"><i style="height:50%"><u style="display:block;height:50%"><b></b></u></i></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.g')].map((d,n)=>n+' '+d.offsetHeight+' '+getComputedStyle(d).gridTemplateRows+' '+[...d.querySelectorAll('i,u')].map(e=>e.localName+(e.getBoundingClientRect().y-d.getBoundingClientRect().y)+','+e.offsetHeight).join(' ')).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 90 100px i0,50
1 90 100px i0,100
2 90 100px i0,50
3 90 90px i0,90
4 90 90px i0,90
5 90 100px i0,100
6 90 90px i0,90
7 90 90px i0,45
8 90 90px i0,90
9 90 90px i0,90
10 90 100px i0,100 u0,100
11 90 100px i0,50
12 90 100px i0,50
13 100 100px i0,50
14 90 90px i0,90 u0,90
15 90 100px i0,50 u0,25)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The baseline of a box is that of its last line, whatever stands in it
void test_line_baselines() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/24px Arial}a{display:block;width:63px;text-align:center;margin-bottom:10px}.c{display:inline-block;position:relative;width:24px;height:24px}.i{display:inline-block;width:24px;height:24px;vertical-align:middle}.l{font-size:12px;line-height:16px}</style>
<a><div class=c> <b class=i></b> </div> <div class=l>T</div></a>
<a><div class=c> <b class=i style="vertical-align:baseline"></b> </div> <div class=l>T</div></a>
<a><div class=c> <b class=i style="vertical-align:top"></b> </div> <div class=l>T</div></a>
<a><div class=c></div> <div class=l>T</div></a>
<a><div class=c>x</div> <div class=l>T</div></a>
<a><div class=c> <b class=i>x</b> </div> <div class=l>T</div></a>
<a><div class=c style="line-height:0"> <b class=i></b> </div> <div class=l>T</div></a>
<a style="line-height:0"><div class=c> <b class=i></b> </div> <div class=l>T</div></a>
<a><div class=c> <x-i class=i></x-i> </div> <div class=l>T</div></a>
<script>customElements.define('x-i',class extends HTMLElement{connectedCallback(){this.attachShadow({mode:'open'}).innerHTML='<style>:host{display:inline-block;line-height:0;overflow:hidden;font-size:0}svg{width:100%;height:100%}</style><svg viewBox="0 0 24 24"><path d="M0 0h24v24z"/></svg>'}})</script>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('a')].map((a,i)=>i+' '+a.offsetHeight+' '+[...a.querySelectorAll('*')].map(e=>{const r=e.getBoundingClientRect();return e.localName+' '+(r.y-a.getBoundingClientRect().y).toFixed(0)+' '+r.height.toFixed(0)}).join('; ')).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 40 div 0 24; b 1 24; div 24 16
1 47 div 0 24; b 0 24; div 31 16
2 40 div 0 24; b 0 24; div 24 16
3 47 div 0 24; div 31 16
4 40 div 0 24; div 24 16
5 40 div 0 24; b 1 24; div 24 16
6 41 div 1 24; b 1 24; div 25 16
7 40 div 0 24; b 0 24; div 24 16
8 40 div 0 24; x-i 1 24; div 24 16)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Align 9.1: only blocks with hidden overflow stand on their edge
void test_hidden_overflow_baselines() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/24px Arial}a{align-items:center;height:36px;width:60px;overflow:hidden;font-size:14px;line-height:20px}</style>
<div><a style="display:inline-flex"><span>S</span></a></div><div><a style="display:inline-grid"><span>S</span></a></div><div><a style="display:inline-block"><span>S</span></a></div><div><a style="display:inline-block;overflow:clip"><span>S</span></a></div><div><a style="display:inline-table"><span>S</span></a></div><div><a style="display:inline-flex"><span style="overflow:hidden">S</span></a></div><div><a style="display:inline-flex"><u style="display:inline-block;overflow:hidden;height:30px">S</u></a></div><div><a style="display:inline-block;overflow:visible"><p style="margin:0;overflow:hidden;height:30px">S</p></a></div><div><button style="overflow:hidden">S</button></div><div><a style="display:inline-block;overflow:visible"><u style="display:inline-block;overflow:hidden;height:30px">S</u></a></div>
<div><input type=checkbox style="appearance:none;padding:5px"></div><div><input type=radio style="overflow:hidden"></div>
<div><a style="display:inline-block;overflow:visible"><p style="margin:0 0 4px;overflow:hidden;height:20px">S</p></a></div><div><a style="display:inline-flex;overflow:visible;align-items:baseline"><p style="margin:0;overflow:hidden;height:30px">S</p></a></div>
<div><a style="display:inline-block;overflow:visible"><p style="margin:0">S</p><p style="margin:0;overflow:hidden;height:5px"></p></a></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map((d,n)=>n+' '+d.offsetHeight+' '+(d.firstChild.getBoundingClientRect().y-d.getBoundingClientRect().y)).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 36 0
1 36 0
2 43 0
3 38 2
4 38 2
5 36 0
6 36 0
7 37 0
8 24 2
9 37 0
10 24 4
11 24 4
12 36 0
13 38 2
14 36 0)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// A check box in the way of the system has neither padding nor borders
void test_check_box_sizes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px monospace}div{margin:2px 0}</style>
<div><input type=radio style="padding:5px 7px"></div><div><input type=checkbox style="padding:5px 7px"></div><div><input type=checkbox style="padding:5px 7px;width:30px;height:20px"></div><div><input type=checkbox style="padding:5px 7px;box-sizing:content-box"></div><div><input type=checkbox style="border:4px solid red"></div><div><input type=checkbox style="padding:5px;min-height:25px;min-width:18px"></div><div style="display:flex"><input type=checkbox style="padding:5px 7px"></div><div style="display:grid"><input type=radio style="padding:5px 7px"></div><div><input type=checkbox style="padding:5px 7px;appearance:none;background:red"></div><div><input type=checkbox style="padding:20px"></div><div><input type=checkbox style="padding:5px;height:4px;width:50%"></div><div><input type=checkbox style="padding:5px;float:left"></div><div style="clear:both"><input type=checkbox style="padding:5px;position:absolute"></div>
<div><input type=checkbox style="padding:5px;display:block"></div><div><input type=checkbox style="box-sizing:content-box;padding:5px;border:3px solid;width:20px"></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('input')].map(e=>{const b=e.getBoundingClientRect(),c=getComputedStyle(e);return [b.width,b.height,e.parentNode.offsetHeight].map(v=>+v.toFixed(1)).join(' ')+' '+[c.width,c.height,c.padding,c.borderTopWidth].join(' ')}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(13 13 21 13px 13px 0px 0px
13 13 21 13px 13px 0px 0px
30 20 28 30px 20px 0px 0px
13 13 21 13px 13px 0px 0px
13 13 21 13px 13px 0px 0px
18 25 33 18px 25px 0px 0px
13 13 19 13px 13px 0px 0px
1272 13 16 1272px 13px 0px 0px
14 10 21 14px 10px 5px 7px 0px
13 13 21 13px 13px 0px 0px
640 4 20 640px 4px 0px 0px
13 13 0 13px 13px 0px 0px
13 13 0 13px 13px 0px 0px
13 13 13 13px 13px 0px 0px
20 13 21 20px 13px 0px 0px)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// HTML 15.4.2: pictures that are not there show their alternative text, in a line
void test_missing_pictures() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:10px;font:16px/20px Arial}p{margin:4px 0}</style>
<p>a<img src="data:," alt="Some text">b<img src="data:,">c<img src="data:," alt="">d<img alt="No source">e<img>f
<p>g<img src="data:," alt="Some text" width=200 height=60>h<img src="data:," width=50 height=50>i<img src="data:," alt="" width=50 height=50>j<img alt="No source" width=100 height=40>k<img width=40 height=40>l
<p>o<img src="data:," alt="Block" style="display:block">p)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.images].map((i,n)=>{const r=i.getBoundingClientRect();return n+' '+[r.x,r.width].map(v=>v.toFixed(0))+' '+i.naturalWidth+' '+i.complete}).join('\n'))_", &got, &e);
    const std::string_view want = R"_(0 19,88 0 true
1 116,16 0 true
2 140,0 0 true
3 149,89 0 true
4 247,0 0 true
5 19,88 0 true
6 116,50 0 true
7 169,50 0 true
8 223,89 0 true
9 320,40 0 true
10 10,1260 0 true)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The icon and the text of a missing picture are its content, beside ::before and ::after
void test_missing_pictures_generated() {
    Browser b(400, 200, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}p{margin:0;height:20px}.b::before{content:"";display:inline-block;width:10px}.a::after{content:"";display:inline-block;width:7px}img{vertical-align:top}</style>
<p><img src="data:," alt="text"></p><p><img class=b src="data:," alt="text"></p><p><img class="a b" src="data:," alt="text"></p><p><img class="a b" src="data:,"></p><p><img class="a b" src="data:," alt=""></p><p><img class="a b"></p>
<p><img style="width:50px;height:30px" src="data:,"></p>)_", Url::parse("https://css.test/"));
    for (int i = 0; i < 3; ++i) b.update();
    b.render_software();
    std::string got, e;
    b.js_engine().eval(R"_((() => { const w = [...document.images].map(i => i.getBoundingClientRect().width), text = w[0];
        return [text > 30, w[1] - text, w[2] - text, ...w.slice(3)].map(v => +v > 1 ? Math.round(v) : v) + ' ' + getComputedStyle(document.images[0]).content })())_", &got, &e);
    CHECK(got == "true,10,17,33,17,0,50 normal");
    if (got != "true,10,17,33,17,0,50 normal") std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
    const auto red = [&](int x, int y) { return static_cast<int>(b.software_renderer().pixels()[(static_cast<size_t>(y) * 400u + static_cast<size_t>(x)) * 4u]); };
    CHECK(red(25, 120) == 192 && red(49, 135) == 192 && red(25, 149) == 192 && red(25, 125) == 255 && red(51, 135) == 255); // its frame
}

// Generated content in a line has a box of its own
void test_generated_inline_boxes() {
    Browser b(200, 60, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}div{height:20px}.a::before{content:"\a0\a0\a0";background:#f00}.b::after{content:"\a0";border-left:10px solid #f00}.c::before{content:"";padding-left:12px;background:#f00}</style>
<div class=a></div><div class=b></div><div class=c></div>)_", Url::parse("https://css.test/"));
    b.update();
    b.render_software();
    for (size_t row = 0; row < 3; ++row) {
        const uint8_t* c = b.software_renderer().pixels() + ((row * 20u + 10u) * 200u + 5u) * 4u;
        CHECK(c[0] == 255 && c[1] == 0 && c[2] == 0);
    }
}

// Orphans and widows count the lines in each column
void test_lines_in_columns() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px monospace}div{columns:20px 8;width:800px;column-gap:10px;column-fill:auto;margin:5px}p{margin:0}</style>)_", Url::parse("https://css.test/"));
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const o=[];
for(let n=3;n<11;n++)for(const h of [40,60,80])for(const s of ['','orphans:1','widows:3','orphans:3','orphans:1;widows:1']){
const d=document.createElement('div');d.style.height=h+'px';d.innerHTML='<p style="'+s+'">'+Array(n).fill('a').join('<br>')+'</p>';document.body.append(d);
o.push([...d.firstChild.getClientRects()].map(r=>Math.round(r.height/20)).join(''));d.remove()}
return o.join(' ')})())_", &got, &e);
    const std::string_view want = "21 22 21 21 21 3 3 3 3 3 3 3 3 3 3 22 22 22 22 22 32 32 32 31 31 4 4 4 4 4 221 222 221 221 221 32 32 33 32 32 42 42 43 42 41 222 222 222 222 222 33 33 33 33 33 42 42 43 42 42 2221 2222 2221 2221 2221 332 332 332 331 331 43 43 43 43 43 2222 2222 2222 2222 2222 332 332 333 332 332 44 44 44 44 44 22221 22222 22221 22221 22221 333 333 333 333 333 442 442 443 442 441 22222 22222 22222 22222 22222 3332 3332 3332 3331 3331 442 442 443 442 442";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The parts of a box share one background, or have their own edges each
void test_box_decoration_break() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/24px monospace}div{width:126px}span{padding:0 10px;border:2px solid;background:linear-gradient(90deg,red,blue) no-repeat}.c{box-decoration-break:clone}</style>
<div><span>one two three four five six</span></div><div><span class=c>one two three four five six</span></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('span')].map(s=>{return [...s.getClientRects()].map(r=>Math.round((r.width-(s.className?24:0))/9.6)).join()+' '+getComputedStyle(s).boxDecorationBreak}).join(' | '))_", &got, &e);
    CHECK(got == "8,10,9 slice | 7,10,8 clone");
    if (got != "8,10,9 slice | 7,10,8 clone") std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
    // Where the gradients lie: those of one box at three places of a wide area, those of the other in each part
    DisplayList dl;
    build_display_list(b.layout_root(), dl, false);
    std::vector<float> widths;
    for (const DrawCmd& c : dl.cmds) if (c.op == DrawOp::Gradient) widths.push_back(c.rect.w);
    CHECK(widths.size() == 6);
    if (widths.size() >= 6) {
        CHECK(widths[0] == widths[1] && widths[1] == widths[2] && widths[0] > 240.0f);
        for (size_t i = 3; i < widths.size(); ++i) CHECK(widths[i] < 130.0f);
    }
}

// A class that refers to a picture, or shows one, has it loaded
void test_pictures_of_new_styles() {
    Browser b(400, 300, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}div{width:40px;height:40px;float:left}.a{background:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'><rect width='16' height='40' fill='red'/></svg>")}.b::before{content:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='17'><rect width='16' height='40' fill='lime'/></svg>")}.c{-webkit-mask:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='18'><rect width='16' height='40' fill='red'/></svg>");mask:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='18'><rect width='16' height='40' fill='red'/></svg>");background:blue}.d{display:none}.d.o{display:block}.d i{display:block;height:40px;background:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='19'><rect width='16' height='40' fill='aqua'/></svg>")}.e.o{border:10px solid;border-image:url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='20'><rect width='16' height='40' fill='olive'/></svg>") 5}</style><div id=a></div><div id=b></div><div id=c></div><div class=d id=d><i></i></div><div class=e id=e></div><div class=d id=f><img src="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='21'><rect width='16' height='40' fill='teal'/></svg>"></div>)_", Url::parse("https://css.test/"));
    for (int i = 0; i < 3; ++i) b.update();
    const auto pictures = [&] {
        DisplayList dl;
        build_display_list(b.layout_root(), dl, false);
        return std::count_if(dl.cmds.begin(), dl.cmds.end(), [](const DrawCmd& c) { return c.op == DrawOp::Image && c.image && c.image->has_content(); });
    };
    CHECK(pictures() == 0);
    std::string got, e;
    b.js_engine().eval(R"_(a.className='a';b.className='b';c.className='c';d.className='d o';f.className='d o';0)_", &got, &e);
    for (int i = 0; i < 4; ++i) b.update();
    CHECK(pictures() == 5);
    if (pictures() != 5) std::fprintf(stderr, "  %d %s\n", static_cast<int>(pictures()), e.c_str());
}

// Missing pictures without text: the icon or nothing in a box of the usual kind, but one of their own with both sizes
void test_sizes_of_missing_pictures() {
    struct Case { std::string_view page, want; };
    const Case cases[] = {
        {R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px monospace}.f{display:flex;flex-direction:column;width:300px}.r{display:flex;width:300px;height:80px}.g{display:grid;width:300px}.b{width:300px}</style>
<div class=f><img src=""><p>a</div><div class=f><img src="data:image/png;base64,xx"><p>a</div><div class=f><img><p>a</div><div class=f><img src="" alt=""><p>a</div>
<div class=r><img src=""></div><div class=r><img src="data:image/png;base64,xx"></div><div class=r><img></div>
<div class=g><img src=""></div><div class=g><img src="data:image/png;base64,xx"></div><div class=g><img></div>
<div class=b><img src="" style="display:block"></div><div class=b><img src="data:image/png;base64,xx" style="display:block"></div><div class=b><img src="" style="display:block;width:100%"></div><div class=b><img src="" style="width:50px"></div><div class=b><img src="" style="position:relative"></div><div class=f><img src="" style="align-items:center;width:100px"></div><div class=f><img src="" width=40 height=30></div><div class=f><img src="" style="align-self:center"></div>)_",
         R"_(0 300x0
1 300x16
2 300x0
3 300x0
4 0x80
5 16x80
6 0x80
7 300x0
8 300x16
9 0x0
10 300x0
11 300x16
12 300x0
13 0x0
14 0x0
15 100x0
16 40x30
17 0x0)_"},
        {R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px monospace}div{width:300px}</style>
<div><img src="data:image/png;base64,xx" style="width:50px"></div><div><img src="data:image/png;base64,xx" style="height:50px"></div><div><img src="data:image/png;base64,xx" style="width:50px;height:30px"></div><div><img src="data:image/png;base64,xx" width=50></div><div><img src="data:image/png;base64,xx" width=50 height=40></div><div><img src="" width=50 height=40></div><div><img src="" style="width:50px;height:30px"></div><div><img src="" style="display:inline-block;width:50px"></div><div><img src="data:image/png;base64,xx" style="display:block;width:50px"></div><div><img src="data:image/png;base64,xx" style="display:block;aspect-ratio:2/1"></div><div><img src="" style="display:block;aspect-ratio:2/1"></div><div><img src="data:image/png;base64,xx" style="float:left"></div><div style="clear:both"><img src="" style="position:absolute"></div><div><img src="data:image/png;base64,xx" style="max-width:100%"></div><div><img src="" style="padding:5px;border:1px solid"></div><div><img src="data:image/png;base64,xx" style="padding:5px;border:1px solid"></div><div><img style="display:block;width:100px"></div><div><img style="width:100px;height:20px"></div><div><img alt="" src="data:image/png;base64,xx" style="display:block;width:100px"></div><div><img alt="" src="data:image/png;base64,xx" style="width:100px;height:50px"></div><div><img src="data:image/png;base64,xx" width=50 height=40 style="display:block;width:100%;height:auto"></div><div><img src="" width=50 height=40 style="display:block;width:100%;height:auto"></div>)_",
         R"_(0 16x16
1 16x16
2 50x30
3 16x16
4 50x40
5 50x40
6 50x30
7 50x0
8 50x16
9 300x150
10 300x150
11 16x16
12 0x0
13 16x16
14 12x12
15 28x28
16 100x0
17 100x20
18 100x0
19 100x50
20 300x240
21 300x240)_"},
    };
    for (const Case& c : cases) {
        Browser b(1280, 744, true);
        b.load_html(std::string(c.page), Url::parse("https://css.test/"));
        for (int i = 0; i < 3; ++i) b.update();
        std::string got, e;
        b.js_engine().eval(R"_([...document.images].map((e,i)=>{const r=e.getBoundingClientRect();return i+' '+r.width+'x'+r.height}).join('\n'))_", &got, &e);
        CHECK(got == c.want);
        if (got != c.want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
    }
}

// CSS Flexbox 9.9.3: the width of a row by its content, and the widths of its items. The values are those of Chromium
void test_flex_rows_by_content() {
    Browser b(1280, 744, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0;font:16px/20px monospace;width:1000px}p{margin:0}</style><div id=d></div>", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{
const T={'flex:1 1 200px':'106,58,48 106,106,106 77,58,19 58,58,58',
'flex:0 0 200px':'400,200,200 400,200,200 400,200,200 58,200,200',
'flex:0 1 200px':'106,58,48 106,106,106 77,58,19 58,58,58',
'flex:1 0 200px':'400,200,200 400,200,200 400,200,200 58,200,200',
'flex:1 1 20px':'106,58,48 106,58,48 77,58,19 58,58,58',
'flex:0 0 20px':'78,58,20 78,58,20 78,58,20 58,58,20',
'flex:0 1 20px':'77,58,19 77,58,20 77,58,19 58,58,20',
'flex:1 0 20px':'107,58,49 107,58,49 78,58,20 58,58,58',
'flex:1':'106,58,48 106,58,48 77,58,19 58,58,58',
'flex:0 0 50%':'106,58,53 106,58,53 77,58,39 58,58,29',
'flex:1 1 200px;width:90px':'180,90,90 180,180,180 180,90,90 90,90,90',
'flex:0 0 200px;min-width:0':'400,200,200 400,200,200 400,200,200 58,200,200',
'flex:1 1 200px;min-width:250px':'500,250,250 500,250,250 500,250,250 250,250,250',
'flex:1 1 200px;max-width:100px':'106,58,48 106,100,100 77,58,19 58,58,58',
'flex:0 0 200px;max-width:100px':'200,100,100 200,100,100 200,100,100 58,100,100',
'flex:1 1 200px;padding:0 5px;box-sizing:border-box':'126,68,58 126,126,126 97,68,29 68,68,68',
'flex:0 0 200px;padding:0 5px':'420,210,210 420,210,210 420,210,210 68,210,210',
'flex:1 1 auto;width:150px':'300,150,150 300,150,150 300,150,150 150,150,150',
'flex:0 1 20px;overflow:hidden':'39,20,20 58,20,20 39,20,20 58,20,20',
'flex:0 0 content;width:150px':'300,87,19 300,87,19 300,87,19 150,87,19',
'flex:0 0 max-content;width:20px':'40,87,19 40,87,19 40,87,19 20,87,19',
'flex:0 1 0;min-width:0':'0,0,0 58,0,0 0,0,0 58,0,0',
'flex:1 1 0':'106,58,48 106,58,48 77,58,19 58,58,58'};
const U={'flex:none':'109,87,19 109,87,19 80,87,19 58,87,19',
'flex:0 1 auto':'109,87,19 109,87,19 80,58,19 58,58,19',
'flex:0 0 content':'109,87,19 109,87,19 80,87,19 58,87,19',
'flex:1 0 content;width:30px':'63,87,19 63,87,63 63,87,19 30,87,30',
'flex:0 1 max-content;width:30px':'63,41,19 63,63,19 63,41,19 30,30,19',
'flex:0 1 min-content':'109,58,19 109,58,19 80,58,19 58,58,19',
'flex:0 0 min-content':'109,58,19 109,58,19 80,58,19 58,58,19',
'flex:1 1 min-content;width:200px':'403,219,181 403,219,181 403,219,181 200,118,79',
'flex:0 0 50%':'109,58,54 109,58,54 80,58,40 58,58,29',
'flex:1 0 50%':'109,58,54 109,109,109 80,58,40 58,58,58',
'flex:1 1 50%':'109,58,48 109,109,109 80,58,19 58,58,58',
'flex:0 1 30%;width:50px':'103,50,31 103,50,31 103,50,31 50,50,19',
'flex:0 0 200px;min-width:250px':'503,250,250 503,250,250 503,250,250 250,250,250',
'flex:0 1 200px;max-width:150px;min-width:0':'109,53,53 109,109,109 80,39,39 58,58,58',
'flex:1 1 0;min-width:30px':'120,58,58 120,58,58 91,44,44 58,58,58',
'flex:1 0 0':'109,58,48 109,58,48 80,58,19 58,58,58',
'flex:0 0 0;min-width:0':'3,0,0 58,0,0 3,0,0 58,0,0',
'flex:0 1 200px;margin:0 7px':'137,58,48 137,123,123 108,58,19 72,58,58',
'flex:0 1 calc(100px + 20px)':'109,58,48 109,109,109 80,58,19 58,58,58',
'flex:0 1 calc(100% - 20px)':'109,58,48 109,89,89 80,58,19 58,58,38',
'flex:0 0 5em;overflow:auto':'163,80,80 163,80,80 163,80,80 58,80,80',
'flex:1 1 200px;white-space:nowrap':'109,87,19 109,109,109 109,87,19 87,87,87',
'width:60px;flex-shrink:0':'123,60,60 123,60,60 123,60,60 60,60,60',
'width:60px;flex-grow:1':'123,60,60 123,60,60 123,60,60 60,60,60',
'width:50%':'109,54,51 109,54,54 80,40,37 58,29,29',
'flex:0 0 200px;width:50%':'403,200,200 403,200,200 403,200,200 58,200,200',
'min-width:40%':'109,62,44 109,87,44 80,45,32 58,58,23',
'flex:0 0 auto;max-width:50%':'109,54,19 109,54,19 80,40,19 58,29,19',
'flex:0 1 300px;width:max-content':'109,58,48 109,109,109 109,58,48 87,87,87',
'flex:0 1 20px;width:max-content':'80,58,19 87,58,20 80,58,19 87,58,20'};
const bad=[];
const run=(t,gap)=>{for(const k in t)t[k].split(' ').forEach((w,i)=>{
d.style.cssText=i<2?'float:left':'width:min-content';
d.innerHTML='<div style="display:flex;gap:'+gap+'px'+(i%2?';flex-wrap:wrap':'')+'"><p style="'+k+'">ab cdefgh</p><p style="'+k+'">xy</p></div>';
const got=[d,...d.querySelectorAll('p')].map(x=>x.getBoundingClientRect().width);
if(w.split(',').some((v,n)=>Math.abs(v-got[n])>1.1))bad.push(k+' '+i+' '+got+' not '+w)})};
run(T,0);run(U,3);return bad.join('\n')})())_", &got, &e);
    CHECK(got.empty() && e.empty());
    if (!got.empty() || !e.empty()) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// The values that scripts see of pictures, of boxes that became blocks, and of overflow; those of Chromium
void test_computed_boxes() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}.p *{width:30px;height:20px}.c{width:50px;height:20px}</style>
<div class=p><img src="data:,x"><video></video><canvas></canvas><iframe></iframe><svg></svg></div><progress></progress>
<div style="display:flex"><span style="width:40px">a</span><b><i>in</i></b><canvas width=9 height=8></canvas></div><div style="display:grid;width:300px"><span>a</span></div>
<span style="float:left;padding:2px"><u style="display:inline-block;width:9px;height:7px"></u></span><span style="position:absolute;left:0;right:0;height:5px"></span><p><span>plain</span><span style="position:relative">rel</span></p>
<div class=c style="overflow:clip"></div><div class=c style="overflow:clip visible"></div><div class=c style="overflow:visible clip"></div><div class=c style="overflow:clip auto"></div><div class=c style="overflow:hidden clip"></div><embed><input style="width:50px">)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_((()=>{const all=q=>[...document.querySelectorAll(q)].map(e=>{const s=getComputedStyle(e);return e.localName+' '+[s.display,s.width,s.height,s.overflow,s.overflowX,s.overflowY].join()});
const want={'.p *':['img inline,30px,20px,clip,clip,clip','video inline,30px,20px,clip,clip,clip','canvas inline,30px,20px,clip,clip,clip','iframe inline,30px,20px,clip,clip,clip','svg inline,30px,20px,hidden,hidden,hidden'],
'progress':['progress inline-block,160px,16px,visible,visible,visible'],
'div>span:first-child,canvas[width]':['span block,40px,20px,visible,visible,visible','canvas block,9px,20px,clip,clip,clip','span block,300px,20px,visible,visible,visible'],
'i,p *':['i inline,auto,auto,visible,visible,visible','span inline,auto,auto,visible,visible,visible','span inline,auto,auto,visible,visible,visible'],
'body>span':['span block,9px,20px,visible,visible,visible','span block,1280px,5px,visible,visible,visible'],
'.c':['clip,clip,clip','clip visible,clip,visible','visible clip,visible,clip','hidden auto,hidden,auto','hidden,hidden,hidden'].map(v=>'div block,50px,20px,'+v),
'body>input':['input inline-block,50px,15px,clip,clip,clip'],'embed':['embed inline,auto,auto,clip,clip,clip']};
return Object.entries(want).map(([q,w])=>[all(q).join('\n'),w.join('\n')]).filter(([a,b])=>a!==b).map(p=>p.join('\nnot\n')).join('\n')})())_", &got, &e);
    CHECK(got.empty() && e.empty());
    if (!got.empty() || !e.empty()) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// CSS Overflow 4 3.2, overflow-clip-margin, and CSS Containment 2 3.5: where the content ends, in the drawing and for the mouse
void test_clip_edges() {
    Browser b(1000, 300, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0}.c{position:absolute;top:40px;width:50px;height:50px;border:5px solid #888;padding:5px;background:#ddd;overflow:clip}.c>i{position:relative;display:block;width:120px;height:120px;margin:-30px;background:#00f}</style>
<div class=c style="left:40px;overflow-clip-margin:10px"><i></i></div><div class=c style="left:200px;overflow-clip-margin:content-box"><i></i></div><div class=c style="left:360px;overflow-clip-margin:border-box 10px"><i></i></div>
<div class=c style="left:520px;overflow:hidden;overflow-clip-margin:10px"><i></i></div><div class=c style="left:680px;overflow:visible;contain:paint"><i></i></div><div class=c style="left:840px;overflow:visible;contain:content;overflow-clip-margin:10px"><i></i></div>
<div class=c style="left:40px;top:160px;overflow:visible;contain:layout"><i></i></div><div class=c style="left:200px;top:160px;overflow:clip visible;overflow-clip-margin:10px"><i></i></div>)_", Url::parse("https://css.test/"));
    b.update();
    b.render_software();
    const auto& sw = b.software_renderer();
    const auto blue = [&](int x, int y) {
        const auto* p = sw.pixels() + (static_cast<size_t>(y) * sw.width() + x) * 4u;
        return p[0] < 20 && p[1] < 20 && p[2] > 235;
    };
    std::string drawn;
    for (const auto& [left, top] : {std::pair{40, 40}, {200, 40}, {360, 40}, {520, 40}, {680, 40}, {840, 40}, {40, 160}, {200, 160}}) {
        int x = left - 30, y = top - 30;
        while (x < left + 35 && !blue(x, top + 35)) ++x;
        while (y < top + 35 && !blue(left + 35, y)) ++y;
        drawn += std::to_string(x - left) + "," + std::to_string(y - top) + " ";
    }
    CHECK(drawn == "-5,-5 10,10 -10,-10 5,5 5,5 -5,-5 -20,-20 5,-20 ");
    if (drawn != "-5,-5 10,10 -10,-10 5,5 5,5 -5,-5 -20,-20 5,-20 ") std::fprintf(stderr, "  %s\n", drawn.c_str());
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.c')].map(c=>{const b=c.getBoundingClientRect();let d=-25;while(!c.contains(document.elementFromPoint(b.left+35,b.top+d)))++d;return d}).join()+' '+
['10px','content-box','content-box 5px','border-box 2em','-1px','10%','auto','5px 5px','content-box border-box'].map(v=>{const d=document.createElement('div');d.style.overflowClipMargin=v;document.body.append(d);return CSS.supports('overflow-clip-margin',v)+':'+getComputedStyle(d).overflowClipMargin}).join())_", &got, &e);
    CHECK(got == "-5,0,-10,0,0,-5,-20,-20 true:10px,true:content-box,true:content-box 5px,true:border-box 32px,false:0px,false:0px,false:0px,false:0px,false:0px");
    if (got != "-5,0,-10,0,0,-5,-20,-20 true:10px,true:content-box,true:content-box 5px,true:border-box 32px,false:0px,false:0px,false:0px,false:0px,false:0px") std::fprintf(stderr, "  %s\n", got.c_str());
}

// A text area stands on its margin edge in a line, and with its text on that of the others in a flex box
void test_text_area_baselines() {
    Browser b(600, 400, true);
    b.load_html("<!DOCTYPE html><style>body{margin:0;font:16px/20px Arial}textarea{height:30px;padding:2px;border:1px solid}</style><div>a<textarea></textarea></div><div>a<textarea>x</textarea></div>"
                "<div>a<textarea style='margin:5px;overflow:hidden'>x</textarea></div><div style='display:flex;align-items:baseline'>a<textarea>x</textarea></div>", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval("[...document.querySelectorAll('div')].map(e=>{const r=document.createRange();r.selectNode(e.firstChild);const d=e.getBoundingClientRect().top;"
                       "return [e.offsetHeight,r.getBoundingClientRect().top-d,e.children[0].getBoundingClientRect().top-d].map(Math.round).join()}).join(' ')", &got, &e);
    CHECK(got == "41,22,0 41,22,0 51,32,5 36,1,0");
    if (got != "41,22,0 41,22,0 51,32,5 36,1,0") std::fprintf(stderr, "  %s\n", got.c_str());
}

// CSS Grid 2 9: a subgrid knows the lines and areas of its parent, and its items give the tracks their sizes. The values are those of Chromium
void test_subgrids() {
    const auto check = [](const char* html, const char* want) {
        Browser b(1280, 744, true);
        b.load_html(std::string("<!DOCTYPE html>") + html, Url::parse("https://css.test/"));
        b.update();
        std::string got, e;
        b.js_engine().eval(R"_((()=>{const want=')_" + std::string(want) + R"_('.split(' ');return [...document.querySelectorAll('body *')].filter(e=>e.localName!='br').map((e,i)=>{const r=e.getBoundingClientRect(),
v=[r.x,r.y,r.width,r.height];return want[i].split(',').some((w,k)=>Math.abs(w-v[k])>0.6)?i+e.localName+' '+v+' not '+want[i]:''}).filter(x=>x).join('\n')})())_", &got, &e);
        CHECK(got.empty() && e.empty());
        if (!got.empty() || !e.empty()) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
    };
    check(R"_(<style>body{margin:0;font:16px/20px Arial;width:600px}.q{container-type:inline-size;width:400px;margin-bottom:10px}
.w{display:grid;gap:4px 12px;grid-template-columns:auto 1fr;grid-template-rows:auto;grid-template-areas:"media body"}.v{display:grid;grid-column:1/-1;grid-row:1/-1;grid-template-columns:subgrid;grid-template-rows:subgrid}
.m{grid-area:media;display:flex;align-items:start}.m i{width:48px;height:48px;flex-shrink:0}.b{grid-area:body;display:grid;align-items:start;width:100%;grid-template-columns:1fr max-content;gap:16px}.t{min-height:48px;display:flex;flex-direction:column;justify-content:center}
@container (width>308px){.cq{grid-template-columns:auto 1fr;grid-template-rows:auto;grid-template-areas:"media body"}}.cq0{display:grid;gap:4px 12px}</style>
<div><div class=w><div class=v><div class=m><i></i></div><div class=b><span class=t>A<b>x</b></span></div></div></div></div>
<div class=q><div class=w><div class=v><div class=m><i></i></div><div class=b><span class=t>A<b>x</b></span></div></div></div></div>
<div class=q><div class="cq0 cq"><div class=v><div class=m><i></i></div><div class=b><span class=t>A<b>x</b></span></div></div></div></div>
<div><div class=w style="grid-template-rows:auto auto;grid-template-areas:'media body' 'x y'"><div class=v><div class=m><i></i></div><div class=b><span class=t>A<b>x</b></span></div><p style="grid-area:y;margin:0">second<br>row</p></div></div></div>
<div><div class=w style="grid-template-rows:auto auto;grid-template-areas:none"><div class=v style="grid-template-columns:none"><p style="margin:0;grid-row:1">one<br>two</p><p style="margin:0;grid-row:2">three</p></div></div></div>
<div><div class=w style="grid-template-areas:none"><div class=v style="grid-template-rows:none"><p style="margin:0">aaaa</p><p style="margin:0">b<br>c</p><p style="margin:0">d</p></div></div></div>
<div><div style="display:grid;grid-template-rows:auto auto;grid-template-columns:1fr 1fr 1fr;gap:5px"><div class=v style="grid-row:span 2;grid-column:auto;grid-template-columns:none"><p style="margin:0">t</p><p style="margin:0">a<br>b<br>c</p></div><div class=v style="grid-row:span 2;grid-column:auto;grid-template-columns:none"><p style="margin:0">t<br>u</p><p style="margin:0">a</p></div><div class=v style="grid-row:span 2;grid-column:auto;grid-template-columns:none;padding:3px;border:1px solid;margin:2px"><p style="margin:0">t</p><p style="margin:0">a</p></div></div></div>)_",
          "0.0,0.0,600.0,48.0 0.0,0.0,600.0,48.0 0.0,0.0,600.0,48.0 0.0,0.0,48.0,48.0 0.0,0.0,48.0,48.0 60.0,0.0,540.0,48.0 60.0,0.0,524.0,48.0 60.0,24.0,524.0,20.0 0.0,48.0,400.0,48.0 0.0,48.0,400.0,48.0 0.0,48.0,400.0,48.0 0.0,48.0,48.0,48.0 0.0,48.0,48.0,48.0 60.0,48.0,340.0,48.0 60.0,48.0,324.0,48.0 60.0,72.0,324.0,20.0 0.0,106.0,400.0,48.0 0.0,106.0,400.0,48.0 0.0,106.0,400.0,48.0 0.0,106.0,48.0,48.0 0.0,106.0,48.0,48.0 60.0,106.0,340.0,48.0 60.0,106.0,324.0,48.0 60.0,130.0,324.0,20.0 0.0,164.0,600.0,92.0 0.0,164.0,600.0,92.0 0.0,164.0,600.0,92.0 0.0,164.0,48.0,48.0 0.0,164.0,48.0,48.0 60.0,164.0,540.0,48.0 60.0,164.0,524.0,48.0 60.0,188.0,524.0,20.0 60.0,216.0,540.0,40.0 0.0,256.0,600.0,64.0 0.0,256.0,600.0,64.0 0.0,256.0,600.0,64.0 0.0,256.0,600.0,40.0 0.0,300.0,600.0,20.0 0.0,320.0,600.0,60.0 0.0,320.0,600.0,60.0 0.0,320.0,600.0,60.0 0.0,320.0,35.6,40.0 47.6,320.0,552.4,40.0 0.0,360.0,35.6,20.0 0.0,380.0,600.0,105.0 0.0,380.0,600.0,105.0 0.0,380.0,196.7,105.0 0.0,380.0,196.7,40.0 0.0,425.0,196.7,60.0 201.7,380.0,196.7,105.0 201.7,380.0,196.7,40.0 201.7,425.0,196.7,60.0 405.3,382.0,192.7,101.0 409.3,386.0,184.7,34.0 409.3,425.0,184.7,54.0");
    check(R"_(<style>body{margin:0;font:16px/20px Arial;width:600px}p{margin:0}.g{display:grid;justify-content:start;margin-bottom:6px}.s{display:grid;grid-template-columns:subgrid;grid-column:span 2}.r{grid-template-rows:subgrid;grid-row:span 2}i{display:block;height:10px;background:#ccc}</style>
<div class=g style="grid-template-columns:auto auto;gap:0 10px"><div class=s style="padding:0 7px;border:1px solid;margin:0 4px"><i style="width:50px"></i><i style="width:30px"></i></div><div class=s><i style="width:20px"></i><i style="width:60px"></i></div></div>
<div class=g style="grid-template-columns:auto auto auto;gap:0 10px"><div class=s style="grid-column:1/-1;gap:0 30px"><i style="width:50px"></i><i style="width:30px"></i><i style="width:40px"></i></div><div class=s style="grid-column:2/4;gap:0"><i style="width:60px"></i><i style="width:20px"></i></div></div>
<div class=g style="grid-template-columns:[a] auto [b] auto [c] auto [d]"><div class=s style="grid-column:b/d;grid-template-columns:subgrid [x] [y] [z]"><i style="grid-column:y/z;width:33px"></i><i style="grid-column:b;width:44px"></i></div><i style="grid-column:a;width:5px"></i></div>
<div class=g style="grid-template-areas:'h h m' 'l c m';grid-template-columns:auto auto auto;grid-template-rows:auto auto"><div class="s r" style="grid-column:2/4;grid-row:1/3"><i style="grid-area:m;width:20px"></i><i style="grid-area:c;width:40px;height:30px"></i><i style="grid-area:h;width:15px;height:12px"></i></div><i style="grid-area:l;width:25px"></i></div>
<div class=g style="grid-template-columns:auto auto auto"><div class=s style="grid-column:1/-1"><div class=s style="padding-left:5px"><i style="width:10px"></i><i style="width:20px"></i></div><i style="width:30px"></i></div></div>
<div class=g style="grid-template-columns:min-content max-content 1fr;width:400px;justify-content:normal"><div class=s style="grid-column:1/-1"><p>aa bbbb</p><p>cc dddd</p><p>ee</p></div></div>
<div style="float:left"><div class=g style="grid-template-columns:auto auto;gap:5px"><div class=s><p>one two</p><p>three</p></div><div class=s></div></div></div><div style="clear:both;width:min-content"><div class=g style="grid-template-columns:auto auto"><div class=s><p>one two</p><p>three</p></div></div></div>
<div class=g style="grid-template-columns:repeat(3,auto)"><div class=s style="grid-column:1/-1;grid-template-columns:subgrid repeat(2,[q] [w])"><i style="grid-column:q 2;width:9px"></i><i style="grid-column:w 1/q 2;width:19px"></i><i style="grid-column:1;width:3px"></i></div></div>)_",
          "0.0,0.0,600.0,22.0 4.0,0.0,124.0,12.0 12.0,1.0,50.0,10.0 72.0,1.0,30.0,10.0 0.0,12.0,132.0,10.0 0.0,12.0,20.0,10.0 72.0,12.0,60.0,10.0 0.0,28.0,600.0,20.0 0.0,28.0,185.0,10.0 0.0,28.0,50.0,10.0 80.0,28.0,30.0,10.0 145.0,28.0,40.0,10.0 70.0,38.0,115.0,10.0 70.0,38.0,60.0,10.0 130.0,38.0,20.0,10.0 0.0,54.0,600.0,30.0 5.0,54.0,77.0,20.0 49.0,54.0,33.0,10.0 5.0,64.0,44.0,10.0 0.0,74.0,5.0,10.0 0.0,90.0,600.0,42.0 25.0,90.0,60.0,42.0 65.0,90.0,20.0,10.0 25.0,102.0,40.0,30.0 25.0,90.0,15.0,12.0 0.0,102.0,25.0,10.0 0.0,138.0,600.0,10.0 0.0,138.0,65.0,10.0 0.0,138.0,35.0,10.0 5.0,138.0,10.0,10.0 15.0,138.0,20.0,10.0 35.0,138.0,30.0,10.0 0.0,154.0,400.0,40.0 0.0,154.0,400.0,40.0 0.0,154.0,35.6,40.0 35.6,154.0,56.0,40.0 91.6,154.0,308.4,40.0 0.0,200.0,97.5,31.0 0.0,200.0,97.5,25.0 0.0,200.0,97.5,20.0 0.0,200.0,56.0,20.0 61.0,200.0,36.5,20.0 0.0,225.0,97.5,0.0 0.0,231.0,63.2,40.0 0.0,231.0,63.2,40.0 0.0,231.0,63.2,40.0 0.0,231.0,26.7,40.0 26.7,231.0,36.5,40.0 0.0,277.0,600.0,30.0 0.0,277.0,31.0,30.0 22.0,277.0,9.0,10.0 3.0,287.0,19.0,10.0 0.0,297.0,3.0,10.0");
}

// Changed rules restyle only what they can match: after each step the styles have to be those of a restyle of everything
void test_changed_rules() {
    Browser b(800, 600, true);
    b.load_html(R"_(<!DOCTYPE html><style>@layer one,two;@keyframes k{to{opacity:.5}}*{line-height:20px}div{counter-increment:n}</style><style id=s>.a{color:red}@layer two{.b{color:blue}}</style><style id=t media=screen>p{margin:1px}</style>
<body class=a><div id=r></div><div id=h class=b><span slot=x class=a>s</span><em class=b>e</em></div><svg id=v width=20 height=20><rect class="a b" width=9 height=9 /></svg><script>
const h=document.getElementById('h').attachShadow({mode:'open'});h.innerHTML='<style>::slotted(.a){padding:3px}.in{color:green}</style><p class="in a" part=pp>i<slot name=x></slot></p><slot></slot>';
let seed=7;const rnd=n=>(seed=(seed*1103515245+12345)%2147483648,Math.floor(seed/65536)%n),cls=['a','b','c','d'],tags=['p','div','span','b','*'];
for(let i=0;i<12;i++){const d=document.createElement(['div','p','span'][i%3]);d.className=cls[i%4];d.innerHTML='<b data-k='+i+'>x</b><p class='+cls[(i+1)%4]+'><span>y</span></p>';document.getElementById('r').append(d)}
const sel=()=>['.'+cls[rnd(4)],tags[rnd(5)],'.'+cls[rnd(4)]+' .'+cls[rnd(4)],'.'+cls[rnd(4)]+'>'+tags[rnd(4)],'[data-k="'+rnd(12)+'"]','.'+cls[rnd(4)]+'+'+tags[rnd(4)],':root',':is(.a,p) span','p:has(span)','.'+cls[rnd(4)]+'::before','::part(pp)','.zz'+rnd(9),'div:nth-child('+(1+rnd(4))+')','#h','rect'][rnd(15)];
const decl=()=>['color:rgb('+rnd(9)+',0,0)','padding:'+rnd(9)+'px','--v:'+rnd(9)+'px','margin-left:var(--v,1px)','content:"q'+rnd(3)+'"','font-size:'+(10+rnd(9))+'px','display:'+['none','block','inline','flex'][rnd(4)],'counter-reset:n','animation:k 1000s paused','fill:rgb(0,'+rnd(200)+',0)'][rnd(10)];
const rule=()=>{const r=sel()+'{'+decl()+';'+decl()+'}';return ['@media (min-width:1px){'+r+'}','@layer '+['one','two','three'+rnd(2)][rnd(3)]+'{'+r+'}','@container (min-width:1px){'+r+'}','@scope (.a){'+r+'}','@keyframes k{to{opacity:.'+(1+rnd(8))+'}}'][rnd(14)]||r};
const sheets=()=>[...document.querySelectorAll('#s,#t')].map(e=>e.sheet).filter(x=>x);
const extra=new CSSStyleSheet();
const step=()=>{for(let i=rnd(3);i>=0;i--){const x=sheets()[rnd(2)]||extra,n=x.cssRules.length;switch(rnd(12)){
case 0:case 1:case 2:case 3:x.insertRule(rule(),rnd(n+1));break;case 4:case 5:case 6:if(n)x.deleteRule(rnd(n));break;
case 7:extra.replaceSync(rule()+rule());document.adoptedStyleSheets=rnd(2)?[extra]:[];break;
case 8:{const e=[...document.querySelectorAll('#r *'),...h.querySelectorAll('p')];e[rnd(e.length)].className=cls[rnd(4)];if(rnd(3)==0)h.append(Object.assign(document.createElement('p'),{className:cls[rnd(4)],textContent:'n'}));else if(rnd(3)==0&&h.lastChild.textContent=='n')h.lastChild.remove();break}
case 9:document.getElementById('t').textContent=rule()+rule()+rule();break;
case 10:h.querySelector('style').textContent='.in{color:rgb(0,'+rnd(200)+',1)}::slotted(*){padding:'+rnd(5)+'px}';break;
case 11:{const e=document.createElement('style');e.className='new';e.textContent=rule();const old=document.querySelector('.new');if(old)old.remove();else document.head.append(e)}}}};
const state=()=>[document.documentElement,document.body,...document.querySelectorAll('#r,#r *,#h,#h *,#v,#v *'),...h.querySelectorAll('p,slot')].map(e=>{const s=getComputedStyle(e),q=getComputedStyle(e,'::before');return e.localName+'.'+e.className+':'+[s.color,s.padding,s.marginLeft,s.fontSize,s.display,s.fill,s.animationName,s.opacity,s.getPropertyValue('--v'),q.content,q.color,e.getBoundingClientRect().height].join()}).join('\n');
</script>)_", Url::parse("https://css.test/"));
    b.update();
    size_t wrong = 0;
    for (int i = 0; i < 400 && wrong < 3; ++i) {
        std::string got, want, e;
        b.js_engine().eval("step();state()", &got, &e);
        CHECK(e.empty());
        const_cast<Document*>(b.document())->mark_style_dirty();
        b.js_engine().eval("state()", &want, &e);
        if (got == want) continue;
        ++wrong;
        size_t at = 0;
        while (at < got.size() && at < want.size() && got[at] == want[at]) ++at;
        at = got.rfind('\n', at) + 1;
        std::fprintf(stderr, "  step %d: %s\n  not %s\n", i, got.substr(at, 160).c_str(), want.substr(at, 160).c_str());
    }
    CHECK(wrong == 0);

    // Rules for nothing in the page keep the boxes
    b.js_engine().eval("for(const e of document.querySelectorAll('style'))e.remove();document.adoptedStyleSheets=[];const z=document.createElement('style');document.head.append(z);state()");
    b.update();
    const LayoutBox* const boxes = b.layout_root();
    std::string got, e;
    b.js_engine().eval("const w=document.querySelector('#r>*').offsetWidth;for(let i=0;i<20;i++){z.sheet.insertRule('.never'+i+' b{padding:9px}');if(document.querySelector('#r>*').offsetWidth!==w)throw 1}'ok'", &got, &e);
    CHECK(got == "ok" && e.empty() && b.layout_root() == boxes);
}

// CSS.supports() by the grammars of the properties; the answers are those of Chromium
void test_value_grammars() {
    static constexpr struct { const char *names, *valid, *invalid; } kCases[] = {
        {"-webkit-line-clamp",
         "10|100|1001|1|700|+5|1000|calc(1 + 1)|calc(100 + 1)",
         "none none none|none 1s|translate(1px) none|none,all|perspective(none)|none circle(1px)|url(a) none|none / size|1 1 calc(1px + 1%)|counter(a,none)|none blur(1px)|image-set(none 1x)|plaintext|[a]|path('M0 0')|1px 2px 3%|radial-gradient(10px,red,blue)"},
        {"-webkit-text-fill-color -webkit-text-stroke-color border-block-end-color border-block-start-color border-inline-end-color border-inline-start-color column-rule-color text-decoration-color",
         "#FFF|red|RED|currentcolor|transparent|#ffff|#fff|rgb(1,2,3)|hsl(1 2% 3%)|oklch(.5 .1 20)|color-mix(in srgb,red,blue)|rgb(1 2 3 / 50%)|light-dark(red,blue)",
         "radial-gradient(circle 10px 20px,red,blue)|image-set(linear-gradient(red,blue) 1x)|radial-gradient(circle at left 10px top 20%,red,blue)|linear-gradient(to left right,red,blue)|radial-gradient(at top,red,blue)|linear-gradient(90deg,red,blue)|linear-gradient(red)|conic-gradient(from 90deg,red,blue)|linear-gradient(red,10%,blue)|linear-gradient(red 1px 2px 3px,blue)|1px 2px red,2px 2px blue|radial-gradient(-1px,red,blue)|url(a) \"b\"|geometricPrecision|rotate(1rad)|linear(0,.5 20%,1)|ellipse(1px)"},
        {"-webkit-text-stroke",
         "1px|1e3px|#ffff|1E3PX|transparent|thick|0|oklch(.5 .1 20)|red 1px|color-mix(in srgb,red,blue)|rgb(1,2,3)|rgb(1 2 3 / 50%)|hsl(1 2% 3%)|min(1px,2px)|light-dark(red,blue)",
         "1px top|1px / 2px / 3px|translate(1px 2px)|linear-gradient(red,10%,20%,blue)|linear-gradient(red calc(1px + 2%),blue)|inset(1px round 2px)|radial-gradient(circle,red,blue)|left 10px center|thin dotted currentcolor|1px left|foo(1px)|radial-gradient(circle 10px 20px,red,blue)|dense|a 1s,,b|justify|dashed|-1 1"},
        {"-webkit-text-stroke-width border-block-end-width border-block-start-width border-inline-end-width border-inline-start-width",
         "1px|10PX|10px|0|medium|1E3PX|100px|min(1px,2px)",
         "0 0 100px|border-box circle(1px)|repeat(auto-fit,100px) 10px|calc(100% - 1px) center|inset 1px 2px|url(a) 1px 2px/3px 4px|1px solid|circle(50% at left 10px top 20px)|1px 2px|blur(2px)|inset(1px round 2px)|1 2 0px|span|dashed|button|rotate(1turn)|over"},
        {"all list-style-position",
         "",
         "1s a|darken|ellipse()|span|red 1px"},
        {"animation",
         "-1ms|paused|margin-box|lighter|end|1001|step-middle|1s a|auto 2|a 1s linear 3|1s ease-in-out a,2s linear b|none none|width 1s 2s ease|all 1s,none|span 0|a 1s cubic-bezier(0,0,1,1) 2|a 1s|none,all|ease ease 1s|steps(1,start)|a -1s",
         "1px left|steps(1,foo)|steps(-1)|linear-gradient(1,red,blue)|none none none|linear-gradient(red,)|conic-gradient(from 90deg at 1px 2px,red,blue)|linear-gradient(in hsl longer hue,red,blue)|top left|right 10px bottom 20%|-webkit-linear-gradient(90deg,red,blue)|color-mix(in srgb,red,blue)|0fr|blur(-1px)|1px 2px 3px 4px 5px|repeat(0,1fr)|10% 20%"},
        {"animation-composition",
         "add",
         "width 1s 2s ease|a 1s running paused|1,2,3|circle(-1px)|super"},
        {"animation-delay transition-delay",
         "1ms|-1ms|-1s|1s",
         "calc(1px + 2%)|cubic-bezier(0,-1,1,2)|run-in|1 / span 2|2dppx"},
        {"animation-direction",
         "alternate|reverse|normal",
         "a 1s ease 2s infinite alternate both paused|steps(1,start)|linear(0,.5 20% 30%,1)|linearRGB|bolder|linear-gradient(to left top,red,blue)"},
        {"animation-duration",
         "auto|1s|1ms",
         "-1ms|repeat(auto-fill,auto)|auto / auto|1px auto|1 1 auto|url(a.cur),auto|0 auto 1|1fr repeat(2,10px) auto|auto 1px|auto 1 / 2|auto auto|auto 16/9|max-content|isolate-override|5 fill|serif|1 / 2 / 3 / 4"},
        {"animation-fill-mode",
         "both|none|forwards",
         "none,all|url(a) none|a 1s ease 2s infinite alternate both paused|none a|counter(a,none)|none \"a\"|none circle(1px)|image-set(none 1x)|none blur(1px)|perspective(none)|none none|translate(1px) none|ew-resize|local|rgb(1,2,3)|1 2 3 4|condensed"},
        {"animation-iteration-count",
         "infinite|450.5|1.5|10|1e3|1|100|calc(100 + 1)|1,2,3|calc(1 + 1)",
         "scale(calc(1 + 1))|rotate(calc(1deg + 1rad))|a 1s ease 2s infinite alternate both paused|calc(1fr + 1px)|calc(100% - 1px) center|linear-gradient(red calc(1px + 2%),blue)|1 1 calc(1px + 1%)|translate(calc(1px + 2%))|calc(1px + 1)|blur(calc(1px + 1px))|calc(1px + 2%)|image-set(\"a.png\" 1x,\"b.png\" 2x)|linear|pre-wrap|10px|translate(1px,2px,3px)"},
        {"animation-name",
         "step-middle|fit-content|ltr|manual|disc|crisp-edges|space|Arial,sans-serif|ease,linear|opacity,transform|none,all",
         "red inset 1px 2px|conic-gradient(from 90deg at 1px 2px,red,blue)|12px serif|calc(100% - 1px) center|'liga' 1|image-set(linear-gradient(red,blue) 1x)|conic-gradient(red,blue)|span 2|radial-gradient(10px 20%,red,blue)|0 auto 1|drop-shadow(1px 2px red)|first baseline|repeat(auto-fit,100px) 10px|cubic-bezier(2,0,0,0)|\"wght\" 400|-1fr|skewX(0)"},
        {"animation-play-state",
         "paused",
         "a 1s ease 2s infinite alternate both paused|a 1s running paused|inline|a 1s 2s 3s|image-set('a.png' 1x)|each-line|relative"},
        {"animation-timing-function transition-timing-function",
         "ease-in|step-start|linear|ease|steps(2,jump-none)|cubic-bezier(0,-1,1,2)|linear(0,.5 20% 30%,1)|cubic-bezier(.1,.2,.3,.4)|steps(1,start)|steps(1,jump-both)|steps(2)|ease,linear|linear(0,.5 20%,1)|linear(0,1)",
         "a 1s cubic-bezier(0,0,1,1) 2|start|steps(1,foo)|a 1s ease 2s infinite alternate both paused|linear()|steps(1,jump-none)|inline start|-webkit-gradient(linear,left,right)|-webkit-gradient(linear,0 0,0 100%,color-stop(.5,red))|a 1s linear 3|linear(0)|1s ease-in-out a,2s linear b|url(a.png),url(b.png)|collapse|translate(1px)|2 2 2 2|auto"},
        {"appearance",
         "none|auto|searchfield|button|textfield",
         "auto auto|none / size|1px auto|auto 1 / 2|all 1s,none|url(a) none|none 1s|none circle(1px)|none none|counter(a,none)|none none none|perspective(none)|radial-gradient(10%,red,blue)|1fr / auto-flow dense|radial-gradient(ellipse 10px,red,blue)|linear()|flat"},
        {"backdrop-filter filter",
         "none|brightness(50%)|url(\"#a\")|contrast(2)|drop-shadow(1px 2px 3px red)|drop-shadow(1px 2px red)|url(\"a b.png\")|hue-rotate()|url(a.png)|drop-shadow(1px 2px 3px)|brightness(.5)|brightness()|hue-rotate(1deg)|invert(1)|url(#a)",
         "repeat(auto-fill,1px) repeat(auto-fill,1px)|1px 2px 3%|url(a.png) no-repeat|1px 2px red inset|image-set('a.png' 1x)|10deg 1 2 3|oblique 100deg|circle(1px) border-box|1px 2px 3px -4px|1px 2px -3px|calc(1px + 1)|image-set(\"a\" type(\"image/png\"))|repeat(auto-fill,1fr)|1,2,3|wrap-reverse|span 0|auto auto"},
        {"backface-visibility",
         "visible|hidden",
         "hidden visible|visible visible visible|linear-gradient(10% red,blue)|drop-shadow(1px 2px 3px 4px)|10PX|plus-lighter|local"},
        {"background",
         "75%|200%|-1px|local|-50%|repeat-x|1%|left 10px top 20px|-webkit-image-set(url(a) 1x,url(b) 2x)|calc(100% - 1px) center|1px 2px|conic-gradient(red 10deg,blue)|linear-gradient(red,blue)|linear-gradient(in hsl longer hue,red,blue)|1px 2px,none|radial-gradient(ellipse 10px 20px at 1px 2px,red,blue)|rgb(1 2 3 / 50%)|image-set(url(a.png) 1x)|left top|image-set(\"a\" type(\"image/png\") 1x)|center center",
         "repeat(auto-fill,minmax(1fr,10px))|border-box circle(1px)|round bevel|red blue|circle(at 10px)|12px serif|linear|repeat(auto-fill,1px) repeat(auto-fill,1px)|1 2 3 10deg|calc(1fr + 1px)|image-set(none 1x)|blur(calc(1px + 1px))|rtl|1 content|anchor-center|collapse|span 0"},
        {"background-clip",
         "padding-box|border-box|content-box|text",
         "border-box circle(1px)|circle(1px) border-box|url(a) center / cover no-repeat fixed border-box red|stretch|upright|oblique 10deg|minmax(min-content,max-content)|square inside"},
        {"background-image mask-image",
         "none|conic-gradient(from 90deg,red,blue)|conic-gradient(from 0,red,blue)|image-set(url(a.png) 1x)|radial-gradient(red,blue)|linear-gradient(red,10%,blue)|-webkit-gradient(linear,0 0,0 100%,color-stop(.5,red))|repeating-radial-gradient(red,blue 2px)|url(a.png),url(b.png)|-webkit-gradient(linear,left top,left bottom,from(red),to(blue))|-webkit-radial-gradient(center,circle cover,red,blue)|radial-gradient(circle at center,red,blue)|image-set('a.png' 1x)|-webkit-gradient(radial,0 0,1,0 0,2,from(red))|radial-gradient(closest-side circle,red,blue)",
         "minmax(1fr,1px)|-1px|10px top|auto-flow dense 1px / 1fr|1px 2px inset|1px 2px solid|1px 2px red|10px left|drop-shadow(red 1px 2px 3px)|perspective(-1px)|red inset 1px 2px|translate(1px)rotate(2deg)|cubic-bezier(1.1,0,0,0)|1001|legacy|steps(1.5)|opacity"},
        {"background-origin",
         "border-box|padding-box|content-box",
         "url(a) center / cover no-repeat fixed border-box red|border-box circle(1px)|circle(1px) border-box|calc(100 + 1)|translate(1px 2px)|100px|translate(1px)rotate(2deg)|/ cover"},
        {"background-position",
         "1e3px|-50%|50%|left|200%|10PX|right|1px 2px,3px 4px|left 10px top|10px center|right 10px bottom 20%|10% 20%|10px top|top left 10px|left 10px top 20px|left top 1px|1px 2px|left top|1px top|100px 100px|clamp(1px,2%,3px)",
         "linear-gradient(red calc(1px + 2%),blue)|repeat(auto-fill,minmax(10px,1fr))|border-box circle(1px)|radial-gradient(center,red,blue)|circle(closest-side at left top)|drop-shadow(red 1px 2px 3px)|1em hanging|translate(1px) none|drop-shadow(1px 2px 3px red)|[x] \"a\" 1px [y] \"b\"|radial-gradient(at top,red,blue)|contrast(1px)|thin dotted currentcolor|1000|dashed|subgrid repeat(2,[a])|span 2 / 3"},
        {"background-position-x",
         "100px|10px|1%|center|1e3px|1em|75%|calc(1px + 2%)|max(1px,2%)|min(1px,2px)|clamp(1px,2%,3px)",
         "linear-gradient(in oklab to left,red,blue)|radial-gradient(center,red,blue)|fit-content(10px)|linear-gradient(left,red,blue)|1px 2px,none|2 100px|0 0 100px|safe center|radial-gradient(circle at top left in oklch,red,blue)|2 1 10px|center center|top left|manipulation|steps(2,jump-none)|space|conic-gradient(red,blue)|ellipse()"},
        {"background-position-y",
         "-10px|top|bottom|10px|-50%|center|1e3px|clamp(1px,2%,3px)|calc(1px + 2%)|max(1px,2%)|min(1px,2px)",
         "inset(1px 2px 3px 4px 5px)|translate(1px),rotate(2deg)|circle(1px) border-box|10% 20% 5px|foo(1px)|radial-gradient(10px 20%,red,blue)|0 0 100px|inset red inset 1px 1px|blur(1px 2px)|circle(1px) margin-box|12px/1.5 serif|blur(calc(1px + 1px))|linear-gradient(10% red,blue)|ease|legacy|a|steps(1,jump-both)"},
        {"background-repeat mask-repeat",
         "no-repeat|repeat-x|round|space",
         "url(a) center / cover no-repeat fixed border-box red|no-repeat no-repeat no-repeat|round bevel|inset(10% round 1px / 2px)|inset(1px round 2px)|url(a.png) center/cover no-repeat|url(a.png) no-repeat|'a' 'b'|strict paint|sesame|a 1 / b 2|blur(1%)"},
        {"background-size mask-size",
         "75%|10PX|0|100px|contain|1E3PX|200%|1px 2px|1px auto|min(1px,2px)|1px 2px,3px 4px|calc(1px + 2%)|10% 20%|clamp(1px,2%,3px)|100px 100px|max(1px,2%)|auto 1px|auto auto",
         "0 auto 1|1 2 0px|minmax(auto,1fr)|translate(calc(1px + 2%))|1px 2px red,2px 2px blue|calc(100% - 1px) center|repeating-linear-gradient(red,blue 10px)|blur(1px 2px)|drop-shadow(red 1px 2px 3px)|inset(10% round 1px / 2px)|linear-gradient(red 1px 2px 3px,blue)|foo(1px)|text|default|\"liga\" 0,\"kern\" 1|open-quote \"a\"|size inline-size"},
        {"block-size inline-size min-block-size min-inline-size",
         "100px|1px|0|50%|1%|stretch|auto|min(1px,2px)|calc(1px + 2%)|max(1px,2%)|clamp(1px,2%,3px)",
         "url(a) 1px 2px/3px 4px|1px 2px 3px -4px|none circle(1px)|polygon(evenodd,0 0,1px 1px)|translate( 1px , 2px )|10% 20% 5px|1px 2px inset red|foo(1px)|url(#f) blur(1px)|rect(1px,2px,3px,4px)|1px auto|center left 10px|solid solid|fixed|view-box|oblique -10deg|fill-box"},
        {"border-block border-block-end border-block-start border-inline border-inline-end border-inline-start",
         "currentcolor|transparent|1e3px|medium|thin|red|100px|light-dark(red,blue)|hsl(1 2% 3%)|1px solid|thin solid|rgb(1 2 3 / 50%)|1px solid red|rgb(1,2,3)|red 1px|color-mix(in srgb,red,blue)|oklch(.5 .1 20)|min(1px,2px)|thin dotted currentcolor|red solid 1px",
         "max(1px,2%)|repeating-radial-gradient(red,blue 2px)|radial-gradient(red,blue)|circle(1px) margin-box|scale(1px)|-webkit-gradient(radial,0 0,1,0 0,2,from(red))|1px top|inset(1px 2px 3px 4px)|ellipse(1px 2px)|drop-shadow(1px 2px -1px)|blur(calc(1px + 1px))|-webkit-linear-gradient(90deg,red,blue)|url(a) \"b\"|table-cell|square inside|1|path('M0 0')"},
        {"border-block-color border-inline-color",
         "RED|#FFF|currentcolor|#fff|red|#ffff|transparent|rgb(1 2 3 / 50%)|color-mix(in srgb,red,blue)|red blue|rgb(1,2,3)|hsl(1 2% 3%)|light-dark(red,blue)|oklch(.5 .1 20)",
         "image-set(linear-gradient(red,blue) 1x)|-webkit-linear-gradient(left,red,blue)|inset red inset 1px 1px|linear-gradient(in hsl longer hue,red,blue)|linear-gradient(left,red,blue)|-webkit-radial-gradient(circle,red,blue)|linear-gradient(90deg,red,blue)|red 1px 2px|drop-shadow(1px 2px red)|linear-gradient(red)|radial-gradient(10px,red,blue)|linear-gradient(red,10%,20%,blue)|linear(0)|row wrap|cubic-bezier(0 0 1 1)|width 1s 2s ease|1fr"},
        {"border-block-end-style border-block-start-style border-inline-end-style border-inline-start-style",
         "dashed|inset|solid|hidden|none",
         "image-set(none 1x)|url(a) none|none none none|none,all|none / size|1px solid red|none \"a\"|contain none|none a|inset 1px 2px|none circle(1px)|1px 2px solid|pre|/ cover|\"a\" / url(b)|1E3PX|ew-resize"},
        {"border-block-style border-inline-style",
         "hidden|dashed|none|inset|solid|none none|solid solid",
         "none \"a\"|image-set(none 1x)|1px 2px red inset|inset red inset 1px 1px|url(a) none|hidden visible|contain none|none 1s|red inset 1px 2px|none circle(1px)|none none none|none blur(1px)|calc(1px + 2%)|ellipse(closest-side farthest-side at center)|circle(-1px)|1E3PX|counters(a,\".\")"},
        {"border-block-width border-inline-width",
         "1px|100px|1em|1E3PX|0|thick|1e3px|min(1px,2px)|100px 100px|1px 2px",
         "1px 2px,none|translate3d(1px,2px)|1 2 0px|left top 1px|conic-gradient(red 10px,blue)|-10px|radial-gradient(circle at left 10px top 20%,red,blue)|left 10px center|perspective(-1px)|minmax(1fr,1px)|drop-shadow(1px)|0 0 1px rgba(0,0,0,.5)|pan-x pan-y|condensed|mixed|#ff|pre"},
        {"border-collapse",
         "collapse",
         "nowrap collapse|repeat(0,1fr)|clamp(1px,2%,3px)|translateX(1px)|linear-gradient(red)|1s a"},
        {"border-end-end-radius border-end-start-radius border-start-end-radius border-start-start-radius padding-block padding-inline",
         "1em|100px|1E3PX|10PX|0|1px|1e3px|clamp(1px,2%,3px)|100px 100px|min(1px,2px)|max(1px,2%)|1px 2px|10% 20%|calc(1px + 2%)",
         "top 1px|10px center|left top 1px|1px red 2px|red 1px|url(a) 1px 2px/3px 4px|10px left|inset(1px)|scale(calc(1 + 1))|none blur(1px)|radial-gradient(ellipse 10px 20px at 1px 2px,red,blue)|linear-gradient(red calc(1px + 2%),blue)|linear-gradient()|margin-box|radial-gradient(closest-side,red,blue)|circle(50%)|small-caps small-caps"},
        {"border-radius",
         "0|200%|1E3PX|100px|1e3px|50%|10px|1px 2px 3%|1px 2px|1px / 2px|clamp(1px,2%,3px)|10% 20% 5%|0 0 100px|max(1px,2%)|1px 2px 3px|1px 2px 3px 4px / 1px|10% 20% 5px|calc(1px + 2%)|10px 20px 30px|min(1px,2px)|10% 20%",
         "left 10px top 20px|inset(1px round 2px)|red 1px|radial-gradient(10px 20%,red,blue)|1px 2px red,2px 2px blue|top left 10px|1px 2px inset|perspective(1px)|radial-gradient(circle at left 10px top 20%,red,blue)|0 0 1px rgba(0,0,0,.5)|translateZ(1px)|conic-gradient(from 90deg at 1px 2px,red,blue)|ease ease ease 1s|-webkit-gradient(linear,left,right)|a 1s steps(2)|-webkit-radial-gradient(circle,red,blue)|block"},
        {"border-spacing",
         "1E3PX|1em|100px|1px|0|10px|1e3px|min(1px,2px)|1px 2px|100px 100px",
         "repeat(auto-fill,1px) repeat(auto-fill,1px)|translate(1px)|repeat(auto-fit,100px) 1fr|1px top|repeating-linear-gradient(red,blue 10px)|translate(calc(1px + 2%))|minmax(1px)|scale(1px)|radial-gradient(circle 10px 20px,red,blue)|perspective(-1px)|10% 20% 5px|drop-shadow(1px 2px 3px red)|add|hue-rotate(0)|a 1s,b 2s|-webkit-gradient(linear,left,right)|scroll-position"},
        {"box-shadow",
         "none|0 0 1px rgba(0,0,0,.5)|1px 2px red inset|1px 2px red,2px 2px blue|1px 2px 3px|1px 2px 3px 4px|1px 2px inset red|1px 2px inset|1px 2px|10px 20px 30px|100px 100px|red 1px 2px|1px 2px 3px red,2px 2px|1px 2px 3px -4px|inset 1px 2px 3px 4px red",
         "none none none|1 2 0px|center center 5px|1px solid red|translate(calc(1px + 2%))|red 1px|red url(a) 1px 2px|top 10px|all 1s,none|10% 20% 5px|radial-gradient(10%,red,blue)|radial-gradient(circle at top left in oklch,red,blue)|normal|nowrap|isolate-override|steps(1,jump-both)|text"},
        {"box-sizing",
         "content-box|border-box",
         "url(a) center / cover no-repeat fixed border-box red|circle(1px) border-box|border-box circle(1px)|minmax(1px)|break-word|embed|1 / 2 / 3 / 4|visible"},
        {"break-inside",
         "auto|avoid-column|avoid",
         "auto auto|1 0 auto|auto 1 / 2|auto 2|1 auto|repeat(auto-fill,auto)|auto / auto|contain auto|minmax(auto,1fr)|auto 16/9|1fr repeat(2,10px) auto|1 1 auto|serif|polygon(nonzero, 0 0)|allow-discrete|opacity,1s|space-around"},
        {"clip",
         "auto|rect(1px 2px 3px 4px)|rect(1px,2px,3px,4px)",
         "1px 2px 3px red,2px 2px|radial-gradient(10px,red,blue)|left top 10px|blur(2px)|polygon(0 0,1px 1px,2px 2px)|drop-shadow(1px 2px 3px red)|translate(1px) none|radial-gradient(circle at left 10px top 20%,red,blue)|red solid 1px|auto 1|0 auto 1|sepia(1) blur(1px)|radial-gradient(10%,red,blue)|scale(1,2,3)|disc inside url(a)|saturate(200%)|static"},
        {"clip-path",
         "padding-box|fill-box|content-box|view-box|none|margin-box|border-box|circle(50% at left 10px top 20px)|inset(10% round 1px / 2px)|url(#a)|polygon(nonzero, 0 0)|circle(1px at center)|circle()|circle(10px)|inset(1px round 2px)|ellipse(1px 2px)|border-box circle(1px)|url(\"#a\")|circle(at 10px)|circle(closest-side at left top)|circle(1px) border-box",
         "left top|drop-shadow(red 1px 2px 3px)|perspective(none)|linear-gradient(to left,red,blue)|-webkit-linear-gradient(top left,red,blue)|image-set(\"a\" type(\"image/png\"))|100px 2|top|conic-gradient(red 10px,blue)|linear-gradient(red calc(1px + 2%),blue)|center left 10px|1px 2px,3px 4px|'a' 'b'|flat|subgrid [a]|conic-gradient(in hsl,red,blue)|pointer"},
        {"column-count",
         "10|1000|1|100|+5|700|1001|calc(100 + 1)|calc(1 + 1)",
         "calc(1fr + 1px)|translate(calc(1px + 2%))|blur(calc(1px + 1px))|0 auto 1|1 1 calc(1px + 1%)|minmax(auto,1fr)|calc(1px + 1)|1 0 auto|calc(1px + 2%)|auto auto|1px auto|auto 1|small-caps small-caps|inset(1px)|y proximity|perspective(0)|50% 2"},
        {"column-gap row-gap",
         "normal|1e3px|1px|10PX|1em|100px|10px|max(1px,2%)|min(1px,2px)|calc(1px + 2%)|clamp(1px,2%,3px)",
         "sepia(1) blur(1px)|radial-gradient(-1px,red,blue)|circle(-1px)|repeat(auto-fill,10px)|inset(1px round 2px)|drop-shadow(1px 2px 3px)|circle(50% at left 10px top 20px)|1px top|drop-shadow(1px 2px red)|-webkit-radial-gradient(center,10px 20px,red,blue)|auto 1px|1px 2px -3px|1,2,3|url(a) center / cover no-repeat fixed border-box red|url(\"a b.png\")|full-width|10% 20% 5%"},
        {"column-span",
         "all|none",
         "none / size|none none|1px 2px,none|none / none|none \"a\"|perspective(none)|none a|contain none|none none none|translate(1px) none|all 1s,none|counter(a,none)|size inline-size|mixed|translate(calc(1px + 2%))|50%|1px 2px"},
        {"column-width",
         "10px|10PX|1px|auto|0|100px|1em|min(1px,2px)",
         "drop-shadow(1px 2px 3px red)|circle(1px) margin-box|translate(1px)|0 0 1px rgba(0,0,0,.5)|red 1px|sepia(1),blur(1px)|2 1 10px|conic-gradient(from 90deg at 1px 2px,red,blue)|1px 2px 3px 4px|center left 10px|1px top|polygon(evenodd,0 0,1px 1px)|end|\"-\" outside|row row|conic-gradient(red,blue)|cubic-bezier(0 0 1 1)"},
        {"columns",
         "100|10px|700|1000|1px|10|1E3PX|auto 1|calc(1 + 1)|100px 2|1 auto|2 100px|auto 2|calc(100 + 1)|min(1px,2px)|auto auto|100px 1|auto 1px|1px auto",
         "repeat(auto-fill,minmax(10px,1fr))|url(a.cur),auto|right 10px bottom 20%|1px 2px 3px 4px 5px|1em hanging|left 10px top 20px|sepia(1),blur(1px)|-1px|translateX(1px)|drop-shadow(1px 2px 3px)|drop-shadow(red 1px 2px 3px)|1px 2px inset|1e3|1 / 2|TRANSLATE(1PX)|url(a),red|a / b"},
        {"contain",
         "style|size|inline-size|content|none|paint|strict|layout paint|layout size paint style|size layout",
         "none a|all 1s,none|none none none|url(a) none|none,all|strict paint|translate(1px) none|none / none|a / inline-size|image-set(none 1x)|1px 2px,none|none 1s|pinch-zoom|circle(at 10px)|steps(1,foo)|opacity 1s ease-in 2s|minmax(1px,1fr)"},
        {"container",
         "dashed|reverse|multiply|alpha|thin|left|manipulation|inline start|size layout|hidden visible|center center|left left|unsafe end|thin medium thick|last baseline|small-caps tabular-nums|row row|ease linear|nowrap collapse|x mandatory|round bevel",
         "linear-gradient(to left top,red,blue)|all 1s,none|conic-gradient(red 10px,blue)|oblique 0|conic-gradient(from 0,red,blue)|radial-gradient(10px 20%,red,blue)|linear-gradient(red)|-webkit-linear-gradient(to left,red,blue)|linear-gradient(red 10%,blue)|span 2 / 3|radial-gradient(circle 10px 20px,red,blue)|steps(1,foo)|saturate(200%)|1 1 calc(1px + 1%)|scale3d(1,2)|-1s|75%"},
        {"container-name",
         "break-spaces|static|pre-line|table|all|contain|vertical|left top|small-caps small-caps|row wrap|solid solid|thin dotted currentcolor|red blue|layout paint|unsafe end|left left|size layout|wrap row|span a|tabular-nums proportional-nums|a b",
         "1px top|drop-shadow(red 1px 2px 3px)|linear-gradient(red)|linear-gradient(1,red,blue)|linear-gradient(red,10%,20%,blue)|circle(closest-side at left top)|linear-gradient(0,red,blue)|opacity,transform|1 stretch|1fr / auto-flow dense|linear-gradient(to left,red,blue)|subgrid repeat(2,[a])|repeat(0,1fr)|url(#f)|700|'a' / 'b'|saturate(200%)"},
        {"content",
         "none|\"a\"|\"ligaa\"|\"liga\"|normal|'li'|open-quote|image-set('a.png' 1x)|counter(a,lower-roman)|linear-gradient(red 10%,blue)|counter(a,none)|-webkit-gradient(linear,left top,left bottom,from(red),to(blue))|conic-gradient(red,20deg,blue)|linear-gradient(to left,red,blue)|image-set(\"a\" 96dpi)|conic-gradient(from 0,red,blue)|repeating-linear-gradient(red,blue 10px)|linear-gradient(red)|radial-gradient(ellipse 10px 20px at 1px 2px,red,blue)|counters(a,\".\")|counter(a,decimal)",
         "decimal|linear-gradient(10% red,blue)|translate(1px),rotate(2deg)|repeat(auto-fit,minmax(10px,1fr))|1px 2px red inset|drop-shadow(red 1px 2px 3px)|blur(2px)|url(a),red|1px 2px 3px|blur(calc(1px + 1px))|linear-gradient(left,red,blue)|1px / 2px|italic|block|vertical-rl|1 1 0|thin dotted currentcolor"},
        {"counter-increment counter-reset",
         "manipulation|center|transform|a-start|alternate|not-allowed|transparent|layout size paint style|contain auto|span 2 a|visible visible visible|layout layout|left left|span -1|no-repeat no-repeat no-repeat|ease linear|span a 2|solid solid|layout paint|inside disc|span 2",
         "top 1px|10px left|red solid 1px|conic-gradient(red,20deg,blue)|linear-gradient(in oklab to left,red,blue)|open-quote \"a\"|1px 2px,none|radial-gradient(at top,red,blue)|counter(a,none)|linear-gradient(to left right,red,blue)|radial-gradient(10px,red,blue)|linear-gradient(1,red,blue)|TRANSLATE(1PX)|translate3d(0,0,0)|image-set()|Arial,sans-serif|#ffff"},
        {"direction",
         "ltr|rtl",
         "a 1s linear 3|allow-discrete|cross-fade(url(a),url(b))|blur(calc(1px + 1px))|10"},
        {"flex",
         "700|1e3px|1|+5|75%|100px|1001|max(1px,2%)|0 0 100px|1 2 0px|1 1|min(1px,2px)|1 1 0%|100px 1|1 content|1 1 max-content|50% 2|1 stretch|1 1 0|2 1 10px|1 0 auto",
         "1px 2px -3px|none,all|scale(1px)|none \"a\"|ellipse(1px 2px)|repeat(auto-fill,1px) repeat(auto-fill,1px)|translate(1px 2px)|minmax(min-content,max-content)|none circle(1px)|circle(1px) margin-box|inset(1px 2px 3px 4px)|circle(10px)|2 2 2 2|pan-x pan-y|steps(2)|span 0|repeat(2,1fr)"},
        {"flex-basis",
         "fit-content|75%|max-content|stretch|50%|1E3PX|10px|max(1px,2%)|min(1px,2px)|calc(1px + 2%)|clamp(1px,2%,3px)",
         "auto 1|translate(1px,2%)|foo(1px)|scale(calc(1 + 1))|left top 1px|1px 2px red,2px 2px blue|calc(1fr + 1px)|calc(100% - 1px) center|translate3d(1px,2px,3px)|conic-gradient(from 90deg at 1px 2px,red,blue)|scale(1px)|perspective(-1px)|symbols('a')|both|url(a) cover|span a 2|counter(a,decimal)"},
        {"flex-flow",
         "row|wrap-reverse|nowrap|row-reverse|column|wrap|wrap row|row wrap",
         "row row|nowrap collapse|skew(1deg)|linear-gradient(red,10%)|radial-gradient(-1px,red,blue)|/ cover|linear-gradient(red,10%,20%,blue)"},
        {"flex-grow flex-shrink",
         "+5|1e3|1|1001|1.5|450.5|.5|calc(1 + 1)|calc(100 + 1)",
         "calc(1px + 1)|calc(1px + 2%)|linear-gradient(red calc(1px + 2%),blue)|calc(1fr + 1px)|1 1 calc(1px + 1%)|blur(calc(1px + 1px))|calc(100% - 1px) center|translate(calc(1px + 2%))|scale(calc(1 + 1))|rotate(calc(1deg + 1rad))|rgba(1,2)|blur(-1px)|italic 10deg|sRGB|10% 20% 5px"},
        {"font-feature-settings",
         "\"liga\"|normal|\"wght\" 400|\"liga\" 0,\"kern\" 1|'liga' off|'liga' 1|\"liga\" on",
         "\"liga\" 1.5|liga|translateX(1px)|x|auto auto|contrast(2)|12px serif"},
        {"font-size",
         "50%|1e3px|1em|medium|10px|larger|0|clamp(1px,2%,3px)|min(1px,2px)|calc(1px + 2%)|max(1px,2%)",
         "radial-gradient(10px 20%,red,blue)|sepia(1),blur(1px)|inset(1px 2px 3px 4px)|minmax(1fr,1px)|rotate(calc(1deg + 1rad))|radial-gradient(circle at left 10px top 20%,red,blue)|1px 2px inset|1px 2px solid|blur(1px 2px)|100px 1|100px 100px|circle(at 1px 2px 3px)|hue-rotate(1)|under|round|a|self-start"},
        {"font-style",
         "italic|oblique|normal|oblique 10deg|oblique -10deg",
         "translate(1px),rotate(2deg)|skew(1deg,2deg)|1 2 3 10deg|linear-gradient(90deg in oklab,red,blue)|10deg 1 2 3|rotateX(10deg)|oblique 10|oblique 0|x 10deg|conic-gradient(at center from 1deg,red,blue)|10deg|conic-gradient(from 90deg at 1px 2px,red,blue)|max(1px,2%)|radial-gradient(10px 20%,red,blue)|column|flex|[x] \"a\" 1px [y] \"b\""},
        {"font-variant",
         "common-ligatures|none|no-common-ligatures|historical-forms|text|normal|ruby|small-caps tabular-nums",
         "tabular-nums proportional-nums|none none|none \"a\"|none,all|counter(a,none)|none 1s|none / none|all 1s,none|perspective(none)|url(a) none|none / size|translate(1px) none|'li'|ease linear|rotate(10)|steps(1,foo)|blur()"},
        {"font-variant-ligatures",
         "common-ligatures|no-common-ligatures|normal|none",
         "none none none|1px 2px,none|none / size|contain none|counter(a,none)|url(a) none|translate(1px) none|none / none|perspective(none)|none 1s|none,all|image-set(none 1x)|\"a\"|inset(1px 2px 3px 4px)|fixed|rotate(1turn)|radial-gradient(10px 20%,red,blue)"},
        {"font-weight",
         "700|bold|1.5|normal|+5|lighter|1|calc(100 + 1)|calc(1 + 1)",
         "linear-gradient(red calc(1px + 2%),blue)|translate(calc(1px + 2%))|rotate(calc(1deg + 1rad))|1 1 calc(1px + 1%)|bold 700|calc(1px + 1)|bold 12px Arial|calc(1fr + 1px)|calc(100% - 1px) center|blur(calc(1px + 1px))|calc(1px + 2%)|scale(calc(1 + 1))|small-caps small-caps|space|balance|pan-x pan-y|preserve-3d"},
        {"gap",
         "1px|10px|1%|1E3PX|1em|10PX|200%|calc(1px + 2%)|100px 100px|min(1px,2px)|max(1px,2%)|1px 2px|clamp(1px,2%,3px)|10% 20%",
         "1px 2px 3px 4px / 1px|radial-gradient(10px 20%,red,blue)|ellipse(1px)|drop-shadow(1px 2px 3px red)|translate(1px) none|translate3d(1px,2px,3px)|inset 1px 2px 3px 4px red|repeat(auto-fill,minmax(1fr,10px))|drop-shadow(1px 2px -1px)|red 1px 2px|calc(1 + 1)|100px 1|optimizeLegibility|flat|none / none|TRANSLATE(1PX)|repeat(2)"},
        {"grid",
         "'li'|\"lig\"|\"\\201C\"|\"ligaa\"|'x'|\"a\"|\"liga\"|1px 2px 3px 4px / 1px|100px 1fr / 1fr|'a b' 'c d'|auto-flow / 1fr|[x] \"a\" 1px [y] \"b\"|1px / 2px|\"a\" \"b\"|1fr / auto-flow dense|'a' 'b'|auto-flow dense 1px / 1fr|\"a b\" 1fr / 1fr 1fr|none / none|auto / auto",
         "1px top|repeat(auto-fill,minmax(10px,1fr))|url(#f) blur(1px)|bold 12px Arial|translate(1px) none|ellipse(1px)|blur(1px 2px)|min(1px,2px)|1px 2px inset red|inset(10% round 1px / 2px)|auto 2|repeat(auto-fill,minmax(1fr,10px))|upright|cross-fade(url(a),url(b))|\"-\" outside|linear-gradient(to left,red,blue)|\"wght\" 400"},
        {"grid-area",
         "isolate-override|infinite|justify-all|emoji|element|16/9|stroke|calc(1 + 1)|a 1 / b 2|auto / auto|2 span|1 a|span 2 / span 2|a / inline-size|span 2 a|oblique 10|-1 a|1 stretch|a -1|1 / 2|a 1",
         "width 1s 2s ease|opacity,transform|1px left|linear-gradient(,red,blue)|top 1px|none none none|-webkit-linear-gradient(top left,red,blue)|minmax(min-content,max-content)|small-caps small-caps|radial-gradient(10px 20%,red,blue)|calc(1fr + 1px)|none 1s|cubic-bezier(2,0,0,0)|\"a\"|-1fr|10px 20px 30px|1 1 0"},
        {"grid-auto-columns grid-auto-rows",
         "1E3PX|200%|1em|0|min-content|100px|1%|10% 20%|minmax(0,1fr)|10% 20% 5%|auto 1px|100px 100px|minmax(1px,1fr)|1px 2px 3px 4px|10% 20% 5px|minmax(min-content,max-content)|1fr 1fr|1px 2px 3px 4px 5px|calc(1px + 2%)|1px 2px 3px|1px 2px 3%",
         "underline wavy 2px|1px 2px 3px -4px|translate(1px) none|drop-shadow(1px 2px 3px red)|auto 16/9|calc(100% - 1px) center|translate(1px)rotate(2deg)|2 100px|radial-gradient(circle 10px 20px,red,blue)|minmax(1px)|inset red inset 1px 1px|radial-gradient(circle at left 10px top 20%,red,blue)|alpha|mandatory|crisp-edges|image-set(\"a.png\" 1x,\"b.png\" 2x)|conic-gradient(red,20deg,blue)"},
        {"grid-auto-flow",
         "row|dense|column",
         "row wrap|1fr / auto-flow dense|wrap row|auto-flow dense 1px / 1fr|row row|non-scaling-stroke|none / size|foo(1px)|linear(0,1)|red 1px"},
        {"grid-column grid-row",
         "always|not-allowed|static|all|right|smaller|1/2|span a|bold 700|a 1 / b 2|span a 2|-1 a|1 a|oblique 10|calc(100 + 1)|auto / auto|none / none|1 / 2|2 span|a / inline-size|a 1",
         "linear-gradient(red,10%)|conic-gradient(red,blue)|top left 10px|-webkit-linear-gradient(left,red,blue)|row row|calc(1px + 2%)|radial-gradient(circle at top left in oklch,red,blue)|linear-gradient(to left right,red,blue)|radial-gradient(-1px,red,blue)|1s ease-in-out a,2s linear b|url(a) cover|radial-gradient(circle,red,blue)|1px 2px 3px 4px / 1px|layout layout|drop-shadow(1px)|10px 20px 30px|75%"},
        {"grid-column-end grid-column-start grid-row-end grid-row-start",
         "space-between|vertical|from-image|inline|zoom-in|pre-line|fill|a 1|span 2|span a 2|a -1|-1 a|2 span|5 fill|calc(100 + 1)|1 content|calc(1 + 1)|oblique 10|span a|bold 700|1 a",
         "light-dark(red,blue)|url(a.cur),auto|repeat(auto-fill,auto)|\"liga\"|row row|/ cover|-webkit-linear-gradient(to left,red,blue)|calc(1px + 1)|12px serif|left 10px center|calc(1fr + 1px)|repeating-linear-gradient(red,blue 10px)|-10px|2dppx|10% 20% 5px|1 1 1|1 2"},
        {"grid-template",
         "\"liga\"|none|\"ligaa\"|\"a\"|'li'|\"lig\"|\"\\201C\"|[x] \"a\" 1px [y] \"b\"|\"a b\" 1fr / 1fr 1fr|auto / auto|1px / 2px|'a b' 'c d'|'a' 'b'|100px 1fr / 1fr|\"a\" \"b\"|none / none|1px 2px 3px 4px / 1px",
         "translate3d(1px,2px)|none circle(1px)|blur(2px)|translate(1px)|left 10px center|1px 2px red inset|circle(1px at center)|blur(calc(1px + 1px))|minmax(1px)|0 0 1px rgba(0,0,0,.5)|radial-gradient(circle 10px 20px,red,blue)|left 10px top|repeat-x|hsl(1 2% 3%)|matrix3d(1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1)|color-mix(in srgb,red,blue)|-webkit-radial-gradient(center,circle cover,red,blue)"},
        {"grid-template-columns grid-template-rows",
         "1fr|200%|.5fr|1%|75%|max-content|1px|max(1px,2%)|repeat(auto-fill,minmax(10px,1fr))|subgrid [a]|[a] 1fr [b] 2fr [c]|minmax(0,1fr)|1px 2px 3%|calc(1px + 2%)|repeat(auto-fit,minmax(10px,1fr))|minmax(auto,1fr)|clamp(1px,2%,3px)|repeat(2,1fr)|minmax(min-content,max-content)|10px 20px 30px|subgrid repeat(2,[a])",
         "2 1 10px|drop-shadow(1px 2px 3px 4px)|0 0 1px rgba(0,0,0,.5)|repeat(auto-fill,1fr)|border-box circle(1px)|none 1s|radial-gradient(10px 20%,red,blue)|left top 10px|translate(1px)rotate(2deg)|all 1s,none|ellipse(1px)|minmax(1fr,1px)|dense|counters(a,\".\")|row wrap|span a 2|opacity,transform"},
        {"inset margin",
         "-1%|auto|1E3PX|1e3px|200%|1px|10PX|1px 2px 3px|max(1px,2%)|1px 2px 3px -4px|1px 2px|0 0 100px|clamp(1px,2%,3px)|10px 20px 30px|min(1px,2px)|1px 2px 3%|auto 1px|10% 20%|10% 20% 5px|1px auto|1px 2px 3px 4px",
         "repeat(auto-fill,10px)|border-box circle(1px)|1px 2px solid|auto / auto|inset(1px round 2px)|1px left|translate3d(1px,2px,3px)|url(a.cur),auto|radial-gradient(-1px,red,blue)|10px top|inset(1px)|1 0 auto|translateZ(10%)|1 1 1|1fr / auto-flow dense|opacity 1s,color 2s|pre"},
        {"inset-block inset-inline margin-block margin-inline",
         "10px|1px|75%|-1%|1e3px|auto|200%|calc(1px + 2%)|auto 1px|10% 20%|1px 2px|clamp(1px,2%,3px)|min(1px,2px)|max(1px,2%)|100px 100px|1px auto|auto auto",
         "1 1 auto|1px solid red|border-box circle(1px)|ellipse(1px 2px)|none blur(1px)|1px 2px 3px 4px / 1px|1px 2px,3px 4px|sepia(1),blur(1px)|left 10px center|radial-gradient(circle at left 10px top 20%,red,blue)|translate3d(1px,2px)|inset(1px round 2px)|flat|all 1s,none|1 2|opacity 1s ease-in 2s|mixed"},
        {"inset-block-end inset-block-start inset-inline-end inset-inline-start margin-block-end margin-block-start margin-bottom margin-inline-end margin-inline-start margin-left margin-right margin-top text-underline-offset",
         "100px|0|10PX|-10px|1px|auto|1%|max(1px,2%)|calc(1px + 2%)|min(1px,2px)|clamp(1px,2%,3px)",
         "circle(50% at left 10px top 20px)|inset(1px round 2px)|1px / 2px / 3px|2 1 10px|blur(calc(1px + 1px))|blur(-1px)|top 10px|1px top|left top 1px|repeat(auto-fill,auto)|1fr repeat(2,10px) auto|circle(1px) url(#a)|inset()|hue-rotate(0)|table|-webkit-image-set(url(a) 1x,url(b) 2x)|scale(1,2)"},
        {"isolation",
         "isolate|auto",
         "repeat(auto-fill,auto)|1 0 auto|auto 1px|auto auto|1 auto|1fr repeat(2,10px) auto|url(a.cur),auto|contain auto|1px auto|auto / auto|auto 1|0 auto 1|-webkit-linear-gradient(left,red,blue)|rotate3d(1,0,0)|skew(1deg)|invert(1)|red url(a) 1px 2px"},
        {"line-height",
         "+5|1em|1001|100px|0|1%|10px|calc(1px + 2%)|calc(1 + 1)|calc(100 + 1)|clamp(1px,2%,3px)|max(1px,2%)|min(1px,2px)",
         "underline wavy 2px|rect(1px 2px 3px 4px)|1px 2px 3px 4px / 1px|conic-gradient(red 10px,blue)|circle(50% at left 10px top 20px)|1fr repeat(2,10px) auto|fit-content(10px)|blur(1px 2px)|drop-shadow(1px 2px)|1px auto|2 1 10px|red url(a) 1px 2px|10deg|minmax(auto,1fr)|linear-gradient(in hsl longer hue,red,blue)|cubic-bezier(0,-1,1,2)|auto-flow / 1fr"},
        {"list-style",
         "dashed|static|mixed|currentcolor|darken|italic|alternate|none none|repeating-conic-gradient(red 0 10%,blue 0 20%)|-webkit-gradient(radial,0 0,1,0 0,2,from(red))|linear-gradient(90deg in oklab,red,blue)|radial-gradient(circle at left 10px top 20%,red,blue)|-webkit-gradient(linear,left top,left bottom,from(red),to(blue))|linear-gradient(0,red,blue)|-webkit-gradient(linear,0 0,0 100%,color-stop(.5,red))|\"-\" outside|radial-gradient(10px,red,blue)|image-set(\"a\" type(\"image/png\"))|linear-gradient(in hsl longer hue,red,blue)|image-set(\"a\" 1x type(\"image/png\"))|repeating-linear-gradient(red,blue 10px)",
         "red url(a) 1px 2px|rect(1px 2px 3px 4px)|translate(1px)rotate(2deg)|url(a) / \"alt\"|translate(1px)|image-set()|1 1 max-content|radial-gradient(center,red,blue)|\"a\" / url(b)|sepia(1) blur(1px)|10px|calc(1fr + 1px)|2 2|scale3d(1,2,3)|inset()|steps(0)|translate3d(0,0,0)"},
        {"list-style-type",
         "sub|multiply|inline-block|each-line|sticky|oblique|a",
         "inset(10% round 1px / 2px)|linear-gradient(red,10%,blue)|1px 2px inset red|radial-gradient(circle at top left in oklch,red,blue)|radial-gradient(10px 20%,red,blue)|1 stretch|\"liga\" on|auto 1|url(a.png) center/cover no-repeat|1px 2px 3px red,2px 2px|subgrid repeat(2,[a])|/ cover|a 1 b 2|rotate(1rad)|a / b|image-set(\"a\" -1x)|a 1s,b 2s"},
        {"mask",
         "no-repeat|content-box|75%|50%|-50%|10PX|1px|conic-gradient(from 90deg at 1px 2px,red,blue)|radial-gradient(circle at left 10px top 20%,red,blue)|left top 1px|10px top|-webkit-linear-gradient(left,red,blue)|-webkit-linear-gradient(90deg,red,blue)|image-set('a.png' 1x)|left 10px center|left top 10px|clamp(1px,2%,3px)|linear-gradient(in hsl longer hue,red,blue)|radial-gradient(10px 20%,red,blue)|center left 10px|linear-gradient(in hsl,red,blue)",
         "linear-gradient(10% red,blue)|/ cover|1px solid red|polygon(0 0,1px 1px,2px 2px)|oblique -10deg|red url(a) 1px 2px|none blur(1px)|center center 5px|rotate(10deg)|border-box circle(1px)|top 10px|blur(-1px)|grab|2dppx|5 fill|opacity,transform|span 0"},
        {"mask-clip mask-origin",
         "fill-box|padding-box|view-box|border-box|content-box",
         "url(a) center / cover no-repeat fixed border-box red|circle(1px) border-box|border-box circle(1px)|subgrid [a]|repeating-linear-gradient(red,blue 10px)|translate(1px) none|capitalize|circle(10px)"},
        {"mask-composite",
         "add|exclude",
         "linear-gradient(0,red,blue)|1/2|linear-gradient(to left right,red,blue)|a 1.5|50%"},
        {"mask-mode",
         "luminance|alpha",
         "hue-rotate()|translate3d(0,0,0)|1 2 3 4|10px left|1em"},
        {"mask-position",
         "-1px|-10px|right|-50%|center|1em|top|center center|100px 100px|10% 20%|max(1px,2%)|calc(1px + 2%)|left 1px|1px top|1px 2px|clamp(1px,2%,3px)|right 10px bottom 20%|10px top|left top|10px center|top left",
         "linear-gradient(left,red,blue)|12px/1.5 serif|1 1 calc(1px + 1%)|drop-shadow(1px 2px 3px red)|translate(calc(1px + 2%))|circle(at 1px 2px 3px)|blur(-1px)|1px 2px 3px 4px 5px|1px 2px 3%|1px 2px solid|translate(1px)rotate(2deg)|calc(100 + 1)|'liga' off|linear-gradient(red,blue)|rotate(10)|contain|cross-fade(url(a),url(b))"},
        {"max-block-size max-inline-size",
         "stretch|1em|50%|0|fit-content|200%|none|min(1px,2px)|calc(1px + 2%)|max(1px,2%)|clamp(1px,2%,3px)",
         "12px/1.5 serif|1px red 2px|repeating-radial-gradient(red,blue 2px)|border-box circle(1px)|blur(-1px)|1 1 calc(1px + 1%)|circle(at 1px 2px 3px)|circle(1px) border-box|1px 2px 3px 4px|radial-gradient(ellipse 10px,red,blue)|1px 2px red,2px 2px blue|1px / 2px|transparent|multiply|inside disc|saturate(200%)|steps(2)"},
        {"mix-blend-mode",
         "screen|darken|plus-lighter|multiply|normal",
         "rotate(10deg)|a 1s steps(2)|a 1.5|x|width 1s 2s ease"},
        {"object-position perspective-origin",
         "right|-10px|center|-50%|top|100px|75%|calc(100% - 1px) center|10px center|10% 20%|right 10px bottom 20%|1px top|center center|left top|left 1px|top left|min(1px,2px)|max(1px,2%)|left 10px top 20px|1px 2px|calc(1px + 2%)",
         "border-box circle(1px)|10px left|repeat(auto-fill,minmax(10px,1fr))|translate(calc(1px + 2%))|translate(1px,2px,3px)|drop-shadow(red 1px 2px 3px)|translate(1px) rotate(2deg)|radial-gradient(10px 20%,red,blue)|rect(1px,2px,3px,4px)|[x] \"a\" 1px [y] \"b\"|circle(at 10px)|1px 2px 3px 4px|translate()|a b 1s|space-evenly|1ms|url(a) / \"alt\""},
        {"opacity",
         "10|-1%|.5|+5|1001|450.5|1000|calc(1 + 1)|calc(100 + 1)",
         "calc(1px + 1)|1 1 calc(1px + 1%)|blur(calc(1px + 1px))|scale(calc(1 + 1))|calc(100% - 1px) center|translate(calc(1px + 2%))|calc(1fr + 1px)|calc(1px + 2%)|rotate(calc(1deg + 1rad))|linear-gradient(red calc(1px + 2%),blue)|red 1px 2px|steps(1,start)|minmax(1px,1fr)|none|Arial,sans-serif"},
        {"outline",
         "currentcolor|10PX|transparent|thick|1e3px|10px|#ffff|color-mix(in srgb,red,blue)|thin solid|hsl(1 2% 3%)|1px solid|red solid 1px|rgb(1,2,3)|min(1px,2px)|thin dotted currentcolor|auto 1px|rgb(1 2 3 / 50%)|light-dark(red,blue)|1px auto|red 1px|1px solid red",
         "none,all|linear-gradient(red blue)|auto 1 / 2|translate( 1px , 2px )|red,url(a)|translate(1px 2px)|circle(1px) url(#a)|1px 2px,3px 4px|-webkit-linear-gradient(to left,red,blue)|1 1 auto|inset(1px 2px 3px 4px 5px)|left top 10px|scale(calc(1 + 1))|transform|both|exclude|start"},
        {"outline-offset scroll-margin-block-end scroll-margin-block-start scroll-margin-bottom scroll-margin-inline-end scroll-margin-inline-start scroll-margin-left scroll-margin-right scroll-margin-top",
         "100px|1E3PX|10px|-10px|0|1e3px|10PX|min(1px,2px)",
         "1em hanging|circle(1px) margin-box|polygon(0 0,1px 1px,2px 2px)|linear-gradient(red calc(1px + 2%),blue)|translate(1px) rotate(2deg)|100px 1|10px top|blur(calc(1px + 1px))|1px 2px inset red|repeat(auto-fit,100px) 1fr|translate3d(1px,2px,3px)|1px 2px 3px 4px|a-start|add|linear-gradient(1,red,blue)|a 1s|\"a\" / url(b)"},
        {"overflow",
         "visible|hidden|scroll|clip|auto|auto auto|hidden visible",
         "1 1 auto|1 auto|url(a.cur),auto|repeat(auto-fill,auto)|1 0 auto|0 auto 1|auto / auto|minmax(auto,1fr)|1px auto|auto 16/9|auto 1 / 2|auto 1px|linear-gradient(red,10%,blue)|border-box|-10px|small-caps|inline start"},
        {"overflow-x overflow-y",
         "scroll|auto|hidden|visible|clip",
         "auto 1px|1 auto|1px auto|repeat(auto-fill,auto)|auto 16/9|visible visible visible|contain auto|minmax(auto,1fr)|1 1 auto|auto 1|url(a.cur),auto|auto auto|counter(a,none)|1s a|linear-gradient(in hsl,red,blue)|translate(1px) rotate(2deg)|rtl"},
        {"padding",
         "10PX|1px|75%|1e3px|200%|100px|10px|calc(1px + 2%)|clamp(1px,2%,3px)|max(1px,2%)|1px 2px|100px 100px|1px 2px 3px 4px|10px 20px 30px|1px 2px 3%|1px 2px 3px|0 0 100px|10% 20% 5px|10% 20%|min(1px,2px)|10% 20% 5%",
         "blur(1px 2px)|inset(1px 2px 3px 4px)|left top 1px|1px / 2px|1px top|inset(1px round 2px)|conic-gradient(red 10px,blue)|scale(calc(1 + 1))|12px/1.5 serif|red url(a) 1px 2px|1px 2px 3px 4px / 1px|translate(1px) none|conic-gradient(from 0,red,blue)|y proximity|sub|url(a) cover|url(a) / \"alt\""},
        {"padding-block-end padding-block-start padding-bottom padding-inline-end padding-inline-start padding-left padding-right padding-top",
         "1px|1em|75%|1%|10px|1E3PX|10PX|clamp(1px,2%,3px)|max(1px,2%)|calc(1px + 2%)|min(1px,2px)",
         "1px 2px 3%|conic-gradient(from 90deg at 1px 2px,red,blue)|conic-gradient(red 10px,blue)|inset red inset 1px 1px|left top 10px|translate(1px)rotate(2deg)|1 1 calc(1px + 1%)|right 10px bottom 20%|drop-shadow(1px 2px 3px red)|center left 10px|12px/1.5 serif|rect(1px,2px,3px,4px)|subgrid [a] [b]|a 1 b 2|#ff|\"ligaa\"|rotate3d(1,0,0,45deg)"},
        {"perspective",
         "none|1px|10px|1E3PX|1e3px|0|100px|min(1px,2px)",
         "10px left|linear-gradient(red 1px 2px 3px,blue)|sepia(1) blur(1px)|100px 100px|translate(1px),rotate(2deg)|center left 10px|1px 2px inset red|left 10px top|auto 1px|red solid 1px|[x] \"a\" 1px [y] \"b\"|sepia(1),blur(1px)|span 2 / 3|pinch-zoom|conic-gradient(from 90deg,red,blue)|-1s|\"\\201C\""},
        {"rotate",
         "0deg|none|90deg|10deg|x 10deg|1 2 3 10deg|10deg x|10deg 1 2 3",
         "1px 2px,none|translate(1px),rotate(2deg)|rotate(calc(1deg + 1rad))|none / size|none blur(1px)|linear-gradient(90deg in oklab,red,blue)|none,all|none circle(1px)|oblique -10deg|skew(1deg,2deg)|rotate3d(1,0,0,45deg)|hue-rotate(1deg)|auto 2|repeat-x|nonzero|1px 2px -3px|top"},
        {"scale",
         "-50%|+5|.5|100|200%|1000|75%|calc(100 + 1)|1 1 0|1 1 0%|1 1 1|-1 1|1 2|calc(1 + 1)|50% 2|1 1|10% 20% 5%|1 2 3|1 -1|10% 20%|2 2",
         "none circle(1px)|scale(calc(1 + 1))|calc(100% - 1px) center|none,all|contain none|none none|none blur(1px)|all 1s,none|1px 2px,none|calc(1px + 2%)|linear-gradient(red calc(1px + 2%),blue)|translate(calc(1px + 2%))|pointer|radial-gradient(ellipse 10px,red,blue)|-webkit-image-set(url(a) 1x,url(b) 2x)|searchfield|fixed"},
        {"scroll-margin",
         "0|10px|1E3PX|1px|100px|-10px|1e3px|1px 2px 3px 4px|0 0 100px|1px 2px 3px|1px 2px|100px 100px|1px 2px -3px|1px 2px 3px -4px|min(1px,2px)|10px 20px 30px",
         "center left 10px|top 10px|1px 2px inset red|circle(at 1px 2px 3px)|blur(1px 2px)|blur(2px)|10px left|circle(1px) border-box|translate(1px),rotate(2deg)|1px 2px red|radial-gradient(circle 10px 20px,red,blue)|linear-gradient(red calc(1px + 2%),blue)|+5|thin dotted currentcolor|hsl(1 2% 3%)|opacity(.5)|static"},
        {"scroll-margin-block scroll-margin-inline",
         "1em|10px|-10px|-1px|1E3PX|1px|1e3px|100px 100px|1px 2px|min(1px,2px)",
         "red 1px|circle(50% at left 10px top 20px)|circle(1px at center)|drop-shadow(red 1px 2px 3px)|left 10px center|red inset 1px 2px|sepia(1),blur(1px)|10px top|bold 12px Arial|1px left|100px 1|100px 2|underline|darken|none / none|opacity,transform|no-repeat"},
        {"scroll-padding",
         "10px|1px|75%|auto|1e3px|0|100px|auto 1px|10% 20% 5%|0 0 100px|1px 2px 3%|1px 2px 3px 4px|1px 2px 3px|max(1px,2%)|100px 100px|1px 2px|10% 20% 5px|10px 20px 30px|10% 20%|min(1px,2px)|clamp(1px,2%,3px)",
         "blur(calc(1px + 1px))|sepia(1),blur(1px)|circle(at 1px 2px 3px)|1px 2px 3px red,2px 2px|12px/1.5 serif|perspective(-1px)|100px 1|calc(1fr + 1px)|blur(2px)|1px solid|border-box circle(1px)|top left 10px|row|stable|scroll-position|matrix(1,0,0,1,0,0)|solid"},
        {"scroll-padding-block scroll-padding-inline",
         "50%|1e3px|1%|1px|auto|75%|200%|auto auto|1px 2px|1px auto|min(1px,2px)|calc(1px + 2%)|10% 20%|100px 100px|max(1px,2%)|clamp(1px,2%,3px)|auto 1px",
         "100px 1fr / 1fr|circle(at 10px)|repeat(auto-fill,minmax(10px,1fr))|1 2 0px|translate(1px)rotate(2deg)|auto 16/9|translate( 1px , 2px )|center left 10px|1px 2px 3px red,2px 2px|[x] \"a\" 1px [y] \"b\"|-webkit-radial-gradient(center,10px 20px,red,blue)|blur(calc(1px + 1px))|auto-flow / 1fr|radial-gradient(circle,red,blue)|translate(1)|linear-gradient(0,red,blue)|nowrap"},
        {"scroll-padding-block-end scroll-padding-block-start scroll-padding-bottom scroll-padding-inline-end scroll-padding-inline-start scroll-padding-left scroll-padding-right scroll-padding-top",
         "1%|1E3PX|100px|1e3px|200%|1em|0|min(1px,2px)|clamp(1px,2%,3px)|max(1px,2%)|calc(1px + 2%)",
         "1px / 2px / 3px|1 1 calc(1px + 1%)|calc(100% - 1px) center|minmax(1fr,1px)|1px auto|1px 2px solid|0 0 100px|-1px|repeat(auto-fill,minmax(1fr,10px))|-10px|conic-gradient(red 10px,blue)|contain auto|subgrid repeat(auto-fill,[a] [b])|linear(0,.5 20% 30%,1)|url(a) cover|TRANSLATE(1PX)|none / size"},
        {"tab-size",
         "450.5|+5|1e3px|100|10|100px|1E3PX|min(1px,2px)|calc(1 + 1)|calc(100 + 1)",
         "inset(1px round 2px)|drop-shadow(1px 2px red)|translate( 1px , 2px )|1px / 2px / 3px|center center 5px|1px 2px,3px 4px|drop-shadow(1px)|circle(at 1px 2px 3px)|circle(1px at center)|left 10px top|drop-shadow(red 1px 2px 3px)|100px 1fr / 1fr|hidden visible|a 1s running paused|justify|content-box|oblique -10deg"},
        {"table-layout",
         "fixed|auto",
         "contain auto|1 auto|repeat(auto-fill,auto)|url(a.cur),auto|minmax(auto,1fr)|1 1 auto|auto 1 / 2|1fr repeat(2,10px) auto|auto 1|1px auto|auto 1px|auto / auto|Arial,sans-serif|'liga' off|1px solid|translate(1px,2px,3px)|conic-gradient(from 0,red,blue)"},
        {"text-decoration-thickness",
         "1E3PX|-1px|10PX|1%|-50%|1e3px|auto|min(1px,2px)|calc(1px + 2%)|max(1px,2%)|clamp(1px,2%,3px)",
         "blur(-1px)|rect(1px 2px 3px 4px)|url(a) 1px 2px/3px 4px|2 1 10px|calc(100 + 1)|translate3d(1px,2px)|12px serif|1px 2px solid|repeat(auto-fit,100px) 1fr|translate(1px)|1px / 2px / 3px|100px 1|conic-gradient(red 0 50%,blue 0)|red blue|linear-gradient(left,red,blue)|image-set(none 1x)|right"},
        {"text-overflow",
         "clip",
         "translate(1)|non-scaling-stroke|450.5|normal|justify-all"},
        {"text-shadow",
         "none|1px 2px|1px 2px,3px 4px|100px 100px|1px 2px 3px|1px 2px red,2px 2px blue|1px 2px red|0 0 100px|1px 2px 3px red,2px 2px|0 0 1px rgba(0,0,0,.5)|red 1px 2px|10px 20px 30px",
         "-10px|radial-gradient(circle at top left in oklch,red,blue)|1px 2px 3px 4px / 1px|calc(1px + 2%)|-webkit-linear-gradient(top left,red,blue)|url(a),red|circle(1px) margin-box|inset(1px)|contrast(1px)|conic-gradient(from 90deg at 1px 2px,red,blue)|linear-gradient(red 10%,blue)|12px/1.5 serif|-1ms|counter()|contain|row|row-reverse"},
        {"text-transform",
         "none|capitalize|uppercase",
         "none 1s|none / none|none none none|url(a) none|none \"a\"|all 1s,none|contain none|1px 2px,none|perspective(none)|image-set(none 1x)|none blur(1px)|counter(a,none)|circle(1px) border-box|subgrid 1fr|counters(a,\".\")|thin|linear-gradient(red calc(1px + 2%),blue)"},
        {"text-wrap-style",
         "auto|balance",
         "auto 16/9|auto / auto|auto 2|repeat(auto-fill,auto)|1 1 auto|1px auto|auto 1px|1 0 auto|0 auto 1|auto 1|contain auto|1 auto|linear-gradient(90deg,red,blue)|manipulation|wrap-reverse|text|circle(1px) border-box"},
        {"transform",
         "none|translate(1px)rotate(2deg)|translate(calc(1px + 2%))|rotate(1turn)|matrix(1,0,0,1,0,0)|translate3d(0,0,0)|translateX(1px)|translate( 1px , 2px )|translate3d(1px,2px,3px)|perspective(none)|scale(calc(1 + 1))|rotate(calc(1deg + 1rad))|perspective(1px)|translate(1px)|translateY(10%)",
         "1fr repeat(2,10px) auto|radial-gradient(10px,red,blue)|2 1 10px|auto 1px|repeat(auto-fill,minmax(10px,1fr))|1px / 2px / 3px|red 1px 2px|drop-shadow(red 1px 2px 3px)|inset(1px)|none \"a\"|minmax(1fr,1px)|-webkit-linear-gradient(90deg,red,blue)|radial-gradient(circle at top left in oklch,red,blue)|linear-gradient(red,10%,blue)|auto 1 / 2|wrap-reverse|optimizeLegibility"},
        {"transform-origin",
         "75%|0|center|left|right|10px|-50%|10px 20px 30px|top left|left top 10px|left 1px|10% 20%|max(1px,2%)|1px top|100px 100px|min(1px,2px)|center center 5px|0 0 100px|1px 2px -3px|left top 1px|center left 10px",
         "conic-gradient(at center from 1deg,red,blue)|repeat(auto-fit,100px) 10px|drop-shadow(1px 2px 3px red)|radial-gradient(ellipse 10px 20px at 1px 2px,red,blue)|repeat(auto-fill,minmax(10px,1fr))|scale(calc(1 + 1))|1px 2px,3px 4px|-webkit-gradient(linear,left,right)|polygon(evenodd,0 0,1px 1px)|bold 12px Arial|drop-shadow(1px 2px)|fit-content(10px)|1 1 0%|span a 2|pan-x pan-y|image-set(\"a\" type(\"image/png\"))|underline red"},
        {"transform-style",
         "preserve-3d|flat",
         "list-item|a 1s 2s 3s|fit-content(10px)|normal|button"},
        {"transition",
         "linear|serif|static|column|add|manual|style|all 1s ease|width 1s 2s ease|steps(2,jump-none)|1s a|steps(1,jump-both)|a -1s|a 1s 2s|opacity 1s ease-in 2s|Arial,sans-serif|steps(1,start)|opacity 1s allow-discrete|linear(0,.5 20% 30%,1)|linear(0,1)|ease ease 1s",
         "conic-gradient(red 10px,blue)|linear-gradient(90deg,red,blue)|red,url(a)|contain auto|linear-gradient(in hsl,red,blue)|hidden visible|safe center|a / inline-size|row row|url(a) cover|1px left|left 10px center|inset()|skew(1deg)|a 1s 2s 3s|rotate(10deg)|50%"},
        {"transition-duration",
         "1s|1ms",
         "-1ms|1e3|scale(calc(1 + 1))|foo(1px)|\"a\" / url(b)|linear(0,.5 20%,1)"},
        {"transition-property",
         "anchor-center|liga|searchfield|pretty|absolute|fill|bolder|ease,linear|opacity,transform|Arial,sans-serif",
         "subgrid repeat(auto-fill,[a] [b])|conic-gradient(from 0,red,blue)|1px solid red|none,all|red solid 1px|10px top|left 10px center|red,url(a)|linear-gradient(10%,red)|steps(1,foo)|unsafe end|-webkit-radial-gradient(center,10px 20px,red,blue)|cross-fade(url(a),url(b))|filled dot|steps(0)|1px 2px,3px 4px|1px 2px 3px 4px / 1px"},
        {"translate",
         "10px|-1%|none|200%|-50%|-1px|75%|10% 20% 5px|min(1px,2px)|1px 2px 3px|10% 20%|clamp(1px,2%,3px)|100px 100px|calc(1px + 2%)|1px 2px|max(1px,2%)|1px 2px -3px|10px 20px 30px|0 0 100px",
         "none a|none blur(1px)|red solid 1px|1px 2px 3px 4px / 1px|2 100px|1px solid|1px 2px red inset|sepia(1),blur(1px)|translate3d(1px,2px,3%)|repeating-linear-gradient(red,blue 10px)|translateZ(1px)|polygon(0 0,1px 1px,2px 2px)|conic-gradient(at center from 1deg,red,blue)|red blue|content|opacity(.5)|1 auto"},
        {"vertical-align",
         "1px|baseline|75%|1em|0|bottom|50%|calc(1px + 2%)|min(1px,2px)|clamp(1px,2%,3px)|max(1px,2%)",
         "1px top|drop-shadow(1px 2px 3px 4px)|drop-shadow(1px 2px red)|none blur(1px)|center left 10px|right 10px bottom 20%|10px center|circle(1px) url(#a)|scale(calc(1 + 1))|10px left|radial-gradient(circle at left 10px top 20%,red,blue)|100px 2|conic-gradient(red,20deg,blue)|full-width|balance-all|-1ms|decimal"},
        {"white-space",
         "pre-wrap|normal|break-spaces|pre-line|pre|wrap|collapse|nowrap collapse",
         "wrap row|row wrap|2 2|a 1s 2s 3s|linear-gradient(red blue)|subgrid|linear-gradient(red,10%)"},
        {"will-change",
         "pointer|pixelated|page|add|inline|liga|isolate|opacity,transform|Arial,sans-serif|ease,linear",
         "ellipse(closest-side farthest-side at center)|linear-gradient(90deg,red,blue)|underline wavy 2px|1 1 max-content|linear-gradient(10%,red)|-webkit-linear-gradient(top left,red,blue)|inline start|auto auto|linear-gradient(in srgb longer hue,red,blue)|url(a),red|/ cover|1fr / auto-flow dense|hue-rotate(1)|translate(1px,2px,3px)|10deg|translate(1px) rotate(2deg)|url(a.png),url(b.png)"},
        {"writing-mode",
         "vertical-rl|sideways-lr",
         "linear(0)|10px top|row|crisp-edges|cubic-bezier(0,0,1)"},
        // From real pages
        {"content", "attr(title)|attr(data-x) \" \" counter(a)|\" (\" attr(href) \")\"|\"a\" / attr(alt)", "attr()|attr(a) none"},
        {"outline", "-webkit-focus-ring-color auto 1px|5px auto -webkit-focus-ring-color", "-webkit-focus-ring-color red"},
        {"text-wrap", "wrap|nowrap|balance|pretty|stable|nowrap balance|pretty wrap", "wrap nowrap|balance pretty|foo"},
        {"-webkit-perspective", "1000|100px|none", "-1px|50%"},
        {"perspective", "0", "1000"},
        {"-webkit-mask-clip", "text|content|padding-box, border", "foo"},
        {"mask-clip", "padding-box|no-clip", "text|content"},
        {"-webkit-mask-composite", "source-in|xor, add", "foo"},
        {"mask-composite", "add|intersect", "source-in"},
        {"-webkit-mask-position", "left 10px top|top left 10px", "left left"},
        {"mask-position", "left 10px top 5px", "left 10px top"},
    };
    const auto each = [](std::string_view list, char by, auto&& f) {
        for (size_t at = 0; at < list.size();) {
            const size_t end = std::min(list.find(by, at), list.size());
            f(list.substr(at, end - at));
            at = end + 1;
        }
    };
    for (const auto& c : kCases)
        each(c.names, ' ', [&](std::string_view name) {
            const auto check = [&](const char* values, bool valid) {
                each(values, '|', [&](std::string_view v) {
                    if (supports_declaration(name, v) == valid) return;
                    CHECK(false);
                    std::fprintf(stderr, "  %.*s: %.*s is %s\n", static_cast<int>(name.size()), name.data(), static_cast<int>(v.size()), v.data(), valid ? "valid" : "not valid");
                });
            };
            check(c.valid, true);
            check(c.invalid, false);
        });
    Browser b(800, 600, true);
    b.load_html("<!DOCTYPE html><style>@supports (padding: foo) { p { color: red } } @supports not (transform: rotate(1px)) { p { margin: 3px } }</style><p>x", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval("(()=>{const p=document.querySelector('p'),s=getComputedStyle(p),o=[s.color,s.marginTop];p.style.padding='2px';p.style.padding='foo';p.style.transform='scale(2)';p.style.transform='scale(2px)';"
                       "p.style.background='no-repeat no-repeat no-repeat';return [...o,p.style.cssText].join('|')})()", &got, &e);
    CHECK(got == "rgb(0, 0, 0)|3px|padding: 2px; transform: scale(2);");
    if (got != "rgb(0, 0, 0)|3px|padding: 2px; transform: scale(2);") std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// getComputedStyle() has the properties of border images
void test_border_image_names() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>div{border:5px solid;width:50px;font-size:20px}</style>
<div></div><div style="border-image:url(a.png) 30"></div><div style="border-image:linear-gradient(red,blue) 30% 10 fill / 2 10px auto 20% / 1em 2 round space"></div><div style="border-image-slice:10% 20%;border-image-width:3px 4px 3px 4px;border-image-outset:1 2 1;border-image-repeat:round round"></div>
<div style="border-radius:10px / 20px"></div><div style="border-radius:10px 1em 5% 0 / 20px 2px"></div><div style="border-top-left-radius:3px 7px"></div><div style="border-radius:4px 5px"></div><div style="border-image:none"></div><div style="border-image-source:url(x.png);border-image-width:auto"></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map((d,i)=>{const s=getComputedStyle(d);return i+' '+['border-image','border-image-source','border-image-slice','border-image-width','border-image-outset','border-image-repeat','border-radius','border-top-left-radius','border-top-right-radius','border-bottom-right-radius','border-bottom-left-radius'].map(p=>s.getPropertyValue(p).replace('https://css.test/','')).join(' | ')}).join('\n')+'\n'+[...getComputedStyle(document.body)].filter(p=>/border-image/.test(p)))_", &got, &e);
    const std::string_view want = R"_(0 none | none | 100% | 1 | 0 | stretch | 0px | 0px | 0px | 0px | 0px
1 url("a.png") 30 / 1 / 0 stretch | url("a.png") | 30 | 1 | 0 | stretch | 0px | 0px | 0px | 0px | 0px
2 linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) 30% 10 fill / 2 10px auto 20% / 20px 2 round space | linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) | 30% 10 fill | 2 10px auto 20% | 20px 2 | round space | 0px | 0px | 0px | 0px | 0px
3 none | none | 10% 20% | 3px 4px | 1 2 | round | 0px | 0px | 0px | 0px | 0px
4 none | none | 100% | 1 | 0 | stretch | 10px / 20px | 10px 20px | 10px 20px | 10px 20px | 10px 20px
5 none | none | 100% | 1 | 0 | stretch | 10px 20px 5% 0px / 20px 2px | 10px 20px | 20px 2px | 5% 20px | 0px 2px
6 none | none | 100% | 1 | 0 | stretch | 3px 0px 0px / 7px 0px 0px | 3px 7px | 0px | 0px | 0px
7 none | none | 100% | 1 | 0 | stretch | 4px 5px | 4px | 5px | 4px | 5px
8 none | none | 100% | 1 | 0 | stretch | 0px | 0px | 0px | 0px | 0px
9 url("x.png") 100% / auto / 0 stretch | url("x.png") | 100% | auto | 0 | stretch | 0px | 0px | 0px | 0px | 0px
border-image-outset,border-image-repeat,border-image-slice,border-image-source,border-image-width,-webkit-border-image)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Very many, very narrow and very low columns
void test_extreme_columns() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>div{width:200px;column-gap:0}</style><div style="column-count:1000000000"><p>a<p>b</div><div style="column-width:0.001px"><p>a</div><div style="column-count:3;column-gap:10000px"><p>a</div><div style="columns:3;height:0"><p>a<p>b<p style="break-before:column">c</div><div style="columns:2"></div>)_", Url::parse("https://css.test/"));
    b.update();
    std::string got, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('div')].map(d=>d.offsetHeight).join())_", &got, &e);
    const std::string_view want = R"_(35,35,35,0,0)_";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  %s %s\n", got.c_str(), e.c_str());
}

// Negative margins, percentages, floats and generated content in the width that the content gives
void test_widths_by_content() {
    Browser b(1280, 744, true);
    b.load_html(R"_(<!DOCTYPE html><style>body{margin:0;font:10px/20px monospace}p{margin:0;height:10px}i{height:5px}.r{position:relative;width:400px;height:30px}.q::before{content:"abcd";padding:3px}.u::after{content:"";display:inline-block;width:70px}.v::before{content:"x";display:block;width:60px}</style>
<div class=r><div class=t title="abs block" style="position:absolute;right:0"><p style="width:44px;padding-right:24px;margin-right:-24px"></p></div></div>
<div class=r><div class=t title="abs auto" style="position:absolute;right:0"><p style="margin:0 -10px">text</p></div></div>
<div class=r><div class=t title="abs inline" style="position:absolute;right:0"><span style="margin-right:-10px">abcdef</span></div></div>
<div class=r><div class=t title="abs pct" style="position:absolute;right:0"><p style="width:50%;margin-right:-10px">abcdefgh</p></div></div>
<div class=r><div class=t title="min block" style="width:min-content"><p style="width:44px;padding-right:24px;margin-right:-24px"></p></div></div>
<div class=r><div class=t title="min auto" style="width:min-content"><p style="margin:0 -10px">text</p></div></div>
<div class=r><div class=t title="min ib" style="width:min-content"><i style="display:inline-block;width:50px;margin-right:-20px"></i></div></div>
<div class=r><div class=t title="min 2ib" style="width:min-content"><i style="display:inline-block;width:50px;margin-right:-20px"></i><i style="display:inline-block;width:50px"></i></div></div>
<div class=r><div class=t title="min floats" style="width:min-content"><i style="float:left;width:50px;margin-right:-20px"></i><i style="float:left;width:50px;margin-left:-5px"></i></div></div>
<div class=r><div class=t title="min deep" style="width:min-content"><div><p style="width:44px;margin-left:-24px"></p></div></div></div>
<div class=r><div class=t title="min inline" style="width:min-content"><span style="margin-right:-10px">abcdef</span></div></div>
<div class=r><div class=t title="min inline2" style="width:min-content"><span style="margin:0 -10px">abcdef</span>gh</div></div>
<div class=r><div class=t title="min neg" style="width:min-content"><p style="width:10px;margin-left:-24px"></p></div></div>
<div class=r><div class=t title="min pct" style="width:min-content"><p style="width:50%;margin-right:-10px">abcdefgh</p></div></div>
<div class=r><div class=t title="min content" style="width:min-content"><p style="display:flow-root;margin:0 -7px"><i style="display:inline-block;width:30px"></i></p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem block"><p style="width:44px;padding-right:24px;margin-right:-24px"></p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem flexkid"><p style="display:flex;width:44px;padding-right:24px;margin-right:-24px"><i></i></p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem auto"><p style="margin:0 -10px">text</p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem ib"><i style="display:inline-block;width:50px;margin-right:-20px"></i></div></div>
<div class=r style="display:flex"><div class=t title="flexitem 2ib"><i style="display:inline-block;width:50px;margin-right:-20px"></i><i style="display:inline-block;width:50px"></i></div></div>
<div class=r style="display:flex"><div class=t title="flexitem float"><i style="float:left;width:50px;margin-right:-20px"></i></div></div>
<div class=r style="display:flex"><div class=t title="flexitem floats"><i style="float:left;width:50px;margin-right:-20px"></i><i style="float:left;width:50px;margin-left:-5px"></i></div></div>
<div class=r style="display:flex"><div class=t title="flexitem table"><table style="margin-right:-20px;width:80px"></table></div></div>
<div class=r style="display:flex"><div class=t title="flexitem deep"><div><p style="width:44px;margin-left:-24px"></p></div></div></div>
<div class=r style="display:flex"><div class=t title="flexitem inline"><span style="margin-right:-10px">abcdef</span></div></div>
<div class=r style="display:flex"><div class=t title="flexitem inline2"><span style="margin:0 -10px">abcdef</span>gh</div></div>
<div class=r style="display:flex"><div class=t title="flexitem img"><svg width=50 height=5 style="margin-left:-20px"></svg></div></div>
<div class=r style="display:flex"><div class=t title="flexitem neg"><p style="width:10px;margin-left:-24px"></p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem bigger"><p style="width:10px;margin-left:-24px">x</p><p style="width:8px"></p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem pct"><p style="width:50%;margin-right:-10px">abcdefgh</p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem content"><p style="display:flow-root;margin:0 -7px"><i style="display:inline-block;width:30px"></i></p></div></div>
<div class=r style="display:flex"><div class=t title="flexitem oof"><p style="display:grid;grid-template-columns:40px;margin-right:-10px"><i></i></p></div></div>
<div class=r style="display:flex"><div class=t title="flex block" style="display:flex"><p style="width:44px;padding-right:24px;margin-right:-24px"></p></div></div><div class=r><div class=t title="flexc block" style="display:inline-flex;flex-direction:column"><p style="width:44px;padding-right:24px;margin-right:-24px"></p></div></div>
<div class=r style="display:flex"><div class=t title="flex auto" style="display:flex"><p style="margin:0 -10px">text</p></div></div><div class=r><div class=t title="flexc auto" style="display:inline-flex;flex-direction:column"><p style="margin:0 -10px">text</p></div></div>
<div class=r style="display:flex"><div class=t title="flex float" style="display:flex"><i style="float:left;width:50px;margin-right:-20px"></i></div></div><div class=r><div class=t title="flexc float" style="display:inline-flex;flex-direction:column"><i style="float:left;width:50px;margin-right:-20px"></i></div></div>
<div class=r style="display:flex"><div class=t title="flex bigger" style="display:flex"><p style="width:10px;margin-left:-24px">x</p><p style="width:8px"></p></div></div><div class=r><div class=t title="flexc bigger" style="display:inline-flex;flex-direction:column"><p style="width:10px;margin-left:-24px">x</p><p style="width:8px"></p></div></div>
<div class=r style="display:flex"><div class=t title="flex pct" style="display:flex"><p style="width:50%;margin-right:-10px">abcdefgh</p></div></div><div class=r><div class=t title="flexc pct" style="display:inline-flex;flex-direction:column"><p style="width:50%;margin-right:-10px">abcdefgh</p></div></div>
<div class=r style="display:grid;justify-items:start"><div class=t title="grid block" style="display:grid"><p style="width:44px;padding-right:24px;margin-right:-24px"></p></div></div>
<div class=r style="display:grid;justify-items:start"><div class=t title="grid auto" style="display:grid"><p style="margin:0 -10px">text</p></div></div>
<div class=r style="display:grid;justify-items:start"><div class=t title="grid float" style="display:grid"><i style="float:left;width:50px;margin-right:-20px"></i></div></div>
<div class=r style="display:grid;justify-items:start"><div class=t title="grid bigger" style="display:grid"><p style="width:10px;margin-left:-24px">x</p><p style="width:8px"></p></div></div>
<div class=r style="display:grid;justify-items:start"><div class=t title="grid pct" style="display:grid"><p style="width:50%;margin-right:-10px">abcdefgh</p></div></div>
<div class=r><div class=t title="abs mpct" style="position:absolute;right:0"><p style="margin-left:20%">abcdef</p></div></div>
<div class=r><div class=t title="abs ppct" style="position:absolute;right:0"><p style="padding:0 10%">abcdef</p></div></div>
<div class=r><div class=t title="abs allneg" style="position:absolute;right:0"><p style="margin:0 -200px">abc def</p></div></div>
<div class=r><div class=t title="min mpct" style="width:min-content"><p style="margin-left:20%">abcdef</p></div></div>
<div class=r><div class=t title="min ppct" style="width:min-content"><p style="padding:0 10%">abcdef</p></div></div>
<div class=r><div class=t title="min allneg" style="width:min-content"><p style="margin:0 -200px">abc def</p></div></div>
<div class=r style="width:100px;"><div class=t title="abs before" style="position:absolute;right:0"><span class=q>ab</span></div></div>
<div class=r style="width:100px;"><div class=t title="abs ownpct" style="position:absolute;right:0"><p style="padding:0 10%">abc</p></div></div>
<div class=r style="width:100px;"><div class=t title="abs after" style="position:absolute;right:0"><span class=u>ab cd</span></div></div>
<div class=r style="width:100px;"><div class=t title="abs blockbefore" style="position:absolute;right:0"><p class=v>ab</p></div></div>
<div class=r style="width:100px;"><div class=t title="abs padinl" style="position:absolute;right:0"><a style="padding:0 5px">ab</a>, <a style="padding:0 5px">cdefgh</a></div></div>
<div class=r style="width:100px;"><div class=t title="abs pctinput" style="position:absolute;right:0"><input style="width:100%;padding:0 5%"></div></div>
<div class=r style="width:100px;"><div class=t title="abs fl" style="position:absolute;right:0">a<i style="float:right;width:30px"></i>bc</div></div>
<div class=r style="width:100px;"><div class=t title="min before" style="width:min-content"><span class=q>ab</span></div></div>
<div class=r style="width:100px;"><div class=t title="min ownpct" style="width:min-content"><p style="padding:0 10%">abc</p></div></div>
<div class=r style="width:100px;"><div class=t title="min after" style="width:min-content"><span class=u>ab cd</span></div></div>
<div class=r style="width:100px;"><div class=t title="min blockbefore" style="width:min-content"><p class=v>ab</p></div></div>
<div class=r style="width:100px;"><div class=t title="min padinl" style="width:min-content"><a style="padding:0 5px">ab</a>, <a style="padding:0 5px">cdefgh</a></div></div>
<div class=r style="width:100px;"><div class=t title="min pctw" style="width:min-content"><p style="width:50%;padding:0 5%">abc def</p></div></div>
<div class=r style="width:100px;"><div class=t title="min pctinput" style="width:min-content"><input style="width:100%;padding:0 5%"></div></div>
<div class=r style="width:100px;"><div class=t title="min fl" style="width:min-content">a<i style="float:right;width:30px"></i>bc</div></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem before" style=""><span class=q>ab</span></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem ownpct" style=""><p style="padding:0 10%">abc</p></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem after" style=""><span class=u>ab cd</span></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem blockbefore" style=""><p class=v>ab</p></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem padinl" style=""><a style="padding:0 5px">ab</a>, <a style="padding:0 5px">cdefgh</a></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem pctw" style=""><p style="width:50%;padding:0 5%">abc def</p></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem pctinput" style=""><input style="width:100%;padding:0 5%"></div><b style=flex:none;width:90px></b></div>
<div class=r style="width:100px;display:flex"><div class=t title="flexitem fl" style="">a<i style="float:right;width:30px"></i>bc</div><b style=flex:none;width:90px></b></div>)_", Url::parse("https://widths.test/"));
    b.update();
    std::string r, e;
    b.js_engine().eval(R"_([...document.querySelectorAll('.t')].map(e=>{const f=x=>{const r=x.getBoundingClientRect();return [Math.round(r.x*10)/10,Math.round(r.width*10)/10]};return e.title+' '+f(e)+' '+[...e.children].map(f).join(' ')}).join('\n'))_", &r, &e);
    const char* const want = R"_(abs block 356,44 356,68
abs auto 395.9,4.1 385.9,24.1
abs inline 373.9,26.1 373.9,36.1
abs pct 361.8,38.2 361.8,19.1
min block 0,44 0,68
min auto 0,4.1 -10,24.1
min ib 0,30 0,50
min 2ib 0,50 0,50 0,50
min floats 0,45 0,50 -5,50
min deep 0,20 0,20
min inline 0,26.1 0,36.1
min inline2 0,28.2 -10,36.1
min neg 0,0 -24,10
min pct 0,38.2 0,19.1
min content 0,16 -7,30
flexitem block 0,44 0,68
flexitem flexkid 0,44 0,68
flexitem auto 0,4.1 -10,24.1
flexitem ib 0,30 0,50
flexitem 2ib 0,80 0,50 30,50
flexitem float 0,30 0,50
flexitem floats 0,75 0,50 25,50
flexitem table 0,60 0,80
flexitem deep 0,20 0,20
flexitem inline 0,26.1 0,36.1
flexitem inline2 0,28.2 -10,36.1
flexitem img 0,30 -20,50
flexitem neg 0,0 -24,10
flexitem bigger 0,8 -24,10 0,8
flexitem pct 0,38.2 0,19.1
flexitem content 0,16 -7,30
flexitem oof 0,30 0,40
flex block 0,44 0,68
flexc block 0,44 0,68
flex auto 0,4.1 -10,24.1
flexc auto 0,4.1 -10,24.1
flex float 0,30 0,50
flexc float 0,30 0,50
flex bigger 0,0 -24,10 -14,8
flexc bigger 0,8 -24,10 0,8
flex pct 0,38.2 0,19.1
flexc pct 0,38.2 0,19.1
grid block 0,44 0,68
grid auto 0,4.1 -10,24.1
grid float 0,30 0,50
grid bigger 0,8 -24,10 0,8
grid pct 0,38.2 0,19.1
abs mpct 363.9,36.1 371.1,28.9
abs ppct 363.9,36.1 363.9,36.1
abs allneg 400,0 200,400
min mpct 0,36.1 7.2,28.9
min ppct 0,36.1 0,36.1
min allneg 0,0 -200,400
abs before 57.9,42.1 57.9,42.1
abs ownpct 81.9,18.1 81.9,18.1
abs after 0,100 0,70
abs blockbefore 40,60 40,60
abs padinl 19.8,80.2 19.8,22 53.9,46.1
abs pctinput 0,100 0,114
abs fl 51.9,48.1 70,30
min before 0,42.1 0,42.1
min ownpct 0,18.1 0,18.1
min after 0,70 0,70
min blockbefore 0,60 0,60
min padinl 0,46.1 0,22 0,46.1
min pctw 0,18.1 0,10.8
min pctinput 0,4 0,8.4
min fl 0,30 0,30
flexitem before 0,42.1 0,42.1
flexitem ownpct 0,18.1 0,18.1
flexitem after 0,70 0,70
flexitem blockbefore 0,60 0,60
flexitem padinl 0,46.1 0,22 0,46.1
flexitem pctw 0,18.1 0,10.8
flexitem pctinput 0,10 0,15
flexitem fl 0,30 0,30)_";
    CHECK(r == want);
    if (r != want) std::fprintf(stderr, "  got:  %s %s\n  want: %s\n", r.c_str(), e.c_str(), want);
}

// A rule applies to what its selector matches, however much the filter of the ancestors holds or a selector demands
void test_ancestor_filter() {
    Browser b(800, 600, true);
    b.load_html("<!doctype html><style id=s></style><div id=top class='a b'><section class='c d e f g'><p class=x id=p1><i class=y>1</i></p><p class='x z'><i>2</i></p></section>"
                "<section class=h><x-a class=host><b class=y>3</b></x-a></section></div><p class=x><i class=y>4</i></p><script>"
                "for (let i = 0; i < 300; i++) document.documentElement.classList.add('many-' + i);"
                "const inner = document.querySelector('x-a').attachShadow({mode: 'open'}); inner.innerHTML = '<style></style><div class=c><u class=y>5</u><slot></slot></div>';"
                "function wrong(root, css, selector) { root.querySelector('style').textContent = css; return [...root.querySelectorAll('*')].filter(e => e.matches(selector) !== (getComputedStyle(e).outlineOffset === '7px')).length + '/' + root.querySelectorAll(selector).length; }"
                "</script>", Url::parse("http://127.0.0.1:1/page"));
    const auto is = [&](const std::string& js, const char* want) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        if (res != want) std::fprintf(stderr, "  %s\n    got: %s, want: %s\n", js.c_str(), res.c_str(), want);
        return res == want;
    };
    const auto rule = [&](const std::string& sel, const char* want) { return is("wrong(document, '" + sel + " { outline-offset: 7px }', '" + sel + "')", want); };
    CHECK(rule(".a .y", "0/2"));
    CHECK(rule(".many-7 .y", "0/3"));
    CHECK(rule(".none .y", "0/0"));
    CHECK(rule("html body div#top.a.b section.c.d.e.f.g p#p1.x i.y", "0/1")); // more names than are kept
    CHECK(rule(".a.b.c.d.e.f .y", "0/0"));
    CHECK(rule(".h ~ .c .y, .c ~ .h .y", "0/1"));
    CHECK(rule(":is(.c, .h) .y", "0/2"));
    CHECK(rule(":where(.c .x, .h .host) > .y", "0/2"));
    CHECK(rule(":is(.a .c, .a .h) :is(i, b)", "0/3"));
    CHECK(rule(":not(.c) > .y", "0/3"));
    CHECK(rule("section:has(.z) i", "0/2"));
    CHECK(is("wrong(document, '.a { .c, .h { & .y, & .z > i { outline-offset: 7px } } }', '.a :is(.c, .h) :is(.y, .z > i)')", "0/3"));
    CHECK(is("s.textContent = ''; wrong(inner, '.c .y { outline-offset: 7px }', '.c .y')", "0/1"));
    CHECK(is("wrong(inner, '.h .y, .many-1 .y { outline-offset: 7px }', '.none')", "0/0")); // from outside of the tree
    CHECK(is("wrong(inner, ':host(.host) .y { outline-offset: 7px }', '.y')", "0/1"));
    // A class that arrives or goes above
    CHECK(is("s.textContent = '.late .y { outline-offset: 7px }'; const q = () => getComputedStyle(p1.firstChild).outlineOffset, r = [q()]; top.document.body.className = 'late'; r.push(q()); document.body.className = ''; r.push(q()); r.join()", "0px,7px,0px"));
}

void run_css_tests() {
    test_math_functions();
    test_scope_pseudo();
    test_font_lists_by_text();
    test_rare_parts();
    test_layout_counters();
    test_layout_marks();
    test_shared_styles();
    test_all_keyword();
    test_space_after_nothing();
    test_class_filter();
    test_generated_text();
    test_generated_images();
    test_generated_boxes();
    test_an_plus_b_range();
    test_condition_grammar();
    test_parser_recursion();
    test_nesting_selector();
    test_nesting_in_shadow_host();
    test_deep_dom();
    test_custom_properties();
    test_expansion_budget();
    test_grid_repeat();
    test_stylesheet_base_url_and_imports();
    test_border_shorthands_multivalue();
    test_css_wide_keywords_and_color_inherit();
    test_css_mask_non_inheriting();
    test_matcher_against_reference();
    test_has_across_shadow_trees();
    test_matching_cost();
    test_has();
    test_invalidation_against_full_restyle();
    test_invalidation_cases();
    test_state_invalidation();
    test_invalidation_scope();
    test_invalidation_in_shadow_trees();
    test_invalidation_cost();
    test_line_height_inheritance();
    test_math_with_percentages();
    test_grid_auto_repeat();
    test_number_syntax();
    test_selector_validity();
    test_selector_errors();
    test_list_styles();
    test_list_markers();
    test_skipped_contents();
    test_counter_scopes_and_quotes();
    test_scroll_snap();
    test_hyphens();
    test_rtl_overflow();
    test_line_order();
    test_static_positions_rtl();
    test_boxes_right_to_left();
    test_absolute_in_grid_area();
    test_parts_of_tables();
    test_percent_height_in_items();
    test_row_heights();
    test_widths_of_columns();
    test_baselines_of_boxes();
    test_picture_boxes();
    test_least_widths_in_grids();
    test_rects_around_blocks();
    test_position_try();
    test_host_context();
    test_floats_without_room();
    test_rects_of_slots();
    test_old_boxes_with_lines();
    test_host_in_lists();
    test_slots_in_slots();
    test_offsets_by_percentages();
    test_boxes_beside_floats();
    test_content_of_low_buttons();
    test_fit_content_in_narrow_boxes();
    test_broken_sheets();
    test_wide_items_of_rows();
    test_used_sizes();
    test_offsets_in_scrollers();
    test_zoom();
    test_zoom_places();
    test_places_for_scripts();
    test_text_direction();
    test_space_kerning();
    test_anchors();
    test_field_sizing();
    test_flex_baselines();
    test_resize();
    test_scrollbar_and_background_values();
    test_transitions_on_restyle();
    test_shrink_to_fit_labels();
    test_controls_and_stretching();
    test_tables();
    test_grid_shorthands();
    test_inline_boxes();
    test_font_sizes();
    test_computed_answers();
    test_builtin_sheet();
    test_generated_items();
    test_overflow_wrap();
    test_font_family_order();
    test_font_family_grammar();
    test_hit_order();
    test_unknown_keywords();
    test_floats_in_lines();
    test_flex_column_lines();
    test_controls_in_a_row();
    test_control_sizes();
    test_heights_in_quirks_mode();
    test_absolute_in_grid();
    test_line_without_font_size();
    test_fieldset_legend();
    test_reversed_rows();
    test_cell_alignment();
    test_margins_collapse();
    test_item_baselines();
    test_flex_lines();
    test_grid_row_sizes();
    test_grid_column_sizes();
    test_text_lines();
    test_replaced_gives_way();
    test_sticky();
    test_unclosed_strings();
    test_width_of_text_items();
    test_line_break_clear();
    test_containing_block();
    test_flex_column_minimum();
    test_flex_row_limit();
    test_ratio_height();
    test_grid_item_percentages();
    test_open_functions();
    test_inline_priority();
    test_outline_and_focus();
    test_many_style_sheets();
    test_animated_text_color();
    test_colors();
    test_color_syntax();
    test_border_sides();
    test_border_painting();
    test_painted_texts();
    test_timing_functions();
    test_css_animations();
    test_hover_events();
    test_repaint_without_layout();
    test_frame_media_queries();
    test_width_by_ratio();
    test_line_breaks();
    test_computed_transform();
    test_scroll_positions();
    test_scroll_events();
    test_scroll_styles();
    test_autofocus();
    test_inline_rects();
    test_container_queries();
    test_text_balance();
    test_focusable();
    test_namespaces();
    test_supports();
    test_min_max_height();
    test_unitless_lengths();
    test_declaration_text();
    test_client_rects();
    test_clip();
    test_element_from_point();
    test_hidden_computed_styles();
    test_placeholder_and_scrollbars();
    test_first_letter();
    test_declared_shadow_roots();
    test_range_rects();
    test_balanced_lines();
    test_justified_text();
    test_logical_properties();
    test_tabs_and_captions();
    test_alignment_without_room();
    test_alignment_values();
    test_scrollable_overflow();
    test_overflow_of_positioned_boxes();
    test_blocks_in_inline_elements();
    test_widths_by_content();
    test_empty_button_baseline();
    test_extreme_columns();
    test_border_image_names();
    test_missing_pictures();
    test_missing_pictures_generated();
    test_generated_inline_boxes();
    test_flex_rows_by_content();
    test_computed_boxes();
    test_clip_edges();
    test_text_area_baselines();
    test_subgrids();
    test_changed_rules();
    test_value_grammars();
    test_sizes_of_missing_pictures();
    test_pictures_of_new_styles();
    test_lines_in_columns();
    test_box_decoration_break();
    test_check_box_sizes();
    test_hidden_overflow_baselines();
    test_line_baselines();
    test_percent_heights_in_grid();
    test_break_properties();
    test_whole_boxes_in_columns();
    test_column_rows();
    test_divided_columns();
    test_head_of_sheet();
    test_fr_grids_by_content();
    test_limits_by_content();
    test_inherited_text_indent();
    test_keyframes_by_tree_of_rule();
    test_scoped_keyframes();
    test_ends_of_sheets();
    test_shadow_parts();
    test_sheets_of_all_trees();
    test_changed_sheets_of_shadow_trees();
    test_import_layers();
    test_border_image_values();
    test_elliptical_radius_values();
    test_html_in_shadow_tree();
    test_two_border_spacings();
    test_ratio_of_replaced();
    test_growing_document();
    test_focus_in_shadow_trees();
    test_dialog_focus();
    test_unknown_grid_areas();
    test_grid_area_strings();
    test_picture_limits();
    test_picture_minimum_wins();
    test_picture_by_height();
    test_textarea_scroll_size();
    test_standard_names();
    test_element_as_image();
    test_gradients_as_content();
    test_percent_in_ratio_flex();
    test_svg_clip_shapes();
    test_absolute_sizes();
    test_absolute_margins();
    test_joined_tokens_in_sheets();
    test_joined_tokens();
    test_nowrap_ends();
    test_indent_by_content();
    test_pseudo_inheritance();
    test_text_box_trim();
    test_svg_objects();
    test_no_size_hidden();
    test_replaced_in_flex();
    test_ratio_in_boxes();
    test_open_svg();
    test_svg_text();
    test_slotted_text();
    test_field_text();
    test_length_functions();
    test_svg_attribute_painting();
    test_top_layer();
    test_transparent_lines();
    test_svg_from_html();
    test_svg_values();
    test_svg_attributes();
    test_gap_percentages();
    test_env_values();
    test_relative_limits_by_content();
    test_display_and_white_space_parts();
    test_used_insets();
    test_extent_of_other_fonts();
    test_generated_layout();
    test_relative_places();
    test_column_stretch();
    test_static_positions_and_svg();
    test_letter_spacing();
    test_floats_in_inline_elements();
    test_offsets();
    test_ancestor_filter();
}
