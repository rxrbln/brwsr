// Encodings of the web: decoders and encoders, and which one a page, style sheet or script has
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/encoding.h"
#include "core/file_name.h"
#include "core/idna.h"
#include "core/str.h"
#include "core/url.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <tuple>
#include <unistd.h>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_encoding_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

struct Fnv {
    uint64_t sum = 0xcbf29ce484222325u;
    void add(std::string_view s) {
        for (const char c : s) sum = (sum ^ static_cast<uint8_t>(c)) * 0x100000001b3u;
    }
};

std::string decoded(Encoding e, std::string_view bytes, size_t piece = 0) {
    StreamDecoder d(e);
    std::string out;
    for (size_t i = 0; piece && i < bytes.size(); i += piece) d.decode(bytes.substr(i, piece), out, false);
    d.decode(piece ? std::string_view() : bytes, out, true);
    return out;
}

// All pairs of bytes, and all characters of the first plane. The sums are from a second implementation of the standard
void test_all_characters() {
    const struct {
        const char* label;
        uint64_t decoded, encoded;
    } sums[] = {
        {"gbk", 0xfaa1d3918a1c45d2u, 0x8300003f8d900285u},    {"gb18030", 0xfaa1d3918a1c45d2u, 0x3b157b51c28dbeb1u},
        {"big5", 0x8d8b0a1e381225b2u, 0xbbfcfdeca9f50a47u},   {"euc-jp", 0x7049b46e4e25ce53u, 0x3200c7904ae0dfb8u},
        {"shift_jis", 0x3b6241e3bc9a8cf1u, 0x8f64c1682e9ac659u}, {"euc-kr", 0x6fe6c2595c6e82f0u, 0x68491477ce3460dau},
    };
    for (const auto& want : sums) {
        const Encoding e = encoding_of_label(want.label);
        Fnv in, out;
        bool pieces = true;
        for (int a = 0; a < 256; ++a)
            for (int b = 0; b < 256; ++b) {
                const char bytes[] = {static_cast<char>(a), static_cast<char>(b), 'A'};
                const std::string text = decoded(e, {bytes, 3});
                in.add(text);
                pieces = pieces && decoded(e, {bytes, 3}, 1) == text;
            }
        for (uint32_t c = 0; c < 0x10000; ++c) {
            if (c >= 0xD800 && c <= 0xDFFF) continue;
            std::string text;
            append_utf8(text, c);
            out.add(encode_text(text, e));
        }
        if (in.sum != want.decoded || out.sum != want.encoded) std::fprintf(stderr, "  %s: %llx %llx\n", want.label, static_cast<unsigned long long>(in.sum), static_cast<unsigned long long>(out.sum));
        CHECK(in.sum == want.decoded && out.sum == want.encoded && pieces);
    }
    // Four bytes each: every character beyond the first plane comes back
    bool same = true;
    for (uint32_t c = 0x10000; c < 0x110000; c += 61) {
        std::string text;
        append_utf8(text, c);
        const std::string bytes = encode_text(text, Encoding::Gb18030);
        same = same && bytes.size() == 4 && decoded(Encoding::Gb18030, bytes) == text && decoded(Encoding::Gb18030, bytes, 1) == text;
    }
    CHECK(same);
}

void test_single_bytes() {
    int count = 0;
    for (int i = static_cast<int>(Encoding::Ibm866); i <= static_cast<int>(Encoding::XMacCyrillic); ++i, ++count) {
        const auto e = static_cast<Encoding>(i);
        bool same = encoding_of_label(encoding_name(e)) == e;
        for (int b = 0; b < 256; ++b) {
            const std::string byte(1, static_cast<char>(b)), text = decoded(e, byte);
            same = same && (text == "\uFFFD" || encode_text(text, e) == byte);
        }
        CHECK(same);
    }
    CHECK(count == 28);
    CHECK(decoded(encoding_of_label(" Latin1\n"), "\x80\x85\x9F\xE9\x81") == "€…Ÿé\u0081");
    CHECK(decoded(encoding_of_label("koi8-r"), "\xF0\xD2\xC9\xD7\xC5\xD4") == "Привет");
    CHECK(decoded(encoding_of_label("x-user-defined"), "a\x80\xFF") == "a\uF780\uF7FF" && encode_text("a\uF7FF\u00FF", Encoding::XUserDefined) == "a\xFF&#255;");
}

