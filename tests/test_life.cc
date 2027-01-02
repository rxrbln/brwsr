// Regression tests for DOM ownership, node lifetime, document teardown and immutable frames
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"
#include "browser/browser.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "net/socket.h"

#include <algorithm>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif
#include <atomic>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_life_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

struct Page {
    std::unique_ptr<Document> doc;
    JsEngine js;

    explicit Page(const char* html) : doc(parse_html(html)) {
        js.attach(doc.get(), "https://example.com/", 800, 600);
    }
    std::string eval(std::string_view code) {
        std::string res, err;
        return js.eval(code, &res, &err) ? res : "error: " + err;
    }
};

double cpu_ms_since(std::clock_t t0) {
    return 1000.0 * static_cast<double>(std::clock() - t0) / CLOCKS_PER_SEC;
}

// Every node below `root` has the expected owner and is what its id resolves to.
bool consistent(const Document& page, Node* root, const Document* owner) {
    bool ok = true;
    walk_nodes(root, true, [&](Node* n) {
        if (n->owner_doc != owner || n->id == 0 || page.find_by_node_id(n->id) != n) ok = false;
    });
    return ok;
}

void test_adopt_invariant() {
    static_assert(!std::is_assignable_v<NodeId&, uint32_t> && !std::is_assignable_v<NodeOwner&, Document*>);

    auto doc = parse_html("<body><div id=a>x</div><template><b>t</b></template></body>");
    Node* a = doc->get_element_by_id("a");
    a->set_text_content("new");
    CHECK(consistent(*doc, doc->root.get(), doc.get()));

    // Detached text created by textContent outlives its document
    std::unique_ptr<Node> keep = doc->create_element("div");
    keep->set_text_content("x");
    Node* text = keep->children[0].get();
    CHECK(text->id != 0 && doc->find_by_node_id(text->id) == text);
    const uint32_t text_id = text->id;
    NodeRef ref(text);
    CHECK(ref == text);
    keep->set_text_content("y");
    CHECK(!ref && doc->find_by_node_id(text_id) == nullptr);
    ref = keep->children[0].get();
    doc.reset();
    CHECK(!ref && !keep->owner_doc && keep->id == 0 && keep->children[0]->id == 0);

    // Moving nodes in from another page gives new ids and leaves no stale slot behind
    auto page = parse_html("<body><p id=host></p></body>");
    auto other = parse_html("<body><i id=m><u>1</u></i></body>");
    Node* moved = other->get_element_by_id("m");
    const uint32_t old_id = moved->id;
    page->get_element_by_id("host")->append_child(moved->parent->remove_child(moved));
    CHECK(other->find_by_node_id(old_id) == nullptr && other->get_element_by_id("m") == nullptr);
    CHECK(page->get_element_by_id("m") == moved);
    CHECK(consistent(*page, page->root.get(), page.get()));
    other.reset();
    CHECK(consistent(*page, page->root.get(), page.get()));
}

void test_frame_documents() {
    auto page = parse_html("<body><iframe id=f></iframe></body>");
    Node* f = page->get_element_by_id("f");
    f->iframe_doc = parse_html("<body><em id=e>in</em></body>");
    f->iframe_doc->join_page(*page);
    CHECK(consistent(*page, f->iframe_doc->root.get(), f->iframe_doc.get()));

    // Same page: ids stay, only the owner changes
    Node* e = f->iframe_doc->get_element_by_id("e");
    const uint32_t eid = e->id;
    auto owned = e->parent->remove_child(e);
    page->body()->append_child(std::move(owned));
    CHECK(e->id == eid && e->owner_doc == page.get() && page->find_by_node_id(eid) == e);

    // The page inherits nodes that survive their frame's document
    auto stray = f->iframe_doc->create_element("s");
    stray->set_text_content("stray");
    const uint32_t sid = stray->id;
    f->iframe_doc.reset();
    CHECK(stray->id == sid && consistent(*page, stray.get(), page.get()));

    // A frame may outlive the page
    f->iframe_doc = parse_html("<body>late</body>");
    f->iframe_doc->join_page(*page);
    std::shared_ptr<Document> late = f->iframe_doc;
    page.reset();
    CHECK(late->body()->text_content() == "late" && consistent(*late, late->root.get(), late.get()));
}

void test_node_ref_follows_join() {
    auto page = parse_html("<body><p>host</p></body>");
    auto frame = parse_html("<body><i id=i>1</i><b id=b>2</b></body>");
    Node* i = frame->get_element_by_id("i");
    Node* b = frame->get_element_by_id("b");
    // Old ids beyond anything the emptied table can hold
    for (int k = 0; k < 3000; ++k) frame->create_text("gap");
    auto late = frame->create_element("u");
    NodeRef ri(i), rb(b), rl(late.get());
    const uint32_t old_id = late->id;
    frame->join_page(*page);
    CHECK(late->id != old_id && ri == i && rb == b && rl == late.get());
    CHECK(consistent(*page, frame->root.get(), frame.get()));

    // Across a second move, and after new nodes were created on the page
    auto top = parse_html("<body><p>top</p></body>");
    page->join_page(*top);
    auto fresh = page->create_element("s");
    CHECK(ri == i && rl == late.get() && top->find_by_node_id(fresh->id) == fresh.get());
    b->parent->remove_child(b);
    late.reset();
    CHECK(ri == i && !rb && !rl);
    frame.reset();
    CHECK(!ri);
}

void test_id_storage_follows_live_nodes() {
    auto doc = parse_html("<html><body><p id=p>x</p></body></html>");
    const size_t live = doc->node_count();
    Node* body = doc->body();
    for (int round = 0; round < 200; ++round) {
        for (int k = 0; k < 1000; ++k) body->append_child(doc->create_element("i"));
        while (body->children.size() > 1) body->remove_child(body->children.back().get());
    }
    NodeRef p(doc->get_element_by_id("p"));
    auto last = doc->create_element("u");
    CHECK(doc->node_count() == live + 1 && last->id > 200000u && p && p->id < 100u);

    IdMap<uint32_t> m;
    for (uint32_t id = 1; id <= 1000000; ++id) {
        m.set(id, id);
        if (id > 100) m.set(id - 100, 0);
    }
    CHECK(m.page_count() <= 3 && m.get(1000000) == 1000000 && m.get(5) == 0 && m.get(5000000) == 0);
}

void test_script_moves_between_documents() {
    Page p("<body><div id=d></div><iframe id=f></iframe></body>");
    if (!p.js.available()) return;
    CHECK(p.eval("var f = document.getElementById('f'), fd = f.contentDocument, d = document.getElementById('d');"
                 "var e = fd.createElement('b'); e.textContent = 'one'; fd.body.appendChild(e);"
                 "var s = e.ownerDocument === fd; d.appendChild(e); s && e.ownerDocument === document && d.innerHTML") ==
          "<b>one</b>");
    CHECK(p.eval("fd.body.innerHTML = '<i id=q>two</i>'; var q = fd.getElementById('q');"
                 "var im = fd.importNode(d, true); fd.body.appendChild(im); fd.body.innerHTML") ==
          "<i id=\"q\">two</i><div id=\"d\"><b>one</b></div>");
    Node* frame = p.doc->get_element_by_id("f");
    CHECK(consistent(*p.doc, p.doc->root.get(), p.doc.get()));
    CHECK(frame && frame->iframe_doc && consistent(*p.doc, frame->iframe_doc->root.get(), frame->iframe_doc.get()));

    // Script keeps nodes of a frame that goes away
    CHECK(p.eval("var held = q; q.remove(); f.remove(); f = fd = im = null; held.textContent = 'still'; held.outerHTML") ==
          "<i id=\"q\">still</i>");
    // Clones and wrappers stay reachable by id
    CHECK(p.eval("var c = d.cloneNode(true); c.firstChild.firstChild.data = 'c'; d.innerHTML + c.innerHTML") ==
          "<b>one</b><b>c</b>");
}

void test_child_list() {
    auto doc = parse_html("<html><body></body></html>");
    Node* body = doc->body();
    auto in_order = [&](size_t n) {
        const Node* prev = nullptr;
        size_t i = 0;
        for (const auto& ch : body->children) {
            if (ch->prev_sibling != prev || (prev && prev->next_sibling != ch.get()) ||
                body->children.index_of(ch.get()) != i++) return false;
            prev = ch.get();
        }
        return i == n && (!prev || !prev->next_sibling);
    };
    auto names = [&] {
        std::string s;
        for (const auto& ch : body->children) s += ch->text;
        return s;
    };
    for (const char* t : {"d", "e", "f"}) body->append_child(doc->create_text(t));
    for (const char* t : {"c", "b", "a"}) body->insert_child_before(doc->create_text(t), 0);
    CHECK(names() == "abcdef" && in_order(6));
    body->insert_child_before(doc->create_text("X"), 2);
    body->insert_child_before(doc->create_text("Y"), 5);
    CHECK(names() == "abXcdYef" && in_order(8));
    body->remove_child(body->children[1].get());
    body->remove_child(body->children[5].get());
    body->remove_child(body->children[0].get());
    CHECK(names() == "XcdYf" && in_order(5));
    std::vector<std::unique_ptr<Node>> two;
    two.push_back(doc->create_text("1"));
    two.push_back(doc->create_text("2"));
    body->insert_children_before(1, std::move(two));
    CHECK(names() == "X12cdYf" && in_order(7));
    while (!body->children.empty()) body->remove_child(body->children[0].get());
    CHECK(in_order(0));

    // A sliding window must not accumulate storage or lose order
    for (int i = 0; i < 1000; ++i) {
        body->append_child(doc->create_text("w"));
        if (i >= 10) body->remove_child(body->children[0].get());
    }
    CHECK(in_order(10));
}

void test_remove_first_scales() {
    // Processor time, best of three: independent of other load on the machine
    auto best = [](size_t n) {
        double ms = 1e30;
        for (int round = 0; round < 3; ++round) {
            auto doc = parse_html("<body></body>");
            Node* body = doc->body();
            for (size_t i = 0; i < n; ++i) body->append_child(doc->create_element("p"));
            const std::clock_t t0 = std::clock();
            while (!body->children.empty()) body->remove_child(body->children[0].get());
            ms = std::min(ms, cpu_ms_since(t0));
        }
        return ms;
    };
    // Quadratic behaviour would need a factor of 64
    const double small = best(20000), large = best(160000);
    CHECK(large < small * 32 + 20);
}

void test_deep_tree() {
    constexpr size_t kDepth = 200000;
    auto doc = parse_html("<body></body>");
    std::unique_ptr<Node> top = doc->create_element("div");
    for (size_t i = 1; i < kDepth; ++i) {
        auto up = doc->create_element("div");
        up->append_child(std::move(top));
        top = std::move(up);
    }
    Node* raw = doc->body()->append_child(std::move(top));
    CHECK(doc->get_element_by_id("none") == nullptr);
    CHECK(doc->get_elements_by_tag("div").size() == kDepth);
    CHECK(raw->text_content().empty());
    top = doc->body()->remove_child(raw);
    CHECK(!top->connected);
    auto other = parse_html("");
    other->adopt(top.get());
    CHECK(top->owner_doc == other.get());
    top.reset();
    CHECK(other->get_elements_by_tag("div").empty());
}

void test_browser_document_swap() {
    const Url u = Url::parse("https://example.com/");
    Browser b(800, 600, true);
    b.load_html("<body><iframe id=f></iframe><script>window.keep = document.createElement('div');"
                "keep.textContent = 'x'; window.fd = document.getElementById('f').contentDocument;"
                "window.k2 = fd.createElement('p'); k2.textContent = 'y';</script></body>", u);
    CHECK(b.load_html("<title>two</title><body><p id=p>2</p></body>", u));
    CHECK(b.document() && b.document()->title() == "two" && b.document()->get_element_by_id("p"));
}

// A javascript: address in a frame runs in the frame if its sandbox allows it, and never in the page around it.
void test_frame_javascript_urls() {
    const std::string run = "void(window.mark=1,document.body.id='ran')";
    struct Case { const char* attrs; bool scripts; } const cases[] = {
        {"", true}, {"sandbox=allow-scripts", true}, {"sandbox='allow-same-origin ALLOW-SCRIPTS'", true},
        {"sandbox", false}, {"sandbox='allow-same-origin allow-forms allow-popups'", false}};
    const char* const ways[] = {"click", "key", "middle", "link.click()", "button", "form.submit()", "form.requestSubmit()"};
    const char* const spellings[] = {"javascript:", " \t&#1;JavaScript:", "java\nscript:"};
    for (const char* spelling : spellings) for (const Case& c : cases) {
        for (const char* way : ways) {
            const std::string code = spelling + run, w = way;
            const bool script = w.find('(') != std::string::npos;
            Browser b(800, 600, true);
            b.load_html("<body style='margin:0'><iframe style='border:0;width:300px;height:200px' " + std::string(c.attrs) +
                        " srcdoc=\"<!doctype html><html><head><style>body,form{margin:0}a,button{display:block;width:200px;height:40px}</style></head><body>"
                        "<a id=link href=&quot;" + code + "&quot;>x</a><form id=form action=&quot;" + code + ";//&quot;><button>b</button></form>" +
                        (script ? "<script>document.getElementById('" + w.substr(0, w.find('.')) + "')" + w.substr(w.find('.')) + "</script>" : "") +
                        "</body></html>\"></iframe></body>", Url::parse("http://127.0.0.1:1/"));
            b.tick_frame(true, 0.016f);
            b.update();
            InputEvent ev{};
            ev.x = 20;
            ev.y = w == "button" ? 60 : 20;
            ev.button = w == "middle" ? 1 : 0;
            for (EventType type : {EventType::MouseDown, EventType::MouseUp}) {
                if (script) break;
                ev.type = type;
                if (w == "key" && type == EventType::MouseUp) break;
                b.handle_event(ev);
            }
            if (w == "key") {
                ev.type = EventType::KeyDown;
                ev.key = KeyCode::Return;
                ev.key_name = "Enter";
                b.handle_event(ev);
            }
            for (int i = 0; i < 3; ++i) b.tick_frame(true, 0.016f);
            if (w == "middle") { // the tab opens while another site is shown
                b.load_html("<p>other</p>", Url::parse("http://127.0.0.2:1/"));
                CHECK(b.tabs().size() == 1);
                if (b.tabs().size() > 1) b.switch_tab(1);
            }
            std::string mark;
            CHECK(b.js_engine().eval("typeof mark", &mark) && mark == "undefined");
            const auto frames = b.document()->get_elements_by_tag("iframe");
            const Node* frame = frames.empty() ? nullptr : frames[0];
            const bool ran = frame && frame->iframe_doc && frame->iframe_doc->body() && frame->iframe_doc->body()->id_attr() == "ran";
            const bool form = (w == "button" || w.starts_with("form")) && !*c.attrs; // none of the sandboxes allows both
            CHECK(ran == (c.scripts && (w == "click" || w == "key" || w == "link.click()" || form)));
        }
    }
    // The page's own addresses still run in the page
    const std::string code = "javascript:" + run;
    for (const char* way : {"link", "button"}) {
        Browser b(800, 600, true);
        b.load_html("<body style='margin:0'><a style='display:block;height:40px' href=\"" + code + "\">x</a><form action=\"" + code +
                    ";//\"><button style='display:block;width:200px;height:40px'>b</button></form></body>", Url::parse("http://127.0.0.1:1/"));
        b.update();
        b.click_at(20, *way == 'b' ? 60 : 20);
        b.tick_frame(true, 0.016f);
        std::string mark;
        CHECK(b.js_engine().eval("mark", &mark) && mark == "1");
        for (const char* to : {"javascript:", " JavaScript:", "java\\nscript:", "\\x01javascript:"}) {
            CHECK(b.js_engine().eval("mark = 1; location.href = '" + std::string(to) + "void(window.mark=2)'; mark", &mark) && mark == "1");
            b.tick_frame(true, 0.016f);
            CHECK(b.js_engine().eval("mark", &mark) && mark == "2");
        }
    }
}

// No script of a frame runs if its sandbox did not allow scripts when the document was loaded.
void test_frame_sandbox_scripts() {
    const std::string mark = "document.documentElement.id='ran'";
    struct Case { const char* attrs; bool scripts, access; } const cases[] = {
        {"", true, true}, {"sandbox=allow-scripts", true, false}, {"sandbox='allow-scripts allow-same-origin'", true, true},
        {"sandbox", false, false}, {"sandbox='allow-forms xallow-scripts'", false, false}, {"sandbox=allow-same-origin", false, true}};
    const std::string own[] = {
        "<script>" + mark + "</script>", "<script type=module>" + mark + "</script>",
        "<script src=&quot;data:text/javascript," + mark + "&quot;></script>",
        "<script defer src=&quot;data:text/javascript," + mark + "&quot;></script>",
        "<script>setTimeout(function(){" + mark + "}, 1)</script>",
        "<script>document.write(`<script>" + mark + "<\\/script>`)</script>"};
    auto load = [](Browser& b, const char* attrs, const std::string& body) {
        b.load_html("<body><iframe id=f " + std::string(attrs) + " srcdoc=\"<!doctype html><html><head></head><body>" + body +
                    "</body></html>\"></iframe></body>", Url::parse("http://127.0.0.1:1/"));
        for (int i = 0; i < 3; ++i) b.tick_frame(true, 0.016f);
    };
    auto ran = [](const Browser& b) {
        const Node* f = b.document()->get_element_by_id("f");
        CHECK(f && f->iframe_doc && f->iframe_doc->document_element());
        return f && f->iframe_doc && f->iframe_doc->document_element() && f->iframe_doc->document_element()->id_attr() == "ran";
    };
    for (const Case& c : cases) {
        for (const std::string& body : own) {
            Browser b(800, 600, true);
            load(b, c.attrs, body);
            CHECK(ran(b) == c.scripts);
        }
        if (!c.access) continue;
        // Inserted by the page, after it changed the attribute to the opposite
        Browser b(800, 600, true);
        load(b, c.attrs, "<p>x</p>");
        b.js_engine().eval("var f = document.getElementById('f'), d = f.contentDocument, s = d.createElement('script');"
                           "f." + std::string(c.scripts ? "setAttribute('sandbox', 'allow-same-origin')" : "removeAttribute('sandbox')") + ";"
                           "s.textContent = \"" + mark + "\"; d.body.appendChild(s);");
        for (int i = 0; i < 3; ++i) b.tick_frame(true, 0.016f);
        CHECK(ran(b) == c.scripts);
    }
}

// A page cannot run code with an immediate refresh.
void test_meta_refresh_javascript() {
    for (const char* to : {"javascript:", " JavaScript:", "java\nscript:"}) {
        Browser b(800, 600, true);
        b.load_html("<meta http-equiv=refresh content=\"0; url=" + std::string(to) + "void(document.documentElement.id='ran')\"><p>x</p>",
                    Url::parse("http://127.0.0.1:1/"));
        b.tick_frame(true, 0.016f);
        CHECK(b.current_url().str() == "http://127.0.0.1:1/");
        CHECK(b.document()->document_element() && b.document()->document_element()->id_attr() != "ran");
    }
}

// HTTP server on a loopback port: every request gets `body`, and the requests are kept.
class PageServer {
public:
    explicit PageServer(std::string body) : _body(std::move(body)) {
        _fd = sockets::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(_fd, 8);
        ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = std::to_string(ntohs(a.sin_port));
        _thread = std::thread([this]() {
            while (!_stop) {
                auto p = sockets::poll_fd(_fd, POLLIN);
                if (sockets::poll(&p, 1, 20) <= 0) continue;
                const int c = sockets::accept(_fd);
                if (c < 0) continue;
                std::string req;
                char buf[4096];
                while (req.find("\r\n\r\n") == std::string::npos) {
                    const ssize_t n = sockets::recv(c, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                }
                {
                    std::lock_guard<std::mutex> lk(_mu);
                    _log += req;
                }
                const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\nContent-Length: " +
                                         std::to_string(_body.size()) + "\r\n\r\n" + _body;
                if (sockets::send(c, resp.data(), resp.size(), MSG_NOSIGNAL) < 0) std::perror("send");
                sockets::close(c);
            }
        });
    }
    ~PageServer() {
        _stop = true;
        _thread.join();
        sockets::close(_fd);
    }
    std::string requests() {
        std::lock_guard<std::mutex> lk(_mu);
        return _log;
    }
    std::string port;

private:
    int _fd = -1;
    std::string _body, _log;
    std::mutex _mu;
    std::atomic<bool> _stop{false};
    std::thread _thread;
};

// A page with frame #f; M in its HTML counts a run in `mark` of the window and as "x" in the title of <html>.
struct HandlerPage {
    Browser b{800, 600, true};

