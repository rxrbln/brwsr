// Regression tests for what documents of different origins share
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "html/parser.h"
#include "js/frame_runtime.h"
#include "js/js_engine.h"
#include "js/realm_hub.h"
#include "js/web_storage.h"
#ifndef _WIN32
#include "file_server.h"
#endif
#include "test_dir.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <regex>
#include <string>
#ifndef _WIN32
#include <sys/file.h>
#ifdef __APPLE__
#include <dlfcn.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/syscall.h>
#include <sys/wait.h>
#endif
#include <thread>
#include <unistd.h>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_frame_tests();

#ifndef _WIN32
// Takes the place of the one in the C library, to be a file system without locks
static int g_flock_error = 0;
#ifdef __APPLE__
// macOS has no syscall(2) to reach the kernel's flock, and declares it without noexcept
extern "C" int flock(int fd, int operation) {
    if (!g_flock_error) {
        static const auto next = reinterpret_cast<int (*)(int, int)>(::dlsym(RTLD_NEXT, "flock"));
        return next(fd, operation);
    }
#else
extern "C" int flock(int fd, int operation) noexcept {
    if (!g_flock_error) return static_cast<int>(::syscall(SYS_flock, fd, operation));
#endif
    errno = g_flock_error;
    return -1;
}
#endif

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
    {
        using brwsr::OriginFile;
        const std::string path = dir.path + "/stamp.dat";
        OriginFile writer({path, ""}), reader({path, ""});
        std::string bytes;
        CHECK(!writer.changed());
        CHECK(writer.replace("one") == OriginFile::Write::Ok && !writer.changed());
        CHECK(reader.read(bytes) == OriginFile::Read::Ok && bytes == "one" && !reader.changed());
        CHECK(writer.replace("two") == OriginFile::Write::Ok && !writer.changed());
        CHECK(reader.changed() && reader.replace("old") == OriginFile::Write::Changed);
        CHECK(std::filesystem::remove(path) && writer.changed());
    }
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
#ifndef _WIN32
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
#ifdef __linux__
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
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
#endif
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
#ifdef _WIN32
    _putenv_s("BRWSR_STORAGE_DIR", dir.path.c_str());
#else
    ::setenv("BRWSR_STORAGE_DIR", dir.path.c_str(), 1);
#endif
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
#ifdef _WIN32
    _putenv("BRWSR_STORAGE_DIR=");
#else
    ::unsetenv("BRWSR_STORAGE_DIR");
#endif
}

// Pages on one storage directory, each with an engine of its own as if it were another process
struct IdbPage : Page {
    explicit IdbPage(const char* url = "https://example.com/app/") : Page("<body></body>") {
        js.attach(doc.get(), url, 1280, 900);
        eval("var log = [], db; const wait = r => new Promise((ok, no) => { r.onsuccess = () => ok(r.result); r.onerror = () => no(r.error); }),"
             "ended = t => new Promise(r => { t.oncomplete = () => r('complete'); t.onabort = () => r('abort ' + (t.error && t.error.name)); }),"
             "open = (v, up) => { const r = indexedDB.open('d', v); r.onupgradeneeded = e => { log.push('up ' + e.oldVersion + '-' + e.newVersion); up(r.result, r.transaction); }; return wait(r).then(d => db = d); },"
             "all = async s => (await wait(db.transaction(s).objectStore(s).getAll())).join(), rw = s => db.transaction(s, 'readwrite');");
    }
    void run(const std::string& code) {
        eval("(async () => {" + code + "})().catch(e => log.push('failed ' + e.name + ' ' + e.message)).then(() => log.push('end'));");
        settle();
    }
    void settle() {
        for (int i = 0; i < 40; ++i) js.tick_timers(20.0);
    }
    // Until run() is through, for what waits for another process
    void finish() {
        for (int i = 0; i < 5000 && eval("String(log.at(-1) === 'end')") != "true"; ++i) {
            ::usleep(1000);
            js.tick_timers(20.0);
        }
    }
    std::string take() { return eval("log.splice(0).join('|')"); }
};

std::string only_file(const std::string& dir, const std::string& start, const std::string& end) {
    std::string found;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        const std::string name = e.path().filename().string();
        if (name.starts_with(start) && name.ends_with(end)) found = found.empty() ? e.path().string() : "several";
    }
    return found;
}

bool same_text(const std::string& got, const std::string& want) {
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    return got == want;
}

void test_idb_transactions() {
    IdbPage p;
    p.run("await open(1, d => { d.createObjectStore('s', { autoIncrement: true }); d.createObjectStore('k', { keyPath: 'id' }); d.createObjectStore('t'); });"
          "let t = rw('s'); const s = t.objectStore('s'); s.put('a'); s.put('b', 7); s.put('c'); log.push(await ended(t), await all('s'), (await wait(db.transaction('s').objectStore('s').getAllKeys())).join());");
    CHECK(same_text(p.take(), "up 0-1|complete|a,b,c|1,7,8|end"));
    // abort() takes back all of it, also the key generator
    p.run("let t = rw('s'), s = t.objectStore('s'); s.put('x'); s.delete(7); s.put('z', 1); const c = s.count(); c.onsuccess = () => { log.push(c.result); t.abort(); }; log.push(await ended(t), await all('s'));"
          "t = rw('s'); t.objectStore('s').clear(); t.objectStore('s').put('n'); t.abort(); log.push(await all('s')); log.push(await wait(rw('s').objectStore('s').put('d')));");
    CHECK(same_text(p.take(), "3|abort null|a,b,c|a,b,c|9|end"));
    // An error aborts unless a handler prevents that
    p.run("let t = rw('s'), s = t.objectStore('s'); s.put('lost', 20); let r = s.add('dup', 7); r.onerror = e => log.push(r.error.name); t.onerror = e => log.push('bubbles ' + (e.target === r)); s.put('never', 21).onerror = e => log.push(e.target.error.name);"
          "log.push(await ended(t), await wait(db.transaction('s').objectStore('s').count()));"
          "t = rw('s'); s = t.objectStore('s'); s.put('kept', 20); r = s.add('dup', 7); r.onerror = e => e.preventDefault(); log.push(await ended(t), await wait(db.transaction('s').objectStore('s').count()));");
    CHECK(same_text(p.take(), "ConstraintError|bubbles true|AbortError|abort ConstraintError|4|complete|5|end"));
    // Requests in turn, transactions in turn where their stores overlap
    p.run("const order = []; const a = rw(['s', 't']), b = db.transaction('t'), c = rw('t'); c.objectStore('t').put('late', 1).onsuccess = () => order.push('c'); b.objectStore('t').get(1).onsuccess = e => order.push('b ' + e.target.result);"
          "a.objectStore('t').put('early', 1).onsuccess = () => { order.push('a1'); a.objectStore('t').get(1).onsuccess = e => order.push('a2 ' + e.target.result); }; await ended(c); log.push(order.join());");
    CHECK(same_text(p.take(), "a1,a2 early,b early,c|end"));
    p.run("const t = db.transaction('s'), s = t.objectStore('s'); for (const f of [() => s.put(1), () => db.createObjectStore('n'), () => db.transaction('none'), () => t.objectStore('t')]) try { f(); log.push('allowed'); } catch (e) { log.push(e.name); }"
          "await ended(t); try { s.get(1); } catch (e) { log.push(e.name); }");
    CHECK(same_text(p.take(), "ReadOnlyError|InvalidStateError|NotFoundError|NotFoundError|TransactionInactiveError|end"));
    // Cursors, and an upgrade that fails leaves the old version
    p.run("let n = 0; await new Promise(done => { const r = rw('s').objectStore('s').openCursor(); r.onsuccess = () => { const c = r.result; if (!c) return done(); if (c.key === 7) c.delete(); else if (c.key === 8) c.update('C'); n++; c.continue(); }; }); log.push(n, await all('s'));"
          "await open(2, (d, t) => { d.createObjectStore('new'); t.objectStore('k').createIndex('i', 'v'); d.deleteObjectStore('t'); t.abort(); }).catch(e => log.push(e.name));"
          "const d = await wait(indexedDB.open('d')); log.push(d.version, [...d.objectStoreNames].join(), d.transaction('k').objectStore('k').indexNames.length, await all('s'));"
          "await wait(indexedDB.deleteDatabase('d')); log.push((await indexedDB.databases()).length);");
    CHECK(same_text(p.take(), "5|a,C,d,kept|up 1-2|AbortError|1|k,s,t|0|a,C,d,kept|0|end"));
    for (const char* opaque : {"data:text/html,x", "about:blank"}) {
        IdbPage o(opaque);
        o.run("for (const f of ['open', 'deleteDatabase']) try { indexedDB[f]('d'); log.push('allowed'); } catch (e) { log.push(e.name); } await indexedDB.databases().catch(e => log.push(e.name));");
        CHECK(same_text(o.take(), "SecurityError|SecurityError|SecurityError|end"));
    }
}

// A transaction without an end, with callbacks or promises, holds nobody up and is not cut
// Indexed Database 4.3 and 5.1. The results are Chromium's
void test_idb_versions() {
    IdbPage p;
    p.run("const go = async v => { try { const d = await open(v, () => {}); log.push(d.version); d.close(); } catch (e) { log.push(e.name + ' ' + e.message); } };"
          " for (const v of [3, 2, undefined, 1750000000000, 3]) await go(v);");
    CHECK(same_text(p.take(), "up 0-3|3|VersionError The requested version (2) is less than the existing version (3).|3|up 3-1750000000000|1750000000000|"
                              "VersionError The requested version (3) is less than the existing version (1750000000000).|end"));
    CHECK(same_text(p.eval("[0, null, -1, 'x', 0.5, 2 ** 53].map(v => { try { indexedDB.open('d', v); return 'ok'; } catch (e) { return e.name; } }).join()"), "TypeError,TypeError,TypeError,TypeError,TypeError,TypeError"));
}

void test_idb_long_transaction() {
    for (const char* more : {"(function more() { s.count().onsuccess = () => { n++; if (go) more(); }; })();", "(async () => { while (go) { await wait(s.count()); n++; } })();"}) {
        IdbPage p;
        p.run("await open(1, d => d.createObjectStore('s'));");
        p.take();
        p.eval("var go = true, n = 0, timers = 0, t = rw('s'), s = t.objectStore('s'); t.oncomplete = () => log.push('complete'); t.onabort = () => log.push('abort');"
               "s.put('v', 'k'); setInterval(() => timers++, 1);" + std::string(more) + " 0");
        for (int i = 0; i < 20; ++i) p.js.tick_timers(1.0, 5);
        CHECK(p.expect("[timers > 5, n > 500, log.length].join()", "true,true,0"));
        p.eval("go = false");
        for (int i = 0; i < 20; ++i) p.js.tick_timers(1.0, 5);
        CHECK(same_text(p.take(), "complete"));
    }
}

