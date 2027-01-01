// Regression tests for the tree construction of HTML and what scripts and forms make of it
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/parser.h"
#include "js/js_engine.h"

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_html_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

std::string dump(const Node& n) {
    std::string out;
    for (const auto& ch : n.children) {
        if (ch->is_text()) out += ch->text;
        else if (ch->type == NodeType::Comment) out += "{" + ch->text + "}";
        else if (ch->is_element()) out += "<" + ch->tag + ">" + dump(ch->template_content ? *ch->template_content : *ch) + "</>";
    }
    return out;
}

bool same(const std::string& got, const char* want) {
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
    return got == want;
}

bool page(const char* html, const char* want, bool scripting = false) { return same(dump(*parse_html(html, scripting)->root), want); }
bool body(const char* html, const char* want) { return same(dump(*parse_html(html)->body()), want); }

bool inside(const char* tag, const char* html, const char* want, bool scripting = false) {
    Document doc;
    auto context = doc.create_element(tag);
    parse_html_fragment(doc, context.get(), html, nullptr, scripting);
    return same(dump(*context), want);
}

void test_trees() {
    CHECK(page("", "<html><head></><body></></>"));
    CHECK(page("<title>a</title>x</body>y<!--c--></html><!--d-->", "<html><head><title>a</></><body>xy{c}</></>{d}"));
    CHECK(page("<frameset><frame></frameset>x", "<html><head></><frameset><frame></></></>"));
    // An open inline element does not keep a <p> open, and is open again after it
    CHECK(body("<p>x <b>bold<div>after p <i>i</b> none</div>", "<p>x <b>bold</></><div><b>after p <i>i</></><i> none</></>"));
    CHECK(body("<b>1<p>2</b>3</p>", "<b>1</><p><b>2</>3</>"));
    CHECK(body("<a href=x>1<a href=y>2</a>", "<a>1</><a>2</>"));
    CHECK(body("<b><b><b><b><b>x</b></b></b></b></b><p>y", "<b><b><b><b><b>x</></></></></><p>y</>"));
    CHECK(body("<ul><li>1<ul><li>2</ul><li>3</ul>", "<ul><li>1<ul><li>2</></></><li>3</></>"));
    CHECK(body("<dl><dt>a<dd>b<dt>c</dl>d", "<dl><dt>a</><dd>b</><dt>c</></>d"));
    CHECK(body("<div/>a<br/>b<span/>c", "<div>a<br></>b<span>c</></>"));
    CHECK(body("x</p>y</br>z", "x<p></>y<br></>z"));
    CHECK(body("<button>a<button>b", "<button>a</><button>b</>"));
    CHECK(body("<pre>\n\na</pre><textarea>\nb</textarea>", "<pre>\na</><textarea>b</>"));
    CHECK(body("<select><option>1<option>2<optgroup><option>3</select>4", "<select><option>1</><option>2</><optgroup><option>3</></></>4"));
    // The cases of html5lib for <selectedcontent>, and a tag that stays open inside of it
    const auto shown = [](const char* html, const std::string& want) { return body(html, ("<select><button><selectedcontent>" + want).c_str()); };
    CHECK(shown("<select><button><selectedcontent></button><option>X", "X</></><option>X</></>"));
    CHECK(shown("<select><button><selectedcontent></button><option>x<i>i<b>ib</i>b", "x<i>i<b>ib</></><b>b</></></><option>x<i>i<b>ib</></><b>b</></></>"));
    CHECK(shown("<select><button><selectedcontent></button><option>X<option>Y", "X</></><option>X</><option>Y</></>"));
    CHECK(shown("<select><button><selectedcontent></button><option>X<option selected>Y", "Y</></><option>X</><option>Y</></>"));
    CHECK(body("<select><option>X</option><button><selectedcontent>", "<select><option>X</><button><selectedcontent>X</></></>"));
    CHECK(shown("<select><button><selectedcontent><i>a</button><option>X</select>b", "X</></><i><option>X</></></><i>b</>"));
    CHECK(body("<plaintext>a</plaintext><b>", "<plaintext>a</plaintext><b></>"));
    CHECK(body("<image src=a>", "<img></>"));
}