void test_utf() {
    // One U+FFFD for the longest start of a character
    const std::pair<std::string_view, std::string_view> texts[] = {
        {"a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80z", "aé€😀z"},
        {"\xC0\x80|\xE0\x80\x80|\xED\xA0\x80|\xF4\x90\x80\x80|\xFF", "\uFFFD\uFFFD|\uFFFD\uFFFD\uFFFD|\uFFFD\uFFFD\uFFFD|\uFFFD\uFFFD\uFFFD\uFFFD|\uFFFD"},
        {"\xE2\x82|\xF0\x9F\x98|\xF0\x9F|\xE2\x28\xA1", "\uFFFD|\uFFFD|\uFFFD|\uFFFD(\uFFFD"},
        {"\xE2\x82", "\uFFFD"},
        {"\xF0\x9F\x98\xF0\x9F\x98\x80", "\uFFFD😀"},
    };
    for (const auto& [bytes, text] : texts) {
        CHECK(decoded(Encoding::Utf8, bytes) == text);
        for (size_t piece = 1; piece < 5; ++piece) CHECK(decoded(Encoding::Utf8, bytes, piece) == text);
        CHECK(is_valid_utf8(bytes) == (bytes == text) && is_valid_utf8(text));
        std::string out;
        CHECK(StreamDecoder(Encoding::Utf8, true).decode(bytes, out, true) == (bytes == text));
    }
    const std::string_view wide("a\0\x3D\xD8\x00\xDE\x3D\xD8z\0\x00\xDC\x41", 13);
    for (size_t piece = 0; piece < 5; ++piece) CHECK(decoded(Encoding::Utf16le, wide, piece) == "a😀\uFFFDz\uFFFD\uFFFD");
    CHECK(decoded(Encoding::Utf16be, std::string_view("\xD8\x3D\0a", 4)) == "\uFFFDa");
    CHECK(decoded(Encoding::Replacement, "<script>") == "\uFFFD" && decoded(Encoding::Replacement, "").empty());

    Encoding used = Encoding::None;
    CHECK(decode_text("\xEF\xBB\xBFé", Encoding::Windows1252, &used) == "é" && used == Encoding::Utf8);
    CHECK(decode_text(std::string_view("\xFF\xFE\xE9\0", 4), Encoding::Utf8, &used) == "é" && used == Encoding::Utf16le);
    std::string bytes("\xFE\xFF\0\xE9", 4), plain = "\xE9";
    decode_in_place(bytes, Encoding::Utf8, &used);
    CHECK(bytes == "é" && used == Encoding::Utf16be);
    decode_in_place(plain, Encoding::Windows1252, &used);
    CHECK(plain == "é" && used == Encoding::Windows1252);
}

void test_iso_2022_jp() {
    const std::pair<std::string_view, std::string_view> texts[] = {
        {"a\x1B$B$\"\x1B(Bb", "aあb"},
        {"\x1B(J\\~\x1B(I1\x1B(B~", "¥‾ｱ~"},
        {"\x1B$A", "\uFFFD$A"},
        {"\x1B$B$\x1B(B", "\uFFFD"},
        {"\x1B(B\x1B(Ba", "\uFFFDa"}, // nothing between them
        {"\x1B", "\uFFFD"},
        {"\x1B$", "\uFFFD$"},
        {"\x0E\xA4", "\uFFFD\uFFFD"},
    };
    for (const auto& [bytes, text] : texts)
        for (size_t piece = 0; piece < 3; ++piece) CHECK(decoded(Encoding::Iso2022Jp, bytes, piece) == text);
    CHECK(encode_text("aあ¥ｱ\x1B😀", Encoding::Iso2022Jp) == "a\x1B$B$\"\x1B(J\\\x1B$B%\"\x1B(B&#65533;&#128512;");
}