void test_idb_files() {
#ifdef _WIN32
    return;
#else
    const TestDir dir("idb_files");
    ::setenv("BRWSR_STORAGE_DIR", dir.path.c_str(), 1);
    const auto content = [](const std::string& name) {
        std::ifstream in(name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto put = [](const std::string& name, const std::string& bytes) { std::ofstream(name, std::ios::binary) << bytes; };
    const auto wrap = [](const std::string& json) {
        std::string out("IDB1\1\0\0\0", 8);
        for (int i = 0; i < 4; ++i) out += static_cast<char>(json.size() >> (8 * i));
        return out + json;
    };
    const char* const store = "await open(1, d => d.createObjectStore('s', { autoIncrement: true }));";
    // Name and format of the file are those of earlier versions
    const std::string file = dir.path + "/idb_3276d403185d4a1ac89938f0f94a4b6d040c673655c8e6978435737025d434f1.dat";
    const std::string old = R"({"d":{"version":3,"stores":{"s":{"keyPath":null,"autoIncrement":true,"nextKey":3,"items":{"1":{"key":1,"value":"one"},"2":{"key":2,"value":"two"}},"indexes":{}}}},"else":{"version":1,"stores":{}}})";
    {
        IdbPage first;
        first.run(store);
        CHECK(same_text(first.take(), "up 0-1|end"));
    }
    const std::string path = only_file(dir.path, "idb_", ".dat");
    CHECK(path == file);
    for (const char* code : {"await open(1750000000000, () => {});", "log.push((await wait(indexedDB.open('d'))).version);"}) {
        IdbPage p; // the second one reads the file
        p.run(code);
        CHECK(p.take().find("1750000000000|end") != std::string::npos);
    }
    for (const std::string& bytes : {wrap(old), old}) {
        put(path, bytes);
        IdbPage p;
        p.run("await open(undefined, () => {}); log.push(db.version, await all('s'), await wait(rw('s').objectStore('s').add('three')), (await indexedDB.databases()).map(d => d.name + d.version).join());");
        CHECK(same_text(p.take(), "3|one,two|3|d3,else1|end"));
        const std::string now = content(path);
        CHECK(now == wrap(now.substr(12)) && now.find(R"("2":{"key":2,"value":"two"},"3":{"key":3,"value":"three"})") != std::string::npos && now.find(R"("else":{"version":1,"stores":{}})") != std::string::npos);
    }
    // Two processes that have the database open
    {
        IdbPage a, b;
        a.run("await open(3, () => {});");
        b.run("await open(3, () => {});");
        a.run("await ended((t => { t.objectStore('s').add('from a'); return t; })(rw('s')));");
        b.run("await ended((t => { t.objectStore('s').add('from b'); t.objectStore('s').delete(1); return t; })(rw('s')));");
        a.run("log.push(await all('s'), (await wait(db.transaction('s').objectStore('s').getAllKeys())).join());");
        CHECK(same_text(a.take(), "end|end|two,three,from a,from b|2,3,4,5|end"));
        b.take();
        // While one writes the other one waits
        a.eval("var t = rw('s'), go = true; (function more() { t.objectStore('s').count().onsuccess = () => { if (go) more(); }; })(); setTimeout(() => log.push('timers go on'), 1); t.objectStore('s').add('first'); t.oncomplete = () => log.push('a done'); 0");
        for (int i = 0; i < 3; ++i) a.js.tick_timers(1.0, 5);
        b.run("log.push(await wait(rw('s').objectStore('s').add('second')));");
        CHECK(same_text(b.take(), ""));
        a.eval("go = false");
        a.settle();
        b.finish();
        a.run("log.push(await all('s'));");
        CHECK(same_text(b.take(), "7|end"));
        CHECK(same_text(a.take(), "timers go on|a done|two,three,from a,from b,first,second|end"));
        // The time limit ends a handler: the transaction is aborted and its lock is free at once
        const auto cut = [&](const std::string& code) {
            a.js.set_task_limit(300.0);
            a.eval("setTimeout(() => {" + code + "}, 0); 0");
            for (int i = 0; i < 8; ++i) a.js.tick_timers(1.0, 5);
            a.js.set_task_limit(60000.0);
            const std::string got = a.take();
            const int fd = ::open((path + ".lock").c_str(), O_RDWR | O_CLOEXEC);
            CHECK(fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0);
            ::close(fd);
            return got;
        };
        CHECK(same_text(cut("const t = rw('s'), s = t.objectStore('s'); ended(t).then(r => log.push(r)); s.put('lost', 'l'); s.count().onsuccess = () => { log.push('endless'); for (;;); };"
                            "s.count().onerror = e => log.push('error ' + e.target.error.name); ended(rw('s')).then(r => log.push('next ' + r));"), "endless|error AbortError|abort AbortError|next complete"));
        CHECK(same_text(cut("const t = rw('s'); t.objectStore('s').put('kept', 'k'); t.addEventListener('complete', () => { log.push('endless'); for (;;); }); ended(rw('s')).then(r => log.push('next ' + r));"), "endless|next complete"));
        CHECK(same_text(cut("const r = indexedDB.open('d', 9); r.onupgradeneeded = () => { r.result.createObjectStore('new'); log.push('endless'); for (;;); }; r.onerror = () => log.push('error ' + r.error.name);"
                            "wait(indexedDB.open('d')).then(d => log.push('next ' + d.version + [...d.objectStoreNames]));"), "endless|error AbortError|next 3s"));
        b.run("await wait(rw('s').objectStore('s').delete('k')); log.push(await all('s'));");
        CHECK(same_text(b.take(), "two,three,from a,from b,first,second|end"));
        // A writer that did not wait: different records both stay, of the same one the later
        a.eval("var t = rw('s'); t.objectStore('s').put('mine', 2); t.objectStore('s').put('new', 'x').onsuccess = () => log.push('put'); 0");
        const std::string before = content(path), change = R"("3":{"key":3,"value":"three"})";
        std::string other = before.substr(12);
        const size_t at = other.find(change);
        CHECK(at != std::string::npos);
        if (at != std::string::npos) other.replace(at, change.size(), R"("3":{"key":3,"value":"theirs"},"\"y\"":{"key":"y","value":"added"})");
        a.eval("t.objectStore('s').count().onsuccess = () => log.push('waiting'); 0");
        put(path + ".tmp", wrap(other));
        a.eval("t.oncomplete = () => log.push('saved'); 0");
        std::filesystem::rename(path + ".tmp", path);
        a.settle();
        a.run("log.push(await all('s'));");
        CHECK(same_text(a.take(), "put|waiting|saved|mine,theirs,from a,from b,first,second,new,added|end"));
        CHECK(content(path).find("theirs") != std::string::npos && content(path).find("\"mine\"") != std::string::npos);
    }
    // The frame or the page goes away in the middle of a transaction
    {
        const std::string before = content(path);
        const char* const begin = "indexedDB.open('d').onsuccess = e => { const t = e.target.result.transaction('s', 'readwrite'), s = t.objectStore('s'); s.put('half', 'h'); (function more() { s.count().onsuccess = more; })(); t.onabort = () => parent.log.push('told'); };";
        const auto locked = [&] {
            const int fd = ::open((path + ".lock").c_str(), O_RDWR | O_CLOEXEC);
            const bool res = ::flock(fd, LOCK_EX | LOCK_NB) != 0;
            ::close(fd);
            return res;
        };
        for (const char* end : {"f.remove();", "f.srcdoc = 'next';"}) {
            IdbPage p;
            p.eval("var f = document.createElement('iframe'); document.body.append(f); f.contentWindow; 0");
            brwsr::Node* const frame = p.doc->body()->children.front().get();
            CHECK(p.js.eval_in_iframe(frame, begin, "about:blank"));
            for (int i = 0; i < 10; ++i) p.js.tick_timers(1.0, 5);
            CHECK(locked());
            p.eval(end);
            if (frame->iframe_doc && !p.doc->body()->children.empty()) {
                auto next = brwsr::parse_html("next"); // what the browser does
                next->join_page(*p.doc);
                frame->iframe_doc = std::move(next);
            }
            p.run("await open(undefined, () => {}); log.push(await all('s'), await wait(rw('s').objectStore('s').count()));");
            CHECK(same_text(p.take(), "mine,theirs,from a,from b,first,second,new,added|8|end") && !locked());
        }
        IdbPage p;
        bool held = false, free = false;
        p.js.set_navigate_handler([&](std::string_view, bool, bool, bool) {
            held = locked();
            p.js.detach();
            free = !locked();
        });
        p.eval(std::string(begin) + "0");
        for (int i = 0; i < 10; ++i) p.js.tick_timers(1.0, 5);
        p.eval("location.href = '/next'; 0");
        CHECK(held && free && content(path) == before);
    }
    // A process that keeps the lock: nothing is written, the page gets an error, reading goes on
    {
        const std::string before = content(path);
        IdbPage p;
        p.run("await open(3, () => {});");
        const int fd = ::open((path + ".lock").c_str(), O_RDWR | O_CLOEXEC);
        CHECK(fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0);
        const auto start = std::chrono::steady_clock::now();
        p.eval("log.length = 0; { const t = rw('s'); t.objectStore('s').add('unsafe').onerror = e => log.push(e.target.error.name); ended(t).then(r => log.push(r)); } 0");
        p.run("log.push('opens ' + (await wait(indexedDB.open('else'))).name, (await indexedDB.databases()).length);");
        CHECK(same_text(p.take(), "opens else|2|end"));
        std::string got;
        while (got.empty() && std::chrono::steady_clock::now() - start < std::chrono::seconds(20)) {
            ::usleep(20000);
            p.js.tick_timers(20.0);
            got = p.take();
        }
        CHECK(same_text(got, "AbortError|abort UnknownError") && std::chrono::steady_clock::now() - start >= brwsr::OriginLock::kPatience - std::chrono::milliseconds(100));
        CHECK(content(path) == before);
        ::close(fd);
        p.run("log.push(await ended((t => { t.objectStore('s').put('safe', 'z'); return t; })(rw('s'))));");
        CHECK(same_text(p.take(), "complete|end") && content(path) != before);
    }
    // What cannot be stored aborts and leaves the file; what was damaged is kept
    {
        const std::string before = content(path);
        IdbPage p;
        p.run("await open(3, () => {}); const t = rw('s'); t.objectStore('s').put('x'.repeat(51 << 20), 'big'); log.push(await ended(t), (await all('s')).length < 200);");
        CHECK(same_text(p.take(), "abort QuotaExceededError|true|end") && content(path) == before);
    }
    for (const std::string& bad : {std::string("IDB1\1\0\0\0\xff\xff\xff\xff{}", 14), wrap("{\"d\":"), std::string("nonsense")}) {
        put(path, bad);
        IdbPage p;
        p.run(store);
        CHECK(same_text(p.take(), "up 0-1|end"));
        bool kept = false;
        for (const auto& e : std::filesystem::directory_iterator(dir.path)) kept = kept || (e.path().string().starts_with(path + ".damaged") && content(e.path().string()) == bad);
        CHECK(kept);
    }
    if (::geteuid() != 0) {
        const std::string before = content(path);
        ::chmod(path.c_str(), 0);
        {
            IdbPage p;
            p.run(std::string(store) + "log.push(await wait(rw('s').objectStore('s').add('memory')), await all('s'));");
            CHECK(same_text(p.take(), "up 0-1|1|memory|end"));
        }
        ::chmod(path.c_str(), 0600);
        CHECK(content(path) == before);
    }
    ::unsetenv("BRWSR_STORAGE_DIR");
#endif
}

// A handler of <body> runs there; only those of the window's own events belong to the window
void test_body_handlers() {
    Page p("<html><body onclick=\"seen.push('body', this === document.body)\" onmessage=\"seen.push('window', this === window)\"><p id=p>x</p></body></html>");
    p.eval("var seen = []; document.getElementById('p').click();");
    CHECK(p.expect("seen.join()", "body,true"));
    CHECK(p.expect("seen.length = 0; document.documentElement.click(); seen.length", "0"));
    CHECK(p.expect("window.dispatchEvent(new Event('message')); seen.join()", "window,true"));
}

// What a promise calls has the time that a timer has, however short the ticks are
void test_long_jobs() {
    Page p("<html><body></body></html>");
    p.eval("var log = []; const busy = ms => { const end = Date.now() + ms; while (Date.now() < end); };"
           "setTimeout(() => { log.push('timer'); Promise.resolve().then(() => { busy(250); log.push('job'); }).then(() => log.push('next')); }, 1); 0");
    p.js.set_virtual_time(false);
    for (int i = 0; i < 20; ++i) {
        ::usleep(1000);
        p.js.tick_timers(1.0, 5);
    }
    CHECK(p.expect("log.join()", "timer,job,next"));
}

// frames[i] is the window of the element, also before the frame has loaded anything. Outside of the page it has none.
void test_first_window() {
    {
        Page p("<html><body></body></html>");
        CHECK(p.expect("{ const f = document.createElement('iframe'), seen = [f.contentWindow, f.contentDocument]; document.body.append(f); seen.push(!!f.contentWindow, !!f.contentDocument);"
                       "f.remove(); seen.push(f.contentWindow, f.contentDocument); seen.join() }", ",,true,true,,"));
    }
    Page p("<html><body><iframe id=f></iframe></body></html>");
    CHECK(p.expect("{ const w = frames[0]; [w === document.getElementById('f').contentWindow, w === frames[0], typeof w.document].join() }", "true,true,object"));
}

void test_text_decoder() {
    Page p("<body></body>");
    const std::string codes = "var codes = s => [...s].map(c => c.codePointAt(0).toString(16)).join('+'), bytes = (...b) => new Uint8Array(b); ";
    p.eval(codes);
    CHECK(p.expect("[codes(new TextDecoder().decode(bytes(104, 226, 130, 172))), codes(new TextDecoder('utf8').decode(bytes(0xF0, 0x9F, 0x98, 0x80))), codes(new TextDecoder().decode(bytes(0xEF, 0xBB, 0xBF, 65))), codes(new TextDecoder().decode(bytes(65, 0xFF)))].join()",
                   "68+20ac,1f600,41,41+fffd"));
    CHECK(p.expect("{ let e = ''; try { new TextDecoder('utf-8', { fatal: true }).decode(bytes(0xFF)); } catch (x) { e = x.name; } e }", "TypeError"));
    CHECK(p.expect("{ const d = new TextDecoder(); codes(d.decode(bytes(0xE2, 0x82), { stream: true }) + d.decode(bytes(0xAC, 66))) }", "20ac+42"));
    CHECK(p.expect("[TextDecoder.name, new TextDecoder() instanceof TextDecoder].join()", "TextDecoder,true"));
}

void test_clone_values() {
    Page p("<body><p id=n>x</p></body>");
    p.eval("var C = v => structuredClone(v), kind = v => Object.prototype.toString.call(v), thrown = f => { try { f(); return 'nothing'; } catch (e) { return e.name; } };");
    // Primitives, also those JSON cannot carry
    CHECK(p.expect("[C(undefined) === undefined, C(null) === null, C(true), Object.is(C(-0), -0), Object.is(C(NaN), NaN), C(-Infinity), C(1.5), C('\\0a\\u20ac\\ud83d\\ude00') === '\\0a\\u20ac\\ud83d\\ude00'].join()",
                   "true,true,true,true,true,-Infinity,1.5,true"));
    CHECK(p.expect("C('\\ud800x').charCodeAt(0) + ',' + C('\\ud800x').length", "55296,2"));
    CHECK(p.expect("[C(0n), C(-5n), C(123456789012345678901234567890n), typeof C(1n)].join()", "0,-5,123456789012345678901234567890,bigint"));
    CHECK(p.expect("[new Number(3), new String('s'), new Boolean(false), Object(7n)].map(v => { const c = C(v); return typeof c + ':' + kind(c) + ':' + c.valueOf(); }).join()",
                   "object:[object Number]:3,object:[object String]:s,object:[object Boolean]:false,object:[object BigInt]:7"));
    CHECK(p.expect("{ const d = new Date(86400000), r = /a(b)/giu; r.lastIndex = 2; const c = C(d), q = C(r); [c !== d, c instanceof Date, c.getTime(), isNaN(C(new Date(NaN))), q.source, q.flags, q.lastIndex].join() }",
                   "true,true,86400000,true,a(b),giu,0"));
    // Containers, holes, named properties of arrays, order and prototypes
    CHECK(p.expect("{ const c = C(new Map([[1, { a: 1 }], ['k', new Set([1, 'x'])]])); [c.size, c.get(1).a, [...c.get('k')].join('+'), c instanceof Map].join() }", "2,1,1+x,true"));
    CHECK(p.expect("{ const a = [1, , 3]; a.extra = 'e'; const c = C(a); [c.length, 1 in c, c[2], c.extra, Array.isArray(c), C([, , ,]).length, 0 in C([, ,])].join() }", "3,false,3,e,true,3,false"));
    CHECK(p.expect("{ const a = []; a[5000000] = 1; const c = C(a); [c.length, c[5000000], Object.keys(c).join() === Object.keys(a).join()].join() }", "5000001,1,true"));
    CHECK(p.expect("{ const m = 'axb'.match(/x/), c = C(m); [c[0], c.index, c.input].join() }", "x,1,axb"));
    CHECK(p.expect("{ const a = Array.from({ length: 5000 }, (_, i) => i % 2 ? i : 's' + i), c = C(a); [c.length, c.every((v, i) => v === a[i])].join() }", "5000,true"));
    CHECK(p.expect("JSON.stringify(C({ b: 1, a: [true, null, { z: 'q' }], 2: 'two', 1: 'one' }))", "{\"1\":\"one\",\"2\":\"two\",\"b\":1,\"a\":[true,null,{\"z\":\"q\"}]}"));
    CHECK(p.expect("{ class Foo { constructor() { this.x = 1; } get y() { return 2; } } const o = new Foo(); Object.defineProperty(o, 'hid', { value: 1 }); o[Symbol('s')] = 1;"
                   "Object.defineProperty(o, 'got', { get() { return 'g'; }, enumerable: true }); const c = C(o);"
                   "[Object.getPrototypeOf(c) === Object.prototype, Object.getOwnPropertyNames(c).join('+'), Object.getOwnPropertySymbols(c).length, Object.getOwnPropertyDescriptor(c, 'got').value].join() }", "true,x+got,0,g"));
    CHECK(p.expect("{ const o = Object.defineProperty({}, '__proto__', { value: { p: 1 }, enumerable: true }), c = C(o); [Object.getPrototypeOf(c) === Object.prototype, Object.keys(c).join(), c.p].join() }", "true,__proto__,"));
    // Identity: cycles and shared parts
    CHECK(p.expect("{ const o = { n: 1 }; o.self = o; o.list = [o, new Map([[o, o]])]; const c = C(o), m = c.list[1]; [c !== o, c.self === c, c.list[0] === c, [...m.keys()][0] === c, m.get(c) === c].join() }", "true,true,true,true,true"));
    // Buffers and their views
    CHECK(p.expect("{ const b = new ArrayBuffer(8), u = new Uint8Array(b, 2, 4), f = new Float32Array(b), d = new DataView(b, 1, 3); u[0] = 9; const c = C({ d, u, f, b });"
                   "[c.u.buffer === c.b, c.f.buffer === c.b, c.d.buffer === c.b, c.u.byteOffset, c.u.length, c.u[0], c.d.byteOffset, c.d.byteLength, c.f.length, c.b !== b, kind(c.f)].join() }",
                   "true,true,true,2,4,9,1,3,2,true,[object Float32Array]"));
    CHECK(p.expect("[Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array]"
                   ".every(T => { const v = T.name.startsWith('Big') ? 7n : 7, c = C(new T([v, v])); return c instanceof T && c.length === 2 && c[1] === v; })", "true"));
    CHECK(p.expect("{ const b = new ArrayBuffer(4), u = new Uint8Array(b); u[1] = 5; const c = structuredClone({ u, b }, { transfer: [b] }); [b.byteLength, u.length, c.u[1], c.b.byteLength, thrown(() => C(b))].join() }", "0,0,5,4,DataCloneError"));
    // Errors and classes of the platform
    CHECK(p.expect("{ class Own extends RangeError {} const e = new Own('m'); e.name = 'Own'; const c = C(new TypeError('t')), o = C(e); [c instanceof TypeError, c.message, c.name, o.constructor === Error, o.message, o.name].join() }", "true,t,TypeError,true,m,Error"));
    CHECK(p.expect("{ const c = C(new DOMException('m', 'AbortError')); [c instanceof DOMException, c.message, c.name].join() }", "true,m,AbortError"));
    CHECK(p.expect("{ const f = new File(['ab', 'c'], 'n.txt', { type: 'text/plain', lastModified: 5 }), c = C({ f, b: new Blob(['xy']) }); f.text; [c.f instanceof File, c.f.name, c.f.size, c.f.type, c.f.lastModified, c.b instanceof Blob, c.b instanceof File, c.b.size].join() }",
                   "true,n.txt,3,text/plain,5,true,false,2"));
    CHECK(p.expect("{ const b = new Blob(['z']); b.self = b; b.fn = () => 1; const c = C(b), m = C(new DOMMatrix([1, 2, 3, 4, 5, 6])); [c.size, 'self' in c, 'fn' in c, m instanceof DOMMatrix, m.f, m.m42].join() }", "1,false,false,true,6,6"));
    p.eval("var text = ''; C(new Blob(['h\\u20ac'])).text().then(t => text = t);");
    CHECK(p.expect("text", "h\xe2\x82\xac"));
    CHECK(p.expect("{ const i = new ImageData(2, 1); i.data[3] = 255; const c = C(i), r = C(new DOMRect(1, 2, 3, 4)); [c instanceof ImageData, c.width, c.height, c.data[3], r instanceof DOMRect, r.right].join() }", "true,2,1,255,true,4"));
    p.eval("var bits = ''; { const c = document.createElement('canvas'); c.width = 3; c.height = 2; const x = c.getContext('2d'); x.fillStyle = '#0a141e'; x.fillRect(1, 1, 1, 1);"
           "createImageBitmap(c).then(b => { const read = i => { const o = document.createElement('canvas'); o.width = 3; o.height = 2; const x = o.getContext('2d'); x.drawImage(i, 0, 0); return [...x.getImageData(1, 1, 1, 1).data].join('+'); };"
           "const k = C(b), m = structuredClone({ b }, { transfer: [b] }).b; bits = [k instanceof ImageBitmap, k.width, k.height, read(k), read(m), b.width, thrown(() => C(b))].join(); }).catch(e => bits = 'error ' + e); }");
    CHECK(p.expect("bits", "true,3,2,10+20+30+255,10+20+30+255,0,DataCloneError"));
    // What cannot be copied throws, at any depth, and the original is never passed on
    CHECK(p.expect("[() => {}, Symbol('s'), document, document.getElementById('n'), document.body.style, window, new Proxy({}, {}), new WeakMap(), Promise.resolve(), new Event('x'), new EventTarget(), new MessageChannel().port1, (function*() {})()]"
                   ".map(v => thrown(() => C({ deep: [v] }))).filter(n => n !== 'DataCloneError').join()", ""));
    CHECK(p.expect("thrown(() => C({ get a() { throw new RangeError('mine'); } }))", "RangeError"));
    CHECK(p.expect("thrown(() => structuredClone())", "TypeError"));
    CHECK(p.expect("{ const b = new ArrayBuffer(1); [thrown(() => structuredClone(1, { transfer: [b, b] })), thrown(() => structuredClone(1, { transfer: [{}] })), b.byteLength].join() }", "DataCloneError,DataCloneError,1"));
}

void test_clone_robustness() {
    Page p("<body></body>");
    // Depth is no matter of the native stack
    CHECK(p.expect("{ let o = {}; for (let i = 0; i < 300000; i++) o = i % 2 ? [o] : { o }; let c = structuredClone(o), n = 0; while (c) { c = Array.isArray(c) ? c[0] : c.o; n++; } n }", "300001"));
    // Getters may change, or drop, what is being copied and run the collector
    CHECK(p.expect("{ const a = [{ get x() { a.length = 1; return 1; } }, 2, 3], c = structuredClone(a); [c.length, c[0].x, c[1]].join() }", "3,1,"));
    CHECK(p.expect("{ const o = { get a() { delete o.b; o.late = 1; return 1; }, b: 2, c: 3 }; JSON.stringify(structuredClone(o)) }", "{\"a\":1,\"c\":3}"));
    CHECK(p.expect("{ const m = new Map([[{ get x() { m.clear(); return 1; } }, 'v'], ['k', 'w']]); [...structuredClone(m).values()].join() }", "v,w"));
    CHECK(p.expect("(() => { const o = {}; for (let i = 0; i < 200; i++) Object.defineProperty(o, 'p' + i, { enumerable: true, get() { let g = []; for (let k = 0; k < 2000; k++) g.push({ k }); return { i, s: 'v' + i, list: [i] }; } });"
                   "const c = structuredClone(o); return Object.keys(c).every((k, i) => c[k].i === i && c[k].s === 'v' + i && c[k].list[0] === i); })()", "true"));
    // Nothing a script replaces takes part in the copy
    CHECK(p.expect("{ let hits = 0; const spy = () => { hits++; }, set = Map.prototype.set, push = Array.prototype.push, assign = Object.assign; Map.prototype.set = Array.prototype.push = Object.assign = spy;"
                   "Object.defineProperty(Object.prototype, 'trap', { set: spy, get() { return 'proto'; }, configurable: true }); Object.defineProperty(Array.prototype, '1', { set: spy, configurable: true });"
                   "const own = Object.defineProperty({}, 'trap', { value: 'own', enumerable: true }), src = new Map(); set.call(src, own, [1, 2]); const c = structuredClone(src);"
                   "delete Object.prototype.trap; delete Array.prototype[1]; Map.prototype.set = set; Array.prototype.push = push; Object.assign = assign;"
                   "[hits, c.size, [...c.keys()][0].trap, [...c.values()][0].join('+')].join() }", "0,1,own,1+2"));
    // Ports travel inside the value
    p.eval("var got = []; { const c = new MessageChannel(), d = new MessageChannel(); d.port2.onmessage = e => got.push('via ' + e.data);"
           "c.port2.onmessage = e => { got.push(e.ports.length, e.data.p === e.ports[0]); e.data.p.postMessage('port'); }; c.port1.postMessage({ p: d.port1 }, [d.port1]);"
           "try { c.port1.postMessage({ p: d.port1 }); } catch (e) { got.push(e.name); } try { c.port1.postMessage(() => 1); } catch (e) { got.push(e.name); } }");
    p.js.tick_timers(50.0);
    CHECK(p.expect("got.join()", "DataCloneError,DataCloneError,1,true,via port"));
    IdbPage db;
    db.run("await open(1, d => d.createObjectStore('s', { autoIncrement: true })); const t = rw('s'); for (const v of [() => 1, { f() {} }, Symbol(), 'kept']) try { t.objectStore('s').put(v); } catch (e) { log.push(e.name); } log.push(await ended(t), await all('s'));");
    CHECK(same_text(db.take(), "up 0-1|DataCloneError|DataCloneError|DataCloneError|complete|kept|end"));
}

void test_realm_hub() {
    using brwsr::RealmMessage;
    brwsr::RealmHub hub;
    RealmMessage m;
    const auto [a, b] = hub.open(1, 2);
    // Messages wait for start() and arrive in order, only at their owner
    CHECK(hub.send(1, a, {"one", {}}) && hub.send(1, a, {"two", {}}));
    CHECK(!hub.receive(2, b, m) && hub.idle());
    hub.start(1, b);
    CHECK(hub.idle());
    hub.start(2, b);
    CHECK(hub.ready(2) == std::vector<uint32_t>{b} && hub.ready(1).empty());
    CHECK(!hub.receive(1, b, m) && !hub.receive(3, b, m) && !hub.receive(0, b, m));
    CHECK(hub.receive(2, b, m) && m.bytes == "one" && hub.receive(2, b, m) && m.bytes == "two" && !hub.receive(2, b, m) && hub.idle());
    CHECK(!hub.send(2, a, {"stolen", {}}) && !hub.send(1, 99, {"none", {}}));
    // A port moves with its queue and waits for the new owner to start it
    const auto [c, d] = hub.open(1, 1);
    hub.start(1, d);
    CHECK(hub.send(1, c, {"early", {}}) && hub.ready(1) == std::vector<uint32_t>{d});
    CHECK(!hub.send(1, a, {"itself", {a}}) && !hub.send(1, a, {"twice", {d, d}}) && !hub.send(1, a, {"foreign", {d, b}}) && hub.owns(1, d));
    CHECK(hub.send(1, a, {"port", {d}}) && !hub.owns(1, d) && !hub.owns(2, d) && hub.ready(1).empty());
    CHECK(hub.send(1, c, {"on the way", {}}));
    CHECK(hub.receive(2, b, m) && m.ports == std::vector<uint32_t>{d} && hub.owns(2, d) && !hub.receive(2, d, m));
    hub.start(2, d);
    CHECK(hub.receive(2, d, m) && m.bytes == "early" && hub.receive(2, d, m) && m.bytes == "on the way");
    // Closing one end leaves the other, which then sends to nobody
    hub.close(1, d);
    CHECK(hub.owns(2, d));
    hub.close(2, d);
    CHECK(hub.size() == 3 && hub.send(1, c, {"nobody", {}}));
    // Everything a runtime owned, or that was on its way to it, ends with it
    const auto [e, f] = hub.open(1, 1);
    const auto [g, h] = hub.open(1, 1);
    CHECK(hub.send(1, e, {"nested", {g}}) && hub.send(1, a, {"deep", {f}}));
    hub.drop(2);
    CHECK(!hub.owns(1, f) && !hub.owns(1, g) && hub.owns(1, e) && hub.owns(1, h) && hub.owns(1, a) && hub.size() == 4);
    CHECK(hub.send(1, a, {"lost", {h}}) && !hub.owns(1, h) && hub.size() == 3);
    // Messages to a window carry ports without going through one
    CHECK(!hub.release(2, {e}) && hub.release(1, {e}) && !hub.owns(1, e));
    hub.claim(3, {e, a});
    CHECK(hub.owns(3, e) && hub.owns(1, a));
    hub.drop(1);
    hub.discard({"x", {e}});
    CHECK(hub.size() == 0 && hub.idle());
    // An end whose other end is gone goes when it has nothing to receive, wherever it is by then
    {
        const auto [p, q] = hub.open(4, 5);
        const auto [r, s] = hub.open(4, 5);
        const auto [t, u] = hub.open(4, 5);
        CHECK(hub.send(4, p, {"last", {}}) && hub.send(5, u, {"moves", {}}) && hub.take_ended(5).empty());
        CHECK(hub.release(5, {u}));
        hub.drop(4);
        CHECK(hub.take_ended(5) == std::vector<uint32_t>{s} && hub.take_ended(5).empty() && hub.owns(5, q) && !hub.owns(5, s));
        hub.start(5, q);
        CHECK(hub.receive(5, q, m) && m.bytes == "last" && hub.take_ended(5) == std::vector<uint32_t>{q});
        hub.claim(6, {u});
        CHECK(hub.take_ended(6) == std::vector<uint32_t>{u} && hub.size() == 0 && r != t);
    }
    // Those for windows arrive in order and end with the runtime, like their ports
    const auto [i, j] = hub.open(1, 1);
    const auto [k, l] = hub.open(1, 1);
    CHECK(hub.release(1, {j}) && hub.release(1, {l}));
    hub.post(2, {{"first", {j}}, "https://a.test", "*", 5, 7});
    hub.post(2, {{"second", {l}}, "null", "https://b.test", 6, 8});
    brwsr::WindowMessage w;
    CHECK(!hub.idle() && hub.waiting(2) == 2 && hub.waiting(1) == 0 && !hub.fetch(1, w));
    CHECK(hub.fetch(2, w) && w.message.bytes == "first" && w.origin == "https://a.test" && w.source == 5 && w.document == 7 && hub.waiting(2) == 1);
    hub.claim(2, w.message.ports);
    CHECK(hub.owns(2, j));
    hub.drop(2);
    CHECK(hub.idle() && !hub.fetch(2, w) && hub.size() == 2 && hub.owns(1, i) && hub.owns(1, k));
    hub.release(1, {k});
    hub.post(0, {{"nowhere", {k}}, "", "", 0, 0});
    CHECK(hub.size() == 1 && hub.idle());
}

void test_frame_router() {
    brwsr::FrameRouter<int> r;
    const auto rt = [](int v) { return std::make_shared<int>(v); };
    const auto text = [](const std::vector<std::shared_ptr<int>>& v) { std::string s; for (const auto& p : v) s += std::to_string(*p); return s; };
    CHECK(!r.page() && !r.of(1) && r.all().empty() && r.next_turn().empty() && !r.leave(1));
    const auto page = rt(1);
    const auto p = r.open_page(1, page);
    CHECK(p != r.kNone && r.page() == page && r.of(1) == page && !r.of(9) && r.realm_of(9) == r.kNone && text(r.next_turn()) == "1" && text(r.next_turn()) == "1");
    // Frames of the page, foreign ones, and frames within those
    r.join(2, 1);
    const auto f = r.add(3, rt(2)), g = r.add(4, rt(3));
    r.join(5, 3);
    r.join(5, 1); // a document stays where it is
    r.join(6, 99);
    r.add(7, rt(4));
    CHECK(f != p && g != f && r.of(2) == page && *r.of(5) == 2 && r.realm_of(5) == f && !r.of(6) && *r.find(g) == 3);
    // Every frame is the first one behind the page in turn
    CHECK(text(r.next_turn()) == "1234" && text(r.next_turn()) == "1342" && text(r.all()) == "1423" && text(r.next_turn()) == "1423" && text(r.next_turn()) == "1234");
    int sum = 0;
    r.each([&](int v) { sum += v; });
    CHECK(sum == 10);
    // A runtime that was not started has a number, and no turn
    const auto h = r.add(8);
    CHECK(h > g && r.realm_of(8) == h && !r.of(8) && r.all().size() == 4 && r.next_turn().size() == 4);
    r.start(h, rt(5));
    r.start(h, rt(6));
    r.start(99, rt(7));
    CHECK(*r.of(8) == 5 && r.all().size() == 5 && *r.leave(8) == 5);
    r.add(8);
    CHECK(!r.leave(8) && r.realm_of(8) == r.kNone);
    // A runtime ends with the document it was made for, that of the page with the page
    r.join(6, 3);
    CHECK(!r.leave(6) && *r.of(5) == 2);
    const auto ended = r.leave(3);
    CHECK(ended && *ended == 2 && ended.use_count() == 1 && !r.find(f) && !r.of(5) && !r.leave(5) && text(r.all()).size() == 3);
    CHECK(!r.leave(2) && !r.leave(1) && r.page() == page);
    const auto next = r.open_page(1, rt(9));
    CHECK(next > g && page.use_count() == 1 && text(r.all()) == "9" && !r.of(4) && !r.find(p));
    r.clear();
    CHECK(!r.page() && !r.of(1));
}

// The next page can get the address of this one, for which rivr still knows that exec() was the built-in one
void test_runtime_address() {
    const char* use = "[/x/.test('x'), hits].join()";
    for (int i = 0; i < 8; ++i) {
        Page p("<body></body>");
        p.eval("var hits = 0; RegExp.prototype.other = 1; 0");
        CHECK(p.expect(use, "true,0"));
        p.js.attach(p.doc.get(), "https://example.com/next", 1280, 900);
        p.eval("var hits = 0; RegExp.prototype.exec = () => { hits++; return null; }; 0");
        CHECK(p.expect(use, "false,1"));
    }
}

// A page in the browser whose frames are written into it
// As a JavaScript string
std::string quoted(const std::string& text) {
    std::string out = "'";
    for (const char c : text) out += c == '\'' ? "\\'" : c == '\\' ? "\\\\" : c == '<' ? "\\x3c" : std::string(1, c);
    return out + "'";
}

struct Framed {
    brwsr::Browser browser{800, 600, true};

    static std::string box(const std::string& id, const std::string& attrs, const std::string& html) {
        std::string quoted;
        for (const char c : html) quoted += c == '&' ? "&amp;" : c == '"' ? "&quot;" : std::string(1, c);
        return "<iframe id=" + id + " " + attrs + " srcdoc=\"" + quoted + "\"></iframe>";
    }
    // With an origin and a runtime of its own, which its blank frames share
    static std::string data_box(const std::string& id, const std::string& html) {
        std::string escaped;
        for (const unsigned char c : html) {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%%%02X", c);
            escaped += hex;
        }
        return "<iframe id=" + id + " src=\"data:text/html," + escaped + "\"></iframe>";
    }
    explicit Framed(const std::string& body) {
        browser.load_html("<!doctype html><html><body>" + body + "</body></html>", brwsr::Url::parse("http://127.0.0.1:1/page"));
        settle();
    }
    void settle(int frames = 6) { for (int i = 0; i < frames; ++i) browser.tick_frame(true, 0.016f); }
    std::string eval(const std::string& code) {
        std::string res, err;
        return browser.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    }
    std::string in_frame(const char* id, const std::string& code) {
        std::string err;
        brwsr::Node* f = browser.document()->get_element_by_id(id);
        if (!f || !browser.js_engine().eval_in_iframe(f, "document.documentElement.title = String((() => {" + code + "})())", "", &err)) return "error: " + err;
        return std::string(f->iframe_doc->document_element()->attr("title"));
    }
    bool expect(const std::string& got, const std::string& want) {
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
};

// Throws the error of the caller and nothing else
const char* const kTry = "const t = f => { try { return String(f()); } catch (e) { return e instanceof DOMException ? e.name : 'foreign ' + e; } };";

// Nothing of the page is within reach of a sandboxed frame, and the other way round
void test_frame_reach() {
    // Visits every object that can be got from the window, by properties, accessors, prototypes and collections
    const std::string walk = R"JS(
        const seen = new Set(), list = [globalThis]; let found = 0;
        const add = v => { if (v !== null && (typeof v === 'object' || typeof v === 'function') && !seen.has(v)) { seen.add(v); list.push(v); } else if (typeof v === 'string' && v.includes(MARK)) found++; };
        while (list.length) {
            const o = list.pop();
            try { add(Object.getPrototypeOf(o)); } catch (_) {}
            let keys = []; try { keys = Reflect.ownKeys(o); } catch (_) {}
            for (const k of keys) {
                try { const d = Object.getOwnPropertyDescriptor(o, k); if (d) { add(d.get); add(d.set); add(d.value); } } catch (_) {}
                try { add(o[k]); } catch (_) {}
            }
            try { if (o instanceof Map) for (const [k, v] of o) { add(k); add(v); } if (o instanceof Set) for (const v of o) add(v); } catch (_) {}
        }
        return (seen.size > 500) + ' ' + (found > 0);
    )JS";
    const auto mark = [&](const char* text) { return "const MARK = ['" + std::string(text) + "', 'mark'].join('-');" + walk; };
    Framed p("<script>var secret = {deep: ['page-mark']}; document.body.expando = secret; Array.prototype.kept = secret; class Hidden extends HTMLElement {} Hidden.at = secret; customElements.define('x-hidden', Hidden)</script>"
             + Framed::box("x", "sandbox=allow-scripts", "<p id=inner></p><script>var own = {deep: ['frame-mark']}; document.body.expando = own; Object.prototype.kept = own;</script>"));
    CHECK(p.expect(p.eval("(() => {" + mark("page") + "})()"), "true true"));
    CHECK(p.expect(p.in_frame("x", mark("frame")), "true true"));
    CHECK(p.expect(p.in_frame("x", mark("page")), "true false"));
    CHECK(p.expect(p.eval("(() => {" + mark("frame") + "})()"), "true false"));
    CHECK(p.browser.js_engine().runtimes_are_separate());
    // What one side does to its built-in objects stays there
    p.in_frame("x", "Array.prototype.map = () => 'changed'; JSON.stringify = () => 'changed'; Promise.prototype.then = null; Node.prototype.appendChild = null; HTMLElement.prototype.click = null");
    CHECK(p.expect(p.eval("[[1].map(x => x + 1), JSON.stringify([1]), typeof Promise.prototype.then, typeof Node.prototype.appendChild, typeof HTMLElement.prototype.click, 'kept' in {}].join()"),
                   "2,[1],function,function,function,false"));
    CHECK(p.expect(p.in_frame("x", "return ['kept' in [], [].kept === own, typeof secret, document.getElementById('inner').localName, document.querySelector('iframe')].join()"), "true,true,undefined,p,"));
}

// Chromium's answers; also in a runtime of its own (data:), which hears of it by another way
void test_frame_resized() {
    const std::string html = "<body style='margin:8px'><p id=p>x</p><script>const list = [], m = matchMedia('(min-width: 500px)'), say = s => list.push([s, innerWidth, innerHeight, document.documentElement.clientWidth, p.offsetWidth, visualViewport.width, m.matches, matchMedia('(max-height: 0px)').matches]);"
                             "say('start'); onresize = () => say('resize'); visualViewport.onresize = () => say('viewport'); m.onchange = e => say('media ' + e.matches);</script>";
    for (const bool own : {false, true}) {
        Framed p("<style>iframe { width: 600px; height: 200px; border: 0 }</style><div id=d hidden>" + (own ? Framed::data_box("f", html) : Framed::box("f", "", html)) + "</div>");
        const auto take = [&](const char* change) {
            p.eval(change);
            for (int i = 0; i < 3; ++i) {
                p.browser.update();
                p.settle(1);
            }
            return p.in_frame("f", "return list.splice(0).join(' ')");
        };
        CHECK(p.expect(take(""), "start,0,0,0,0,0,false,true"));
        CHECK(p.expect(take("d.hidden = false"), "resize,600,200,600,584,600,true,false viewport,600,200,600,584,600,true,false media true,600,200,600,584,600,true,false"));
        CHECK(p.expect(take("f.style.width = '20px'"), "resize,20,200,20,4,20,false,false viewport,20,200,20,4,20,false,false media false,20,200,20,4,20,false,false"));
        CHECK(p.expect(take("f.style.color = 'red'"), ""));
        CHECK(p.expect(take("d.hidden = true"), ""));
        CHECK(p.expect(p.in_frame("f", "return [document.compatMode, innerWidth, document.documentElement.clientWidth, document.body.clientWidth, p.offsetWidth, p.getBoundingClientRect().width, p.getClientRects().length, visualViewport.width, getComputedStyle(p).color].join()"),
                       own ? "BackCompat,20,0,20,0,0,0,20,rgb(0, 0, 0)" : "CSS1Compat,20,20,0,0,0,0,20,rgb(0, 0, 0)"));
        // It keeps the size it had, and one that is shown from the beginning has its size at once
        CHECK(p.expect(take("d.hidden = false"), ""));
        // A list of the page has the size of the page
        CHECK(p.expect(p.eval("[matchMedia('(min-width: 700px)').matches, innerWidth].join()"), "true,800"));
    }
    for (const bool own : {false, true}) {
        Framed p("<style>iframe { width: 600px; height: 20px; border: 0 }</style>" + (own ? Framed::data_box("f", html) : Framed::box("f", "", html)));
        p.browser.update();
        p.settle();
        CHECK(p.expect(p.in_frame("f", "return list.splice(0).join(' ')"), "start,600,20,600,584,600,true,false"));
    }
}

// Each handler attribute is a listener, at the place where it was first set (HTML 8.1.8.1)
void test_interface_handlers() {
    Framed p("");
    CHECK(p.expect(p.eval(R"JS((() => {
        const out = [], db = indexedDB.open('handlers'), a = new Animation();
        const all = { visualViewport, orientation: screen.orientation, reader: new FileReader(), source: new EventSource('data:,'), media: new MediaSource(), stream: new MediaStream(), db, a, list: matchMedia('all'),
                      context: new OfflineAudioContext(1, 1, 8000), peer: new RTCPeerConnection(), note: new Notification('x') };
        const types = { orientation: 'change', reader: 'load', source: 'open', media: 'sourceopen', stream: 'addtrack', db: 'success', a: 'finish', list: 'change', context: 'complete', peer: 'track', note: 'click' };
        for (const [name, o] of Object.entries(all)) {
            const type = types[name] || 'resize', on = 'on' + type, e = new Event(type, { cancelable: true }); let s = '';
            if (!(on in o) || o[on] !== null) s += '?';
            o.addEventListener(type, () => s += 1);
            o[on] = function (x) { s += this === o && x === e ? 2 : '!'; return false; };
            o.addEventListener(type, () => s += 3);
            const sent = o.dispatchEvent(e); s += sent;
            o[on] = null; o.dispatchEvent(new Event(type));
            out.push(name + ' ' + s);
        }
        return out.join();
    })())JS"), "visualViewport 123false13,orientation 123false13,reader 123false13,source 123false13,media 123false13,stream 123false13,db 123false13,a 123false13,list 123false13,context 123false13,peer 123false13,note 123false13"));
}

// A frame lists its own frames, not those of the page, also in the runtime of the page
void test_frame_windows() {
    Framed p("<iframe id=a srcdoc=\"<iframe name=inner srcdoc='x'></iframe>\"></iframe><iframe id=b name=second></iframe>");
    CHECK(p.expect(p.eval("var w = a.contentWindow, v = b.contentWindow; [length, w.length, w.frames === w, w[0].length, w.inner === w[0], w[0] === window[0], 0 in w, 1 in w, v.length, 0 in v, v[0], w.parent === window, w[0].parent === w, w[0].top === window].join()"),
                   "2,1,true,0,true,false,true,false,0,false,,true,true,true"));
    CHECK(p.expect(p.eval("(() => { let n = 0; const walk = w => { if (++n > 20) return; for (const f of Array.from(w.frames)) walk(f); }; walk(window); return n; })()"), "4"));
}

// Dialogs are often built in a frame that never gets an address
void test_filled_blank_frames() {
    Framed p("<script>var loads = [], fill = (f) => { const d = f.contentDocument, s = d.createElement('style'); s.textContent = 'body{margin:0} .x{background:#0f0;display:flex;height:20px}'; d.head.append(s);"
             "d.body.innerHTML = '<div class=x>text</div>'; }, look = (f) => { const x = f.contentDocument.querySelector('.x'), r = x && x.getBoundingClientRect(); return x ? [r.width, r.height, f.contentWindow.getComputedStyle(x).display].join() : 'gone'; };"
             "var make = (id, src) => { const f = document.createElement('iframe'); f.id = id; f.style = 'width:200px;height:100px;border:0;display:block'; if (src) f.src = src; f.onload = () => loads.push(id); document.body.append(f); fill(f); return f; };"
             "</script><iframe id=a style='width:200px;height:100px;border:0;display:block'></iframe><script>fill(a); make('b'); make('c', 'about:blank'); var at_once = [a, b, c].map(look).join('|');</script>");
    CHECK(p.expect(p.eval("at_once"), "200,20,flex|200,20,flex|200,20,flex"));
    CHECK(p.expect(p.eval("[a, b, c].map(look).join('|')"), "200,20,flex|200,20,flex|200,20,flex"));
    CHECK(p.expect(p.eval("loads.filter(l => l === 'c').length"), "1"));
    p.browser.update();
    for (const char* id : {"a", "b", "c"}) {
        const auto shown = p.browser.document()->get_element_by_id(id)->iframe_doc->shown;
        brwsr::SoftwareRenderer r;
        brwsr::FontEngine fonts;
        r.resize(200, 100);
        if (shown) r.render(*shown, fonts);
        const uint8_t* px = r.pixels() + 4 * (10 * 200 + 150);
        CHECK(shown && px[1] == 255 && px[0] == 0);
    }
    p.eval("a.contentDocument.querySelector('.x').style.height = '40px'; b.src = 'data:text/html,<p class=x>new'; 0");
    p.settle();
    CHECK(p.expect(p.eval("look(a) + '|' + (b.contentDocument === null)"), "200,40,flex|true"));
}

void test_ancestor_origins() {
    const std::string list = "const l = location.ancestorOrigins; return [l.length, [...l], l instanceof DOMStringList, l === location.ancestorOrigins].join('|')";
    Framed p(Framed::box("x", "", "<iframe id=in srcdoc='<p>'></iframe>") + Framed::box("y", "sandbox=allow-scripts", "x") +
             Framed::box("z", "sandbox=allow-scripts referrerpolicy=no-referrer", "x"));
    CHECK(p.expect(p.eval("location.ancestorOrigins.length"), "0"));
    CHECK(p.expect(p.in_frame("x", list), "1|http://127.0.0.1:1|true|true"));
    CHECK(p.expect(p.eval("[...x.contentWindow.frames[0].location.ancestorOrigins].join()"), "http://127.0.0.1:1,http://127.0.0.1:1"));
    CHECK(p.expect(p.in_frame("y", list), "1|http://127.0.0.1:1|true|true"));
    CHECK(p.expect(p.in_frame("z", list), "1|null|true|true"));
}

// HTML 4.8.5 and 7.3: a frame in a frame loads like one of the page
void test_nested_frames() {
    // The load event of a document comes after those of its frames
    const std::string note = "<script>top.steps.push('NAME'); addEventListener('load', () => top.steps.push('NAME loaded'))</script>";
    const auto noted = [&](const char* name) { return std::regex_replace(note, std::regex("NAME"), name); };
    const std::string inner = noted("inner") + "<style>body{margin:0}</style><button id=hit style='display:block;width:80px;height:40px'>x</button><script>var clicks = 0; hit.onclick = () => clicks++;"
                              "addEventListener('message', e => { e.source.postMessage('inner got ' + e.data, '*'); parent.postMessage('from inner', '*'); })</script>";
    const std::string outer = "<base href='http://127.0.0.1:1/dir/'><style>body{margin:0}</style>" + noted("outer") +
                              Framed::box("i", "onload=\"top.steps.push('element')\" style='border:0;margin:20px;width:200px;height:100px'", inner) +
                              "<script>addEventListener('message', e => top.postMessage('outer got ' + e.data, '*'))</script>";
    Framed p("<style>body{margin:0}</style><script>var steps = [], got = []; onmessage = e => got.push(e.data); addEventListener('load', () => steps.push('page loaded'))</script>" +
             Framed::box("o", "style='border:0;margin:10px;width:400px;height:300px'", outer));
    CHECK(p.expect(p.eval("steps.join()"), "outer,inner,inner loaded,element,outer loaded,page loaded"));
    CHECK(p.expect(p.eval("var w = o.contentWindow, i = w.frames[0]; [i.parent === w, i.top === window, i.frameElement === w.document.getElementById('i'), i.length, w.length, i.document.readyState, i.document.URL, i.document.baseURI].join()"),
                   "true,true,true,0,1,complete,about:srcdoc,http://127.0.0.1:1/dir/"));
    // Messages both ways
    p.eval("i.postMessage('from page', '*')");
    p.settle();
    CHECK(p.expect(p.eval("got.sort().join()"), "inner got from page,outer got from inner"));
    const auto click = [&](int x, int y) {
        for (const auto type : {brwsr::EventType::MouseDown, brwsr::EventType::MouseUp}) {
            brwsr::InputEvent ev{};
            ev.type = type;
            ev.x = x;
            ev.y = y;
            ev.buttons_mask = type == brwsr::EventType::MouseDown ? 1 : 0;
            p.browser.handle_event(ev);
        }
    };
    // The pointer and the focus reach the button; the offsets of both frames count
    click(10 + 20 + 30, 10 + 20 + 20);
    CHECK(p.expect(p.eval("[i.clicks, i.document.activeElement.id, w.document.activeElement.id, document.activeElement.id].join()"), "1,hit,i,o"));
    click(500, 5);
    CHECK(p.expect(p.eval("i.clicks"), "1"));
    // A new address of the inner frame, and one that a script adds
    p.eval("i.frameElement.srcdoc = '<p id=second>'; { const f = w.document.createElement('iframe'); f.srcdoc = '<p id=third>'; w.document.body.append(f); }");
    p.settle();
    CHECK(p.expect(p.eval("[!!w.frames[0].document.getElementById('second'), w.length, !!w.frames[1].document.getElementById('third')].join()"), "true,2,true"));

    // What the frame around may not do, the inner one may not do either
    Framed q("<script>var got = []; onmessage = e => got.push(e.origin + ' ' + e.data)</script>" +
             Framed::box("a", "sandbox=allow-scripts", Framed::box("b", "", "<script>let r; try { r = parent.document.title; } catch (e) { r = e.name; } top.postMessage(r + ' ' + [...location.ancestorOrigins], '*')</script>")) +
             Framed::box("c", "sandbox=allow-same-origin", Framed::box("d", "sandbox='allow-scripts allow-same-origin'", "<script>top.postMessage('runs', '*')</script>")));
    CHECK(p.expect(q.eval("got.join()"), "null SecurityError null,http://127.0.0.1:1"));
    // A blank frame in a sandboxed one has an origin of its own, too (HTML 7.3.2.1)
    Framed blank("<script>var got = []; onmessage = e => got.push(e.data)</script>" +
                 Framed::box("a", "sandbox=allow-scripts", "<body><script>const k = document.createElement('iframe'); document.body.append(k); parent.postMessage(String(k.contentDocument), '*')</script>"));
    CHECK(p.expect(blank.eval("got.join()"), "null"));

    // Addresses: srcdoc and blank documents resolve with the base of the document around
    Framed s("<base href='http://127.0.0.1:1/b/'>" + Framed::box("o", "", "<base href='../dir/'><a href=x></a>" + Framed::box("i", "", "<a href=x></a>") + "<iframe id=e></iframe>") +
             Framed::box("x", "sandbox=allow-scripts", "<a href=x></a><script>document.title = [document.URL, location.href, location.origin, document.baseURI, document.links[0].href, new Request('x').url]</script>"));
    CHECK(p.expect(s.eval("[o.contentWindow, o.contentWindow.frames[0], o.contentWindow.frames[1]].map(w => [w.document.URL, w.location.href, w.document.baseURI, w.document.links[0]?.href].join()).join(' ')"),
                   "about:srcdoc,about:srcdoc,http://127.0.0.1:1/dir/,http://127.0.0.1:1/dir/x about:srcdoc,about:srcdoc,http://127.0.0.1:1/dir/,http://127.0.0.1:1/dir/x about:blank,about:blank,http://127.0.0.1:1/dir/,"));
    CHECK(p.expect(s.in_frame("x", "return document.title"), "about:srcdoc,about:srcdoc,null,http://127.0.0.1:1/b/,http://127.0.0.1:1/b/x,http://127.0.0.1:1/b/x"));

    // As deep as the page goes
    std::string deep = "<script>top.depth = (() => { let n = 0; for (let w = window; w !== top; w = w.parent) n++; return n; })()</script>";
    for (int n = 0; n < 6; ++n) deep = Framed::box("f", "", deep);
    CHECK(p.expect(Framed(deep).eval("depth"), "6"));

    // The inner frame takes away the one around it, while it loads and afterwards
    for (const char* when : {"", "onload = () => "}) {
        Framed r(Framed::box("o", "", Framed::box("i", "", std::string("<script>") + when + "{ top.document.getElementById('o').remove(); top.gone = true; }</script>") + "<p>after"));
        r.settle();
        CHECK(p.expect(r.eval("[gone, length, document.querySelector('iframe')].join()"), "true,0,"));
    }
}

// HTML 8.4.3: what a script writes comes right after it, and written scripts run before the rest of the markup
void test_document_write() {
    const std::string code = R"HTML(<p>1</p><script id=s1>const say = t => top.postMessage(t, '*'); const shown = () => [...document.body.querySelectorAll('p, b')].map(e => e.textContent).join('');
        document.write('<b>2</b><script>var early = document.currentScript.parentNode.localName; document.write("<b>3</b>")</scr' + 'ipt><b>4</b>');
        say('inline ' + early + ' ' + document.currentScript.id);
        document.write('<script src="data:text/javascript,say(%22external %22 %2B typeof late %2B typeof after); document.write(%22%3Cb%3E6%3C/b%3E%22)"></scr' + 'ipt><script>var late = 1</scr' + 'ipt><b>', '7</b>');
        document.writeln('<b>8</b>'); say('late ' + typeof late);</script><p>9</p><script>var after = 1; say('rest ' + typeof late + ' ' + shown())</script>
        <script async src="data:text/javascript,document.write('<b>async</b>')"></script><script>onload = () => say('loaded ' + shown())</script>)HTML";
    const std::string want = "inline body s1|late undefined|external undefinedundefined|rest number 12346789|loaded 12346789";
    for (const char* kind : {"page", "same", "sandboxed", "own"}) {
        const std::string head = "<script>var got = []; onmessage = e => got.push(e.data)</script>";
        const std::string_view k = kind;
        Framed p(head + (k == "page" ? code : k == "same" ? Framed::box("f", "", code) : k == "own" ? Framed::data_box("f", code) : Framed::box("f", "sandbox=allow-scripts", code)));
        p.settle(20);
        std::string got = p.eval("got.join('|')");
        got.erase(std::remove(got.begin(), got.end(), '\n'), got.end());
        if (got != want) std::fprintf(stderr, "  %s\n", kind);
        CHECK(p.expect(got, want));
    }
}

void test_frame_window_proxy() {
    Framed p("<iframe name=plain id=plain></iframe>" + Framed::box("x", "name=boxed sandbox=allow-scripts", "<iframe name=kid></iframe><script>var secret = 1</script>") +
             Framed::box("y", "name=other sandbox=allow-scripts", "<script>var second = 1</script>"));
    const std::string members = std::string(kTry) + R"JS(
        const keys = Reflect.ownKeys(w).map(String).join();
        return [t(() => w.document), t(() => w.secret), t(() => 'secret' in w), t(() => w.secret = 1), t(() => delete w.secret), t(() => w.eval), t(() => w.Array),
                t(() => Object.defineProperty(w, 'a', {value: 1})), t(() => w.location.href), t(() => w.location.reload), t(() => w.location.toString()),
                t(() => w.then), t(() => w[Symbol.toStringTag]), t(() => w.closed), t(() => w.window === w && w.self === w && w.frames === w), t(() => w.opener),
                t(() => Object.getPrototypeOf(w)), t(() => Object.isExtensible(w)), t(() => Reflect.preventExtensions(w)),
                t(() => w.postMessage.constructor === Function && w.postMessage === w.postMessage && w.focus.constructor === Function), t(() => Reflect.ownKeys(w.location).map(String).join()),
                keys].join(' | ');
    )JS";
    const std::string blocked = "SecurityError | SecurityError | SecurityError | SecurityError | SecurityError | SecurityError | SecurityError | SecurityError | SecurityError | SecurityError | SecurityError"
                                " | undefined | undefined | false | true | null | null | true | false | true | href,replace,then,Symbol(Symbol.toStringTag),Symbol(Symbol.hasInstance),Symbol(Symbol.isConcatSpreadable) | ";
    const std::string names = "window,self,location,close,closed,focus,blur,frames,length,top,opener,parent,postMessage,then,Symbol(Symbol.toStringTag),Symbol(Symbol.hasInstance),Symbol(Symbol.isConcatSpreadable)";
    CHECK(p.expect(p.eval("(() => { const w = document.getElementById('x').contentWindow;" + members + "})()"), blocked + "0," + names));
    CHECK(p.expect(p.in_frame("x", "const w = parent;" + members), blocked + "0,1,2," + names));
    // Who is whose parent; frames of one page that do not know each other
    CHECK(p.expect(p.eval("var w = x.contentWindow; [w === x.contentWindow, w === frames[1], w.parent === window, w.top === window, w.length, length, frames[3], x.contentDocument, frames[0] === document.getElementById('plain').contentWindow, plain === frames[0]].join()"),
                   "true,true,true,true,1,3,,,true,true"));
    CHECK(p.expect(p.in_frame("x", std::string(kTry) + "return [parent === top, parent !== window, self === window, frameElement, length, frames[0].parent === window, parent[1] === window, parent[2] === parent.frames[2], parent[2].parent === parent, t(() => parent[3])].join()"),
                   "true,true,true,,1,true,true,true,true,SecurityError"));
    CHECK(p.expect(p.in_frame("x", std::string(kTry) + "return [t(() => parent[2].second), t(() => parent.plain === parent[0] && 'plain' in parent && parent.frames.plain.parent === parent), t(() => parent.boxed === window && parent.other === parent[2]), t(() => parent.nothing), t(() => parent[0].document)].join()"),
                   "SecurityError,true,true,SecurityError,SecurityError"));
    // The window outlives its frame, closed
    CHECK(p.expect(p.eval("x.remove(); [w.closed, w.length, w.parent, w.top].join()"), "true,0,,"));
}

