// What getComputedStyle() says, and the boxes and cursors that go with it. The values are those of Chromium.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <cmath>
#include <string>
#include <string_view>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_computed_style_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    Browser b{800, 600, true};
    explicit Page(const std::string& html) {
        b.load_html("<!doctype html>" + html, Url::parse("https://style.test/"));
        b.update();
    }
    std::string eval(const std::string& js) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        return res;
    }
    bool is(const std::string& js, const std::string& want) {
        const std::string got = eval(js);
        if (got != want) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", js.c_str(), got.c_str(), want.c_str());
        return got == want;
    }
};

// A style, and after it a property and its value on each line
constexpr std::string_view kValues[][2] = {
    {"margin:1px 2px 3px 4px;padding:5px 6px;direction:rtl",
     "margin-inline-start: 2px\nmargin-inline-end: 4px\nmargin-inline: 2px 4px\nmargin-block: 1px 3px\nmargin-block-start: 1px\npadding-inline: 6px\n"
     "padding-block: 5px\npadding-inline-start: 6px\nmargin: 1px 2px 3px 4px\npadding: 5px 6px\n"},
    {"writing-mode:vertical-rl;margin:1px 2px 3px 4px;width:50px;height:60px;border-left:2px solid red;max-width:90px",
     "margin-inline-start: 1px\nmargin-inline-end: 3px\nmargin-block-start: 2px\nmargin-block-end: 4px\nmargin-block: 2px 4px\ninline-size: 60px\nblock-size: 50px\n"
     "max-block-size: 90px\nmax-inline-size: none\nmin-inline-size: 0px\nborder-block-end: 2px solid rgb(255, 0, 0)\nborder-block-start: 0px none rgb(0, 0, 0)\n"
     "border-inline: 0px none rgb(0, 0, 0)\nborder-block-end-width: 2px\nborder-block-width: 0px 2px\n"},
    {"writing-mode:vertical-lr;direction:rtl;margin:1px 2px 3px 4px;border-radius:1px 2px 3px 4px",
     "margin-inline-start: 3px\nmargin-inline-end: 1px\nmargin-block-start: 4px\nmargin-block-end: 2px\nborder-start-start-radius: 4px\n"
     "border-start-end-radius: 1px\nborder-end-start-radius: 3px\nborder-end-end-radius: 2px\n"},
    {"border-radius:1px 2px 3px 4px;direction:rtl",
     "border-start-start-radius: 2px\nborder-start-end-radius: 1px\nborder-end-start-radius: 3px\nborder-end-end-radius: 4px\nborder-radius: 1px 2px 3px 4px\n"},
    {"border:2px solid red",
     "border: 2px solid rgb(255, 0, 0)\nborder-width: 2px\nborder-style: solid\nborder-color: rgb(255, 0, 0)\nborder-top: 2px solid rgb(255, 0, 0)\n"
     "border-inline: 2px solid rgb(255, 0, 0)\nborder-block: 2px solid rgb(255, 0, 0)\nborder-inline-start: 2px solid rgb(255, 0, 0)\n"
     "border-block-color: rgb(255, 0, 0)\nborder-inline-width: 2px\n"},
    {"border:2px solid red;border-left-color:blue",
     "border: \nborder-color: rgb(255, 0, 0) rgb(255, 0, 0) rgb(255, 0, 0) rgb(0, 0, 255)\nborder-inline: \nborder-block: 2px solid rgb(255, 0, 0)\n"
     "border-inline-color: rgb(0, 0, 255) rgb(255, 0, 0)\nborder-left: 2px solid rgb(0, 0, 255)\n"},
    {"border-width:1px 2px;border-style:solid dotted",
     "border: \nborder-width: 1px 2px\nborder-style: solid dotted\nborder-inline: 2px dotted rgb(0, 0, 0)\nborder-block: 1px solid rgb(0, 0, 0)\n"
     "border-inline-style: dotted\n"},
    {"position:absolute;top:1px;left:2px;right:3px;bottom:4px",
     "inset: 1px 3px 4px 2px\ninset-inline: 2px 3px\ninset-block: 1px 4px\ninset-inline-start: 2px\ninset-block-end: 4px\n"},
    {"position:absolute;inset:5px",
     "inset: 5px\ninset-inline: 5px\ninset-block: 5px\n"},
    {"background:red",
     "background: rgb(255, 0, 0) none repeat scroll 0% 0% / auto padding-box border-box\n"},
    {"background:url(data:,x) no-repeat 10px 20px / 30px 40px content-box, linear-gradient(red, blue) fixed, green",
     "background-color: rgb(0, 128, 0)\nbackground-image: url(\"data:,x\"), linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)), none\n"
     "background-position: 10px 20px, 0% 0%, 0% 0%\nbackground-clip: content-box, border-box, border-box\n"
     "background-origin: content-box, padding-box, padding-box\n"},
    {"background:linear-gradient(red, blue)",
     "background: rgba(0, 0, 0, 0) linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) repeat scroll 0% 0% / auto padding-box border-box\n"},
    {"background-position:right 10px bottom 20px;background-size:50% auto;background-repeat:repeat-x",
     "background-size: 50%\nbackground-repeat: repeat-x\nbackground-position-x: calc(100% - 10px)\n"},
    {"background-position:right 10px top 20%",
     "background-position-x: calc(100% - 10px)\nbackground-position-y: 20%\n"},
    {"background:red;background-clip:text;-webkit-text-fill-color:transparent",
     "background: rgb(255, 0, 0) none repeat scroll 0% 0% / auto padding-box text\n-webkit-text-fill-color: rgba(0, 0, 0, 0)\n-webkit-background-clip: text\n"},
    {"font:italic 700 18px/24px Arial, sans-serif",
     "font: italic 700 18px / 24px Arial, sans-serif\nfont-family: Arial, sans-serif\nfont-style: italic\nfont-weight: 700\nfont-size: 18px\nline-height: 24px\n"
     "font-variant: normal\n"},
    {"font:16px/1.5 serif;font-family:\"My Font\", system-ui",
     "font: 16px / 24px \"My Font\", system-ui\nfont-family: \"My Font\", system-ui\nline-height: 24px\n"},
    {"font:10px monospace;font-variant-ligatures:none",
     "font: \nfont-family: monospace\nfont-variant: none\nfont-variant-ligatures: none\n"},
    {"font:10px Arial;font-feature-settings:\"liga\" 0, \"kern\"",
     "font: \nfont-feature-settings: \"kern\", \"liga\" 0\n"},
    {"font:oblique 10deg 300 10px a",
     "font-weight: 300\n"},
    {"display:grid;grid-template:\"a a\" 10px \"b c\" 20px / 30px 1fr",
     "grid: 10px 20px / 30px 770px / \"a a\" \"b c\" / row / auto / auto\ngrid-template-areas: \"a a\" \"b c\"\ngrid-template-columns: 30px 770px\n"
     "grid-template-rows: 10px 20px\ngrid-auto-flow: row\n"},
    {"display:grid;grid-template-columns:[x] 30px [y z] 40px [w];grid-auto-rows:10px minmax(5px, auto);grid-auto-flow:column dense",
     "grid: none / [x] 30px [y z] 40px [w] / none / column dense / 10px minmax(5px, auto) / auto\ngrid-template: none / [x] 30px [y z] 40px [w]\n"
     "grid-template-columns: [x] 30px [y z] 40px [w]\ngrid-template-rows: none\ngrid-auto-rows: 10px minmax(5px, auto)\ngrid-auto-columns: auto\n"
     "grid-auto-flow: column dense\n"},
    {"display:grid;grid-auto-flow:dense;grid-auto-columns:1fr min-content fit-content(20%)",
     "grid-auto-flow: dense\ngrid-auto-columns: 1fr min-content fit-content(20%)\n"},
    {"grid-area:1 / 2 / span 3 / 4",
     "grid-area: 1 / 2 / span 3 / 4\ngrid-row: 1 / span 3\ngrid-column: 2 / 4\ngrid-row-start: 1\ngrid-row-end: span 3\ngrid-column-start: 2\ngrid-column-end: 4\n"},
    {"grid-area:foo",
     "grid-area: foo\ngrid-row: foo\ngrid-column: foo\ngrid-row-start: foo\ngrid-row-end: foo\ngrid-column-end: foo\n"},
    {"grid-column:span 2;grid-row:3",
     "grid-area: 3 / span 2\ngrid-row: 3\ngrid-column: span 2\ngrid-column-start: span 2\ngrid-column-end: auto\n"},
    {"grid-column:foo 2 / span bar 3",
     "grid-column: 2 foo / span 3 bar\ngrid-column-start: 2 foo\ngrid-column-end: span 3 bar\n"},
    {"transition:opacity 1s",
     "transition: opacity 1s\ntransition-delay: 0s\ntransition-duration: 1s\n"},
    {"transition:opacity 1s ease-in 2s, width 3s linear allow-discrete",
     "transition-property: opacity, width\ntransition-timing-function: ease-in, linear\n"},
    {"transition-duration:1s",
     "transition: 1s\n"},
    {"transition:none",
     "transition: none\ntransition-property: none\n"},
    {"transition-property:a,b;transition-duration:1s",
     "transition: a 1s, b 1s\n"},
    {"animation:foo 1s",
     "animation: 1s ease 0s 1 normal none running foo\nanimation-name: foo\nanimation-duration: 1s\n"},
    {"animation:foo 1s ease-in 2s infinite alternate both paused, bar 2s steps(2, end) 3",
     "animation: 1s ease-in 2s infinite alternate both paused foo, 2s steps(2) 0s 3 normal none running bar\nanimation-timing-function: ease-in, steps(2)\n"},
    {"animation-duration:1s",
     "animation: 1s ease 0s 1 normal none running none\n"},
    {"mask:url(#a) no-repeat 10px 20px / 30px 40px content-box border-box exclude, linear-gradient(red, blue)",
     "mask: url(\"#a\") 10px 20px / 30px 40px no-repeat content-box border-box exclude, linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255))\n"
     "mask-image: url(\"#a\"), linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255))\nmask-composite: exclude, add\nmask-mode: match-source, match-source\n"
     "mask-clip: border-box, border-box\nmask-origin: content-box, border-box\nmask-position: 10px 20px, 0% 0%\nmask-size: 30px 40px, auto\n"},
    {"mask:linear-gradient(red, blue)",
     "mask: linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255))\nmask-mode: match-source\nmask-composite: add\n-webkit-mask-composite: add\n"},
    {"mask-image:linear-gradient(red, blue);mask-mode:luminance;mask-composite:intersect",
     "mask: linear-gradient(rgb(255, 0, 0), rgb(0, 0, 255)) intersect luminance\nmask-mode: luminance\nmask-composite: intersect\n"
     "-webkit-mask-composite: intersect\n"},
    {"text-decoration:underline",
     "text-decoration: underline rgb(0, 0, 0)\ntext-decoration-line: underline\ntext-decoration-color: rgb(0, 0, 0)\ntext-decoration-thickness: auto\n"},
    {"text-decoration:none;color:red",
     "text-decoration: rgb(255, 0, 0)\n"},
    {"columns:2 100px;column-rule:3px solid red;column-span:all",
     "columns: 100px 2\ncolumn-rule: 3px solid rgb(255, 0, 0)\ncolumn-width: 100px\ncolumn-count: 2\ncolumn-rule-width: 3px\ncolumn-rule-style: solid\n"
     "column-rule-color: rgb(255, 0, 0)\ncolumn-span: all\ncolumn-gap: normal\n"},
    {"column-count:3;column-rule-width:5px",
     "columns: auto 3\ncolumn-rule: 0px rgb(0, 0, 0)\ncolumn-rule-width: 0px\n"},
    {"list-style:square inside",
     "list-style: inside none square\nlist-style-position: inside\nlist-style-type: square\n"},
    {"list-style:none",
     "list-style: outside none none\nlist-style-type: none\n"},
    {"container:foo bar / inline-size",
     "container: foo bar / inline-size\ncontainer-name: foo bar\ncontainer-type: inline-size\n"},
    {"container-type:size",
     "container: none / size\n"},
    {"outline:2px dashed red;outline-offset:3px",
     "outline: rgb(255, 0, 0) dashed 2px\n"},
    {"outline-style:auto",
     "outline: rgb(0, 0, 0) auto 3px\noutline-width: 3px\n"},
    {"overflow:hidden auto",
     "overflow: hidden auto\noverflow-x: hidden\noverflow-y: auto\n"},
    {"overflow-x:clip",
     "overflow-y: visible\n"},
    {"flex:1",
     "flex: 1 1 0%\nflex-basis: 0%\nflex-grow: 1\n"},
    {"flex:auto;flex-flow:column wrap",
     "flex: 1 1 auto\nflex-flow: column wrap\n"},
    {"flex:0 0 calc(50% - 10px)",
     "flex: 0 0 calc(50% - 10px)\nflex-basis: calc(50% - 10px)\n"},
    {"gap:1px 2px",
     "gap: 1px 2px\nrow-gap: 1px\ncolumn-gap: 2px\ngrid-gap: 1px 2px\ngrid-row-gap: 1px\n"},
    {"gap:3px",
     "gap: 3px\n"},
    {"gap:normal 3px",
     "gap: normal 3px\n"},
    {"display:flex;place-content:center;place-items:center start;place-self:end",
     "place-content: center\nplace-items: center start\nplace-self: end\nalign-content: center\njustify-content: center\nalign-items: center\njustify-items: start\n"
     "align-self: end\njustify-self: end\n"},
    {"align-items:stretch;justify-items:stretch;align-content:stretch;justify-content:stretch;align-self:normal;justify-self:normal",
     "align-items: stretch\njustify-items: stretch\nalign-content: stretch\njustify-content: stretch\nalign-self: normal\njustify-self: normal\n"
     "place-items: stretch\nplace-content: stretch\nplace-self: normal\n"},
    {"align-items:safe center;justify-content:unsafe end;justify-items:legacy center;align-content:first baseline;align-self:last baseline",
     "align-items: safe center\nalign-self: last baseline\n"},
    {"word-break:break-all;overflow-wrap:anywhere",
     "word-break: break-all\noverflow-wrap: anywhere\nword-wrap: anywhere\n"},
    {"word-break:keep-all;overflow-wrap:break-word",
     "word-break: keep-all\noverflow-wrap: break-word\nword-wrap: break-word\n"},
    {"word-break:break-word",
     "word-break: break-word\noverflow-wrap: normal\n"},
    {"text-align-last:justify;text-align:center",
     "text-align-last: justify\ntext-align: center\n"},
    {"text-align:left",
     "text-align: left\n"},
    {"text-align:-webkit-center",
     "text-align: -webkit-center\n"},
    {"white-space:pre",
     "white-space: pre\nwhite-space-collapse: preserve\ntext-wrap-mode: nowrap\ntext-wrap: nowrap\n"},
    {"white-space:nowrap",
     "white-space: nowrap\nwhite-space-collapse: collapse\ntext-wrap-mode: nowrap\ntext-wrap: nowrap\n"},
    {"white-space:pre-wrap",
     "white-space: pre-wrap\nwhite-space-collapse: preserve\ntext-wrap-mode: wrap\n"},
    {"white-space:pre-line",
     "white-space: pre-line\nwhite-space-collapse: preserve-breaks\ntext-wrap-mode: wrap\n"},
    {"white-space:break-spaces",
     "text-wrap-mode: wrap\n"},
    {"cursor:pointer",
     "cursor: pointer\n"},
    {"cursor:url(data:,x) 2 3, zoom-in",
     "cursor: url(\"data:,x\") 2 3, zoom-in\n"},
    {"cursor:-webkit-grab",
     "cursor: grab\n"},
    {"cursor:hand",
     "cursor: auto\n"},
    {"break-inside:avoid",
     "break-inside: avoid\npage-break-inside: avoid\n-webkit-column-break-inside: avoid\n"},
    {"break-inside:avoid-column",
     "break-inside: avoid-column\n"},
    {"contain:content",
     "contain: content\n"},
    {"contain:strict",
     "contain: strict\n"},
    {"contain:paint layout",
     "contain: layout paint\n"},
    {"contain:size layout style paint",
     "contain: strict\n"},
    {"will-change:transform, Opacity",
     "will-change: transform, opacity\n"},
    {"will-change:scroll-position",
     "will-change: scroll-position\n"},
    {"isolation:isolate",
     "isolation: isolate\n"},
    {"appearance:none",
     "appearance: none\n-webkit-appearance: none\n"},
    {"appearance:auto",
     "appearance: auto\n-webkit-appearance: auto\n"},
    {"appearance:button",
     "appearance: button\n-webkit-appearance: button\n"},
    {"clip:rect(1px, 2px, 3px, auto)",
     "clip: rect(1px, 2px, 3px, auto)\n"},
    {"clip:rect(1px 2px 3px 4px)",
     "clip: rect(1px, 2px, 3px, 4px)\n"},
    {"counter-reset:a b 2;counter-increment:a 3 c",
     "counter-reset: a 0 b 2\n"},
    {"aspect-ratio:16 / 9",
     "aspect-ratio: 16 / 9\n"},
    {"aspect-ratio:auto 1.5",
     "aspect-ratio: auto 1.5 / 1\n"},
    {"aspect-ratio:2",
     "aspect-ratio: 2 / 1\n"},
    {"aspect-ratio:calc(1/4) / min(2, 3)",
     "aspect-ratio: 0.25 / 2\n"},
    {"aspect-ratio:calc(1px)",
     "aspect-ratio: auto\n"},
    {"-webkit-line-clamp:3",
     "-webkit-line-clamp: 3\n"},
    {"scroll-margin:1px 2px;scroll-padding:3px 4px 5px",
     "scroll-margin: 1px 2px\nscroll-margin-inline: 2px\nscroll-margin-block: 1px\nscroll-padding: 3px 4px 5px\nscroll-padding-inline: 4px\n"
     "scroll-padding-block: 3px 5px\n"},
    {"visibility:collapse",
     "visibility: collapse\n"},
    {"z-index:3",
     "z-index: 3\n"},
    {"transform-box:fill-box",
     "transform-box: fill-box\n"},
    {"pointer-events:all",
     "pointer-events: all\n"},
    {"display:flow-root",
     "display: flow-root\n"},
    {"display:inline-table",
     "display: inline-table\n"},
    {"display:table-header-group",
     "display: table-header-group\n"},
    {"display:-webkit-box;-webkit-box-orient:vertical",
     "display: -webkit-box\n"},
    {"vertical-align:10%",
     "vertical-align: 10%\n"},
    {"letter-spacing:2px;text-indent:10%;line-height:2",
     "letter-spacing: 2px\ntext-indent: 10%\nline-height: 32px\n"},
    {"font-size:20px;text-indent:2em;width:3em",
     "text-indent: 40px\nwidth: 60px\n"},
};