// What a document shows at each of its scripts; `write` may add text there
template <class F>
std::string at_scripts(const char* html, F write) {
    Document doc;
    DocumentParser parser(doc, html, true);
    std::string out;
    const auto run = [&](const auto& self) -> void { // the scripts that were noted, each may write more of them
        for (const auto& s : std::exchange(doc.inserted_scripts, {})) {
            const DocumentParser::ScriptRun running(parser);
            out += dump(*doc.root) + "|";
            write(parser, s.node ? s.node->text_content() : std::string());
            while (parser.next_written()) self(self);
        }
    };
    while (parser.next()) run(run);
    return out + dump(*doc.root);
}

void test_stops_at_scripts() {
    const auto nothing = [](DocumentParser&, const std::string&) {};
    CHECK(same(at_scripts("<p>a<script>1</script>b<script src=x></script><div>c", nothing),
               "<html><head></><body><p>a<script>1</></></></>|<html><head></><body><p>a<script>1</>b<script></></></></>|<html><head></><body><p>a<script>1</>b<script></></><div>c</></></>"));
    CHECK(same(at_scripts("<script type=text/x>1</script>a<script>2</script>", nothing),
               "<html><head><script>1</></><body>a<script>2</></></>|<html><head><script>1</></><body>a<script>2</></></>"));
    // Written text belongs directly behind its script, also an element that it only begins
    CHECK(same(at_scripts("<p>a<script>1</script>b</p>c", [](DocumentParser& p, const std::string&) { p.write("<i>x"); p.write("y</i><b>"); }),
               "<html><head></><body><p>a<script>1</></></></>|<html><head></><body><p>a<script>1</><i>xy</><b>b</></><b>c</></></>"));
    // A script that is written runs at once, and what it writes comes before the rest of the outer text
    CHECK(same(at_scripts("<body><script>1</script>z", [](DocumentParser& p, const std::string& code) {
                   if (code == "1") p.write("<script>2</script>c"), p.write("d");
                   if (code == "2") p.write("b");
               }),
               "<html><head></><body><script>1</></></>|<html><head></><body><script>1</><script>2</></></>|<html><head></><body><script>1</><script>2</>bcdz</></>"));
    // Nothing is taken when no script runs
    Document doc;
    DocumentParser idle(doc, "a", true);
    idle.write("b");
    CHECK(!idle.takes_text() && !idle.next_written() && !idle.next() && !idle.next() && same(dump(*doc.root), "<html><head></><body>a</></>"));
}

// The tree does not depend on how the text is cut into pieces
void test_written_by_characters() {
    for (const std::string text : {"<!--a--b-->x<!-->y<!doctype html><p class='a>b' id=\"c\">d</p  >e", "a&amp;b &notit; &#x41;&#66 c\r\nd\re", "<table><tr><td>1<div>2</table>3<b>4<p>5</b>6",
                                   "<title>a<b></title ><style>p{}</style><textarea>\n<i></textarea>x", "<svg><title>a<b>c</b></title><![CDATA[x]]y]]></svg><noscript><p></noscript>z",
                                   "<script>if (a<b) '<!--<script></script>-->'</script>t", "a<b", "x</", "<div a", "&am", "<1><?pi?></>q</ r>s"}) {
        const std::string whole = "<body><script>0</script>" + text;
        std::string last;
        for (const bool rest : {false, true}) {
            Document doc;
            DocumentParser parser(doc, rest ? "<body><script>0</script>" + text.substr(text.size() / 2) : "<body><script>0</script>", true);
            CHECK(parser.next());
            {
                const DocumentParser::ScriptRun running(parser);
                for (const char c : rest ? text.substr(0, text.size() / 2) : text) {
                    parser.write(std::string_view(&c, 1));
                    while (parser.next_written()) {}
                }
            }
            while (parser.next()) {}
            CHECK(same(dump(*doc.root), dump(*parse_html(whole, true)->root).c_str()));
        }
    }
}

// Scripts may remove what is still open; it is parsed on into it, outside of the document
void test_open_elements_removed() {
    Document doc;
    DocumentParser parser(doc, "<body><div id=a><form><p><b><script>1</script>lost<input></p>lost</div>kept<i>x</i>", true);
    CHECK(parser.next());
    Node* body = doc.body();
    body->remove_child(body->children.front().get());
    while (parser.next()) {}
    CHECK(same(dump(*doc.root), "<html><head></><body><b>kept<i>x</></></></>"));
    Document bare;
    DocumentParser all(bare, "<p>a<script>1</script>b", true);
    CHECK(all.next());
    bare.root->clear_children();
    while (all.next()) {}
    CHECK(bare.root->children.empty());
}