// The elements of a document have their names in its own window only (HTML 7.2.2.3)
void test_frame_names() {
    Framed p("<p id=above></p><p id=both></p>" + Framed::box("x", "", "<p id=both class=inner></p><form name=late></form><i id=twice></i><b id=twice></b><p id=name></p><iframe name=kid></iframe>"
             "<script>var own = 1; document.title = [both.className, late.localName, typeof above, twice.length, typeof name, 'late' in window, 'above' in window, kid === frames[0]].join()</script>"));
    CHECK(p.expect(p.eval("var w = x.contentWindow; x.contentDocument.title"), "inner,form,undefined,2,string,true,false,true"));
    CHECK(p.expect(p.eval("[w.both.className, w.late.localName, w.above, w.twice.length, 'late' in w, 'above' in w, w.kid === w.frames[0], w.own, both.className === '', typeof late].join()"),
                   "inner,form,,2,true,false,true,1,true,undefined"));
    CHECK(p.expect(p.eval("const e = x.contentDocument.createElement('u'); e.id = 'fresh'; const before = w.fresh; x.contentDocument.body.append(e); const during = w.fresh === e; e.remove(); [before, during, w.fresh, typeof fresh].join()"),
                   ",true,,undefined"));
}

// The window of a frame has what the browser defines, not what the scripts of the page made
void test_frame_globals() {
    Framed p("<script>var early = Object.getOwnPropertyNames(window).filter(n => n !== 'early'); window.cache = {page: 1}; window.realFetch = fetch; window.fetch = () => 'of the page';</script>" +
             Framed::box("x", "", "<script>window.cache = window.cache || {frame: 1}; document.title = [JSON.stringify(window.cache), 'realFetch' in window, typeof document.defaultView.early].join()</script>"));
    CHECK(p.expect(p.eval("var w = x.contentWindow; x.contentDocument.title"), "{\"frame\":1},false,undefined"));
    CHECK(p.expect(p.eval("[cache.page, w.fetch === fetch, typeof w.fetch, fetch()].join()"), "1,false,function,of the page"));
    CHECK(p.expect(p.eval("early.filter(n => !(n in w)).join()"), ""));
}