void test_values() {
    Page p("<style>body{margin:8px;width:800px;font:16px Arial}</style><body><div id=d></div>");
    p.eval("const value = (css, name) => { d.style.cssText = css; const v = getComputedStyle(d).getPropertyValue(name); d.style.cssText = ''; return v }");
    for (const auto& [css, values] : kValues) {
        std::string quoted;
        for (const char c : css) (c == '`' || c == '\\' ? quoted += '\\' : quoted) += c;
        for (size_t at = 0; at < values.size();) {
            const size_t end = values.find('\n', at), colon = values.find(": ", at) < end ? values.find(": ", at) : values.find(':', at);
            const std::string name(values.substr(at, colon - at)), want(values.substr(std::min(end, colon + 2), end - std::min(end, colon + 2)));
            CHECK(p.is("value(`" + quoted + "`, '" + name + "')", want));
            at = end + 1;
        }
    }
}

// The list of names, and values of elements without a style of their own
void test_plain_elements() {
    Page p("<body><div id=d>x</div><a id=a href=x>x</a><button id=b>x</button>");
    CHECK(p.is("const s = getComputedStyle(d), names = [...s]; [s.length > 240, names.length === s.length, names.every(n => s.getPropertyValue(n) !== undefined), names.includes('gap'), names.includes('row-gap'), names.includes('cursor')].join()",
               "true,true,true,false,true,true"));
    CHECK(p.is("[s.fontSize, s.cursor, s.gap, s.alignItems, s.justifyContent, s.appearance, s.content, s.zIndex, s.flex, s.inset].join('|')", "16px|auto|normal|normal|normal|none|normal|auto|0 1 auto|auto"));
    CHECK(p.is("const t = getComputedStyle(b); [t.cursor, t.textAlign, t.appearance, t.boxSizing, t.display, getComputedStyle(a).cursor, getComputedStyle(a).textDecorationLine].join('|')", "default|center|auto|border-box|inline-block|pointer|underline"));
}

