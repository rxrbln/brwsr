// Regression tests for what documents of different origins share
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "js/web_storage.h"
#include "test_dir.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_frame_tests();

// Takes the place of the one in the C library, to be a file system without locks
static int g_flock_error = 0;
extern "C" int flock(int fd, int operation) noexcept {
    if (!g_flock_error) return static_cast<int>(::syscall(SYS_flock, fd, operation));
    errno = g_flock_error;
    return -1;
}

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    std::unique_ptr<brwsr::Document> doc;
    brwsr::JsEngine js;

    explicit Page(const char* html) : doc(brwsr::parse_html(html)) {
        js.set_virtual_time(true);
        js.attach(doc.get(), "https://example.com/app/", 1280, 900);
    }
    std::string eval(const std::string& code) {
        std::string res, err;
        return js.eval(code, &res, &err) ? res : "error: " + err;
    }
    bool expect(const std::string& code, const std::string& want) {
        const std::string got = eval(code);
        if (got != want) std::fprintf(stderr, "  code: %s\n  got:  %s\n  want: %s\n", code.c_str(), got.c_str(), want.c_str());
        return got == want;
    }
};

void test_storage_areas() {
    using brwsr::StorageArea;
    const TestDir dir("web_storage");
    const std::string file = dir.path + "/area.dat";
    StorageArea a;
    CHECK(a.set("b", "1") && a.set("a", "2") && a.set("", "empty") && a.set("b", "3") && a.size() == 3);
    CHECK(a.get("b") == "3" && a.get("") == "empty" && !a.get("c") && a.key(0) == "b" && a.key(2) == "" && a.key(1) == "a" && !a.key(3));
    a.remove("b");
    a.remove("none");
    CHECK(a.size() == 2 && a.key(0) == "a" && a.key(1) == "" && !a.key(2));
    // The quota counts keys and values; what does not fit changes nothing
    a.clear();
    const std::string big(StorageArea::kQuotaBytes - 1, 'x');
    CHECK(a.size() == 0 && !a.key(0) && a.set("k", big) && !a.set("l", "") && !a.set("k", big + "y") && a.get("k") == big && a.set("k", "") && !a.set("l", big));
    a.remove("k");
    CHECK(a.set("l", big) && a.size() == 1);
    {
        StorageArea kept({file, ""});
        CHECK(kept.set(std::string("n\0l", 3), "\xe2\x82\xac") && kept.set("second", ""));
        kept.flush();
        StorageArea again({file, ""});
        CHECK(again.size() == 2 && again.get(std::string("n\0l", 3)) == "\xe2\x82\xac" && again.key(1) == "second");
        kept.clear();
    }
    CHECK(StorageArea({file, ""}).size() == 0);
    // Tabs share the local area and not the one of the session; the file is complete when the last tab is gone
    {
        brwsr::WebStorage one, two;
        CHECK(&one.local({"o"}, {file, ""}) == &two.local({"o"}, {file, ""}) && &one.local({"o"}, {file, ""}) != &one.local({"p"}, {}) && &one.session({"o"}) != &two.session({"o"}) && &one.session({"o"}) == &one.session({"o"}));
        one.local({"o"}, {file, ""}).set("k", "v");
    }
    CHECK(brwsr::WebStorage().local({"o"}, {file, ""}).get("k") == "v");
}