void test_labels() {
    CHECK(encoding_of_label("UTF8") == Encoding::Utf8 && encoding_of_label("iso-8859-1") == Encoding::Windows1252 && encoding_of_label("gb2312") == Encoding::Gbk);
    CHECK(encoding_of_label("utf-7") == Encoding::None && encoding_of_label("") == Encoding::None && encoding_of_label("hz-gb-2312") == Encoding::Replacement);
    CHECK(output_encoding(Encoding::Utf16le) == Encoding::Utf8 && output_encoding(Encoding::Big5) == Encoding::Big5);
    CHECK(encoding_name(Encoding::ShiftJis) == "Shift_JIS" && encoding_name(Encoding::Utf8) == "UTF-8" && encoding_name(Encoding::Utf16le) == "UTF-16LE");
    CHECK(encode_text("é😀\xED\xA0\x80", Encoding::Windows1252) == "\xE9&#128512;&#65533;");
}

struct File {
    std::string type, body;
};
using Files = std::map<std::string, File>;

// Serves the files on a port of its own; there is no Content-Type for an empty type
class FileServer {
public:
    explicit FileServer(const Files& files) : _files(files), _fd(::socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        ::bind(_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(_fd, 32);
        ::getsockname(_fd, reinterpret_cast<sockaddr*>(&a), &len);
        origin = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port));
        _thread = std::thread([this] { run(); });
    }
    ~FileServer() {
        _stop = true;
        ::shutdown(_fd, SHUT_RDWR);
        _thread.join();
        ::close(_fd);
    }
    std::string origin;

private:
    void run() {
        for (int c; (c = ::accept(_fd, nullptr, nullptr)) >= 0 && !_stop; ::close(c)) {
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::read(c, buf, sizeof(buf));
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            const size_t at = req.find(' ') + 1;
            const auto f = _files.find(req.substr(at, req.find_first_of(" ?", at) - at));
            const File none, request{"text/plain", req}, &file = req.starts_with("GET /request ") ? request : f == _files.end() ? none : f->second;
            std::string res = std::string("HTTP/1.1 ") + (&file == &none ? "404 Not Found" : "200 OK") + "\r\nConnection: close\r\n";
            if (!file.type.empty()) res += "Content-Type: " + file.type + "\r\n";
            res += "Content-Length: " + std::to_string(file.body.size()) + "\r\n\r\n" + file.body;
            for (size_t sent = 0; sent < res.size();) {
                const ssize_t n = ::write(c, res.data() + sent, res.size() - sent);
                if (n <= 0) break;
                sent += static_cast<size_t>(n);
            }
        }
    }

    Files _files;
    int _fd;
    std::atomic<bool> _stop{false};
    std::thread _thread;
};

// Opens /p of `files` and compares what `script` gives, which may be a promise
void check_page(int line, const Files& files, const std::string& script, std::string_view want) {
    FileServer server(files);
    Browser b(800, 600, true);
    b.navigate(server.origin + "/p");
    std::string res, err;
    b.js_engine().eval("var _r = 'pending'; Promise.resolve().then(() => { return " + script + "; }).then((r) => { _r = String(r); }, (e) => { _r = 'failed: ' + e; }); 0", &res, &err);
    for (int i = 0; i < 100; ++i) {
        b.tick_frame(true, 0.016f);
        b.js_engine().eval("_r", &res);
        if (res != "pending") break;
        ::usleep(5000);
    }
    if (res != want) std::fprintf(stderr, "  %s %s\n  got:  %s %s\n  want: %.*s\n", files.at("/p").type.c_str(), script.c_str(), res.c_str(), err.c_str(), static_cast<int>(want.size()), want.data());
    record_test_result(res == want, __FILE__, line, "text of a page");
}

const std::string kText = "document.characterSet + ' ' + document.body.textContent.trim()";