void test_tables() {
    CHECK(body("<table><tr><td>1<td>2</table>3", "<table><tbody><tr><td>1</><td>2</></></></>3"));
    CHECK(body("<table>a<tr>b<td>c</td>d</table>", "abd<table><tbody><tr><td>c</></></></>"));
    CHECK(body("<table><div>x</div><tr><td>y</table>", "<div>x</><table><tbody><tr><td>y</></></></>"));
    CHECK(body("<table><col><tr></table>", "<table><colgroup><col></></><tbody><tr></></></>"));
    CHECK(body("<table> <tr> <td></table>", "<table> <tbody><tr> <td></></></></>"));
    // Only quirks mode keeps a paragraph open around a table
    CHECK(body("<!doctype html><p>a<table></table>b", "<p>a</><table></>b"));
    CHECK(body("<p>a<table></table>b", "<p>a<table></>b</>"));
}

void test_foreign_content() {
    CHECK(body("<svg><g/><path/><title>t</title><foreignObject><p>h<div>i</foreignObject></svg>x",
               "<svg><g></><path></><title>t</><foreignobject><p>h</><div>ix</></></>")); // </svg> does not get past the div
    CHECK(body("<svg><circle><div>x", "<svg><circle></></><div>x</>"));
    CHECK(body("<svg><style><a>b</a><![CDATA[<c>]]></style></svg>", "<svg><style><a>b</><c></></>"));
    CHECK(body("<math><mi><b>x</b></mi><mo/>y</math>", "<math><mi><b>x</></><mo></>y</>"));
    const auto doc = parse_html("<svg><desc><p></p></desc></svg><math><mi></mi></math>");
    CHECK(doc->get_elements_by_tag("desc")[0]->ns == Node::Ns::Svg && doc->get_elements_by_tag("p")[0]->ns == Node::Ns::Html &&
          doc->get_elements_by_tag("mi")[0]->ns == Node::Ns::MathMl);
}

void test_noscript() {
    const char* html = "<head><noscript><img src=a></noscript><meta><body><noscript><p>b</noscript>c";
    CHECK(page(html, "<html><head><noscript><img src=a></><meta></></><body><noscript><p>b</>c</></>", true));
    CHECK(body("x<noscript><p>b</p></noscript>c", "x<noscript><p>b</></>c"));
    CHECK(inside("div", "<noscript><i>a</i></noscript>", "<noscript><i>a</i></>", true));
}

void test_fragments() {
    CHECK(inside("tbody", "<tr><td>1", "<tr><td>1</></>"));
    CHECK(inside("tr", "<td>1</td>x", "<td>1</>x"));
    CHECK(inside("div", "<tr><td>1", "1"));
    CHECK(inside("table", "<tr><td>1", "<tbody><tr><td>1</></></>"));
    CHECK(inside("html", "<p>1", "<head></><body><p>1</></>"));
    CHECK(inside("title", "a<b>&amp;", "a<b>&"));
    CHECK(inside("select", "<option>1<option>2", "<option>1</><option>2</>"));
}

void test_deep_trees() {
    std::string html;
    for (int i = 0; i < 100000; ++i) html += i % 2 ? "<div>" : "<b>";
    const auto doc = parse_html(html + "end");
    size_t depth = 0, deepest = 0;
    for (const Node* n = doc->body(); n && !n->children.empty(); n = n->children.back().get()) deepest = ++depth;
    CHECK(deepest > 400 && deepest < 600);
    CHECK(doc->body()->text_content() == "end");
}

void test_xml() {
    Document doc;
    parse_xml(doc, doc.root.get(), "<?xml version='1.0'?>\n<!DOCTYPE rss [<!ENTITY a \"]>\">]>\n"
              "<rss><link>http://a/?b&amp;c</link><title><![CDATA[1 < 2]]></title><item/><p><div>x</div></p></rss>");
    CHECK(same(dump(*doc.root), "<rss><link>http://a/?b&c</><title>1 < 2</><item></><p><div>x</></></>"));
}