    explicit HandlerPage(const std::string& frame_attrs, const std::string& page = "") {
        b.load_html("<html><body style='margin:0'><iframe id=f style='display:block;border:0;width:300px;height:200px' " + frame_attrs +
                    "></iframe>" + fill(page) + "</body></html>", Url::parse("http://localhost:1/"));
        ticks();
    }
    static std::string srcdoc(const std::string& html) {
        return " srcdoc=\"<!doctype html><html><head></head>" + fill(html) + "</html>\"";
    }
    static std::string fill(std::string s) {
        for (size_t i; (i = s.find("$M")) != s.npos;)
            s.replace(i, 2, "window.mark=(window.mark||0)+1;document.documentElement.title+='x'");
        return s;
    }
    void ticks() {
        for (int i = 0; i < 4; ++i) b.tick_frame(true, 0.016f);
        b.update();
    }
    void click(int x, int y) {
        b.click_at(x, y);
        ticks();
    }
    std::string eval(const std::string& code) {
        std::string r, e;
        return b.js_engine().eval("var f = document.getElementById('f'), d = f.contentDocument, w = f.contentWindow; " + fill(code), &r, &e) ? r : "error: " + e;
    }
    // Runs in the page and in the frame
    int page() { return runs(b.document()); }
    int frame() {
        const Node* f = b.document()->get_element_by_id("f");
        CHECK(f && f->iframe_doc);
        return f && f->iframe_doc ? runs(f->iframe_doc.get()) : -1;
    }
    int runs(const Document* doc) {
        const Node* html = doc->document_element();
        const int n = html ? static_cast<int>(html->attr("title").size()) : -1;
        if (doc == b.document()) CHECK(eval("window.mark || 0") == std::to_string(n));
        return n;
    }
};

// An on... attribute runs in the document its element is in, and only if that may run scripts.
void test_frame_event_handlers() {
    const std::string box = "style='display:block;width:200px;height:40px' ";
    struct Case { const char* attrs; bool scripts, access; } const cases[] = {
        {"", true, true}, {"sandbox=allow-scripts", true, false}, {"sandbox='allow-scripts allow-same-origin'", true, true},
        {"sandbox", false, false}, {"sandbox=allow-same-origin", false, true}};
    for (const Case& c : cases) {
        const int once = c.scripts;
        const std::string attrs = c.attrs;
        for (const char* script : {"<script src='data:text/javascript,1' onload=\"$M\"></script>", "<script src='blob:none' onerror=\"$M\"></script>",
                                   "<body onload=\"$M\">", "<body onload=\"if (this === window) {$M}\">"}) {
            std::string html = script; // srcdoc is quoted already
            for (size_t i; (i = html.find('"')) != html.npos;) html.replace(i, 1, "&quot;");
            HandlerPage p(attrs + HandlerPage::srcdoc(html));
            CHECK(p.frame() == once);
            CHECK(p.page() == 0);
        }
        {
            HandlerPage p(attrs + HandlerPage::srcdoc("<body style='margin:0' onmessage=&quot;$M&quot;><p " + box + "onclick=&quot;$M&quot;>x</p>"));
            p.click(20, 20);
            CHECK(p.frame() == once && p.page() == 0);
            p.eval("w.postMessage('x', '*'); 0");
            p.ticks();
            CHECK(p.frame() == 2 * once && p.page() == 0);
        }
        {   // one click reaches the attribute of <body> once
            HandlerPage p(attrs + HandlerPage::srcdoc("<body style='margin:0' onclick=&quot;$M&quot;><p " + box + ">x</p>"));
            p.click(20, 20);
            CHECK(p.frame() == once && p.page() == 0);
        }
        {
            HandlerPage p(attrs + HandlerPage::srcdoc("<body style='margin:0'><p id=p " + box + ">x</p><p id=q " + box + ">y</p><script>"
                          "document.getElementById('p').setAttribute('onclick', `$M`); var q = document.getElementById('q');"
                          "q.onclick = `$M`; if (q.onclick !== null) document.documentElement.title = 'bad';</script>"));
            p.click(20, 30);
            p.click(20, 90);
            CHECK(p.frame() == once && p.page() == 0);
        }
        for (const char* el : {"document.createElement('img')", "new Image()", "new Image().cloneNode()", "document.getElementById('p').cloneNode(true)"}) {
            // not inserted yet
            HandlerPage p(attrs + HandlerPage::srcdoc("<body><p id=p></p><script>var i = " + std::string(el) + "; i.setAttribute('onload', `$M`);"
                          "i.dispatchEvent(new Event('load')); Promise.resolve().then(function() { i.cloneNode().dispatchEvent(new Event('load')) })</script>"));
            CHECK(p.frame() == 2 * once && p.page() == 0);
        }
        {   // source that ends the handler early is no way into the page
            HandlerPage p(attrs + HandlerPage::srcdoc("<body style='margin:0'><p " + box + "onclick=&quot;}); window.mark = 1; (function() {&quot;>x</p>"));
            p.click(20, 20);
            CHECK(p.frame() == 0 && p.page() == 0);
        }
        if (!c.access) continue;
        {   // the document at the time of the event decides, also for a function that ran before
            HandlerPage p(attrs + HandlerPage::srcdoc("<body><p>x</p>"), "<p id=m onclick=\"$M\">y</p>");
            const std::string click = "m.dispatchEvent(new Event('click')); 0";
            p.eval("window.m = document.getElementById('m'); " + click);
            CHECK(p.page() == 1 && p.frame() == 0);
            p.eval("d.body.appendChild(m); " + click);
            CHECK(p.page() == 1 && p.frame() == once);
            CHECK(p.eval("m.onclick === null") == (c.scripts ? "false" : "true"));
            p.eval("document.body.appendChild(m); " + click);
            CHECK(p.page() == 2 && p.frame() == once);
        }
        {   // the same source in both documents
            HandlerPage p(attrs + HandlerPage::srcdoc("<body><p onclick=&quot;$M&quot;>x</p>"), "<p id=m onclick=\"$M\">y</p>");
            const std::string both = "d.querySelector('p').dispatchEvent(new Event('click')); document.getElementById('m').dispatchEvent(new Event('click')); 0";
            p.eval(both);
            p.eval(both);
            CHECK(p.page() == 2 && p.frame() == 2 * once);
        }
        {   // document.write() by the page
            HandlerPage p(attrs + HandlerPage::srcdoc("<body>x"));
            p.eval("d.open(); d.write(`<html><body><script id=a>$M;document.getElementById('b').remove()</scr` + `ipt><script id=b>$M</scr` + `ipt>`); d.close(); 0");
            p.ticks();
            CHECK(p.frame() == 2 * once && p.page() == 0); // the first script runs before there is a second one to remove
        }
    }
    {   // names of the frame's scripts, and variables of the handler
        HandlerPage p(HandlerPage::srcdoc("<body style='margin:0'><script>var count = 1; function add(n) { return n + 6 }</script><p " + box +
                      "onclick=&quot;var own = 1; let mine = 2; count = add(count + own - 1); fresh = this.tagName + event.type; own++; mine++&quot;>x</p>"));
        p.click(20, 20);
        CHECK(p.eval("[w.count, w.fresh, w.own, w.mine, window.count, window.fresh, window.own].join()") == "7,Pclick,,,,,");
    }
    {   // the page's own handlers
        HandlerPage p(HandlerPage::srcdoc("<body>x"), "<p id=m style='margin:0;height:40px' onclick=\"let k = 2; total = (window.total || 0) + k; return false\">y</p>");
        p.click(20, 220);
        CHECK(p.eval("typeof k + total") == "undefined2");
        CHECK(p.eval("var m = document.getElementById('m'); m.onclick === m.onclick && !m.dispatchEvent(new Event('click', {cancelable: true}))") == "true");
    }
}

// The same for a frame of another site, whose requests are made as the frame.
void test_cross_site_frame_event_handlers() {
    PageServer api("ok");
    PageServer site(HandlerPage::fill("<!doctype html><html><head></head><body style='margin:0' onload=\"$M\"><script src='data:text/javascript,1' onload=\"$M\"></script>"
                    "<p style='display:block;width:200px;height:40px' onclick=\"$M;document.body.id='c'+document.cookie;"
                    "fetch('http://127.0.0.1:" + api.port + "/')\">x</p></body></html>"));
    HandlerPage p("src='http://127.0.0.1:" + site.port + "/'", "<script>document.cookie = 'secret=1'</script>");
    CHECK(p.frame() == 2 && p.page() == 0);
    p.click(20, 30);
    for (int i = 0; i < 100 && api.requests().empty(); ++i) p.b.tick_frame(true, 0.016f);
    CHECK(p.frame() == 3 && p.page() == 0);
    CHECK(p.eval("document.cookie") == "secret=1");
    const Node* f = p.b.document()->get_element_by_id("f");
    CHECK(f && f->iframe_doc && f->iframe_doc->body() && f->iframe_doc->body()->id_attr() == "c");
    CHECK(ascii_lower(api.requests()).find("\r\norigin: http://127.0.0.1:" + site.port + "\r\n") != std::string::npos);
}

// link.href follows every change of <base>, and does not search the document each time.
void test_base_element() {
    Page p("<html><head></head><body><a id=a href='x'>a</a><div id=d></div></body></html>");
    CHECK(p.eval("var a = document.getElementById('a'), h = document.head; var none = a.href;"
                 "var b = document.createElement('base'); h.appendChild(b); a.href === none") == "true");
    CHECK(p.eval("b.setAttribute('href', 'http://one.test/'); a.href") == "http://one.test/x");
    CHECK(p.eval("b.href = 'http://two.test/'; a.href") == "http://two.test/x");
    CHECK(p.eval("var w = document.createElement('div'); w.innerHTML = '<base href=\"http://three.test/\">';"
                 "h.insertBefore(w, b); a.href + ' ' + document.baseURI") == "http://three.test/x http://three.test/");
    CHECK(p.eval("w.remove(); a.href") == "http://two.test/x");
    CHECK(p.eval("b.removeAttribute('href'); a.href === none") == "true");
    CHECK(p.eval("b.setAttribute('href', 'http://one.test/'); a.href; h.innerHTML = ''; b = w = null; a.href === none") == "true");
    auto ms = [&](int nodes) {
        double best = 1e9;
        p.eval("var d = document.getElementById('d'); d.innerHTML = '<p></p>'.repeat(" + std::to_string(nodes) + "); 1");
        for (int k = 0; k < 3; ++k) {
            const clock_t t = clock();
            p.eval("var n = 0; for (var i = 0; i < 1000; ++i) n += a.href.length + document.baseURI.length; n");
            best = std::min(best, static_cast<double>(clock() - t) * 1000.0 / CLOCKS_PER_SEC);
        }
        return best;
    };
    const double small = ms(10), large = ms(40000);
    CHECK(large < small * 10.0 + 5.0);
}

// Trees as deep as script likes: every walk must work without recursion.
void test_deep_script_tree() {
    const std::string build = "function deep(n, leaf) { var e = document.createElement(leaf);"
                              " for (var i = 1; i < n; ++i) { var p = document.createElement('div'); p.appendChild(e); e = p; }"
                              " return e; }";
    Page p("<html><body></body></html>");
    CHECK(p.eval(build + "var a = deep(20000, 'slot'); a.outerHTML.length") == std::to_string(19999 * 11 + 13));
    CHECK(p.eval("var c = a.cloneNode(true); c.isEqualNode(a) && c !== a") == "true");
    CHECK(p.eval("c.getElementsByTagName('slot').length") == "1");
    CHECK(p.eval("document.body.appendChild(a); document.getElementsByTagName('slot').length") == "1");
    CHECK(p.eval("var s = document.getElementsByTagName('slot')[0]; document.body.innerHTML = '';"
                 "s.isConnected === false && document.body.childNodes.length") == "0");
    CHECK(p.eval("a = c = s = null; for (var i = 0; i < 200; ++i) document.body.innerHTML = '<p>x</p>'; 1") == "1");
}

// A live list of a script follows a deep tree that is removed and inserted again.
void test_deep_live_list() {
    constexpr size_t kDepth = 200000;
    Page p("<body></body>");
    if (!p.js.available()) return;
    std::unique_ptr<Node> top = p.doc->create_element("div");
    for (size_t i = 1; i < kDepth; ++i) {
        auto up = p.doc->create_element("div");
        up->append_child(std::move(top));
        top = std::move(up);
    }
    p.doc->body()->append_child(std::move(top));
    const std::string all = std::to_string(kDepth);
    CHECK(p.eval("var r = document.body.firstChild, l = document.getElementsByTagName('div'); l.length") == all);
    CHECK(p.eval("r.remove(); l.length + ',' + l[0]") == "0,undefined");
    CHECK(p.eval("document.body.appendChild(r); l.length") == all);
    CHECK(p.eval("l[0] === r && l[1] === r.firstChild && document.body.children.length") == "1");
    CHECK(p.eval("var s = document.createElement('div'); document.body.appendChild(s); r.remove(); l.length === 1 && l[0] === s") == "true");
}

void test_deep_tree_in_browser() {
    const Url u = Url::parse("http://127.0.0.1:1/");
    Browser b(800, 600, true);
    b.load_html("<html><body><div id=r style='display:none'></div><script>var e = document.createElement('p');"
                "for (var i = 0; i < 20000; ++i) { var p = document.createElement('div'); p.appendChild(e); e = p; }"
                "document.getElementById('r').appendChild(e);</script></body></html>", u);
    b.update();
    b.tick_frame(true, 0.016f);
    CHECK(b.dom_node_count() > 20000);
    CHECK(b.load_html("<body>next</body>", u));
}

// Drives a headless Browser with input events on a page whose handlers rebuild the content.
// The base address is a closed loopback port: a stray navigation fails at once, without leaving the machine.
struct InputPage {
    Browser b{800, 600, true};
    uint64_t now = 1000;