// CSS Pseudo-Elements 4, 4.1: without a box they still have a style
void test_boxless_pseudo_elements() {
    Page p("<style>#d::before { color: red; --x: 1; width: 10% } #e::after { content: none; display: block } #f { display: none } #f::before { content: 'x'; margin: 3px }</style><div id=d></div><div id=e></div><div id=f></div>");
    CHECK(p.is("const a = getComputedStyle(d, '::before'); [a.color, a.content, a.getPropertyValue('--x'), a.display, a.width].join('|')", "rgb(255, 0, 0)|none|1|inline|10%"));
    CHECK(p.is("const b = getComputedStyle(e, '::after'), c = getComputedStyle(f, '::before'); [b.content, b.display, c.content, c.marginLeft].join('|')", "none|block|\"x\"|3px"));
}

// CSSOM 7.2: every pseudo element has one, others have none; without a colon it is the element
void test_other_pseudo_elements() {
    Page p("<style>body { margin: 0 } input { width: 200px; padding: 2px; color: red; font-size: 20px } #b::placeholder { color: blue; opacity: .5; font-style: italic }</style>"
           "<input id=a placeholder=x><input id=b placeholder=y><textarea id=t placeholder=z></textarea><div id=d style='--x:1;color:lime;border:1px solid'>x</div>");
    p.eval("const of = (e, n, ...names) => { const s = getComputedStyle(e, n); return [s.length > 240, ...names.map(k => s[k])].join('|') }");
    CHECK(p.is("of(a, '::placeholder', 'color', 'opacity', 'fontSize', 'display', 'width', 'whiteSpace', 'overflowX')", "true|rgb(117, 117, 117)|1|20px|block|200px|pre|hidden"));
    CHECK(p.is("of(b, '::-webkit-input-placeholder', 'color', 'opacity', 'fontStyle', 'width')", "true|rgb(0, 0, 255)|0.5|italic|200px"));
    CHECK(p.is("of(t, '::placeholder', 'color', 'whiteSpace', 'overflowX')", "true|rgb(117, 117, 117)|pre-wrap|visible"));
    CHECK(p.is("['::selection', '::first-line', ':first-letter', '::placeholder', '::backdrop'].map(n => of(d, n, 'color', 'display', 'width', 'borderTopWidth', 'borderTopStyle')).join()",
               "true|rgb(0, 255, 0)|inline|auto|0px|none,true|rgb(0, 255, 0)|inline|auto|0px|none,true|rgb(0, 255, 0)|inline|auto|0px|none,true|rgb(0, 255, 0)|inline|auto|0px|none,true|rgb(0, 255, 0)|block|auto|0px|none"));
    CHECK(p.is("getComputedStyle(d, '::selection').getPropertyValue('--x')", "1"));
    CHECK(p.is("['::foo', ':hover', '::part(x)', '::selection:hover'].map(n => of(d, n, 'color')).join()", "false|,false|,false|,false|"));
    CHECK(p.is("of(d, 'selection', 'color', 'display')", "true|rgb(0, 255, 0)|block"));
}