// Entities of the DTD in the file; the first declaration of a name counts
void test_xml_entities() {
    std::string x;
    const auto parsed = [&](std::string_view xml) {
        Document doc;
        parse_xml(doc, doc.root.get(), xml);
        if (const auto a = doc.get_elements_by_tag("a"); !a.empty()) x = a[0]->attr("x");
        return dump(*doc.root);
    };
    CHECK(same(parsed("<!DOCTYPE a PUBLIC \"p\" 's' [ <!-- don't ]> --> <!ELEMENT a ANY><!ENTITY % p 'x'><!ENTITY f SYSTEM \"file\">\n"
                      "<!ENTITY t \"T&#38;u;\"><!ENTITY u 'U\"'><!ENTITY u 'V'><!ENTITY e '<i>&t;</i>'>]>"
                      "<a x='&t;&amp;'>&t;&none;&e;<![CDATA[&t;]]></a>"),
               "<a>TU\"&none;<i>TU\"</>&t;</>") && x == "TU\"&");
    CHECK(parsed("<!DOCTYPE a [<!ENTITY t '&t;'>]><a>&t;</a>").empty());
    std::string bomb = "<!DOCTYPE a [<!ENTITY x0 '0123456789'>", deep = bomb;
    for (int i = 1; i < 12; ++i) {
        bomb += "<!ENTITY x" + std::to_string(i) + " '";
        for (int k = 0; k < 10; ++k) bomb += "&x" + std::to_string(i - 1) + ";";
        bomb += "'>";
    }
    CHECK(parsed(bomb + "]><a>&x11;</a>").empty() && !parsed(bomb + "]><a>&x3;</a>").empty());
    for (int i = 1; i < 100000; ++i) deep += "<!ENTITY x" + std::to_string(i) + " '&x" + std::to_string(i - 1) + ";'>";
    CHECK(parsed(deep + "]><a>&x99999;</a>").empty() && parsed(deep + "]><a>&x9;</a>").find("0123456789") != std::string::npos);
}

struct Scripted {
    std::unique_ptr<Document> doc;
    JsEngine js;
    explicit Scripted(const char* html) : doc(parse_html(html, true)) {
        js.set_virtual_time(true);
        js.attach(doc.get(), "https://example.com/", 1280, 900);
    }
    bool expect(const char* code, const char* want) {
        std::string res, err;
        return same(js.eval(code, &res, &err) ? res : "error: " + err, want);
    }
};

void test_script_functions() {
    if (!JsEngine().available()) return;
    Scripted p("<noscript><img src=a></noscript><table><tbody id=t><tr id=r><td>1</table><div id=h></div><p id=x>t");
    CHECK(p.expect("var n = document.querySelector('noscript'); [n.textContent, n.innerHTML, n.childElementCount].join()", "<img src=a>,<img src=a>,0"));
    CHECK(p.expect("t.insertAdjacentHTML('beforeend', '<tr><td>2'); r.insertAdjacentHTML('beforebegin', '<tr><td>0'); r.insertAdjacentHTML('beforeend', '<td>b');"
                   "[...document.querySelectorAll('tr')].map((e) => e.children.length + e.textContent).join()", "10,21b,12"));
    CHECK(p.expect("t.innerHTML = '<tr><th>a<th>b'; t.innerHTML", "<tr><th>a</th><th>b</th></tr>"));
    CHECK(p.expect("var c = document.createElement('template'); c.innerHTML = '<td>1</td><td>2'; c.innerHTML", "<td>1</td><td>2</td>"));
    CHECK(p.expect("h.attachShadow({ mode: 'open' }).innerHTML = '<p>a<p>b'; h.shadowRoot.innerHTML", "<p>a</p><p>b</p>"));
    CHECK(p.expect("var g = document.createRange(); g.selectNodeContents(t); g.createContextualFragment('<tr><td>z').firstChild.localName", "tr"));
    CHECK(p.expect("var d = new DOMParser().parseFromString('<rss><item><link>u</link></item></rss>', 'text/xml'); d.querySelector('link').textContent", "u"));
}

void test_form_owner() {
    if (!JsEngine().available()) return;
    // The table ends the form at once, its fields belong to it all the same
    Scripted p("<table><form id=f><tr><td><input name=a value=1></tr><tr><td><select name=s><option>2</select></form></table>"
               "<input name=b form=f value=3><input name=c value=4><form id=g><input name=d form=f value=5><input name=e></form>");
    CHECK(p.expect("[...f.elements].map((e) => e.name).join() + '|' + [...g.elements].map((e) => e.name).join()", "a,s,b,d|e"));
    CHECK(p.expect("[...document.querySelectorAll('input')].map((e) => e.form ? e.form.id : '-').join()", "f,f,-,f,g"));
    CHECK(p.expect("new URLSearchParams(new FormData(f)).toString()", "a=1&s=2&b=3&d=5"));
    Node* input = p.doc->get_elements_by_tag("input")[0];
    CHECK(form_owner(input) && form_owner(input)->id_attr() == "f");
    CHECK(p.expect("f.remove(); String(document.querySelector('input').form)", "null"));
}

