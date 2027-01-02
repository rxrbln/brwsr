// Layouts that keep what did not change: each one is compared with a full layout, box by box
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <string>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_relayout_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct TestPage {
    Browser b{800, 600, true};
    explicit TestPage(const std::string& html, const std::string& doctype = "<!doctype html>") {
        b.load_html(doctype + "<style>body { margin: 0 }</style><script>const at = id => document.getElementById(id)</script>" + html, Url::parse("https://relayout.test/"));
        b.update();
    }
    // Elements that the layout after the script computed again
    uint64_t after(const std::string& script) {
        const uint64_t was = b.layout_stats().elements, differences = b.layout_stats().differences;
        std::string res, err;
        const bool ok = b.js_engine().eval(script, &res, &err);
        if (!ok) std::fprintf(stderr, "  %s: %s\n", script.c_str(), err.c_str());
        b.update();
        if (b.layout_stats().differences != differences) std::fprintf(stderr, "  after: %s\n", script.c_str());
        CHECK(ok && b.layout_stats().differences == differences);
        return b.layout_stats().elements - was;
    }
};

std::string rows(int n) {
    std::string s;
    for (int i = 0; i < n; ++i) s += "<div class=row id=r" + std::to_string(i) + "><p>one <b>two</b> three</p><p>four</p></div>";
    return s;
}

// Only the way to the change and the changed block itself
void test_kept_blocks() {
    TestPage p("<style>.row { padding: 3px } .big { height: 90px }</style><div id=list>" + rows(50) + "</div>");
    const uint64_t all = p.b.layout_root()->laid_out;
    CHECK(all > 150);
    CHECK(p.after("at('r7').firstChild.firstChild.data = 'much longer text than before'") < 12);
    CHECK(p.after("at('r0').className = 'row big'") < 12);
    CHECK(p.after("at('r0').remove()") < 12);
    CHECK(p.after("at('list').prepend(Object.assign(document.createElement('div'), {className: 'row', textContent: 'new'}))") < 12);
    CHECK(p.after("at('list').append(at('r3')); at('r5').after(at('r9'))") < 20);
    CHECK(p.after("const r = at('r20'); r.remove(); r.firstChild.textContent = 'changed while it was away'; at('r30').before(r)") < 20);
    CHECK(p.after("at('r12').append(at('r13')); at('r14').after(at('r15').firstChild)") < 20);
    CHECK(p.after("at('r16').innerHTML = '<p>new</p>'") < 12);
    CHECK(p.after("at('r11').style.display = 'none'") < 12);
    CHECK(p.after("at('r11').style.display = ''") < 12);
    CHECK(p.after("at('list').style.width = '300px'") > 100);
    CHECK(p.after("at('list').style.width = ''; document.body.style.fontSize = '20px'") > 100);
}

// Of a table only the changed cell, as long as its columns stay as wide
void test_kept_cells() {
    std::string html = "<style>td { padding: 2px; height: 30px }</style><table id=t><tr><td style='width: 200px'>first<td style='width: 200px'>row</tr>";
    for (int i = 0; i < 300; ++i) html += "<tr id=r" + std::to_string(i) + "><td>row " + std::to_string(i) + "<td><p>value</p></tr>";
    TestPage p(html + "</table>");
    CHECK(p.b.layout_root()->laid_out > 900);
    CHECK(p.after("at('r7').cells[0].textContent = 'new'") < 12);
    CHECK(p.after("at('r7').cells[1].firstChild.style.height = '90px'") < 12);
    CHECK(p.after("at('r8').remove()") < 12);
    CHECK(p.after("at('r9').after(at('r200'))") < 20);
    CHECK(p.after("at('r0').cells[0].textContent = 'aVeryLongWordThatMakesTheWholeColumnWiderThanBefore'") > 300);
}

// Items that are laid out twice: the second time nothing of what the first one took out of the last layout may be used
void test_second_pass() {
    const std::string table = "<table><tr><td><table><tr><td><p>in</p><td>side</table><td>cell</table>";
    const std::string inner = "<div><div>" + rows(60) + table + "</div></div>";
    const std::string css = "<style>.c { display: flex; flex-direction: column } .r { display: flex } .top { height: 100vh } .m { flex: 1 1 auto; min-height: 0 } .s { overflow: auto } .g { display: grid }</style><p id=x>text</p>";
    for (const std::string& html : {
             "<div class='c top'><p>one</p><div class='c m'><p>two</p><div class='m s'>" + inner + "</div></div></div>",
             "<div class='c top'><div class='c m'><div class='c m'>" + inner + "</div></div></div>",
             "<div class=r style='height: 900px'><div class=c><div class=m>" + inner + "</div></div><div class=r>" + inner + "</div></div>",
             "<div class=g style='height: 2000px'><div class='c'><div class=m>" + inner + "</div></div><div style='height: 50%'>" + inner + "</div></div>",
             "<div class=g style='height: 100vh; grid-template-rows: auto 1fr'><div>head</div><div class=r style='min-height: 0'><div class=c style='flex: 1'><div class=s style='flex: 1'>" + inner + "</div></div><div class=c style='flex: 1'>" + inner + "</div></div></div>",
             "<table style='height: 3000px'><tr><td><div style='height: 100%'>" + inner + "</div><td>" + inner + "</table>"}) {
        TestPage p(css + html);
        for (const char* script : {"at('x').textContent = 'longer text'", "at('r7').firstChild.textContent = 'changed'", "at('r8').style.height = '90px'", "at('r9').remove()", "document.querySelector('td td p').textContent = 'new'", "at('x').style.height = '70px'"}) p.after(script);
    }
}