void test_pages() {
    const auto page = [](int line, const std::string& type, const std::string& body, std::string_view want) { check_page(line, {{"/p", {type, body}}}, kText, want); };
    const std::string html = "text/html";
    page(__LINE__, html + "; charset=utf-8", "\xC3\xA9", "UTF-8 é");
    page(__LINE__, html, "\xE9\x80", "windows-1252 é€");
    page(__LINE__, html, "\xC3\xA9", "windows-1252 Ã©");
    page(__LINE__, html + ";charset=\"Shift_JIS\"", "\x82\xA0\x5C", "Shift_JIS あ\\");
    page(__LINE__, html + "; charset=koi8-r", "<meta charset=utf-8>\xF0\xD2", "KOI8-R Пр");
    page(__LINE__, html + "; charset=nonsense", "<meta charset=windows-1251>\xCF\xF0", "windows-1251 Пр");
    page(__LINE__, html, "<!-- <meta charset=big5> --><META CharSet = 'gb2312' >\xC4\xE3", "GBK 你");
    page(__LINE__, html, "<meta content='text/html; charset=euc-jp' http-equiv=Content-Type>\xA4\xA2", "EUC-JP あ");
    page(__LINE__, html, "<meta content='text/html; charset=euc-jp'><meta charset=euc-kr>\xB0\xA1", "EUC-KR 가");
    page(__LINE__, html, "<meta charset=utf-16le>\xC3\xA9", "UTF-8 é");
    page(__LINE__, html, "<title a='<meta charset=big5>'>x</title><meta charset=iso-2022-jp>\x1B$B$\"\x1B(B", "ISO-2022-JP あ");
    page(__LINE__, html + "; charset=big5", "\xEF\xBB\xBF\xC3\xA9", "UTF-8 é");
    page(__LINE__, html, std::string("\xFF\xFE<\0p\0>\0\x42\x30", 10), "UTF-16LE あ");
    page(__LINE__, html, std::string("\xFE\xFF\0<\0p\0>\x30\x42", 10), "UTF-16BE あ");
    page(__LINE__, html, "<!--" + std::string(2000, ' ') + "--><meta charset=windows-1251>\xCF\xF0", "windows-1251 Пр"); // behind the first 1024 bytes
    page(__LINE__, html + "; charset=utf-8", "a\xFF\xE2\x82z\xED\xA0\x80", "UTF-8 a\uFFFD\uFFFDz\uFFFD\uFFFD\uFFFD");
    page(__LINE__, "text/plain", "\xE9<b>", "windows-1252 é<b>");
    page(__LINE__, "text/plain; charset=utf-8", "\xC3\xA9", "UTF-8 é");
    page(__LINE__, "application/json", "\"\xC3\xA9\"", "UTF-8 \"é\"");
}

// A frame, a script and a sheet take the encoding of the page if they say nothing
void test_parts_of_a_page() {
    const std::string head = "<meta charset=windows-1251>";
    const std::string bytes = "\xCF\xF0", js = "text/javascript", css = "text/css";
    const std::string in_frame = "(() => { const d = f.contentDocument; return d.characterSet + ' ' + d.body.textContent.trim(); })()";
    const auto frame = [&](int line, const File& file, std::string_view want) {
        check_page(line, {{"/p", {"text/html", head + "<iframe id=f src=/f></iframe>"}}, {"/f", file}}, in_frame, want);
    };
    frame(__LINE__, {"text/html", bytes}, "windows-1251 Пр");
    frame(__LINE__, {"text/html; charset=windows-1252", bytes}, "windows-1252 Ïð");
    frame(__LINE__, {"text/html", "<meta charset=koi8-r>\xF0\xD2"}, "KOI8-R Пр");
    check_page(__LINE__, {{"/p", {"text/html", head + "<iframe id=f srcdoc='" + bytes + "'></iframe>"}}}, in_frame, "UTF-8 Пр");

    const auto script = [&](int line, const std::string& attributes, const File& file, std::string_view want) {
        check_page(line, {{"/p", {"text/html", head + "<body><script src=/s " + attributes + "></script>"}}, {"/s", file}}, "window.t", want);
    };
    const std::string code = "window.t = '" + bytes + "';", utf8 = "window.t = 'Пр';";
    script(__LINE__, "", {js, code}, "Пр");
    script(__LINE__, "charset=windows-1252", {js, code}, "Ïð");
    script(__LINE__, "charset=windows-1252", {js + ";charset=windows-1251", code}, "Пр");
    script(__LINE__, "", {js + "; charset=utf-8", utf8}, "Пр");
    script(__LINE__, "", {js, "\xEF\xBB\xBF" + utf8}, "Пр");
    script(__LINE__, "type=module", {js, utf8}, "Пр");
    script(__LINE__, "async", {js, code}, "Пр");

    const auto sheet = [&](int line, const Files& files, std::string_view want) {
        Files all = files;
        all["/p"] = {"text/html", head + "<link rel=stylesheet href=/c><p id=x>"};
        check_page(line, all, "getComputedStyle(x).getPropertyValue('--t').trim()", want);
    };
    const std::string rule = "#x { --t: " + bytes + "; }", rule8 = "#x { --t: Пр; }";
    sheet(__LINE__, {{"/c", {css, rule}}}, "Пр");
    sheet(__LINE__, {{"/c", {css + "; charset=koi8-r", "#x { --t: \xF0\xD2; }"}}}, "Пр");
    sheet(__LINE__, {{"/c", {css, "@charset \"utf-8\";" + rule8}}}, "Пр");
    sheet(__LINE__, {{"/c", {css, "@charset 'utf-8';" + rule}}}, "Пр"); // only double quotes count
    sheet(__LINE__, {{"/c", {css, "\xEF\xBB\xBF" + rule8}}}, "Пр");
    sheet(__LINE__, {{"/c", {css, "@import '/d';"}}, {"/d", {css, rule}}}, "Пр");
    for (const std::string escape : {"\\D800 ", "\\0 ", "\\110000"}) // no characters
        check_page(__LINE__, {{"/p", {"text/html; charset=utf-8", "<style>#a" + escape + "{ color: rgb(1, 2, 3) }</style><p id='a\uFFFD'>"}}}, "getComputedStyle(document.querySelector('p')).color", "rgb(1, 2, 3)");
    sheet(__LINE__, {{"/c", {css, "@charset \"utf-8\"; @import '/d';"}}, {"/d", {css, rule8}}}, "Пр");
}