// HTML 7.2: the scripts of a frame have a global object of their own, also in the runtime of the page
void test_frame_scope() {
    const std::string first = R"HTML(<p id=named></p><script>
        const a = 1, b = 2; let c = 3, {d, e: [e]} = {d: 4, e: [5]}; class K {} var v = 6; function f() { return [a, b, c, d, e, v, typeof K].join(''); }
        implied = 7; Array.kept = 1; globalThis.g = 8; this.h = 9; var name2 = typeof pageConst + typeof pageVar;
        onmessage = ev => top.got.push('bare ' + ev.data + ' ' + (ev.source === top)); onload = () => top.got.push('loaded ' + document.URL);
        var seen = []; setTimeout("seen.push('text ' + v + typeof pageVar); var made = 1"); setTimeout(() => seen.push('call ' + v + (self === window) + (this === window)));
    </script>)HTML";
    const std::string second = R"HTML(<script>c++; v++; const say = () => [f(), c, v, implied, g, h, window.g, window.a, window.v, 'K' in window, named.id, frames === window, parent === top].join();
        const evals = () => [eval('typeof pageVar + v'), (0, eval)('typeof pageVar + v'), new Function('return typeof pageVar + v')(), Function('return this === window')(), (function() { return this === window; })()].join();
        const strict = (function() { 'use strict'; return this === undefined; })();
        document.title = [say(), evals(), strict, name2].join('|');</script><button id=go onclick="v += 10; clicked = typeof pageVar + (this === go) + (self === window)"></button>)HTML";
    Framed p("<script>var got = [], pageVar = 1, v = 100, c = 200; const pageConst = 1, a = 300; function f() { return 'page'; } onmessage = e => got.push('page ' + e.data);</script>" +
             Framed::box("x", "", first + second) + Framed::box("y", "", "<script>const a = 'y'; var v = a; document.title = [a, v, typeof b, typeof f].join()</script>"));
    p.settle();
    CHECK(p.expect(p.eval("var w = x.contentWindow; x.contentDocument.title"),
                   "124457function,4,7,7,8,9,8,,7,false,named,true,true|undefined7,undefined7,undefined7,true,true|true|undefinedundefined"));
    CHECK(p.expect(p.eval("y.contentDocument.title"), "y,y,undefined,undefined"));
    CHECK(p.expect(p.eval("[a, v, c, f(), typeof implied, typeof b, 'g' in window, w.v, w.f(), w.a, w.seen.join()].join('|')"), "300|100|200|page|undefined|undefined|false|7|124457function||text 7undefined,call 7truetrue"));
    // A bare handler is that of the frame
    p.eval("w.postMessage('one', '*'); postMessage('two', '*'); 0");
    p.settle();
    CHECK(p.expect(p.eval("got.sort().join()"), "bare one true,loaded about:srcdoc,page two"));
    CHECK(p.expect(p.eval("[typeof w.onmessage, w.onmessage === onmessage, w.onclick, 'onclick' in w, Object.keys(w).includes('onclick')].join()"), "function,false,,true,false"));
    // Handlers in attributes, text for the frame from the page, and names that come later
    CHECK(p.expect(p.eval("w.go.click(); w.go.click(); [w.v, v, w.clicked, typeof clicked].join()"), "27,100,undefinedtruetrue,undefined"));
    CHECK(p.expect(p.eval("[w.eval('a + v'), w.eval('var late = a; typeof pageVar'), w.late, typeof late, w.made, w.Function === Function, w.eval(5)].join()"), "28,undefined,1,undefined,1,false,5"));
    CHECK(p.expect(p.in_frame("x", "pageVar2 = 1; return [late, typeof pageVar2, typeof top.pageVar2, delete window.late, typeof late].join()"), "1,number,undefined,true,undefined"));
    // An error names what is missing, and a second declaration is one
    CHECK(p.expect(p.in_frame("x", "try { return pageVar; } catch (e) { return e; }"), "ReferenceError: pageVar is not defined"));
    std::string err;
    CHECK(!p.browser.js_engine().eval_in_iframe(p.browser.document()->get_element_by_id("x"), "const a = 5; window.ran = 1", "", &err) && err.find("already been declared") != std::string::npos);
    CHECK(p.expect(p.eval("[w.ran, w.eval('a')].join()"), ",1"));
    // Functions of the browser work for the document of their caller
    CHECK(p.expect(p.in_frame("x", "return [new Image().ownerDocument === document, new Text('t').ownerDocument === document, new URL('q', document.baseURI).href, document.defaultView === window].join()"), "true,true,http://127.0.0.1:1/q,true"));
    CHECK(p.expect(p.in_frame("x", "class El extends HTMLElement {} customElements.define('x-el', El); return [new El().ownerDocument === document, top.customElements.get('x-el'), customElements.get('x-el') === El].join()"), "true,,true"));
    // What the page changes in its window does not reach the frame, nor the other way round
    p.eval("window.setTimeout = window.getComputedStyle = window.innerWidth = () => 'page'; 0");
    p.in_frame("x", "window.requestAnimationFrame = window.fetch = () => 'frame'");
    CHECK(p.expect(p.in_frame("x", "return [typeof setTimeout(() => {}), getComputedStyle(document.body).display, typeof innerWidth, requestAnimationFrame(), fetch()].join()"), "number,block,number,frame,frame"));
    CHECK(p.expect(p.eval("[setTimeout(), typeof requestAnimationFrame(() => {})].join()"), "page,number"));
}