// The wanted values are those of Chromium
void test_table_interfaces() {
    if (!JsEngine().available()) return;
    Scripted p("<div id=d><table><tfoot><tr id=f><td>f</tfoot><tbody><tr id=a><td>a<table><tr id=n></table><th>b<tr id=b></tbody><thead><tr id=h></thead></table></div>");
    CHECK(p.expect("var tb = d.firstChild, R = tb.rows, ids = () => [...R].map((e) => e.id || '-').join(''), $ = (i) => d.querySelector('#' + i), make = (t, id) => Object.assign(document.createElement(t), { id });"
                   "var err = (f) => { try { f(); return 'no'; } catch (e) { return e.name; } }; ids()", "habf"));
    CHECK(p.expect("[R === tb.rows, R instanceof HTMLCollection, R.length, R.a === $('a')].join()", "true,true,4,true"));
    CHECK(p.expect("[$('f').rowIndex, $('f').sectionRowIndex, $('a').rowIndex, $('n').rowIndex, $('h').rowIndex, $('a').cells.length, $('a').cells[1].cellIndex, make('tr').rowIndex, make('td').cellIndex].join()", "3,0,1,0,0,2,1,-1,-1"));
    CHECK(p.expect("$('b').remove(); var x = ids(); tb.tBodies[0].prepend(make('tr', 'p')); tb.append(make('tr', 'z')); x + ' ' + ids()", "haf hpazf"));
    CHECK(p.expect("var h = tb.tHead; h.remove(); x = ids(); var k = document.createDocumentFragment(); k.append(h, make('tbody', 'k')); k.lastChild.innerHTML = '<tr id=q><tr id=r>'; tb.append(k); x + ' ' + ids()", "pazf hpazqrf"));
    CHECK(p.expect("tb.insertRow(0).id = '0'; tb.insertRow().id = 'l'; tb.insertRow(3).id = '3'; tb.deleteRow(-1); ids() + ' ' + tb.rows[0].parentNode.localName + ' ' + tb.tBodies.length", "0hp3azqrf thead 2"));
    CHECK(p.expect("[() => tb.insertRow(99), () => tb.insertRow(-2), () => tb.deleteRow(99), () => tb.deleteRow(), () => make('table').deleteRow(-1), () => { tb.tHead = make('tbody'); }, () => { tb.caption = make('p'); }].map(err).join()",
                   "IndexSizeError,IndexSizeError,IndexSizeError,TypeError,no,HierarchyRequestError,TypeError"));
    CHECK(p.expect("var t = document.createElement('table'); t.insertRow().insertCell().textContent = 'x'; t.rows[0].insertCell(0); t.createTFoot(); t.createCaption(); t.createTHead(); t.createTBody(); t.rows[0].deleteCell(0); t.outerHTML",
                   "<table><caption></caption><thead></thead><tbody><tr><td>x</td></tr></tbody><tbody></tbody><tfoot></tfoot></table>"));
    CHECK(p.expect("t.innerHTML = '<caption></caption><colgroup></colgroup><tbody></tbody>'; t.createTHead(); t.deleteCaption(); t.tFoot = document.createElement('tfoot'); t.tHead = null; t.innerHTML", "<colgroup></colgroup><tbody></tbody><tfoot></tfoot>"));
    CHECK(p.expect("var c = document.createElement('td'), o = [c.colSpan, c.rowSpan]; c.setAttribute('colspan', '0'); c.setAttribute('rowspan', '0'); o.push(c.colSpan, c.rowSpan); c.setAttribute('colspan', '5000'); c.setAttribute('rowspan', 'x');"
                   "o.push(c.colSpan, c.rowSpan); c.colSpan = 3; c.scope = 'COL'; o.push(c.getAttribute('colspan'), c.scope, 'insertRow' in document.body, 'rows' in document.body); o.join()", "1,1,1,0,1000,1,3,col,false,false"));
}

} // namespace

void run_html_tests() {
    test_trees();
    test_stops_at_scripts();
    test_written_by_characters();
    test_open_elements_removed();
    test_tables();
    test_foreign_content();
    test_noscript();
    test_fragments();
    test_deep_trees();
    test_xml();
    test_xml_entities();
    test_script_functions();
    test_form_owner();
    test_table_interfaces();
}