    explicit InputPage(const std::string& body, double script_ms = kScriptTaskMs) {
        b.js_engine().set_task_limit(script_ms);
        b.load_html("<html><head><style>body,p{margin:0}#w>*{display:block;width:200px;height:60px;margin:0}</style>"
                    "</head><body>" + body + "</body></html>", Url::parse("http://127.0.0.1:1/"));
        b.update();
    }
    void send(EventType type, int x = 0, int y = 0, int buttons = 0) {
        InputEvent ev{};
        ev.type = type;
        ev.x = x;
        ev.y = y;
        ev.finger_id = 7;
        ev.buttons_mask = static_cast<uint32_t>(buttons);
        ev.timestamp_ms = now += 50;
        b.handle_event(ev);
    }
    void key(KeyCode code, const char* name) {
        InputEvent ev{};
        ev.key = code;
        ev.key_name = name;
        for (EventType t : {EventType::KeyDown, EventType::KeyUp}) {
            ev.type = t;
            b.handle_event(ev);
        }
    }
    void text(const char* t) {
        InputEvent ev{};
        ev.type = EventType::TextInput;
        ev.text = t;
        b.handle_event(ev);
    }
    std::string eval(std::string_view code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    }
};

// Any handler may destroy the target, its ancestors and everything the default action needs.
void test_handlers_destroy_target() {
    const char* const controls[] = {
        "<button id=c>b</button>", "<p id=c><b>text</b> more</p>", "<input id=c value=abc>",
        "<input id=c type=checkbox>", "<input id=c type=radio name=r>", "<input id=c type=range>",
        "<textarea id=c>one</textarea>", "<select id=c><option>1<option>2<option>3</select>",
        "<label id=c>l<input type=checkbox></label>", "<video id=c controls></video>",
        "<form id=c><input name=a><button>go</button></form>", "<a id=c href='javascript:void(0)'>link</a>",
    };
    const char* const types[] = {
        "pointerover", "mouseover", "mouseenter", "pointermove", "mousemove", "pointerout", "mouseout", "mouseleave",
        "pointerdown", "mousedown", "pointerup", "mouseup", "click", "dblclick", "contextmenu", "focus", "focusin",
        "blur", "focusout", "change", "beforeinput", "input", "keydown", "keyup", "touchstart", "touchmove", "touchend",
        "reset", "submit",
    };
    size_t fired = 0;
    bool alive = true;
    for (const char* control : controls) {
        for (const char* type : types) {
            for (const char* after : {"", "html"}) {
                InputPage p("<div id=w>" + std::string(control) + "</div><p>rest</p><script>var n = 0,"
                            "w = document.getElementById('w'), html = w.innerHTML;"
                            "document.addEventListener('" + type + "', function(e) { ++n; w.innerHTML = " +
                            (*after ? after : "''") + "; }, true);"
                            "document.addEventListener('submit', function(e) { e.preventDefault(); }, true);</script>");
                p.send(EventType::MouseMove, 20, 20);
                p.send(EventType::MouseMove, 21, 200);
                p.send(EventType::MouseMove, 40, 20);
                for (int i = 0; i < 2; ++i) {
                    p.send(EventType::MouseDown, 40, 20, 1);
                    p.send(EventType::MouseMove, 60, 20, 1);
                    p.send(EventType::MouseUp, 60, 20);
                }
                for (int i = 0; i < 3; ++i) {
                    p.key(KeyCode::Tab, "Tab");
                    p.text("z");
                    p.key(KeyCode::Backspace, "Backspace");
                    p.key(KeyCode::Down, "ArrowDown");
                    p.key(KeyCode::Space, " ");
                    p.key(KeyCode::Return, "Enter");
                }
                p.b.update();
                p.send(EventType::TouchDown, 30, 20);
                p.send(EventType::TouchMove, 33, 20);
                p.send(EventType::TouchUp, 33, 20);
                InputEvent right{};
                right.type = EventType::MouseDown;
                right.x = right.y = 20;
                right.button = 2;
                p.b.handle_event(right);
                right.type = EventType::MouseUp;
                p.b.handle_event(right);
                p.send(EventType::MouseMove, 21, 200);
                p.b.update();
                fired += p.eval("n") != "0";
                alive = alive && p.eval("document.body.children.length") == "3";
            }
        }
    }
    CHECK(alive);
    CHECK(fired > 300);
}

// HTML 2.1.4 and 4.10.21.3: focus does not stay with what is removed, and a form that is not in the page sends nothing
void test_removed_focus_and_form() {
    InputPage p("<div id=w><form id=f><input id=i name=a></form></div><script>var w = document.getElementById('w'), f = document.getElementById('f'), i = document.getElementById('i'), log = [];"
                "f.addEventListener('submit', () => log.push('submit')); i.focus(); log.push(document.activeElement.id); w.remove(); log.push(document.activeElement.localName);"
                "f.requestSubmit(); f.submit(); document.body.append(w); log.push(document.activeElement.localName); i.focus();"
                "i.onkeydown = e => { log.push(e.key); if (e.key === 'Enter') w.remove(); };</script>");
    CHECK(p.eval("log.join()") == "i,body,body");
    p.key(KeyCode::Return, "Enter");
    p.b.update();
    CHECK(p.eval("log.join()") == "i,body,body,Enter");
}

std::shared_ptr<Image> painted_image(Browser& b) {
    const auto dl = b.page_display_list_snapshot();
    for (const auto& c : dl->cmds)
        if (c.op == DrawOp::Image) return c.image;
    return nullptr;
}

// A frame in a published display list never changes; later drawing shows in the next list.
void test_canvas_frames() {
    InputPage p("<canvas id=c width=40 height=30></canvas><script>var c = document.getElementById('c'), x = c.getContext('2d');"
                "function fill(s) { x.fillStyle = s; x.fillRect(0, 0, 40, 30); } fill('#ff0000');</script>");
    auto frame = [&] { p.b.update(); return painted_image(p.b); };
    auto js = [&](const char* code) { return p.b.js_engine().eval(code); };
    const auto red = frame();
    CHECK(red && red->valid() && red->rgba[0] == 255);
    if (!red) return;
    const auto before = red->rgba;
    const char* draws[] = {"fill('#0000ff')", "x.clearRect(0, 0, 40, 30)", "x.beginPath(); x.rect(0, 0, 40, 30); x.fill()",
                           "x.putImageData(x.createImageData(40, 30), 0, 0)", "fill('#00ff00')", "x.drawImage(c, 5, 5)",
                           "x.fillStyle = '#123456'; x.fillText('MMMM', 2, 20)", "c.width = 20", "fill('#ffffff')"};
    auto last = red;
    for (const char* d : draws) {
        const auto kept = last->rgba;
        js(d);
        const auto now = frame();
        CHECK(now && now != last);
        CHECK(last->rgba == kept);
        if (now) last = now;
    }
    CHECK(red->rgba == before);
    CHECK(last->width == 20 && last->rgba[0] == 255 && last->rgba[1] == 255);
    js("document.body.style.color = 'red'; x.getImageData(0, 0, 1, 1)");
    CHECK(frame() == last);
}

// Boxes are laid out as deep as the stack allows. The page works on without the rest.
void deep_layout(int levels, bool complete = false) {
    InputPage p("<div id=r></div><p id=after>after</p><script>var leaf = document.createElement('p'), e = leaf; leaf.textContent = 'x';"
                "for (var i = 0; i < " + std::to_string(levels) + "; ++i) { var d = document.createElement('div'); d.appendChild(e); e = d; }"
                "var r = document.getElementById('r'); r.appendChild(e);</script>");
    p.b.tick_frame(true, 0.016f);
    std::string out;
    CHECK(p.b.js_engine().eval("leaf.getBoundingClientRect().height > 0", &out));
    CHECK(!complete || out == "true");
    CHECK(p.b.js_engine().eval("leaf.scrollIntoView(); leaf.offsetTop; leaf.click(); r.getBoundingClientRect().width > 0", &out) && out == "true");
    CHECK(p.b.js_engine().eval("document.getElementById('after').getBoundingClientRect().height > 0", &out) && out == "true");
    // From a script that has used up most of the stack itself, then again with all of it
    p.b.js_engine().eval("function f(n) { try { return f(n + 1); } catch (e) { return r.getBoundingClientRect().width; } }"
                         "leaf.textContent = 'y'; f(0)");
    p.send(EventType::MouseMove, 5, 5);
    p.b.click_at(5, 5);
    p.b.update();
    p.b.tick_frame(true, 0.016f);
    CHECK(p.b.js_engine().eval("leaf.getBoundingClientRect().height > 0", &out) && (!complete || out == "true"));
    CHECK(p.b.js_engine().eval("r.innerHTML = '<svg id=s width=20 height=20>' + '<g>'.repeat(5000) + '<rect width=9 height=9 />'; 1"));
    p.b.update();
    p.b.tick_frame(true, 0.016f);
}

// Reads in a frame which is too deep for any stack do not lay it out again and again.
void test_deep_frame_reads() {
    InputPage p("<iframe id=f srcdoc='<!doctype html><body><div id=r></div><p id=q>q</p>'></iframe>");
    CHECK(p.eval("var fd = document.getElementById('f').contentDocument, leaf = fd.createElement('p'), e = leaf; leaf.textContent = 'x';"
                 "for (var i = 0; i < 50000; ++i) { var d = fd.createElement('div'); d.appendChild(e); e = d; }"
                 "fd.getElementById('r').appendChild(e); var q = fd.getElementById('q'); q.nodeName") == "P");
    const std::string read = "for (var i = 0; i < N; ++i) q.getBoundingClientRect().height; q.getBoundingClientRect().height > 0";
    auto ms = [&](const char* n) {
        const std::clock_t t0 = std::clock();
        CHECK(p.eval(std::string(read).replace(read.find('N'), 1, n)) == "true");
        return cpu_ms_since(t0);
    };
    const double first = ms("1"), many = ms("100");
    CHECK(many < first * 10 + 20);
    p.b.update();
    p.b.tick_frame(true, 0.016f);
    CHECK(ms("100") < first * 10 + 20);
}

void test_deep_layout() {
    auto all = [] {
        deep_layout(1000, true);
        deep_layout(5000);
        deep_layout(50000);
    };
    all();
    std::thread(all).join();
}

// The same on the real engine thread, with its own stack, while this thread draws
void test_deep_layout_on_engine_thread() {
#ifndef BRWSR_KRNL
    for (const char* levels : {"1000", "5000", "50000"}) {
        AsyncBrowserHost host(320, 200);
        host.navigate("data:text/html,<title>start</title><p id=q>q</p><div id=r></div><script>"
                      "var leaf = document.createElement('p'), e = leaf; leaf.textContent = 'x';"
                      "for (var i = 0; i < " + std::string(levels) + "; ++i) { var d = document.createElement('div'); d.appendChild(e); e = d; }"
                      "document.getElementById('r').appendChild(e);"
                      "setTimeout(function() { requestAnimationFrame(function() {"
                      " document.title = ['done', leaf.getBoundingClientRect().height > 0, e.getBoundingClientRect().width > 0].join(' ');"
                      " document.getElementById('q').textContent = 'done'; }); }, 1)</script>");
        std::string title;
        // Generous for a sanitizer build on a loaded machine; ends as soon as the page is done
        for (int i = 0; i < 24000 && title.rfind("done", 0) != 0; ++i) {
            if (host.tick_compositor(false, 1.0f / 60.0f)) host.render_software();
            title = host.window_title();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (int i = 0; i < 20; ++i) {
            InputEvent ev{};
            ev.type = EventType::MouseMove;
            ev.x = 5 + i;
            ev.y = 120;
            host.handle_event(ev);
            host.tick_compositor(false, 1.0f / 60.0f);
            host.render_software();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        host.shutdown();
        const bool complete = title.rfind("done true true", 0) == 0;
        CHECK(complete || (levels != std::string_view("1000") && title.rfind("done false true", 0) == 0));
    }
#endif
}

// Errors that scripts throw into a call of the host stay in the page; none of them ends the process.
void test_errors_in_host_calls() {
    const struct { const char* script; const char* n; } cases[] = {
        {"Object.defineProperty(window, 'onpointermove', {get() { ++n; throw 1; }})", "false"}, // is no handler
        {"Object.defineProperty(document, 'onmousemove', {get() { ++n; throw 2; }})", "false"},
        {"Object.defineProperty(Event.prototype, 'view', {set() { ++n; throw 3; }}); onmousemove = onkeydown = function() {}", "false"}, // not asked
        {"Object.defineProperty(visualViewport, 'scale', {get() { ++n; throw 4; }})", "false"},
        {"onmousemove = function() { ++n; throw 5; }", "true"},
    };
    for (const auto& c : cases) {
        InputPage p("<p id=q tabindex=0>q</p><input id=i><script>var n = 0; " + std::string(c.script) + "</script>");
        p.send(EventType::MouseMove, 5, 5);
        p.send(EventType::MouseMove, 9, 9);
        p.b.click_at(5, 5);
        InputEvent key{};
        key.type = EventType::KeyDown;
        key.key = KeyCode::Tab;
        p.b.handle_event(key);
        p.b.js_engine().sync_visual_viewport(1, 1, 2, 2, 100, 100, 2);
        p.b.js_engine().dispatch_window_event("resize");
        CHECK(p.eval("n > 0") == c.n);
        CHECK(p.eval("document.title = 'on'; document.title") == "on");
    }
}

// The time limit of one script does not stay for what runs after it. Building a tree from the inside is linear.
void test_time_limit_ends_with_script() {
    InputPage p("<p id=q>q</p><script>var moves = 0; onpointermove = function() { ++moves; }; while (true) {}</script>", 500.0);
    p.send(EventType::MouseMove, 5, 5);
    p.send(EventType::MouseMove, 9, 9);
    CHECK(p.eval("moves > 0") == "true");
    auto ms = [&](const char* n) {
        const std::clock_t t0 = std::clock();
        CHECK(p.eval("var e = document.createElement('p'); for (var i = 0; i < " + std::string(n) +
                     "; ++i) { var d = document.createElement('div'); d.appendChild(e); e = d; } e.nodeName") == "DIV");
        return cpu_ms_since(t0);
    };
    const double small = ms("5000"), large = ms("50000");
    CHECK(large < small * 40 + 100);
}

// The window follows changes of the page that need no new display list, and an idle page publishes nothing.
void test_window_state_on_engine_thread() {
#ifndef BRWSR_KRNL
    AsyncBrowserHost host(400, 300);
    auto wait = [&](int ms, auto&& done) {
        for (int i = 0; i < ms && !done(); i += 5) {
            host.tick_compositor(false, 0.005f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return done();
    };
    host.navigate("data:text/html,<title>one</title><p>text</p><script>window.n = 0; setInterval(function() { ++n }, 10);"
                  "document.addEventListener('keydown', function() { setTimeout(function() { document.title = 'two' }, 30) })</script>");
    auto title_is = [&](const char* t) { return host.window_title().compare(0, 3, t) == 0; };
    CHECK(wait(8000, [&]() { const auto s = host.latest_snapshot(); return title_is("one") && s && !s->loading; }));
    wait(300, []() { return false; });
    const uint64_t idle = host.published_snapshots();
    const auto before = host.latest_snapshot();
    wait(400, []() { return false; });
    CHECK(host.published_snapshots() == idle); // about 40 timer ticks

    InputEvent key{};
    key.type = EventType::KeyDown;
    key.key = KeyCode::Tab;
    key.key_name = "Tab";
    host.handle_event(key);
    CHECK(wait(4000, [&]() { return title_is("two"); }));
    const auto after = host.latest_snapshot();
    CHECK(after->dl && before->dl && after->dl->generation == before->dl->generation);
    CHECK(before->tab_titles && before->tab_titles->size() == 1 && before->tab_titles->front() == "one");
    CHECK(after->tab_titles && after->tab_titles->size() == 1 && after->tab_titles->front() == "two");
    CHECK(after->bookmarks == before->bookmarks && after->recent_history == before->recent_history);

    // The view follows a link to a place in the page
    host.navigate("data:text/html,<title>one</title><style>body{margin:0}a{display:block;width:200px;height:40px}p{height:3000px}</style><a href='%23b'>x</a><p></p><div id=b>b</div><p></p>");
    CHECK(wait(8000, [&]() { const auto s = host.latest_snapshot(); return title_is("one") && s && !s->loading && s->content_h > 5000; }));
    InputEvent ev{};
    ev.x = 20;
    ev.y = static_cast<int>(Browser::kChromeHeight) + 20;
    for (EventType type : {EventType::MouseDown, EventType::MouseUp}) {
        ev.type = type;
        host.handle_event(ev);
    }
    CHECK(wait(4000, [&]() { return host.scroll_y() > 3000.0f; }));
    wait(200, []() { return false; });
    CHECK(host.scroll_y() > 3000.0f && host.scroll_y() < 3200.0f);
#endif
}

// A link to a place in the page scrolls there. The page stays, and the address follows, as it does for pushState().
void test_fragment_navigation() {
    const std::string page = "<html><head><style>body{margin:0}a{display:block;width:200px;height:40px}p{margin:0;height:2000px}:target{color:#f00}</style></head>"
        "<body><a id=l href='#%C3%A4'>x</a><a href='#' onclick='++clicks'>y</a><a href='sub#q'>z</a><p>text</p><div id='ä'>place</div><p>text</p>"
        "<script>window.clicks = 0; window.log = ''; addEventListener('hashchange', function(e) { log += e.oldURL + '>' + e.newURL + ' ' });"
        "window.hashes = 0; onhashchange = function() { ++hashes }</script></body></html>";
    const std::string at = "http://127.0.0.1:1/dir/page";
    Browser b(400, 300, true);
    b.load_html(page, Url::parse(at));
    b.update();
    auto eval = [&](const char* code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    auto click = [&](int y) {
        b.click_at(20, static_cast<int>(b.chrome_height()) + y);
        b.tick_frame(true, 0.016f);
        b.update();
    };
    const Document* doc = b.document();
    eval("document.title = 'kept'");
    CHECK(eval("location.hash = ''; location.href") == at && !b.can_go_back()); // without a fragment there is nothing to empty
    click(20);
    CHECK(b.document() == doc && b.document()->title() == "kept");
    CHECK(b.current_url().str() == at + "#%C3%A4" && eval("location.href") == at + "#%C3%A4");
    CHECK(eval("log") == at + ">" + at + "#%C3%A4 " && eval("hashes") == "1");
    CHECK(b.scroll_y() == 2120.0f && b.can_go_back());
    b.go_back();
    b.update();
    CHECK(b.document()->title() == "kept" && b.current_url().str() == at && b.scroll_y() == 0.0f && b.can_go_forward());
    b.go_forward();
    b.update();
    CHECK(b.document()->title() == "kept" && b.scroll_y() == 2120.0f);
    b.set_scroll_y(0.0f);
    click(60);
    CHECK(eval("clicks") == "1" && b.document()->title() == "kept" && eval("location.hash") == "");
    eval("location.hash = 'ä'");
    b.update();
    CHECK(b.scroll_y() == 2120.0f);
    b.set_scroll_y(0.0f);
    b.tick_frame(true, 0.016f); // hashchange is a task of its own
    eval("log = ''; location.hash = 'ä'"); // the same one is no navigation, but a link to it is
    b.update();
    CHECK(b.scroll_y() == 0.0f);
    click(20);
    b.update();
    CHECK(b.scroll_y() == 2120.0f && eval("log") == "");

    // The address of pushState() is what links and the address bar go by; it moves nothing
    b.set_scroll_y(0.0f);
    eval("history.pushState(1, '', '../other/#ä'); log = ''");
    b.update();
    CHECK(eval("document.querySelectorAll('a')[2].href") == "http://127.0.0.1:1/other/sub#q");
    CHECK(b.current_url().path == "/other/" && b.scroll_y() == 0.0f && eval("log") == "");
    CHECK(eval("try { history.pushState(2, '', 'http://127.0.0.2:1/'); 'no error' } catch (e) { e.name + history.state }") == "SecurityError1");
    CHECK(b.current_url().host == "127.0.0.1");
    eval("history.replaceState(3, '', '/third')");
    CHECK(b.current_url().path == "/third" && b.document() == doc);

    // A line break is not part of an address
    eval("history.replaceState(0, '', '/dir/page'); document.querySelector('a').setAttribute('href', '#\\n\"\\\\q'); log = ''");
    b.update();
    b.set_scroll_y(0.0f);
    click(20);
    CHECK(b.document() == doc && eval("log !== '' && location.hash.indexOf('\\n') < 0") == "true");

    // A link in a frame does not scroll the page
    for (const char* frame : {"srcdoc=\"<body style='margin:0'><a style='display:block;height:40px' href='#b'>x</a>\"",
                              "src=\"data:text/html,<body style='margin:0'><a style='display:block;height:40px' href='http://127.0.0.1:1/dir/page%23b' onclick='this.title=1'>x</a>\""}) {
        Browser f(400, 300, true);
        f.load_html("<html><body style='margin:0'><iframe style='border:0;width:300px;height:100px' " + std::string(frame) + "></iframe><p style='height:2000px'></p><div id=b>b</div><p style='height:2000px'></p></body></html>", Url::parse(at));
        f.tick_frame(true, 0.016f);
        f.update();
        f.click_at(20, static_cast<int>(f.chrome_height()) + 20);
        f.update();
        CHECK(f.scroll_y() == 0.0f);
    }

    // An address with a fragment opens there
    Browser c(400, 300, true);
    c.load_html(page, Url::parse(at + "#%C3%A4"));
    c.update();
    CHECK(c.scroll_y() == 2120.0f);
}

// A link to a place in a frame's own document scrolls the frame: no load, and nothing happens to the page.
void test_frame_fragment_navigation() {
    const std::string at = "http://127.0.0.1:1/dir/page";
    for (const char* sandbox : {"", "sandbox", "sandbox='allow-scripts allow-same-origin'"}) {
        const bool scripts = !*sandbox || std::string_view(sandbox).find("allow-scripts") != std::string_view::npos;
        Browser b(400, 300, true);
        b.load_html("<html><body style='margin:0'><iframe id=f style='border:0;width:300px;height:100px' " + std::string(sandbox) +
                    " srcdoc=\"<html><head><style>body{margin:0}a,p,div{margin:0;display:block;height:40px}p{height:1000px}</style></head><body>"
                    "<a href='#b'>x</a><p></p><div id=b style='background:#f00'></div><a id=up href='#'>up</a><a href='#b' target=_top>top</a><p></p>"
                    "<script>window.log='';addEventListener('hashchange',e=>{window.log+=e.oldURL.split('#')[1]+'>'+e.newURL.split('#')[1]+' '});"
                    "addEventListener('scroll',()=>{window.log+='scroll'+window.scrollY+' '});document.addEventListener('mousedown',e=>{window.log+='at'+e.clientY+','+e.pageY+' '})</script></body></html>\"></iframe>"
                    "<p style='height:2000px'></p><div id=b>b</div><p style='height:2000px'></p></body></html>", Url::parse(at));
        b.tick_frame(true, 0.016f);
        b.update();
        auto eval = [&](const char* code) {
            std::string r, e;
            return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
        };
        auto click = [&](int y) {
            b.click_at(20, static_cast<int>(b.chrome_height()) + y);
            b.tick_frame(true, 0.016f);
            b.update();
            b.update();
        };
        const Node* frame = b.document()->get_element_by_id("f");
        const Document* doc = frame->iframe_doc.get();
        auto at_x250 = [&](int y, size_t channel) {
            SoftwareRenderer r;
            FontEngine fonts;
            r.resize(300, 150);
            r.render(*frame->iframe_doc->shown, fonts);
            return r.pixels()[static_cast<size_t>(y * 300 + 250) * 4u + channel];
        };
        auto pixel = [&](int y) { return at_x250(y, 1); };
        auto still = [&]() { return frame->iframe_doc.get() == doc && b.current_url().str() == at && !b.can_go_back(); };
        eval("var w = document.getElementById('f').contentWindow, d = w && w.document");
        click(20);
        CHECK(still() && doc->url_hash == "b" && b.scroll_y() == 0.0f);
        CHECK(pixel(20) == 0 && at_x250(20, 0) == 255); // #b is at the top now
        if (scripts) {
            CHECK(eval("w.location.hash + ' ' + w.scrollY + ' ' + d.getElementById('b').getBoundingClientRect().top") == "#b 1040 0");
            CHECK(eval("w.log").find("undefined>b") != std::string::npos && eval("w.log").find("scroll1040") != std::string::npos);
        }
        click(60); // hits what is shown there
        CHECK(still() && doc->url_hash.empty() && b.scroll_y() == 0.0f);
        if (scripts) CHECK(eval("w.log").find("at60,1100") != std::string::npos);
        if (scripts) CHECK(eval("w.scrollY + ' ' + d.getElementById('b').getBoundingClientRect().top") == "0 1040");
        click(20);
        click(90); // target=_top: the same address is a place in the page
        const bool top = !*sandbox;
        CHECK(frame->iframe_doc.get() == doc && (top ? b.scroll_y() > 2000.0f : b.scroll_y() == 0.0f) && b.current_url().str() == at + (top ? "#b" : ""));
    }
}

void test_document_scroll_reset() {
    Browser b(400, 300, true);
    const std::string html = "<body style='margin:0'><div style='height:2000px'></div>"
                             "<div id=target style='height:2000px'></div>";
    const std::string page = "data:text/html," + html;
    CHECK(b.navigate(page));
    b.set_scroll_y(768);
    const auto before = b.scroll_requests();
    // Loading notifications can reach the window before the new document does.
    bool saw_old_view = false;
    b.set_progress_callback([&](float, bool painted) {
        if (!painted && b.scroll_y() == 768) saw_old_view = true;
    });
    CHECK(b.navigate(page + "<p>next</p>"));
    CHECK(saw_old_view && b.scroll_requests() != before && b.scroll_y() == 0);
    b.set_scroll_y(320);
    b.go_back();
    CHECK(b.scroll_y() == 768);
    b.go_forward();
    CHECK(b.scroll_y() == 320);
    CHECK(b.load_html(html, Url::parse("https://example.test/page#target")));
    CHECK(b.scroll_y() == 2000);
}

#ifndef BRWSR_KRNL
// Going to a place of the document: popstate at once, hashchange in a task. The answers are those of Chromium,
// but for history.state after going to the same place: it keeps the state, by HTML 7.4.2.3.3 the new entry has none
void test_place_events() {
    PageServer server(R"HTML(<!doctype html><body style="height:5000px"><a id=l href="#link">l</a><script>
var out = [];
const watch = (w, n) => { for (const t of ['popstate', 'hashchange']) w.addEventListener(t, (e) => out.push(n + ' ' + t + ' ' + ('state' in e ? JSON.stringify(e.state) : e.oldURL.split('/').pop() + '>' + e.newURL.split('/').pop()) + ' ' + w.history.length + w.location.hash + ' ' + JSON.stringify(w.history.state) + ' ' + e.isTrusted + e.bubbles)); };
const act = (n, f) => new Promise((r) => { out.push('- ' + n); f(); out.push('done'); Promise.resolve().then(() => out.push('micro')); setTimeout(r, 80); });
onload = async () => {
  await new Promise((r) => setTimeout(r, 100));
  watch(window, 'page');
  await act('hash', () => { history.replaceState(1, ''); location.hash = 'a'; });
  await act('same hash', () => { history.replaceState(2, ''); location.hash = 'a'; });
  await act('same href', () => { location.href = '#a'; });
  await act('replace', () => { history.replaceState(3, ''); location.replace('#b'); });
  await act('two', () => { location.hash = 'c'; location.hash = 'd'; });
  await act('link', () => l.click());
  await act('link again', () => { history.replaceState(4, ''); l.click(); });
  await act('push', () => history.pushState(5, '', '#p'));
  await act('empty', () => { location.hash = ''; });
  out.push('end');
};
</script></body>)HTML");
    Browser b(400, 300, true);
    CHECK(b.navigate("http://127.0.0.1:" + server.port + "/place.html"));
    const auto eval = [&](const char* code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (eval("out[out.length - 1]") != "end" && std::chrono::steady_clock::now() < end) { b.tick_frame(true, 0.016f); b.update(); }
    const std::string got = eval("out.join('\\n')"), want = R"LOG(- hash
page popstate null 2#a null truefalse
done
micro
page hashchange place.html>place.html#a 2#a null truefalse
- same hash
done
micro
- same href
page popstate null 2#a null truefalse
done
micro
- replace
page popstate null 2#b null truefalse
done
micro
page hashchange place.html#a>place.html#b 2#b null truefalse
- two
page popstate null 3#c null truefalse
page popstate null 4#d null truefalse
done
micro
page hashchange place.html#b>place.html#c 4#d null truefalse
page hashchange place.html#c>place.html#d 4#d null truefalse
- link
page popstate null 5#link null truefalse
done
micro
page hashchange place.html#d>place.html#link 5#link null truefalse
- link again
page popstate null 5#link null truefalse
done
micro
- push
done
micro
- empty
page popstate null 7 null truefalse
done
micro
page hashchange place.html#p>place.html# 7 null truefalse
end)LOG";
    CHECK(got == want);
    if (got != want) std::printf("  %s\n", got.c_str());
}

// Entries of the Navigation API over several documents: what each of them sees when it begins, its activation and the states. The answers are those of Chromium
void test_navigation_documents() {
    PageServer server(R"HTML(<!doctype html><title>n</title><body><script>
addEventListener('unload', () => {}); // never kept as it is
var out = JSON.parse(sessionStorage.out || '[]'); const ids = JSON.parse(sessionStorage.ids || '[]'), step = +(sessionStorage.step || 0);
const log = (...a) => out.push(step + ' ' + a.map((v) => v === undefined ? 'undefined' : typeof v === 'string' ? v : JSON.stringify(v)).join(' '));
const no = (s) => { if (s === '') return '""'; if (!ids.includes(s)) ids.push(s); return ids.indexOf(s); };
const E = (e) => e === null ? 'null' : e === undefined ? 'undefined' : [e.url && e.url.split('/').pop(), 'k' + no(e.key), 'i' + no(e.id), e.index, e.sameDocument, JSON.stringify(e.getState())].join(',');
const all = () => navigation.entries().map(E).join(' | ') + ' @' + (navigation.currentEntry ? navigation.currentEntry.index : 'none');
navigation.onnavigate = (e) => log('navigate', e.navigationType, E(e.destination), 'can', e.canIntercept, e.cancelable, 'hash', e.hashChange, 'info', e.info);
navigation.oncurrententrychange = (e) => log('change', e.navigationType); navigation.onnavigatesuccess = () => log('success'); navigation.onnavigateerror = (e) => log('error', e.error.name);
addEventListener('pageshow', () => log('pageshow')); addEventListener('popstate', () => log('popstate')); addEventListener('pagehide', () => { log('pagehide', all()); save(); });
const save = () => { sessionStorage.out = JSON.stringify(out); sessionStorage.ids = JSON.stringify(ids); };
const next = (f) => { sessionStorage.step = step + 1; f(); save(); };
{ const a = navigation.activation; log('parsing', all(), a && a.navigationType, a && E(a.from), a && E(a.entry)); }
onload = () => setTimeout(() => {
  log('loaded', all(), navigation.activation.entry === navigation.currentEntry, navigation.transition);
  if (step === 0) { navigation.updateCurrentEntry({ state: 'first' }); next(() => { navigation.navigate('nx.html?1', { state: 's1', info: 'i' }).committed.then(() => log('never'), (e) => log('no', e.name)); }); }
  if (step === 1) { location.hash = 'h'; setTimeout(() => next(() => { location.href = 'nx.html?2'; }), 60); }
  if (step === 2) next(() => navigation.back());
  if (step === 3) next(() => navigation.traverseTo(navigation.entries()[0].key));
  if (step === 4) next(() => navigation.reload({ state: 'again' }));
  if (step === 5) next(() => location.reload());
  if (step === 6) next(() => navigation.navigate('nx.html?6', { history: 'replace', state: { r: 1 } }));
  if (step === 7) next(() => location.replace('nx.html?7'));
  if (step === 8) sessionStorage.done = out.join('\n');
}, 60);
</script></body>)HTML");
    Browser b(400, 300, true);
    CHECK(b.navigate("http://127.0.0.1:" + server.port + "/nx.html"));
    const auto eval = [&](const char* code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (eval("sessionStorage.done ? 'end' : ''") != "end" && std::chrono::steady_clock::now() < end) { b.tick_frame(true, 0.016f); b.update(); }
    const std::string got = eval("sessionStorage.done || out.join('\\n')"), want = R"LOG(0 parsing nx.html,k0,i1,0,true, @0 push null nx.html,k0,i1,0,true,
0 pageshow
0 loaded nx.html,k0,i1,0,true, @0 true null
0 change null
0 navigate push nx.html?1,k"",i"",-1,false,"s1" can true true hash false info i
0 pagehide nx.html,k0,i1,0,true,"first" @0
1 parsing nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,true, @1 push nx.html,k0,i1,0,false,"first" nx.html?1,k2,i3,1,true,
1 pageshow
1 loaded nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,true, @1 true null
1 navigate push nx.html?1#h,k"",i"",-1,true, can true true hash true info undefined
1 change push
1 popstate
1 success
1 navigate push nx.html?2,k"",i"",-1,false, can true true hash false info undefined
1 pagehide nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,true, | nx.html?1#h,k4,i5,2,true, @2
2 parsing nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,true, @3 push nx.html?1#h,k4,i5,2,false, nx.html?2,k6,i7,3,true,
2 pageshow
2 loaded nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,true, @3 true null
2 navigate traverse nx.html?1#h,k4,i5,2,false, can false false hash false info undefined
2 pagehide nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,true, @3
3 parsing nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,true, | nx.html?1#h,k4,i5,2,true, | nx.html?2,k6,i7,3,false, @2 traverse nx.html?2,k6,i7,3,false, nx.html?1#h,k4,i5,2,true,
3 pageshow
3 loaded nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,true, | nx.html?1#h,k4,i5,2,true, | nx.html?2,k6,i7,3,false, @2 true null
3 navigate traverse nx.html,k0,i1,0,false,"first" can false false hash false info undefined
3 pagehide nx.html,k0,i1,0,false,"first" | nx.html?1,k2,i3,1,true, | nx.html?1#h,k4,i5,2,true, | nx.html?2,k6,i7,3,false, @2
4 parsing nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 traverse nx.html?1#h,k4,i5,2,false, nx.html,k0,i1,0,true,"first"
4 pageshow
4 loaded nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 true null
4 navigate reload nx.html,k"",i"",-1,false,"again" can true true hash false info undefined
4 pagehide nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0
5 parsing nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 reload nx.html,k0,i1,0,true,"first" nx.html,k0,i1,0,true,"first"
5 pageshow
5 loaded nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 true null
5 navigate reload nx.html,k"",i"",-1,false,"first" can true true hash false info undefined
5 pagehide nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0
6 parsing nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 reload nx.html,k0,i1,0,true,"first" nx.html,k0,i1,0,true,"first"
6 pageshow
6 loaded nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 true null
6 navigate replace nx.html?6,k"",i"",-1,false,{"r":1} can true true hash false info undefined
6 pagehide nx.html,k0,i1,0,true,"first" | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0
7 parsing nx.html?6,k0,i8,0,true, | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 replace nx.html,k0,i1,-1,false,"first" nx.html?6,k0,i8,0,true,
7 pageshow
7 loaded nx.html?6,k0,i8,0,true, | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 true null
7 navigate replace nx.html?7,k"",i"",-1,false, can true true hash false info undefined
7 pagehide nx.html?6,k0,i8,0,true, | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0
8 parsing nx.html?7,k0,i9,0,true, | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 replace nx.html?6,k0,i8,-1,false, nx.html?7,k0,i9,0,true,
8 pageshow
8 loaded nx.html?7,k0,i9,0,true, | nx.html?1,k2,i3,1,false, | nx.html?1#h,k4,i5,2,false, | nx.html?2,k6,i7,3,false, @0 true null)LOG";
    CHECK(got == want);
    if (got != want) std::printf("  %s\n", got.c_str());
}

// Location and forms replace the entry of a page that is not loaded yet, else "back" leads to an address that sends on again (HTML 7.2.4,
// 4.10.22.3). The lengths are those of Chromium, but for navigation.navigate(): by the standard it adds an entry
void test_navigation_while_loading() {
    PageServer server(R"HTML(<!doctype html><body><script>
var out = JSON.parse(sessionStorage.out || '[]'), step = +(sessionStorage.step || 0);
const log = (...a) => { out.push(a.join(' ')); sessionStorage.out = JSON.stringify(out); }, next = (f) => { sessionStorage.step = step + 1; f(); };
const len = () => history.length - (sessionStorage.base || 0);
if (!step) sessionStorage.base = history.length;
log(step, 'at', location.search + location.hash, len());
const go = (n) => 'lr.html?' + n;
// 0-5: while the page is parsed
if (step === 0) next(() => { location.href = go(1); });
if (step === 1) next(() => { location.assign(go(2)); });
if (step === 2) { location.hash = 'h'; log('hash', len(), location.hash); location.href = '#i'; log('href', len()); history.pushState(1, '', '#p'); log('push', len()); navigation.navigate('#n'); log('nav', len()); const a = document.createElement('a'); a.href = '#l'; document.body.append(a); a.click(); log('link', len(), location.hash); next(() => { const a = document.createElement('a'); a.href = go(3); document.body.append(a); a.click(); }); }
if (step === 3) next(() => { const f = document.createElement('form'); f.action = 'lr.html'; f.innerHTML = '<input name=4>'; document.body.append(f); f.submit(); });
if (step === 4) next(() => { window.open(go(5), '_self'); });
if (step === 5) next(() => { navigation.navigate(go(6)); });
if (step === 6) document.addEventListener('DOMContentLoaded', () => next(() => { location.href = go(7); }));
if (step === 7) addEventListener('load', () => next(() => { location.href = go(8); }));
if (step === 8) addEventListener('pageshow', () => next(() => { location.href = go(9); }));
if (step === 9) addEventListener('load', () => setTimeout(() => next(() => { location.href = go(10); }), 0));
if (step === 10) addEventListener('load', () => setTimeout(() => next(() => { location.hash = 'z'; log('late hash', len()); location.href = go(11); }), 300));
if (step === 11) { log('end'); sessionStorage.done = out.join('\n'); }
</script></body>)HTML");
    Browser b(400, 300, true);
    CHECK(b.navigate("http://127.0.0.1:" + server.port + "/lr.html"));
    const auto eval = [&](const char* code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (eval("sessionStorage.done ? 'end' : ''") != "end" && std::chrono::steady_clock::now() < end) { b.tick_frame(true, 0.016f); b.update(); }
    const std::string got = eval("sessionStorage.done || out.join('\\n')"), want = R"LOG(0 at  0
1 at ?1 0
2 at ?2 0
hash 0 #h
href 0
push 1
nav 2
link 3 #l
3 at ?3 4
4 at ?4= 4
5 at ?5 5
6 at ?6 6
7 at ?7 6
8 at ?8 6
9 at ?9 6
10 at ?10 7
late hash 8
11 at ?11 9
end)LOG";
    CHECK(got == want);
    if (got != want) std::printf("  %s\n", got.c_str());
}

// What an entry of the history keeps, when its document is loaded again too. The answers are those of Chromium
void test_history_entries() {
    PageServer server(R"HTML(<!doctype html><body style="height:5000px"><script>
var out = JSON.parse(sessionStorage.out || '[]');
addEventListener('unload', () => {}); // never kept as it is
const step = +(sessionStorage.step || 0), t = (n, v) => out.push(step + ' ' + n + ' ' + (v === undefined ? 'undefined' : JSON.stringify(v)));
const next = (f) => { sessionStorage.out = JSON.stringify(out); sessionStorage.step = step + 1; setTimeout(f, 150); };
const show = () => { const s = history.state; t('state', s && s.d instanceof Date ? ['date', +s.d, [...s.m]] : s); t('same', history.state === s); t('scroll', [history.length, history.scrollRestoration, location.pathname + location.search + location.hash]); };
onload = () => setTimeout(() => {
  t('kind', performance.getEntriesByType('navigation')[0].type); show();
  if (step === 0) { const o = { a: 1 }; history.replaceState(o, ''); t('copied', history.state === o); history.scrollRestoration = 'manual'; history.pushState({ d: new Date(5), m: new Map([[1, 2]]) }, '', '?p'); show(); next(() => location.href = 'hs.html?two'); }
  if (step === 1) { history.replaceState('two', ''); next(() => history.back()); }
  if (step === 2) next(() => location.reload());
  if (step === 3) { onpopstate = (e) => { onpopstate = null; t('pop', [e.state, location.search]); show(); next(() => location.href = 'hs.html?four'); }; history.go(-1); }
  if (step === 4) { onpopstate = (e) => { onpopstate = null; t('pop', [e.state, location.search]); }; location.hash = 'x'; show(); history.scrollRestoration = 'auto'; setTimeout(() => { history.back(); setTimeout(() => { show(); next(() => location.replace('hs.html?replaced')); }, 150); }, 50); }
  if (step === 5) { next(() => location.href = location.href); }
  if (step === 6) { history.replaceState(8, ''); scrollTo(0, 900); next(() => location.reload()); }
  if (step === 7) { setTimeout(() => { t('y', scrollY); history.scrollRestoration = 'manual'; next(() => location.reload()); }, 300); }
  if (step === 8) setTimeout(() => { t('y', scrollY); out.push('end'); sessionStorage.clear(); }, 300);
}, 50);
</script></body>
)HTML");
    Browser b(400, 300, true);
    CHECK(b.navigate("http://127.0.0.1:" + server.port + "/hs.html"));
    const auto eval = [&](const char* code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (eval("out[out.length - 1]") != "end" && std::chrono::steady_clock::now() < end) { b.tick_frame(true, 0.016f); b.update(); }
    const std::string got = eval("out.join('\\n')"), want = R"LOG(0 kind "navigate"
0 state null
0 same true
0 scroll [1,"auto","/hs.html"]
0 copied false
0 state ["date",5,[[1,2]]]
0 same true
0 scroll [2,"manual","/hs.html?p"]
1 kind "navigate"
1 state null
1 same true
1 scroll [3,"auto","/hs.html?two"]
2 kind "back_forward"
2 state ["date",5,[[1,2]]]
2 same true
2 scroll [3,"manual","/hs.html?p"]
3 kind "reload"
3 state ["date",5,[[1,2]]]
3 same true
3 scroll [3,"manual","/hs.html?p"]
3 pop [{"a":1},""]
3 state {"a":1}
3 same true
3 scroll [3,"manual","/hs.html"]
4 kind "navigate"
4 state null
4 same true
4 scroll [2,"auto","/hs.html?four"]
4 pop [null,"?four"]
4 state null
4 same true
4 scroll [3,"auto","/hs.html?four#x"]
4 state null
4 same true
4 scroll [3,"auto","/hs.html?four"]
5 kind "navigate"
5 state null
5 same true
5 scroll [3,"auto","/hs.html?replaced"]
6 kind "navigate"
6 state null
6 same true
6 scroll [3,"auto","/hs.html?replaced"]
7 kind "reload"
7 state 8
7 same true
7 scroll [3,"auto","/hs.html?replaced"]
7 y 900
8 kind "reload"
8 state 8
8 same true
8 scroll [3,"manual","/hs.html?replaced"]
8 y 0
end)LOG";
    CHECK(got == want);
    if (got != want) std::printf("  %s\n", got.c_str());
}
#endif

// history.back(), forward() and go() of a page: popstate inside the document, a load across documents.
void test_history_traversal() {
    Browser b(400, 300, true);
    auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    auto run = [&](const std::string& code) { // the state right after the call, and after the browser did its work
        const std::string at_once = eval(code + "; log");
        for (int i = 0; i < 3; ++i) { b.tick_frame(true, 0.016f); b.update(); }
        return at_once;
    };
    const std::string log = "var log = ''; onpopstate = function(e) { log += 'on' + JSON.stringify(e.state) + ' ' };"
        "addEventListener('popstate', function(e) { log += 'pop' + JSON.stringify(e.state) + location.pathname + location.hash + ' ' });"
        "addEventListener('hashchange', function(e) { log += 'hash ' });";
    const std::string page = "<html><body style='margin:0'><p style='height:3000px'></p><div id=x>x</div><p style='height:3000px'></p><script>" + log;
    b.load_html(page + "</script></body></html>", Url::parse("http://127.0.0.1:1/a"));
    b.update();
    CHECK(eval("history.length + ' ' + history.state") == "1 null");
    eval("var s = {n: 1}; history.replaceState(s, ''); s.n = 2; history.pushState({n: 3}, '', '/b'); history.pushState(null, '', '/c#x'); history.pushState('d', '')");
    CHECK(eval("history.length + ' ' + history.state + ' ' + location.pathname + location.hash") == "4 d /c#x");
    b.set_scroll_y(500.0f);
    CHECK(run("history.back()") == "");
    CHECK(eval("log") == "onnull popnull/c#x " && b.can_go_forward());
    CHECK(run("log = ''; history.back()") == "" && eval("log") == "on{\"n\":3} pop{\"n\":3}/b hash ");
    CHECK(b.current_url().str() == "http://127.0.0.1:1/b" && b.document()->url_hash.empty());
    CHECK(run("log = ''; history.back()") == "" && eval("log") == "on{\"n\":1} pop{\"n\":1}/a " && eval("history.length") == "4");
    CHECK(run("log = ''; history.back(); history.go(-7)") == "" && eval("log") == "" && !b.can_go_back());
    CHECK(run("log = ''; history.back(); history.forward()") == "" && eval("log") == "on{\"n\":3} pop{\"n\":3}/b " && run("history.back()") != "?");
    CHECK(run("log = ''; history.go(3)") == "" && eval("log") == "on\"d\" pop\"d\"/c#x hash " && b.scroll_y() == 500.0f);
    CHECK(run("log = ''; history.back(); history.back()") == "" && eval("location.pathname") == "/b");
    b.go_back(); // the browser's own button does the same
    CHECK(eval("location.pathname + history.state.n") == "/a1");
    eval("history.pushState(0, '', '/e')");
    CHECK(eval("history.length") == "2" && !b.can_go_forward());
    CHECK(eval("try { history.pushState(function() {}, ''); 'no error' } catch (e) { e.name + history.length }") == "DataCloneError2");

    // The rest of the scripts runs when one goes back within the document
    Browser c(400, 300, true);
    c.load_html(page + "history.pushState(1, '', '/f'); history.back()</script><script>var second = 1</script></body></html>", Url::parse("http://127.0.0.1:1/a"));
    for (int i = 0; i < 3; ++i) { c.tick_frame(true, 0.016f); c.update(); }
    std::string r;
    CHECK(c.js_engine().eval("second + location.pathname + ' ' + log", &r) && r == "1/a onnull popnull/a ");

#ifndef BRWSR_KRNL
    // Across documents it is a load, and the entry made by the script before it stays
    PageServer server(page + "window.loaded = location.pathname</script></body></html>");
    Browser n(400, 300, true);
    auto at = [&](const char* code) {
        std::string r;
        n.js_engine().eval(code, &r);
        return r;
    };
    auto settle = [&]() { for (int i = 0; i < 3; ++i) { n.tick_frame(true, 0.016f); n.update(); } };
    CHECK(n.navigate("http://127.0.0.1:" + server.port + ("/one")));
    at("history.pushState(5, '', '/pushed')");
    CHECK(n.navigate("http://127.0.0.1:" + server.port + ("/two")));
    CHECK(at("loaded + history.length") == "/two3");
    at("history.go(-2)");
    settle();
    CHECK(at("loaded + location.pathname") == "/one/one" && n.can_go_forward() && !n.can_go_back());
    at("history.forward()"); // made by a document that is gone
    settle();
    CHECK(at("loaded + location.pathname + history.state") == "/one/pushed5"); // the document that /one got belongs to this entry too
    at("history.go(1)");
    settle();
    CHECK(at("loaded + history.length") == "/two3");
    // A frame may do it unless its sandbox keeps it from the page
    for (const char* sandbox : {"", "sandbox='allow-scripts'"}) {
        const std::string before = n.current_url().str();
        n.js_engine().eval("document.body.innerHTML = `<iframe " + std::string(sandbox) + " srcdoc=\"<script>history.back()</scr` + `ipt>\"></iframe>`; 0");
        settle();
        CHECK((n.current_url().str() != before) == !*sandbox);
        if (n.can_go_forward()) n.go_forward();
        settle();
    }
#endif
}

// A click made by a script follows the link, too: into the page, a frame or a place in either.
void test_script_clicks_follow_links() {
    const std::string at = "http://127.0.0.1:1/dir/page";
    const std::string page = "<html><body style='margin:0'><a id=a href='#x'><b id=b>x</b></a><a id=js href='javascript:void(ran=order+=\"js\")'>x</a>"
        "<a id=no href='/other' onclick='return false'>x</a><p style='height:3000px'></p><div id=x>x</div><p style='height:3000px'></p>"
        "<script>var order = '', $ = function(i) { return document.getElementById(i) }</script></body></html>";
    Browser b(400, 300, true);
    b.load_html(page, Url::parse(at));
    b.update();
    auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    CHECK(eval("$('a').click(); location.hash + history.length") == "#x2"); // at once
    b.update();
    CHECK(b.scroll_y() > 2900.0f && !b.has_pending_navigation());
    eval("history.replaceState(0, '', '/dir/page')");
    CHECK(eval("$('b').dispatchEvent(new MouseEvent('click', {bubbles: true})); location.hash") == "#x");
    eval("history.replaceState(0, '', '/dir/page')");
    CHECK(eval("$('b').dispatchEvent(new Event('click', {bubbles: true})); $('no').click(); location.hash") == "" && !b.has_pending_navigation());
    CHECK(eval("$('js').click(); order += 'script '; order") == "script "); // not inside the script
    b.tick_frame(true, 0.016f);
    CHECK(eval("order") == "script js");
    CHECK(eval("var n = document.createElement('a'); n.href = '/new?1'; n.click(); 1") == "1" && b.has_pending_navigation());

#ifndef BRWSR_KRNL
    PageServer server("<p>loaded</p>");
    const std::string to = "http://127.0.0.1:" + server.port + "/";
    for (const char* sandbox : {"", "sandbox=allow-scripts", "sandbox='allow-scripts allow-popups'", "sandbox='allow-scripts allow-top-navigation'"}) {
        for (const char* target : {"", "_top", "_blank"}) {
            Browser f(400, 300, true);
            f.load_html("<html><body><iframe id=f " + std::string(sandbox) + " srcdoc=\"<a id=l target='" + target + "' href='" + to +
                        "'>x</a><script>document.getElementById('l').click()</script>\"></iframe></body></html>", Url::parse(to + "page"));
            for (int i = 0; i < 4; ++i) { f.tick_frame(true, 0.016f); f.update(); }
            const std::string_view t = target;
            const auto frames = f.document()->get_elements_by_tag("iframe");
            const bool left = f.current_url().str() == to;
            const Node* text = frames.empty() ? nullptr : frames[0]->iframe_doc->body();
            CHECK(left == (t == "_top" && (!*sandbox || std::string_view(sandbox).find("top") != std::string_view::npos)));
            CHECK((text && text->text_content().find("loaded") != std::string::npos) == t.empty());
            CHECK(f.tabs().size() <= 1); // a new tab needs the user
        }
    }
#endif
}

// Script sees the address the browser has: what the browser refuses changes nothing, and a load only counts once it is there.
void test_refused_address_changes() {
    const std::string at = "http://127.0.0.1:1/dir/p\xC3\xA4ge";
    const char* const tries[] = {"top.location.hash = 'x'", "top.location.href = '#x'", "top.location.href = '/other'", "top.location.replace('/other#x')",
                                 "top.history.pushState(1, '', '#x')", "top.history.pushState(1, '', '/other')", "top.history.replaceState(1, '')", "top.history.back()"};
    for (const char* sandbox : {"", "sandbox='allow-scripts allow-same-origin'"}) {
        for (const char* code : tries) {
            Browser b(400, 300, true);
            b.load_html("<html><body><iframe id=f " + std::string(sandbox) + " srcdoc='<p>x</p>'></iframe></body></html>", Url::parse(at));
            b.tick_frame(true, 0.016f);
            auto eval = [&](const std::string& c) {
                std::string r, e;
                return b.js_engine().eval(c, &r, &e) ? r : "error: " + e;
            };
            eval("history.pushState(0, '', '?0'); var before = location.href, n = history.length, events = 0; onhashchange = onpopstate = function() { ++events }");
            const std::string before = b.current_url().str();
            Node* f = b.document()->get_element_by_id("f");
            b.js_engine().eval_in_iframe(f, code, at);
            const bool leaves = b.has_pending_navigation();
            CHECK(eval("before === location.href || location.href.slice(-2) === '#x' || location.pathname === '/other'") == "true");
            CHECK((Url::parse(eval("location.href")).fragment == b.current_url().fragment) && (!leaves || eval("before === location.href") == "true"));
            if (*sandbox) {
                CHECK(eval("before === location.href && n === history.length && history.state === 0") == "true");
                b.tick_frame(true, 0.016f);
                CHECK(eval("events") == "0" && b.current_url().str() == before && !leaves);
            }
        }
    }
    // A page without an origin is not renamed, only moved
    Browser d(400, 300, true);
    d.load_html("<p>x</p>", Url::parse("data:text/html,x"));
    std::string r;
    CHECK(d.js_engine().eval("var e = ''; try { history.pushState(1, '', 'data:text/html,y') } catch (x) { e = x.name }"
                             "history.pushState(2, '', '#a'); location.hash = 'b'; e + ' ' + location.hash + history.length", &r) && r == "SecurityError #b3");
}

// The wheel scrolls what is under the pointer: a container in a frame, the frame, then the page.
void test_wheel_in_frames() {
    const std::string style = "<style>html,body{margin:0}p{margin:0;height:1000px}</style>";
    const auto page = [&](const std::string& attrs, const std::string& body) {
        return "<html><head>" + style + "</head><body><iframe id=f " + attrs + " style='display:block;border:0;width:300px;height:100px' srcdoc=\"<html><head>" + style +
               "</head><body" + body + "<div id=box style='overflow:auto;height:60px'><p></p></div><p></p></body></html>\"></iframe><p></p><p></p></body></html>";
    };
    for (const auto& [attrs, body, frame_scrolls] : {std::tuple<const char*, const char*, bool>{"", ">", true}, {"sandbox", ">", true},
                                                     {"scrolling=no", ">", false}, {"", " style='overflow:hidden'>", false}}) {
        Browser b(400, 300, true);
        b.load_html(page(attrs, body), Url::parse("http://127.0.0.1:1/"));
        b.tick_frame(true, 0.016f);
        b.update();
        Node* f = b.document()->get_element_by_id("f");
        const Node* box = f->iframe_doc->get_element_by_id("box");
        auto wheel = [&](int y, int clicks) {
            InputEvent ev{};
            ev.type = EventType::MouseWheel;
            ev.x = 20;
            ev.y = static_cast<int>(b.chrome_height()) + y;
            ev.wheel_y = clicks;
            b.handle_event(ev);
            for (int i = 0; i < 40; ++i) b.tick_frame(true, 0.016f);
            b.update();
        };
        auto top = [&]() { // of the frame, as the regions tell the window
            for (const auto& r : *b.scrollable_regions_snapshot())
                if (r.rect.h == 100.0f) return r.scroll_y;
            return -1.0f;
        };
        CHECK(b.scrollable_regions_snapshot()->size() == (frame_scrolls ? 2u : 1u) && b.scrollable_regions_snapshot()->front().rect.h == 60.0f);
        wheel(30, -1);
        CHECK(box->scroll_top == 96.0f && b.scroll_y() == 0.0f && top() <= 0.0f);
        wheel(80, -1); // below the box
        CHECK(box->scroll_top == 96.0f && top() == (frame_scrolls ? 96.0f : -1.0f));
        CHECK(b.scroll_y() == (frame_scrolls ? 0.0f : 96.0f));
        if (!frame_scrolls) continue;
        CHECK(b.scrollable_regions_snapshot()->size() == 1); // the box is out of sight
        wheel(80, -20);
        CHECK(top() == 960.0f && b.scroll_y() == 0.0f);
        wheel(80, -1); // the frame is at its end
        CHECK(top() == 960.0f && b.scroll_y() == 96.0f);
        b.set_scroll_y(0.0f);
        wheel(80, 20);
        CHECK(top() == 0.0f);
        std::string at;
        if (!*attrs) CHECK(b.js_engine().eval("document.getElementById('f').contentWindow.scrollY", &at) && at == "0");
    }
#ifndef BRWSR_KRNL
    // The window hands the wheel over to the page only where something can move
    AsyncBrowserHost host(400, 300);
    auto wait = [&](auto&& done) {
        for (int i = 0; i < 6000 && !done(); i += 5) {
            host.tick_compositor(false, 0.005f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return done();
    };
    std::string html = "data:text/html," + page("", ">");
    host.navigate(html);
    auto frame_top = [&]() {
        const auto s = host.latest_snapshot();
        if (s && !s->loading && s->scrollable_regions)
            for (const auto& r : *s->scrollable_regions)
                if (r.rect.h == 100.0f) return r.scroll_y;
        return -1.0f;
    };
    CHECK(wait([&]() { return frame_top() == 0.0f; }));
    host.tick_compositor(false, 0.005f); // shows it
    InputEvent ev{};
    ev.type = EventType::MouseWheel;
    ev.x = 20;
    ev.y = static_cast<int>(Browser::kChromeHeight) + 80;
    ev.wheel_y = -2;
    host.handle_event(ev);
    CHECK(wait([&]() { return frame_top() == 192.0f; }) && host.scroll_y() == 0.0f);
    host.shutdown();
#endif
}

InputEvent wheel_event(int x, int y, int clicks) {
    InputEvent ev{};
    ev.type = EventType::MouseWheel;
    ev.x = x;
    ev.y = y;
    ev.fx = static_cast<float>(x);
    ev.fy = static_cast<float>(y);
    ev.wheel_y = clicks;
    return ev;
}

// Scripts get the wheel before it scrolls, in the page and in frames, and may stop it.
void test_wheel_events() {
    const std::string page =
        "<html><head><style>html,body{margin:0}p{margin:0;height:1000px}</style></head><body>"
        "<div id=box style='overflow:auto;height:60px'><p id=in></p></div>"
        "<iframe id=f style='display:block;border:0;width:300px;height:100px' srcdoc=\"<html><head><style>html,body{margin:0}p{margin:0;height:1000px}</style></head>"
        "<body><div id=d style='height:50px'></div><p id=q></p></body></html>\"></iframe><p id=far></p><p></p></body></html>";
    struct Page {
        Browser b{400, 300, true};
        explicit Page(const std::string& html) {
            b.load_html(html, Url::parse("http://127.0.0.1:1/"));
            settle();
        }
        void settle() {
            for (int i = 0; i < 40; ++i) b.tick_frame(true, 0.016f);
            b.update();
        }
        std::string eval(const std::string& c) {
            std::string r, e;
            return b.js_engine().eval(c, &r, &e) ? r : "error: " + e;
        }
        void frame(const std::string& c) { b.js_engine().eval_in_iframe(b.document()->get_element_by_id("f"), c, "http://127.0.0.1:1/"); }
        void wheel(int y, int clicks, bool ctrl = false) {
            InputEvent ev = wheel_event(20, static_cast<int>(b.chrome_height()) + y, clicks);
            ev.ctrl = ctrl;
            b.handle_event(ev);
            settle();
        }
        float frame_top() {
            for (const auto& r : *b.scrollable_regions_snapshot())
                if (r.rect.h == 100.0f) return r.scroll_y;
            return -1.0f;
        }
        float box_top() { return b.document()->get_element_by_id("box")->scroll_top; }
        const BlockingRegions* blocking() { return b.wheel_blocking_regions().get(); }
    };
    const std::string note = "function(e) { log.push([e.type, e instanceof WheelEvent, e.target.id, this === window ? 'window' : this.id, e.deltaX, e.deltaY, e.deltaZ, "
                             "e.deltaMode, e.clientX, e.clientY, e.pageY, e.shiftKey, e.ctrlKey, e.cancelable, e.bubbles].join()) }";
    {
        Page p(page);
        p.eval("var log = [], before = -1; addEventListener('wheel', " + note + "); document.getElementById('box').addEventListener('wheel', " + note + ", {passive: true});"
               "document.addEventListener('wheel', function(e) { before = document.getElementById('in').getBoundingClientRect().top; old = [e.wheelDelta, e.wheelDeltaX, e.wheelDeltaY].join() }); var old;");
        CHECK(!p.blocking());
        InputEvent ev = wheel_event(20, static_cast<int>(p.b.chrome_height()) + 30, -2);
        ev.wheel_x = 1;
        ev.shift = true;
        p.b.handle_event(ev);
        CHECK(p.eval("log.join(' ')") == "wheel,true,in,box,96,192,0,0,20,30,30,true,false,true,true wheel,true,in,window,96,192,0,0,20,30,30,true,false,true,true");
        CHECK(p.eval("before") == "0" && p.box_top() == 192.0f);
        CHECK(p.eval("old") == "-230,-115,-230"); // as in Chromium against the sign of deltaY, 120 for 100 pixels
        CHECK(p.eval("var w = new WheelEvent('wheel', { deltaY: 100, deltaX: -20 }); [w.wheelDelta, w.wheelDeltaX, w.wheelDeltaY, Object.keys(w)].join()") == "100,-20,100,isTrusted");
        // mousewheel is the older name: for an element that does not listen for wheel (Blink, WebKit)
        {
            Page q(page);
            q.eval("var log = []; const box = document.getElementById('box'); for (const k of ['wheel', 'mousewheel']) addEventListener(k, e => log.push('window ' + e.type));"
                   "box.addEventListener('mousewheel', e => log.push('box ' + e.type + ' ' + e.wheelDelta + e.cancelable)); document.body.onmousewheel = e => log.push('body ' + e.type);");
            q.b.handle_event(wheel_event(20, static_cast<int>(q.b.chrome_height()) + 30, -1));
            CHECK(q.eval("log.join()") == "box mousewheel -115true,body mousewheel,window wheel");
        }
        // In a frame: its own coordinates, and nothing for the page
        p.eval("log = []");
        p.wheel(140, -1);
        CHECK(p.frame_top() == 96.0f && p.eval("log.length") == "0");
        p.frame("var log = top.log = []; document.getElementById('q').addEventListener('wheel', " + note + "); window.addEventListener('wheel', function(e) { top.log.push(e.target.id + e.pageY) })");
        p.wheel(140, -1);
        CHECK(p.eval("log.join(' ')") == "wheel,true,q,q,0,96,0,0,20,80,176,false,false,true,true q176");
        CHECK(p.frame_top() == 192.0f);
    }
    // What stops the scroll, and what cannot
    struct Case {
        const char* script;
        bool in_frame;
        int y;
        bool stops;
    };
    const Case cases[] = {
        {"addEventListener('wheel', stop)", false, 200, false},
        {"document.addEventListener('wheel', stop)", false, 200, false},
        {"document.body.addEventListener('wheel', stop)", false, 200, false},
        {"document.documentElement.addEventListener('wheel', stop)", false, 200, false},
        {"document.body.onwheel = function() { return false }", false, 200, false},
        {"window.onwheel = stop", false, 200, false},
        {"document.getElementById('far').addEventListener('wheel', stop, {passive: true})", false, 200, false},
        {"addEventListener('wheel', stop, {passive: false})", false, 200, true},
        {"document.addEventListener('wheel', stop, {passive: false})", false, 200, true},
        {"document.getElementById('far').addEventListener('wheel', stop)", false, 200, true},
        {"document.getElementById('far').addEventListener('wheel', stop)", false, 30, false},
        {"document.getElementById('far').onwheel = function() { return false }", false, 200, true},
        {"document.getElementById('far').setAttribute('onwheel', 'return false')", false, 200, true},
        {"document.getElementById('box').addEventListener('wheel', stop)", false, 30, true},
        {"addEventListener('wheel', stop)", true, 140, false},
        {"document.addEventListener('wheel', stop)", true, 140, false},
        {"document.body.addEventListener('wheel', stop)", true, 140, false},
        {"window.onwheel = stop", true, 140, false},
        {"window.addEventListener('wheel', stop, {passive: false})", true, 140, true},
        {"document.addEventListener('wheel', stop, {passive: false})", true, 140, true},
        {"document.getElementById('q').addEventListener('wheel', stop)", true, 140, true},
        {"document.getElementById('q').addEventListener('wheel', stop)", true, 200, false},
    };
    for (const Case& c : cases) {
        Page p(page);
        const std::string code = std::string("var stop = window.stop = function(e) { top.got = 1; e.preventDefault() }; ") + c.script;
        if (c.in_frame) p.frame(code);
        else p.eval(code);
        p.settle();
        const auto place = [&] { return std::to_string(p.b.scroll_y()) + " " + std::to_string(p.box_top()) + " " + std::to_string(p.frame_top()); };
        const std::string before = place();
        const bool waits = p.blocking() && p.blocking()->contains(20.0f, static_cast<float>(c.y));
        p.wheel(c.y, -1);
        const bool ok = (place() == before) == c.stops && waits == c.stops;
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  %s%s\n", c.in_frame ? "frame: " : "", c.script);
    }
    {
        // Zooming with the wheel is a default action, too; a removed listener stops nothing
        Page p(page);
        p.eval("var f = function(e) { e.preventDefault() }; document.getElementById('far').addEventListener('wheel', f)");
        p.settle();
        p.wheel(200, 1, true);
        CHECK(p.b.zoom_scale() == 1.0f && p.blocking());
        p.eval("document.getElementById('far').removeEventListener('wheel', f)");
        p.settle();
        CHECK(!p.blocking());
        p.wheel(200, 1, true);
        CHECK(p.b.zoom_scale() > 1.0f);
        p.frame("window.g = function() {}; window.addEventListener('wheel', g, {passive: false})");
        p.settle();
        CHECK(p.blocking() && !p.blocking()->page);
        p.frame("window.removeEventListener('wheel', g)");
        p.settle();
        CHECK(!p.blocking());
    }
    // Elements without a box of their own or not where their box says; hidden ones do not count
    for (const auto& [html, page_wide, rects] : {std::tuple<const char*, bool, size_t>{"<p>a <span id=x>text</span></p>", false, 1}, {"<div id=x style='display:contents'><p>a</p></div>", true, 0},
                                                 {"<div id=x style='position:fixed;top:0'>a</div>", true, 1}, {"<div style='display:none'><p id=x>a</p></div>", false, 0},
                                                 {"<div id=x style='height:99px'><div style='position:sticky;top:0'>a</div></div>", true, 1}, {"<div style='transform:rotate(9deg)'><p id=x>a</p></div>", true, 1}}) {
        Page p(std::string("<html><body>") + html + "</body></html>");
        p.eval("document.getElementById('x').addEventListener('wheel', function() {})");
        p.settle();
        const BlockingRegions* r = p.blocking();
        const bool ok = r ? r->page == page_wide && r->rects.size() == rects : !page_wide && !rects;
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  %s: %d %zu\n", html, r && r->page, r ? r->rects.size() : 0);
    }
    {
        // Listeners may destroy what they are called for
        Page p(page);
        p.frame("document.getElementById('q').addEventListener('wheel', function(e) { top.document.getElementById('f').remove() })");
        p.wheel(140, -1);
        p.b.set_scroll_y(0.0f);
        p.eval("document.getElementById('in').addEventListener('wheel', function(e) { document.getElementById('box').remove() })");
        p.wheel(30, -1);
        CHECK(p.eval("document.getElementById('f') === null && document.getElementById('box') === null") == "true");
    }
}

#ifndef BRWSR_KRNL
// A page whose script does not end can be left, closed and stopped
void test_endless_scripts() {
    struct Host {
        AsyncBrowserHost h{400, 300};
        std::string title() {
            const auto s = h.latest_snapshot();
            return s ? s->title.substr(0, s->title.find(" \xE2\x80\x94")) : std::string();
        }
        bool wait(const std::function<bool()>& done) {
            for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20); !done(); std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
                if (std::chrono::steady_clock::now() >= end) return false;
                h.tick_compositor(false, 0.01f);
            }
            return true;
        }
    } left, tab, stopped, closed;
    for (Host* p : {&left, &tab, &stopped, &closed})
        p->h.navigate("data:text/html,<title>start</title><script>var n = 0; setTimeout(() => { document.title = 'locked'; setTimeout(() => { setInterval(() => document.title = 'goes on ' + ++n, 10); for (;;); }, 200); }, 100)</script>");
    for (Host* p : {&left, &tab, &stopped, &closed}) CHECK(p->wait([&] { return p->title() == "locked"; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    left.h.navigate("data:text/html,<title>next</title>");
    InputEvent key{};
    key.type = EventType::KeyDown;
    key.ctrl = true;
    key.key = KeyCode::CharT;
    tab.h.handle_event(key);
    stopped.h.stop_load();
    CHECK(left.wait([&] { return left.title() == "next"; }));
    CHECK(tab.wait([&] { const auto s = tab.h.latest_snapshot(); return s && s->tab_titles && s->tab_titles->size() == 2; }));
    CHECK(stopped.wait([&] { return stopped.title().compare(0, 8, "goes on ") == 0 && std::stoi(stopped.title().substr(8)) > 20; }));
    const auto start = std::chrono::steady_clock::now();
    closed.h.shutdown();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
}

// The window scrolls on its own; it waits for a script only where that may stop the scroll, and not for long.
void test_wheel_waits_for_scripts() {
    struct Host {
        AsyncBrowserHost h{400, 300};
        explicit Host(const std::string& script, bool patient = true) {
            if (patient) h.set_input_timing(60000, 60000);
            h.navigate("data:text/html,<html><head><title>start</title></head><body style='margin:0'><div id=d style='height:200px'></div><p style='margin:0;height:3000px'></p>"
                       "<script>var d = document.getElementById('d'), n = 0; function busy(ms) { for (var t = Date.now(); Date.now() - t < ms;); } " + script + "</script></body></html>");
            CHECK(wait([&] { first = h.latest_snapshot(); return title(first) == "ready"; }, 10000));
            h.tick_compositor(false, 0.01f); // shows it
        }
        ~Host() { h.shutdown(); }
        std::shared_ptr<const FrameSnapshot> first; // with the finished page
        std::string title() { return title(h.latest_snapshot()); }
        static std::string title(const std::shared_ptr<const FrameSnapshot>& s) {
            return s && !s->loading ? s->title.substr(0, s->title.find(" \xE2\x80\x94")) : std::string();
        }
        bool wait(const std::function<bool()>& done, int ms) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            while (!done()) {
                if (std::chrono::steady_clock::now() >= end) return false;
                h.tick_compositor(false, 0.01f);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return true;
        }
        void wheel(int y, int clicks) { h.handle_event(wheel_event(20, static_cast<int>(Browser::kChromeHeight) + y, clicks)); }
    };
    const std::string ready = "document.title = 'ready';";
    {
        // A box behind the hit target must not swallow the wheel.
        Host p("d.style.cssText='height:100px;overflow:auto;pointer-events:none';"
               "d.innerHTML='<div style=height:600px></div>';" + ready);
        CHECK(p.first->scrollable_regions && !p.first->scrollable_regions->empty());
        p.wheel(50, -1);
        CHECK(p.wait([&] { return p.h.scroll_y() == 96.0f; }, 2000));
    }
    {
        // No listener that may stop it: it scrolls in the next frame, though the engine is busy
        Host p("addEventListener('wheel', function(e) { n += e.deltaY; if (!e.cancelable) document.title = 'got ' + n }); d.onclick = function() { document.title = 'busy'; setTimeout(function() { busy(2000) }, 20) };" + ready);
        InputEvent click{};
        click.x = 20;
        click.y = static_cast<int>(Browser::kChromeHeight) + 20;
        for (const auto type : {EventType::MouseDown, EventType::MouseUp}) {
            click.type = type;
            p.h.handle_event(click);
        }
        CHECK(p.wait([&] { return p.title() == "busy"; }, 10000));
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        for (int i = 0; i < 3; ++i) p.wheel(100, -1);
        p.h.tick_compositor(false, 0.016f);
        CHECK(p.h.scroll_y() > 0.0f && p.title() == "busy");
        CHECK(p.wait([&] { return p.title() == "got 288"; }, 10000) && p.h.scroll_y() == 288.0f); // the script hears of all of it
    }
    {
        Host p("d.addEventListener('wheel', function(e) { e.preventDefault(); document.title = 'stopped ' + ++n + e.cancelable });" + ready);
        CHECK(p.first->wheel_blocking && p.first->wheel_blocking->contains(20.0f, 100.0f));
        p.wheel(100, -1);
        p.wheel(100, -1);
        CHECK(p.wait([&] { return p.title() == "stopped 2true"; }, 10000));
        CHECK(!p.wait([&] { return p.h.scroll_y() > 0.0f; }, 300));
        p.wheel(220, -1); // elsewhere
        CHECK(p.wait([&] { return p.h.scroll_y() == 96.0f; }, 10000) && p.title() == "stopped 2true");
    }
    {
        // Let through once: the rest of the gesture does not wait
        Host p("d.addEventListener('wheel', function(e) { document.title = (++n) + ' ' + e.cancelable; });" + ready);
        p.wheel(150, -1);
        CHECK(p.wait([&] { return p.h.scroll_y() > 0.0f; }, 10000) && p.title() == "1 true");
        p.wheel(20, -1);
        CHECK(p.wait([&] { return p.title() == "2 false"; }, 10000));
    }
    {
        // Too slow: the page scrolls while the script still runs, and its preventDefault() comes too late
        Host p("d.addEventListener('wheel', function(e) { busy(3000); e.preventDefault(); document.title = 'done ' + e.defaultPrevented });" + ready, false);
        p.wheel(100, -1);
        CHECK(p.wait([&] { return p.h.scroll_y() > 0.0f; }, 10000) && p.title() == "ready");
        CHECK(p.wait([&] { return p.title() == "done true"; }, 10000) && p.h.scroll_y() == 96.0f);
    }
}
#endif

// A new fragment in location of a frame, by its own scripts or by the page, scrolls the frame.
void test_frame_location_changes() {
    const std::string at = "http://127.0.0.1:1/dir/page";
    Browser b(400, 300, true);
    b.load_html("<html><body style='margin:0'><iframe id=f style='border:0;width:300px;height:100px' srcdoc=\"<html><head><style>body,div{margin:0}div{height:1000px}</style></head><body>"
                "<div></div><div id=b></div><div id='&#228;'></div><script>location.hash = 'b'</script></body></html>\"></iframe>"
                "<div id=b style='height:3000px'></div></body></html>", Url::parse(at));
    const auto settle = [&] { for (int i = 0; i < 3; ++i) { b.tick_frame(true, 0.016f); b.update(); } };
    const auto eval = [&](const std::string& code) {
        std::string r, e;
        return b.js_engine().eval(code, &r, &e) ? r : "error: " + e;
    };
    settle();
    Node* f = b.document()->get_element_by_id("f");
    const Document* doc = f->iframe_doc.get();
    eval("var w = document.getElementById('f').contentWindow, log = ''; w.addEventListener('hashchange', function(e) {"
         " log += (e instanceof w.HashChangeEvent && !(e instanceof HashChangeEvent)) + e.oldURL.replace(/^[^#]*/, '') + '>' + e.newURL.replace(/^[^#]*/, '') + ' ' })");
    CHECK(eval("w.location.hash + w.scrollY") == "#b1000"); // while it was loading
    struct Case {
        const char* code;
        const char* hash;
        int y;
        const char* log;
    };
    const Case cases[] = {
        {"location.hash = '#%C3%A4'", "#%C3%A4", 2000, "true#b>#%C3%A4 "},
        {"location.hash = 'b'", "#b", 1000, "true#%C3%A4>#b "},
        {"scrolled = 1; location.hash = 'b'", "#b", -1, ""}, // stays where the user went
        {"scrolled = 1; location.assign(at + '#b')", "#b", 1000, ""},
        {"location.href = at + '#top'", "#top", 0, "true#b>#top "},
        {"location.assign(at + '#b')", "#b", 1000, "true#top>#b "},
        {"location.replace(location.href.replace('#b', '#%C3%A4'))", "#%C3%A4", 2000, "true#b>#%C3%A4 "},
        {"location.hash = 'nowhere'", "#nowhere", 2000, "true#%C3%A4>#nowhere "},
        {"location.hash = ''", "", 0, "true#nowhere># "}, // the fragment is empty, not away
        {"document.location.hash = 'b'", "#b", 1000, "true#>#b "},
    };
    for (const bool own : {true, false}) {
        eval("w.location.hash = 'b'");
        settle();
        for (const Case& c : cases) {
            std::string y = std::to_string(c.y);
            if (std::string_view(c.code).starts_with("scrolled")) { // the user went away: the same place again
                b.handle_event(wheel_event(20, static_cast<int>(b.chrome_height()) + 50, 3));
                settle();
                CHECK(eval("w.scrollY") != "1000");
                if (c.y < 0) y = eval("w.scrollY");
            }
            eval("log = ''");
            // An address is read relative to the document of the script that gives it
            if (own) b.js_engine().eval_in_iframe(f, std::string("var at = ''; ") + c.code, eval("w.location.href"));
            else eval(std::string("(function(location, document, at) { ") + c.code + " })(w.location, w.document, w.location.href.split('#')[0])");
            settle();
            const std::string got = eval("w.location.hash + ' ' + w.scrollY + ' ' + log");
            const bool ok = got == std::string(c.hash) + " " + y + " " + c.log;
            CHECK(ok);
            if (!ok) std::fprintf(stderr, "  %s: %s\n", c.code, got.c_str());
        }
    }
    CHECK(f->iframe_doc.get() == doc && b.current_url().str() == at && b.scroll_y() == 0.0f && !b.can_go_back());
    // Handlers may move on, and remove the frame
    eval("w.location.hash = ''");
    settle();
    eval("log = ''; w.addEventListener('hashchange', function() { if (w.location.hash === '#b') w.location.hash = 'top'; })");
    eval("w.location.hash = 'b'");
    settle();
    CHECK(eval("w.location.hash + w.scrollY + log") == "#top0true#>#b true#b>#top ");
    eval("w.addEventListener('hashchange', function() { var v = document.getElementById('f'); if (v) v.remove() }); w.location.hash = 'b'");
    settle();
    CHECK(eval("document.getElementById('f') === null") == "true");
}

InputEvent touch_event(EventType type, float x, float y, int64_t finger, uint64_t ms) {
    InputEvent ev{};
    ev.type = type;
    ev.fx = x;
    ev.fy = y;
    ev.x = static_cast<int>(x);
    ev.y = static_cast<int>(y);
    ev.finger_id = finger;
    ev.timestamp_ms = ms;
    return ev;
}

const char kTouchPage[] =
    "<html><head><style>html,body{margin:0}p{margin:0;height:1000px}</style></head><body>"
    "<div id=box style='overflow:auto;height:60px'><p id=in></p></div>"
    "<iframe id=f style='display:block;border:0;width:300px;height:100px' srcdoc=\"<html><head><style>html,body{margin:0}p{margin:0;height:1000px}</style></head>"
    "<body><p id=q></p></body></html>\"></iframe><p id=far></p><p></p></body></html>";

// Fingers scroll what they are on, and scripts get touch events in the document in which the finger came down.
void test_touch_input() {
    struct Page {
        Browser b{400, 300, true};
        uint64_t ms = 1000;
        explicit Page(const std::string& html = kTouchPage) {
            b.load_html(html, Url::parse("http://127.0.0.1:1/"));
            settle();
        }
        void settle(int frames = 5) {
            for (int i = 0; i < frames; ++i) b.tick_frame(true, 0.016f);
            b.update();
        }
        std::string eval(const std::string& c) {
            std::string r, e;
            return b.js_engine().eval(c, &r, &e) ? r : "error: " + e;
        }
        void frame(const std::string& c) { b.js_engine().eval_in_iframe(b.document()->get_element_by_id("f"), c, "http://127.0.0.1:1/"); }
        void send(EventType type, float x, float y, int64_t finger = 1) {
            b.handle_event(touch_event(type, x, y + b.chrome_height(), finger, ms += 16));
            b.update();
        }
        void drag(float y, float to) {
            send(EventType::TouchDown, 20, y);
            for (int i = 1; i <= 5; ++i) send(EventType::TouchMove, 20, y + (to - y) * static_cast<float>(i) / 5.0f);
            for (int i = 0; i < 12; ++i) send(EventType::TouchMove, 20, to); // at rest: no fling
            send(EventType::TouchUp, 20, to);
            settle();
        }
        float box_top() { return b.document()->get_element_by_id("box")->scroll_top; }
        float frame_top() {
            for (const auto& r : *b.scrollable_regions_snapshot())
                if (r.rect.h == 100.0f) return r.scroll_y;
            return -1.0f;
        }
        std::string place() { return std::to_string(b.scroll_y()) + " " + std::to_string(box_top()) + " " + std::to_string(frame_top()); }
    };
    const std::string note = "function(e) { var t = e.changedTouches[0]; top.log.push([e.type, e instanceof TouchEvent && t instanceof Touch, e.target.id, t.target.id, t.identifier, "
                             "t.clientX, t.clientY, t.pageY, e.touches.length, e.targetTouches.length, e.cancelable].join()) }";
    const std::string listen = "var note = " + note + "; for (var type of ['touchstart', 'touchmove', 'touchend']) addEventListener(type, note);";
    {
        Page p;
        p.eval("var log = [];" + listen);
        p.send(EventType::TouchDown, 20, 200);
        p.send(EventType::TouchMove, 20, 203);
        p.send(EventType::TouchDown, 30, 30, 7);
        p.send(EventType::TouchUp, 30, 30, 7);
        p.send(EventType::TouchUp, 20, 203);
        CHECK(p.eval("log.join(' ')") == "touchstart,true,far,far,1,20,200,200,1,1,true touchmove,true,far,far,1,20,203,203,1,1,true "
                                         "touchstart,true,in,in,7,30,30,30,2,1,true touchend,true,in,in,7,30,30,30,1,0,true touchend,true,far,far,1,20,203,203,0,0,true");
        CHECK(p.b.zoom_scale() == 1.0f);
        // Two fingers zoom, unless a script wants them
        for (const bool stop : {false, true}) {
            if (stop) p.eval("document.getElementById('far').addEventListener('touchstart', function(e) { e.preventDefault() })");
            p.send(EventType::TouchDown, 100, 180);
            p.send(EventType::TouchDown, 200, 180, 7);
            const float before = p.b.zoom_scale();
            p.send(EventType::TouchMove, 260, 180, 7);
            CHECK((p.b.zoom_scale() > before) == !stop);
            p.send(EventType::TouchUp, 260, 180, 7);
            p.send(EventType::TouchUp, 100, 180);
            p.b.set_zoom(1.0f);
            p.b.set_scroll_y(0.0f);
            p.settle();
        }
    }
    {
        // In a frame: scrolls it, then the page; the finger keeps its target outside of the frame
        Page p;
        p.eval("var log = [], page = 0; addEventListener('touchstart', function() { ++page })");
        p.frame("window." + listen.substr(4));
        p.drag(150, 100);
        CHECK(p.frame_top() == 50.0f && p.b.scroll_y() == 0.0f && p.box_top() == 0.0f);
        CHECK(p.eval("page + log[0] + ' ' + log[1] + ' ' + log[log.length - 1]") ==
              "0touchstart,true,q,q,1,20,90,90,1,1,true touchmove,true,q,q,1,20,80,80,1,1,true touchend,true,q,q,1,20,40,90,0,0,false");
        p.drag(150, 250);
        CHECK(p.frame_top() == 0.0f);
        p.drag(30, 10);
        CHECK(p.box_top() > 0.0f && p.b.scroll_y() == 0.0f);
        p.drag(250, 200);
        CHECK(p.b.scroll_y() > 0.0f);
    }
    {
        // Let go while moving: the frame goes on, not the page
        Page p;
        p.send(EventType::TouchDown, 20, 150);
        for (int i = 1; i <= 5; ++i) p.send(EventType::TouchMove, 20, 150.0f - 10.0f * static_cast<float>(i));
        p.send(EventType::TouchUp, 20, 100);
        const float at = p.frame_top();
        p.settle(60);
        CHECK(p.frame_top() > at + 20.0f && p.b.scroll_y() == 0.0f);
    }
    struct Case {
        const char* script;
        bool in_frame;
        float y;
        bool stops;
    };
    const Case cases[] = {
        {"addEventListener('touchstart', stop)", false, 200, false},
        {"document.addEventListener('touchmove', stop)", false, 200, false},
        {"document.body.addEventListener('touchmove', stop)", false, 200, false},
        {"addEventListener('touchmove', stop, {passive: false})", false, 200, true},
        {"document.getElementById('far').addEventListener('touchstart', stop)", false, 200, true},
        {"document.getElementById('far').addEventListener('touchmove', stop)", false, 200, true},
        {"document.getElementById('far').addEventListener('touchmove', stop, {passive: true})", false, 200, false},
        {"document.getElementById('far').addEventListener('touchmove', stop)", false, 30, false},
        {"document.getElementById('far').setAttribute('ontouchmove', 'return false')", false, 200, true},
        {"document.getElementById('box').addEventListener('touchmove', stop)", false, 30, true},
        {"addEventListener('touchmove', stop)", true, 140, false},
        {"window.addEventListener('touchmove', stop, {passive: false})", true, 140, true},
        {"document.getElementById('q').addEventListener('touchstart', stop)", true, 140, true},
        {"document.getElementById('q').addEventListener('touchstart', stop)", true, 200, false},
    };
    for (const Case& c : cases) {
        Page p;
        const std::string code = std::string("var stop = window.stop = function(e) { e.preventDefault() }; ") + c.script;
        if (c.in_frame) p.frame(code);
        else p.eval(code);
        p.settle();
        const std::string before = p.place();
        const auto regions = p.b.touch_blocking_regions();
        const bool waits = regions && regions->contains(20.0f, c.y);
        p.drag(c.y, c.y - 30.0f);
        const bool ok = (p.place() == before) == c.stops && waits == c.stops && !p.b.wheel_blocking_regions();
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  %s%s\n", c.in_frame ? "frame: " : "", c.script);
    }
    {
        // A tap is one click with one set of pointer events; touchend may stop it
        Page p("<html><body style='margin:0'><button id=k style='display:block;width:200px;height:100px'>k</button><p style='height:2000px'></p></body></html>");
        p.eval("var log = [], k = document.getElementById('k'); for (var t of ['pointerdown', 'pointerup', 'pointercancel', 'touchend', 'mousedown', 'mouseup', 'click'])"
               " addEventListener(t, function(e) { log.push(e.type + (e.pointerType || '')) })");
        const auto tap = [&] {
            p.ms += 1000;
            p.send(EventType::TouchDown, 50, 50);
            p.send(EventType::TouchUp, 50, 50);
            return p.eval("log.splice(0).join()");
        };
        CHECK(tap() == "pointerdowntouch,pointeruptouch,touchend,mousedown,mouseup,click");
        p.eval("k.addEventListener('touchend', function(e) { e.preventDefault() })");
        CHECK(tap() == "pointerdowntouch,pointeruptouch,touchend");
        // The browser takes over a drag: the pointer ends
        p.drag(90, 40);
        CHECK(p.eval("log.join()") == "pointerdowntouch,pointercanceltouch,touchend" && p.b.scroll_y() > 0.0f);
    }
    for (const char* type : {"touchstart", "touchmove", "pointercancel", "touchend"}) {
        // Handlers may destroy the target, the container or the frame of the finger
        for (const char* victim : {"in", "box", "f"}) {
            Page p;
            const std::string code = std::string("addEventListener('") + type + "', function() { var v = top.document.getElementById('" + victim + "'); if (v) v.remove() })";
            if (*victim == 'f') p.frame("window." + code);
            else p.eval(code);
            p.drag(*victim == 'f' ? 140.0f : 30.0f, 5.0f);
            p.drag(140, 100);
            CHECK(p.eval(std::string("document.getElementById('") + victim + "') === null") == "true");
        }
    }
}

#ifndef BRWSR_KRNL
// In the window: fingers move the page at once, and scripts only hold it where they may stop it.
void test_touch_in_window() {
    struct Host {
        AsyncBrowserHost h{400, 300};
        uint64_t ms = 1000;
        explicit Host(const std::string& script, bool patient = true) {
            if (patient) h.set_input_timing(60000, 60000);
            std::string html = kTouchPage;
            const size_t end = html.rfind("</body>");
            html.insert(end, "<script>var far = document.getElementById('far'), n = 0; function busy(ms) { for (var t = Date.now(); Date.now() - t < ms;); } " + script +
                             "; document.title = 'ready'</script>");
            h.navigate("data:text/html," + html);
            CHECK(wait([&] { return title() == "ready"; }));
            h.tick_compositor(false, 0.01f);
        }
        ~Host() { h.shutdown(); }
        std::string title() {
            const auto s = h.latest_snapshot();
            return s && !s->loading ? s->title.substr(0, s->title.find(" \xE2\x80\x94")) : std::string();
        }
        float frame_top() {
            const auto s = h.latest_snapshot();
            for (const auto& r : *s->scrollable_regions)
                if (r.rect.h == 100.0f) return r.scroll_y;
            return -1.0f;
        }
        bool wait(const std::function<bool()>& done, int max_ms = 20000) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms);
            while (!done()) {
                if (std::chrono::steady_clock::now() >= end) return false;
                h.tick_compositor(false, 0.01f);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return true;
        }
        void send(EventType type, float y) { h.handle_event(touch_event(type, 20, y + Browser::kChromeHeight, 1, ms += 16)); }
        void drag(float y, float to) {
            send(EventType::TouchDown, y);
            for (int i = 1; i <= 5; ++i) send(EventType::TouchMove, y + (to - y) * static_cast<float>(i) / 5.0f);
            for (int i = 0; i < 12; ++i) send(EventType::TouchMove, to);
        }
    };
    {
        Host p("addEventListener('touchmove', function(e) { document.title = 'moved ' + e.cancelable + e.changedTouches[0].clientY }); addEventListener('click', function() { document.title = 'click ' + ++n })");
        p.drag(250, 200);
        CHECK(p.h.scroll_y() == 50.0f); // before any script ran
        CHECK(p.wait([&] { return p.title() == "moved false200"; }));
        p.send(EventType::TouchUp, 200);
        p.ms += 1000;
        p.send(EventType::TouchDown, 200);
        p.send(EventType::TouchUp, 200);
        CHECK(p.wait([&] { return p.title() == "click 1"; }));
        CHECK(!p.wait([&] { return p.title() != "click 1"; }, 100));
    }
    {
        Host p("");
        p.drag(150, 100);
        CHECK(p.wait([&] { return p.frame_top() == 50.0f; }) && p.h.scroll_y() == 0.0f);
    }
    {
        Host p("far.addEventListener('touchmove', function(e) { e.preventDefault(); document.title = 'stopped ' + e.changedTouches[0].clientY })");
        p.drag(250, 200);
        CHECK(p.h.scroll_y() == 0.0f);
        CHECK(p.wait([&] { return p.title() == "stopped 200"; }));
        CHECK(!p.wait([&] { return p.h.scroll_y() > 0.0f; }, 100));
    }
    {
        Host p("far.addEventListener('touchmove', function(e) { document.title = 'seen' })");
        p.drag(250, 200);
        CHECK(p.wait([&] { return p.h.scroll_y() == 50.0f && p.title() == "seen"; })); // nothing of the way is lost; the title comes with the next picture
    }
    for (const bool stop : {false, true}) {
        // A double tap zooms, but not where a script wants it
        Host p(std::string("far.addEventListener('touchend', function(e) { document.title = 'taps ' + ++n") + (stop ? "; e.preventDefault()" : "") +
               " }); far.addEventListener('touchstart', function(e) {" + (stop ? " e.preventDefault() " : "") + "})");
        const float before = p.h.zoom_scale();
        for (int i = 0; i < 2; ++i) {
            p.send(EventType::TouchDown, 200);
            p.send(EventType::TouchUp, 200);
        }
        CHECK(p.wait([&] { return p.title() == "taps 2"; }));
        CHECK(p.wait([&] { return p.h.zoom_scale() > before; }, stop ? 200 : 20000) == !stop);
    }
    for (const bool stop : {false, true}) {
        // Two fingers zoom once, though the system reports a pinch as well, and not where a script wants them
        Host p(std::string("far.addEventListener('touchstart', function(e) { ") + (stop ? "e.preventDefault()" : "") + " }); addEventListener('touchend', function() { document.title = 'up' })");
        const float before = p.h.zoom_scale(), y = Browser::kChromeHeight + 200.0f;
        p.h.handle_event(touch_event(EventType::TouchDown, 100, y, 1, p.ms += 16));
        p.h.handle_event(touch_event(EventType::TouchDown, 200, y, 2, p.ms += 16));
        for (int i = 1; i <= 5; ++i) {
            p.h.handle_event(touch_event(EventType::TouchMove, 200.0f + 10.0f * static_cast<float>(i), y, 2, p.ms += 16));
            InputEvent pinch = touch_event(EventType::PinchZoom, 150, y, 0, p.ms);
            pinch.pinch_scale = 1.1f;
            p.h.handle_event(pinch);
        }
        const float to = stop ? before : before * 1.5f;
        CHECK(p.wait([&] {
            p.h.handle_event(touch_event(EventType::TouchMove, 250, y, 2, p.ms += 16));
            return std::fabs(p.h.zoom_scale() - to) < 0.01f;
        }));
        p.h.handle_event(touch_event(EventType::TouchUp, 250, y, 2, p.ms += 16));
        p.h.handle_event(touch_event(EventType::TouchUp, 100, y, 1, p.ms += 16));
        CHECK(p.wait([&] { return p.title() == "up"; }) && std::fabs(p.h.zoom_scale() - to) < 0.01f);
    }
    {
        Host p("far.addEventListener('touchstart', function(e) { busy(3000); e.preventDefault(); document.title = 'done' })", false);
        p.drag(250, 200);
        CHECK(p.wait([&] { return p.h.scroll_y() == 50.0f; }) && p.title() == "ready");
        CHECK(p.wait([&] { return p.title() == "done"; }) && p.h.scroll_y() == 50.0f);
    }
}
#endif

// A press on a slider moves the slider only, and leaves no drag or text selection for the next press.
void test_slider_starts_no_drag() {
    for (const bool draggable : {false, true}) {
        for (const int how : {0, 1, 2}) { // a tap, a click, a drag of the slider
            Browser b(400, 300, true);
            b.load_html(std::string("<html><body style='margin:0'><div id=d contenteditable ") + (draggable ? "draggable=true" : "") +
                        " style='height:100px'><input id=r type=range style='display:block;width:200px;height:40px'><span>some words to select</span></div>"
                        "<button id=k style='display:block;width:200px;height:40px'>k</button></body></html>", Url::parse("http://127.0.0.1:1/"));
            b.update();
            std::string r;
            const auto eval = [&](const char* code) { return b.js_engine().eval(code, &r) ? r : std::string("error"); };
            eval("var starts = 0; addEventListener('dragstart', function() { ++starts })");
            const float top = b.chrome_height();
            const auto mouse = [&](EventType type, int x, int y, uint32_t buttons) {
                InputEvent ev{};
                ev.type = type;
                ev.x = x;
                ev.y = static_cast<int>(top) + y;
                ev.buttons_mask = buttons;
                b.handle_event(ev);
            };
            const auto drag = [&](int x, int y, int to_x, int to_y) {
                mouse(EventType::MouseDown, x, y, 1);
                mouse(EventType::MouseMove, (x + to_x) / 2, (y + to_y) / 2, 1);
                mouse(EventType::MouseMove, to_x, to_y, 1);
                mouse(EventType::MouseUp, to_x, to_y, 0);
            };
            if (how == 0) {
                b.handle_event(touch_event(EventType::TouchDown, 150, top + 20, 1, 1000));
                b.handle_event(touch_event(EventType::TouchUp, 150, top + 20, 1, 1016));
            } else if (how == 1) {
                b.click_at(150, static_cast<int>(top) + 20);
            } else {
                drag(60, 20, 150, 20);
            }
            CHECK(std::atof(eval("document.getElementById('r').value").c_str()) > 60.0);
            drag(20, 120, 120, 50); // from the button over the text
            CHECK(eval("starts + String(getSelection())") == "0");
        }
    }
}

// A load that stops at any of its cancel points leaves a browser that can go on.
void test_cancelled_load() {
    const Url u = Url::parse("http://127.0.0.1:1/");
    size_t checks = 0;
    for (size_t stop_at = 0; stop_at <= checks; ++stop_at) {
        InputPage p("<div id=w><p id=x>one</p><a href='javascript:void(0)'>a</a></div><script>window.kept = document.getElementById('x');"
                    "setInterval(function() { kept.textContent += '.'; document.body.appendChild(document.createElement('p')); }, 1);"
                    "document.addEventListener('mousemove', function() { kept.remove(); });</script>");
        p.b.tick_frame(true, 0.016f);
        size_t n = 0;
        p.b.set_cancel_check([&] { return n++ >= stop_at; });
        const bool ok = p.b.load_html("<html><head><style>p{color:red}</style></head><body><p id=two>two</p><iframe srcdoc='<p>f'></iframe>"
                                      "<script>setTimeout(function() { document.title = 'ran'; }, 1);</script></body></html>", u);
        if (!ok) checks = std::max(checks, stop_at + 1);
        p.b.set_cancel_check({});
        for (int i = 0; i < 3; ++i) {
            p.b.update();
            p.b.tick_frame(true, 0.016f);
            p.send(EventType::MouseMove, 10, 10 + i);
            p.b.click_at(10, 10);
        }
        CHECK(p.b.document() && (!ok || p.b.document()->get_element_by_id("two")));
        CHECK(p.b.load_html("<title>three</title><body></body>", u) && p.b.document()->title() == "three");
    }
    CHECK(checks > 2);
}

// Leave and enter events reach the surviving ancestors when a handler rebuilds the content.
void test_hover_path_survives_handlers() {
    const char* const events[] = {"pointerout", "pointerleave", "mouseleave"};
    for (const char* type : events) {
        for (const char* at : {"i", "m"}) { // the innermost node, or one of its ancestors
            InputPage p("<div id=o><div id=m><p id=i>inner</p></div></div><p id=x style='height:300px'>rest</p>"
                        "<script>var log = '', o = document.getElementById('o'), x = document.getElementById('x');"
                        "function note(e) { if (e.target === e.currentTarget) log += e.type + ':' + e.currentTarget.id + ' '; }"
                        "o.addEventListener('mouseleave', note); x.addEventListener('mouseenter', note);"
                        "document.body.addEventListener('mouseleave', note); document.body.addEventListener('mouseenter', note);"
                        "document.getElementById('" + std::string(at) + "').addEventListener('" + type +
                        "', function() { o.innerHTML = ''; });</script>");
            p.send(EventType::MouseMove, 5, 5);
            p.eval("log = ''; 0");
            p.send(EventType::MouseMove, 5, 100);
            CHECK(p.eval("log") == "mouseleave:o mouseenter:x ");
            const Node* o = p.b.document()->get_element_by_id("o");
            CHECK(o && o->children.empty() && !o->hovered && p.b.document()->body()->hovered);
        }
    }
}

// The default action of a destroyed target does not happen, and later events do not reach it.
void test_no_default_action_on_destroyed_target() {
    InputPage p("<div id=w><a id=a href='/next'><b>go</b></a></div><script>var log = '';"
                "for (const t of ['mousedown', 'mouseup', 'click']) document.addEventListener(t, function(e) {"
                " log += e.type + ':' + (e.target === document ? 'document' : e.target.tagName) + ' ';"
                " if (e.type == 'mousedown') document.getElementById('w').innerHTML = ''; });</script>");
    p.b.click_at(10, 10); // in the line, which is 19 high as in Chromium
    const std::string log = p.eval("log");
    CHECK(log == "mousedown:B mouseup:BODY ");
    CHECK(p.b.current_url().str() == "http://127.0.0.1:1/");

    // A destroyed target must not turn into an event on the document
    InputPage q("<div id=w><p>x</p></div><script>var log = '';"
                "document.addEventListener('pointerover', function() { document.getElementById('w').innerHTML = ''; });"
                "document.addEventListener('mouseover', function(e) { log += e.target === document; });</script>");
    q.send(EventType::MouseMove, 20, 20);
    CHECK(q.eval("log").find("true") == std::string::npos);
}

// Hit testing after a handler destroyed laid out nodes, before the next update
void test_hit_test_after_destroy() {
    InputPage p("<div id=w><p>first</p></div><div id=v><p>second</p></div><script>var last = '';"
                "document.addEventListener('mousedown', function(e) { last = e.target.textContent; });</script>");
    p.eval("document.getElementById('w').innerHTML = ''; document.getElementById('w').remove(); 0");
    p.send(EventType::MouseDown, 5, 5, 1);
    p.send(EventType::MouseUp, 5, 5);
    CHECK(p.eval("last") == "second");
}

// A page with a frame at 40,30 without border; F is the frame's document in scripts of the page
struct FramePage : InputPage {
    explicit FramePage(const std::string& body, const char* attrs = "")
        : InputPage("<div id=o style='width:500px;height:400px'><iframe id=f " + std::string(attrs) +
                    " style='position:absolute;left:40px;top:30px;width:300px;height:200px;border:0' srcdoc=\"<!doctype html><html><head><style>"
                    "body,p{margin:0}#c{display:block;position:absolute;left:10px;top:20px;width:200px;height:40px;margin:0;padding:0;border:0}"
                    "</style></head><body>" + body + "\"></iframe></div>") {
        b.tick_frame(true, 0.016f);
        eval("var f = document.getElementById('f'), F = f.contentDocument, log = '', id = function(i) { return F.getElementById(i); }; 0");
    }
    void click(int x, int y) {
        send(EventType::MouseDown, x, y, 1);
        send(EventType::MouseUp, x, y);
    }
};

// Handlers in a frame may destroy the target, its document or the frame, or keep the target without a parent.
void test_frame_handlers_destroy_target() {
    const char* const types[] = {"pointerover", "mouseenter", "mousemove", "mouseout", "pointerdown", "mousedown",
                                 "focus", "blur", "mouseup", "click", "dblclick", "input", "change"};
    const char* const acts[] = {"F.body.innerHTML = ''", "keep = id('c'); keep.remove()", "f.srcdoc = '<p>new</p>'", "f.remove()"};
    const char* const controls[] = {"<input id=c type=range>", "<input id=c type=checkbox>", "<select id=c><option>1<option>2</select>",
                                    "<video id=c controls></video>", "<a id=c href='#x'><b>x</b></a>"};
    int fired = 0;
    bool alive = true;
    for (const char* control : controls) {
        for (const char* type : types) {
            for (const char* act : acts) {
                FramePage p(control);
                p.eval("var n = 0, keep = null; F.addEventListener('" + std::string(type) + "', function() { if (n++) return; " + act + "; }, true); 0");
                for (int i = 0; i < 2; ++i) {
                    p.send(EventType::MouseMove, 60, 60);
                    p.send(EventType::MouseMove, 70, 62);
                    p.click(70, 62);
                    p.click(70, 62);
                    p.text("z");
                    p.key(KeyCode::Down, "ArrowDown");
                    p.send(EventType::MouseMove, 5, 5);
                    p.click(5, 5);
                    if (i == 0) p.b.tick_frame(true, 0.016f);
                }
                p.b.update();
                fired += p.eval("n") != "0";
                alive = alive && p.eval("document.getElementById('o') !== null") == "true";
            }
        }
    }
    CHECK(alive);
    CHECK(fired > 150);
}

// Before the next drawn frame, a hit goes to what is left in the document
void test_frame_hit_test_after_destroy() {
    for (const char* act : {"id('c').remove()", "keep = id('c'); keep.parentNode.removeChild(keep)"}) {
        FramePage p("<p id=q style='height:150px'>below</p><p id=c>top</p>");
        p.eval("['mousedown', 'mousemove', 'click'].forEach(function(t) { F.addEventListener(t, function(e) { log += e.type + ':' + e.target.id + ' '; }); }); 0");
        p.click(60, 60);
        CHECK(p.eval("log") == "mousedown:c click:c ");
        p.eval(std::string("log = ''; ") + act + "; 0");
        p.send(EventType::MouseMove, 60, 60);
        p.click(60, 60);
        CHECK(p.eval("log") == "mousemove:q mousedown:q click:q ");
    }
}

// Events, carets and controls in a frame use its coordinates; the page's nodes and the frame's stay apart.
void test_frame_pointer_coordinates() {
    {
        FramePage p("<p id=c>text</p>");
        p.eval("id('c').onclick = function(e) { log = [e.clientX, e.clientY, e.pageX, e.pageY, e.offsetX, e.offsetY].join(); }; 0");
        p.click(75, 65);
        CHECK(p.eval("log") == "35,35,35,35,25,15");
    }
    {
        FramePage p("<input id=c type=range min=0 max=100>");
        p.send(EventType::MouseDown, 100, 65, 1);
        CHECK(p.eval("id('c').value") == "25");
        p.send(EventType::MouseMove, 200, 65, 1);
        CHECK(p.eval("id('c').value") == "75");
        p.send(EventType::MouseUp, 200, 65);
    }
    {
        FramePage p("<input id=c value='iiiiiiiiiiiiiiiiiiii'>");
        p.click(51, 65);
        p.text("A");
        p.click(240, 65);
        p.text("B");
        CHECK(p.eval("id('c').value") == "AiiiiiiiiiiiiiiiiiiiiB");
    }
    {
        FramePage p("<select id=c><option>1<option>2<option>3</select>");
        p.click(100, 65);
        p.click(100, 90 + 4 + 26 + 10); // the second row of the list below the control
        CHECK(p.eval("id('c').value") == "2");
    }
    {
        FramePage p("<label for=c>l</label><input id=c type=checkbox><i id=d>i</i>");
        p.eval("var d = document.createElement('input'); d.id = 'c'; d.type = 'checkbox'; document.body.appendChild(d); 0");
        p.click(42, 35);
        CHECK(p.eval("[id('c').checked, d.checked].join()") == "true,false");
    }
    {
        FramePage p("<p id=c>x</p>");
        p.eval("var o = document.getElementById('o'), out = [];"
               "o.onmouseenter = o.onmouseleave = o.onmouseout = function(e) {"
               "  out.push(e.type + ':' + (e.relatedTarget ? e.relatedTarget.id || e.relatedTarget.tagName : null)); };"
               "id('c').onmouseover = id('c').onmouseout = function(e) { out.push('frame ' + e.type + ':' + (e.relatedTarget && 'node')); }; 0");
        p.send(EventType::MouseMove, 5, 5);
        p.send(EventType::MouseMove, 60, 60);
        CHECK(p.eval("o.matches(':hover') && f.matches(':hover') && id('c').matches(':hover')") == "true");
        p.send(EventType::MouseMove, 5, 5);
        CHECK(p.eval("o.matches(':hover') && !f.matches(':hover') && !id('c').matches(':hover')") == "true");
        p.send(EventType::MouseMove, 5, 550);
        const std::string got = p.eval("out.join(' ')");
        if (got != "mouseenter:null mouseout:f frame mouseover:null frame mouseout:null mouseout:BODY mouseleave:BODY" &&
            got != "mouseenter:null mouseout:f frame mouseover:null frame mouseout:null mouseout:HTML mouseleave:HTML")
            std::fprintf(stderr, "  got: %s\n", got.c_str());
        CHECK(got.rfind("mouseenter:null mouseout:f frame mouseover:null frame mouseout:null mouseout:", 0) == 0);
    }
}

// The page's callback covers the nodes of frames: scripts and the browser forget them, too.
void test_frame_nodes_are_reported() {
    FramePage p("<p id=c>x</p>");
    Document* page = const_cast<Document*>(p.b.document());
    const auto report = page->on_node_destroyed;
    int in_frame = 0;
    page->on_node_destroyed = [&](Node* n) {
        in_frame += n->owner_doc != page;
        report(n);
    };
    p.eval("var held = id('c'); 0");
    p.send(EventType::MouseMove, 60, 60);
    p.eval("f.srcdoc = '<p>new</p>'; 0");
    p.b.tick_frame(true, 0.016f);
    p.b.tick_frame(true, 0.016f);
    CHECK(in_frame > 0);
    CHECK(p.eval("var r; try { r = String(held.textContent); } catch (e) { r = 'error'; } typeof r") == "string");
    CHECK(p.eval("f.contentDocument.body.textContent") == "new");
    p.send(EventType::MouseMove, 60, 60);
    page->on_node_destroyed = report;
}

void test_transition_and_link_handlers_destroy_nodes() {
    InputPage p("<style>.t{opacity:1;transition:opacity 0.05s}#w:hover .t{opacity:.2}</style>"
                "<div id=w><p class=t>1</p><p class=t>2</p><p class=t>3</p></div><script>var n = 0;"
                "document.addEventListener('transitionend', function() { ++n; document.getElementById('w').innerHTML = ''; });"
                "</script>");
    p.send(EventType::MouseMove, 20, 20);
    p.b.update();
    CHECK(p.b.active_transition_count() == 3);
    for (int i = 0; i < 10; ++i) {
        p.b.tick_frame(true, 0.02f);
        p.b.update();
    }
    CHECK(p.eval("n") == "1" && p.b.active_transition_count() == 0);

    const std::string on = " onload=\"this.onload = null; window.n = (window.n || 0) + 1;"
                           " document.getElementById('w').innerHTML = ''\">";
    InputPage q("<div id=w><link rel=stylesheet href='data:text/css,p{color:red}'" + on +
                "<link rel=stylesheet href='data:text/css,p{color:blue}'" + on + "</div>");
    for (int i = 0; i < 5; ++i) q.b.tick_frame(true, 0.02f);
    CHECK(q.eval("window.n") == "1");
}

// A player stops when its element or the frame around it leaves the page; one that was never in it goes on
void test_media_leaves_the_page() {
    Browser b(800, 600, true);
    b.load_html("<body><div id=box></div><iframe id=f srcdoc='<p>frame</p>'></iframe><script>var log = [], els = {};"
                "const n = 80000, w = new Uint8Array(44 + n).fill(128), d = new DataView(w.buffer), s = (at, t) => { for (let i = 0; i < 4; i++) w[at + i] = t.charCodeAt(i); };"
                "s(0, 'RIFF'); d.setUint32(4, 36 + n, true); s(8, 'WAVE'); s(12, 'fmt '); d.setUint32(16, 16, true); d.setUint16(20, 1, true); d.setUint16(22, 1, true); d.setUint32(24, 8000, true);"
                "d.setUint32(28, 8000, true); d.setUint16(32, 1, true); d.setUint16(34, 8, true); s(36, 'data'); d.setUint32(40, n, true); const src = 'data:audio/wav;base64,' + btoa(String.fromCharCode(...w));"
                "const add = (name, to, doc = document) => { const a = els[name] = doc.createElement('audio'); a.onpause = () => log.push(name); a.src = src; if (to) to.append(a); a.play(); };</script></body>",
                Url::parse("http://127.0.0.1:1/"));
    const auto run = [&](const std::string& code) {
        std::string res, err;
        const bool ok = b.js_engine().eval(code, &res, &err);
        for (int i = 0; i < 4; ++i) b.tick_frame(true, 0.016f);
        return ok ? res : "error: " + err;
    };
    const auto is = [&](const std::string& want) {
        const std::string got = run("log.join() + ' ' + Object.keys(els).filter(k => !els[k].paused).join()");
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    };
    run("add('gone', box); add('moved', box); add('free'); add('framed', f.contentDocument.body, f.contentDocument); 0");
    CHECK(is(" gone,moved,free,framed"));
    run("els.gone.remove(); els.moved.remove(); document.body.append(els.moved); 0");
    CHECK(is("gone moved,free,framed"));
    run("f.remove(); 0");
    CHECK(is("gone,framed moved,free"));
    run("els.gone.play(); 0"); // may play again outside
    CHECK(is("gone,framed gone,moved,free"));
    // Moved within one task, over a fragment and twice
    run("log = []; for (const k in els) els[k].pause(); 0");
    b.js_engine().tick_timers(1.0);
    run("log = []; add('moved', box); 0");
    run("{ const m = els.moved, r = document.createDocumentFragment(); r.append(m); box.textContent = ''; box.append(r); m.remove(); document.body.prepend(m); 0 }");
    CHECK(is(" moved"));
    // With a MediaSource: the source stays attached and the element can go on after it is put back
    run("var m = document.createElement('audio'), ms = new MediaSource(), u = URL.createObjectURL(ms); ms.onsourceopen = () => { const sb = ms.addSourceBuffer('audio/wav'); sb.onupdateend = () => m.play(); sb.appendBuffer(w); }; m.src = u; box.append(m); 0");
    b.js_engine().tick_timers(1.0);
    const char* const state = "[m.paused, m.currentSrc === u, m.src === u, ms.readyState].join()";
    CHECK(run(state) == "false,true,true,open");
    run("m.remove(); 0");
    CHECK(run(state) == "true,true,true,open");
    run("box.append(m); m.play(); 0");
    CHECK(run(state) == "false,true,true,open");
    // Without a reference and never in the page
    run("add('unheld'); delete els.unheld; const again = new Audio(src); again.onplay = () => log.push('play'); again.ontimeupdate = () => log.push('time'); again.play(); 0");
    b.js_engine().runtimes_are_separate();
    for (int i = 0; i < 40; ++i) b.tick_frame(true, 0.016f);
    CHECK(run("log.includes('play') && log.includes('time') && !log.includes('unheld')") == "true");
}

// HTML 4.8.11, in the order of Chromium. By the standard `canplaythrough` comes before the events of `autoplay`, and load() sends `timeupdate` only from another place than 0
void test_media_events() {
    InputPage p(R"HTML(<div id=box></div><script>
var out = [];
const types = 'loadstart progress suspend abort error emptied loadedmetadata loadeddata canplay canplaythrough playing waiting seeking seeked ended durationchange timeupdate play pause ratechange volumechange'.split(' ');
const wav = (sec, type) => { const n = 8000 * sec | 0, w = new Uint8Array(44 + n).fill(128), d = new DataView(w.buffer), s = (at, t) => [...t].forEach((c, i) => w[at + i] = c.charCodeAt(0));
  s(0, 'RIFF'); d.setUint32(4, 36 + n, true); s(8, 'WAVEfmt '); d.setUint32(16, 16, true); d.setUint16(20, 1, true); d.setUint16(22, 1, true); d.setUint32(24, 8000, true); d.setUint32(28, 8000, true); d.setUint16(32, 1, true); d.setUint16(34, 8, true); s(36, 'data'); d.setUint32(40, n, true);
  return type ? w : URL.createObjectURL(new Blob([w], { type: 'audio/wav' })); };
const watch = (a) => { for (const t of types) a.addEventListener(t, (e) => { if (t === 'timeupdate' && out[out.length - 1] === t) return; out.push(e.bubbles ? t + '!' : t); }); return a; };
const until = (a, t) => new Promise((f) => a.addEventListener(t, () => setTimeout(f, 1), { once: true }));
const say = (name, ...x) => { out.push('| ' + name + (x.length ? ' ' + x.join() : '') + ':'); };
const error = (f) => { try { return f(); } catch (e) { return e.name; } };
const steps = async () => {
  const a = watch(new Audio()), address = wav(1.2);
  a.src = address; say('src', a.readyState, a.networkState, a.duration); await until(a, 'canplaythrough');
  const played = a.play(); played.then(() => out.push('resolved')); say('play', a.paused); await until(a, 'playing');
  a.currentTime = 0.3; a.currentTime = 0.5; say('seek', a.seeking, a.currentTime); await until(a, 'seeked');
  a.playbackRate = 2; a.playbackRate = 2; a.defaultPlaybackRate = 1.5; say('rate'); await until(a, 'ratechange');
  a.volume = 0.5; a.volume = 0.5; a.muted = true; say('volume'); await until(a, 'volumechange');
  a.pause(); a.pause(); say('pause', a.paused); await until(a, 'pause');
  a.play(); say('to the end'); await until(a, 'ended');
  a.play(); say('again', a.ended, a.played.length, a.played.start(0)); await until(a, 'playing');
  const stopped = a.play(); a.pause(); a.load(); say('load', a.readyState, a.networkState, a.paused, a.currentTime, a.playbackRate);
  await stopped.then(() => out.push('plays'), (e) => out.push(e.name)); await until(a, 'canplaythrough');
  URL.revokeObjectURL(address); a.src = 'blob:nothing'; say('bad', a.readyState, a.error); await until(a, 'error'); say('error', a.error.code, a.networkState); await a.play().catch((e) => out.push(e.name));
  a.removeAttribute('src'); a.load(); say('none', a.networkState); await new Promise((f) => setTimeout(f, 20)); say('empty', a.networkState);
  const b = watch(new Audio()); b.autoplay = true; b.src = wav(0.3); say('autoplay'); await until(b, 'ended');
  const c = watch(new Audio()); c.currentTime = 0.3; say('later', c.currentTime, c.seeking, c.networkState); c.setAttribute('src', wav(1)); say('attribute', c.networkState); await until(c, 'canplaythrough');
  say('has', c.currentTime, c.played.length, c.seekable.end(0), c.buffered.end(0), error(() => c.buffered.start(7)), c.buffered);
  say('wrong', error(() => c.volume = 2), error(() => c.volume = 'x'), error(() => c.currentTime = 'x'), error(() => c.playbackRate = 99), c.volume, c.playbackRate);
  const m = new MediaSource(), v = document.createElement('video'); say('closed', m.readyState, error(() => m.addSourceBuffer('audio/wav')));
  m.onsourceopen = () => { out.push('open'); m.addSourceBuffer('audio/wav').appendBuffer(wav(1, true)); }; m.onsourceclose = () => out.push('close');
  v.src = URL.createObjectURL(m); await until(watch(v), 'canplaythrough'); say('buffered', v.buffered.end(0), m.sourceBuffers.length);
  v.currentTime = 3; v.load(); await until(m, 'sourceclose'); say('closed', m.readyState, m.sourceBuffers.length);
  out.done = true;
};
steps().catch((e) => { out.push('!! ' + e); out.done = true; });
</script>)HTML");
    if (!p.b.js_engine().available()) return;
    for (int i = 0; i < 2000 && p.eval("!!out.done") != "true"; ++i) p.b.tick_frame(true, 0.016f);
    const std::string got = p.eval("out.join(' ')");
    const std::string loads = " durationchange loadedmetadata progress suspend loadeddata canplay canplaythrough", sought = " timeupdate seeked canplay playing canplaythrough";
    const std::string want = "| src 0,3,NaN: loadstart" + loads + " | play false: play playing resolved | seek true,0.5: seeking waiting seeking" + sought +
        " | rate: ratechange ratechange | volume: volumechange volumechange | pause true: timeupdate pause | to the end: play playing timeupdate pause ended"
        " | again false,1,0.5: seeking play waiting" + sought + " | load 0,3,true,0,1.5: plays abort emptied timeupdate ratechange loadstart" + loads +
        " | bad 0,: abort emptied loadstart error | error 4,3: NotSupportedError | none 3: emptied | empty 0: | autoplay: loadstart durationchange loadedmetadata progress suspend loadeddata canplay canplaythrough play playing timeupdate pause ended"
        " | later 0.3,false,0: | attribute 3: loadstart durationchange loadedmetadata seeking progress suspend timeupdate seeked loadeddata canplay canplaythrough"
        " | has 0.3,0,1,1,IndexSizeError,[object TimeRanges]: | wrong IndexSizeError,TypeError,TypeError,NotSupportedError,1,1: | closed closed,InvalidStateError: loadstart open durationchange loadedmetadata loadeddata canplay canplaythrough"
        " | buffered 1,1: abort emptied close loadstart open durationchange loadedmetadata loadeddata canplay canplaythrough | closed open,1:";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
}

// As Chromium, but for the settings of cues, where it does not know `line:80%,end`
void test_text_tracks() {
    InputPage p(R"HTML(<video id=v style="display:block;width:400px;height:200px"></video><script>
var out = []; const say = (...x) => out.push(x.join(' ')), err = (f) => { try { return String(f()); } catch (e) { return e.name; } };
const wav = (sec) => { const n = 8000 * sec | 0, w = new Uint8Array(44 + n).fill(128), d = new DataView(w.buffer), s = (at, t) => [...t].forEach((c, i) => w[at + i] = c.charCodeAt(0));
  s(0, 'RIFF'); d.setUint32(4, 36 + n, true); s(8, 'WAVEfmt '); d.setUint32(16, 16, true); d.setUint16(20, 1, true); d.setUint16(22, 1, true); d.setUint32(24, 8000, true); d.setUint32(28, 8000, true); d.setUint16(32, 1, true); d.setUint16(34, 8, true); s(36, 'data'); d.setUint32(40, n, true); return URL.createObjectURL(new Blob([w], { type: 'audio/wav' })); };
const file = `WEBVTT - some text\n\nNOTE a comment\nover two lines\n\nSTYLE\n::cue { color: red }\n\none\n00:00.000 --> 00:00.200 align:start position:10%,line-left size:50% line:2\n<v Ann>Hello <b>you</b> &amp; me</v>\n\n` +
  `00:00:00.100 --> 00:00:00.300 line:80%,end vertical:rl\nsecond\nline\n\nbad --> time\ndropped\n\n00:00.400 --> 00:00.500\n<c.red.big>last</c> <00:00:00.450>word <i>it</i> <lang en>x</lang> <ruby>a<rt>b</rt></ruby>\n`;
const steps = async () => {
  const t = v.textTracks; say(t, t.length, err(() => t.getTrackById('x')), t === v.textTracks);
  t.onaddtrack = (e) => say('add', e.constructor.name, e.track.label, e.target === t); t.onremovetrack = (e) => say('remove', e.track.label); t.onchange = () => say('change');
  const a = v.addTextTrack('captions', 'mine', 'en'); say(a, a.kind, a.label, a.language, a.mode, a.cues, a.cues.length, a.activeCues.length, t.length, t[0] === a, a.cues === a.cues, err(() => v.addTextTrack('bogus')), err(() => new TextTrack()), err(() => new VTTCue(1)), err(() => new VTTCue('x', 1, '')), new VTTCue(1, Infinity, '').endTime);
  a.mode = 'bogus'; say(a.mode); a.mode = 'disabled'; say(a.cues, a.activeCues); a.mode = 'hidden';
  const q = new VTTCue(0.05, 0.25, '<b>hi</b> there'), q2 = new VTTCue(0, 1, 'x'); say(['id', 'startTime', 'endTime', 'pauseOnExit', 'vertical', 'snapToLines', 'line', 'position', 'size', 'align', 'text', 'track'].map((k) => q[k]), err(() => q.size = 101), err(() => q.position = -1), err(() => q.line = 'x'), q.getCueAsHTML().firstChild.outerHTML);
  a.addCue(q); a.addCue(q2); a.addCue(new VTTCue(0, 2, 'y')); say([...a.cues].map((c) => c.text), q.track === a, err(() => a.removeCue(new VTTCue(0, 1, '')))); a.removeCue(a.cues[0]); q2.id = 'k'; say(a.cues.getCueById('k') === q2, a.cues.getCueById(''), a.cues.length); a.removeCue(q2); say(q2.track);
  q.onenter = () => say('enter', v.currentTime >= 0.05, a.activeCues.length); q.onexit = () => say('exit', a.activeCues.length); a.oncuechange = (e) => say('cuechange', a.activeCues.length, e.constructor.name);
  const el = document.createElement('track'); el.src = 'data:text/vtt,' + encodeURIComponent(file); el.label = 'file'; el.default = true; say(el.kind, el.readyState, el.track, el.track.mode, el.track.cues);
  const loaded = new Promise((f) => el.onload = () => f(['load', el.readyState, el.track.mode])); v.append(el); say(t.length, [...t].map((x) => x.label));
  const none = document.createElement('track'); none.src = 'data:text/vtt,none'; const failed = new Promise((f) => none.onerror = () => f(['no file', none.readyState])); v.append(none); none.track.mode = 'hidden'; say(...await failed); say(...await loaded); // in either order
  v.src = wav(0.7); await new Promise((f) => v.oncanplay = f);
  for (const c of el.track.cues) say(JSON.stringify(['id', 'startTime', 'endTime', 'vertical', 'snapToLines', 'line', 'lineAlign', 'position', 'positionAlign', 'size', 'align'].map((k) => c[k])), (() => { const d = document.createElement('div'); d.append(c.getCueAsHTML()); return d.innerHTML; })());
  el.track.oncuechange = () => say('file', [...el.track.activeCues].map((c) => c.id + '/' + c.text.length)); el.oncuechange = () => say('element hears it');
  const end = new Promise((f) => v.onended = f); await v.play(); await end; say('ended', el.track.activeCues.length); el.remove(); say(t.length); await new Promise((f) => setTimeout(f, 50)); out.done = true;
};
steps().catch((e) => { out.push('!! ' + e); out.done = true; });
</script>)HTML");
    if (!p.b.js_engine().available()) return;
    std::string seen;
    for (int i = 0; i < 1000 && p.eval("!!out.done") != "true"; ++i) {
        p.b.tick_frame(true, 0.016f);
        if (const std::string& now = p.b.document()->get_element_by_id("v")->media_ui.captions; !seen.ends_with(now + "|")) seen += now + "|";
    }
    // As Chromium 140, but settings of cues, an endless one and one `change` for several (4.8.11.11.1) as WebVTT and HTML have them
    const std::string want = R"TXT([object TextTrackList] 0 null true
[object TextTrack] captions mine en hidden [object TextTrackCueList] 0 0 1 true true TypeError TypeError TypeError TypeError Infinity
hidden
 
,0.05,0.25,false,,true,auto,auto,100,center,<b>hi</b> there, IndexSizeError IndexSizeError TypeError <b>hi</b>
y,x,<b>hi</b> there true NotFoundError
true  2

subtitles 0 [object TextTrack] disabled 
2 file,mine
add TrackEvent mine true
change
add TrackEvent file true
add TrackEvent  true
change
no file 3
load 2 showing
["one",0,0.2,"",true,2,"start",10,"line-left",50,"start"] <span title="Ann">Hello <b>you</b> &amp; me</span>
["",0.1,0.3,"rl",false,80,"end","auto","auto",100,"center"] second
line
["",0.4,0.5,"",true,"auto","start","auto","auto",100,"center"] <span class="red big">last</span> <?timestamp 00:00:00.450>word <i>it</i> <span lang="en">x</span> <ruby>a<rt>b</rt></ruby>
file one/36
element hears it
enter true 1
cuechange 1 Event
file one/36,/11
element hears it
file /11
element hears it
exit 0
cuechange 0 Event
file 
element hears it
file /91
element hears it
file 
element hears it
ended 0
2
remove file)TXT";
    const std::string got = p.eval("out.join('\\n')");
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    CHECK(seen == "|Hello you & me|Hello you & me\nsecond\nline|last word it x ab|" || std::fprintf(stderr, "  captions: %s\n", seen.c_str()) < 0);
}

// Pointer Events 4.1: an element that captured the pointer gets its events until the button is released
void test_pointer_capture() {
    InputPage p("<body style='margin:0'><div id=a style='height:50px'>a</div><div id=b style='height:50px'>b</div><script>var log = [], a = document.getElementById('a'), b = document.getElementById('b');"
                "for (const t of ['gotpointercapture', 'lostpointercapture', 'pointerdown', 'pointermove', 'pointerup', 'mousemove', 'mouseup', 'click'])"
                "  addEventListener(t, e => log.push(t + ':' + (e.target.id || e.target.nodeName)), true);"
                "a.onpointerdown = e => { a.setPointerCapture(e.pointerId); log.push(a.hasPointerCapture(e.pointerId)); };</script>");
    const auto drag = [&](const char* between) {
        p.eval("log.length = 0");
        p.send(EventType::MouseDown, 20, 20, 1);
        p.send(EventType::MouseMove, 20, 70, 1);
        p.eval(between);
        p.send(EventType::MouseUp, 20, 70);
        p.send(EventType::MouseMove, 21, 71);
        return p.eval("log.join(' ')");
    };
    p.send(EventType::MouseMove, 20, 20);
    CHECK(drag("") == "pointerdown:a true gotpointercapture:a pointermove:a mousemove:a pointerup:a mouseup:a lostpointercapture:a click:a pointermove:b mousemove:b");
    CHECK(drag("a.releasePointerCapture(1)") == "pointerdown:a true gotpointercapture:a pointermove:a mousemove:a lostpointercapture:a pointerup:b mouseup:b click:BODY pointermove:b mousemove:b");
    // An element that is gone loses it, and its document hears of that
    CHECK(drag("a.remove()").find("lostpointercapture:#document") != std::string::npos);
    p.eval("document.body.prepend(a)");
    p.b.update();
    CHECK(p.eval("log.length = 0; a.hasPointerCapture(1)") == "false");
    p.eval("a.onpointerdown = () => a.ownerDocument.body.textContent = ''"); // nothing is left of both
    drag("");
    CHECK(p.eval("document.body.childNodes.length") == "0");
}

// A click follows the release of the button, also if text was selected before it
void test_click_after_selection() {
    for (const int y : {8, 28}) {
        InputPage p("<p id=p style='font:16px/20px monospace'>some text to select here</p><p id=q style='font:16px/20px monospace'>other text</p>"
                    "<script>var log = []; for (const t of ['mousedown', 'mouseup', 'click']) addEventListener(t, e => log.push(t + ':' + (e.target.id || e.target.nodeName)))</script>");
        p.send(EventType::MouseDown, 5, 8, 1);
        p.send(EventType::MouseMove, 60, 8, 1);
        p.send(EventType::MouseUp, 60, y);
        CHECK(p.eval("log.join(' ')") == (y == 8 ? "mousedown:p mouseup:p click:p" : "mousedown:p mouseup:q click:BODY"));
        CHECK(p.eval("getSelection().toString().length > 3") == "true");
    }
}

// img.width is that of its box while it is shown, else of the attribute
void test_image_size() {
    InputPage p("<img id=i width=30 height=20 hspace=3><img id=j style='width:44px;height:22px;padding:3px'><img id=k width=30 style='display:none'><input id=l type=image width=9 height=8><input id=m width=9>");
    const auto size = [&](const char* id) { const std::string e = std::string("document.getElementById('") + id + "')"; return p.eval(e + ".width + 'x' + " + e + ".height"); };
    CHECK(size("i") == "30x20");
    CHECK(size("j") == "44x22");
    CHECK(size("k") == "30x0");
    CHECK(size("l") == "9x8");
    CHECK(size("m") == "0x0");
    p.eval("document.getElementById('i').width = 50");
    CHECK(size("i") == "50x20");
}

// Frames that take longer than they are apart do not hold up the end of a load, also with a second script engine
void test_slow_frames_while_loading() {
    Browser b(400, 300, true);
    b.load_html("<!doctype html><body><iframe src='data:text/html,<p>x'></iframe><script>var n = 0; const f = () => { const end = performance.now() + 200; while (performance.now() < end); if (++n < 100) requestAnimationFrame(f); };"
                "requestAnimationFrame(f)</script>", Url::parse("http://life.test/"));
    std::string n, err;
    CHECK(b.js_engine().eval("n", &n, &err) && std::atoi(n.c_str()) > 0 && std::atoi(n.c_str()) < 90);
    if (std::atoi(n.c_str()) >= 90) std::fprintf(stderr, "  %s frames\n", n.c_str());
}

} // namespace

void run_life_tests() {
    test_slow_frames_while_loading();
    test_media_leaves_the_page();
    test_media_events();
    test_text_tracks();
    test_adopt_invariant();
    test_frame_documents();
    test_node_ref_follows_join();
    test_id_storage_follows_live_nodes();
    test_script_moves_between_documents();
    test_child_list();
    test_remove_first_scales();
    test_deep_tree();
    test_browser_document_swap();
    test_frame_javascript_urls();
    test_frame_sandbox_scripts();
    test_meta_refresh_javascript();
    test_frame_event_handlers();
    test_cross_site_frame_event_handlers();
    test_base_element();
    test_deep_script_tree();
    test_deep_live_list();
    test_deep_tree_in_browser();
    test_canvas_frames();
    test_deep_layout();
    test_deep_frame_reads();
    test_deep_layout_on_engine_thread();
    test_errors_in_host_calls();
    test_time_limit_ends_with_script();
    test_window_state_on_engine_thread();
    test_fragment_navigation();
    test_frame_fragment_navigation();
    test_frame_location_changes();
    test_document_scroll_reset();
    test_history_traversal();
#ifndef BRWSR_KRNL
    test_history_entries();
    test_place_events();
    test_navigation_documents();
    test_navigation_while_loading();
#endif
    test_script_clicks_follow_links();
    test_refused_address_changes();
    test_wheel_in_frames();
    test_wheel_events();
    test_touch_input();
    test_slider_starts_no_drag();
#ifndef BRWSR_KRNL
    test_endless_scripts();
    test_wheel_waits_for_scripts();
    test_touch_in_window();
#endif
    test_cancelled_load();
    test_handlers_destroy_target();
    test_removed_focus_and_form();
    test_hover_path_survives_handlers();
    test_no_default_action_on_destroyed_target();
    test_hit_test_after_destroy();
    test_frame_handlers_destroy_target();
    test_frame_hit_test_after_destroy();
    test_frame_pointer_coordinates();
    test_frame_nodes_are_reported();
    test_transition_and_link_handlers_destroy_nodes();
    test_pointer_capture();
    test_click_after_selection();
    test_image_size();
}