// What a process finds, and what others write meanwhile, stays
void test_storage_files() {
    using brwsr::StorageArea;
    const TestDir dir("storage_files");
    const std::string file = dir.path + "/ls.dat";
    const auto write = [&](const std::string& bytes) { std::ofstream(file, std::ios::binary) << bytes; };
    const auto le = [](uint32_t n) { return std::string{static_cast<char>(n), static_cast<char>(n >> 8), static_cast<char>(n >> 16), static_cast<char>(n >> 24)}; };
    // As earlier versions wrote it
    write(le(2) + le(3) + le(4) + "oneeins" + "x" + le(3) + le(0) + "two");
    CHECK(StorageArea({file, ""}).size() == 0); // one byte too many: damaged, and left alone until something is written
    CHECK(std::filesystem::exists(file) && !std::filesystem::exists(file + ".damaged"));
    write(le(2) + le(3) + le(4) + "oneeins" + le(3) + le(0) + "two");
    {
        StorageArea a({file, ""});
        CHECK(a.size() == 2 && a.get("one") == "eins" && a.get("two") == "" && a.key(0) == "one");
        CHECK(a.set("three", "3"));
    }
    CHECK(StorageArea({file, ""}).size() == 3 && StorageArea({file, ""}).get("one") == "eins");
    // Two processes: each has an area of its own on the file
    {
        StorageArea a({file, ""}), b({file, ""});
        CHECK(a.set("a", "1") && b.set("b", "2") && b.set("one", "uno"));
        a.remove("two");
        a.flush();
        b.flush();
        CHECK(b.get("a") == "1" && !b.get("two") && b.get("b") == "2" && !a.get("b"));
        ::usleep(250000);
        a.flush();
        CHECK(a.get("b") == "2" && a.get("one") == "uno" && a.get("three") == "3" && a.size() == 4);
        a.clear();
        CHECK(b.set("late", "l"));
        a.flush();
        b.flush();
        CHECK(b.size() == 1 && b.get("late") == "l");
    }
    // Many at once
    std::vector<std::thread> writers;
    for (int w = 0; w < 4; ++w)
        writers.emplace_back([&, w] {
            StorageArea own({file, ""});
            for (int i = 0; i < 40; ++i) {
                own.set("w" + std::to_string(w) + "-" + std::to_string(i), std::to_string(i));
                while (!own.flush()) ::usleep(100);
            }
        });
    for (std::thread& t : writers) t.join();
    StorageArea all({file, ""});
    CHECK(all.size() == 161 && all.get("w0-0") == "0" && all.get("w3-39") == "39" && all.get("late") == "l");
    // A damaged file is set aside before a new one takes its place
    const std::string bad = le(7) + "garbage";
    write(bad);
    { StorageArea a({file, ""}); CHECK(a.size() == 0 && a.set("k", "v")); }
    CHECK(StorageArea({file, ""}).get("k") == "v");
    std::ifstream kept(file + ".damaged", std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(kept), {}) == bad);
}