void test_scripts_apis() {
    const auto js = [](int line, const std::string& script, std::string_view want) {
        check_page(line, {{"/p", {"text/html; charset=koi8-r", "<p>x"}}, {"/w", {"text/plain; charset=windows-1251", "\xCF\xF0"}}, {"/n", {"text/plain", "\xC3\xA9\xFF"}}, {"/b", {"text/plain; x=\xE9\xD0\r\nSet-Cookie: a=\xC3\xA9\xFF", ""}},
                          {"/h", {"text/html", "<meta charset=windows-1251><p>\xCF\xF0"}}, {"/worker", {"text/javascript", "postMessage(new TextDecoder('koi8-r').decode(new Uint8Array([0xF0, 0xD2])) + '\xC3\xA9')"}}}, script, want);
    };
    js(__LINE__, "[new TextDecoder().encoding, new TextDecoder(' Latin1 ').encoding, new TextDecoder('sjis').encoding, new TextDecoder('unicode').encoding].join()", "utf-8,windows-1252,shift_jis,utf-16le");
    js(__LINE__, "['utf-7', 'replacement', 'hz-gb-2312', ''].map((l) => { try { new TextDecoder(l); return 'no'; } catch (e) { return e.name; } }).join()", "RangeError,RangeError,RangeError,RangeError");
    js(__LINE__, "new TextDecoder('big5').decode(new Uint8Array([0xA7, 0x41, 0x41]).buffer) + new TextDecoder('latin1').decode(new Uint8Array([0x80, 0xE9]))", "你A€é");
    js(__LINE__, "(() => { const d = new TextDecoder('gb18030'); let s = ''; for (const b of [0x94, 0x39, 0xDA, 0x33, 0x61]) s += d.decode(new Uint8Array([b]), { stream: true }) + '|'; return s + d.decode(); })()", "|||💩|a|");
    js(__LINE__, "(() => { const d = new TextDecoder(); let s = ''; for (const b of [0xEF, 0xBB, 0xBF, 0xEF, 0xBB, 0xBF, 0xF0, 0x9F, 0x98, 0x80, 0xE2]) s += d.decode(new Uint8Array([b]), { stream: true }); return s + d.decode() + escape(d.decode(new Uint8Array([0xEF, 0xBB, 0xBF]))); })()", "\uFEFF😀\uFFFD");
    js(__LINE__, "(() => { const d = new TextDecoder('utf-16'), u = new Uint8Array([0xFF, 0xFE, 0x3D, 0xD8, 0x00, 0xDE, 0x3D]); let s = ''; for (const b of u) s += d.decode(new Uint8Array([b]), { stream: true }); return s + d.decode(); })()", "😀\uFFFD");
    js(__LINE__, "(() => { const d = new TextDecoder('iso-2022-jp'); let s = ''; for (const b of [0x1B, 0x24, 0x42, 0x24, 0x22, 0x1B, 0x28, 0x42, 0x61]) s += d.decode(new Uint8Array([b]), { stream: true }); return s + d.decode(); })()", "あa");
    js(__LINE__, "(() => { const d = new TextDecoder('euc-jp'); let s = ''; for (const b of [0x8F, 0xB0, 0xA1, 0x8E, 0xB1]) s += d.decode(new Uint8Array([b]), { stream: true }); return s + d.decode(); })()", "丂ｱ");
    js(__LINE__, "(() => { const d = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true }); try { d.decode(new Uint8Array([0x61, 0xFF])); return 'no'; } catch (e) { return e.name + d.decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x62])).length; } })()", "TypeError2");
    js(__LINE__, "new Promise((ok) => { const r = new FileReader(); r.onload = () => ok(r.result); r.readAsText(new Blob([new Uint8Array([0xCF, 0xF0])]), 'windows-1251'); })", "Пр");
    js(__LINE__, "new Promise((ok) => { const r = new FileReader(); r.onload = () => ok(r.result); r.readAsText(new Blob([new Uint8Array([0xCF, 0xF0])], { type: 'text/plain;charset=windows-1251' }), 'nonsense'); })", "Пр");
    const auto xhr = [&](int line, const std::string& url, const std::string& before, const std::string& result, std::string_view want) {
        js(line, "new Promise((ok) => { const x = new XMLHttpRequest(); x.open('GET', '" + url + "'); " + before + " x.onload = () => ok(" + result + "); x.send(); })", want);
    };
    xhr(__LINE__, "/w", "", "x.responseText", "Пр");
    xhr(__LINE__, "/n", "", "x.responseText", "é\uFFFD");
    xhr(__LINE__, "/w", "x.overrideMimeType('text/plain; charset=koi8-r');", "x.responseText", "оП");
    xhr(__LINE__, "/w", "x.overrideMimeType('text/plain; charset=x-user-defined');", "x.responseText.charCodeAt(0).toString(16)", "f7cf");
    xhr(__LINE__, "/w", "x.overrideMimeType('text/html');", "x.responseText", "Пр");
    xhr(__LINE__, "/h", "x.responseType = 'document';", "x.response.querySelector('p').textContent", "Пр");
    // Headers are bytes for scripts, cookies are text
    xhr(__LINE__, "/b", "", "x.getResponseHeader('content-type') + document.cookie", "text/plain; x=éÐa=é\uFFFD");
    js(__LINE__, "fetch('/request', { headers: { 'x-a': 'é' } }).then((r) => r.arrayBuffer()).then((a) => new TextDecoder('koi8-r').decode(a).match(/x-a: (.*)/i)[1].trim())", "И");
    js(__LINE__, "(() => { try { new Headers({ a: 'П' }); return 'no'; } catch (e) { return e.name; } })()", "TypeError");
    js(__LINE__, "fetch('/w').then((r) => r.text())", "\uFFFD\uFFFD"); // always UTF-8
    js(__LINE__, "fetch('/n').then((r) => r.text())", "é\uFFFD");
    js(__LINE__, "fetch('data:text/plain,%C3%A9%ff%zz').then((r) => r.arrayBuffer()).then((a) => [...new Uint8Array(a)].join())", "195,169,255,37,122,122");
    js(__LINE__, "new Promise((ok) => { const w = new Worker('/worker'); w.onmessage = (e) => ok(e.data); w.onerror = (e) => ok(e.message); })", "Прé");
    js(__LINE__, "[document.charset, document.inputEncoding, new DOMParser().parseFromString('x', 'text/html').characterSet].join()", "KOI8-R,KOI8-R,UTF-8");
}