// The same for items of flex boxes and grids
void test_kept_items() {
    const std::string css = "<style>.f { display: flex; gap: 4px } .f > div { flex: 1 } .g { display: grid; grid-template-columns: 1fr 1fr 1fr } .c { display: flex; flex-direction: column }</style>";
    for (const char* kind : {"f", "g", "c"}) {
        std::string html = css + "<div class=" + kind + " id=o>";
        for (int i = 0; i < 12; ++i) html += "<div id=i" + std::to_string(i) + "><p>one <b>two</b></p>" + rows(10) + "</div>";
        TestPage p(html + "</div>");
        const uint64_t all = p.b.layout_root()->laid_out;
        CHECK(all > 360);
        CHECK(p.after("at('i3').firstChild.firstChild.data = 'six '") < all / 4);
        CHECK(p.after("at('i3').lastChild.style.height = '90px'") < all / 4);
        CHECK(p.after("at('i3').lastChild.style.height = ''") < all / 4);
    }
}

// A column as high as the window is laid out twice, the second time with what the first one made or kept
void test_repeated_items() {
    std::string html = "<style>.c { display: flex; flex-direction: column } #top { height: 100vh } .m { flex: 1 1 auto; min-height: 0 } .s { overflow: auto }</style><div class=c id=top><div>head</div>";
    for (int i = 0; i < 6; ++i) html += "<div class='c m'><p id=p" + std::to_string(i) + ">text</p>";
    TestPage p(html + "<div class='m s'>" + rows(100) + "</div>");
    CHECK(p.b.layout_root()->laid_out < 1500);
    CHECK(p.after("at('p5').textContent = 'changed'") < 100);
    CHECK(p.after("at('r50').firstChild.textContent = 'changed'") < 100);
}

// Blocks without a percentage are kept if only the height around them is another one, those with one are not
void test_open_height() {
    for (const char* doctype : {"<!doctype html>", ""})
        for (const char* own : {"", "height: 50%", "min-height: 40%", "max-height: 5%", "height: calc(10% + 7px)", "position: relative; top: 20%"}) {
            TestPage p(std::string("<style>.c { display: flex; flex-direction: column; height: 100vh } .m { flex: 1 1 auto; min-height: 0 } .q { ") + own + " }</style><div class=c><p id=x>one</p><div class=m>" +
                   "<div class=q><div class=q>in</div><img class=q width=9 height=9></div><div><div class=q>two</div></div>" + rows(20) + "</div></div>", doctype);
            CHECK(p.b.document()->quirks == !*doctype);
            for (const char* script : {"at('x').textContent = 'two'", "at('x').style.height = '200px'", "at('r3').firstChild.textContent = 'new'", "document.querySelector('.c').style.height = '300px'", "document.querySelector('.c').style.height = 'auto'"}) p.after(script);
        }
}