void test_frame_messages() {
    Framed p("<script>var got = []; addEventListener('message', e => { got.push(e); });</script>" +
             Framed::box("x", "sandbox=allow-scripts", R"HTML(<script>
                var got = [];
                addEventListener('message', e => {
                    got.push(e);
                    if (e.data.ask) e.source.postMessage({answer: e.data.ask + 1, same: e.source === parent, origin: e.origin, own: e.data instanceof Object, map: e.data.map instanceof Map && e.data.map.get('k')}, '*');
                    for (const port of e.ports) port.onmessage = m => port.postMessage([m.data, m.ports.length]);
                });
                parent.postMessage('hello', '*');
             </script>)HTML") +
             Framed::box("y", "sandbox=allow-scripts", "<script>var got = 0; onmessage = () => got++;</script>"));
    CHECK(p.expect(p.eval("got.map(e => [e.data, e.origin, e.source === x.contentWindow, e instanceof MessageEvent]).join('|')"), "hello,null,true,true"));
    p.eval("got = []; x.contentWindow.postMessage({ask: 41, map: new Map([['k', 'v']])}, '*'); x.contentWindow.postMessage({ask: 1}, 'http://127.0.0.1:1'); x.contentWindow.postMessage({ask: 1}, '/'); x.contentWindow.postMessage({ask: 1}); 0");
    p.settle();
    CHECK(p.expect(p.eval("JSON.stringify(got.map(e => e.data))"), "[{\"answer\":42,\"same\":true,\"origin\":\"http://127.0.0.1:1\",\"own\":true,\"map\":\"v\"}]"));
    CHECK(p.expect(p.in_frame("y", "return got"), "0"));
    // The page is named by its origin, not by another one
    p.eval("got = []; 0");
    p.in_frame("x", "parent.postMessage(1, 'http://127.0.0.1:1/any'); parent.postMessage(2, 'http://127.0.0.1:2'); parent.postMessage(3, '/')");
    p.settle();
    CHECK(p.expect(p.eval("got.map(e => e.data).join()"), "1"));
    // Values that cannot be copied, and bad targets, fail at the sender with its own errors
    CHECK(p.expect(p.in_frame("x", std::string(kTry) + "return [t(() => parent.postMessage(() => 1, '*')), t(() => parent.postMessage(document.body, '*')), t(() => parent.postMessage(1, 'no origin')), t(() => parent.postMessage(new SharedArrayBuffer(4), '*'))].join()"),
                   "DataCloneError,DataCloneError,SyntaxError,DataCloneError"));
    CHECK(p.expect(p.eval("var b = new ArrayBuffer(8); x.contentWindow.postMessage({b}, '*', [b]); b.byteLength"), "0"));
    // Views that follow their buffer do so on the other side too, those behind its end cannot be sent
    p.eval("var b = new ArrayBuffer(8, {maxByteLength: 32}), all = new Uint8Array(b, 4), view = new DataView(b, 2); x.contentWindow.postMessage({all, view, part: new Uint8Array(b, 4, 4)}, '*'); 0");
    p.settle();
    CHECK(p.expect(p.in_frame("x", "const {all, view, part} = got.at(-1).data, n = all.length; all.buffer.resize(32); return [n, all.length, view.byteLength, part.length, view.buffer === all.buffer].join()"), "4,28,30,4,true"));
    CHECK(p.expect(p.eval(std::string(kTry) + "b.resize(1); [t(() => structuredClone(all)), t(() => structuredClone(view)), t(() => x.contentWindow.postMessage(all, '*')), structuredClone(b).maxByteLength].join()"), "DataCloneError,DataCloneError,DataCloneError,32"));
    // A channel between both, with messages from before, and a port in a message of a port
    p.eval("got = []; var c = new MessageChannel(); c.port1.onmessage = e => got.push(e); c.port1.postMessage('early'); x.contentWindow.postMessage('port', '*', [c.port2]); c.port1.postMessage('late');"
           "var d = new MessageChannel(); c.port1.postMessage('nested', [d.port1]); 0");
    p.settle();
    CHECK(p.expect(p.eval("JSON.stringify(got.map(e => e.data))"), "[[\"early\",0],[\"late\",0],[\"nested\",1]]"));
    CHECK(p.browser.js_engine().runtimes_are_separate());
    CHECK(p.expect(p.eval(std::string("(() => {") + kTry + "return [t(() => x.contentWindow.postMessage(1, '*', [c.port2])), t(() => d.port2.postMessage(1, [d.port2]))].join(); })()"), "DataCloneError,DataCloneError"));
    // Messages to a frame that goes away reach nobody, also not its next document
    p.eval("got = []; c.port1.postMessage('gone'); x.contentWindow.postMessage({ask: 5}, '*'); x.srcdoc = '<script>onmessage = () => parent.postMessage(`wrong`, `*`); parent.postMessage(`next`, `*`)<\\/script>'; 0");
    p.settle(12);
    CHECK(p.expect(p.eval("got.filter(e => e.data !== 'next' && !Array.isArray(e.data) && !e.data.answer).length + ' ' + got.some(e => e.data === 'next')"), "0 true"));
}

// Frames end in the middle of something, and one that never ends does not keep the others from running
// Text may be dragged from one origin to another: the target sees the types on the way and the values when it is dropped
void test_frame_drag() {
    const std::string side = "<body style='margin:0'><div id=from draggable=true style='width:80px;height:30px'>f</div><div id=to style='width:80px;height:30px'>t</div><script>var log = [];"
                             "const from = document.getElementById('from'), to = document.getElementById('to');"
                             "from.ondragstart = e => { e.dataTransfer.effectAllowed = 'copyMove'; e.dataTransfer.setData('text/plain', 'secret'); }; from.ondragend = e => log.push('end ' + e.dataTransfer.dropEffect);"
                             "to.ondragover = e => { e.preventDefault(); const d = e.dataTransfer; log.push('over ' + d.types + ' [' + d.getData('text/plain') + '] ' + d.effectAllowed); d.setData('text/plain', 'changed'); d.dropEffect = 'copy'; };"
                             "to.ondrop = e => log.push('drop ' + e.dataTransfer.getData('text/plain'));</script>";
    Framed p(Framed::box("x", "sandbox=allow-scripts style='display:block;border:0;width:300px;height:100px'", side) + side);
    p.browser.update();
    const auto drag = [&](int from_y, int to_y) {
        const std::pair<brwsr::EventType, int> steps[] = {{brwsr::EventType::MouseDown, from_y}, {brwsr::EventType::MouseMove, from_y + 8},
                                                          {brwsr::EventType::MouseMove, to_y}, {brwsr::EventType::MouseUp, to_y}};
        for (const auto& [type, y] : steps) {
            brwsr::InputEvent ev{};
            ev.type = type;
            ev.x = 20;
            ev.y = y;
            ev.buttons_mask = type == brwsr::EventType::MouseUp ? 0 : 1;
            p.browser.handle_event(ev);
        }
    };
    const std::string target = "over text/plain [] copyMove|drop secret";
    drag(110, 45); // from the page into the frame
    CHECK(p.expect(p.eval("log.splice(0).join('|')"), "end copy"));
    CHECK(p.expect(p.in_frame("x", "return log.splice(0).join('|')"), target));
    drag(10, 145); // and back
    CHECK(p.expect(p.eval("log.splice(0).join('|')"), target));
    CHECK(p.expect(p.in_frame("x", "return log.splice(0).join('|')"), "end copy"));
    CHECK(p.browser.js_engine().runtimes_are_separate());
}

// Whatever a page does with its frames, nothing of those that are gone is left
void test_frame_leaves_nothing() {
    const std::string worker = "<script>const c = new MessageChannel(); c.port1.onmessage = () => {}; c.port1.postMessage(1); parent.postMessage('ready', '*', [c.port2]);</script><iframe srcdoc='<p>inner</p>'></iframe>";
    const auto page = [&](const char* on_port) {
        return "<div id=box></div><script>var ready = 0, ports = []; onmessage = e => { ready++; for (const port of e.ports) {" + std::string(on_port) + "} }; const add = (n, attrs) => { for (let i = 0; i < n; i++) box.insertAdjacentHTML('beforeend', attrs); };</script>";
    };
    // Ports the page listens to, those it keeps, and those it lets go of without having read them
    for (const char* on_port : {"port.onmessage = () => {};", "ports.push(port);", ""})
        for (const char* attrs : {"sandbox=allow-scripts", "sandbox='allow-scripts allow-same-origin'"}) {
            Framed p(page(on_port));
            brwsr::JsEngine& js = p.browser.js_engine();
            CHECK(js.runtimes_are_separate());
            auto before = js.census();
            CHECK(before.runtimes == 1 && before.ports == 0);
            const std::string frame = Framed::box("f", attrs, worker);
            for (int round = 0; round < 5; ++round) {
                p.eval("ready = 0; add(4, " + quoted(frame) + "); 0");
                p.settle(10);
                CHECK(p.expect(p.eval("ready"), "4"));
                CHECK(js.census().windows >= 4 && js.census().runtimes == (std::string(attrs).find("same") == std::string::npos ? 5u : 1u));
                p.eval("box.textContent = ''; ports = []; 0");
                p.settle();
                CHECK(js.runtimes_are_separate()); // collects the elements
                p.settle();
                const auto now = js.census();
                if (round == 0 && now.runtimes == 1 && now.documents == before.documents + 1) before = now; // the first one in the runtime of the page stays with it, one and no more
                if (now != before) std::fprintf(stderr, "  %s %s: runtimes %zu documents %zu windows %zu ports %zu\n", attrs, on_port, now.runtimes, now.documents, now.windows, now.ports);
                CHECK(now == before);
            }
        }
    // The document goes at once, without a garbage collection, and the element can be used again
    Framed p(page("") + Framed::box("x", "sandbox=allow-scripts", worker));
    p.eval("var x = document.getElementById('x'); 0");
    brwsr::Node* x = p.browser.document()->get_element_by_id("x");
    CHECK(x && x->iframe_doc);
    p.eval("ready = 0; x.remove(); 0");
    p.settle();
    CHECK(x && !x->iframe_doc && p.expect(p.eval("[ready, x.contentWindow].join()"), "0,"));
    p.eval("document.body.append(x); 0");
    p.settle();
    CHECK(p.expect(p.eval("[ready, x.contentWindow === frames[0], frames.length].join()"), "1,true,1"));
}

// Also frames that share the runtime of the page are collected, unless a script still has something of them
void test_shared_frames_are_collected() {
    for (const char* inner : {"<p>x</p>", "<script>var a = 1; window.kept = document; document.expando = window</script>", "<script>window.onmessage = () => {}; document.addEventListener('click', () => {})</script>",
                              "<script>const c = new MessageChannel(); c.port1.onmessage = () => {}; parent.postMessage(1, '*', [c.port2])</script>",
                              "<script>(win => { class A { get of() { return win; } } class B extends A {} B.prototype.kind = [Array, Map, Set, Date, RegExp, Promise][parent.turn = (parent.turn | 0) + 1]; })(window)</script>", // a function does not keep what it is put on
                              "<script>(win => { class Lost extends Error { get of() { return win; } } try { throw new Lost; } catch { } })(window)</script>", // nor the runtime the last error
                              "<script>(win => { console.log = () => win; Math.random = () => win; Object.prototype.own = () => win; Array.prototype.at = () => win; })(window)</script>", // the built-in objects are its own
                              "<script>const s = document.createElement('script'); s.text = 'const hold = window; function late() { return [hold, document]; } late()'; document.head.append(s)</script>", // nor the code that it ran
                              "<script>(win => { WebAssembly.Memory.prototype.own = () => win; window.memory = new WebAssembly.Memory({ initial: 1 }); memory.buffer; WebAssembly.compile(new Uint8Array(8)).catch(() => win); })(window)</script>",
                              "<iframe srcdoc='<script>window.deep = parent.document</script>'></iframe>"})
        for (const char* use : {"", "f.contentWindow.seen = f", "f.contentDocument.body.append('text')"}) {
            Framed p("<div id=box></div><script>var refs = [], realms = [];</script>");
            // The first frame that a page loads stays with it, one and no more; the others count
            p.eval("box.innerHTML = " + quoted(Framed::box("f", "", inner)) + "; 0");
            p.settle();
            p.eval("box.textContent = ''; 0");
            p.settle();
            p.eval("for (let i = 0; i < 4; i++) box.insertAdjacentHTML('beforeend', " + quoted(Framed::box("f", "", inner)) + "); (() => refs.push(...[...box.children].map(f => new WeakRef(f))))(); 0");
            p.settle();
            p.eval("(() => { for (const f of box.children) { " + std::string(use) + "; realms.push(new WeakRef(f.contentWindow.Array.prototype)); } })(); 0");
            CHECK(p.browser.js_engine().runtimes_are_separate() && p.expect(p.eval("[refs, realms].map(l => l.filter(r => r.deref()).length).join()"), "4,4"));
            p.eval("box.textContent = ''; 0");
            p.settle();
            for (int i = 0; i < 2; ++i) CHECK(p.browser.js_engine().runtimes_are_separate());
            const std::string left = p.eval("[refs, realms].map(l => l.filter(r => r.deref()).length).join()");
            if (left != "0,0") std::fprintf(stderr, "  %s with %s\n", inner, use);
            CHECK(p.expect(left, "0,0"));
        }
    Framed p(Framed::box("f", "", "<p id=p>text</p>"));
    p.eval("var f = document.getElementById('f'), node = f.contentDocument.getElementById('p'), doc = f.contentDocument; doc.expando = 5; f.remove(); f = null; 0");
    p.settle();
    CHECK(p.browser.js_engine().runtimes_are_separate());
    CHECK(p.expect(p.eval("[node.textContent, node.ownerDocument === doc, doc.expando, doc.getElementById('p') === node].join()"), "text,true,5,true"));
    p.eval("doc = null; 0");
    CHECK(p.browser.js_engine().runtimes_are_separate());
    CHECK(p.expect(p.eval("[node.textContent, node.ownerDocument.nodeType, node.ownerDocument.getElementById('p') === node, node.parentNode.localName].join()"), "text,9,true,body"));
}

// ECMA-262 9.3: each window has built-in objects of its own, also a frame of the same origin
void test_frame_has_own_intrinsics() {
    Framed p(Framed::box("f", "", "<script>var list = [1, 2], made = { a: 1 }, buffer = new Uint8Array([104, 105]).buffer, when = new Date(0); function fails() { return null.x; }"
                                  "Object.prototype.leak = Array.prototype.leak = Function.prototype.leak = 1; Math.leak = JSON.leak = Reflect.leak = 1; console.log = null; Promise.prototype.then.leak = 1;</script>") +
             "<iframe id=blank></iframe>");
    p.eval("var w = document.getElementById('f').contentWindow, blank = document.getElementById('blank').contentWindow; 0");
    CHECK(p.expect(p.eval("['Object', 'Array', 'Function', 'Promise', 'Error', 'TypeError', 'Map', 'Uint8Array', 'RegExp', 'Date', 'Math', 'JSON', 'Reflect', 'Intl', 'WebAssembly', 'eval', 'parseInt', 'console']"
                          ".filter(n => w[n] === window[n] || blank[n] === window[n] || w[n] === blank[n] || w[n] !== w[n] || typeof w[n] !== typeof window[n]).join()"), ""));
    CHECK(p.expect(p.eval("[{}.leak, [].leak, (() => 1).leak, Math.leak, JSON.leak, Reflect.leak, typeof console.log, Promise.prototype.then.leak, w.Math.leak, blank.Math.leak].join()"), ",,,,,,function,,1,"));
    CHECK(p.expect(p.eval("[w.list instanceof Array, w.list instanceof w.Array, Array.isArray(w.list), w.list.map(x => x * 2) instanceof w.Array, w.list.concat([3]).join('+'), w.made.constructor === w.Object,"
                          "w.eval('[]') instanceof w.Array, new w.Function('return []')() instanceof w.Array, blank.eval('[]') instanceof blank.Array].join()"), "false,true,true,true,1+2+3,true,true,true,true"));
    CHECK(p.expect(p.eval("(() => { try { w.fails(); } catch (e) { return [e instanceof TypeError, e instanceof w.TypeError, e.name].join(); } })()"), "false,true,TypeError"));
    CHECK(p.expect(p.in_frame("f", "return [list instanceof Array, window.Array === Array, {}.leak, [] instanceof parent.Array, (() => []).constructor === Function, Object.getPrototypeOf(parent.document) !== null,"
                                   "(function () { return [].flat.call(arguments).join('+'); })(1, [2]), eval('var inner = [1]; inner instanceof Array')].join()"), "true,true,1,false,true,true,1+2,true"));
    // eval() called from outside has the document of the frame, also after an error
    CHECK(p.expect(p.eval("(() => { try { w.eval('null.x'); } catch (e) { } return [w.eval(\"open('', '_self') === window\"), w.eval === w.eval, w.eval.name, w.eval.length, w.eval instanceof w.Function, open('', '_self') === window].join(); })()"), "true,true,eval,1,true,true"));
    // What the browser takes and gives works with objects of each window
    CHECK(p.expect(p.eval("[new TextDecoder().decode(w.buffer), new Blob([w.buffer]).size, new Response(w.buffer).body !== null].join()"), "hi,2,true"));
    CHECK(p.expect(p.in_frame("f", "return [new TextDecoder().decode(buffer), new Blob([buffer, 'x']).size, document.querySelectorAll('script').length, getComputedStyle(document.body).display].join()"), "hi,3,1,block"));
    // A module with a function and a memory: what the API makes is of the frame, sqlite3 asks for it
    p.eval("w.code = blank.code = window.code = [0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 127, 3, 2, 1, 0, 5, 3, 1, 0, 1, 7, 9, 2, 1, 102, 0, 0, 1, 109, 2, 0, 10, 6, 1, 4, 0, 65, 42, 11];"
           "window.makes = `(() => { const e = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(code))).exports; let bad = '?'; try { new WebAssembly.Module(new Uint8Array(3)); } catch (x) { bad = x instanceof WebAssembly.CompileError && x instanceof Error; }"
           "return [e.f(), e.f instanceof Function, e.m.buffer instanceof ArrayBuffer, e.m instanceof Object, bad, WebAssembly.validate(new Uint8Array(code))].join(); })()`; 0");
    CHECK(p.expect(p.eval("[w, blank, window].map(v => v.eval(makes)).join(' ')"), "42,true,true,true,true,true 42,true,true,true,true,true 42,true,true,true,true,true"));
    p.eval("var late = []; const done = r => late.push(r.instance instanceof w.WebAssembly.Instance, r.instance.exports.f instanceof w.Function); w.WebAssembly.instantiate(new Uint8Array(code)).then(done);"
           "w.WebAssembly.instantiateStreaming(new Response(new Uint8Array(code), { headers: { 'Content-Type': 'application/wasm' } })).then(done); 0");
    p.settle();
    CHECK(p.expect(p.eval("late.join()"), "true,true,true,true"));
}