// What a page sends has its encoding, only the query of an address and a form
void test_addresses() {
    Url page = Url::parse("http://a.b/x/y?q");
    page.query_encoding = Encoding::Windows1251;
    CHECK(Url::resolve(page, "/П?П=\"1 2\"&\u20AC\u00E9#П").str() == "http://a.b/%D0%9F?%CF=%221%202%22&%88%26%23233%3B#%D0%9F");
    CHECK(Url::resolve(page, "?П%20").str() == "http://a.b/x/y?%CF%20" && Url::resolve(page, "http://c.d/?П").query == "%CF" && Url::resolve(page, "//c.d/?П").query == "%CF");
    CHECK(Url::resolve(page, "ws://c.d/?П").query == "%D0%9F" && Url::resolve(Url::resolve(page, "z"), "?П").query == "%D0%9F");
    page.query_encoding = Encoding::Iso2022Jp;
    CHECK(Url::resolve(page, "?あ\u00E9a").query == "%1B$B$%22%1B(B%26%23233%3Ba");
    page.query_encoding = Encoding::Utf16le;
    CHECK(Url::resolve(page, "?é").query == "%C3%A9" && Url::parse("http://a.b/?\xFF").query == "%FF");

    const auto form = [](int line, const std::string& attributes, const std::string& fields, std::string_view want) {
        FileServer server({{"/p", {"text/html; charset=windows-1251", "<form id=f action=/r " + attributes + ">" + fields + "</form>"}}, {"/r", {"text/html", "<p>"}}});
        Browser b(800, 600, true);
        b.navigate(server.origin + "/p");
        std::string res;
        b.js_engine().eval("f.submit(); 0", &res);
        for (int i = 0; i < 20; ++i) b.tick_frame(true, 0.016f);
        b.js_engine().eval("location.search", &res);
        if (res != want) std::fprintf(stderr, "  got:  %s\n  want: %.*s\n", res.c_str(), static_cast<int>(want.size()), want.data());
        record_test_result(res == want, __FILE__, line, "fields of a form");
    };
    const std::string field = "<input name=a value='\xCF&#128512;*~'>", hidden = "<input type=hidden name=_charset_ value=x>";
    form(__LINE__, "", field + hidden, "?a=%CF%26%23128512%3B*%7E&_charset_=windows-1251");
    form(__LINE__, "accept-charset='nonsense UTF-8 koi8-r'", field, "?a=%D0%9F%F0%9F%98%80*%7E");
    form(__LINE__, "accept-charset='UTF-8, koi8-r'", field, "?a=%F0%26%23128512%3B*%7E"); // only spaces separate, "UTF-8," is unknown
    form(__LINE__, "accept-charset='koi8-r utf-8'", field + hidden, "?a=%F0%26%23128512%3B*%7E&_charset_=KOI8-R");

    check_page(__LINE__, {{"/p", {"text/html; charset=windows-1251", "<style>:target { color: rgb(1, 2, 3) }</style><p id='\xCF'>"}}},
               "(location.hash = '#П', getComputedStyle(document.querySelector('p')).color)", "rgb(1, 2, 3)");
}