// A box whose insets change goes to its new place without a layout, if nothing else depends on it
void test_insets() {
    TestPage p("<style>.a { position: absolute; width: 30px; height: 20px } #o { position: relative; overflow: hidden; height: 200px; margin: 7px } #s { position: relative; overflow: auto; height: 90px }</style>"
           "<div id=o><div class=a id=a style='left: 5px; top: 5px'>a<div class=a id=i style='right: 1px; bottom: 2px'>i</div></div><div class=a id=b style='right: 10%; bottom: 4px'>b</div>"
           "<div id=w style='position: absolute; left: 10px; top: 3px'>by its content</div></div><div id=f style='position: fixed; left: 1vw; top: 1em'>fixed</div>"
           "<div id=s><p style='height: 300px'>text</p><div class=a id=c style='left: 0; top: 0'>c</div></div>"
           "<div style='position: relative; display: grid'><div class=a id=g style='left: 10%; top: 0'>g</div></div><div class=a id=x style='left: 1px; top: 1px'><div style='position: fixed; top: 3px'>fixed</div></div><div class=a id=y style='left: 0; top: 0'>y</div>");
    const auto layouts = [&](const std::string& script) {
        const uint64_t was = p.b.layout_stats().layouts;
        p.after(script);
        return p.b.layout_stats().layouts - was;
    };
    for (const char* script : {"at('a').style.left = '50.3px'", "at('a').style.top = '-20px'", "at('a').style.cssText = 'left: 20%; top: calc(10% + 3px)'", "at('b').style.right = '33px'", "at('b').style.bottom = '-90px'",
                               "at('i').style.right = '9px'; at('a').style.left = '8px'", "at('w').style.left = '90px'", "at('f').style.top = '3em'", "at('c').style.top = '700px'", "at('a').style.left = '3000px'; at('b').style.right = '-3000px'", "at('y').style.left = '5000px'; if (document.documentElement.scrollWidth != 5030) at('y').remove()", "at('y').style.left = '0'; if (document.documentElement.scrollWidth > 1280) at('y').remove()",
                               "for (let i = 0; i < 300; ++i) { at('a').style.left = i * 1.37 + 'px'; at('a').style.top = i * 0.73 + 'px'; at('a').offsetLeft }"}) CHECK(layouts(script) == 0);
    for (const char* script : {"at('w').style.left = '720px'", "at('a').style.right = '4px'", "at('a').style.left = 'auto'", "at('b').style.width = '50px'; at('b').style.right = '3px'", "at('g').style.left = '20%'", "at('x').style.top = '40px'",
                               "at('c').style.top = '5px'; at('i').textContent = 'new'"}) CHECK(layouts(script) > 0);
    // With a layout that is due for another reason, also if the box came to another place or its old surroundings are gone
    for (const char* script : {"at('y').before(document.createElement('p')); at('y').style.left = '11px'", "at('y').style.left = '12px'; at('y').previousSibling.remove()",
                               "document.body.append(at('b')); at('o').remove(); at('b').style.right = '5px'", "document.body.insertAdjacentHTML('beforeend', '<div id=k><div><div class=a id=z style=\\'left: 1px; top: 1px\\'>z</div></div></div>')",
                               "const z = at('z'); document.body.append(z); at('k').remove(); z.style.left = '9px'"}) CHECK(layouts(script) > 0);
    CHECK(layouts("at('z').style.left = '10px'") == 0);
    // Cut off by the end of the stack
    CHECK(layouts("let e = document.createElement('p'); for (let i = 0; i < 20000; ++i) { const d = document.createElement('div'); d.append(e); e = d; } document.body.append(e)") > 0);
    CHECK(p.b.layout_root()->truncated);
    CHECK(layouts("at('z').style.left = '20px'") == 0);
    p.after("document.body.lastChild.remove()");
    p.after("at('s').scrollTop = 50");
    CHECK(layouts("at('c').style.top = '9px'") > 0);
    p.after("at('s').style.width = '300px'");
}

// Moved after it was drawn, a box looks as on a page that had it there from the start, and so does the place that it left
void test_insets_picture() {
    const std::string html = "<style>.o { position: relative; height: 160px; overflow: hidden; background: #dde } .b { position: absolute; width: 90px; height: 50px; background: #c33; color: #fff; box-shadow: 5px 5px 8px #000; border-radius: 9px }"
                             " .i { position: absolute; right: 4px; bottom: 4px; background: #3c3 } .f { position: fixed; left: 9px; top: 300px; background: #33c; color: #fff } #s { position: relative; height: 120px; width: 300px; overflow: auto }</style>"
                             "<div class=o><p>text that is under the box</p><div class=b id=b style='left: 5px; top: 5px'>box <b>bold</b><div class=i id=i>in</div></div></div><p>more text</p><div class=f id=f>fixed</div>"
                             "<div id=s><p style='height: 400px'>text in a scroller</p><div class=b id=c style='left: 2px; top: 3px'>inside</div></div>";
    const auto picture = [](TestPage& p) {
        p.b.render_software();
        const auto& sw = p.b.software_renderer();
        return std::vector<uint8_t>(sw.pixels(), sw.pixels() + static_cast<size_t>(sw.width()) * sw.height() * 4u);
    };
    TestPage p(html);
    std::vector<uint8_t> last = picture(p);
    std::string steps;
    struct Move { const char* script; bool kept; };
    for (const Move& m : {Move{"at('b').style.left = '301.5px'; at('b').style.top = '90px'", true}, {"at('i').style.right = '40px'", true}, {"at('f').style.left = '500px'; at('f').style.top = '30px'", true},
                          {"at('c').style.left = '150.25px'; at('c').style.top = '60px'", true}, {"at('c').style.top = '380px'", true}, {"at('s').scrollTop = 290", false}, {"at('c').style.left = '40px'", false},
                          {"at('b').style.left = '-30px'; at('b').style.top = '-20px'", true}}) {
        steps += m.script + std::string(";");
        const uint64_t layouts = p.b.layout_stats().layouts;
        p.after(m.script);
        if (m.kept) CHECK(p.b.layout_stats().layouts == layouts);
        TestPage fresh(html + "<script>" + steps + "</script>");
        const std::vector<uint8_t> now = picture(p);
        CHECK(now != last && now == picture(fresh));
        last = now;
    }
}