// What a frame adds to its Array.prototype is not in the arrays of the next frame and of the page
void test_frame_keeps_its_additions() {
    brwsr::Browser b(800, 600, true);
    b.load_html(R"js(<body><script>var log = []; const fr = c => { const f = document.createElement('iframe'); document.body.append(f); f.contentDocument.open(); f.contentDocument.write('<script>' + c + '</scr' + 'ipt>'); f.contentDocument.close(); };
                window.say = x => log.push(x); fr("Array.prototype.extra = function () {}; let r = ''; for (const i in [1, 2]) r += i; parent.say('first ' + r)"); fr("let r = ''; for (const i in [1, 2]) r += i; parent.say('second ' + r)");
                { let r = ''; for (const i in [1, 2]) r += i; log.push('page ' + r); }</script>)js", brwsr::Url::parse("http://127.0.0.1:1/page"));
    for (int i = 0; i < 10; ++i) b.tick_frame(true, 0.016f);
    std::string got;
    CHECK(b.js_engine().eval("log.join(' | ')", &got));
    if (got != "first 01extra | second 01 | page 01") std::fprintf(stderr, "  got: %s\n", got.c_str());
    CHECK(got == "first 01extra | second 01 | page 01"); // as Chromium
}

// A frame that a loaded script writes: all of its scripts run, also if the first does not run where the text is read
void test_frame_written_by_loaded_script() {
    Framed p(R"HTML(<iframe id=f></iframe><script>var log = [];
        const file = text => URL.createObjectURL(new Blob([text], { type: 'text/javascript' })), part = n => `<script src="${file(`parent.log.push('${n}')`)}"></` + 'script>';
        function later() { const d = f.contentDocument; d.open(); d.write('<body>' + part('first') + part('second') + "<script>parent.log.push('rest')</" + 'script>'); d.close(); f.onload = () => log.push('load'); }</script>)HTML");
    p.eval("{ const s = document.createElement('script'); s.src = file('later()'); document.body.append(s); } 0");
    p.settle(10);
    CHECK(p.expect(p.eval("log.join() + ' ' + f.contentDocument.readyState"), "first,second,rest,load complete")); // as Chromium
}

// HTML: a frame that is taken out of the page while it loads is destroyed, so no script of it runs and no event comes
void test_removed_frame_is_silent() {
    brwsr::Browser b(800, 600, true);
    b.load_html("<body><script>var log = []; const box = document.body.appendChild(document.createElement('div')); for (const id of ['a', 'b', 'c']) { const f = document.createElement('iframe'); f.id = id;"
                "f.srcdoc = '<script>parent.log.push(\"in ' + id + '\"); if (\"' + id + '\" === \"c\") parent.document.getElementById(\"c\").remove()<' + '/script>'; f.onload = () => { log.push(id); if (id === 'a') b.remove(); }; box.append(f); }</script></body>",
                brwsr::Url::parse("http://127.0.0.1:1/page"));
    for (int i = 0; i < 10; ++i) b.tick_frame(true, 0.016f);
    std::string got;
    CHECK(b.js_engine().eval("log.join()", &got));
    if (got != "in a,a,in c") std::fprintf(stderr, "  got: %s\n", got.c_str());
    CHECK(got == "in a,a,in c");
}

// The scripts of a page run before those of the frames below them, and a frame is there with DOMContentLoaded
void test_frame_after_scripts() {
    const std::string frame = "<script>try { parent.log.push(ID + ' ' + typeof parent.above + ' ' + parent.eval('typeof lexical')); } catch (e) { } try { parent.postMessage(ID, '*'); } catch (e) { }</script>";
    const auto with = [&](std::string id) { std::string s = frame; for (size_t at; (at = s.find("ID")) != std::string::npos;) s.replace(at, 2, "'" + id + "'"); return s; };
    Framed p("<script>var log = [], got = [], above = 1; const lexical = 2; document.addEventListener('DOMContentLoaded', () => log.push('ready ' + document.getElementById('b').contentDocument.scripts.length));</script>" +
             Framed::box("a", "onload=\"log.push('load a')\"", with("a")) + "<script>onmessage = e => got.push(e.data); log.push('second');</script>" +
             Framed::box("b", "", with("b")) + Framed::box("c", "sandbox=allow-scripts", with("c")) + "<script>document.getElementById('b').onload = () => log.push('load b'); log.push('third');</script>");
    p.settle(10);
    CHECK(p.expect(p.eval("log.filter(x => !x.startsWith('load')).join()"), "second,third,a number number,b number number,ready 1"));
    CHECK(p.expect(p.eval("log.filter(x => x.startsWith('load')).join()"), "load a,load b"));
    CHECK(p.expect(p.eval("got.sort().join()"), "a,b,c"));
}

// A script can restrict a frame through its properties as well as through its attributes
void test_iframe_properties() {
    {
        const std::string inner = quoted("<script>let r; try { r = 'reads ' + parent.secret; } catch (e) { r = e.name; } parent.postMessage(r, '*');</script>");
        Framed p("<script>var log = [], secret = 'page'; onmessage = e => log.push(e.data + ' ' + (e.origin === 'null'));</script>");
        p.eval("for (const set of [f => f.sandbox = 'allow-scripts', f => f.sandbox.add('allow-scripts'), f => f.sandbox.value = 'allow-scripts', f => f.setAttribute('sandbox', 'allow-scripts'), f => f.sandbox = ''])"
               "{ const f = document.createElement('iframe'); set(f); f.srcdoc = " + inner + "; document.body.append(f); } 0");
        p.settle(10);
        CHECK(p.expect(p.eval("log.join()"), "SecurityError true,SecurityError true,SecurityError true,SecurityError true"));
        CHECK(p.browser.js_engine().census().runtimes == 5); // the last one runs no script
    }
    Page p("<html><body></body></html>");
    CHECK(p.expect("{ const f = document.createElement('iframe'), s = f.sandbox, seen = [s.length, s === f.sandbox, s instanceof DOMTokenList, f.hasAttribute('sandbox')];"
                   "s.add('allow-forms', 'allow-scripts', 'allow-forms'); seen.push(f.getAttribute('sandbox'), s[1], s[2], s.item(0), s.contains('allow-scripts'));"
                   "seen.push(s.toggle('allow-forms'), s.toggle('allow-popups', true), s.toggle('x', false), s.replace('allow-popups', 'allow-modals'), [...s].join('+'), String(s));"
                   "s.remove('allow-modals', 'allow-scripts'); seen.push('<' + f.getAttribute('sandbox') + '>', s.supports('Allow-Scripts'), s.supports('no')); seen.join() }",
                   "0,true,true,false,allow-forms allow-scripts,allow-scripts,,allow-forms,true,false,true,false,true,allow-scripts+allow-modals,allow-scripts allow-modals,<>,true,false"));
    CHECK(p.expect("{ const s = document.createElement('iframe').sandbox, name = t => { try { s.add(t); return 'none'; } catch (e) { return e.name; } }; [name(''), name('a b'), s.length].join() }", "SyntaxError,InvalidCharacterError,0"));
    CHECK(p.expect("{ const f = document.createElement('iframe'), before = [f.referrerPolicy, f.loading, f.allowFullscreen]; f.referrerPolicy = 'No-Referrer'; f.loading = 'lazy'; f.allowFullscreen = true;"
                   "[...before, f.referrerPolicy, f.loading, f.allowFullscreen, f.outerHTML].join() }",
                   ",eager,false,no-referrer,lazy,true,<iframe referrerpolicy=\"No-Referrer\" loading=\"lazy\" allowfullscreen=\"\"></iframe>"));
}

// Two collections, as the first one only frees the wrappers of some
bool collected(Framed& p) {
    const bool first = p.browser.js_engine().runtimes_are_separate();
    return p.browser.js_engine().runtimes_are_separate() && first;
}

// What a page keeps of a frame that it removed goes on, and a frame in the page needs nobody who refers to it
void test_kept_parts_of_frames() { // whose `parent` is null then
    struct Case { const char *name, *script, *after, *want; };
    const Case cases[] = {
        {"function", "var n = 0; P.keep = () => ++n + document.getElementById('p').textContent + window.mine;", "log.push(keep(), keep())", "1text7,2text7"},
        {"timer", "setInterval(() => { P.ticks++; P.seen = document.getElementById('p').textContent + window.mine; }, 1);", "ticks = 0; seen = ''; setTimeout(() => log.push(ticks > 0, seen), 20)", "false,"}, // ends with the document
        {"promise", "new Promise(r => P.keep = r).then(v => P.log.push(v + document.getElementById('p').textContent + window.mine));", "keep('kept ')", "kept text7"},
        {"async function", "(async () => { const p = document.getElementById('p'); await new Promise(r => P.keep = r); P.log.push(p.ownerDocument === document, p.textContent); })();", "keep()", "true,text"},
        {"fetch", "P.start = () => fetch('data:text/plain,body').then(r => r.text()).then(t => P.log.push(t + document.getElementById('p').textContent + window.mine), e => P.log.push('failed'));", "", "bodytext7"},
        {"observer", "new MutationObserver(() => P.log.push(document.getElementById('p').textContent + window.mine)).observe(P.document.body, { childList: true });", "document.body.append('new')", "text7"},
        {"listener", "P.document.addEventListener('ping', () => P.log.push(document.getElementById('p').textContent + window.mine));", "document.dispatchEvent(new Event('ping'))", "text7"},
        {"port", "const c = new MessageChannel(); P.keep = c.port2; c.port1.onmessage = e => c.port1.postMessage(e.data + document.getElementById('p').textContent + window.mine);", "keep.onmessage = e => log.push(e.data); keep.postMessage('got ')", "got text7"},
        {"document", "document.mine = 5; P.keep = document;", "log.push(keep.mine, keep.getElementById('p').textContent, keep.defaultView.mine)", "5,text,7"},
        {"node", "P.keep = document.getElementById('p');", "log.push(keep.textContent, keep.ownerDocument.body.contains(keep), keep.nextSibling === null)", "text,true,false"},
    };
    for (const Case& c : cases) {
        Framed p("<script>var log = [], keep, start, ticks = 0, seen = '';</script>" + Framed::box("f", "", "<p id=p>text</p><script>window.mine = 7; const P = parent; " + std::string(c.script) + "</script>"));
        p.eval("if (start) start(); start = null; document.getElementById('f').remove(); 0");
        CHECK(collected(p));
        p.settle();
        CHECK(collected(p));
        p.eval("log.length = " + std::string(*c.after ? "0" : "log.length") + "; " + c.after + "; 0");
        CHECK(collected(p));
        p.settle(8);
        const std::string got = p.eval("log.join()");
        if (got != c.want) std::fprintf(stderr, "  %s\n", c.name);
        CHECK(p.expect(got, c.want));
    }
    // Shown, and no script has it; the same for a frame in a frame
    for (const bool own : {false, true}) {
        const std::string inner = "<p id=p>text</p><script>document.mine = 5; window.other = 6; document.getElementById('p').own = 7; document.addEventListener('ping', () => window.pinged = true);"
                                  "(() => { const k = document.createElement('iframe'); document.body.append(k); k.contentDocument.mine = 8; k.contentWindow.other = 9; k.contentDocument.addEventListener('ping', () => k.contentWindow.pinged = true); })();</script>";
        Framed p("<script>var log = []; onmessage = e => log.push(e.data);</script>" + (own ? Framed::data_box("f", inner) : Framed::box("f", "", inner)));
        CHECK(p.browser.js_engine().census().runtimes == (own ? 2u : 1u));
        CHECK(collected(p));
        p.settle();
        CHECK(collected(p));
        CHECK(p.expect(p.in_frame("f", "document.dispatchEvent(new Event('ping')); const k = document.querySelector('iframe').contentWindow; k.document.dispatchEvent(new Event('ping'));"
                                       "return [document.mine, window.other, document.getElementById('p').own, window.pinged, k.document.mine, k.other, k.pinged].join()"), "5,6,7,true,8,9,true"));
    }
}

// HTML 8.1.4.6: an error goes to the window whose script it is in, and nowhere else
void test_errors_of_frames() {
    const std::string head = "<script>const tell = (...a) => parent.postMessage(a.join(), '*'); onerror = function(m, u, l, c, e) { tell('on', m, this === window, typeof e); return m.includes('handled'); };"
                             "addEventListener('error', e => tell('event', e.message, e.target === window, e.defaultPrevented));</script>";
    struct Case { const char *name, *code, *want; };
    const Case cases[] = {
        {"script", "<script>throw 'a'</script>", "on,Uncaught a,true,string|event,Uncaught a,true,false"},
        {"syntax", "<script>1 1</script>", "on,Uncaught SyntaxError: Unexpected number,true,object|event,Uncaught SyntaxError: Unexpected number,true,false"},
        {"module", "<script type=module>throw 'handled'</script>", "on,Uncaught handled,true,string|event,Uncaught handled,true,true"},
        {"timer", "<script>setTimeout(() => { throw 'c' }, 1)</script>", "on,Uncaught c,true,string|event,Uncaught c,true,false"},
        {"timer text", "<script>setTimeout('throw 7', 1)</script>", "on,Uncaught 7,true,number|event,Uncaught 7,true,false"},
        {"listener", "<p id=p></p><script>p.addEventListener('x', () => { throw 'd' }); p.dispatchEvent(new Event('x'))</script>", "on,Uncaught d,true,string|event,Uncaught d,true,false"},
        {"microtask", "<script>queueMicrotask(() => { throw 'e' })</script>", "on,Uncaught e,true,string|event,Uncaught e,true,false"},
    };
    for (const Case& c : cases)
        for (const bool own : {false, true}) {
            Framed p("<script>var log = []; onmessage = e => log.push(e.data); onerror = m => { log.push('page ' + m); };</script>" +
                     (own ? Framed::data_box("f", head + c.code) : Framed::box("f", "", head + c.code)));
            p.settle(10);
            const std::string got = p.eval("log.join('|')");
            if (got != c.want) std::fprintf(stderr, "  %s, %s\n", c.name, own ? "own runtime" : "shared");
            CHECK(p.expect(got, c.want));
        }
}

// Timers and animation frames belong to the window that they were set on, whoever set them, and end with it
// document.open(), write() and close() of documents that are complete (HTML 8.4)
void test_document_open() {
    const std::string log = "<body><iframe id=f></iframe><script>var log = [], f = document.getElementById('f'), d = f.contentDocument, w = f.contentWindow; const own = d;</script>";
    {
        Framed p(log);
        p.eval("f.onload = () => log.push('frame ' + d.readyState); d.addEventListener('x', () => log.push('old')); w.addEventListener('x', () => log.push('old')); w.onmessage = d.onclick = () => log.push('old');"
               "log.push(d.open() === d, d.readyState, d.documentElement); w.addEventListener('load', () => log.push('load')); d.addEventListener('DOMContentLoaded', () => log.push('dcl ' + d.readyState));"
               "d.write('<title>n</title><script>parent.log.push(document.body, document.scripts.length, document.currentScript !== null)</scr'); d.write('ipt><p id=a>1<b i'); log.push(d.querySelector('b'));"
               "d.write('d=b>2</b><script>parent.log.push(b.previousSibling.data, document.readyState); document.write(\"<i>3</i>\")</script>4'); d.close();"
               "log.push(d.title); 0");
        p.eval("for (const t of [d, w]) { t.dispatchEvent(new Event('x')); t.dispatchEvent(new Event('click')); t.dispatchEvent(new Event('message')); } 0");
        p.settle();
        CHECK(p.expect(p.eval("d.querySelectorAll('script').forEach(s => s.remove()); [log.join(), d.body.textContent, d.readyState, f.contentDocument === own].join(' ')"),
                       "true,loading,,,1,true,,1,loading,n,dcl interactive,load,frame complete 1234 complete true"));
    }
    {
        // Without open() the first write() opens, those after it go on, and after close() it opens again
        Framed p(log);
        p.eval("d.write('<p>a'); d.write('<p>b'); 0");
        p.settle();
        CHECK(p.expect(p.eval("[d.querySelectorAll('p').length, d.readyState].join()"), "2,loading"));
        p.eval("d.write('<p>c'); d.close(); 0");
        p.settle();
        CHECK(p.expect(p.eval("[d.body.textContent, d.readyState].join()"), "abc,complete"));
        CHECK(p.expect(p.eval("var li = d.getElementsByTagName('p'), n0 = li.length; d.open(); var n1 = li.length; d.write('<p><p>'); [n0, n1, li.length, li === d.getElementsByTagName('p')].join()"), "3,0,2,true"));
        p.eval("d.close(); d.writeln('<pre>e'); d.write('f'); d.close(); 0");
        p.settle();
        CHECK(p.expect(p.eval("JSON.stringify([d.body.textContent, d.readyState])"), "[\"e\\nf\",\"complete\"]"));
    }
    {
        // A script with an address holds the text behind it up, and the inner frame comes before the load event
        Framed p(log);
        p.eval("f.onload = () => log.push('load'); d.open(); d.write('<script src=\"data:text/javascript,parent.log.push(1);document.write(%22<i id=w></i>%22)\"></script><script>parent.log.push(w.id)</script>"
               "<iframe srcdoc=\"<script>parent.parent.log.push(2)</script>\" onload=\"parent.log.push(3)\"></iframe>'); d.close(); log.push('closed', d.getElementById('w')); 0");
        p.settle();
        CHECK(p.expect(p.eval("log.join()"), "closed,,1,w,2,3,load"));
    }
    {
        // The page itself
        Framed p("<title>old</title><p id=q>x</p><script>var loads = []; addEventListener('load', () => loads.push('old'));</script>");
        p.eval("var n = 0; setInterval(() => ++n, 1); document.open(); window.onload = () => loads.push('new ' + document.readyState);"
               "document.write('<title>new</title><p id=k>x</p><script>loads.push(document.readyState, document.body.lastChild.localName)</script><p>y'); loads.push(document.getElementsByTagName('p').length); document.close(); 0");
        p.settle();
        CHECK(p.expect(p.eval("[loads.join(), document.title, document.body.children.length, typeof q, k.textContent, n > 0].join()"), "old,loading,script,2,new complete,new,3,undefined,x,true"));
        CHECK(p.expect(p.browser.document()->title(), "new"));
    }
    {
        // By a timer in a frame with a runtime of its own; not by a script that is loaded later
        Framed p("<script>var log = []; onmessage = e => log.push(e.data);</script>" +
                 Framed::data_box("x", "<p id=a>1</p><script>setTimeout(() => { document.write('<p id=b>2</p>'); document.close(); parent.postMessage([!!document.getElementById('a'), b.textContent].join(), '*'); }, 1)</script>") +
                 Framed::data_box("y", "<p id=a>1</p><script async src='data:text/javascript,document.write(3);parent.postMessage(a.textContent+document.body.children.length,%22*%22)'></script>"));
        p.settle(12);
        CHECK(p.expect(p.eval("log.sort().join()"), "12,false,2"));
    }
    {
        // A frame that its written script removes, and one that goes while it is open
        Framed p(log);
        p.eval("d.open(); d.write('<p>1</p><script>const l = parent.log; parent.f.remove(); l.push(1, parent); document.write(2)</script><p>3</p>'); d.write('4'); d.close();"
               "const g = document.createElement('iframe'); document.body.append(g); g.contentDocument.write('<p>'); g.remove(); log.push(f.contentDocument, document.readyState); 0");
        p.settle();
        CHECK(p.expect(p.eval("log.join()"), "1,,,complete"));
    }
    {
        Framed p("");
        CHECK(p.expect(p.eval("const x = new DOMParser().parseFromString('<a/>', 'text/xml'); ['open', 'write', 'close'].map(m => { try { x[m]('b'); } catch (e) { return e.name; } }).join()"),
                       "InvalidStateError,InvalidStateError,InvalidStateError"));
    }
}