void test_file_names() {
    const std::pair<std::string_view, std::string_view> headers[] = {
        {"attachment; filename=a.txt", "a.txt"},
        {"attachment; filename=\"a; b \\\"c.txt\"; size=3", "a; b _c.txt"},
        {"attachment; filename=\"x.txt\"; filename*=UTF-8''%D0%9F%20%E2%82%AC.txt", "П €.txt"},
        {"attachment; FileName*=iso-8859-1'en'%E9.txt; filename=x", "é.txt"},
        {"attachment; filename*=nonsense''%E9; filename=x", "x"},
        {"attachment; filename=\xD0\x9F.txt", "П.txt"},
        {"attachment; filename=\xE9.txt", "é.txt"},
        {"attachment; filename*=UTF-8''..%2F..%2Fetc%2Fpasswd", "passwd"},
        {"attachment; filename*=UTF-8''a%00%0Ab%E2%80%AEgpj.exe", "a__b_gpj.exe"},
        {"attachment; notfilename=x", ""},
        {"attachment", ""},
    };
    for (const auto& [header, name] : headers) {
        const std::string got = disposition_file_name(header);
        if (got != name) std::fprintf(stderr, "  got:  %s\n", got.c_str());
        CHECK(got == name);
    }
    CHECK(path_file_name("/x/%D0%9F%2Fb.html") == "b.html" && path_file_name("/%D0%9F.html") == "П.html" && path_file_name("/%E9") == "é" && path_file_name("/x/") == "download.bin");
    CHECK(safe_file_name("..") == "download.bin" && safe_file_name(" .a. ") == "a" && safe_file_name("a\xFF") == "a\uFFFD" && safe_file_name("a:b") == "a_b");
    std::string many;
    for (int i = 0; i < 100; ++i) many += "e\u0301";
    const std::string cut = safe_file_name(many + ".tar");
    CHECK(cut.size() == 250 + 4 - 250 % 3 && cut.ends_with("e\u0301.tar"));
}