// A lock that nobody gives back, copies of damaged files, and the limit that foreign areas share
void test_origin_files() {
    using brwsr::OriginFile;
    using brwsr::StorageArea;
    using Clock = std::chrono::steady_clock;
    const TestDir dir("origin_files");
    const std::string file = dir.path + "/ls.dat";
    const auto put = [&](const std::string& bytes) { std::ofstream(file, std::ios::binary) << bytes; };
    const auto content = [](const std::string& name) {
        std::ifstream in(name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    for (const char* bad : {"first", "second", "third"}) {
        put(bad);
        StorageArea a({file, ""});
        CHECK(a.size() == 0 && a.set("k", bad) && a.flush());
    }
    CHECK(content(file + ".damaged") == "first" && content(file + ".damaged-1") == "second" && content(file + ".damaged-2") == "third" && StorageArea({file, ""}).get("k") == "third");
    // A file system without locks: written after the check, a change of somebody else is still merged
    for (const int error : {ENOLCK, EOPNOTSUPP}) {
        g_flock_error = error;
        StorageArea a({file, ""}), b({file, ""});
        CHECK(a.set("a", std::to_string(error)) && b.set("b", std::to_string(error)) && a.flush() && b.flush());
        g_flock_error = 0;
        StorageArea now({file, ""});
        CHECK(now.get("a") == std::to_string(error) && now.get("b") == std::to_string(error) && now.get("k") == "third");
    }
    // The lock of a process that has ended is gone with it
    int ready[2];
    CHECK(::pipe(ready) == 0);
    const pid_t child = ::fork();
    if (child == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        const int fd = ::open(dir.path.c_str(), O_RDONLY | O_DIRECTORY);
        const char ok = ::flock(fd, LOCK_EX) == 0 && ::write(ready[1], "x", 1) == 1;
        for (;;) ::pause();
        ::_exit(ok);
    }
    ::close(ready[1]);
    char c = 0;
    CHECK(child > 0 && ::read(ready[0], &c, 1) == 1);
    ::close(ready[0]);
    StorageArea a({file, ""});
    CHECK(a.set("k", "waited"));
    const auto start = Clock::now();
    CHECK(!a.flush() && Clock::now() - start < std::chrono::milliseconds(200) && StorageArea({file, ""}).get("k") == "third");
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);
    CHECK(a.flush() && StorageArea({file, ""}).get("k") == "waited");
    // Nothing is written without the lock while the process runs, however long another one keeps it
    const int fd = ::open(dir.path.c_str(), O_RDONLY | O_DIRECTORY);
    CHECK(::flock(fd, LOCK_EX) == 0 && a.set("k", "hung"));
    bool wrote = false;
    for (const auto since = Clock::now(); Clock::now() - since < OriginFile::kPatience * 3 / 2; ::usleep(10000)) wrote = a.flush() || wrote;
    CHECK(!wrote && a.get("k") == "hung" && StorageArea({file, ""}).get("k") == "waited");
    // At its end it is, after one second for all areas together, and what others wrote stays
    {
        auto ends = std::make_unique<brwsr::WebStorage>();
        CHECK(ends->local({"o"}, {file, ""}).set("o", "last words") && ends->local({"p"}, {file + "2", ""}).set("p", "too") && ends->local({"q"}, {file + "3", ""}).set("q", "three"));
        ends->flush();
        CHECK(ends->retry_ms() > 0.0);
        const auto start_of_end = Clock::now();
        ends.reset();
        const auto took = Clock::now() - start_of_end;
        CHECK(took >= OriginFile::kPatience - std::chrono::milliseconds(100) && took < OriginFile::kPatience * 2);
    }
    CHECK(StorageArea({file, ""}).get("o") == "last words" && StorageArea({file, ""}).get("k") == "waited" && StorageArea({file + "2", ""}).get("p") == "too" && StorageArea({file + "3", ""}).get("q") == "three");
    ::flock(fd, LOCK_UN);
    CHECK(a.flush() && StorageArea({file, ""}).get("k") == "hung" && StorageArea({file, ""}).get("o") == "last words");
    ::close(fd);
    for (const auto& e : std::filesystem::directory_iterator(dir.path)) CHECK(e.path().filename().string().find(".new") == std::string::npos);
    // Foreign areas below one site share a limit, other sites and the page itself are not concerned
    const auto place = [&](const std::string& origin, const std::string& site) { return brwsr::OriginPlace{dir.path + "/ls_" + origin + "_" + site + ".dat", "_" + site + ".dat"}; };
    const std::string full(StorageArea::kQuotaBytes - 1, 'x');
    size_t stored = 0;
    for (int i = 0; i < 25; ++i) {
        StorageArea frame(place("frame" + std::to_string(i), "s1"));
        stored += frame.set("k", full);
    }
    CHECK(stored == OriginFile::kGroupBytes / StorageArea::kQuotaBytes - 1);
    CHECK(StorageArea(place("frame0", "s1")).get("k") == full && StorageArea(place("other", "s2")).set("k", full) && StorageArea({dir.path + "/page.dat", ""}).set("k", full));
    uint64_t sum = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir.path))
        if (e.path().filename().string().ends_with("_s1.dat")) sum += e.file_size();
    CHECK(sum <= OriginFile::kGroupBytes);
    // Also when all of them write before the first file exists
    {
        std::vector<std::unique_ptr<StorageArea>> frames;
        for (int i = 0; i < 25; ++i) {
            frames.push_back(std::make_unique<StorageArea>(place("at_once" + std::to_string(i), "s3")));
            CHECK(frames.back()->set("k", full));
        }
    }
    sum = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir.path))
        if (e.path().filename().string().ends_with("_s3.dat")) sum += e.file_size();
    CHECK(sum <= OriginFile::kGroupBytes && sum > OriginFile::kGroupBytes / 2);
}