void test_cases() {
    struct Case { const char* name; std::string html; std::vector<std::string> steps; };
    const std::string filler = "<div id=x>before</div><div><p>some <i>text</i> here</p></div>";
    const std::vector<std::string> usual = {"at('x').textContent = 'a\\nb'; at('x').style.whiteSpace = 'pre'", "at('x').style.height = '77.3px'", "at('x').style.margin = '11px 0 31px'", "at('x').remove()"};
    const std::vector<Case> cases = {
        {"margins that meet", "<style>p { margin: 20px 0 } .in { margin: 30px 0 -5px }</style>" + filler + "<div class=in><div id=t><p>one</p></div></div><div></div><p id=u>two</p>", {"at('t').firstChild.style.marginTop = '50px'", "at('u').style.marginTop = '90px'", "at('t').style.paddingTop = '1px'"}},
        {"cells", "<style>td { border: 1px solid; padding: 3px } .m { vertical-align: middle } .b { vertical-align: bottom } .l { vertical-align: baseline; font-size: 30px }</style>" + filler +
                      "<table id=t><caption>over it</caption><thead><tr><th>a<th>b<th>c<th>d</thead><tr id=u><td id=c>one<td class=m>two<td class=b>three<td class=l>four</tr>"
                      "<tr id=v><td rowspan=2 class=m>tall<td colspan=2><ul><li>item</ul><td>x</tr><tr id=w><td class=m><p>five</p><td>six<td style='position: relative'><i style='position: absolute; bottom: 2px'>out</i></tr></table>",
         {"at('c').innerHTML = 'one<br>more<br>lines'", "at('c').textContent = 'one'", "at('u').style.height = '77.7px'", "at('v').cells[2].style.height = '120px'", "at('w').cells[0].className = 'b'",
          "at('u').cells[3].style.fontSize = '50px'", "at('u').style.fontSize = '21px'", "at('t').style.borderCollapse = 'collapse'", "at('c').style.borderWidth = '9px'", "at('t').style.width = '700px'",
          "at('t').style.width = '60%'; at('c').style.width = '25%'", "at('t').style.direction = 'rtl'", "at('v').style.display = 'none'", "at('t').cellPadding = 11", "at('t').style.height = '640px'", "at('t').caption.remove()"}},
        {"items", "<style>.f { display: flex; gap: 3px } .w { flex-wrap: wrap; width: 300px } .w > div { width: 90px } .c { flex-direction: column } .f > *, .g > * { border: 1px solid } .g { display: grid; grid-template-columns: auto 1fr minmax(50px, 90px); gap: 5px }</style>" + filler +
                      "<div class=f id=f><div id=a>one</div><div style='align-self: center'>two</div><div style='align-self: baseline; font-size: 30px'>three</div><div class='f c' style='justify-content: center'><p>four</p></div><div class=f style='align-items: center'><p>five</p></div><button>six</button></div>"
                      "<div class='f w'><div id=b>one</div><div>two</div><div>three</div><div>four</div><div style='margin: auto'>five</div></div>"
                      "<div class='f c' id=c style='height: 400px'><div id=d>one</div><div style='flex: 1'><p>two</p></div><div style='flex: 2; display: flex; flex-direction: column'><div style='flex: 1'>three</div><p>four</p></div></div>"
                      "<div class=g id=g><div id=e>one</div><div><p style='height: 50%'>two</p></div><div style='grid-row: span 2; align-self: end'>three</div><div style='position: relative'><i style='position: absolute; bottom: 0'>out</i></div><div style='justify-self: center'>five</div><div class=f><p>six</p></div></div>",
         {"at('a').innerHTML = 'one<br>more<br>lines'", "at('a').style.height = '120px'", "at('a').style.height = ''", "at('a').textContent = 'one'", "at('f').style.alignItems = 'flex-end'", "at('f').style.height = '200px'", "at('f').style.height = '10px'",
          "at('b').innerHTML = 'a<br>b'", "at('b').style.width = '250px'", "at('d').innerHTML = 'a<br>b<br>c'", "at('c').style.height = '300px'", "at('c').style.height = ''", "at('d').remove()", "at('e').innerHTML = 'wide words here<br>two<br>three'", "at('g').style.height = '350px'",
          "at('g').style.gridTemplateRows = '1fr 2fr'", "at('g').style.height = ''", "at('e').style.order = 3", "at('g').style.direction = 'rtl'", "at('f').prepend(at('e'))"}},
        {"pictures by heights", "<style>.f { display: flex } canvas, svg { height: 100% } img { height: 50% }</style>" + filler + "<div id=o style='height: 200px'><div class=f style='height: 100%'><div id=i><svg viewBox='0 0 10 10'><path d='M0 0h9v9'/></svg></div><div>text</div><div><img src='data:image/svg+xml,<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" height=\"10\"/>'></div></div></div>",
         {"at('o').style.height = '100px'", "at('o').style.height = ''", "at('o').style.height = '300px'"}},
        {"tables in tables", "<style>.h { height: 50% }</style>" + filler + "<table id=t><tr><td><table id=n><tr><td id=c>in<td>side</table><td><div class=h id=h>half</div><td style='writing-mode: vertical-rl'>up</table><div style='display: table-cell' id=l>loose</div>",
         {"at('c').textContent = 'longer than it was'", "at('n').rows[0].cells[1].style.height = '90px'", "at('h').style.height = '30%'", "at('l').textContent = 'changed'", "at('n').style.width = '100%'", "at('t').rows[0].append(document.createElement('td'))"}},
        {"floats", "<style>.f { float: left; width: 90px; height: 70px } .c { clear: left }</style>" + filler + "<div><div class=f id=f></div><p>beside</p></div><p>also beside</p><div class=c><p>below</p></div><div style='overflow: hidden'><p>alone</p></div>",
         {"at('f').style.height = '10px'", "at('f').style.cssFloat = 'right'", "at('f').style.height = '300px'", "at('f').remove()"}},
        {"positioned", "<style>.a { position: absolute; right: 3px; bottom: 5px } .r { position: relative; top: 4px }</style>" + filler + "<div class=r><p>in <span class=a>out</span></p></div><div><p class=a id=a>page</p>text</div><div style='position: fixed; top: 9px'>fixed</div><p>end</p>",
         {"at('a').style.right = '50px'", "at('a').parentNode.style.position = 'relative'"}},
        {"percentages of heights", "<style>.h { height: 50% } .m { min-height: 30% }</style>" + filler + "<div id=o><div class=h><p>a</p></div><div class=m>b</div></div>", {"at('o').style.height = '200px'", "at('o').style.height = ''", "document.documentElement.style.height = '100%'; document.body.style.height = '100%'; at('o').style.height = '50%'"}},
        {"sticky", "<style>.s { position: sticky; top: 0 }</style>" + filler + "<div><p class=s>head</p><p id=t>long</p></div><div style='height: 90px; overflow: auto'><p class=s>in a box</p><p style='height: 300px'>x</p></div>", {"at('t').style.height = '900px'", "scrollTo(0, 120)", "at('t').textContent = 'y'"}},
        {"columns", "<style>.k { columns: 3; column-rule: 1px solid }</style>" + filler + "<div class=k id=k><p>one two three four five six seven eight</p><p>two</p><p>three</p></div><p>after</p>", {"at('k').firstChild.textContent = 'x '.repeat(200)", "at('k').style.columns = '2'"}},
        {"lists", filler + "<ol id=l><li>a<li id=m>b<li><p>c</p><ol><li>in</ol></ol><div><div><ul><li>far</ul></div></div>", {"at('m').before(document.createElement('li'))", "at('m').value = 9", "at('l').start = 20", "at('l').reversed = true", "at('m').remove()", "at('l').style.listStyle = 'inside square'"}},
        {"counters and quotes", "<style>p { counter-increment: n } p::before { content: counter(n) '. ' } q { quotes: '<' '>' }</style>" + filler + "<p id=t>a</p><div><p>b <q>c</q></p></div>", {"at('t').after(document.createElement('p'))", "at('t').style.counterIncrement = 'n 5'"}},
        {"container queries", "<style>#c { container-type: inline-size; width: 500px } @container (min-width: 400px) { #c p { padding: 20px } }</style>" + filler + "<div id=c><p>in</p></div>", {"at('c').style.width = '300px'", "at('c').firstChild.textContent = 'new'"}},
        {":has()", "<style>div:has(> .on) { padding: 12px } div:has(.on) + p { margin-top: 40px }</style>" + filler + "<div><b id=t>a</b></div><p>b</p><p>c</p>", {"at('t').className = 'on'", "at('t').className = ''"}},
        {"flex, grid and tables", "<style>.x { display: flex; gap: 5px } .g { display: grid; grid: auto / 1fr 2fr }</style>" + filler + "<div class=x><p id=t>a</p><p>b</p></div><div class=g><p id=u>a</p><p>b</p><p>c</p></div><table><tr><td id=v>a<td>b<tr><td>c</table><p>end</p>",
         {"at('t').textContent = 'longer '.repeat(30)", "at('u').textContent = 'longer '.repeat(30)", "at('v').textContent = 'longer '.repeat(30)", "at('v').colSpan = 2"}},
        {"transforms and scrollers", "<style>.t { transform: translate(5px, 7px) } .s { height: 40px; overflow: auto }</style>" + filler + "<div class=t><p id=t>a</p></div><div><div class=s id=s><p>x</p><p>y</p><p>z</p></div></div>", {"at('s').scrollTop = 20", "at('t').textContent = 'b'", "at('t').parentNode.style.transform = 'translate(50%, 0)'"}},
        {"lines of text", "<style>.u { text-decoration: underline } .l::first-letter { font-size: 3em }</style>" + filler + "<div id=u><div><p>a</p></div></div><div class=l id=l><p>letter</p></div><div style='-webkit-line-clamp: 2; display: -webkit-box; -webkit-box-orient: vertical; overflow: hidden'><p>a</p><p>b</p><p id=t>c</p></div>",
         {"at('u').className = 'u'", "at('u').style.textDecorationColor = 'red'", "at('u').className = ''", "at('l').className = ''", "at('t').textContent = 'd'"}},
        {"divided inline boxes", filler + "<span id=s>a<div id=t>b</div>c</span><p>d</p>", {"at('t').textContent = 'e'", "at('s').style.padding = '9px'", "at('t').style.display = 'inline'"}},
        {"display: contents", filler + "<div id=c style='display: contents'><p>a</p><p id=t>b</p></div>", {"at('t').textContent = 'c'", "at('c').style.color = 'red'", "at('c').style.display = 'block'"}},
        {"shadow trees", filler + "<div id=h><p slot=s>a</p><p>b</p></div>", {"at('h').attachShadow({mode: 'open'}).innerHTML = '<div><slot name=s></slot></div><p>c</p>'", "at('h').shadowRoot.lastChild.textContent = 'd'", "at('h').firstChild.textContent = 'e'", "at('h').lastChild.slot = 's'"}},
        {"deep shadow trees", filler + "<div id=h><div><div><p id=t>a</p><p>b</p></div></div><p slot=s id=s>c</p></div><p>end</p>", {"at('h').attachShadow({mode: 'open'}).innerHTML = '<section><div><div><slot></slot></div></div></section><section><div><div><slot name=s></slot></div></div></section><div><p>x</p></div>'",
         "at('t').firstChild.data = 'much longer '.repeat(40)", "at('t').style.padding = '9px'", "at('s').append('more')", "at('h').shadowRoot.querySelector('p').textContent = 'y'", "at('h').style.padding = '3px'", "at('s').slot = ''", "at('t').remove()"}},
        {"parts of pictures", "<svg width=0 height=0><clipPath id=c><rect id=r width=9 height=9 /></clipPath><g id=g><path id=p d='M0 0h9v9z'/></g></svg>" + filler + "<div><div style='clip-path: url(#c)'><p>a</p></div><p><svg width=20 height=20><use href='#g'/></svg></p></div>",
         {"at('r').setAttribute('width', 30)", "at('p').setAttribute('d', 'M0 0h5v5z')", "at('p').style.fill = 'red'", "at('g').append(at('p').cloneNode())", "at('p').remove()"}},
        {"forms", filler + "<form><p><input id=i value=a> <select id=s><option>a<option id=o>b</select></p><p><textarea id=t rows=2></textarea></p><details id=d><summary>s</summary><p>in</p></details></form>",
         {"at('i').value = 'longer'", "at('i').focus()", "at('o').textContent = 'much longer than that'", "at('s').selectedIndex = 1", "at('t').rows = 5", "at('d').open = true"}},
        {"pictures", filler + "<p><img id=i alt=a width=30 height=20></p><div><svg id=s width=40 height=30><text id=t x=1 y=9>a</text></svg></div>", {"at('i').height = 60", "at('i').alt = 'other'", "at('s').setAttribute('width', 90)", "at('t').textContent = 'b'"}},
        {"frames", filler + "<div><iframe id=f srcdoc='<p id=x>in<p>two'></iframe></div><p>end</p>", {"at('f').contentDocument.getElementById('x').textContent = 'longer '.repeat(40)", "at('f').style.width = '500px'"}},
        {"sizes of the root", "<style>body { font: 10px sans-serif } .r { width: 5rem; margin: 1rem 2vw }</style>" + filler + "<div><div class=r><p>one two three four</p></div></div>", {"document.documentElement.style.fontSize = '30px'", "document.documentElement.style.fontSize = ''"}},
        {"zoom", "<style>.z { zoom: 2 }</style>" + filler + "<div id=z><div><p>one <input type=checkbox> two</p></div></div><p>b</p>", {"at('z').className = 'z'", "at('z').firstChild.firstChild.append('more')", "at('z').className = ''", "document.body.style.zoom = 1.5"}},
        {"areas and parts", "<style>.g { display: grid; position: relative; grid: 20px 30px / 40px 50px } .a { position: absolute; grid-area: 2 / 2 } .t::before { display: table-row; content: 'x' }</style>" + filler + "<div><div class=g id=g><p>a</p><p class=a>b</p></div></div><table class=t id=t><tr style='position: relative'><td>c<i style='position: absolute; right: 0'>d</i></table>",
         {"at('g').style.gridTemplateColumns = '90px 10px'", "at('t').rows[0].append(document.createElement('td'))", "at('t').className = ''"}},
        {"text of the parser", filler + "<p id=p>one<script>document.body.offsetHeight; document.currentScript.remove()</script> two three</p><div>a<script>document.body.offsetHeight; document.write('b<p>c'); document.body.offsetHeight</script>d</div>", {"at('p').firstChild.data += ' four'", "at('p').normalize()"}},
        {"directions", "<div dir=rtl id=r>" + filler + "<p>a</p><p style='width: 90px'>b</p></div><div style='writing-mode: vertical-rl'><p id=t>c</p></div>", {"at('r').dir = 'ltr'", "at('t').textContent = 'dd'", "at('r').style.justifyItems = 'center'"}},
    };
    for (const Case& c : cases) {
        TestPage p(c.html);
        const uint64_t before = 0;
        CHECK(p.b.layout_stats().differences == before);
        for (const std::string& step : c.steps) p.after(step);
        for (const std::string& step : usual) p.after(step);
        if (p.b.layout_stats().differences != before) std::fprintf(stderr, "  in the case: %s\n", c.name);
    }
}