// The boxes of display: -webkit-box, and the lines that -webkit-line-clamp leaves
void test_webkit_box() {
    const std::string clamp = "display:-webkit-box;-webkit-box-orient:vertical;overflow:hidden;-webkit-line-clamp:2", lines = "a<br>b<br>c<br>d";
    Page p("<style>body { margin: 0; font: 16px/20px Arial; width: 300px } p { margin: 0 } i, b { display: block; width: 20px }</style>"
           "<div><span id=s style='" + clamp + "'>" + lines + "</span></div><div><span id=n style='display:-webkit-box;-webkit-box-orient:vertical;overflow:hidden'>" + lines + "</span></div>"
           "<div id=h style='display:-webkit-box'><i></i><b style='-webkit-box-flex:1'>b</b><i></i></div><div id=j style='display:-webkit-box;-webkit-box-pack:justify;-webkit-box-align:center;height:40px'><i>a</i><b>b</b></div>"
           "<div id=v style='display:-webkit-box;-webkit-box-orient:vertical'><i>a</i><b style='height:30px'>b</b></div><div id=c style='" + clamp + "'><p>" + lines + "</p><p>e</p></div><div id=m style='" + clamp + "'><p>a</p><p>b</p><p>c</p></div>"
           "<div id=o style='-webkit-line-clamp:2;overflow:hidden'>" + lines + "</div>");
    p.eval("const box = e => { const r = e.getBoundingClientRect(); return [r.x, r.width, r.height].map(Math.round).join() }, all = e => getComputedStyle(e).display + ' ' + box(e) + [...e.children].filter(c => c.localName !== 'br').map(c => ' ' + box(c)).join('')");
    CHECK(p.is("all(s)", "flow-root 0,300,40") && p.is("all(n)", "-webkit-box 0,300,80") && p.is("all(o)", "block 0,300,80"));
    CHECK(p.is("all(h)", "-webkit-box 0,300,20 0,20,20 20,260,20 280,20,20") && p.is("all(j)", "-webkit-box 0,300,40 0,20,20 280,20,20"));
    CHECK(p.is("j.children[0].getBoundingClientRect().y - j.getBoundingClientRect().y", "10") && p.is("v.getBoundingClientRect().height", "50"));
    // Of the items only the old properties count
    Page q("<style>body { margin: 0; font: 16px/20px Arial; width: 300px } i, b { display: block; width: 20px } div { display: -webkit-box }</style>"
           "<div id=a style='-webkit-box-pack:center;-webkit-box-direction:reverse'><i>1</i><b>2</b></div><div id=b style='-webkit-box-pack:end;-webkit-box-align:end;height:50px'><i style='-webkit-box-ordinal-group:2'>1</i><b>2</b></div>"
           "<div id=c style='-webkit-box-orient:vertical;-webkit-box-pack:end;-webkit-box-align:center;height:90px'><i>1</i><b>2</b></div><div id=d><i style='width:200px'>1</i><b style='width:200px'>2</b></div>"
           "<div id=e><i style='width:200px;-webkit-box-flex:1'>1</i><b style='width:200px;flex:1;order:-1'>2</b></div><div id=f style='justify-content:center;align-items:center;height:50px'><i>1</i><b style='align-self:flex-end'>2</b></div>"
           "<div id=g style='-webkit-box-orient:vertical'><i style='margin:5px 0'>1</i><b style='margin:5px 0;width:auto'>2</b></div><div id=h style='-webkit-box-orient:vertical;height:100px;-webkit-box-pack:justify'><i>1</i><b style='-webkit-box-flex:1'>2</b><i>3</i></div>");
    CHECK(q.is("[...'abcdefgh'].map(i => { const e = document.getElementById(i), r = e.getBoundingClientRect(); return [...e.children].map(c => { const q = c.getBoundingClientRect(); return [q.x - r.x, q.y - r.y, q.width, q.height].map(Math.round).join() }).join(' ') }).join('|')",
               "150,0,20,20 130,0,20,20|280,30,20,20 260,30,20,20|140,50,20,20 140,70,20,20|0,0,200,20 200,0,200,20|0,0,300,20 300,0,0,20|0,0,20,50 20,0,20,50|0,5,20,20 0,35,300,20|0,0,20,20 0,20,20,60 0,80,20,20"));
    Page r("<style>* { margin: 0; font: 16px/20px Arial } div { display: -webkit-box; width: 60px } i { display: block }</style><div id=a style='-webkit-box-orient:vertical;height:30px'><i style='flex-basis:0'>a</i><i style='-webkit-box-flex:1'>b b b b b b b b</i></div>"
           "<div id=c style='-webkit-box-orient:vertical;height:30px'><i style='height:20px;-webkit-box-flex:1'>a</i><i style='height:20px;-webkit-box-flex:1'>b</i></div><div id=b><i style='-webkit-box-flex:1'>aaaaaaaaaa</i><i style='width:80px'>b</i></div>");
    CHECK(r.is("[a, c, b].map(e => [...e.children].map(c => c.offsetWidth + 'x' + c.offsetHeight)).join('|')", "60x0,60x30|60x15,60x15|0x20,80x20"));
    CHECK(p.is("c.getBoundingClientRect().height", "40") && p.is("m.getBoundingClientRect().height", "40"));
}

void test_cursors() {
    Page p("<map name=m><area id=area href=x shape=rect coords=0,0,1,1></map><a id=noh>x</a><a id=h href=x>x<b id=inh>y</b></a><label id=label>l</label><select id=select><option id=opt>1</select><textarea id=ta></textarea>"
           "<button id=b disabled></button><input id=i1><input id=i2 type=submit><input id=i3 type=image><input id=i4 type=checkbox><input id=i5 type=date><input id=i6 disabled><input id=i7 readonly><div id=c style='cursor: url(a.cur) 2 3, grab'><i id=k>x</i></div><p id=z style='cursor: zoom-out'>");
    CHECK(p.is("['area', 'noh', 'h', 'inh', 'label', 'select', 'opt', 'ta', 'b', 'i1', 'i2', 'i3', 'i4', 'i5', 'i6', 'i7', 'z'].map(i => getComputedStyle(document.getElementById(i)).cursor).join()",
               "pointer,auto,pointer,pointer,default,default,default,text,default,text,default,pointer,default,default,default,text,zoom-out"));
    CHECK(p.is("getComputedStyle(k).cursor", "url(\"https://style.test/a.cur\") 2 3, grab"));
}