// sessionStorage goes with the tab, events with the page
void test_storage_tabs() {
    brwsr::WebStorage w;
    const auto first = std::make_shared<brwsr::SessionAreas>(), second = std::make_shared<brwsr::SessionAreas>();
    w.open(first);
    w.session({"o"}).set("k", "1");
    w.open(second);
    CHECK(!w.session({"o"}).get("k") && !w.has({"o"}, first->area({"o"})) && w.has({"o"}, second->area({"o"})));
    first->area({"o"}).set("k", "2"); // nobody here
    CHECK(!w.has_events());
    w.session({"o"}).set("k", "3");
    CHECK(w.has_events());
    w.close();
    CHECK(!w.has_events());
    w.session({"o"}).set("k", "4");
    CHECK(!w.has_events());
    w.open(first);
    CHECK(!w.has_events() && w.session({"o"}).get("k") == "2" && second->area({"o"}).get("k") == "4");
    CHECK(w.session({"o", "s"}).size() == 0 && w.session({"o s"}).size() == 0 && !w.has({"o s"}, w.session({"o", "s"})));
}

// Every tab hears of a change, its author as the author
void test_storage_changes() {
    const TestDir dir("storage_changes");
    const std::string file = dir.path + "/ls.dat";
    brwsr::WebStorage one, two;
    brwsr::StorageArea& area = one.local({"o"}, {file, ""});
    two.local({"o"}, {file, ""});
    CHECK(!one.has_events() && area.set("k", "1", {&one, 7, "http://u/"}) && area.set("k", "1", {&one, 7, "http://u/"}));
    auto a = one.take_events(), b = two.take_events();
    CHECK(a.size() == 1 && b.size() == 1 && !one.has_events());
    if (a.size() != 1 || b.size() != 1) return;
    CHECK(a[0].source == 7u && !b[0].source && a[0].area == &area && b[0].change->key == "k" && !b[0].change->old_value && b[0].change->new_value == "1" && b[0].change->url == "http://u/");
    area.set("k", "2");
    area.remove("k");
    area.remove("k");
    area.set("l", "3");
    area.clear();
    area.clear();
    b = two.take_events();
    CHECK(b.size() == 4 && b[0].change->old_value == "1" && b[1].change->old_value == "2" && !b[1].change->new_value && !b[3].change->key);
    // Another process
    one.flush();
    one.take_events();
    { brwsr::StorageArea other({file, ""}); other.set("far", "away"); }
    ::usleep(250000);
    one.flush();
    a = one.take_events();
    CHECK(a.size() == 1 && a[0].change->key == "far" && a[0].change->new_value == "away" && a[0].change->url.empty() && area.get("far") == "away");
    CHECK(one.has({"o"}, area) && !one.has({""}, area) && !one.has({"p"}, area) && !one.has({"o"}, one.session({"p"})) && one.has({"p"}, one.session({"p"})));
}