// Changes anywhere in a page with a bit of everything, always the same ones
void test_any_changes(const std::string& more, int kinds) {
    std::string html = "<style>" + more + ".c0 { float: left; width: 30% } .c1 { position: relative } .c2 { position: absolute; top: 3px } .c3 { display: flex } .c4 { margin: 25px 10px } .c5 { overflow: hidden } .c6 { clear: both }"
                       ".c7 { display: inline-block } .c8 { text-decoration: underline } .c9 { display: list-item } .c10 { height: 40px } .c11 { columns: 2 } .c12 { display: grid } .c13 { display: none } .c14 { padding: 5% }"
                       ".c15 { display: contents } .c16 { position: sticky; top: 0 } .c17 { overflow: auto; height: 50px } .c18 { transform: translateY(9px) } .c19 { min-height: 50% } .c20::before { content: counter(list-item) ' ' }</style><div id=all>";
    for (int i = 0; i < 60; ++i) html += std::string(i % 7 == 3 ? "<ul>" : "<div>") + "<p class=c" + std::to_string(i % kinds) + ">text " + std::to_string(i) + " <b>bold</b> and <span>more<i>x</i></span></p><li>item<div><p>deep</p></div>" + (i % 7 == 3 ? "</ul>" : "</div>") + (i % 11 == 5 ? "<table><tr><td>a<td><p>b</p></table>" : "");
    TestPage p(html + "</div>");
    p.after("var kinds = " + std::to_string(kinds) + ";" + R"JS(
        var seed = 7, next = n => (seed = (seed * 1103515245 + 12345) % 2147483648) % n;
        var any = () => { const l = at('all').getElementsByTagName('*'); return l[next(l.length)]; };
        var change = () => {
            const e = any(), o = any(), how = next(9);
            if (how == 0) e.className = 'c' + next(kinds);
            else if (how == 1) e.textContent = 'word '.repeat(next(30));
            else if (how == 2) e.remove();
            else if (how == 3) { if (!e.contains(o)) o.append(e); }
            else if (how == 4) { if (!e.contains(o)) o.before(e); }
            else if (how == 5) e.style.width = next(300) + 'px';
            else if (how == 6) e.style.color = next(2) ? 'red' : '';
            else if (how == 7) e.append(Object.assign(document.createElement('div'), {className: 'c' + next(kinds), innerHTML: '<p>new</p>text'}));
            else e.style.cssText = '';
            return how;
        };
    )JS");
    for (int i = 0; i < 400; ++i) p.after(i % 3 ? "change()" : "change(); change(); document.body.offsetHeight; change()");
}