// An <svg> or its picture without a size of its own, in boxes that stretch
void test_svg_sizes() {
    const std::string svg = "viewBox='0 0 4 2'", img = "src=\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 4 2'></svg>\"", rel = "<div style='position:relative;height:30px;width:200px'>",
                      flex = "<div style='display:flex;width:200px;";
    Page p("<body style='margin:0;width:800px'>" + rel + "<svg id=s2 " + svg + " style='position:absolute'></svg></div>" + rel + "<svg id=s3 " + svg + " style='position:absolute;left:10px;right:20px'></svg></div>" +
           rel + "<svg id=s5 " + svg + " style='position:absolute;height:100%'></svg></div>" + flex + "height:40px'><svg id=s6 " + svg + "></svg></div>" + flex + "height:40px'><svg id=s7 " + svg + "></svg><b style='width:50px'>x</b></div>" +
           flex + "height:40px;align-items:center'><svg id=s8 " + svg + "></svg></div>" + flex + "flex-direction:column'><svg id=s9 " + svg + "></svg></div><div style='display:grid;width:200px;height:50px'><svg id=s13 " + svg + "></svg></div>" +
           flex + "height:40px'><img id=i7 " + img + "></div>" + flex + "align-items:flex-start'><img id=i8 " + img + "></div>");
    for (int i = 0; i < 3; ++i) { p.b.tick_frame(true, 0.016f); p.b.update(); }
    CHECK(p.is("['s2', 's3', 's5', 's6', 's7', 's8', 's9', 's13', 'i7', 'i8'].map(i => { const r = document.getElementById(i).getBoundingClientRect(); return r.width + 'x' + r.height }).join()",
               "200x100,170x85,60x30,80x40,80x40,200x100,200x100,200x100,80x40,200x100"));
}

// A logo with only a ratio is as wide as its height makes it, in boxes that are as wide as their content too
void test_svg_width_from_height() {
    const std::string svg = "<svg viewBox='0 0 193 54' style='", end = "'></svg>", row = "<div class=r style='display:flex'>";
    std::string html = "<style>body{margin:0}.r{height:54px}svg{display:block}</style>";
    for (const std::string& h : {row + svg + "height:100%;width:auto" + end, row + "<span style='display:flex'>" + svg + "height:54px;width:auto" + end, row + "<span style='display:flex;height:54px'>" + svg + "height:100%" + end,
                                 row + "<a style='display:flex;height:54px'><span style='display:flex;height:100%'>" + svg + "height:100%;width:auto" + end + "</span></a>", row + "<span style='height:54px'>" + svg + "height:100%" + end,
                                 "<div class=r><span style='display:inline-block;height:54px'>" + svg + "height:100%" + end, "<div class=r><span style='float:left;height:54px'>" + svg + "height:54px" + end,
                                 "<div class=r style='display:flex;flex-direction:column;align-items:center'>" + svg + end, row + "<span style='display:flex'>" + svg + end,
                                 row + "<span style='display:flex;box-sizing:border-box;padding:5px;border:2px solid;max-height:34px'>" + svg + end})
        html += h + "</span></div>";
    Page p(html);
    CHECK(p.is("[...document.querySelectorAll('svg')].map(e => { const r = e.getBoundingClientRect(); return Math.round(r.width) + 'x' + Math.round(r.height) }).join()",
               "193x54,193x54,193x54,193x54,193x54,193x54,193x54,193x54,193x54,71x20"));
}

// Names and dots need no space between them, nor do the strings; values are those of Chromium
void test_grid_areas() {
    Page p("<body style='margin:0'><div id=a></div><div id=g style='display:grid;width:100px;grid-auto-columns:1fr;grid-template-areas:\". a . .\"'><b id=b style='grid-area:a'>x</b></div>");
    const std::pair<const char*, const char*> kValues[] = {
        {R"(". . . . ."".text.picker."".text. . .")", R"(". . . . ." ". text . picker ." ". text . . .")"}, {R"("a...b")", R"("a . b")"}, {R"("a a" "a")", ""}, {R"("a b" "b a")", ""},
        {R"("")", ""}, {R"("a" "")", ""}, {R"("a b"'c d')", R"("a b" "c d")"}, {R"("a!")", ""}, {R"("...  a")", R"(". a")"}, {R"(". .")", R"(". .")"}, {R"("a a" "a a")", R"("a a" "a a")"},
        {"none", "none"}, {R"("a" none)", ""}, {R"("1a 2")", R"("1a 2")"}};
    for (const auto& [set, want] : kValues) {
        const std::string js = "(() => { const v = `" + std::string(set) + "`; a.style.gridTemplateAreas = ''; if (!CSS.supports('grid-template-areas', v)) return ''; a.style.gridTemplateAreas = v; return getComputedStyle(a).gridTemplateAreas })()";
        CHECK(p.is(js, want));
    }
    CHECK(p.is("b.offsetLeft + ' ' + b.offsetWidth + ' ' + getComputedStyle(g).gridTemplateColumns", "25 25 25px 25px 25px 25px"));
}

// An indent is inherited as a length, and a field takes rem from the root; values are those of Chromium
void test_text_indent_units() {
    Page p("<style>html { font-size: 10px } body { margin: 0 } p { margin: 0 } input { font-size: 20px; text-indent: 4rem; padding: 0; border: 0; width: 200px }</style>"
           "<div id=a style='text-indent: 2em; font-size: 20px'><p id=b style='font-size: 10px'>x</p></div><div style='text-indent: 5rem; font-size: 20px'><p id=c>x</p></div><input id=f value=x>");
    CHECK(p.is("const at = e => { const r = document.createRange(); r.selectNodeContents(e); return getComputedStyle(e).textIndent + ' ' + r.getBoundingClientRect().x }; [b, c].map(at).join()", "40px 40,50px 50"));
    CHECK(p.is("getComputedStyle(f).textIndent", "40px"));
    const LayoutBox* field = p.b.layout_root()->find_box(p.b.document()->get_element_by_id("f"));
    CHECK(field && !field->inline_runs.empty() && std::fabs(field->inline_runs[0].rect.x - 40.0f) < 0.5f);
    CHECK(p.is("a.style.textIndent = 'auto'; getComputedStyle(a).textIndent", "40px"));
}

// Boxes of a page as "id:left,top,width", in Chromium's layout of the same markup
std::string boxes_of(const std::string& html, const char* what) {
    Browser b(1200, 800, true);
    b.load_html("<!doctype html>" + html, Url::parse("https://boxes.test/"));
    b.update();
    std::string out, err;
    if (!b.js_engine().eval("[...document.querySelectorAll('[id]')].map(x => { const y = (x.closest('.k') || document.body).getBoundingClientRect().top; return x.id + ':' + [...x.getClientRects()].map(r => (" + std::string(what) + ").map(v => +v.toFixed(1)).join()).join('/') }).join(' ')", &out, &err)) out = "error: " + err;
    return out;
}
bool same_boxes(const std::string& got, const std::string& want) {
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    return got == want;
}