// <iframe src="javascript:...">: the script runs in the blank document, and a string is the next one
void test_frame_script_address() {
    const std::string head = "<body><script>var log = [], loads = {}; const loaded = f => loads[f.id] = (loads[f.id] || 0) + 1;</script>";
    const auto frame = [](const std::string& id, const std::string& src, const std::string& attrs = {}) {
        return "<iframe id=" + id + " onload=loaded(this) " + attrs + " src=\"" + src + "\"></iframe>";
    };
    {
        Framed p(head + frame("a", "javascript:'<p id=p>1</p><script>parent.log.push(p.id + location.href)</script>'") + frame("b", "JavaScript:parent.log.push(window === parent.b.contentWindow)%3Bvoid 0") +
                 frame("c", "javascript:false") + frame("d", "javascript:''") + frame("e", "javascript:parent.log.push('no');'<p>'", "sandbox=allow-scripts"));
        p.settle();
        CHECK(p.expect(p.eval("log.sort().join()"), "pabout:blank,true"));
        CHECK(p.expect(p.eval("Object.entries(loads).sort().join()"), "a,1,b,1,c,1,d,1,e,1"));
        CHECK(p.expect(p.eval("[a, b, c, d].map(f => f.contentDocument.body.textContent.slice(0, 1) + f.contentDocument.readyState).join()"), "1complete,complete,complete,complete"));
        // Later the script runs in the document that is there; only a string loads anything
        p.eval("a.contentWindow.k = 7; a.src = 'javascript:parent.log = [k]; 1'; 0");
        p.settle();
        CHECK(p.expect(p.eval("[log, loads.a, a.contentDocument.body.textContent.slice(0, 1)].join()"), "7,1,1"));
        p.eval("a.src = 'javascript:document.body.firstChild.id + k'; 0");
        p.settle();
        CHECK(p.expect(p.eval("[loads.a, a.contentDocument.body.textContent, typeof a.contentWindow.k].join()"), "2,p7,undefined"));
    }
    {
        // It may remove its frame, and the policy of the page counts for it and for what it loads
        Framed p(head + frame("a", "javascript:parent.log.push(1);frameElement.remove();'<p>'"));
        p.settle();
        CHECK(p.expect(p.eval("[log, document.getElementById('a'), loads.a].join()"), "1,,"));
        Framed q("");
        q.browser.load_html("<iframe id=a src=\"javascript:parent.document.title=1;'<p>1'\"></iframe>", brwsr::Url::parse("http://127.0.0.1:1/page"), "script-src 'nonce-n'");
        q.settle();
        CHECK(q.expect(q.eval("document.title + a.contentDocument.body.textContent"), ""));
    }
}

// The window of a frame hears events of its nodes in both phases, and its first handler needs no script before it
void test_frame_window_events() {
    Framed p("<script>var log = [];</script>" +
             Framed::box("x", "", "<body><p id=q><i>x</i></p><script>const log = parent.log, note = n => e => log.push(n + e.eventPhase + e.type + (e.target === window ? 'W' : e.target.localName));"
                                  "for (const c of [true, false]) { addEventListener('x', note('w' + c), c); document.addEventListener('x', note('d' + c), c); q.addEventListener('x', note('q' + c), { capture: c }); }"
                                  "const both = note('both'); addEventListener('y', both, true); addEventListener('y', both); removeEventListener('y', both);</script>") +
             Framed::box("y", "", "<head><script src='blob:none' onerror=\"parent.log.push('first ' + (document === this.ownerDocument))\"></script></head>"));
    CHECK(p.expect(p.eval("log.splice(0).join()"), "first true"));
    CHECK(p.expect(p.in_frame("x", "q.dispatchEvent(new Event('x', { bubbles: true })); return log.splice(0).join()"), "wtrue1xp,dtrue1xp,qtrue2xp,qfalse2xp,dfalse3xp,wfalse3xp"));
    CHECK(p.expect(p.in_frame("x", "q.dispatchEvent(new Event('x')); q.dispatchEvent(new Event('y')); dispatchEvent(new Event('y')); return log.splice(0).join()"), "wtrue1xp,dtrue1xp,qtrue2xp,qfalse2xp,both1yp,both0yW"));
    CHECK(p.expect(p.in_frame("x", "addEventListener('z', e => e.stopPropagation(), true); q.addEventListener('z', note('no')); q.dispatchEvent(new Event('z', { bubbles: true })); return log.length"), "0"));
}

// HTML 7.2.2.3: a frame finds its siblings by name in the window around it, and its own name in `name`
void test_named_siblings() {
    // On a page of another origin: the window, but nothing of it that is not for all
    Framed o("<script>var got = []; onmessage = (e) => got.push(e.data)</script>" + Framed::box("x", "name=a-1 sandbox=allow-scripts", "<script>onmessage = (e) => e.source.postMessage('pong', '*')</script>") +
             Framed::box("y", "name=b-1", "b") + Framed::box("z", "name=c-1 sandbox=allow-scripts",
             "<script>var t = (f) => { try { var v = f(); return v && typeof v === 'object' ? typeof v.postMessage : String(v); } catch (e) { return e.name; } }; onmessage = (e) => parent.postMessage(e.data + (e.source === parent.frames['a-1']), '*');"
             "parent.postMessage(['a-1', 'b-1', 'c-1', 'd-1'].map((n) => t(() => parent.frames[n])).concat(t(() => parent['c-1'] === window), t(() => parent['a-1'].document), t(() => parent['b-1'].document)).join(), '*');"
             "parent.frames['a-1'].postMessage('ping', '*')</script>"));
    o.settle();
    CHECK(o.expect(o.eval("got.join(' ')"), "function,function,function,SecurityError,true,SecurityError,SecurityError pongtrue"));

    const auto probe = [](const std::string& who) {
        return "<script>var w = parent.frames['a-1']; parent.seen.push(['" + who + "', typeof w, typeof (w && w.postMessage), parent.frames['a-1'] === parent['a-1'], 'a-1' in parent,"
               "parent.frames[name] === window, 'a-1' in window, name].join(' '))</script>";
    };
    Framed p("<script>var seen = []</script>" + Framed::box("x", "name=a-1", probe("a")) + Framed::box("y", "name=c-1", probe("c")));
    p.eval("var f = document.createElement('iframe'); f.name = 'd-1'; document.body.append(f); f.contentDocument.open(); f.contentDocument.write(\"" + probe("d") + "\"); f.contentDocument.close(); 0");
    p.settle();
    CHECK(p.expect(p.eval("seen.sort().join()"), "a object function true true true false a-1,c object function true true true false c-1,d object function true true true false d-1"));
    CHECK(p.expect(p.eval("x.remove(); [typeof frames['a-1'], 'a-1' in window, frames['c-1'] === y.contentWindow, frames.length].join()"), "undefined,false,true,2"));
}

// A frame in a shadow tree loads and talks like any other, but it is not one of window.frames
void test_shadow_frames() {
    Framed p("<div id=o></div><div id=c></div><div id=n></div><template id=t><iframe srcdoc=\"<script>parent.log.push('no')</script>\"></iframe></template>"
             "<script>var log = [], kept = []; onmessage = e => { log.push(e.data + kept.some(f => f.contentWindow === e.source)); if (e.data === 'hi') e.source.postMessage('back', '*'); };"
             "const inner = \"<script>onmessage = e => parent.postMessage('got ' + e.data, '*'); onpagehide = () => parent.log.push('hide'); parent.postMessage('hi', '*')</scr\" + 'ipt>';"
             "const put = root => { const f = document.createElement('iframe'); f.style = 'width:120px;height:40px;border:0'; f.srcdoc = inner; f.onload = () => log.push('load' + f.clientWidth); kept.push(f); root.append(f); };"
             "put(o.attachShadow({ mode: 'open' })); put(c.attachShadow({ mode: 'closed' })); const mid = document.createElement('p'); n.attachShadow({ mode: 'closed' }).append(mid); put(mid.attachShadow({ mode: 'closed' }));</script>");
    CHECK(p.expect(p.eval("log.sort().join()"), "got backtrue,got backtrue,got backtrue,hitrue,hitrue,hitrue,load120,load120,load120"));
    CHECK(p.expect(p.eval("[length, frames.length, kept.every(f => f.contentDocument.body && f.contentWindow.parent === window)].join()"), "0,0,true"));
    CHECK(p.expect(p.eval("log = []; kept[1].srcdoc = '<p>two</p>'; 0"), "0"));
    p.settle();
    CHECK(p.expect(p.eval("log.join() + kept[1].contentDocument.body.textContent"), "hide,load120two"));
}

// What needs styles only lays out nothing in a frame, a container query does
void test_frame_styles_without_layout() {
    Framed p(Framed::box("x", "width=300", "<style>.h{display:none}#q.w{width:70px;color:red}</style><p id=q>a<b>b</b></p>") +
             Framed::box("y", "width=300", "<style>#o{container-type:inline-size;width:200px}@container (width < 100px){b{display:none}}</style><div id=o><p id=q>a<b>b</b></p></div>"));
    const auto frame = [&](const char* id) { return p.browser.document()->get_element_by_id(id)->iframe_doc.get(); };
    p.eval("var q = x.contentDocument.getElementById('q'), css = (e) => e.ownerDocument.defaultView.getComputedStyle(e); q.offsetWidth");
    CHECK(!frame("x")->dirty_layout);
    CHECK(p.expect(p.eval("q.lastChild.className = 'h'; q.className = 'w'; [q.innerText, css(q).color, css(q.lastChild).display].join()"), "a,rgb(255, 0, 0),none"));
    CHECK(frame("x")->dirty_layout);
    CHECK(p.expect(p.eval("[css(q).width, q.offsetWidth].join()"), "70px,70"));
    CHECK(!frame("x")->dirty_layout);
    CHECK(p.expect(p.eval("q.style.width = '50px'; [q.innerText, q.getBoundingClientRect().width].join()"), "a,50"));
    CHECK(p.expect(p.eval("var o = y.contentDocument.getElementById('o'), t = o.innerText; o.style.width = '90px'; [t, o.innerText, css(o.querySelector('b')).display].join()"), "ab,a,none"));
}

// CSSOM 6.8: each document has a list of its own, also when a script of another one asks
void test_frame_style_sheets() {
    Framed p(Framed::box("x", "", "<style>p{color:red}b{top:0}</style><p id=q>x</p><script>var mine = document.styleSheets</script>"));
    CHECK(p.expect(p.eval("var d = x.contentDocument, s = d.styleSheets; [s.length, s[0].cssRules.length, s[0] === d.querySelector('style').sheet, s === d.styleSheets, s === x.contentWindow.mine, document.styleSheets.length].join()"),
                   "1,2,true,true,true,0"));
    CHECK(p.expect(p.eval("s[0].insertRule('p { width: 7px }', 2); d.head.append(d.createElement('style')); [x.contentWindow.getComputedStyle(d.getElementById('q')).width, s.length].join()"), "7px,2"));
}

// What one script of a frame declares the next one sees, by the rules of the language, and the page does not
void test_frame_declarations() {
    const std::string scripts = "<body><script>var log = []; var a = 1, b = 2; let c = 3, d = 4; function f() { return a + b; } { function g() { return 7; } } for (var i = 0, n = 5; i < n; ++i); "
                                "const { e, h: [k] } = { e: 8, h: [9] }; class K {} if (0) { var hoisted = 1, twice; }</script>"
                                "<script>log.push(a, b, c, d, f(), g(), i, n, e, k, typeof K, typeof hoisted, 'hoisted' in window, 'twice' in self, window.b, window.c, this === window, Object.keys(window).includes('b'));"
                                "b = 20; c = 30; window.a = 10; implicit = 1;</script><script>log.push(f(), c, window.implicit, delete window.implicit, [Infinity, NaN, undefined, 'NaN' in window]); Infinity = 1; log.push(1 / 0 === Infinity)</script>";
    const char* const want = "1,2,3,4,3,7,5,5,8,9,function,undefined,true,true,2,,true,true,30,30,1,true,Infinity,NaN,,true,true";
    const char* const others = "['a', 'b', 'c', 'f', 'g', 'i', 'n', 'K', 'hoisted', 'implicit'].filter(x => x in window).join()";
    Framed p(Framed::box("x", "", scripts) + Framed::box("y", "sandbox=allow-scripts", scripts));
    CHECK(p.expect(p.in_frame("x", "return log.join()"), want));
    CHECK(p.expect(p.in_frame("y", "return log.join()"), want));
    CHECK(p.expect(p.eval(others), ""));
}

void test_frame_jobs_end() {
    const std::string head = "<div id=box></div><script>var log = [], n = {}; var count = k => { n[k] = (n[k] || 0) + 1; }; const ran = () => { const s = Object.keys(n).sort().join(); n = {}; return s; };</script>";
    const std::string jobs = "w.setInterval(() => count('NAMEinterval'), 1); (function chain() { count('NAMEchain'); w.setTimeout(chain, 1); })(); (function draw() { count('NAMEdraw'); w.requestAnimationFrame(draw); })();";
    const auto named = [&](const std::string& name, std::string code) {
        for (size_t at; (at = code.find("NAME")) != std::string::npos;) code.replace(at, 4, name);
        return code;
    };
    const auto rest = [](Framed& p) { p.settle(12); p.eval("n = {}; 0"); p.settle(12); return p.eval("ran()"); };
    {
        // Of the frame, of a frame in it, set by the page on its window, and those it set on the window of the page
        Framed p(head);
        p.eval("box.innerHTML = " + quoted(Framed::box("x", "", "<body><script>var count = parent.count; { const w = window; " + named("x", jobs) + " } parent.setInterval(() => count('page'), 1);"
                                                                    "{ const k = document.createElement('iframe'); document.body.append(k); const w = k.contentWindow; " + named("k", jobs) + " }</script>")) + "; 0");
        p.settle();
        p.eval("var x = document.getElementById('x'), w = x.contentWindow; w.setInterval(() => count('set'), 1); w.requestAnimationFrame(function f() { count('setdraw'); w.requestAnimationFrame(f); }); 0");
        CHECK(p.expect(rest(p), "kchain,kdraw,kinterval,page,set,setdraw,xchain,xdraw,xinterval"));
        // Moved within one task: the document stays
        p.eval("x.remove(); document.body.append(x); 0");
        CHECK(p.expect(rest(p), "kchain,kdraw,kinterval,page,set,setdraw,xchain,xdraw,xinterval"));
        p.eval("x.remove(); 0");
        CHECK(p.expect(rest(p), "page"));
        // Nothing starts again on the closed window
        p.eval("w.setTimeout(() => count('late'), 1); w.setInterval(() => count('late'), 1); w.requestAnimationFrame(() => count('late')); 0");
        CHECK(p.expect(rest(p), "page"));
    }
    {
        // A blank frame that comes back has timers again; writing into a frame ends none, going elsewhere all
        Framed p(head + "<iframe id=x></iframe>");
        p.eval("var x = document.getElementById('x'); const start = k => x.contentWindow.setInterval(() => count(k), 1); start('first'); 0");
        CHECK(p.expect(rest(p), "first"));
        p.eval("x.remove(); 0");
        CHECK(p.expect(rest(p), ""));
        p.eval("document.body.append(x); 0");
        p.settle();
        p.eval("start('second'); 0");
        CHECK(p.expect(rest(p), "second"));
        p.eval("x.contentDocument.open(); x.contentDocument.write('<p>written</p>'); x.contentDocument.close(); 0");
        CHECK(p.expect(rest(p), "second"));
        p.eval("x.srcdoc = '<p>other</p>'; 0");
        CHECK(p.expect(rest(p), ""));
        p.eval("start('third'); 0");
        CHECK(p.expect(rest(p), "third"));
    }
    {
        // Ended from its own callback, together with what waits for the same moment
        Framed p(head + Framed::box("x", "", "<script>setInterval(() => { parent.count('own'); frameElement?.remove(); }, 1); setInterval(() => parent.count('other'), 50);</script>") +
                 Framed::box("y", "", "<script>requestAnimationFrame(function f() { parent.count('draw'); frameElement?.remove(); requestAnimationFrame(f); });</script>"));
        p.settle(12);
        CHECK(p.expect(p.eval("[!!n.own, !!n.draw, document.querySelectorAll('iframe').length].join()"), "true,true,0"));
        CHECK(p.expect(rest(p), ""));
        CHECK(collected(p) && p.expect(rest(p), ""));
    }
    {
        // In a frame with a runtime of its own
        Framed p(head + "<script>onmessage = e => count(e.data);</script>" +
                 Framed::data_box("x", "<body><script>const count = d => parent.postMessage(d, '*'); { const k = document.createElement('iframe'); document.body.append(k); const w = k.contentWindow;"
                                       "w.setInterval(() => count('inner'), 1); setInterval(() => count('outer'), 1); onmessage = () => k.remove(); }</script>"));
        CHECK(p.expect(rest(p), "inner,outer"));
        p.eval("document.getElementById('x').contentWindow.postMessage(1, '*'); 0");
        CHECK(p.expect(rest(p), "outer"));
        p.eval("document.getElementById('x').remove(); 0");
        CHECK(p.expect(rest(p), ""));
    }
}