void test_storage_objects() {
    Page p("<body></body>");
    CHECK(p.expect("{ const s = localStorage; s.setItem('b', 1); s.a = { toString() { return 'obj'; } }; s['2'] = null; [s === localStorage, s !== sessionStorage, s.length, s.key(0), s.key(9), s.a, s['2'], s.none, s.getItem('none'), Object.keys(s).join('+'), 'a' in s, 'c' in s, s instanceof Storage, JSON.stringify(s)].join('|') }",
                   "true|true|3|b||obj|null|||b+a+2|true|false|true|{\"b\":\"1\",\"a\":\"obj\",\"2\":\"null\"}"));
    CHECK(p.expect("{ const s = localStorage; delete s.a; s.setItem('getItem', 'x'); const r = [s.length, typeof s.getItem, s.getItem('getItem')]; Storage.prototype.getItem.call(s, 'b'); s.clear(); r.push(s.length); try { Storage.prototype.getItem.call({}, 'b'); } catch (e) { r.push(e.name); } r.join() }", "3,function,x,0,TypeError"));
    CHECK(p.expect("{ const r = []; try { sessionStorage.big = 'x'.repeat(6 << 20); } catch (e) { r.push(e.name, e instanceof DOMException); } r.push(sessionStorage.length); r.join() }", "QuotaExceededError,true,0"));
    // The next page of the origin finds both, other origins neither
    p.eval("localStorage.l = 'local'; sessionStorage.s = 'session';");
    auto next = brwsr::parse_html("<body></body>");
    p.js.attach(next.get(), "https://other.example/", 1280, 900);
    CHECK(p.expect("[localStorage.length, sessionStorage.length].join()", "0,0"));
    p.js.attach(next.get(), "https://example.com/next", 1280, 900);
    CHECK(p.expect("[localStorage.l, sessionStorage.s].join()", "local,session"));
    // What nobody was told about before the next page begins is no news to that one
    Page other("<body></body>");
    other.eval("localStorage.l = 'changed';");
    p.js.attach(next.get(), "https://example.com/next", 1280, 900);
    p.eval("var heard = []; addEventListener('storage', e => heard.push(e.key + ' ' + e.newValue)); 0");
    p.js.tick_timers(1.0);
    CHECK(p.expect("[localStorage.l, heard.length].join()", "changed,0"));
    other.eval("localStorage.l = 'again';");
    p.js.tick_timers(1.0);
    CHECK(p.expect("heard.join()", "l again"));
    p.js.attach(next.get(), "data:text/html,x", 1280, 900);
    CHECK(p.expect("{ try { localStorage; } catch (e) { e.name } }", "SecurityError"));
    p.js.detach();
}

// Every address of an origin leads to the same file, also one with spaces
void test_idb_place() {
    const TestDir dir("idb_place");
    ::setenv("BRWSR_STORAGE_DIR", dir.path.c_str(), 1);
    const auto files = [&] {
        size_t n = 0;
        for (const auto& e : std::filesystem::directory_iterator(dir.path)) n += e.path().filename().string().starts_with("idb_") && e.path().extension() == ".dat";
        return n;
    };
    Page p("<body></body>");
    int n = 0;
    for (const char* url : {"https://example.com/app/", "https://example.com/a?c d", "https://example.com/?c https://other.example/", "file:///tmp/a.html", "file:///tmp/a b.html"}) {
        p.js.attach(p.doc.get(), url, 1280, 900);
        p.eval("var seen = ''; { const r = indexedDB.open('d', 1); r.onupgradeneeded = () => r.result.createObjectStore('s'); r.onsuccess = () => { const s = r.result.transaction('s', 'readwrite').objectStore('s');"
               "s.getAllKeys().onsuccess = e => { seen = e.target.result.join(); }; s.put(1, 'k" + std::to_string(n++) + "'); }; } 0");
        for (int i = 0; i < 20; ++i) p.js.tick_timers(20.0);
        CHECK(p.expect("seen", n == 1 || n == 4 ? "" : n == 2 ? "k0" : n == 3 ? "k0,k1" : "k3"));
        CHECK(files() == (n < 4 ? 1u : 2u));
    }
    p.js.detach();
    ::unsetenv("BRWSR_STORAGE_DIR");
}

} // namespace

void run_frame_tests() {
    test_storage_areas();
    test_storage_files();
    test_origin_files();
    test_storage_changes();
    test_storage_tabs();
    if (!brwsr::JsEngine().available()) return;
    test_storage_objects();
    test_idb_place();
}