// CSS UI 4.1: padding and border do not go below the width of a box with box-sizing: border-box
void test_least_widths() {
    CHECK(same_boxes(boxes_of("<style>body { margin: 0; width: 600px } * { box-sizing: border-box } [id] { padding: 0 50px; height: 5px }</style><div id=a style='width: 40px'></div><div id=b style='max-width: 40px'></div>"
                              "<i id=c style='display: inline-block; width: 40px'></i><div id=d style='position: absolute; width: 40px'></div><div id=e style='position: absolute; max-width: 40px'></div>"
                              "<div style='display: grid; grid-template-columns: 30px 40px'><i id=f></i><i id=g style='max-width: 60px'></i></div><div style='display: flex'><i id=h style='max-width: 60px; flex: 1'></i></div>"
                              "<div id=j style='float: left; max-width: 20px'></div><img id=k style='width: 30px'>", "[r.width]"),
                     "a:100 b:100 c:100 d:100 e:100 f:100 g:100 h:100 j:100 k:100"));
    CHECK(same_boxes(boxes_of("<style>body { margin: 0; width: 600px } * { box-sizing: border-box } i { padding: 0 50px; height: 5px; display: block } [id] { float: left; clear: both }</style>"
                              "<div id=a><i style='width: 40px'></i></div><div id=b><i style='max-width: 40px'></i></div><div id=c><i style='display: inline-block; width: 40px'></i></div><div id=d style='display: flex'><i style='width: 40px'></i></div>"
                              "<div id=e style='display: grid'><i style='width: 40px'></i></div><div id=f><i style='float: left; max-width: 10px'></i><i style='float: left; width: 10px'></i></div><div id=h style='min-width: 30px; max-width: 10px; padding: 0 20px'></div>", "[r.width]"),
                     "a:100 b:100 c:100 d:100 e:100 f:200 h:40"));
}

// CSS 2.1 9.5: a line is as short as all floats beside it allow, also those that begin below its top. Values of Chromium
void test_lines_beside_floats() {
    CHECK(same_boxes(boxes_of("<style>body { margin: 0; font: 16px/20px monospace; width: 400px } .a, .b { float: left; width: 100px; height: 30px } .b { clear: both; width: 200px; height: 60px } i { display: inline-block; width: 60px; height: 10px }"
                              ".k { clear: both; display: flow-root; width: 400px; margin-bottom: 10px } .r { float: right; width: 150px; height: 25px } .s { float: right; clear: right; width: 250px; height: 40px }</style>"
                              "<div class=k><div class=a></div><div class=b></div><i id=a></i> <i id=b style='height: 40px'></i> <i id=c></i></div>"
                              "<div class=k><div class=a></div><div class=b></div><i id=d></i> <i id=e></i> <i id=f></i> <i id=g style='height: 40px; width: 180px'></i> <i id=h></i></div>"
                              "<div class=k><div class=r></div><div class=s></div><span id=s>aaaa bbbb cccc dddd eeee ffff gggg hhhh iiii jjjj kkkk llll mmmm</span></div>"
                              "<div class=k style='text-indent: 30px'><div class=a></div><div class=b></div><i id=i style='width: 150px; height: 35px'></i></div>"
                              "<div class=k style='text-indent: 30px'><div class=a></div><div class=b></div><i id=j style='width: 180px; height: 35px'></i></div>"
                              "<div class=k><div class=a></div><div class=b style='height: 30px'></div><i id=k style='width: 390px; height: 35px'></i></div>", "[r.left, r.top - y, r.width]"),
                     "a:200,30,60 b:269.6,0,60 c:339.3,30,60 d:100,5,60 e:169.6,5,60 f:239.3,5,60 g:200,20,180 h:200,70,60 s:0,0,231.2/0,20,134.9/0,40,134.9/0,60,86.7 i:230,0,150 j:30,90,180 k:0,60,390"));
}

// CSS Flexbox 9.7: items shrink by their content, not by padding and border. Values of Chromium
void test_flex_sides() {
    Browser b(1200, 800, true);
    b.load_html("<!doctype html><style>* { box-sizing: border-box } body { margin: 0; font: 16px/20px monospace } .f { display: flex; width: 600px } .p > :first-child { padding: 0 50px } .c { flex-direction: column; height: 200px; width: 100px }"
                ".c > :first-child { padding: 30px 0 } .q > * { flex: 1 1 0 } .s > * { flex: 0 1 500px } .c.s > * { flex: 0 1 150px; min-height: 0 }</style>"
                "<div class='f p q'><i></i><i></i></div><div class='f p q' style='width: 80px'><i></i><i></i></div><div class='f p s'><i></i><i></i><i></i></div><div class='f p s'><i style='min-width: 10px; flex-basis: 20px'></i><i></i><i></i></div>"
                "<div class='f c q'><i></i><i></i></div><div class='f c s'><i></i><i></i><i></i></div><div class='f c s'><i style='flex-basis: 10px'></i><i></i><i></i></div><div class='f p s'><i style='max-width: 60px'></i><i></i></div>"
                "<div class='f p s'><i style='box-sizing: content-box'></i><i></i></div><div class='f p'><i style='width: 40px; flex: none'></i><i style='flex: 1'></i></div>", Url::parse("https://flex.test/"));
    b.update();
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('.f')].map(x => [...x.children].map(n => +n.getBoundingClientRect()[x.matches('.c') ? 'height' : 'width'].toFixed(1)).join()).join(' | ')", &out, &err));
    const std::string want = "350,250 | 100,0 | 242.9,178.6,178.6 | 100,250,250 | 130,70 | 92.3,53.8,53.8 | 60,70,70 | 100,500 | 350,250 | 100,500";
    if (out != want) std::fprintf(stderr, "  flex: %s %s\n", out.c_str(), err.c_str());
    CHECK(out == want);
}

// A space in front of the end of an inline element hangs as well; padding and margin behind it only count if nothing follows
void test_space_before_end() {
    const std::string style = "<style>body { margin: 0; font: 20px/20px monospace } div { float: left; clear: both } b { font-weight: 400; padding: 0 5px; margin-right: 2px }</style>";
    std::string widths, fixed;
    for (const char* s : {"<b> aa bb </b>", "<b> aa bb </b> ", "<b><b> aa bb </b> </b>", "<b> aa bb </b><i> c</i>"}) widths += std::string("<div id=a>") + s + "</div>";
    CHECK(same_boxes(boxes_of(style + widths, "[x.offsetHeight]"), "a:20 a:20 a:20 a:20"));
    for (const char* s : {"<b>aa bb </b>c", "<b>aa bb </b>", "<b>aa bb</b> c", "<b>aa bb </b> c", "<b>aa bb </b><br>c"}) fixed += std::string("<div id=a style='width: 66px'>") + s + "</div>";
    CHECK(same_boxes(boxes_of(style + fixed, "[x.firstChild.getClientRects().length]"), "a:1 a:2 a:2 a:1 a:2"));
}