// The complete IdnaTestV2.txt and NormalizationTest.txt of Unicode ran against this; these are samples of each rule
void test_host_names() {
    const std::tuple<std::string_view, std::string_view, std::string_view> hosts[] = {
        {"EXAMPLE.com", "example.com", "example.com"},
        {"a_b.de", "a_b.de", "a_b.de"},
        {"Пример.рф", "xn--e1afmkfd.xn--p1ai", "пример.рф"},
        {"faß.de", "xn--fa-hia.de", "faß.de"},
        {"mu\u0308ller.de", "xn--mller-kva.de", "müller.de"},
        {"１２３。例え.JP", "123.xn--r8jz45g.jp", "123.例え.jp"},
        {"한국.kr", "xn--3e0b707e.kr", "한국.kr"},
        {"ليبيا.com", "xn--mgbb7fyab.com", "ليبيا.com"},
        {"XN--MLLER-kva.de", "xn--mller-kva.de", "müller.de"},
        {"\u0430рр\u04CF\u0435.com", "xn--80ak6aa92e.com", "xn--80ak6aa92e.com"}, // looks like a Latin word
        {"p\u0430ypal.com", "xn--pypal-4ve.com", "xn--pypal-4ve.com"},
        {"a\u00ADb", "ab", "ab"},
        {"", "", ""}, {"a b", "", ""}, {"a%b", "", ""}, {"a\xFF", "", ""}, {"xn--a", "", ""}, {"xn--abc-", "", ""}, {"\u0301a", "", ""},
        {"a\u200Db", "", ""}, {"\uFDD0", "", ""}, {"اa.b", "", ""}, {"a\u2100b", "", ""},
    };
    for (const auto& [host, ascii, shown] : hosts) {
        const std::string got = host_to_ascii(host), display = host_for_display(got);
        if (got != ascii || display != shown) std::fprintf(stderr, "  got:  %s, %s\n", got.c_str(), display.c_str());
        CHECK(got == ascii && display == shown);
    }
    const Url u = Url::parse("http://Пример.рф:81/п у/%20?ю=%CF%D0%9F#%E2%80%AEя");
    CHECK(u.str() == "http://xn--e1afmkfd.xn--p1ai:81/%D0%BF%20%D1%83/%20?%D1%8E=%CF%D0%9F#%E2%80%AE%D1%8F");
    CHECK(u.for_display() == "http://пример.рф:81/п%20у/%20?ю=%CFП#%E2%80%AEя" && Url::parse(u.for_display()).str() == u.str());
    CHECK(Url::parse("http://ex%41mple.com/").host == "example.com" && !Url::parse("http://a%2Fb/").valid && !Url::parse("http://a b/").valid);
    CHECK(Url::parse("http://[::1]:8080/a").str() == "http://[::1]:8080/a" && Url::parse("http://[::1]/").origin() == "http://[::1]");
    CHECK(Url::parse("file:///a/b").str() == "file:///a/b" && Url::parse("about:blank").for_display() == "about:blank");
}

} // namespace

void run_encoding_tests() {
    test_all_characters();
    test_single_bytes();
    test_utf();
    test_iso_2022_jp();
    test_labels();
    test_pages();
    test_parts_of_a_page();
    test_scripts_apis();
    test_addresses();
    test_file_names();
    test_host_names();
}
