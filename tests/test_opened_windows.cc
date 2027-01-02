// window.open(), links to new windows, and what windows may do with each other
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"
#include "html/dom.h"
#include "js/js_engine.h"
#include "test_dir.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_opened_window_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Windows {
    Browser b{400, 300, true};

    void turn(int n = 4) { for (int i = 0; i < n; ++i) b.tick_frame(true, 0.016f); }
    // The user acts in the page in front, then its script runs
    std::string acts(const std::string& code) {
        b.js_engine().note_user_activation(*b.document());
        return eval(b.page(), code);
    }
    static std::string eval(Page& page, const std::string& code) {
        std::string got, err;
        page.js_engine().eval(code, &got, &err);
        return err.empty() ? got : got + "! " + err;
    }
    Page& tab(size_t i) { return *b.tabs()[i].page; }
    bool says(size_t at, const std::string& code, const std::string& want) {
        const std::string got = at < b.tab_count() ? eval(tab(at), code) : "no tab";
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
    bool until(size_t at, const std::string& code, const std::string& want) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while ((at >= b.tab_count() || eval(tab(at), code) != want) && std::chrono::steady_clock::now() < end) {
            turn(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return says(at, code, want);
    }
};

const File kMain{"text/html", "<title>Main</title><p>main</p><script>var log = [], w; onmessage = (e) => log.push([e.data, e.origin === location.origin, e.source === w].join());"
                              "const threw = (f) => { try { f(); return 'none'; } catch (e) { return e.name; } };</script>"};
const File kChild{"text/html", "<title>Child</title><p id=p>text</p><iframe name=inner srcdoc='<script>var deep = 1</script>'></iframe><script>"
                               "var n = 5, seen = [], Twice = class { constructor(v) { this.v = v; } get twice() { return this.v * 2; } };"
                               "var obj = { a: [1, 2, 3], f(x) { return x * n; }, key: Symbol.iterator, date: new Date(86400000), self: window };"
                               "var fails = () => { throw new TypeError('no'); }, calls = (f, v) => f(v), later = () => Promise.resolve(8);"
                               "onmessage = (e) => e.source.postMessage(e.data.a[0] + 1, e.origin);"
                               "var fixed = Object.freeze({ one: 1 });</script>"};

// Both are one heap by the standard; the answers are those of two frames of one origin
void test_same_origin() {
    FileServer server({{"/main", kMain}, {"/child", kChild}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    CHECK(p.acts("w = open('/child', 'child'); w.onload = function(e) { log.push('load ' + (this === w) + e.type); }; w.extra = { v: 7 }; w.addEventListener('load', () => log.push('listener'), { once: true });"
                 "[typeof w, w.closed, w.location.href, w.name, w.opener === window, w.document.readyState, w.document.body.childNodes.length, w === w.self, w.top === w, w.length].join()") ==
          "object,false,about:blank,child,true,complete,0,true,true,0");
    CHECK(p.b.tab_count() == 2);
    CHECK(p.until(0, "log.join()", "load trueload,listener") && p.b.active_tab_index() == 1);
    CHECK(p.says(0, "[w.location.pathname, w.document.title, w.n, w.extra.v, w.extra === w.extra, w.history.length, w.length, w.inner.deep, w[0] === w.inner, w.closed].join()", "/child,Child,5,7,true,1,1,1,true,false"));
    CHECK(p.says(1, "[opener.document.title, opener.w === window, opener.obj === undefined, name, document.referrer.endsWith('/main'), extra.v, parent === window].join()", "Main,true,true,child,true,7,true"));
    CHECK(p.says(0, "[w.obj === w.obj, Array.isArray(w.obj.a), [...w.obj.a].join('+'), JSON.stringify(w.obj.a), Object.keys(w.obj).join('+'), w.obj.f(4), w.obj.key === Symbol.iterator, +w.obj.date, w.obj.self === w].join()",
                 "true,true,1+2+3,[1,2,3],a+f+key+date+self,20,true,86400000,true"));
    CHECK(p.says(0, "var p0 = {}; [new w.Twice(4).twice, w.obj instanceof w.Object, w.obj instanceof Object, typeof w.fails, w.calls((v) => v + 1, 2), w.calls((v) => v === p0, p0), Object.isFrozen(w.fixed), threw(() => { 'use strict'; w.fixed.one = 2; })].join()",
                 "8,true,false,function,3,true,true,TypeError"));
    CHECK(p.says(0, "try { w.fails(); } catch (e) { [e instanceof w.TypeError, e instanceof TypeError, e.message].join(); }", "true,false,no"));
    CHECK(p.says(0, "w.obj.b = 1; 'b' in w.obj && delete w.obj.b && !('b' in w.obj) && Object.defineProperty(w.obj, 'c', { value: 3 }) === w.obj && JSON.stringify(Object.getOwnPropertyDescriptor(w.obj, 'c'))",
                 R"({"value":3,"writable":false,"enumerable":false,"configurable":false})"));
    CHECK(p.says(1, "obj.c", "3"));
    // Nodes, events and timers there, functions from here
    CHECK(p.says(0, "var d = w.document, b = d.createElement('b'); b.textContent = 'new'; d.body.appendChild(b); d.getElementById('p').addEventListener('click', (e) => { log.push(e.type + (e.target === d.getElementById('p'))); });"
                    "d.getElementById('p').click(); w.setTimeout(() => { log.push('timer'); }, 1); [d.querySelector('b').textContent, log.at(-1)].join()", "new,clicktrue"));
    CHECK(p.until(0, "log.at(-1)", "timer"));
    CHECK(p.says(0, "w.later().then((v) => log.push('then' + v)); 1", "1") && p.until(0, "log.at(-1)", "then8"));
    CHECK(p.says(0, "w.postMessage({ a: [1] }, '*'); 1", "1") && p.until(0, "log.at(-1)", "2,true,true"));
    // Names, and another document in the same window
    CHECK(p.says(0, "[open('', 'child') === w, w.location.pathname].join()", "true,/child") && p.b.tab_count() == 2);
    CHECK(p.says(0, "var old = w.obj; w.location = '/main?2'; 1", "1") && p.until(0, "w.location.search + (w.obj === undefined) + w.closed", "?2truefalse"));
    CHECK(p.says(0, "[threw(() => old.a), w.opener === window, w.name].join()", "TypeError,true,child"));
}

void test_other_origin() {
    FileServer server({{"/main", kMain}}), other({{"/child", kChild}, {"/alone", {"text/html\r\nCross-Origin-Opener-Policy: same-origin", "<title>Alone</title>"}}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    p.acts("w = open('" + other.origin + "/child'); var blank = w.document.URL");
    CHECK(p.until(0, "threw(() => w.document)", "SecurityError") && p.says(0, "blank", "about:blank"));
    CHECK(p.says(0, "[threw(() => w.location.href), threw(() => w.n), threw(() => { w.n = 1; }), threw(() => w.name), w.closed, w.length, w.opener === window, w.top === w, w.then, w.location === w.location].join()",
                 "SecurityError,SecurityError,SecurityError,SecurityError,false,1,true,true,,true"));
    CHECK(p.says(1, "[opener === null, opener.closed, (() => { try { return opener.document; } catch (e) { return e.name; } })()].join()", "false,false,SecurityError"));
    p.eval(p.tab(0), "w.postMessage({ a: [1] }, '*')");
    CHECK(p.until(0, "log.at(-1)", "2,false,true"));
    p.eval(p.tab(0), "w.location.replace('/main')");
    CHECK(p.until(0, "threw(() => w.document) + w.document?.title", "noneMain") && p.says(0, "w.history.length", "1"));
    // It leaves the group of windows
    p.eval(p.tab(0), "w.location = '" + other.origin + "/alone'");
    CHECK(p.until(0, "w.closed", "true") && p.says(1, "[opener, name].join()", ",") && p.b.tab_count() == 2);
}

void test_closing() {
    FileServer server({{"/main", kMain}, {"/child", kChild}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    p.b.navigate(server.origin + "/child");
    p.eval(p.b.page(), "close()");
    p.turn();
    CHECK(p.b.tab_count() == 1 && p.says(0, "closed", "false")); // the user opened it, and there is a way back
    p.b.navigate(server.origin + "/main");
    p.acts("w = open('/child')");
    CHECK(p.until(0, "w.document.title", "Child") && p.says(0, "w.close(); [w.closed, w.document !== null].join()", "true,true"));
    p.turn();
    CHECK(p.b.tab_count() == 1 && p.b.active_tab_index() == 0 && p.says(0, "[w.closed, w.opener, w.top].join()", "true,,"));
    p.acts("w = open('/child')");
    CHECK(p.until(0, "w.document.title", "Child"));
    p.eval(p.tab(1), "close()");
    p.turn();
    CHECK(p.b.tab_count() == 1 && p.says(0, "w.closed", "true"));
}

// Without an action of the user there is no new window, and for one action only one
void test_blocking() {
    FileServer server({{"/main", kMain}, {"/child", kChild}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    CHECK(p.says(0, "open('/child')", "null") && p.b.tab_count() == 1);
    CHECK(p.acts("[open('/child') !== null, open('/child')].join()") == "true," && p.b.tab_count() == 2);
    p.turn();
    p.b.switch_tab(0);
    CHECK(p.acts("[open('/child', '', 'noopener'), threw(() => open('http://[')), open('/main?x', '_self') === window].join()") == ",SyntaxError,true" && p.b.tab_count() == 3);
    CHECK(p.until(1, "[document.title, opener, document.referrer !== ''].join()", "Child,,true"));
    p.b.switch_tab(0);
    CHECK(p.until(0, "location.search", "?x") && p.acts("open('/child', '', 'width=100, noreferrer = yes')") == "null" && p.until(1, "[document.title, opener, document.referrer].join()", "Child,,"));
}

// A blank window belongs to its maker, who writes its document
void test_blank() {
    FileServer server({{"/main", kMain}, {"/child", kChild}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    p.eval(p.b.page(), "sessionStorage.a = 1; localStorage.b = 2");
    CHECK(p.acts("w = open(''); w.document.write('<title>Own</title><p id=x>hi</p><script>var ran = [origin === opener.origin, sessionStorage.a, localStorage.b, document.baseURI === opener.location.href].join()<' + '/script>'); w.document.close();"
                 "[w.document.title, w.document.getElementById('x').textContent, w.ran].join()") == "Own,hi,true,1,2,true");
    CHECK(p.says(0, "w.sessionStorage.a = 3; sessionStorage.a", "1"));
    p.eval(p.tab(0), "onstorage = (e) => log.push([e.key, e.newValue, e.storageArea === localStorage].join()); w.localStorage.b = 4");
    CHECK(p.until(0, "log.join()", "b,4,true"));
    CHECK(p.b.active_tab_index() == 1 && p.b.tab_label(1) == "Own");
    CHECK(p.says(1, "var l = document.createElement('a'); l.href = URL.createObjectURL(new Blob(['<title>Blob</title><script>var o = origin<' + '/script>'], { type: 'text/html' })); l.target = '_blank'; l.rel = 'opener'; document.body.append(l); 1", "1"));
    p.acts("l.click()");
    CHECK(p.until(2, "[document.title, o === opener.origin, location.protocol].join()", "Blob,true,blob:"));
}

// Each frame opens windows of its own, unless its sandbox forbids it, and hands that on
void test_frames() {
    FileServer server({{"/main", {"text/html", "<title>Main</title><iframe id=f srcdoc='x'></iframe><iframe id=g sandbox='allow-scripts allow-same-origin' srcdoc='x'></iframe><iframe id=h sandbox='allow-scripts allow-same-origin allow-popups' srcdoc='x'></iframe>"}}, {"/child", kChild}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    CHECK(p.until(0, "document.readyState", "complete"));
    CHECK(p.acts("String(g.contentWindow.open('/child'))") == "null" && p.b.tab_count() == 1);
    CHECK(p.acts("var w = f.contentWindow.open('/child', 'x'); [w.opener === f.contentWindow, w !== window].join()") == "true,true");
    CHECK(p.until(1, "[document.title, opener === opener.parent[0], opener.parent.document.title].join()", "Child,true,Main"));
    p.b.switch_tab(0);
    CHECK(p.acts("h.contentWindow.open('/child') !== null") == "true" && p.until(1, "document.title + open('/child')", "Childnull"));
}

void test_links() {
    FileServer server({{"/main", {"text/html", "<title>Main</title><a id=a href=/child target=_blank>a</a><a id=b href=/child target=_blank rel=opener>b</a><a id=c href=/child target=side>c</a>"
                                              "<form id=f action=/request target=_blank method=post><input name=q value=1><button id=g>send</button></form>"}}, {"/child", kChild}});
    Windows p;
    p.b.navigate(server.origin + "/main");
    p.eval(p.b.page(), "a.click()");
    p.turn();
    CHECK(p.b.tab_count() == 1 && p.says(0, "document.title", "Main"));
    p.acts("a.click()");
    CHECK(p.until(1, "[document.title, opener, document.referrer !== ''].join()", "Child,,true") && p.b.active_tab_index() == 1 && p.says(0, "document.title", "Main"));
    p.b.switch_tab(0);
    p.acts("b.click()");
    CHECK(p.until(1, "[document.title, opener !== null && opener.document.title].join()", "Child,Main") && p.b.tab_count() == 3);
    p.b.switch_tab(0);
    p.acts("c.click()");
    CHECK(p.until(1, "[document.title, name, opener !== null].join()", "Child,side,true") && p.b.tab_count() == 4);
    p.eval(p.tab(1), "var mark = 1");
    p.b.switch_tab(0);
    p.eval(p.b.page(), "c.click()"); // the one that is there needs no action
    CHECK(p.until(1, "[document.title, typeof mark].join()", "Child,undefined") && p.b.tab_count() == 4);
    p.acts("g.click()");
    CHECK(p.until(1, "document.body !== null && document.body.textContent.startsWith('POST /request')", "true"));
    CHECK(p.b.tab_count() == 5 && p.says(0, "document.title", "Main"));
}

// <a download> of an object URL, as pages save what they made
void test_blob_download() {
    const TestDir dir("blob_download");
    Windows p;
    p.b.set_download_dir(dir.path);
    p.b.load_html("<a id=a download='list.csv'>a</a><a id=b download>b</a>", Url::parse("http://x.test/"));
    p.acts("a.href = URL.createObjectURL(new Blob(['x,y\\n1,2\\n'], { type: 'text/csv' })); a.click(); URL.revokeObjectURL(a.href)");
    const auto& all = p.b.downloads();
    CHECK(all.size() == 1 && all[0].completed && all[0].filename == "list.csv" && all[0].bytes == 8);
    p.acts("b.href = a.href; b.click()");
    CHECK(all.size() == 1);
}

} // namespace

void run_opened_window_tests() {
    test_same_origin();
    test_other_origin();
    test_closing();
    test_blocking();
    test_blank();
    test_frames();
    test_links();
    test_blob_download();
}