// CSS 2.1 10.8.1: the baseline of an inline-block is that of its last line, also of one without text. Values of Chromium
void test_lines_without_text() {
    std::string page = "<style>body { margin: 0; font: 16px/20px monospace } .k { height: 120px } b { display: inline-block; width: 50px } u { display: inline-block; width: 47px; height: 47px } .m { vertical-align: middle } s { display: inline-block; width: 30px; height: 10px; vertical-align: middle }</style>";
    for (const char* in : {"<u class=m></u>", "<u></u>", "<u style='vertical-align: top'></u>", "<u class=m></u><p style='margin: 0; height: 9px'></p>", "<br>", "<i style='padding: 3px'></i>", "<div style='height: 9px'><u class=m></u></div>"})
        page += std::string("<div class=k>x<b>") + in + "</b><s id=a></s></div>";
    page += "<div class=k>x<b style='overflow: hidden'><u class=m></u></b><s id=a></s></div><div class=k style='display: flex; align-items: baseline'><b><u class=m></u></b><s id=a></s></div>";
    CHECK(same_boxes(boxes_of(page, "[Math.round(r.top - y)]"), "a:19 a:38 a:6 a:19 a:6 a:6 a:19 a:38 a:18"));
    // Text that is moved in its box takes the baseline along
    page = "<style>body { margin: 0; font: 16px/20px monospace } .k { height: 120px } b { display: inline-block } button { font: inherit; line-height: 20px; height: 60px; padding: 0; border: 0 } s { display: inline-block; width: 30px; height: 10px }</style>";
    for (const char* in : {"<button>ab</button>", "<span><button>ab</button></span>", "<b><button>ab</button></b>", "<table style='display: inline-table; border-spacing: 0'><td style='padding: 20px 0 0; vertical-align: baseline'>ab<td style='padding: 0; vertical-align: baseline'>cd</table>",
                           "<b style='display: inline-flex; height: 80px; align-items: baseline'><button>ab</button><span>cd</span></b>"})
        page += std::string("<div class=k>x") + in + "<s id=a></s></div>";
    CHECK(same_boxes(boxes_of(page, "[Math.round(r.bottom - y)]"), "a:35 a:35 a:35 a:35 a:35"));
}

// HTML 4.8.7: an <object> shows its picture, and what is inside if there is none. Sizes of Chromium
void test_object_images() {
    const auto svg = [](const char* size) { return "'data:image/svg+xml,<svg xmlns=%22http://www.w3.org/2000/svg%22 " + std::string(size) + "></svg>'"; };
    const std::string own = svg("width=%2240%22 height=%2220%22");
    for (const bool refused : {false, true}) {
        Browser b(1200, 800, true);
        b.load_html(std::string("<!doctype html>") + (refused ? "<meta http-equiv=content-security-policy content=\"object-src 'none'\">" : "") + "<style>body { margin: 0; font: 20px/20px monospace }</style><script>const ev = [], got = e => ev.push(e.type + e.target.id)</script>"
                    "<object id=a type=image/svg+xml data=" + own + " onload=got(event)><i id=b>x</i></object><br><object id=c width=80 data=" + svg("viewBox=%220 0 40 20%22") + "></object><br>"
                    "<object id=d type=image/png data='data:image/png;base64,AAAA' onerror=got(event)><i id=e>xy</i></object><br><object id=f type=text/html data=" + own + "><i id=g>x</i></object><br>"
                    "<embed id=h type=image/svg+xml src=" + own + "><br><object id=i style='display: block; width: 60px; height: 30px' data=" + own + "></object>", Url::parse("https://object.test/"));
        b.update();
        std::string out, err;
        CHECK(b.js_engine().eval("[...document.querySelectorAll('body [id]')].map(x => { const r = x.getBoundingClientRect(); return x.id + (r.width > 30 ? Math.round(r.width) + 'x' + r.height : r.width > 0 ? '+' : '-') }).join(' ') + ' ' + ev", &out, &err));
        CHECK(same_boxes(out, refused ? "a+ b+ c- d+ e+ f+ g+ h- i60x30 " : "a40x20 b- c80x40 d+ e+ f+ g+ h40x20 i60x30 loada,errord"));
    }
}

// CSS Flexbox 4: text nodes next to each other are one item, and stay nodes of their own; sizes by those of one node
void test_joined_texts() {
    for (const char* css : {"display:flex", "display:inline-flex;gap:10px", "display:grid;gap:10px", "display:flex;flex-direction:column;gap:5px"}) {
        for (const char* tag : {"div", "button"}) {
            Page p("<style>" + std::string(tag) + " { " + css + "; width: 200px; padding: 0; border: 0; font: 16px/20px Arial }</style><body></body>");
            CHECK(p.is("const make = parts => { const e = document.createElement('" + std::string(tag) + "'); e.append(...parts); document.body.append(e); const r = document.createRange(); r.selectNodeContents(e); const b = r.getBoundingClientRect();"
                       "const o = [b.x - e.getBoundingClientRect().x, b.width, b.height].map(Math.round).join(' '); if (parts.length > 2) { r.selectNode(e.childNodes[1]); window.middle = r.getBoundingClientRect().width } e.remove(); return o };"
                       "const one = make(['Accept & Close']); [['Accept ', '&', ' Close'], ['Accept', ' ', document.createComment('x'), '& Close'], [' Accept', ' & ', 'Close ']].map(l => make(l) === one).join()", "true,true,true"));
            CHECK(p.is("middle > 15 && middle < 25", "true")); // " & "
        }
    }
    Page p("<body style='margin:0;font:16px/20px Arial'><div id=d style='display:flex;justify-content:space-between;width:200px'>a<b>b</b>c<!-- -->d</div>");
    CHECK(p.is("const at = n => { const r = document.createRange(); r.selectNode(n); return r.getBoundingClientRect() }; const n = d.childNodes; [at(n[0]).x, Math.round(at(n[4]).right), Math.abs(at(n[2]).right - at(n[4]).x) < 0.1].join()", "0,200,true"));
}

// The text of a <textarea> is as high as its lines, whatever its rows say; values are those of Chromium
void test_textarea_scroll_height() {
    Page p("<textarea id=t style='box-sizing:border-box;height:38px;padding:8px 5px;border:0;font:16px/22px Arial;width:300px'></textarea>");
    CHECK(p.is("[ '', 'x', '\\n', 'a\\nb\\nc'].map(v => (t.value = v, t.scrollHeight)).join()", "38,38,60,82"));
    CHECK(p.is("t.value = ''; t.placeholder = 'x'; t.scrollHeight", "38"));
    CHECK(p.is("t.style.height = 'auto'; t.rows = 3; t.offsetHeight + ' ' + t.scrollHeight", "82 82"));
}

// HTML 3.2.7: innerText is the text as rendered. Values of Chromium
// The line height in `font` is relative to the font size that the element has in the end
void test_line_height_of_font() {
    Page p(R"(<style>div { font-size: 20px } h1 { font: bold 150%/1.5em sans-serif } #a { font-size: 1.1em } #b { font-size: 10px; font: bold 150%/1.5em sans-serif }
        #c { --l: 120%; font: 30px/var(--l) serif; font-size: 10px } #d::before { content: "x"; font: 30px/2em serif; font-size: 10px; display: block }
        #e { font: 30px/2 serif; font-size: 10px } #f { font: 30px/3em serif; font-size: 0 }</style>
        <div><h1 id=a>T</h1><h1 id=b>T</h1><p id=c>T</p><p id=d>T</p><p id=e>T</p><p id=f>T</p></div>)");
    CHECK(p.is("[a, b, c, d, e, f].map(x => { const s = getComputedStyle(x, x === d ? '::before' : null); return s.fontSize + '/' + s.lineHeight }).join()",
               "22px/33px,30px/45px,10px/12px,10px/20px,10px/20px,0px/0px"));
}