// A frame of an animation that moves something lays out the way to it, not the page
void test_animated_layouts() {
    TestPage p("<style>@keyframes grow { to { width: 300px; height: 90px } } @keyframes big { to { font-size: 40px; color: red } } @keyframes pad { to { padding: 20px; transform: translate(9px) } } @keyframes gap { to { margin-left: 40px } }"
               ".grow { width: 100px; height: 20px; animation: grow 1s linear } .big, .line { animation: big 1s linear } .line { text-decoration: underline } .pad { animation: pad 1s linear } .gap b { animation: gap 1s linear }"
               ".part::before { content: 'x'; display: inline-block; width: 50px; height: 20px; animation: grow 1s linear } .t { height: 20px; transition: height 1s linear }</style>" + rows(50) + "<div id=x>some <b>text <i>in it</i></b></div><p id=end>end</p>");
    for (const std::string kind : {"grow", "big", "pad", "gap", "part", "t", "line"}) {
        p.after("at('x').className = '" + kind + "'; at('x').offsetHeight; at('x').style.height = '" + (kind == "t" ? "200px" : "") + "'");
        uint64_t most = 0, all = 0;
        for (int i = 0; i < 6; ++i) {
            const auto was = p.b.layout_stats();
            p.b.tick_frame(false, 0.05f);
            p.b.update();
            const uint64_t made = p.b.layout_stats().elements - was.elements;
            most = std::max(most, made);
            all += made;
            CHECK(p.b.layout_stats().differences == was.differences);
        }
        const bool few = all > 0 && (most < 30 || kind == "line");
        if (!few) std::fprintf(stderr, "  %s: %u at most, %u in all\n", kind.c_str(), static_cast<unsigned>(most), static_cast<unsigned>(all));
        CHECK(few);
        p.after("at('x').className = ''; at('x').style.height = ''");
    }
}