// Removed at an awkward moment
void test_frame_removal_cases() {
    const std::string head = "<div id=box></div><script>var log = [], ports = [], on = null; onmessage = e => { ports.push(...e.ports); if (on) on(e); else log.push(e.data); };"
                             "const listen = port => { port.onmessage = e => log.push(e.data); };</script>";
    const auto counts = [](Framed& p) { const auto c = p.browser.js_engine().census(); return std::to_string(c.runtimes) + " " + std::to_string(c.ports); };
    {
        // What a frame sent before it was removed arrives, through the window and the port
        Framed p(head);
        p.eval("on = e => { listen(e.ports[0]); document.getElementById('x').remove(); on = null; }; box.innerHTML = " +
               quoted(Framed::box("x", "sandbox=allow-scripts", "<script>const c = new MessageChannel(); c.port1.postMessage('early'); parent.postMessage('port', '*', [c.port2]); c.port1.postMessage('late'); parent.postMessage('window', '*');</script>")) + "; 0");
        p.settle(10);
        CHECK(p.expect(p.eval("log.sort().join()"), "early,late,window") && p.expect(counts(p), "1 0"));
    }
    {
        // Ports that left the frame before stay connected: here one goes on to another frame, the other end is with the page
        Framed p(head + Framed::box("x", "sandbox=allow-scripts", "<script>const c = new MessageChannel(); parent.postMessage('both', '*', [c.port1, c.port2]);</script>") +
                 Framed::box("y", "sandbox=allow-scripts", "<script>onmessage = e => { const p = e.ports[0]; p.onmessage = m => p.postMessage('y got ' + m.data); p.postMessage('y has it'); };</script>"));
        p.eval("log.length = 0; listen(ports[0]); document.getElementById('y').contentWindow.postMessage('take', '*', [ports[1]]); document.getElementById('x').remove(); 0");
        p.settle(10);
        p.eval("ports[0].postMessage('hello'); 0");
        p.settle(10);
        CHECK(p.expect(p.eval("log.join()"), "y has it,y got hello") && p.expect(counts(p), "2 2"));
        p.eval("document.getElementById('y').remove(); 0");
        p.settle();
        CHECK(p.expect(p.eval("ports[0].postMessage('nobody'); log.length"), "2") && p.expect(counts(p), "1 0"));
    }
    {
        // Its window stays closed, whatever comes later: another frame, or the same element again with a new document
        const std::string frame = "<script>let n = 0; onmessage = e => { n++; parent.postMessage(n + ' ' + e.data, '*'); }; parent.postMessage('new', '*');</script>";
        Framed p(head + Framed::box("x", "sandbox=allow-scripts", frame));
        p.eval("var x = document.getElementById('x'), old = x.contentWindow; old.postMessage('a', '*'); 0");
        p.settle();
        p.eval("x.remove(); 0");
        p.settle();
        CHECK(p.expect(p.eval("[log.splice(0).join(), old.closed, x.contentWindow, old.parent, old.length].join('|')"), "new,1 a|true|||0"));
        p.eval("box.innerHTML = " + quoted(Framed::box("z", "sandbox=allow-scripts", frame)) + "; document.body.append(x); 0");
        p.settle(10);
        p.eval("old.postMessage('b', '*'); old.location = 'about:blank'; 0");
        p.settle();
        CHECK(p.expect(p.eval("[log.splice(0).join(), old.closed, x.contentWindow === old, frames[0] === old, x.contentWindow.closed].join('|')"), "new,new|true|false|false|false"));
        p.eval("x.contentWindow.postMessage('c', '*'); 0");
        p.settle();
        CHECK(p.expect(p.eval("log.join()"), "1 c") && p.expect(counts(p), "3 0"));
    }
    // By its own handlers: a frame of the page's origin, and one that a sandboxed frame has made
    for (const char* own : {"w.addEventListener('message', () => { w.frameElement.remove(); t.postMessage('after ' + d.body.localName, '*'); }); w.postMessage(1, '*');",
                            "w.setTimeout(() => { w.frameElement.remove(); t.postMessage('after ' + d.body.localName, '*'); }, 1);"}) {
        Framed p(head + Framed::box("x", "", "<body><script>const w = window, d = document, t = top; " + std::string(own) + "</script>") +
                 Framed::data_box("y", "<body><script>(() => { const k = document.createElement('iframe'); document.body.append(k); const w = k.contentWindow, d = k.contentDocument, t = top; " + std::string(own) + " })();</script>"));
        p.settle(10);
        CHECK(p.expect(p.eval("[log.join(), document.getElementById('x'), document.getElementById('y').contentWindow.length].join()"), "after body,after body,,0"));
        p.eval("document.getElementById('y').remove(); 0");
        p.settle();
        CHECK(collected(p) && p.expect(counts(p), "1 0"));
    }
    // By the page, while the frame waits in the middle of its work
    for (const char* own : {"onmessage = () => { parent.postMessage('go', '*'); postMessage(1, '*'); }; postMessage(1, '*');", "setInterval(() => parent.postMessage('go', '*'), 1);"}) {
        Framed p(head);
        p.eval("on = e => { log.push(e.data); document.getElementById('x')?.remove(); }; box.innerHTML = " + quoted(Framed::box("x", "sandbox=allow-scripts", "<script>" + std::string(own) + "</script>")) + "; 0");
        p.settle(10);
        const std::string seen = p.eval("log.length");
        p.settle(10);
        CHECK(p.expect(p.eval("log.length > 0 && log.length"), seen) && p.expect(counts(p), "1 0"));
    }
}

void test_frame_lifetime() {
    const std::string busy = "<body><script>setInterval(() => parent.postMessage('tick', '*'), 1); const c = new MessageChannel(); parent.postMessage('port', '*', [c.port2]); c.port1.onmessage = () => {}; "
                             "requestAnimationFrame(function f() { requestAnimationFrame(f); }); new Promise(() => {}); document.body.onclick = () => {};</script><p>x</p>";
    for (const char* end : {"x.remove()", "x.srcdoc = '<p>next</p>'", "x.parentNode.innerHTML = ''", "x.remove(); document.body.append(x)", "x.contentWindow.postMessage(1, '*'); x.remove()"}) {
        Framed p("<script>var n = 0, ports = []; onmessage = e => { n++; ports.push(...e.ports); };</script><div>" + Framed::box("x", "sandbox=allow-scripts", busy) + "</div>");
        CHECK(p.expect(p.eval("[n > 1, ports.length].join()"), "true,1"));
        p.eval("var x = document.getElementById('x'); " + std::string(end) + "; ports[0].postMessage('late'); 0");
        p.settle();
        if (std::string(end).find("append") != std::string::npos) continue; // loads again
        p.eval("n = 0; ports[0].postMessage('later'); 0");
        p.settle();
        CHECK(p.expect(p.eval("n"), "0"));
    }
    // From inside a handler of the page, while the frame has the message
    Framed p("<script>var n = 0; onmessage = e => { n++; if (n === 3) document.getElementById('x').remove(); };</script>" + Framed::box("x", "sandbox=allow-scripts", busy) +
             Framed::box("y", "sandbox=allow-scripts", "<script>var n = 0; setInterval(() => n++, 5)</script>"));
    p.settle();
    CHECK(p.expect(p.eval("n > 2 && !document.getElementById('x')"), "true"));
    CHECK(p.in_frame("y", "return n > 2") == "true");
    Framed q("<script>var n = 0; onmessage = () => n++;</script>" + Framed::box("x", "sandbox=allow-scripts", "<script>setTimeout(() => { const end = Date.now() + 300; while (Date.now() < end); parent.postMessage('done', '*') }, 1)</script>") +
             Framed::box("y", "sandbox=allow-scripts", "<script>setTimeout(() => parent.postMessage('other', '*'), 1)</script>"));
    q.settle(12);
    CHECK(q.expect(q.eval("n"), "2"));
}

#ifndef _WIN32
// Pictures of frames: <img>, backgrounds, those of scripts, with the addresses and events of the frame's document
void test_frame_images() {
    auto svg = [](const char* color) {
        return File{"image/svg+xml", std::string("<svg xmlns='http://www.w3.org/2000/svg' width='20' height='10'><rect width='20' height='10' fill='") + color + "'/></svg>"};
    };
    const FileServer server({
        {"/p", {"text/html", "<style>body{margin:0}iframe{border:0;display:block}</style><iframe id=f width=200 height=100 src='in/f.html'></iframe><img src='a.svg'>"}},
        {"/a.svg", svg("red")}, {"/in/a.svg", svg("blue")}, {"/in/b.svg", svg("lime")}, {"/in/c.svg", svg("teal")}, {"/in/d.svg", svg("black")},
        {"/in/f.html", {"text/html", "<style>body{margin:0}img{display:block}div{width:20px;height:10px;background:url(b.svg)}</style><script>var log=[]</script>"
                                     "<img src='a.svg' onload=\"log.push('a')\"><div></div><img src='none.svg' onerror=\"log.push('none')\" style='height:10px'>"
                                     "<img id=late><script>const i=new Image;i.onload=()=>{log.push('c'+i.naturalWidth);document.body.append(i)};i.src='c.svg'</script>"}}});
    brwsr::Browser b(400, 300, true);
    b.navigate(server.origin + "/p");
    auto js = [&](const std::string& code) {
        std::string err;
        brwsr::Node* f = b.document()->get_element_by_id("f");
        if (!f || !b.js_engine().eval_in_iframe(f, "document.documentElement.title = String(" + code + ")", "", &err)) return "error: " + err;
        return std::string(f->iframe_doc->document_element()->attr("title"));
    };
    auto frames = [&] { for (int i = 0; i < 6; ++i) { b.tick_frame(true, 0.016f); b.update(); } };
    auto shows = [&](int x, int y, std::array<int, 3> want) {
        b.render_software();
        const auto& sw = b.software_renderer();
        const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + static_cast<size_t>(x)) * 4u;
        const bool ok = p[0] == want[0] && p[1] == want[1] && p[2] == want[2];
        if (!ok) std::fprintf(stderr, "  frame image at %d,%d: %d,%d,%d\n", x, y, p[0], p[1], p[2]);
        return ok;
    };
    frames();
    CHECK(shows(10, 5, {0, 0, 255}) && shows(10, 15, {0, 255, 0}) && shows(10, 105, {255, 0, 0}));
    CHECK(shows(10, 35, {0, 128, 128}));
    const std::string log = js("log.sort().join()");
    CHECK(log == "a,c20,none");
    if (log != "a,c20,none") std::fprintf(stderr, "  frame image events: %s\n", log.c_str());
    CHECK(js("document.getElementById('late').onload=()=>log.push('late'),document.getElementById('late').src='d.svg'").find("error") == std::string::npos);
    for (int i = 0; i < 1000 && js("log.includes('late')") != "true"; ++i) { // the server answers when it can
        frames();
        ::usleep(5000);
    }
    CHECK(js("log.includes('late')") == "true" && shows(10, 35, {0, 0, 0}) && shows(10, 45, {0, 128, 128}));
    const_cast<brwsr::Document*>(b.document())->on_node_destroyed = nullptr;
}

// document.referrer and the referrerpolicy of elements; the expected values are those of Chromium
void test_referrer() {
    const File doc{"text/html", "<script>if (parent !== window) parent.postMessage(document.referrer, '*')</script><a id=plain href='/next?1'>a</a><a id=hidden rel=noreferrer href='/next?2'>a</a><a id=short referrerpolicy=origin href='/next?3'>a</a>"};
    const FileServer other({{"/doc", doc}});
    auto frame = [](const char* id, const std::string& attributes) { return std::string("<iframe id=") + id + " " + attributes + "></iframe>"; };
    const std::string inner = "srcdoc=\"<script>parent.postMessage(document.referrer, '*')</script>\"";
    const FileServer server({
        {"/doc", doc}, {"/next", doc},
        {"/hidden", {"text/html\r\nReferrer-Policy: no-referrer", "<iframe id=f></iframe><a id=plain href='/next?4'>a</a><a id=own referrerpolicy=unsafe-url href='/next?5'>a</a>"}},
        {"/outer", {"text/html", "<script>var got = {}; onmessage = e => { for (const f of document.querySelectorAll('iframe')) if (f.contentWindow === e.source) got[f.id] = e.data }</script>" +
                                     frame("same", "src=/doc") + frame("cross", "src=" + other.origin + "/doc") + frame("none", "referrerpolicy=no-referrer src=/doc") + frame("text", inner) + frame("blank", "")}},
        {"/page", {"text/html", "<script>const got = {}; onmessage = e => { for (const f of document.querySelectorAll('iframe')) if (f.contentWindow === e.source) got[f.id] = e.data }</script>" +
                                    frame("same", "src=/doc") + frame("cross", "src=" + other.origin + "/doc") + frame("origin", "referrerpolicy=origin src=/doc") +
                                    frame("none", "referrerpolicy=no-referrer src=/doc") + frame("full", "referrerpolicy=unsafe-url src=" + other.origin + "/doc") +
                                    frame("text", inner) + frame("closed", "sandbox=allow-scripts " + inner) + frame("silent", "referrerpolicy=no-referrer " + inner) + frame("blank", "")}}});
    brwsr::Browser b(400, 300, true);
    auto js = [&](const std::string& code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    };
    auto expect = [&](const std::string& code, const std::string& want) {
        const std::string got = js(code);
        if (got != want) std::fprintf(stderr, "  referrer: %s\n    got:  %s\n    want: %s\n", code.c_str(), got.c_str(), want.c_str());
        return got == want;
    };
    const std::string page = server.origin + "/page?a=1", root = server.origin + "/";
    b.navigate(page + "#part");
    for (int i = 0; i < 1000 && js("Object.keys(got).length") != "8"; ++i) {
        b.tick_frame(true, 0.016f);
        b.update();
        ::usleep(2000);
    }
    CHECK(expect("document.referrer = 'x'; document.referrer", ""));
    for (const auto& [id, want] : std::initializer_list<std::pair<const char*, std::string>>{
             {"same", page}, {"cross", root}, {"origin", root}, {"none", ""}, {"full", page}, {"text", root}, {"closed", root}, {"silent", ""}})
        CHECK(expect(std::string("got.") + id, want));
    CHECK(expect("document.getElementById('blank').contentDocument.referrer", page + "#part"));
    CHECK(expect("document.implementation.createHTMLDocument('').referrer", ""));

    // Frames in a frame: the document around them counts, not the page
    b.navigate(server.origin + "/hidden");
    js("document.getElementById('f').src = '/outer?b=2'");
    const std::string outer = server.origin + "/outer?b=2", window = "document.getElementById('f').contentWindow";
    for (int i = 0; i < 1000 && js("Object.keys(" + window + ".got || {}).length") != "4"; ++i) {
        b.tick_frame(true, 0.016f);
        b.update();
        ::usleep(2000);
    }
    CHECK(expect(window + ".document.referrer", ""));
    for (const auto& [id, want] : std::initializer_list<std::pair<const char*, std::string>>{{"same", outer}, {"cross", root}, {"none", ""}, {"text", root}})
        CHECK(expect(window + ".got." + id, want));
    CHECK(expect(window + ".document.getElementById('blank').contentDocument.referrer", outer));

    auto follow = [&](const std::string& code) {
        js(code);
        b.flush_pending_navigation();
    };
    const std::string from = server.origin + "/doc?x";
    for (const auto& [id, want] : std::initializer_list<std::pair<const char*, std::string>>{{"plain", from}, {"hidden", ""}, {"short", root}}) {
        b.navigate(from);
        follow(std::string("document.getElementById('") + id + "').click()");
        CHECK(expect("location.pathname + document.referrer", "/next" + want));
    }
    b.reload(); // by the user
    CHECK(expect("document.referrer", root));
    follow("location.href = '/doc?y'");
    CHECK(expect("document.referrer", server.origin + "/next?3"));
    b.go_back();
    CHECK(expect("location.pathname + document.referrer", "/next" + root));
    follow("location.reload()");
    CHECK(expect("document.referrer", server.origin + "/next?3"));
    b.navigate(server.origin + "/hidden");
    CHECK(expect("document.referrer", ""));
    follow("document.getElementById('plain').click()");
    CHECK(expect("location.search + document.referrer", "?4"));
    b.navigate(server.origin + "/hidden");
    follow("document.getElementById('own').click()");
    CHECK(expect("location.search + document.referrer", "?5" + server.origin + "/hidden"));
    b.navigate(from);
    follow("location.href = '/request'"); // shows what the server was told
    CHECK(js("document.documentElement.textContent").find("Referer: " + from + "\r\n") != std::string::npos ||
          js("document.documentElement.textContent").find("Referer: " + from + "\n") != std::string::npos);
    const_cast<brwsr::Document*>(b.document())->on_node_destroyed = nullptr;
}
#endif


// HTML 8.7: `this` of a handler is the window of the timer, also in strict code. Files of a frame go by their own address
void test_strict_timers_and_script_files() {
    const FileServer server({
        {"/", {"text/html", "<!doctype html><body><script>'use strict'; var said = []; setTimeout(function(a) { said.push('page ' + (this === window) + a); }, 0, 1);"
                            "requestAnimationFrame(function() { said.push('frame ' + this); });</script><iframe src=/f></iframe>"}},
        {"/f", {"text/html", "<!doctype html><script src=/d/s.js></script>"}},
        {"/d/s.js", {"text/javascript", "'use strict'; const say = (x) => parent.said.push(x); setTimeout(function(a) { say('in frame ' + (this === window && this !== parent) + a); }, 0, 2);\n"
                                        "const i = setInterval(function() { clearInterval(i); say('again ' + (this === window)); }, 1);\n try { null.x; } catch (e) { say('stack ' + /\\/d\\/s\\.js:3/.test(e.stack)); }\n"
                                        "import('./m.js').then((m) => say(m.v), (e) => say(String(e)));"}},
        {"/d/m.js", {"text/javascript", "export const v = 'module';"}},
    });
    brwsr::Browser b(400, 300, true);
    if (!b.js_engine().available()) return;
    CHECK(b.navigate(server.origin + "/"));
    std::string got;
    for (int i = 0; i < 1000 && got != "6"; ++i) {
        b.tick_frame(true, 0.016f);
        ::usleep(1000);
        b.js_engine().eval("String(said.length)", &got);
    }
    b.js_engine().eval("said.sort().join('|')", &got);
    const std::string want = "again true|frame undefined|in frame true2|module|page true1|stack true";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got: %s\n", got.c_str());
}
} // namespace

void run_frame_tests() {
    test_strict_timers_and_script_files();
    test_storage_areas();
    test_storage_files();
    test_origin_files();
    test_storage_changes();
    test_storage_tabs();
    test_realm_hub();
    test_frame_router();
    if (!brwsr::JsEngine().available()) return;
    test_storage_objects();
    test_idb_place();
    test_idb_transactions();
    test_idb_versions();
    test_idb_long_transaction();
    test_idb_files();
    test_body_handlers();
    test_first_window();
    test_long_jobs();
    test_text_decoder();
    test_clone_values();
    test_clone_robustness();
    test_runtime_address();
    test_frame_reach();
    test_frame_window_proxy();
    test_frame_names();
    test_frame_globals();
    test_frame_scope();
    test_frame_windows();
    test_frame_resized();
    test_interface_handlers();
    test_ancestor_origins();
    test_nested_frames();
    test_document_write();
    test_filled_blank_frames();
    test_frame_messages();
    test_frame_drag();
    test_frame_leaves_nothing();
    test_shared_frames_are_collected();
    test_frame_has_own_intrinsics();
    test_frame_keeps_its_additions();
    test_frame_written_by_loaded_script();
    test_iframe_properties();
    test_removed_frame_is_silent();
    test_frame_after_scripts();
    test_kept_parts_of_frames();
    test_errors_of_frames();
    test_document_open();
    test_frame_window_events();
    test_named_siblings();
    test_shadow_frames();
    test_frame_styles_without_layout();
    test_frame_style_sheets();
    test_frame_declarations();
    test_frame_script_address();
    test_frame_jobs_end();
    test_frame_removal_cases();
    test_frame_lifetime();
#ifndef _WIN32
    test_frame_images();
    test_referrer();
#endif
}