void test_inner_text() {
    const struct { const char* html; const char* of; const char* text; } cases[] = {
        {"<p>a</p><p>b<br>c</p>", "", "a\n\nb\nc"},
        {"<p>x</p><p>y</p>z<div>q</div>", "", "x\n\ny\n\nz\nq"},
        {"a<span class=hid>h</span>b", "", "ab"},
        {"a<div class=hid>h</div>b", "", "ab"},
        {"<div class=hid><b>x</b></div>y", "", "y"},
        {"a <b> b </b> c", "", "a b c"},
        {"a<span class=ib> b </span>c", "", "abc"},
        {"a <span class=ib> b </span> c", "", "a b c"},
        {"<span class=cap>abc</span>d", "", "ABCd"},
        {"<span class=pre> a  b\n c </span>d", "", " a  b\n c d"},
        {"<div class=pre>a\n\nb\n</div>c", "", "a\n\nb\n\nc"},
        {"<div class=pl>a   b \n  c</div>d", "", "a b\nc\nd"},
        {"<div class=pw>a  b </div>c", "", "a  b \nc"},
        {"<table><tr><td>a<td>b<tr><td>c<td>d</table>", "", "a\tb\nc\td"},
        {"<table><thead><tr><th>h<th>i<tbody><tr><td>1<td>2</table>e", "", "h\ti\n1\t2\ne"},
        {"<table><caption>cc</caption><tr><td>a</table>", "", "cc\na"},
        {"<table><tr><td><p>a</p><td>b</table>", "", "a\n\n\tb"},
        {"x<table><tr><td>a<td><tr><td><td></table>y", "", "x\na\t\n\t\ny"},
        {"<div class=fx><span>a</span><span>b</span></div>", "", "a\nb"},
        {"<div class=fx><span>a</span> <b>b</b></div>c", "", "a\nb\nc"},
        {"a<span class=fl>b</span>c", "", "a\nb\nc"},
        {"a<span class=ab>b</span>c", "", "a\nb\nc"},
        {"a<span class=iv>b<i class=vi>c</i></span>d", "", "acd"},
        {"<div class=ct>a<p>b</p></div>c", "", "a\n\nb\n\nc"},
        {"<ul><li>a<li>b</ul>", "", "a\nb"},
        {"a<br>", "", "a\n"},
        {"<br>a", "", "\na"},
        {"a<br><br>b", "", "a\n\nb"},
        {"a <br> b", "", "a\nb"},
        {"<div>a</div><br><div>b</div>", "", "a\n\n\nb"},
        {"<div></div>a<div></div>b", "", "a\nb"},
        {"<h1>a</h1><h2>b</h2>", "", "a\nb"},
        {"<textarea>abc</textarea>x", "", "x"},
        {"<select><option>a<option>b</select>x", "", "a\nb\nx"},
        {"<select><optgroup label=L><option>a</optgroup><option>b</select>", "", "a\nb"},
        {"<button>a b</button>c", "", "a bc"},
        {"<input value=q>x", "", "x"},
        {"<img alt=abc>x", "", "x"},
        {"a <img> b", "", "a  b"},
        {"<video>v</video><audio>a</audio><canvas>c</canvas><iframe></iframe>x", "", "x"},
        {"<progress>p</progress><meter>m</meter>x", "", "x"},
        {"<object>ob</object>x", "", "x"},
        {"<svg><text>abc</text><title>t</title></svg>x", "", "abc\nx"},
        {"<script>s</script><style>t</style><template>u</template><noscript>n</noscript>x", "", "x"},
        {"<details><summary>s</summary>d</details>x", "", "s\nx"},
        {"<details>a<summary>s</summary>b<summary>t</summary></details>x", "", "s\nx"},
        {"<details open><summary>s</summary>d</details>x", "", "s\nd\nx"},
        {"<ruby>a<rp>(</rp><rt>b</rt><rp>)</rp></ruby>c", "", "abc"},
        {"<fieldset><legend>l</legend>f</fieldset>g", "", "l\nf\ng"},
        {"a&nbsp; b", "", "a  b"},
        {"a​b c­c", "", "a​b c­c"},
        {"<hr>a<hr>b", "", "a\nb"},
        {"<dl><dt>a<dd>b</dl>", "", "a\nb"},
        {"<span class=bl>a</span>b", "", "a\nb"},
        {"<pre>a\nb</pre>c", "", "a\nb\nc"},
        {" <p> a </p> ", "", "a"},
        {"<label>a</label> <b>b</b>", "", "a b"},
        {"a<wbr>b", "", "ab"},
        {"<center>a</center>b", "", "a\nb"},
        {"<div hidden>a</div>b", "", "b"},
        {"<div><div><p>a</p></div></div>b", "", "a\n\nb"},
        {"<p>a</p><div>b</div>", "", "a\n\nb"},
        {"a\n<!-- c -->\nb", "", "a b"},
        {"<q>a</q>", "", "a"},
        {"<p class=hid>a<b>b</b></p>", "p", "ab"},
        {"<div class=hid><p>a</p><p>b</p></div>", "p", "a"},
        {"<div class=hid><p>a</p><p>b</p></div>", "div", "ab"},
        {"<div class=ct><p>a</p><p>b</p></div>", "div", "a\n\nb"},
        {"<textarea>abc</textarea>", "textarea", ""},
        {"<select><option>a<option>b</select>", "select", "a\nb"},
        {"<button><p>a</p>b</button>", "button", "a\n\nb"},
        {"<table><tr><td>a<td>b</table>", "tr", "a\tb"},
        {"<table><tr><td>a<td>b</table>", "td", "a"},
        {"<script>a  b</script>", "script", "a  b"},
        {"<pre>  a\n</pre>", "pre", "  a\n"},
        {"<video>v</video>", "video", ""},
        {"<div class=iv>a</div>", "div", ""},
        {"<details>x<summary>s</summary></details>", "details", "s"},
        {"<style>a  b</style>", "style", "a  b"},
        {"<canvas>a  b</canvas>", "canvas", ""},
        {"<div class=fx><span>a <b>c</b></span></div>", "span", "a c"},
        {"<span class=cap>a</span>", "span", "A"},
    };
    for (const char* in : {"document", "f.contentDocument"}) {
        Page p("<body><iframe id=f></iframe></body>");
        p.is(("const css = '.hid{display:none}.cap{text-transform:uppercase}.pre{white-space:pre}.pl{white-space:pre-line}.pw{white-space:pre-wrap}.ib{display:inline-block}.fx{display:flex}.fl{float:left}"
              ".ab{position:absolute}.iv{visibility:hidden}.vi{visibility:visible}.ct{display:contents}.bl{display:block}'; var doc = " + std::string(in) + ", d = doc.createElement('div'), s = doc.createElement('style');"
              "s.textContent = css; doc.head.append(s); doc.body.append(d); 1").c_str(), "1");
        for (const auto& c : cases) {
            p.is((std::string("d.innerHTML = `") + c.html + "`; 1").c_str(), "1");
            const bool ok = p.is(*c.of ? ("d.querySelector('" + std::string(c.of) + "').innerText").c_str() : "d.innerText", c.text);
            if (!ok) std::fprintf(stderr, "  %s: %s of %s\n", in, c.of, c.html);
            CHECK(ok);
        }
        CHECK(p.is("d.innerHTML = 'x'; d.style.whiteSpace = 'pre'; d.append(' y  z'); d.innerText", "x y  z"));
        CHECK(p.is("d.innerHTML = '<p>a</p><p class=hid>b  c</p>'; d.remove(); d.innerText", "ab  c"));
    }
}

} // namespace

void run_computed_style_tests() {
    test_values();
    test_plain_elements();
    test_boxless_pseudo_elements();
    test_other_pseudo_elements();
    test_webkit_box();
    test_cursors();
    test_svg_sizes();
    test_svg_width_from_height();
    test_grid_areas();
    test_text_indent_units();
    test_joined_texts();
    test_least_widths();
    test_space_before_end();
    test_object_images();
    test_lines_without_text();
    test_lines_beside_floats();
    test_flex_sides();
    test_textarea_scroll_height();
    test_inner_text();
    test_line_height_of_font();
}