// Query containers and contents that wait for the window do not make the rest of the page change
void test_kept_containers() {
    std::string html = "<style>.q { container-type: inline-size } @container (min-width: 200px) { .row { padding: 7px } } .far { content-visibility: auto; contain-intrinsic-height: 2000px }</style>";
    for (const char* kind : {"q", "far"}) {
        std::string body = html;
        for (int i = 0; i < 6; ++i) body += "<div class=" + std::string(kind) + " id=o" + std::to_string(i) + "><p id=i" + std::to_string(i) + ">text</p>" + (i ? "" : rows(50)) + "</div>";
        TestPage p(body + "<p id=x>end</p>");
        CHECK(p.after("at('x').textContent = 'changed'") < 20);
        CHECK(p.after("at('i0').textContent = 'changed'") < 20);
        CHECK(p.after("at('i5').textContent = 'changed'") < 20);
        CHECK(p.after("at('i5').getBoundingClientRect().height") < 20);
        CHECK(p.after("at('o1').style.width = '100px'") < 40);
        CHECK(p.after("scrollTo(0, 7000)") < 40);
        CHECK(p.after("at('o0').style.width = '100px'") > 100);
    }
}

// The user types into a text deep inside the element that is edited
void test_typing() {
    TestPage p("<div>" + rows(10) + "</div><div id=e contenteditable style='height: 40px'><p>one</p><p>two</p></div>");
    const Rect at = p.b.layout_root()->find_box(p.b.document()->get_element_by_id("e"))->border_box;
    p.b.click_at(static_cast<int>(at.x + 2.0f), static_cast<int>(at.y + p.b.chrome_height() + 20.0f));
    InputEvent ev{};
    ev.type = EventType::TextInput;
    ev.text = "new ";
    p.b.handle_event(ev);
    p.b.update();
    CHECK(p.b.layout_stats().differences == 0);
    CHECK(p.after("if (!at('e').textContent.includes('new')) throw at('e').textContent") == 0);
}

// Another size or scale of the view lays out everything
void test_other_view() {
    TestPage p(rows(20));
    const uint64_t all = p.b.layout_root()->laid_out;
    const auto cost = [&](auto change) {
        const uint64_t was = p.b.layout_stats().elements;
        change();
        p.b.update();
        return p.b.layout_stats().elements - was;
    };
    CHECK(cost([&] { p.b.resize(500, 600); }) >= all);
    cost([&] { p.b.set_zoom(1.5f); }); // it only scales the picture
    CHECK(p.b.layout_stats().differences == 0);
    CHECK(p.after("at('r3').textContent = 'x'") < all / 2);
}

} // namespace

// Far down a page a float has coarse steps, and the roundings of many moves must not add up
void test_many_moves() {
    std::string html = "<style>.r { padding: 3.3px 0; font: 13.7px/1.37 sans-serif }</style><div id=m></div>";
    for (int i = 0; i < 1500; ++i) html += "<div class=r><p>row " + std::to_string(i) + " <b>b</b></p></div>";
    TestPage p(html);
    std::string res, err;
    Browser::compares_layouts() = false;
    CHECK(p.b.js_engine().eval("for (let i = 0; i < 1000; ++i) { at('m').style.height = (20 + i * 0.37) + 'px'; document.body.offsetHeight }", &res, &err));
    Browser::compares_layouts() = true;
    CHECK(p.after("at('m').style.height = '33.3px'") < 12);
}

// After 2^32 a round must not be taken for an old one, whose marks are still in the tree
void test_many_rounds() {
    TestPage p("<div><div><p id=a>one</p></div></div><p id=b>two</p>");
    uint64_t& round = const_cast<Document*>(p.b.document())->layout_round;
    const uint64_t old = round;
    p.after("at('a').style.height = '50px'");
    p.after("at('b').style.height = '60px'");
    round = old + (uint64_t{1} << 32);
    p.after("at('a').style.height = '90px'");
}

void run_relayout_tests() {
    Browser::compares_layouts() = true;
    test_kept_blocks();
    test_kept_cells();
    test_second_pass();
    test_kept_items();
    test_repeated_items();
    test_open_height();
    test_insets();
    test_insets_picture();
    test_cases();
    test_any_changes("", 21);
    test_any_changes(".c21 { container-type: inline-size } .c22 { container: box / size; height: 90px; display: flex } .c23 { width: 50cqw; height: 9cqh } @container (min-width: 300px) { p { padding: 7px } .c3 { gap: 20px } } @container box (height > 50px) { i { font-size: 30px } }", 24);
    test_any_changes(".c21 { content-visibility: auto; contain-intrinsic-size: 70px } .c22 { content-visibility: auto; display: flex } .c23 { content-visibility: hidden }", 24);
    test_kept_containers();
    test_animated_layouts();
    test_many_moves();
    test_many_rounds();
    test_typing();
    test_other_view();
}
