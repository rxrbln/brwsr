// Browser engine shell implementation with parallel subresource batching & media filtering
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "browser/rendered_text.h"
#include "browser/typed_address.h"
#include "layout/media_bar.h"
#include "layout/field_text.h"
#include "layout/space3d.h"
#include "core/bytes.h"
#include "core/file_name.h"
#include "core/memory_profile.h"
#include "core/stack.h"
#include "core/text.h"
#include "core/str.h"
#include "core/thread_pool.h"
#include "css/computed_names.h"
#include "css/invalidation.h"
#include "css/rule_text.h"
#include "gfx/moving_layers.h"
#include "gfx/paint.h"
#include "gfx/svg_file.h"
#include "html/form_values.h"
#include "html/parser.h"
#include "media/jit_dsp.h"
#include "media/media.h"
#include "media/media_types.h"
#include "net/security.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <time.h>
#include <set>
#include <chrono>
#include <thread>
#include <unordered_set>
#ifndef BRWSR_KRNL
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <errno.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <filesystem>
#endif
#endif

namespace brwsr {

namespace {

// Skip known third-party ad/analytics scripts that stall page loads without contributing UI
bool is_tracker_host(std::string_view host) {
    for (auto s : kBlockedHosts)
        if (host.find(s) != std::string_view::npos) return true;
    return false;
}

// Security: prevent remote http(s):// documents from loading local file:// resources (LFI/SSRF)
bool is_url_allowed_from(const Url& initiator, const Url& target) {
    if (!target.valid) return false;
    if (target.scheme == "file" && initiator.scheme != "file") return false;
    return true;
}

// As the URL standard reads it: leading blanks and controls, tabs and line breaks do not count
bool is_javascript_url(std::string_view s) {
    constexpr std::string_view scheme = "javascript:";
    size_t matched = 0;
    for (char c : s) {
        if (c == '\t' || c == '\n' || c == '\r' || (matched == 0 && static_cast<unsigned char>(c) <= 0x20)) continue;
        if ((c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c) != scheme[matched]) return false;
        if (++matched == scheme.size()) return true;
    }
    return false;
}

} // namespace
std::string document_origin(const Url& u) {
    if (u.scheme == "http" || u.scheme == "https") return u.origin();
    return u.scheme == "file" ? kFileOrigin : "null";
}
namespace {

std::string_view bytes_of(const HttpResponse& res) {
    return {reinterpret_cast<const char*>(res.body.data()), res.body.size()};
}

// The text of a page. `encoding`, by the order of the HTML standard: byte order mark, Content-Type, <meta>, that of the
// document around it if both have the same origin, windows-1252
std::string page_text(const HttpResponse& res, const Url& url, Encoding& encoding, Encoding around = Encoding::None) {
    const std::string_view bytes = bytes_of(res);
    const std::string type = ascii_lower(std::string_view(res.content_type).substr(0, res.content_type.find(';')));
    const bool xml = type.find("xml") != std::string::npos, html = !xml && (type.empty() || type.find("text/html") != std::string::npos);
    size_t mark = 0;
    Encoding e = type_encoding(res.content_type);
    const bool certain = e != Encoding::None || byte_order_mark(bytes, mark) != Encoding::None;
    if (!certain) e = xml ? xml_encoding(bytes) : html ? html_encoding(bytes) : Encoding::None;
    const bool declared = certain || e != Encoding::None;
    if (e == Encoding::None && (xml || type.find("json") != std::string::npos)) e = Encoding::Utf8;
    if (e == Encoding::None && around != Encoding::Utf16le && around != Encoding::Utf16be) e = around;
    // Files have no Content-Type that could tell
    if (e == Encoding::None) e = url.scheme == "file" && is_valid_utf8(bytes) ? Encoding::Utf8 : Encoding::Windows1252;
    std::string text = decode_text(bytes, e, &encoding);
    // A <meta> behind the bytes that are searched for one still counts
    if (html && !declared && bytes.size() > 1024 && ascii_lower(bytes).find("charset") != std::string::npos) {
        if (const auto doc = parse_html(text)) {
            for (const Node* meta : doc->get_elements_by_tag("meta")) {
                e = meta_encoding(meta->attr("charset"), meta->attr("http-equiv"), meta->attr("content"));
                if (e == Encoding::None) continue;
                if (e != encoding) text = decode_text(bytes, e, &encoding);
                break;
            }
        }
    }
    return text;
}

std::string html_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':  out += "&amp;"; break;
        case '<':  out += "&lt;"; break;
        case '>':  out += "&gt;"; break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

// The type that decides how a document shows a response: an unknown one is guessed by the signatures of the MIME Sniffing standard
std::string document_type(const HttpResponse& res) {
    const std::string type = extract_mime_essence(res.content_type);
    if (!type.empty() && type != "unknown/unknown" && type != "application/unknown" && type != "*/*") return type;
    std::string_view s = bytes_of(res);
    static constexpr std::pair<std::string_view, const char*> kPictures[] = {
        {"GIF87a", "image/gif"}, {"GIF89a", "image/gif"}, {"\x89PNG\r\n\x1a\n", "image/png"}, {"\xff\xd8\xff", "image/jpeg"}, {"BM", "image/bmp"}, {{"\0\0\1\0", 4}, "image/x-icon"}};
    for (const auto& [mark, name] : kPictures) if (s.starts_with(mark)) return name;
    if (s.starts_with("RIFF") && s.substr(std::min<size_t>(8, s.size())).starts_with("WEBPVP")) return "image/webp";
    if (has_nosniff(res.headers)) return "text/plain"; // never to a type that runs scripts
    s.remove_prefix(std::min(s.find_first_not_of("\t\n\f\r "), s.size()));
    if (s.starts_with("<!--")) return "text/html";
    static constexpr std::string_view kTags[] = {"<!doctype html", "<html", "<head", "<script", "<iframe", "<h1", "<div", "<font", "<table", "<a", "<style", "<title", "<b", "<body", "<br", "<p"};
    for (const std::string_view tag : kTags)
        if (s.size() > tag.size() && ascii_ieq(s.substr(0, tag.size()), tag) && (s[tag.size()] == ' ' || s[tag.size()] == '>')) return "text/html";
    return "text/plain";
}

bool is_bitmap_type(std::string_view type) { return type.starts_with("image/") && type != "image/svg+xml"; }

// Markup for the document that shows a response: what is no markup by its type is never read as such
int64_t last_modified_of(const HttpResponse& res) {
    int64_t at = 0;
    const auto it = res.headers.find("last-modified");
    return it != res.headers.end() && parse_http_date(it->second, at) ? at : 0;
}

std::string page_markup(const HttpResponse& res, const Url& url, Encoding& encoding, Encoding around = Encoding::None) {
    const std::string type = url.scheme == "about" ? "text/html" : document_type(res);
    if (type == "text/html" || type == "application/xhtml+xml" || type == "image/svg+xml") return page_text(res, url, encoding, around);
    const std::string head = "<!doctype html><html><head><title>" + html_escape(url.str()) + "</title></head>";
    if (is_bitmap_type(type)) return head + "<body style=\"margin:0\"><img src=\"" + html_escape(url.str()) + "\"></body></html>";
    const std::string text = page_text(res, url, encoding, around);
    return head + "<body><pre>" + (text.starts_with("\n") ? "\n" : "") + html_escape(text) + "</pre></body></html>"; // the first line end after <pre> is dropped
}

std::string script_text(const HttpResponse& res, const Node* script, const Document& doc, bool is_module) {
    if (is_module) return decode_text(bytes_of(res), Encoding::Utf8);
    return brwsr::script_text(bytes_of(res), res.content_type, script ? script->attr("charset") : std::string_view(), doc.encoding);
}

// `around` is the encoding of the page or sheet that names it
Stylesheet parse_sheet(const HttpResponse& res, Encoding around, const MediaEnv& env, std::string_view base) {
    std::string text;
    const Encoding declared = css_encoding(bytes_of(res), res.content_type, around);
    Encoding encoding = Encoding::Utf8;
    Stylesheet sheet = parse_css(decode_view(bytes_of(res), declared, text, &encoding), env, base);
    sheet.encoding = encoding;
    return sheet;
}

// What says nothing about its encoding has the one of the page or sheet that names it
std::string sheet_key(const std::string& url, Encoding around) {
    return "link:" + (around == Encoding::Utf8 ? std::string() : std::string(encoding_name(around)) + " ") + url;
}

struct SheetFile {
    std::string key, base_url;
    const HttpResponse* file;
    Encoding around;
    Stylesheet parsed;
};

void parse_sheets(std::vector<SheetFile>& files, const MediaEnv& env) {
    const auto parse = [&](size_t i) { files[i].parsed = parse_sheet(*files[i].file, files[i].around, env, files[i].base_url); };
    if (files.size() > 1) global_thread_pool().parallel_for(files.size(), parse, 8);
    else if (!files.empty()) parse(0);
}

// <meta name=referrer>; an unknown value changes nothing
void parse_referrer_meta(const Node& meta, ReferrerPolicy& policy) {
    if (ReferrerPolicy found{}; parse_referrer_policy(meta.attr("content"), found)) policy = found;
}

// As it was when the frame's document was loaded
Sandbox loaded_sandbox(const Node& frame) { return frame.iframe_doc ? frame.iframe_doc->sandbox : sandbox_of(frame); }

// Where a link or form goes: its own attribute, else that of the first <base target>
std::string_view navigation_target(const Node& n) {
    if (n.has_attr("target")) return trim_view(n.attr("target"));
    std::string_view found;
    std::function<void(const Node*)> walk = [&](const Node* c) {
        if (!c || !found.empty()) return;
        if (c->is_element() && c->tag == "base") found = trim_view(c->attr("target"));
        for (const auto& ch : c->children) walk(ch.get());
    };
    if (n.owner_doc) walk(static_cast<const Document*>(n.owner_doc)->root.get());
    return found;
}

const char* csp_directive(RequestDestination dest) {
    switch (dest) {
    case RequestDestination::Script: return "script-src-elem";
    case RequestDestination::Style: return "style-src-elem";
    case RequestDestination::Image: return "img-src";
    case RequestDestination::Font: return "font-src";
    case RequestDestination::Audio:
    case RequestDestination::Video: return "media-src";
    case RequestDestination::Iframe: return "frame-src";
    case RequestDestination::Worker: return "worker-src";
    default: return "connect-src";
    }
}

// What the target of a redirect has to meet
RedirectCsp redirect_csp(const DocumentCsp& csp, RequestDestination dest, std::string_view nonce = {}, bool parser_inserted = true) {
    if (!csp.policies) return {};
    return {csp.policies, csp_directive(dest), csp.self, std::string(nonce), parser_inserted};
}

// HTML "crossorigin" attribute: the element's request becomes a CORS request
void apply_crossorigin(RequestPolicy& policy, bool present, std::string_view value) {
    if (!present) return;
    policy.mode = RequestMode::Cors;
    policy.credentials = ascii_ieq(trim_view(value), "use-credentials") ? CredentialsMode::Include : CredentialsMode::SameOrigin;
}

// The referrerpolicy attribute goes before the policy of the document
ReferrerPolicy referrer_policy_or(std::string_view attribute, ReferrerPolicy of_document) {
    ReferrerPolicy own{};
    return attribute.find(',') == std::string_view::npos && parse_referrer_policy(attribute, own) ? own : of_document;
}

ReferrerPolicy element_referrer_policy(const Node& n, ReferrerPolicy of_document) {
    if (n.tag == "a" || n.tag == "area" || n.tag == "form")
        for (std::string_view word : split_ws(n.attr("rel"))) if (ascii_ieq(word, "noreferrer")) return ReferrerPolicy::NoReferrer;
    return n.tag == "form" ? of_document : referrer_policy_or(n.attr("referrerpolicy"), of_document);
}

bool is_supported_image_type(std::string_view type) {
    std::string_view trimmed = trim_view(type);
    if (trimmed.empty()) return true;
    size_t semi = trimmed.find(';');
    std::string_view essence = trim_view(semi == std::string_view::npos ? trimmed : trimmed.substr(0, semi));
    if (essence.empty()) return true;
    return ascii_ieq(essence, "image/png") || ascii_ieq(essence, "image/jpeg") ||
           ascii_ieq(essence, "image/jpg") || ascii_ieq(essence, "image/webp") ||
           ascii_ieq(essence, "image/jxl") || ascii_ieq(essence, "image/avif") ||
           ascii_ieq(essence, "image/gif") || ascii_ieq(essence, "image/bmp") ||
           ascii_ieq(essence, "image/x-icon") || ascii_ieq(essence, "image/vnd.microsoft.icon") ||
           ascii_ieq(essence, "image/svg+xml");
}

int64_t mono_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000) - paused_ms();
}

constexpr int64_t kInitialLoadTotalBudgetMs  = 60000;
constexpr int64_t kInitialLoadScriptBudgetMs = 45000;
constexpr int64_t kInitialLoadIframeBudgetMs = 6000;
constexpr int64_t kLoadTickMs = 16;
constexpr int64_t kLoadEventWaitMs = 5000; // of a headless navigation; the event itself can come later
constexpr int64_t kArrivalPatienceMs = 8000; // for a script in a headless browser
constexpr double  kLoadFetchPatienceMs = 6000.0; // idle time for requests after the load event of a headless navigation
constexpr int64_t kPerIframeScriptBudgetMs   = 8000;
constexpr int     kMaxInitialNavHops         = 3;

std::string_view find_first_base_href(Node* root) {
    if (!root) return {};
    std::string_view found;
    walk_nodes(root, false, [&](Node* n) {
        if (!found.empty()) return false;
        if (n->is_element()) {
            if (n->tag == "noscript" || n->tag == "template") return false;
            if (n->tag == "base" && n->has_attr("href")) {
                std::string_view h = trim_view(n->attr("href"));
                if (!h.empty()) {
                    found = h;
                    return false;
                }
            }
        }
        return true;
    });
    return found;
}

// HTML5 §4.2.5.3: parse <meta http-equiv="refresh" content="delay; url=...">
bool parse_meta_refresh(std::string_view content, int& out_delay_sec, std::string& out_url) {
    out_delay_sec = -1;
    out_url.clear();
    std::string_view s = trim_view(content);
    if (s.empty()) return false;
    size_t i = 0;
    int delay = 0;
    bool has_digit = false;
    while (i < s.size() && is_ascii_digit(s[i])) {
        has_digit = true;
        if (delay < 1000000) delay = delay * 10 + (s[i] - '0');
        ++i;
    }
    if (!has_digit) return false;
    // Skip optional fractional part (e.g. "0.5")
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && is_ascii_digit(s[i])) ++i;
    }
    out_delay_sec = delay;
    while (i < s.size() && is_ascii_space(s[i])) ++i;
    if (i >= s.size()) return true;
    if (s[i] == ';' || s[i] == ',') ++i;
    while (i < s.size() && is_ascii_space(s[i])) ++i;
    std::string_view rest = s.substr(i);
    if (rest.size() >= 4 && ascii_ieq(rest.substr(0, 3), "url")) {
        size_t p = 3;
        while (p < rest.size() && is_ascii_space(rest[p])) ++p;
        if (p < rest.size() && rest[p] == '=') {
            ++p;
            while (p < rest.size() && is_ascii_space(rest[p])) ++p;
            rest = rest.substr(p);
        }
    }
    if (!rest.empty() && (rest.front() == '"' || rest.front() == '\'')) {
        char q = rest.front();
        rest.remove_prefix(1);
        size_t end = rest.find(q);
        if (end != std::string_view::npos) rest = rest.substr(0, end);
    }
    rest = trim_view(rest);
    if (!rest.empty()) out_url.assign(rest.data(), rest.size());
    return true;
}

bool color_eq(Color a, Color b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

#ifndef BRWSR_KRNL
std::string sanitize_tsv_field(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

std::string default_config_dir() {
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local)
        return std::string(local) + "/" BRWSR_NAME;
#endif
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0]) {
        return std::string(xdg) + "/" BRWSR_NAME;
    }
    if (const char* home = std::getenv("HOME"); home && home[0]) {
        return std::string(home) + "/.config/" BRWSR_NAME;
    }
    return {};
}

std::string default_download_dir() {
#ifdef _WIN32
    if (const char* profile = std::getenv("USERPROFILE"); profile && *profile)
        return std::string(profile) + "/Downloads";
    if (const char* temp = std::getenv("TEMP"); temp && *temp) return temp;
#endif
    if (const char* home = std::getenv("HOME"); home && home[0]) {
        return std::string(home) + "/Downloads";
    }
    return "/tmp";
}

bool ensure_dir_recursive(const std::string& path) {
    if (path.empty()) return false;
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec && std::filesystem::is_directory(path, ec);
#else
    std::string cur;
    cur.reserve(path.size());
    size_t i = 0;
    if (path[0] == '/') {
        cur.push_back('/');
        i = 1;
    }
    while (i < path.size()) {
        size_t next = path.find('/', i);
        std::string part = (next == std::string::npos) ? path.substr(i) : path.substr(i, next - i);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += part;
            if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                struct stat st{};
                if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
            }
        }
        if (next == std::string::npos) break;
        i = next + 1;
    }
    return true;
#endif
}
#endif

} // namespace

void scrolled_by(const LayoutBox& root, const StyleMap& styles, const Node* node, float& sx, float& sy) {
    const Node* next = nullptr;
    for (const Node* n = node; n; n = next) {
        next = n->parent ? n->parent : n->shadow_host;
        const auto it = styles.find(n);
        if (it == styles.end()) continue;
        const LayoutBox* b = nullptr;
        if (it->second.position == Position::Fixed) {
            for (b = root.find_box(n), b = b ? b->parent : nullptr; b && !(b->node && contains_fixed(b->node, b->style));) b = b->parent;
            if (b) { next = b->node; continue; } // moves with this one
            sx = sy = 0.0f;
        } else if (it->second.position == Position::Sticky && (b = root.find_box(n)) && b->is_sticky) sy -= b->sticky.at(sy) - b->sticky.orig;
        else continue;
        return;
    }
}

int64_t Page::initial_load_elapsed_ms() const {
    return (_load_start_ms > 0) ? (mono_ms() - _load_start_ms) : 0;
}

int64_t Page::initial_load_remaining_ms() const {
    int64_t rem = kInitialLoadTotalBudgetMs - initial_load_elapsed_ms();
    return rem > 0 ? rem : 0;
}

ViewportMeta parse_viewport_meta(std::string_view content) {
    ViewportMeta vm;
    if (trim_view(content).empty()) return vm;
    vm.present = true;
    size_t i = 0, n = content.size();
    while (i < n) {
        while (i < n && (is_ascii_space(content[i]) || content[i] == ',' || content[i] == ';')) ++i;
        if (i >= n) break;
        size_t ks = i;
        while (i < n && content[i] != '=' && content[i] != ',' && content[i] != ';') ++i;
        std::string key = ascii_lower(trim_view(content.substr(ks, i - ks)));
        std::string val;
        if (i < n && content[i] == '=') {
            ++i;
            size_t vs = i;
            while (i < n && content[i] != ',' && content[i] != ';') ++i;
            val = ascii_lower(trim_view(content.substr(vs, i - vs)));
        }
        if (key == "width") {
            if (val == "device-width") {
                vm.width_device = true;
                vm.width = 0.0f;
            } else {
                float w = 0.0f;
                if (parse_float(val, w) && w >= 100.0f) {
                    vm.width_device = false;
                    vm.width = std::clamp(w, 200.0f, 4096.0f);
                }
            }
        } else if (key == "initial-scale") {
            float sc = 0.0f;
            if (parse_float(val, sc) && sc > 0.0f) vm.initial_scale = std::clamp(sc, 0.25f, 5.0f);
        } else if (key == "minimum-scale") {
            float sc = 0.0f;
            if (parse_float(val, sc) && sc > 0.0f) vm.min_scale = std::clamp(sc, 0.1f, 5.0f);
        } else if (key == "maximum-scale") {
            float sc = 0.0f;
            if (parse_float(val, sc) && sc > 0.0f) vm.max_scale = std::clamp(sc, 0.25f, 10.0f);
        } else if (key == "user-scalable") {
            if (val == "no" || val == "0" || val == "false") vm.user_scalable = false;
            else if (val == "yes" || val == "1" || val == "true") vm.user_scalable = true;
        }
    }
    if (vm.max_scale < vm.min_scale) vm.max_scale = vm.min_scale;
    return vm;
}

Browser::Browser(int width, int height, bool headless, DeviceProfile profile,
                 std::shared_ptr<FontEngine> shared_fonts)
    : _shared(width, height, headless, profile, std::move(shared_fonts)) {
    init_rivr_media_jit();
    _shared._dpr = (profile == DeviceProfile::Desktop) ? 1.0f : 2.0f;
    _shared._sw.resize(_shared._w, _shared._h);
    _shared._tabs.emplace_back();
    _page = &add_page(_shared._tabs[0]);
#ifndef BRWSR_KRNL
    _shared._download_dir = default_download_dir();
    if (!_shared._headless) {
        _shared._config_dir = default_config_dir();
        load_persistent_data();
        if (!_shared._config_dir.empty() && ensure_dir_recursive(_shared._config_dir)) {
            _shared._http.set_cookies_path(_shared._config_dir + "/cookies.tsv");
        }
        std::string cdir = HttpClient::default_cache_dir();
        if (!cdir.empty()) _shared._http.set_cache_dir(cdir);
    }
#endif
    _page->apply_device_user_agent();
    _page->come_to_front();
}

Browser::~Browser() {
    for (const TabState& t : _shared._tabs) if (t.page) t.page->_destroying = true;
    set_async_wakeup_callback(nullptr);
    if (const auto downloads = _shared._bg_downloads) {
        downloads->cancel_gen.fetch_add(1, std::memory_order_release);
#ifndef BRWSR_KRNL
        std::unique_lock<std::mutex> lk(downloads->mu);
        downloads->wakeup_cb = nullptr;
        downloads->cv.wait(lk, [&]() { // they use the client
            return downloads->active_count.load(std::memory_order_acquire) == 0;
        });
#else
        downloads->wakeup_cb = nullptr;
#endif
    }
#ifndef BRWSR_KRNL
    if (const auto writer = _shared._bg_history) {
        std::unique_lock<std::mutex> lk(writer->mu);
        writer->cv.wait(lk, [&]() { return writer->inflight == 0; });
    }
    if (!_shared._config_dir.empty() && (!_shared._headless || _shared._config_dir_explicit)) {
        if (ensure_dir_recursive(_shared._config_dir)) {
            _shared._http.flush_cookies(true);
        }
    }
#endif
    // The last scripts may still ask for the page in front
    for (const TabState& t : _shared._tabs) if (t.page) t.page->close_document();
}

TabState::TabState() = default;
TabState::~TabState() = default;
TabState::TabState(TabState&&) noexcept = default;
TabState& TabState::operator=(TabState&&) noexcept = default;

Page::Page(Browser& browser, BrowserShared& shared, std::shared_ptr<SessionAreas> session) : _browser(browser), _shared(shared), _session(std::move(session)) {
    _js.set_font_page(_id);
    _js.set_headless(_headless);
}

Page::~Page() {
    stop_document_request();
    close_document();
    _fonts.forget_page(_id);
}

// The window follows the load of the page in front, and stops it
bool Page::in_front() const { return &_browser.page() == this; }
bool Page::is_cancelled() const { return in_front() ? _is_cancelled && _is_cancelled() : _shared._quit.is_cancelled(); }
void Page::report_progress(float done, bool has_content) {
    if (in_front() && _on_progress) _on_progress(done, has_content);
}
void Page::set_wakeup(const BrowserShared::AsyncWakeupCallback& cb) {
    _js_fetches.set_wakeup(cb);
    _http.group().set_complete_callback(cb);
}
void Browser::set_cancel_token(CancelToken token) {
    _shared._cancel = token;
    _page->_http.group().set_cancel_token(token);
}
void Page::tell_navigation(const std::string& url) {
    if (in_front() && _on_begin_navigation) _on_begin_navigation(url);
}

// HTML "navigate": a document that is being unloaded goes nowhere else
bool Page::is_leaving(const Document* doc) const {
    while (doc && !doc->leaving) {
        const Node* frame = containing_frame(doc);
        doc = frame ? frame->owner_doc : nullptr;
    }
    return doc;
}

void Page::leave_document(Node* frame) {
    const std::shared_ptr<Document> inner = frame ? frame->iframe_doc : nullptr;
    Document* doc = frame ? inner.get() : _doc.get();
    if (!doc || !doc->root || !_js.available() || std::exchange(doc->leaving, true)) return;
    ++_unloading;
    _js.page_step("leave", frame);
    --_unloading;
    std::vector<NodeRef> frames;
    if (doc->_has_iframes) walk_nodes(doc->root.get(), true, [&](Node* n) {
        if (n->iframe_doc) frames.emplace_back(n);
        return true;
    }, false);
    for (const NodeRef& f : frames) if (f && f->connected && f->owner_doc == doc) leave_document(f);
    doc->leaving = false;
}

void Page::set_hidden(bool hidden) {
    if (std::exchange(_hidden, hidden) == hidden) return;
    _js.set_hidden(hidden);
    if (!_doc || !_doc->root) return;
    const char* state = hidden ? "hidden" : "visible";
    std::vector<NodeRef> frames;
    const auto collect = [&](const auto& self, Document& doc) -> void {
        if (doc._has_iframes && doc.root) walk_nodes(doc.root.get(), true, [&](Node* n) {
            if (!n->iframe_doc) return;
            frames.emplace_back(n);
            self(self, *n->iframe_doc);
        }, false);
    };
    collect(collect, *_doc);
    _js.page_step(state);
    for (const NodeRef& f : frames) if (f && f->connected) _js.page_step(state, f.get()); // a handler may remove some
}

void Page::close_document() {
    _parser.reset();
    if (_doc) _doc->on_node_destroyed = nullptr;
    _js.detach();
    _hovered_node = nullptr;
    _active_node = nullptr;
    _mousedown_node = nullptr;
    _scrubbing_media = nullptr;
    _dragging_range = nullptr;
    _open_select = nullptr;
    _open_select_hover = -1;
    _open_datalist = nullptr;
    _open_datalist_hover = -1;
    _open_picker = nullptr;
    _invalid_control = nullptr;
    _picker_type_buf.clear();
    _selection = {};
    _selection_rects.clear();
    _has_ce_caret = false;
    _ce_caret_rect = {};
    _dnd = {};
    _transitions.clear();
    _svg_shown.clear();
    _svg_hits.clear();
    _marked_svgs.clear();
    _svg_users = nullptr;
    ++_page_number;
    _find_matches.clear();
    _find_active = -1;
    _animated_nodes.clear();
    _animations.clear();
    _script_animations.clear();
    _script_animated.clear();
    _script_ends.clear();
    _style_ends.clear();
    ++_page_number;
    _script_fonts.clear();
    _css_fonts.clear();
    _css_font_numbers.clear();
    _font_watch.clear();
    _animation_events.clear();
    _layout.reset();
    _truncated_layout_reported = _retry_truncated_layout = false;
    _styles.clear();
    _style_rule_cache.clear();
    clear_svg_raster_cache();
    _iframes.clear();
    _frame_urls.clear();
    _frame_referrer_policies.clear();
    _frame_csps.clear();
    _frame_navs.clear();
    _frame_bases.clear();
    _doc.reset();
}

void Browser::set_async_wakeup_callback(AsyncWakeupCallback cb) {
    _shared._documents.set_wakeup(cb);
    _shared._wakeup = cb;
    for (const TabState& t : _shared._tabs) if (t.page) t.page->set_wakeup(cb);
    if (_shared._bg_downloads) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_shared._bg_downloads->mu);
#endif
        _shared._bg_downloads->wakeup_cb = std::move(cb);
    }
}

const Stylesheet* Page::sheet_cache_get(const std::string& key) {
    auto it = _parsed_sheet_cache.find(key);
    if (it == _parsed_sheet_cache.end()) return nullptr;
    _sheet_cache_lru.splice(_sheet_cache_lru.begin(), _sheet_cache_lru, it->second.lru_it);
    return &it->second.sheet;
}

void Page::sheet_cache_put(const std::string& key, Stylesheet sheet) {
    auto it = _parsed_sheet_cache.find(key);
    if (it != _parsed_sheet_cache.end()) {
        it->second.sheet = std::move(sheet);
        _sheet_cache_lru.splice(_sheet_cache_lru.begin(), _sheet_cache_lru, it->second.lru_it);
        return;
    }
    _sheet_cache_lru.push_front(key);
    _parsed_sheet_cache.emplace(key, CachedSheetEntry{std::move(sheet), _sheet_cache_lru.begin()});
}

void Page::sheet_cache_trim(size_t keep) {
    while (_sheet_cache_lru.size() > std::max(keep, kMaxParsedSheetCache)) {
        _parsed_sheet_cache.erase(_sheet_cache_lru.back());
        _sheet_cache_lru.pop_back();
    }
}

void Page::sheet_cache_clear() {
    _parsed_sheet_cache.clear();
    _sheet_cache_lru.clear();
}

// Lets the pixels of an image go when there are too many; at once if they are that already
static void keep_file(Image& img, std::shared_ptr<const std::vector<uint8_t>> file) {
    img.set_encoded(std::move(file));
    if (Image::droppable_bytes.load(std::memory_order_relaxed) > active_memory_profile().image_cache_bytes) img.drop_pixels();
}

// Drops the pixels of the images that were not painted for the longest time, so that a page may have any number.
void Page::trim_images() {
    const uint32_t now = Image::paint_clock.fetch_add(1u, std::memory_order_relaxed);
    const size_t budget = active_memory_profile().image_cache_bytes;
    if (Image::droppable_bytes.load(std::memory_order_relaxed) <= budget) return;
    std::vector<std::pair<uint32_t, Image*>> old;
    for (const ResourceScope& scope : resource_scopes()) for (const auto& [url, img] : *scope.images) {
        if (!img) continue;
        const uint32_t age = now - img->last_paint.load(std::memory_order_relaxed);
        if (age > 2u) old.emplace_back(age, img.get());
    }
    std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [age, img] : old) {
        if (Image::droppable_bytes.load(std::memory_order_relaxed) <= budget - budget / 4u) break;
        img->drop_pixels();
    }
}

std::shared_ptr<Image> Page::cross_nav_img_get(const ResourceScope& scope, const std::string& key) {
    const std::string abs_url = client_url(scope.client).origin() + '\n' + key;
    auto it = _cross_nav_images.find(abs_url);
    if (it == _cross_nav_images.end()) return nullptr;
    _cross_nav_img_lru.splice(_cross_nav_img_lru.begin(), _cross_nav_img_lru, it->second.lru_it);
    return it->second.image;
}

void Page::cross_nav_img_put(const ResourceScope& scope, const std::string& key, const std::shared_ptr<Image>& img) {
    if (!img || !img->has_content()) return;
    const std::string abs_url = client_url(scope.client).origin() + '\n' + key;
    if (!ascii_istarts_with(abs_url, "http://") && !ascii_istarts_with(abs_url, "https://")) return;
    size_t approx = static_cast<size_t>(img->width) * static_cast<size_t>(img->height) * 4u;
    for (const auto& f : img->frames) approx += f.rgba.size();
    if (approx < 64u) approx = 64u;
    const size_t budget = active_memory_profile().image_cache_bytes;
    if (approx > budget / 2u) return;

    auto it = _cross_nav_images.find(abs_url);
    if (it != _cross_nav_images.end()) {
        if (_cross_nav_img_bytes >= it->second.approx_bytes) _cross_nav_img_bytes -= it->second.approx_bytes;
        else _cross_nav_img_bytes = 0;
        it->second.image = img;
        it->second.approx_bytes = approx;
        _cross_nav_img_bytes += approx;
        _cross_nav_img_lru.splice(_cross_nav_img_lru.begin(), _cross_nav_img_lru, it->second.lru_it);
    } else {
        while ((!_cross_nav_img_lru.empty()) &&
               _cross_nav_img_bytes + approx > budget) {
            const std::string& evict = _cross_nav_img_lru.back();
            auto eit = _cross_nav_images.find(evict);
            if (eit != _cross_nav_images.end()) {
                if (_cross_nav_img_bytes >= eit->second.approx_bytes) _cross_nav_img_bytes -= eit->second.approx_bytes;
                else _cross_nav_img_bytes = 0;
                _cross_nav_images.erase(eit);
            }
            _cross_nav_img_lru.pop_back();
        }
        _cross_nav_img_lru.push_front(abs_url);
        _cross_nav_images.emplace(abs_url, CachedImageEntry{img, approx, _cross_nav_img_lru.begin()});
        _cross_nav_img_bytes += approx;
    }
}

void Page::cross_nav_img_clear() {
    _cross_nav_images.clear();
    _cross_nav_img_lru.clear();
    _cross_nav_img_bytes = 0;
}

void Page::apply_device_user_agent() {
    _http.all().set_user_agent(_profile == DeviceProfile::Mobile   ? kUserAgentMobile
                         : _profile == DeviceProfile::Tablet ? kUserAgentTablet
                                                             : kUserAgentDesktop);
}

void Page::set_device_profile(DeviceProfile profile) {
    _profile = profile;
    _dpr = (profile == DeviceProfile::Desktop) ? 1.0f : 2.0f;
    apply_device_user_agent();
    update_viewport_metrics();
    sheet_cache_clear();
    _sheets_synced = false;
    _dirty_chrome = true;
    _dirty_present = true;
    if (_doc) _doc->mark_dirty();
}

void Page::set_dpr(float dpr) {
    _dpr = std::clamp(dpr, 1.0f, 4.0f);
    sheet_cache_clear();
    _sheets_synced = false;
    if (_doc) _doc->mark_dirty();
}

MediaEnv Page::media_env() const {
    MediaEnv env{_layout_w, _layout_h, _dpr, is_touch_device()};
    env.virtual_screen = _headless || is_touch_device();
    env.glyphs = &_glyphs;
    env.page = _id;
    return env;
}

MediaEnv Page::frame_env(const IframeState& st, uint32_t frame) const {
    MediaEnv env{static_cast<float>(st.width), static_cast<float>(st.height), _dpr, is_touch_device(), frame};
    env.virtual_screen = _headless || is_touch_device();
    env.glyphs = &_glyphs;
    env.page = _id;
    return env;
}

// ch, ex, cap and ic are others once a font has arrived
void Page::note_glyph_units() {
    for (const uint32_t frame : _glyphs.changed())
        if (const ResourceScope scope = resource_scope(frame); scope.doc) scope.doc->mark_style_dirty();
}

void Page::update_viewport_metrics() {
    _fit = window_fit();
    const float view_w = static_cast<float>(std::max(1, _w));
    const float view_h = std::max(1.0f, static_cast<float>(_h) - chrome_height());
    _zoom_min = _viewport_meta.min_scale;
    _zoom_max = _viewport_meta.max_scale;
    _user_scalable = _viewport_meta.user_scalable;

    if (!is_touch_device()) {
        _layout_w = view_w;
        _layout_h = view_h;
        _base_zoom = 1.0f;
        _zoom_min = 0.25f;
        _zoom_max = 5.0f;
        _user_scalable = true;
    } else if (_viewport_meta.present) {
        if (_viewport_meta.width_device) {
            _layout_w = view_w;
        } else if (_viewport_meta.width > 0.0f) {
            _layout_w = _viewport_meta.width;
        } else if (_viewport_meta.initial_scale > 0.0f) {
            _layout_w = std::max(200.0f, view_w / _viewport_meta.initial_scale);
        } else {
            _layout_w = 980.0f;
        }
        float fit_scale = view_w / std::max(1.0f, _layout_w);
        _base_zoom = (_viewport_meta.initial_scale > 0.0f) ? _viewport_meta.initial_scale : fit_scale;
        _zoom_min = std::min(_zoom_min, std::min(1.0f, fit_scale));
        _zoom_max = std::max(_zoom_max, _base_zoom);
        _layout_h = std::max(1.0f, view_h / std::max(0.1f, _base_zoom));
    } else {
        // Mobile/tablet fallback for desktop pages without <meta name="viewport">
        _layout_w = std::max(view_w, 980.0f);
        _base_zoom = view_w / _layout_w;
        _zoom_min = std::min(0.25f, _base_zoom);
        _zoom_max = 5.0f;
        _layout_h = std::max(1.0f, view_h / std::max(0.1f, _base_zoom));
    }
    _zoom = std::clamp(_base_zoom, _zoom_min, _zoom_max);
    _target_zoom = _zoom;
    _tile_scale = std::clamp(_zoom, 0.25f, 3.0f);
}

void Page::sync_js_visual_viewport() {
    const float view_w = static_cast<float>(std::max(1, _w));
    const float view_h = std::max(1.0f, static_cast<float>(_h) - chrome_height());
    const float z = std::max(0.1f, _zoom);
    _js.sync_visual_viewport(_scroll_x, _scroll_y, _scroll_x, _scroll_y, view_w / z, view_h / z, _zoom);
    if (_doc && (_scroll_x != _told_scroll_x || _scroll_y != _told_scroll_y)) {
        _told_scroll_x = _scroll_x;
        _told_scroll_y = _scroll_y;
        note_scrolled(_doc->root.get(), _instant_scroll || _headless);
    }
    _js.layout_changed();
    if (_js.script_running()) _layout_notified = false; // update() tells the observers
    else if (_layout) _js.run_observers();
}

void Page::screen_to_doc(float sx, float sy, float& doc_x, float& doc_y) const {
    const float z = std::max(0.1f, _zoom);
    doc_x = _scroll_x + (sx - _overscroll_x) / z;
    doc_y = _scroll_y + (sy - chrome_height() - _overscroll_y) / z;
}

ViewTransform Page::view_transform() const {
    ViewTransform vt;
    vt.scroll_x = _scroll_x;
    vt.scroll_y = _scroll_y;
    vt.zoom = _zoom;
    vt.tile_scale = _tile_scale;
    vt.layout_w = _layout_w;
    vt.overscroll_x = _overscroll_x;
    vt.overscroll_y = _overscroll_y;
    vt.chrome_y = chrome_height();
    vt.scroll_dir = _scroll_dir;
    return vt;
}

std::string Page::window_title() const {
    if (const std::string title = _doc ? _doc->title() : std::string(); !title.empty()) return title + " — " BRWSR_NAME;
    return BRWSR_NAME;
}

bool Page::start_resizing(Node* hit, float x, float y) {
    for (Node* n = hit; n; n = n->parent) {
        float px = x, py = y;
        const LayoutBox* box = n->is_element() ? box_of(n, px, py) : nullptr;
        bool wide = false, high = false;
        if (!box || !box->resize_grip(wide, high).contains(px, py)) continue;
        const Rect& size = box->style->box_sizing == BoxSizing::BorderBox ? box->border_box : box->content_box;
        _resizing = {n, x, y, wide ? size.w : -1.0f, high ? size.h : -1.0f, px < box->border_box.x + box->border_box.w * 0.5f};
        return true;
    }
    return false;
}

// Min and max sizes are limits of the layout as for any other value
void Page::resize_to(float x, float y) {
    const auto set = [&](const char* prop, float from, float by) {
        const float to = std::max(from + by, std::min(from, 15.0f));
        if (from >= 0.0f) _js.set_inline_style(_resizing.node.get(), prop, std::to_string(std::lround(to)) + "px");
    };
    set("width", _resizing.w, _resizing.left ? _resizing.x - x : x - _resizing.x);
    set("height", _resizing.h, y - _resizing.y);
    _dirty_present = true;
}

std::string Page::cursor() const {
    if (!_hovered_node || _ctx_open || static_cast<float>(_last_mouse_y) < chrome_height()) return "default";
    const Node* n = _hovered_node->is_element() ? _hovered_node : _hovered_node->parent;
    const StyleMap* styles = &_styles;
    for (const auto& kv : _iframes)
        if (n && kv.second.doc_keepalive.get() == n->owner_doc) styles = &kv.second.styles;
    const auto it = styles->find(n);
    const std::string* said = it != styles->end() ? it->second.svg.find("cursor") : nullptr;
    if (!said) return "default";
    const size_t last = said->rfind(' '); // behind the pictures, which are not shown
    return last == std::string::npos ? *said : said->substr(last + 1);
}

static std::string javascript_url_code(std::string_view href) {
    const std::string_view raw = trim_view(href.substr(href.find(':') + 1));
    std::string code;
    code.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            const int hi = hex_val(raw[i + 1]), lo = hex_val(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                code.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        code.push_back(raw[i]);
    }
    return code;
}

bool Page::execute_javascript_url(std::string_view href, const Node* source) {
    if (!is_javascript_url(href)) return false;
    if (!(source && source->owner_doc ? csp_of(*source->owner_doc) : csp_of(0u)).allows("script-src-attr", "")) {
        log_console("[security] Blocked javascript: URL by Content-Security-Policy");
        return true;
    }
    const std::string code = javascript_url_code(href);
    if (source && source->owner_doc != _doc.get()) {
        // From a frame: only ever in the frame, if its sandbox allows scripts
        Node* element = nullptr;
        const IframeState* fr = frame_of(source, &element);
        if (fr && element->iframe_doc->sandbox.allows("allow-scripts") && !code.empty() && _js.available())
            _js.eval_in_iframe(element, code, std::string(fr->url.str()));
        return true;
    }
    if (!code.empty() && _js.available()) {
        _js.eval(code, nullptr);
        if (_doc) {
            if (_doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint) {
                _dirty_present = true;
            }
        }
    }
    return true;
}

const Url& Page::client_url(uint32_t document_id) const {
    static const Url kUnknown;
    if (document_id == 0) return _current_url;
    auto it = _frame_urls.find(document_id);
    return it == _frame_urls.end() ? kUnknown : it->second;
}

ReferrerPolicy Page::client_referrer_policy(uint32_t document_id) const {
    if (document_id == 0) return _referrer_policy;
    const auto it = _frame_referrer_policies.find(document_id);
    return it == _frame_referrer_policies.end() ? ReferrerPolicy::StrictOriginWhenCrossOrigin : it->second;
}

uint32_t Page::node_document_id(const Node& n) const {
    return n.owner_doc ? _js.responsible_document_id(*n.owner_doc) : 0;
}

void Page::set_pending_nav_client(uint32_t document_id) {
    _pending_nav.in_frame = document_id != 0;
    _pending_nav.client = client_url(document_id);
    _pending_nav.referrer_policy = client_referrer_policy(document_id);
}

// nullptr for the page itself and for documents without a frame
Node* Page::containing_frame(const Document* doc) const {
    if (!doc || !_doc || doc == _doc.get()) return nullptr;
    for (const auto& kv : _iframes)
        if (Node* n = _doc->find_by_node_id(kv.first); n && n->iframe_doc.get() == doc) return n;
    return _js.frame_element(*doc);
}

// Also true in a frame, if that is in the page
bool Page::in_page(const Node& n) const {
    const Node* cur = &n;
    while (cur && cur->connected && cur->owner_doc != _doc.get()) cur = containing_frame(static_cast<const Document*>(cur->owner_doc));
    return cur && cur->connected;
}

bool Page::frame_allows(const Node* frame, std::string_view token) const {
    for (; frame; frame = containing_frame(static_cast<const Document*>(frame->owner_doc))) {
        if (!loaded_sandbox(*frame).allows(token)) return false;
    }
    return true;
}

bool Page::may_navigate_top(const Node* frame) const {
    return frame_allows(frame, "allow-top-navigation") ||
           (_user_activation && frame_allows(frame, "allow-top-navigation-by-user-activation"));
}

bool Page::script_may_navigate_page() const {
    const uint32_t id = _js.active_document_id();
    const Node* frame = frame_of_document(id);
    return !id || (frame && may_navigate_top(frame));
}

// HTML "allowed by sandboxing to navigate"
bool Page::script_may_navigate_frame(uint32_t document_id, const Node& frame) const {
    const Node* own = frame_of_document(document_id);
    if (!own) return document_id == 0;
    for (const Node* n = &frame; n; n = containing_frame(static_cast<const Document*>(n->owner_doc)))
        if (n == own) return true;
    for (const Node* n = own; n; n = containing_frame(static_cast<const Document*>(n->owner_doc)))
        if (n == &frame) return true;
    return !loaded_sandbox(*own).active;
}

Url Page::document_base(const Node& n, bool own) const {
    const Document* doc = n.owner_doc ? n.owner_doc : _doc.get();
    Url around = _current_url;
    if (doc && doc != _doc.get()) {
        const Node* frame = containing_frame(doc);
        if (!frame) frame = _js.frame_element(*doc); // a blank document that is not shown yet
        const auto it = frame ? _iframes.find(frame->id) : _iframes.end();
        around = it != _iframes.end() && it->second.doc_keepalive.get() == doc ? it->second.around_base : frame ? base_around(*frame) : client_url(node_document_id(n));
    }
    const Node* base = own && doc ? doc->base_element() : nullptr;
    Url u = base ? Url::resolve(around, base->attr("href")) : Url{};
    if (!u.valid) return around;
    u.query_encoding = around.query_encoding;
    return u;
}

Page::Navigable Page::choose_navigable(const Node& from, std::string_view target, Node*& frame) const {
    const Document* doc = static_cast<const Document*>(from.owner_doc);
    const bool in_page = !doc || doc == _doc.get();
    Node* own = containing_frame(doc);
    if (!in_page && !own) return Navigable::Blocked;
    const auto keyword = [&](std::string_view k) { return ascii_ieq(target, k); };
    if (in_page && (target.empty() || target[0] == '_')) return Navigable::Page;
    if (target.empty() || keyword("_self")) {
        frame = own;
        return Navigable::Frame;
    }
    Node* parent = in_page ? nullptr : containing_frame(static_cast<const Document*>(own->owner_doc));
    if (keyword("_top") || (keyword("_parent") && !parent)) return may_navigate_top(own) ? Navigable::Page : Navigable::Blocked;
    if (keyword("_parent")) {
        frame = parent;
        return loaded_sandbox(*own).active ? Navigable::Blocked : Navigable::Frame;
    }
    if (!keyword("_blank")) {
        const std::string origin = document_origin(client_url(node_document_id(from)));
        Node* n = nullptr; // it may not have loaded anything yet
        const auto find_in = [&](const Document* d) {
            if (d && d->root && d->_has_iframes && !n) walk_nodes(d->root.get(), true, [&](Node* e) {
                if (!n && (e->tag == "iframe" || e->tag == "frame") && e->attr("name") == target) n = e;
                return !n;
            }, false);
        };
        find_in(doc);
        find_in(_doc.get());
        for (const auto& kv : _iframes) find_in(kv.second.doc_keepalive.get());
        if (n) {
            const auto same = [&](const Url& u) { return origin != "null" && origin == document_origin(u); };
            const bool reachable = in_page || n == own ||
                                   (!loaded_sandbox(*own).active && frame_allows(own, "allow-same-origin") &&
                                    (same(_current_url) || (n->iframe_doc && n->iframe_doc->root && same(client_url(n->iframe_doc->root->id)))));
            if (reachable) {
                frame = n;
                return Navigable::Frame;
            }
        }
        // No such frame: a new window by the standard, which takes a gesture of the user
        if (in_page) return _user_activation ? Navigable::Page : Navigable::Blocked;
    }
    return frame_allows(own, "allow-popups") ? Navigable::NewTab : Navigable::Blocked;
}

bool Page::agreed(const PendingNavigation& nav) {
    JsEngine::NavigationAsk ask;
    const std::string url = nav.url.str();
    ask.url = url;
    ask.replace = !nav.push_history || (nav.kind == PendingNavigation::Kind::Get && url == _current_url.str());
    ask.source = nav.source;
    ask.user = nav.by_user;
    if (nav.kind == PendingNavigation::Kind::PostForm) ask.form = &nav.entries;
    return _js.ask_navigation(ask);
}

void Page::start_navigation(PendingNavigation nav, const Node& from, std::string_view target) {
    const uint32_t client = node_document_id(from);
    Node* frame = nullptr;
    Navigable to = nav.new_tab ? (frame_allows(containing_frame(static_cast<const Document*>(from.owner_doc)), "allow-popups") ? Navigable::NewTab : Navigable::Blocked)
                               : choose_navigable(from, target, frame);
    // A new tab can only be opened with GET
    if (to == Navigable::NewTab && nav.kind == PendingNavigation::Kind::PostForm)
        to = may_navigate_top(containing_frame(static_cast<const Document*>(from.owner_doc))) ? Navigable::Page : Navigable::Blocked;
    if (to == Navigable::Blocked) return log_console("[security] Blocked navigation of a frame to " + nav.url.str());
    nav.referrer_policy = element_referrer_policy(from, client_referrer_policy(client));
    if (to == Navigable::Frame) return navigate_frame(*frame, nav, client);
    if (nav.url.scheme == "blob") return log_console("blob: addresses can be shown in frames only: " + nav.url.str());
    if (to == Navigable::Page && nav.kind == PendingNavigation::Kind::Get && nav.fragment && same_document(nav.url)) return go_to_fragment(nav.url, false, nav.source, nav.by_user);
    nav.new_tab = to == Navigable::NewTab;
    if (nav.new_tab) _js.consume_user_activation();
    const std::string own = document_origin(_current_url);
    const bool tells = !nav.new_tab && own != "null" && own == document_origin(client_url(client));
    if (nav.ask) nav.ask = tells; // a form, later
    else if (tells && nav.source && (!agreed(nav) || !_doc)) return;
    const auto policy = nav.referrer_policy;
    _pending_nav = std::move(nav);
    set_pending_nav_client(client);
    _pending_nav.referrer_policy = policy;
}

void Page::show_in_frame(Node& frame, const std::string& fragment) {
    if (!frame.iframe_doc) return;
    if (auto it = _iframes.find(frame.id); it != _iframes.end()) {
        it->second.url.set_fragment(fragment);
        it->second.scroll_to_fragment = true;
    }
    frame.iframe_doc->url_hash = fragment;
    frame.iframe_doc->mark_dirty();
}

void Page::navigate_frame(Node& frame, const PendingNavigation& nav, uint32_t client_document) {
    const Url& client = client_url(client_document);
    if (!in_page(frame)) return;
    if (auto it = _iframes.find(frame.id); it != _iframes.end() && frame.iframe_doc && nav.kind == PendingNavigation::Kind::Get && nav.fragment) {
        // In a document without an address of its own, "#place" resolves with the one around it
        const bool inside = client_document == node_document_id(*frame.iframe_doc->root) && it->second.url.scheme == "about" && !frame.iframe_doc->base_element();
        Url here = nav.url;
        here.fragment = it->second.url.fragment, here.has_fragment = it->second.url.has_fragment;
        Url around = it->second.around_base;
        around.fragment = here.fragment, around.has_fragment = here.has_fragment;
        if (here.str() == it->second.url.str() || (inside && here.str() == around.str())) {
            const std::string old = it->second.url.str();
            show_in_frame(frame, nav.url.fragment);
            if (const std::string now = it->second.url.str(); now != old) _js.dispatch_iframe_window_event(&frame, "hashchange", old, now);
            return;
        }
    }
    if (!may_frame(frame, client, nav.url)) return;
    FrameNavigation fn;
    fn.req = page_request(nav.url, RequestDestination::Iframe, RequestMode::Navigate, client, nav.referrer_policy.value_or(client_referrer_policy(client_document)), client_document);
    fn.req.policy.csp = redirect_csp(csp_of(frame), RequestDestination::Iframe);
    if (nav.kind == PendingNavigation::Kind::PostForm) {
        fn.req.method = "POST";
        fn.req.body = nav.body;
        fn.req.headers.emplace_back("Content-Type", nav.content_type);
    }
    fn.client_document = client_document;
    if (nav.url.scheme == "blob") fn.file = _js.read_blob(client_document, nav.url.str(false));
    fn.nav_gen = ++frame.iframe_nav_gen;
    _frame_navs[frame.id] = std::move(fn);
    _doc->resources_dirty = true;
    _pending_interactive_iframes = true;
}

// Resource Timing 4.3: the name of the element that asks, as far as the kind of the resource tells it
static const char* initiator_of(RequestDestination dest) {
    switch (dest) {
    case RequestDestination::Script: return "script";
    case RequestDestination::Style: return "link";
    case RequestDestination::Image: return "img";
    case RequestDestination::Font: return "css";
    case RequestDestination::Iframe: return "iframe";
    case RequestDestination::Audio: return "audio";
    case RequestDestination::Video: return "video";
    default: return "other";
    }
}

HttpRequest Page::page_request(const Url& url, RequestDestination dest, RequestMode mode, const Url& client,
                                  ReferrerPolicy referrer_policy, uint32_t document) {
    HttpRequest req;
    req.url = url;
    req.report = {_resources, document, initiator_of(dest)};
    RequestPolicy& pol = req.policy;
    pol.origin = document_origin(client);
    // Cookies of a frame are first-party only while the frame belongs to the site in the address bar
    pol.site_for_cookies = pol.origin == document_origin(_current_url) || urls_same_site(_current_url, client)
                               ? document_origin(_current_url) : "null";
    if (&client != &_current_url) pol.embedder = document_origin(_current_url);
    pol.referrer = client.str();
    pol.referrer_policy = referrer_policy;
    pol.mode = mode;
    pol.credentials = mode == RequestMode::Cors ? CredentialsMode::SameOrigin : CredentialsMode::Include;
    pol.destination = dest;
    // Which frames a page holds is the page's matter, everything else that of the document that asks: csp_admits()
    if (&client == &_current_url || dest == RequestDestination::Iframe) pol.csp = redirect_csp(csp_of(0u), dest);
    return req;
}

Page::DocumentPolicies& Page::policies_of(uint32_t document_id) {
    Document* doc = _doc.get();
    DocumentPolicies* csp = &_csp;
    if (document_id) {
        const Node* root = _doc ? _doc->find_by_node_id(document_id) : nullptr;
        doc = root && root->owner_doc && root->owner_doc->root.get() == root ? static_cast<Document*>(root->owner_doc) : nullptr;
        auto it = _frame_csps.find(document_id);
        if (it == _frame_csps.end()) {
            if (!doc) return policies_of(0u);
            // A blank document that a script made starts with the policies of its maker
            const uint32_t maker = _js.responsible_document_id(*doc);
            DocumentCsp inherited = csp_of(maker == document_id ? 0u : maker);
            it = _frame_csps.emplace(document_id, DocumentPolicies{std::move(inherited), {}}).first;
        }
        csp = &it->second;
    }
    if (doc) for (const std::string& policy : std::exchange(doc->inserted_policies, {})) {
        csp->before.push_back(csp->all);
        csp->all.append(policy);
    }
    return *csp;
}

const DocumentCsp& Page::csp_of(const Node& element) {
    const DocumentPolicies& csp = policies_of(element.owner_doc ? policy_document(*element.owner_doc) : 0u);
    return element.meta_policies < csp.before.size() ? csp.before[element.meta_policies] : csp.all;
}

DocumentCsp Page::csp_of(const JsHttpRequest& req) {
    if (!req.worker || !req.worker->own_policy) {
        const DocumentPolicies& of = policies_of(req.document);
        return req.meta_policies < of.before.size() ? of.before[req.meta_policies] : of.all;
    }
    DocumentCsp csp;
    csp.self = client_url(req.client_document).origin();
    csp.append(req.worker->csp);
    return csp;
}

bool Page::csp_admits(const DocumentCsp& csp, HttpRequest& req, std::string_view nonce, bool parser_inserted) {
    csp.upgrade(req.url);
    const char* directive = csp_directive(req.policy.destination);
    if (const std::string url = req.url.str(); !csp.allows(directive, url, nonce, parser_inserted)) {
        log_console(std::string("[security] Blocked by CSP ") + directive + ": " + url.substr(0, 200));
        return false;
    }
    req.policy.csp = redirect_csp(csp, req.policy.destination, nonce, parser_inserted);
    return true;
}

bool Page::csp_admits(HttpRequest& req, const Node& element) {
    return csp_admits(csp_of(element), req, _js.element_nonce(element),
                      element.tag != "script" || element.parser_inserted);
}

RequestPolicy Page::navigation_policy(const Url& client, ReferrerPolicy referrer_policy) {
    RequestPolicy pol;
    if (client.valid && client.scheme == "about") return pol; // the browser's own pages
    pol.origin = pol.site_for_cookies = document_origin(client);
    pol.referrer = client.str();
    pol.referrer_policy = referrer_policy;
    return pol;
}

Page::FetchedMap Page::fetch_resources(const std::vector<HttpRequest>& reqs, int max_concurrent) {
    FetchedMap out;
    auto results = _http.fetch_batch_shared(reqs, max_concurrent);
    for (size_t i = 0; i < reqs.size(); ++i) out.emplace(reqs[i].url.str(), std::move(results[i]));
    return out;
}

// What a Worker asks for: it has the origin of its document, unless it was made from a data: address
static void apply_worker_client(const JsWorkerClient& worker, RequestPolicy& pol) {
    pol.referrer = worker.url;
    if (worker.own_policy) pol.referrer_policy = parse_referrer_policy(worker.referrer_policy);
    if (!worker.opaque_origin) return;
    if (pol.embedder.empty()) pol.embedder = pol.origin;
    pol.origin = pol.site_for_cookies = "null";
}

bool Page::prepare_page_fetch(const JsHttpRequest& req, const Url& u, HttpRequest& out) {
    const Url& client = client_url(req.client_document);
    RequestMode mode = RequestMode::Cors;
    if (req.mode == "no-cors") mode = RequestMode::NoCors;
    else if (req.mode == "same-origin") mode = RequestMode::SameOrigin;
    else if (req.mode != "cors") return false;
    out = page_request(u, RequestDestination::Empty, mode, client, client_referrer_policy(req.client_document), req.document);
    if (req.worker) out.report = {};
    else out.report.initiator = req.initiator;
    if (req.credentials == "include") out.policy.credentials = CredentialsMode::Include;
    else if (req.credentials == "same-origin") out.policy.credentials = CredentialsMode::SameOrigin;
    else if (req.credentials == "omit") out.policy.credentials = CredentialsMode::Omit;
    else return false;
    if (req.redirect == "error") out.policy.redirect = RedirectMode::Error;
    else if (req.redirect == "manual") out.policy.redirect = RedirectMode::Manual;
    else if (req.redirect != "follow") return false;

    out.method = req.method;
    out.headers.reserve(req.headers.size());
    for (const auto& kv : req.headers) {
        if (!trim_view(kv.first).empty()) out.headers.push_back(kv);
    }
    out.body = req.body;
    out.xhr = true;
    return true;
}

bool Page::convert_page_response(HttpResponse&& res, JsHttpResponse& out) {
    if (!res.error.empty()) return false; // network error, also for an incomplete body
    static constexpr const char* kTypes[] = {"basic", "cors", "opaque", "opaqueredirect"};
    out.type = kTypes[static_cast<size_t>(res.type)];
    out.redirected = res.redirected;
    out.status = res.status;
    out.status_text = (res.status >= 200 && res.status < 300) ? "OK" : "";
    out.final_url = res.final_url.valid ? res.final_url.str() : std::string();
    out.body = res.body_text();
    out.headers.assign(res.headers.begin(), res.headers.end());
    return true;
}

bool Page::open_typed(std::string_view text) {
    if (!_handlers.page_for(text).empty()) return navigate(text); // mailto: and the like, if a page opens them
    const TypedAddress to = typed_address(text);
    return navigate(to.url, true, {}, true, to.search);
}

bool Page::navigate(std::string_view url_str, bool push_history, const RequestPolicy& policy, bool ask, std::string_view search) {
    std::string trimmed = trim(url_str);
    if (trimmed.empty()) return false;
    if (is_javascript_url(trimmed)) {
        return execute_javascript_url(trimmed);
    }
    if (std::string page = _handlers.page_for(trimmed); !page.empty()) trimmed = std::move(page);
    if (trimmed.find("://") == std::string::npos &&
        !ascii_istarts_with(trimmed, "about:") &&
        !ascii_istarts_with(trimmed, "data:") &&
        trimmed[0] != '/') {
        trimmed = "https://" + trimmed;
    }

    Url u = Url::parse(trimmed);
    if (!u.valid) {
        _status_text = "Invalid URL: " + trimmed;
        return false;
    }
    if (ask && !may_leave()) {
        if (in_front()) _address.set(_current_url.for_display());
        _dirty_chrome = true;
        return false;
    }

    // HTML 7.4.2.2: to the address that is shown already, without another entry
    if (push_history && _doc && in_history(_history_idx) && u.str() == _current_url.str() && !_push_same) push_history = false;
    Navigation nav;
    nav.request.url = std::move(u);
    nav.request.policy = policy;
    nav.push = push_history;
    nav.search = search;
    nav.by_browser = ask;
    return request_document(std::move(nav));
}

// The document that is there stays until the answer has come. Nobody waits for that of a page behind
bool Page::request_document(Navigation nav) {
    stop_document_request();
    if (_hidden || _shared._navigate_async) {
        HttpRequest request = nav.request;
        _document_request = std::make_unique<Navigation>(std::move(nav));
        _document_request->id = _shared._documents.start(std::move(request), _id);
        return true;
    }
    report_progress(0.08f, false);
    if (is_cancelled()) return false;
    HttpResponse res = _http.send(nav.request, 8);
    if (is_cancelled()) return false;
    if (search_instead(nav, res)) {
        res = _http.send(nav.request, 8);
        if (is_cancelled()) return false;
    }
    report_progress(0.24f, false);
    return show_response(nav, std::move(res));
}

void Page::stop_document_request() {
    if (_document_request) _shared._documents.cancel(_document_request->id);
    _document_request = nullptr;
}

// The answer to request_document() of a page behind; true if it has come
bool Page::take_document() {
    if (!_document_request) return false;
    std::vector<FetchCompletion> done;
    _shared._documents.poll(done, 0, _id);
    for (FetchCompletion& c : done) {
        if (c.id != _document_request->id) continue;
        Navigation nav = std::move(*_document_request);
        _document_request = nullptr;
        if (search_instead(nav, c.response)) request_document(std::move(nav));
        else show_response(nav, std::move(c.response));
        return true;
    }
    return false;
}

// What was typed and is no server goes to the search engine
bool Page::search_instead(Navigation& nav, const HttpResponse& res) const {
    if (nav.search.empty() || res.error.empty() || !res.body.empty() || res.tls_failed) return false;
    nav.typed = std::exchange(nav.request.url, Url::parse(nav.search));
    nav.error = res.error;
    nav.search.clear();
    return true;
}

// HTML "populating a session history entry": a new document, a download or nothing
bool Page::show_response(const Navigation& nav, HttpResponse res) {
    if (res.status == 204 || res.status == 205) return false;
    const bool failed = !res.error.empty() && res.body.empty();
    const Url url = failed ? nav.typed.valid ? nav.typed : nav.request.url : res.final_url.valid ? res.final_url : nav.request.url;
    const auto header = [&](const char* name) { const auto it = res.headers.find(name); return it != res.headers.end() ? std::string(it->second) : std::string(); };
    if (const std::string disposition = header("content-disposition"); !failed && ascii_lower(disposition).find("attachment") != std::string::npos) {
        if (!res.error.empty()) {
            _status_text = "Download failed: " + res.error;
            return false;
        }
        std::string name = disposition_file_name(disposition);
        if (name.empty()) name = path_file_name(url.path);
        return save_downloaded_bytes(url.str(), name, res.body);
    }

    const bool again = nav.kind != std::string_view("navigate");
    const bool hides = nav.request.policy.referrer_policy == ReferrerPolicy::NoReferrer || nav.request.policy.referrer_policy == ReferrerPolicy::Origin;
    if (_doc && in_history(_history_idx)) _history[static_cast<size_t>(_history_idx)].scroll_y = _scroll_y;
    if (again || !failed) leave_entry(nav.kind == std::string_view("reload") ? "reload" : again ? "traverse" : nav.push ? "push" : "replace");
    if (!nav.entry.empty()) {
        const auto to = std::find_if(_history.begin(), _history.end(), [&](const SessionEntry& e) { return e.id == nav.entry; });
        if (to == _history.end()) return false;
        _history_idx = static_cast<int>(to - _history.begin());
    }
    if (!failed && nav.push) {
        if (_history_idx + 1 < static_cast<int>(_history.size())) _history.erase(_history.begin() + _history_idx + 1, _history.end());
        _history.push_back(url);
        _history.back().hide_url = hides;
        _history_idx = static_cast<int>(_history.size()) - 1;
    } else if (!failed && in_history(_history_idx)) {
        SessionEntry& entry = _history[static_cast<size_t>(_history_idx)];
        const bool same_origin = entry.url.origin() == url.origin();
        SessionEntry fresh = url;
        fresh.hide_url = again && same_origin ? entry.hide_url : hides;
        if (same_origin) fresh.key = entry.key;
        if (again && same_origin) { // HTML 7.4.6: an entry that is loaded again keeps what the page stored in it, but for another site
            fresh.id = entry.id;
            fresh.navigation_state = std::move(entry.navigation_state);
            fresh.state = std::move(entry.state);
            fresh.manual_scroll = entry.manual_scroll;
            fresh.scroll_y = entry.scroll_y;
            fresh.document = entry.document;
        }
        entry = std::move(fresh);
    }
    _nav_kind = nav.kind;
    _js.set_discarded(nav.discarded);
    bool ok = false;
    if (failed) {
        load_html("<!doctype html><html><head><title>Load Error</title><style>"
                  "body{font-family:sans-serif;padding:40px;background:#0f172a;color:#f8fafc;}"
                  ".err{max-width:600px;margin:0 auto;padding:24px;background:#1e293b;border:1px solid #ef4444;border-radius:10px;}"
                  "h1{color:#f87171;margin-top:0;}"
                  "</style></head><body><div class=\"err\"><h1>Unable to " + std::string(nav.request.method == "POST" ? "submit form" : "load page") + "</h1><p>" +
                  html_escape(nav.error.empty() ? res.error : nav.error) + "</p><p>URL: " + html_escape(url.str()) + "</p></div></body></html>", Url::parse("about:error"));
    } else {
        Encoding encoding = Encoding::None;
        const std::string html = page_markup(res, url, encoding);
        const std::string csp = is_bitmap_type(document_type(res)) ? std::string() : header("content-security-policy"); // the document around a picture is ours
        const std::string policy = header("referrer-policy");
        const RequestPolicy& from = nav.request.policy;
        ok = load_html(html, url, csp, policy.empty() ? ReferrerPolicy::StrictOriginWhenCrossOrigin : parse_referrer_policy(policy), encoding,
                       url.scheme == "data" ? local_document_referrer(from.referrer, from.referrer_policy) : res.referrer, last_modified_of(res));
    }
    _nav_kind = "navigate";
    if (ok && nav.zoom > 0.0f) set_zoom(nav.zoom);
    return ok;
}

bool Page::load_html(std::string_view html, const Url& base_url, std::string_view csp_header,
                        ReferrerPolicy referrer_policy, Encoding encoding, std::string_view referrer, int64_t last_modified) {
    leave_document(nullptr);
    _pending_nav = {};
    _page_dialogs = {};
    _loaded = _typed = false;
    _fullscreen_asks.clear();
    _fills_window = false;
    _referrer = referrer;
    _last_modified = last_modified;
    _current_url = base_url;
    _current_url.query_encoding = encoding;
    _base_url = _current_url;
    _csp = {{nullptr, _current_url.origin()}, {}};
    _referrer_policy = referrer_policy;
    if (!csp_header.empty()) _csp.all.append(csp_header);
    if (in_front()) _address.set(base_url.for_display());
    _scroll_x = _target_scroll_x = 0.0f;
    _scroll_y = _target_scroll_y = 0.0f;
    _told_scroll_x = _told_scroll_y = 0.0f;
    // The compositor may have seen the new navigation while still showing the old page.
    _scroll_requests = ++_shared._scroll_requests;
    _smooth_scrolls.clear();
    _scrolling.clear();
    _vel_x = _vel_y = 0.0f;
    _overscroll_x = _overscroll_y = 0.0f;
    _scroll_dir = 1;
    _touches.clear();
    _pan_target = nullptr;
    _pan_in_container = false;
    _touch_dragging = false;
    _pinch_active = false;
    _zoom_animating = false;
    _focus_initial_value.clear();
    _pointer_buttons = 0;
    _click_detail = 0;
    _last_tap_ms = 0;
    _anim_time_sec = _timeline_ms = 0.0;
    _has_active_animations = false;
    _ctx_open = false;
    _ctx_hover = -1;
    _ctx_items.clear();
    if (html.size() <= 512u * 1024u) _active_html_source.assign(html.data(), html.size());
    else _active_html_source.clear();
    _media_players.clear();
    _attached_streams.clear();
    _media_session.close_all();
    close_document();
    _viewport_meta = ViewportMeta{};
    _author_sheets.clear();
    _loaded_sheet_keys.clear();
    _sheets_synced = false;
    _fonts_synced = false;
    _layout_notified = false;
    _page_dl_snap.reset();
    _scrollable_regions_snap.reset();
    _wheel_blocking.reset();
    _touch_blocking.reset();
    _images.clear();
    _has_deferred_lazy_images = false;
    _last_lazy_check_scroll_y = 0.0f;
    _has_animated_images = false;
    if (in_front()) _tiles.clear();
    _seen_module_urls.clear();
    _fonts.cancel_font_loads(_id);
    _fired_sheets.clear();
    _sheet_events_seen = 0;
    _failed_sheet_urls.clear();
    _prefetched_modulepreload_urls.clear();
    _attempted_image_keys.clear();
    _failed_image_urls.clear();
    _pending_async_images.clear();
    _image_loads.clear();
    _pending_async_fonts.clear();
    _requested_fonts.clear();
    _pending_scripts.clear();
    _pending_async_media.clear();
    _http.cancel_pending_async();
    _initial_load_done = false;
    _pending_interactive_iframes = false;
    _parsing = false;
    _load_event_pending = false;
    _frames_left = false;
    _load_start_ms = mono_ms();
    _iframe_load_ms = 0;
    _total_ext_scripts = 0;
    _dirty_chrome = true;
    _dirty_present = true;

    _meta_refresh = {};
    if (!_js.available()) open_document(parse_html(html, true), encoding);
    else if (_on_progress && in_front()) show_preview(html, encoding);
    bool more = false;
    if (!_doc) {
        open_document(std::make_unique<Document>(), encoding);
        _parser = std::make_shared<DocumentParser>(*_doc, std::string(html), true);
        more = _parser->next();
        note_markup(*_doc, *_parser);
    }
    const bool previewed = _on_progress && in_front() && _js.available();
    if (!previewed && (_current_url.scheme == "http" || _current_url.scheme == "https")) {
        preload_html_subresources(html);
    }
    const float prev_layout_w = _layout_w;
    const float prev_layout_h = _layout_h;
    update_viewport_metrics();
    if (std::fabs(_layout_w - prev_layout_w) > 0.5f || std::fabs(_layout_h - prev_layout_h) > 0.5f) {
        sheet_cache_clear();
    }

    if (!_parser) collect_resources(_doc->root.get());
    if (is_cancelled()) return false;

    _js.set_module_fetcher([this](std::string_view url_str, JsModuleText& out) -> bool {
        if (ascii_istarts_with(url_str, "blob:"))
            return csp_of(_js.running_document_id()).allows("script-src-elem", url_str, {}, false) && _js.resolve_blob_url(url_str, out.code);
        if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) return false;
        Url u = Url::parse(url_str);
        const DocumentCsp& csp = csp_of(_js.running_document_id());
        csp.upgrade(u);
        const Url& client = client_url(_js.active_document_id());
        if (!is_url_allowed_from(client, u) || !is_pna_allowed(_current_url, u) || is_tracker_host(u.host)) return false;
        HttpRequest mreq = page_request(u, RequestDestination::Script, RequestMode::Cors, client,
                                        client_referrer_policy(_js.active_document_id()), _js.active_document_id());
        // Module imports are initiated by an already-authorized module script (non-parser-inserted for 'strict-dynamic').
        if (!csp_admits(csp, mreq, {}, false)) return false;
        auto res = _http.fetch_shared(mreq);
        if (!res || !res->ok()) return false;
        out.code = decode_text(bytes_of(*res), Encoding::Utf8);
        if (res->final_url.valid) out.url = res->final_url.str();
        out.type = res->content_type;
        return true;
    });
    _js.set_module_batch_prefetcher([this](const std::vector<std::string>& urls) {
        if (urls.empty()) return;
        if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) return;
        const Url& client = client_url(_js.active_document_id());
        const DocumentCsp& csp = csp_of(_js.running_document_id());
        std::vector<HttpRequest> to_fetch;
        to_fetch.reserve(urls.size());
        for (const auto& ustr : urls) {
            Url u = Url::parse(ustr);
            csp.upgrade(u);
            if (!is_url_allowed_from(client, u) || !is_pna_allowed(_current_url, u) || is_tracker_host(u.host)) continue;
            if (!csp.allows("script-src-elem", u.str(), {}, false)) continue;
            if (u.scheme == "http" || u.scheme == "https" || u.scheme == "file" || u.scheme == "data") {
                to_fetch.push_back(page_request(u, RequestDestination::Script, RequestMode::Cors, client,
                                                client_referrer_policy(_js.active_document_id()), 0u));
                to_fetch.back().report = {}; // that is for the import itself
                to_fetch.back().policy.csp = redirect_csp(csp, RequestDestination::Script, {}, false);
            }
        }
        if (!to_fetch.empty()) {
            _http.fetch_batch_shared(to_fetch, 8);
        }
    });
    _js.set_virtual_time(_headless);
    // Everything about a request that needs the page: false = refused
    auto admit_page_fetch = [this](const JsHttpRequest& req, HttpRequest& out) -> bool {
        if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadTotalBudgetMs) return false;
        const Url& client = client_url(req.client_document);
        const bool blob = !req.destination.empty() && ascii_istarts_with(req.url, "blob:");
        Url u = req.worker ? Url::parse(req.url) : Url::resolve(this->base_url(), trim_view(req.url));
        if (blob) { // no address of the network, Url does not know it
            u = Url{};
            u.scheme = "blob";
            u.path = req.url.substr(5);
            u.valid = true;
        }
        const DocumentCsp csp = csp_of(req);
        csp.upgrade(u);
        const char* refused = !is_url_allowed_from(client, u) ? "this page may not open it" : is_tracker_host(u.host) ? "tracker"
                              : !is_pna_allowed(_current_url, u) || !is_pna_allowed(client, u) ? "address in a private network" : nullptr;
        if (refused) {
            log_console("[security] Blocked request of " + (u.valid ? u.str() : req.url) + ": " + refused);
            return false;
        }
        const bool worker = req.destination == "worker", module = req.destination == "module", script = module || req.destination == "script" || req.destination == "importscripts";
        const RedirectCsp policy = redirect_csp(csp, worker ? RequestDestination::Worker : script ? RequestDestination::Script : RequestDestination::Empty, req.nonce, false);
        const std::string address = blob ? req.url : u.str();
        if (!csp.allows(policy.directive, address, req.nonce, false)) {
            log_console(std::string("[security] Blocked ") + (worker ? "Worker by CSP worker-src: " : script ? "script by CSP script-src: " : "fetch/XHR by CSP connect-src: ") + address);
            return false;
        }
        if (script || worker) {
            out = page_request(u, worker ? RequestDestination::Worker : RequestDestination::Script, worker ? RequestMode::SameOrigin : module ? RequestMode::Cors : RequestMode::NoCors,
                               client, client_referrer_policy(req.client_document), req.document);
            if (req.worker) out.report = {}; // the timeline of a Worker does not show requests
            if (worker) out.policy.credentials = CredentialsMode::SameOrigin;
            if (req.worker) apply_worker_client(*req.worker, out.policy);
            out.policy.csp = policy;
            return true;
        }
        // When JS (e.g. Vite's modulepreload polyfill) sequentially fetches dynamically inserted
        // <link rel="modulepreload"> dependencies, fan out sibling unprefetched modulepreload
        // URLs onto HttpClient's background worker pool so they download in parallel and coalesce
        // via singleflight deduplication instead of serializing 1-by-1 over high-RTT HTTP/1.1.
        if (!req.worker && (req.method.empty() || ascii_ieq(req.method, "GET")) && _doc && _doc->root &&
            (u.scheme == "http" || u.scheme == "https")) {
            const std::string req_ustr = u.str();
            if (_prefetched_modulepreload_urls.find(req_ustr) == _prefetched_modulepreload_urls.end()) {
                bool is_mp_target = false;
                std::vector<std::string> mp_siblings;
                auto links = _doc->get_elements_by_tag("link");
                for (Node* lnk : links) {
                    if (!lnk || !lnk->has_attr("href")) continue;
                    std::string rel = ascii_lower(lnk->attr("rel"));
                    bool is_mp = false;
                    for (auto tok : split_ws(rel)) {
                        if (tok == "modulepreload") { is_mp = true; break; }
                    }
                    if (!is_mp) continue;
                    Url lu = Url::resolve(this->base_url(), trim_view(lnk->attr("href")));
                    if (!lu.valid || (lu.scheme != "http" && lu.scheme != "https")) continue;
                    if (!is_url_allowed_from(_current_url, lu) || !is_pna_allowed(_current_url, lu) || is_tracker_host(lu.host)) continue;
                    if (!csp_of(0u).allows("connect-src", lu.str())) continue;
                    std::string lstr = lu.str();
                    if (lstr == req_ustr) is_mp_target = true;
                    if (_prefetched_modulepreload_urls.find(lstr) == _prefetched_modulepreload_urls.end()) {
                        mp_siblings.push_back(std::move(lstr));
                    }
                }
                if (is_mp_target) {
                    for (const auto& s : mp_siblings) {
                        if (_prefetched_modulepreload_urls.insert(s).second && s != req_ustr) {
                            _http.prefetch(page_request(Url::parse(s), RequestDestination::Script, RequestMode::Cors));
                        }
                    }
                }
            }
        }
        if (!prepare_page_fetch(req, u, out)) return false;
        if (req.worker) apply_worker_client(*req.worker, out.policy);
        out.policy.csp = policy;
        return true;
    };
    // Scripts only learn that a request failed, the console has the cause
    auto trace_fetch = [this](const HttpRequest& req, const HttpResponse& res) {
        if (!res.error.empty()) log_console("[network] " + req.method + " " + req.url.str() + " failed: " + res.error);
        if (!std::getenv("BRWSR_TRACE")) return;
        auto ceit = res.headers.find("content-encoding");
        // Scrub request/response bodies and Authorization/Cookie values from trace logs.
        std::fprintf(stderr, "[FETCH] %s %s -> status=%d len=%zu ce=%s err=%s\n", req.method.c_str(), req.url.str().c_str(),
                     res.status, res.body.size(), ceit != res.headers.end() ? ceit->second.c_str() : "", res.error.c_str());
    };
    _js.set_http_fetcher([this, admit_page_fetch, trace_fetch](const JsHttpRequest& req, JsHttpResponse& out_res) -> bool {
        HttpRequest hreq;
        if (!admit_page_fetch(req, hreq)) return false;
        if (!req.destination.empty()) {
            if (hreq.url.scheme == "blob") return true; // the engine has the text itself
            auto res = _http.fetch_shared(hreq);
            trace_fetch(hreq, *res);
            if (!res->ok()) return false;
            const auto type = res->headers.find("content-type");
            const bool remote = hreq.url.scheme == "http" || hreq.url.scheme == "https";
            if (req.destination != "script" && req.destination != "module" && remote && !is_valid_script_mime(type == res->headers.end() ? "" : type->second)) {
                log_console("[security] Blocked script of a Worker, its type is no JavaScript: " + hreq.url.str());
                return false;
            }
            HttpResponse copy = *res;
            return convert_page_response(std::move(copy), out_res);
        }
        HttpResponse res = _http.fetch_for_page(hreq);
        trace_fetch(hreq, res);
        return convert_page_response(std::move(res), out_res);
    });
    JsHttpTransport transport;
    transport.start = [this, admit_page_fetch](uint64_t runtime, const JsHttpRequest& req) -> uint64_t {
        HttpRequest hreq;
        if (!admit_page_fetch(req, hreq)) return 0;
        if (req.destination.empty()) hreq.idle_limit_ms = kNoIdleLimit; // as in Chromium: servers may keep a script waiting
        hreq.policy.no_preflight = req.event_stream;
        return _js_fetches.start(std::move(hreq), runtime, req.in_parts);
    };
    transport.want = [this](uint64_t handle, FetchWant what) { _js_fetches.want(handle, what); };
    transport.cancel = [this](uint64_t handle, bool let_finish) { _js_fetches.cancel(handle, let_finish); };
    transport.poll = [this, trace_fetch](uint64_t runtime, std::vector<JsHttpCompletion>& out, int wait_ms) -> bool {
        std::vector<FetchCompletion> done;
        const int64_t end = mono_ms() + wait_ms;
        for (;;) { // in slices: a navigation or the end of the program does not wait
            const int left = static_cast<int>(std::max<int64_t>(0, end - mono_ms()));
            if (_js_fetches.poll(done, std::min(left, 50), runtime) > 0 || left == 0) break;
            if (is_cancelled() || !_js_fetches.has_pending(runtime)) return false;
        }
        for (auto& c : done) {
            if (c.part != FetchPart::Data) trace_fetch(*c.request, c.response);
            JsHttpCompletion res;
            res.handle = c.id;
            res.part = c.part;
            res.timing = std::move(c.response.timing);
            if (c.part == FetchPart::Data || c.part == FetchPart::End) {
                res.ok = c.response.error.empty();
                res.data = std::move(c.response.body);
            } else {
                res.ok = convert_page_response(std::move(c.response), res.response);
            }
            out.push_back(std::move(res));
        }
        return !is_cancelled();
    };
    _js.set_http_transport(std::move(transport));
    _js.set_document_url_handler([this](uint32_t id) {
        const Url& u = client_url(id);
        return u.valid ? u.str() : std::string(_frame_urls.count(id) ? "null" : "");
    });
    _js.set_document_base_handler([this](const Node& n, bool own) { return document_base(n, own); });
    _js.set_cookie_handlers(
        [this](const std::string& url_str) -> std::string {
            Url u = url_str.empty() ? _current_url : Url::parse(url_str);
            if (!u.valid) u = _current_url;
            return _http.all().cookie_header_for_js(u);
        },
        [this](const std::string& url_str, const std::string& cookie) {
            Url u = url_str.empty() ? _current_url : Url::parse(url_str);
            if (!u.valid) u = _current_url;
            _http.all().set_cookie_from_js(u, cookie);
        },
        [this](const std::string& url) { return _http.all().cookies_for_js(Url::parse(url)); });
    _js.set_inline_script_runner([this](Node* script) { return run_inline_script(script); });
    _js.set_markup_handlers({[this](Document& doc) { return open_markup(doc); },
                             [this](Document& doc, std::string_view text) { return write_markup(doc, text); },
                             [this](Document& doc) { close_markup(doc); }});
    _js.set_script_policy([this](const Node& script, std::string_view url, std::string_view text) { return script_allowed(script, url, text); });
    _js.set_selection_handler([this](Node* anchor, size_t from, Node* focus, size_t to) {
        _selection = {};
        if (anchor && focus) _selection.anchor = {anchor, from}, _selection.focus = {focus, to}, _selection.active = true;
        if (_doc) _doc->dirty_paint = true;
    });
    _js.set_focus_handler([this](Node* target, bool dialog) {
        if (!target) return focus_node(nullptr);
        Node* inside = target->shadow_root && target->shadow_root->shadow_delegates_focus && !can_focus(target) ? focus_delegate(*target->shadow_root, false) : nullptr;
        if (dialog && !target->has_attr("autofocus")) inside = focus_delegate(*target, true);
        if (inside || can_focus(target)) focus_node(inside ? inside : target);
    });
    _js.set_leave_handler([this](Node& frame) { leave_document(&frame); });
    _js.set_invalid_handler([this](Node* control, const std::string& message) {
        const NodeRef keep = control;
        if (can_focus(control)) focus_node(control);
        show_validation_message(keep, message);
    });
    _js.set_submit_handler([this](Node* form, Node* submitter) {
        // Defer form submission until the active JS call unwinds (HTML5 §7.4.2):
        // tearing down _js/_doc synchronously inside rivr would UAF the active JSRuntime.
        if (!is_leaving(form->owner_doc)) submit_form(form, submitter, false, true);
    });
    _js.set_url_handler([this](std::string_view url, bool replace, bool fragment, std::string state) {
        const Url to = Url::parse(url);
        const std::string own = document_origin(_current_url);
        const uint32_t id = _js.active_document_id();
        // A frame may send the page to another place in it, but only the page's own site may rename it
        const bool own_script = id == 0 || (own != "null" && document_origin(client_url(id)) == own);
        const bool in_place = same_document(to) && (fragment || own_script);
        const bool renamed = own_script && own != "null" && to.valid && to.scheme != "file" && document_origin(to) == own;
        if (!script_may_navigate_page() || (!in_place && !renamed)) {
            log_console("[security] Blocked change of the page's address to " + std::string(url));
            return false;
        }
        document_url_changed(url, replace, fragment, std::move(state));
        return true;
    });
    _js.set_frame_handlers([this](Node& frame, std::string_view url, bool, bool reload) {
        const uint32_t client = _js.active_document_id();
        if (is_leaving(frame.iframe_doc ? frame.iframe_doc.get() : frame.owner_doc)) return;
        if (!script_may_navigate_frame(client, frame)) return log_console("[security] Blocked navigation of a frame by another one");
        PendingNavigation nav;
        nav.kind = PendingNavigation::Kind::Get;
        nav.url = openable(Url::parse(url), url);
        nav.fragment = !reload && nav.url.has_fragment;
        if (nav.url.valid && !is_javascript_url(url)) navigate_frame(frame, nav, client);
    }, [this](Node& frame, std::string_view url) {
        frame_url_changed(frame, Url::parse(url));
    }, [this](const Node& document, std::string_view target, Node*& frame) {
        const Navigable to = choose_navigable(document, target, frame);
        // A link opens what is new in the page itself; for a script that is no window
        return to == Navigable::Frame || (to == Navigable::Page && (ascii_ieq(target, "_self") || ascii_ieq(target, "_parent") || ascii_ieq(target, "_top")));
    });
    _js.set_activation_handlers({[this](Node* hit, bool bubbles, bool composed) { return begin_activation(hit, bubbles, composed); },
                                 [this](ClickActivation& act, bool prevented) { end_activation(act, prevented, true); }});
    _js.set_eval_policy([this](const JsHttpRequest& client, bool wasm) {
        if (csp_of(client).allows("script-src", wasm ? "'wasm-unsafe-eval'" : "'unsafe-eval'")) return true;
        log_console(wasm ? "[security] Blocked WebAssembly by CSP" : "[security] Blocked code from a string by CSP");
        return false;
    });
    _js.set_frame_fragment_handler([this](Node& frame, const std::string& fragment) { show_in_frame(frame, fragment); });
    _js.set_dialog_handlers({[this](const JsEngine::DialogCall& call) { return script_dialog(call); }, [this](uint32_t document) { print(document); },
                             [this](std::string scheme, std::string url, bool add) { protocol_handler(std::move(scheme), std::move(url), add); }});
    _js.set_history_handlers({[this](int delta) {
        if (is_leaving(_doc.get())) return;
        if (!script_may_navigate_page()) return log_console("[security] Blocked navigation of the page by a frame");
        if (_pending_nav.kind != PendingNavigation::Kind::Traverse) {
            if (has_pending_navigation() && delta != 0) return;
            _pending_nav = {};
            _pending_nav.kind = PendingNavigation::Kind::Traverse;
        }
        _pending_nav.url = _current_url;
        if (delta == 0) _pending_nav.kind = PendingNavigation::Kind::Reload;
        else _pending_nav.steps.push_back({delta});
    }, [this]() { return std::max(1, static_cast<int>(_history.size())); },
       [this]() { return in_history(_history_idx) ? _history[static_cast<size_t>(_history_idx)].state : std::string(); },
       [this](const bool* set) {
        if (!in_history(_history_idx)) return false;
        bool& manual = _history[static_cast<size_t>(_history_idx)].manual_scroll;
        if (set) manual = *set;
        return manual;
    }});
    _js.set_navigation_handlers(navigation_handlers());
    _js.set_navigate_handler([this](std::string_view url, bool replace, bool reload_flag, bool push_same) {
        if (is_leaving(_doc.get())) return;
        if (!script_may_navigate_page()) return log_console("[security] Blocked navigation of the page by a frame");
        if (reload_flag) {
            _pending_nav = {};
            _pending_nav.kind = PendingNavigation::Kind::Reload;
            _pending_nav.url = _current_url;
            return;
        }
        Url target = openable(Url::resolve(this->base_url(), trim_view(url)), url);
        if (!target.valid || is_javascript_url(url) || target.scheme == "blob" || !is_url_allowed_from(_current_url, target)) return;
        _pending_nav = {};
        _pending_nav.kind = PendingNavigation::Kind::Get;
        _pending_nav.url = std::move(target);
        _pending_nav.push_history = !replace;
        _pending_nav.push_same = push_same;
        set_pending_nav_client(_js.active_document_id());
    });
    _js.set_fullscreen_handler([this](FullscreenAsk what, Node& n, uint32_t id, bool prefixed) { return ask_fullscreen(what, n, id, prefixed); });
    _js.set_busy_nodes_handler([this](std::vector<uint32_t>& ids) { busy_nodes(ids); });
    _js.set_task_handler([this] {
        pause_removed_media();
        step_in_document();
    });
    _js.set_cancel_check([this] { const auto& ends = in_front() ? _page_is_left : _shared._user_waits;
        return is_cancelled() || (ends && ends());
    });
    _js.set_media_op_handler([this](Node* n, std::string_view op, std::string_view arg) -> std::string {
        if (!n) return {};
        MediaElementPlayer* mp = ensure_media_player(n);
        if (!mp) return {};
        if (op == "load") {
            mp->failed_sources.clear(), mp->sources_told = 0;
            mp->play_waiting = false;
            if (mp->network_state == 3) mp->clear(); // tries the same address again
            if (arg.empty()) load_media_element(n);
            else start_media_element(n, false); // a new src; only load() itself does not care for preload=none
            return "1";
        }
        if (op == "play") {
            const NodeRef ref(n);
            load_media_element(n, {}, !_headless); // its events may drop the player
            if (!ref || !(mp = ensure_media_player(n))) return {};
            const bool ok = mp->play() && !mp->play_waiting;
            const bool failed = !ok && mp->network_state == 3 && n->has_attr("src"); // with a list it waits for the next <source>
            if (failed) mp->play_waiting = false;
            mp->sync_node_ui(n);
            if (_doc) _doc->dirty_paint = true;
            return ok ? "1" : failed ? "failed" : "waiting";
        }
        if (op == "pause") {
            mp->pause();
            mp->sync_node_ui(n);
            if (_doc) _doc->dirty_paint = true;
            return "1";
        }
        if (op == "setCurrentTime") {
            float t = 0.0f;
            if (parse_float(arg, t)) {
                const NodeRef ref(n);
                _js.dispatch_event(ref, "seeking");
                if (!ref) return "1";
                mp->seek(static_cast<double>(t), ref);
                if (_doc) _doc->dirty_paint = true;
                _js.dispatch_event(ref, "seeked");
            }
            return "1";
        }
        if (op == "setMuted") { mp->muted = (arg == "1"); mp->sync_node_ui(n); if (_doc) _doc->dirty_paint = true; return "1"; }
        if (op == "setVolume") { float v = 1.0f; if (parse_float(arg, v)) mp->volume = std::clamp(v, 0.0f, 1.0f); return "1"; }
        if (op == "setPlaybackRate") { float v = 1.0f; if (parse_float(arg, v)) mp->playback_rate = std::clamp(v, 0.25f, 4.0f); return "1"; }
        if (op == "setLoop") { mp->loop = (arg == "1"); return "1"; }
        if (op == "currentSrc") return mp->current_src;
        if (op == "getCurrentTime") return std::to_string(mp->current_time);
        if (op == "getDuration") {
            if (std::isinf(mp->duration)) return "Infinity";
            return std::to_string(mp->duration);
        }
        if (op == "getPaused") return mp->paused && !mp->play_waiting ? "1" : "0";
        if (op == "getEnded") return mp->ended ? "1" : "0";
        if (op == "getMuted") return mp->muted ? "1" : "0";
        if (op == "getVolume") return std::to_string(mp->volume);
        if (op == "getPlaybackRate") return std::to_string(mp->playback_rate);
        if (op == "getReadyState") return std::to_string(mp->ready_state);
        if (op == "getNetworkState") return std::to_string(mp->network_state);
        if (op == "getVideoWidth") return std::to_string(mp->video_width);
        if (op == "getVideoHeight") return std::to_string(mp->video_height);
        if (op == "getVideoFrames") return std::to_string(mp->video_frames_shown) + "," + std::to_string(mp->video_frames_dropped);
        if (op == "mseAttach") {
            if (arg != "reopen") {
                mp->pause();
                mp->clear();
                mp->current_src = arg.empty() ? std::string(n->attr("src")) : std::string(arg);
                mp->sync_node_ui(n);
                if (_doc) _doc->dirty_paint = true;
            }
            mp->set_mse_mode(true);
            return "1";
        }
        if (op == "mseEndOfStream") { mp->mse_end_of_stream(); return "1"; }
        if (op == "mseSetDuration") {
            float d = 0.0f;
            if (parse_float(arg, d)) mp->set_mse_duration(static_cast<double>(d));
            return "1";
        }
        if (op == "mseRemove") {
            size_t c1 = arg.find(',');
            if (c1 != std::string_view::npos) {
                size_t c2 = arg.find(',', c1 + 1);
                float s = 0.0f, e = 0.0f;
                std::string_view s_sv = arg.substr(0, c1);
                std::string_view e_sv = (c2 == std::string_view::npos) ? arg.substr(c1 + 1) : arg.substr(c1 + 1, c2 - c1 - 1);
                std::string_view m_sv = (c2 == std::string_view::npos) ? std::string_view{} : arg.substr(c2 + 1);
                if (parse_float(s_sv, s) && parse_float(e_sv, e)) {
                    return mp->remove_buffered_range(static_cast<double>(s), static_cast<double>(e), m_sv) ? "1" : "0";
                }
            }
            return "0";
        }
        if (op == "getBuffered") {
            const auto ranges = mp->buffered_ranges(arg);
            std::string out;
            for (size_t i = 0; i < ranges.size(); ++i) {
                if (i > 0) out.push_back(';');
                out += std::to_string(ranges[i].start);
                out.push_back(',');
                out += std::to_string(ranges[i].end);
            }
            return out;
        }
        return {};
    });
    _js.set_media_append_handler([this](Node* n, const uint8_t* data, size_t len, std::string_view mime_type) -> bool {
        MediaElementPlayer* mp = ensure_media_player(n);
        if (!mp) return false;
        const int prev_ready = mp->ready_state;
        bool ok = mp->append_bytes(data, len, n, mime_type);
        if (ok && _doc) {
            _doc->dirty_layout = true;
            _doc->dirty_paint = true;
            const NodeRef ref(n);
            if (prev_ready < 1 && mp->ready_state >= 1) _js.dispatch_event(ref, "loadedmetadata");
            if (prev_ready < 3 && mp->ready_state >= 3) _js.dispatch_event(ref, "canplay");
        }
        return ok;
    });
    _js.set_audio_decode_handler([](const uint8_t* data, size_t len, uint32_t& rate, uint32_t& ch, std::vector<float>& pcm) -> bool {
        return decode_audio_bytes(data, len, rate, ch, pcm);
    });
    _js.set_audio_output([this] { return _shared.audio_output(); });
    _js.set_hit_query([this](Node* root, float x, float y, bool all, std::vector<Node*>& out) {
        flush_layout();
        const LayoutBox* layout = _layout.get();
        float sx = _scroll_x, sy = _scroll_y;
        if (_doc && root != _doc->root.get() && root->owner_doc != _doc.get()) {
            flush_iframe_layout_if_dirty(root);
            layout = nullptr;
            sx = 0.0f;
            for (const auto& kv : _iframes) {
                if (kv.second.doc_keepalive.get() != root->owner_doc) continue;
                layout = kv.second.layout.get();
                sy = kv.second.scroll_y;
            }
        }
        if (!layout) return;
        std::vector<const Node*> hits;
        if (const Node* top = layout->hit_test(x + sx, y + sy, sx, sy, all ? &hits : nullptr, &_inside_svg)) hits.push_back(top);
        for (const Node* n : hits) out.push_back(const_cast<Node*>(n));
    });
    _js.set_text_rects_query([this](Node* n, size_t from, size_t to, std::vector<Rect>& out) {
        if (!n->connected) return false;
        show_content_of(*n);
        flush_layout();
        const auto in = [&](const LayoutBox* layout, const StyleMap& styles, float sx, float sy) {
            if (!layout) return false;
            text_rects(*layout, *n, from, to, out);
            Rect all;
            layout->to_screen(n, all, &out);
            scrolled_by(*layout, styles, n, sx, sy);
            for (Rect& r : out) {
                r.x -= sx;
                r.y -= sy;
            }
            return true;
        };
        IframeState* fr = nullptr;
        const LayoutBox* layout = flushed_layout(*n, &fr);
        return fr ? in(layout, fr->styles, 0.0f, fr->scroll_y) : in(layout, _styles, _scroll_x, _scroll_y);
    });
    _js.set_layout_rect_query([this](Node* n, float& x, float& y, float& w, float& h, bool on_screen, std::vector<Rect>* lines) -> bool {
        if (!n || !n->connected) return false; // no box, whatever the last layout says
        show_content_of(*n);
        flush_layout();
        auto in = [&](const LayoutBox* layout, const StyleMap& styles, float sx, float sy) {
            Rect r;
            if (const auto st = styles.find(n); st != styles.end() && st->second.display == Display::Contents) return false; // no box
            if (!layout || !(on_screen ? layout->screen_rect(n, r, lines) : layout->node_rect(n, r, lines, true))) return false;
            scrolled_by(*layout, styles, n, sx, sy);
            x = r.x - sx;
            y = r.y - sy;
            w = r.w;
            h = r.h;
            if (const ComputedStyle* st = on_screen ? nullptr : style_of(*n)) for (float* v : {&x, &y, &w, &h}) *v /= st->zoom;
            if (lines) for (Rect& line : *lines) {
                line.x -= sx;
                line.y -= sy;
            }
            return true;
        };
        IframeState* fr = nullptr;
        const LayoutBox* layout = flushed_layout(*n, &fr);
        return fr ? in(layout, fr->styles, 0.0f, fr->scroll_y) : in(layout, _styles, _scroll_x, _scroll_y);
    });
    // CSS Viewport 1: for scripts an element has its sizes without zoom; those of the window have none
    const auto zoom_of = [this](Node& n) {
        const ComputedStyle* st = scroll_target(n) == n.owner_doc->root.get() ? nullptr : style_of(n);
        return st ? st->zoom : 1.0f;
    };
    _js.set_scroll_handlers({[this, zoom_of](Node& n, JsEngine::ScrollMetrics& out) {
                                 if (!scroll_metrics(n, out)) return false;
                                 const float zoom = zoom_of(n);
                                 for (float* v : {&out.x, &out.y, &out.width, &out.height, &out.left, &out.top, &out.view_w, &out.view_h}) *v /= zoom;
                                 return true;
                             },
                             [this](Node& n, Node* parent, float& x, float& y) {
                                 if (!offset_from(n, parent, x, y)) return false;
                                 const ComputedStyle* st = style_of(n);
                                 x /= st ? st->zoom : 1.0f;
                                 y /= st ? st->zoom : 1.0f;
                                 return true;
                             },
                             [this, zoom_of](Node& n, float x, float y, JsEngine::ScrollBehavior how) {
                                 flushed_layout(n); // the styles may be older than the script
                                 const float zoom = zoom_of(n);
                                 scroll_to(n, x * zoom, y * zoom, how);
                             },
                             [this](Node& n, JsEngine::ScrollAlign block, JsEngine::ScrollAlign inline_, JsEngine::ScrollBehavior how) {
                                 scroll_into_view(n, block, inline_, how);
                             },
                             [this](Node& n, float& x, float& y) { return point_in(n, x, y); }});
    _js.set_animation_handlers({[this] { return _timeline_ms; },
                                [this](uint64_t id, JsEngine::ScriptAnimation&& a) { return set_script_animation(id, std::move(a)); },
                                [this](uint64_t id) { drop_script_animation(id); },
                                [this](Node& root, bool subtree, std::vector<JsEngine::StyleAnimation>& out) { list_style_animations(root, subtree, out); },
                                [this](uint64_t number, const JsEngine::AnimationClock& clock) { steer_style_animation(number, clock); },
                                [this](uint64_t number, JsEngine::EffectChange&& change) { return change_style_animation(number, std::move(change)); },
                                [this](double at_ms) { begin_frame(at_ms); }});
    _js.set_font_handler([this](Document& doc, JsEngine::FontQuery& q) { return script_font(doc, q); });
    _js.set_svg_query([this](Node& n, int ask, float at, std::vector<float>& out) { return svg_query(n, ask, at, out); });
    _js.set_observer_handlers({[this](Node& n, JsEngine::BoxSizes& out) { return box_sizes(n, out); },
                               [this](Node& n, Node* root, const JsEngine::RootMargin (&margins)[4], JsEngine::Intersection& out) { return intersection(n, root, margins, out); }});
    auto longhand = [this](Node* n, std::string_view prop, std::string_view pseudo, std::string& out) -> bool {
        if (!n || !_doc) return false;
        prop = standard_name(prop);
        // Disconnected elements have no rendered box or document style; never trigger a full restyle for them.
        if (!n->connected) return false;
        // The used width and height come from the layout box
        const bool tracks = prop == "grid-template-columns" || prop == "grid-template-rows";
        const bool sized = prop == "width" || prop == "height" || tracks || prop.starts_with("margin") || prop.starts_with("padding") ||
            prop == "top" || prop == "right" || prop == "bottom" || prop == "left" || prop.ends_with("transform") || prop.ends_with("-origin");
        if (sized) flush_layout();
        if (_doc->needs_style_recompute() || _styles.empty()) {
            recompute_styles();
            _doc->dirty_paint = true;
        }
        const ComputedStyle* base_st = nullptr;
        const LayoutBox *box = nullptr, *tree = nullptr;
        const StyleMap* shown = &_styles;
        const StyleMap* not_shown = &_hidden_styles;
        StyleMap hidden, boxless; // of a frame
        const bool before = ascii_ieq(pseudo, "::before") || ascii_ieq(pseudo, ":before"), after = ascii_ieq(pseudo, "::after") || ascii_ieq(pseudo, ":after");
        const auto lacks_pseudo = [&] { return base_st && (before || after) && !(before ? base_st->before_style : base_st->after_style); };
        const auto boxless_pseudos = [&](const Document& doc, const std::vector<Stylesheet>& sheets, const MediaEnv& env, StyleRuleCache* cache) {
            const auto style_of = [&](const Node* of) -> const ComputedStyle* {
                for (const StyleMap* styles : {shown, not_shown})
                    if (auto it = styles->find(of); it != styles->end()) return &it->second;
                return nullptr;
            };
            const ComputedStyle* root = style_of(doc.document_element());
            return compute_boxless_pseudos(doc, n, sheets, env, style_of(flat_parent(n)), root ? root->root_size() : 16.0f, cache);
        };
        if (n->owner_doc && n->owner_doc != _doc.get()) {
            flush_iframe_layout_if_dirty(n, !sized);
            for (const auto& kv : _iframes) {
                if (kv.second.doc_keepalive.get() == n->owner_doc) {
                    shown = &kv.second.styles;
                    not_shown = &hidden;
                    const MediaEnv env = frame_env(kv.second, kv.first);
                    tree = kv.second.layout.get();
                    if (tree) box = tree->find_box(n);
                    if (auto iit = kv.second.styles.find(n); iit != kv.second.styles.end()) {
                        base_st = &iit->second;
                    } else if (box) {
                        base_st = &*box->style;
                    } else {
                        hidden = compute_hidden_styles(*n->owner_doc, n, kv.second.sheets, env, kv.second.styles, nullptr);
                        if (auto it = hidden.find(n); it != hidden.end()) base_st = &it->second;
                    }
                    if (lacks_pseudo()) boxless = boxless_pseudos(*n->owner_doc, kv.second.sheets, env, nullptr);
                    break;
                }
            }
        } else {
            tree = _layout.get();
            box = tree ? tree->find_box(n) : nullptr;
            if (auto it = _styles.find(n); it != _styles.end()) {
                base_st = &it->second;
            } else {
                if (!_hidden_styles.count(n))
                    _hidden_styles.take(compute_hidden_styles(*_doc, n, _author_sheets, media_env(), _styles, &_style_rule_cache));
                if (auto hit = _hidden_styles.find(n); hit != _hidden_styles.end()) base_st = &hit->second;
            }
            if (lacks_pseudo() && !_boxless_styles.count(n))
                _boxless_styles.take(boxless_pseudos(*_doc, _author_sheets, media_env(), &_style_rule_cache));
        }
        if (!base_st) return false;

        const ComputedStyle* st_ptr = base_st;
        ComputedStyle made; // of a pseudo element that has none in the tree
        bool boxed = true;
        if (pseudo.starts_with(":")) { // CSSOM 7.2: without a colon it is the element itself
            if (before || after) {
                st_ptr = (before ? base_st->before_style : base_st->after_style).get();
                if (!st_ptr) {
                    const StyleMap& own = n->owner_doc && n->owner_doc != _doc.get() ? boxless : _boxless_styles;
                    const auto it = own.find(n);
                    if (it == own.end()) return false;
                    st_ptr = (before ? it->second.before_style : it->second.after_style).get();
                    boxed = false;
                }
                if (!st_ptr) return false;
                box = tree && boxed ? tree->find_generated(n, after) : nullptr;
            } else if (const size_t part = ascii_ieq(pseudo, "::-webkit-file-upload-button") ? static_cast<size_t>(kFileButton) : part_named(pseudo); part && part != kPlaceholder && part_style(*base_st, part)) {
                st_ptr = part_style(*base_st, part);
                box = nullptr;
            } else {
                const std::string_view name = pseudo.substr(pseudo.starts_with("::") ? 2 : 1);
                const bool letter = ascii_ieq(name, "first-letter"), hint = ascii_ieq(name, "placeholder") || ascii_ieq(name, "-webkit-input-placeholder");
                if (!pseudo.starts_with("::") && !letter && !ascii_ieq(name, "first-line")) return false;
                if (name.find(':') != std::string_view::npos || name.starts_with("part(") || name.starts_with("slotted(") || !is_valid_selector(pseudo)) return false;
                const ComputedStyle* own = letter ? base_st->pseudos->first_letter.get() : hint ? base_st->pseudos->placeholder.get() : nullptr;
                made = own ? *own : style_without_rules(*base_st);
                if (ascii_ieq(name, "backdrop")) made.display = Display::Block;
                if (hint && (n->tag == "input" || n->tag == "textarea") && n->has_attr_lower("placeholder")) { // its text fills the field
                    if (!own) made.color = kPlaceholderColor;
                    made.display = Display::Block;
                    made.white_space = n->tag == "input" ? WhiteSpace::Pre : WhiteSpace::PreWrap;
                    if (n->tag == "input") made.overflow = made.overflow_x = made.overflow_y = Overflow::Hidden;
                    if (box) made.width = Length::px(box->content_box.w);
                }
                st_ptr = &made;
                box = nullptr;
            }
        }
        if (box && box->style->anchor && box->style->anchor->tried) st_ptr = &*box->style; // placed by @position-try
        const ComputedStyle& st = *st_ptr;
        const bool rendered = box || (boxed && shown->count(n) && st.display != Display::None && st.display != Display::Contents);

        // CSS Custom Properties (--*)
        if (prop.size() >= 2 && prop[0] == '-' && prop[1] == '-') {
            if (st.custom_props) {
                auto cit = st.custom_props->find(std::string(prop));
                if (cit != st.custom_props->end()) {
                    out = cit->second;
                    return true;
                }
            }
            return false;
        }

        float root_font_px = 16.0f;
        if (const Node* de = _doc->document_element()) {
            if (auto rit = _styles.find(de); rit != _styles.end()) root_font_px = rit->second.root_size();
        }
        const float vw = _layout_w > 0.0f ? _layout_w : static_cast<float>(_w);
        const float vh = _layout_h > 0.0f ? _layout_h : static_cast<float>(_h);

        auto fmt_num = [](float v) -> std::string {
            if (!std::isfinite(v) || std::fabs(v) < 1e-6f) return "0";
            float r = std::round(v);
            if (std::fabs(v - r) < (std::fabs(v) < 1.0f ? 1e-6f : 1e-3f)) return std::to_string(static_cast<long long>(r));
            char buf[48];
            std::snprintf(buf, sizeof(buf), std::fabs(v) < 1e5f ? "%.6g" : "%.0f", static_cast<double>(v));
            return buf;
        };
        auto fmt_px = [&](float v) -> std::string { return fmt_num(v) + "px"; };
        auto fmt_len = [&](const Length& l) { return computed_length_text(l, st.font_size, root_font_px, vw, vh); };
        auto fmt_color = css_color_text;
        const auto is_item = [&] { // of a flex box or grid
            const ComputedStyle* up = pseudo.empty() ? nullptr : base_st;
            if (pseudo.empty())
                for (const StyleMap* styles : {shown, not_shown})
                    if (auto it = styles->find(n->parent); it != styles->end()) up = &it->second;
            return up && !up->is_old_flex_box() && (up->display == Display::Flex || up->display == Display::InlineFlex || up->display == Display::Grid || up->display == Display::InlineGrid);
        };
        auto overflow_str = [](Overflow ov) -> const char* {
            switch (ov) {
            case Overflow::Hidden: return "hidden";
            case Overflow::Scroll: return "scroll";
            case Overflow::Auto:   return "auto";
            case Overflow::Clip:   return "clip";
            case Overflow::Visible:
            default:               return "visible";
            }
        };

        if (prop == "display") {
            out = display_name(st.display);
            if (const std::string* said = st.svg.find("display")) out = *said;
            // CSS Display 3 2.7: boxes that leave the lines, and items of flex and grid, are blocks
            if (st.float_mode != FloatMode::None || st.position == Position::Absolute || st.position == Position::Fixed || is_item()) {
                if (out == "inline" || out == "inline-block") out = "block";
                else if (out.starts_with("inline-")) out.erase(0, 7);
                else if (out.starts_with("table-")) out = "block";
            }
            return true;
        }
        if (prop == "visibility") { out = st.visible ? "visible" : st.svg.find("visibility") ? "collapse" : "hidden"; return true; }
        if (prop == "opacity") { out = fmt_num(st.opacity); return true; }
        if (prop == "position") {
            switch (st.position) {
            case Position::Static:   out = "static"; break;
            case Position::Relative: out = "relative"; break;
            case Position::Absolute: out = "absolute"; break;
            case Position::Fixed:    out = "fixed"; break;
            case Position::Sticky:   out = "sticky"; break;
            }
            return true;
        }
        if (prop == "zoom") { out = fmt_num(st.own_zoom); return true; }
        if (prop == "-brwsr-zoom") { out = n->owner_doc && n->owner_doc->has_zoom ? fmt_num(st.zoom) : ""; return true; }
        if (prop == "z-index") { out = st.z_index_auto ? "auto" : std::to_string(st.z_index); return true; }
        if (prop == "color") { out = fmt_color(st.color); return true; }
        if (prop == "background-color") { out = fmt_color(st.background); return true; }
        if (animation_property_text(st, lookup_prop_id(prop), out)) return true;
        if (prop == "font-size") { out = fmt_px(st.font_size); return true; }
        if (prop == "font-weight") { out = std::to_string(st.font_weight); return true; }
        if (prop == "font-style") { out = st.font_italic ? "italic" : "normal"; return true; }
        const Rect whole = box ? box->border_box : Rect{};
        auto absolute = [&](std::string_view url) { return ascii_ieq(url.substr(0, 5), "data:") ? std::string(url) : Url::resolve(this->base_url(), url).str(); };
        if (painted_property_text(st, prop, rendered ? &whole : nullptr, absolute, out)) return true;
        if (tracks) {
            const bool rows = prop == "grid-template-rows";
            out = grid_tracks_text(st, rows, !box || !box->grid_tracks ? nullptr : rows ? &box->grid_tracks->rows : &box->grid_tracks->cols);
            return true;
        }
        if (prop == "line-height") { out = st.line_height < 0.0f ? "normal" : fmt_px(used_line_height(st, _fonts)); return true; }
        if (prop == "overflow") {
            const char* ox = overflow_str(st.overflow_x);
            const char* oy = overflow_str(st.overflow_y);
            out = (st.overflow_x == st.overflow_y) ? std::string(ox) : (std::string(ox) + " " + oy);
            return true;
        }
        if (prop == "overflow-x") { out = overflow_str(st.overflow_x); return true; }
        if (prop == "overflow-y") { out = overflow_str(st.overflow_y); return true; }
        if (prop == "pointer-events") { out = st.pointer_events_none ? "none" : "auto"; return true; }
        if (prop == "box-sizing") { out = (st.box_sizing == BoxSizing::BorderBox) ? "border-box" : "content-box"; return true; }
        if (prop == "flex-direction") {
            switch (st.flex_dir) {
            case FlexDir::Row:           out = "row"; break;
            case FlexDir::RowReverse:    out = "row-reverse"; break;
            case FlexDir::Column:        out = "column"; break;
            case FlexDir::ColumnReverse: out = "column-reverse"; break;
            }
            return true;
        }
        if (prop == "flex-wrap") { out = st.flex_wrap == FlexWrap::Wrap ? "wrap" : st.flex_wrap == FlexWrap::WrapReverse ? "wrap-reverse" : "nowrap"; return true; }
        if (prop == "justify-content" || prop == "align-content") {
            const JustifyContent v = prop == "align-content" ? st.align_content : st.justify_content;
            switch (plain_align(v)) {
            case JustifyContent::Stretch:      out = st.align_words & (prop == "align-content" ? kAlignContentWord : kJustifyContentWord) ? "stretch" : "normal"; break;
            case JustifyContent::FlexStart:    out = "flex-start"; break;
            case JustifyContent::FlexEnd:      out = "flex-end"; break;
            case JustifyContent::Start:        out = "start"; break;
            case JustifyContent::End:          out = "end"; break;
            case JustifyContent::Left:         out = "left"; break;
            case JustifyContent::Right:        out = "right"; break;
            case JustifyContent::Center:       out = "center"; break;
            case JustifyContent::SpaceBetween: out = "space-between"; break;
            case JustifyContent::SpaceAround:  out = "space-around"; break;
            case JustifyContent::SpaceEvenly:  out = "space-evenly"; break;
            case JustifyContent::Baseline:     out = "baseline"; break;
            case JustifyContent::LastBaseline: out = "last baseline"; break;
            }
            if (is_safe_align(v) || is_unsafe_align(v)) out = (is_safe_align(v) ? "safe " : "unsafe ") + out;
            return true;
        }
        if (prop == "align-items" || prop == "align-self" || prop == "justify-items" || prop == "justify-self") {
            const AlignItems v = prop == "align-self" ? st.align_self : prop == "justify-items" ? st.justify_items : prop == "justify-self" ? st.justify_self : st.align_items;
            const bool item = prop.ends_with("-self");
            const bool word = st.align_words & (prop == "align-self" ? kAlignSelfWord : prop == "justify-items" ? kJustifyItemsWord : prop == "justify-self" ? kJustifySelfWord : kAlignItemsWord);
            if (st.anchor && ((prop == "justify-self" && st.anchor->center_x) || (prop == "align-self" && st.anchor->center_y))) { out = "anchor-center"; return true; }
            switch (plain_align(v)) {
            case AlignItems::Stretch:      out = item || word ? "stretch" : "normal"; break;
            case AlignItems::FlexStart:    out = "flex-start"; break;
            case AlignItems::FlexEnd:      out = "flex-end"; break;
            case AlignItems::Start:        out = "start"; break;
            case AlignItems::End:          out = "end"; break;
            case AlignItems::Left:         out = "left"; break;
            case AlignItems::Right:        out = "right"; break;
            case AlignItems::SelfStart:    out = "self-start"; break;
            case AlignItems::SelfEnd:      out = "self-end"; break;
            case AlignItems::Center:       out = "center"; break;
            case AlignItems::Baseline:     out = "baseline"; break;
            case AlignItems::LastBaseline: out = "last baseline"; break;
            case AlignItems::Auto:         out = item && !word ? "auto" : "normal"; break;
            }
            if (is_safe_align(v) || is_unsafe_align(v)) out = (is_safe_align(v) ? "safe " : "unsafe ") + out;
            return true;
        }
        if (prop == "text-align") {
            switch (st.text_align) {
            case TextAlign::Center: out = "center"; break;
            case TextAlign::Right:  out = "right"; break;
            case TextAlign::Justify: out = "justify"; break;
            case TextAlign::End: out = "end"; break;
            case TextAlign::Left: out = "left"; break;
            default: out = "start"; break;
            }
            if (st.block_align != BlockAlign::None) out = "-webkit-" + out;
            return true;
        }
        if (prop == "text-decoration-line") {
            out.clear();
            for (const auto& [on, name] : {std::pair{st.underline, "underline"}, {st.overline, "overline"}, {st.line_through, "line-through"}})
                if (on) out += (out.empty() ? "" : " ") + std::string(name);
            if (out.empty()) out = "none";
            return true;
        }
        if (prop == "text-decoration-style") {
            static constexpr const char* kNames[] = {"solid", "double", "dotted", "dashed", "wavy"};
            out = kNames[static_cast<size_t>(st.decoration_style)];
            return true;
        }
        if (prop == "text-decoration-skip-ink") { out = st.skip_ink ? "auto" : "none"; return true; }
        if (prop == "text-decoration-color") { out = fmt_color(st.decoration_color_set ? st.decoration_color : st.color); return true; }
        if (prop == "text-box" || prop == "text-box-trim" || prop == "text-box-edge") {
            using Line = TextBoxEdge::Line;
            const TextBoxEdge e = st.text_box_edge;
            const auto name = [](Line l) { return l == Line::Cap ? "cap" : l == Line::Ex ? "ex" : l == Line::Alphabetic ? "alphabetic" : "text"; };
            const std::string trim = st.text_box_trim == 0 ? "none" : st.text_box_trim == kTrimStart ? "trim-start" : st.text_box_trim == kTrimEnd ? "trim-end" : "trim-both";
            const std::string edge = e.over == Line::Auto ? "auto" : e.over == e.under ? name(e.over) : std::string(name(e.over)) + " " + name(e.under);
            if (prop == "text-box-trim") out = trim;
            else if (prop == "text-box-edge") out = edge;
            else if (edge == "auto") out = st.text_box_trim == 0 ? "normal" : trim;
            else out = st.text_box_trim == (kTrimStart | kTrimEnd) ? edge : trim + " " + edge;
            return true;
        }
        if (prop == "text-decoration-thickness" || prop == "text-underline-offset") {
            const float v = prop == "text-underline-offset" ? st.underline_offset : st.decoration_thickness;
            out = v == TextLines::kAuto ? "auto" : fmt_px(v);
            return true;
        }
        if (prop.starts_with("scroll-snap-") || prop.starts_with("overscroll-behavior")) {
            static constexpr const char* kAlign[] = {"none", "start", "end", "center"};
            static constexpr const char* kOver[] = {"auto", "contain", "none"};
            const ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
            const std::string over_x = kOver[static_cast<size_t>(s.over_x)], over_y = kOver[static_cast<size_t>(s.over_y)];
            const std::string block = kAlign[static_cast<size_t>(s.snap_block)], across = kAlign[static_cast<size_t>(s.snap_inline)];
            if (prop == "scroll-snap-type") out = !s.snap_x && !s.snap_y ? "none" : std::string(s.snap_x && s.snap_y ? "both" : s.snap_x ? "x" : "y") + (s.snap_always ? " mandatory" : "");
            else if (prop == "scroll-snap-align") out = block == across ? block : block + " " + across;
            else if (prop == "scroll-snap-stop") out = s.snap_stop ? "always" : "normal";
            else if (prop == "overscroll-behavior") out = over_x == over_y ? over_x : over_x + " " + over_y;
            else out = prop.ends_with("-x") || prop.ends_with("-inline") ? over_x : over_y;
            return true;
        }
        if (prop == "content-visibility") {
            out = st.content_visibility == ContentVisibility::Auto ? "auto" : st.content_visibility == ContentVisibility::Hidden ? "hidden" : "visible";
            return true;
        }
        if (prop.rfind("contain-intrinsic-", 0) == 0) {
            const auto one = [&](float size, bool last) { return ((last || st.content_visibility == ContentVisibility::Auto) ? "auto " : "") + (size < 0.0f ? std::string("none") : fmt_px(size)); };
            const std::string w = one(st.intrinsic_w, st.intrinsic_auto_w), h = one(st.intrinsic_h, st.intrinsic_auto_h);
            out = prop.ends_with("width") || prop.ends_with("inline-size") ? w : prop.ends_with("height") || prop.ends_with("block-size") || w == h ? h : w + " " + h;
            return true;
        }
        if (prop == "container-type") {
            out = st.container_type == ContainerType::Size ? "size" : st.container_type == ContainerType::InlineSize ? "inline-size" : "normal";
            return true;
        }
        if (prop == "container-name") {
            out = st.container_names ? "" : "none";
            if (st.container_names) for (const std::string& name : *st.container_names) out += (out.empty() ? "" : " ") + name;
            return true;
        }
        if (prop == "scrollbar-width") { out = st.scrollbar_width == ScrollbarWidth::None ? "none" : st.scrollbar_width == ScrollbarWidth::Thin ? "thin" : "auto"; return true; }
        if (prop == "scroll-behavior") { out = st.scroll && st.scroll->smooth ? "smooth" : "auto"; return true; }
        if (prop.starts_with("scroll-padding-") || prop.starts_with("scroll-margin-")) {
            const ScrollStyle s = st.scroll ? *st.scroll : ScrollStyle{};
            const Edges& e = prop[7] == 'm' ? s.margin : s.padding;
            const std::string_view side = prop.substr(prop[7] == 'm' ? 14 : 15);
            const Length* l = side == "top" || side == "block-start" ? &e.top : side == "bottom" || side == "block-end" ? &e.bottom
                            : side == "left" || side == "inline-start" ? &e.left : side == "right" || side == "inline-end" ? &e.right : nullptr;
            if (!l) return false;
            out = fmt_len(*l);
            return true;
        }
        if (prop == "text-transform") {
            static constexpr const char* kNames[] = {"none", "uppercase", "lowercase", "capitalize"};
            out = kNames[static_cast<size_t>(st.text_transform)];
            return true;
        }
        if (prop == "tab-size") { out = st.tab_size_px ? fmt_px(st.tab_size) : fmt_num(st.tab_size); return true; }
        if (prop == "caption-side") { out = st.caption_below ? "bottom" : "top"; return true; }
        if (prop == "text-indent") {
            out = fmt_len(st.text_indent);
            return true;
        }
        if (prop == "word-spacing") { out = fmt_px(st.word_spacing); return true; }
        if (prop == "letter-spacing") { out = st.letter_spacing == 0.0f ? "normal" : fmt_px(st.letter_spacing); return true; }
        if (prop == "vertical-align") {
            static constexpr const char* kNames[] = {"baseline", "top", "middle", "bottom", "sub", "super", "text-top", "text-bottom"};
            if (st.vertical_align == VerticalAlign::Length)
                out = fmt_len(st.vertical_align_len);
            else
                out = kNames[static_cast<size_t>(st.vertical_align)];
            return true;
        }
        if (prop == "list-style-type") {
            static constexpr const char* kNames[] = {"none", "disc", "circle", "square", "disclosure-open", "disclosure-closed", "decimal", "decimal-leading-zero",
                                                     "lower-alpha", "upper-alpha", "lower-roman", "upper-roman", "lower-greek"};
            out = st.list_string ? css_string_text(*st.list_string) : kNames[static_cast<size_t>(st.list_style)];
            return true;
        }
        if (prop == "border-spacing") {
            out = fmt_px(st.border_spacing);
            if (st.border_spacing_y != st.border_spacing) out += " " + fmt_px(st.border_spacing_y);
            return true;
        }
        if (prop == "border-collapse") { out = st.border_collapse ? "collapse" : "separate"; return true; }
        if (prop == "text-wrap-style") { out = st.text_balance ? "balance" : "auto"; return true; }
        if (prop == "text-wrap") {
            const bool nowrap = st.white_space == WhiteSpace::NoWrap || st.white_space == WhiteSpace::Pre;
            out = !st.text_balance ? (nowrap ? "nowrap" : "wrap") : nowrap ? "nowrap balance" : "balance";
            return true;
        }
        if (prop == "white-space") {
            switch (st.white_space) {
            case WhiteSpace::NoWrap:  out = "nowrap"; break;
            case WhiteSpace::Pre:     out = "pre"; break;
            case WhiteSpace::PreWrap: out = "pre-wrap"; break;
            case WhiteSpace::PreLine: out = "pre-line"; break;
            case WhiteSpace::Normal:
            default:                  out = "normal"; break;
            }
            return true;
        }
        if (prop == "direction") { out = (st.direction == Direction::Rtl) ? "rtl" : "ltr"; return true; }
        if (prop == "float") {
            switch (st.float_mode) {
            case FloatMode::Left:  out = "left"; break;
            case FloatMode::Right: out = "right"; break;
            case FloatMode::None:
            default:               out = "none"; break;
            }
            return true;
        }
        // CSSOM 9: the used size of a box, and the computed one without a box or in lines
        if (prop == "width" || prop == "height") {
            const Length& l = prop == "width" ? st.width : st.height;
            if ((st.display == Display::Inline && box && box->inline_fragment) || st.display == Display::Contents) box = nullptr;
            if (!box) {
                out = fmt_len(l);
                return true;
            }
        }
        if (prop == "width") {
            out = fmt_px(st.box_sizing == BoxSizing::BorderBox ? box->border_box.w : box->content_box.w);
            return true;
        }
        if (prop == "height") {
            out = fmt_px(st.box_sizing == BoxSizing::BorderBox ? box->border_box.h : box->content_box.h);
            return true;
        }
        if (prop == "min-width" || prop == "min-height") {
            const Length& l = prop == "min-width" ? st.min_width : st.min_height;
            out = l.is_auto() && !is_item() ? "0px" : fmt_len(l); // CSS Sizing 3 5.1: auto is for the items of a flex box or grid
            return true;
        }
        if (prop == "max-width" || prop == "max-height") {
            const Length& l = prop == "max-width" ? st.max_width : st.max_height;
            out = l.is_auto() ? "none" : fmt_len(l);
            return true;
        }
        if (prop == "flex-basis" || prop == "flex") {
            const Length& b = st.flex_basis;
            out = b.unit == Length::Unit::MaxContent ? "content" : fmt_len(b);
            if (prop == "flex") out = fmt_num(st.flex_grow) + " " + fmt_num(st.flex_shrink) + " " + out;
            return true;
        }
        if (prop == "top" || prop == "right" || prop == "bottom" || prop == "left") {
            const bool across = prop == "left" || prop == "right", far = prop == "right" || prop == "bottom";
            const Length& own = prop == "top" ? st.top : prop == "bottom" ? st.bottom : prop == "left" ? st.left : st.right;
            const Length& other = prop == "top" ? st.bottom : prop == "bottom" ? st.top : prop == "left" ? st.right : st.left;
            if (!box || st.position == Position::Static) {
                out = fmt_len(own);
                return true;
            }
            // CSSOM 9: the used value
            const Rect cb = box->containing_block(vw, vh);
            const float size = across ? cb.w : cb.h;
            const auto px = [&](const Length& l) { return l.resolve(size, st.font_size, root_font_px, vw, vh); };
            const size_t slot = static_cast<size_t>(prop == "left" ? AnchorSlot::Left : prop == "right" ? AnchorSlot::Right : prop == "top" ? AnchorSlot::Top : AnchorSlot::Bottom);
            if (!own.is_auto()) out = fmt_px(px(own));
            else if (st.anchor && st.anchor->values[slot].empty() && (!st.anchor->area.empty() || (across ? st.anchor->center_x : st.anchor->center_y))) out = "0px";
            else if (st.position == Position::Sticky) out = "auto";
            else if (st.position == Position::Relative) out = fmt_px(other.is_auto() ? 0.0f : -px(other));
            else if (across) out = fmt_px(far ? cb.x + cb.w - (box->border_box.x - box->moved_x + box->border_box.w + box->mar_r) : box->border_box.x - box->moved_x - box->mar_l - cb.x);
            else out = fmt_px(far ? cb.y + cb.h - (box->border_box.y - box->moved_y + box->border_box.h + box->mar_b) : box->border_box.y - box->moved_y - box->mar_t - cb.y);
            return true;
        }
        const bool own_box = box && !box->inline_fragment; // CSSOM 9: an inline element has the computed values
        // The layout moves a box by its automatic margins and keeps none for them
        const auto took_auto = [&](bool across, bool far) {
            const Length &own = across ? (far ? st.margin.right : st.margin.left) : far ? st.margin.bottom : st.margin.top;
            if (!own_box || !own.is_auto() || !box->parent) return false;
            const bool absolute = st.position == Position::Absolute || st.position == Position::Fixed;
            const Display in = box->parent->style->display;
            if (!absolute && (in == Display::Flex || in == Display::InlineFlex)) return out = fmt_px(across ? box->auto_x : box->auto_y), true;
            const Length &from = across ? st.left : st.top, &to = across ? st.right : st.bottom;
            if (absolute ? from.is_auto() || to.is_auto() : !across || st.float_mode != FloatMode::None || in == Display::Grid || in == Display::InlineGrid) return false; // other browsers keep 0 in a grid
            const Rect cb = box->containing_block(vw, vh);
            const float size = across ? cb.w : cb.h;
            const auto inset = [&](const Length& l) { return absolute ? l.resolve(size, st.font_size, root_font_px, vw, vh) : 0.0f; };
            const float at = across ? box->border_box.x - box->moved_x - box->rel_x - cb.x + (absolute ? 0.0f : box->parent->scroll_left) : box->border_box.y - box->moved_y - box->rel_y - cb.y;
            const float room = far ? size - at - (across ? box->border_box.w : box->border_box.h) - inset(to) : at - inset(from);
            out = fmt_px(room); // below 0 behind the end of a box that is too wide
            return true;
        };
        if (prop == "margin-left" && took_auto(true, false)) return true;
        if (prop == "margin-right" && took_auto(true, true)) return true;
        if (prop == "margin-top" && took_auto(false, false)) return true;
        if (prop == "margin-bottom" && took_auto(false, true)) return true;
        if (prop == "margin-top")    { out = own_box && st.display != Display::Table ? fmt_px(box->mar_t) : fmt_len(st.margin.top); return true; }
        if (prop == "margin-right")  { out = own_box ? fmt_px(box->mar_r) : fmt_len(st.margin.right); return true; }
        if (prop == "margin-bottom") { out = own_box && st.display != Display::Table ? fmt_px(box->mar_b) : fmt_len(st.margin.bottom); return true; }
        if (prop == "margin-left")   { out = own_box ? fmt_px(box->mar_l) : fmt_len(st.margin.left); return true; }
        if (prop == "padding-top")    { out = own_box ? fmt_px(box->pad_t) : fmt_len(st.padding.top); return true; }
        if (prop == "padding-right")  { out = own_box ? fmt_px(box->pad_r) : fmt_len(st.padding.right); return true; }
        if (prop == "padding-bottom") { out = own_box ? fmt_px(box->pad_b) : fmt_len(st.padding.bottom); return true; }
        if (prop == "padding-left")   { out = own_box ? fmt_px(box->pad_l) : fmt_len(st.padding.left); return true; }
        if (prop == "border-top-width")    { out = fmt_px(st.border_top); return true; }
        if (prop == "border-right-width")  { out = fmt_px(st.border_right); return true; }
        if (prop == "border-bottom-width") { out = fmt_px(st.border_bottom); return true; }
        if (prop == "border-left-width")   { out = fmt_px(st.border_left); return true; }
        if (prop == "border-top-color")    { out = fmt_color(st.border_top_color); return true; }
        if (prop == "border-right-color")  { out = fmt_color(st.border_right_color); return true; }
        if (prop == "border-bottom-color") { out = fmt_color(st.border_bottom_color); return true; }
        if (prop == "border-left-color")   { out = fmt_color(st.border_left_color); return true; }
        if (const size_t at = prop == "border-top-left-radius" ? 0 : prop == "border-top-right-radius" ? 1 : prop == "border-bottom-right-radius" ? 2 : prop == "border-bottom-left-radius" ? 3 : 4; at < 4) {
            const CornerStyle c = st.corners.get();
            out = fmt_len(c.x[at]);
            if (c.y[at] != c.x[at]) out += " " + fmt_len(c.y[at]);
            return true;
        }
        if (prop == "border-radius") {
            const CornerStyle c = st.corners.get();
            auto sides = [&](const std::array<Length, 4>& r) {
                const size_t n = r[3] != r[1] ? 4 : r[2] != r[0] ? 3 : r[1] != r[0] ? 2 : 1;
                std::string text = fmt_len(r[0]);
                for (size_t i = 1; i < n; ++i) text += " " + fmt_len(r[i]);
                return text;
            };
            out = sides(c.x);
            if (c.y != c.x) out += " / " + sides(c.y);
            return true;
        }
        if (prop == "row-gap" || prop == "column-gap" || prop == "gap") {
            const std::string row = st.row_gap_explicit ? fmt_len(st.row_gap) : "normal", column = st.col_gap_explicit ? fmt_len(st.col_gap) : "normal";
            out = prop == "row-gap" ? row : prop == "column-gap" || row == column ? column : row + " " + column;
            return true;
        }
        if (prop == "order") { out = std::to_string(st.order); return true; }
        if (prop == "flex-grow") { out = fmt_num(st.flex_grow); return true; }
        if (prop == "flex-shrink") { out = fmt_num(st.flex_shrink); return true; }
        if (prop == "content") {
            out = !st.has_content ? (pseudo.empty() ? "normal" : "none") : content_text(st, n);
            return true;
        }
        if (prop == "transform") {
            if (st.transforms.empty() || !rendered) {
                out = "none";
                return true;
            }
            const Mat4 m = st.ops_matrix(st.transforms, box ? box->border_box.w : 0.0f, box ? box->border_box.h : 0.0f);
            const bool flat = m.is_2d();
            out = flat ? "matrix(" : "matrix3d(";
            for (int c = 0; c < 4; ++c) for (int row = 0; row < 4; ++row)
                if (!flat || (c != 2 && row < 2)) out += (out.back() == '(' ? "" : ", ") + fmt_num(static_cast<float>(m.m[row][c]) / (c == 3 && row < 3 ? st.zoom : 1.0f));
            out += ")";
            return true;
        }
        return false;
    };
    _js.set_computed_style_query([this, longhand](Node* n, std::string_view prop, std::string_view pseudo, std::string& out) -> bool {
        return computed_text(prop, [&](std::string_view part, std::string& text) {
            if (!longhand(n, part, pseudo, text)) return false;
            const ComputedStyle* st = style_of(*n);
            if (st && st->zoom != 1.0f && !part.starts_with("--") && !is_svg_property(part)) text = unzoomed_text(text, st->zoom);
            return true;
        }, out);
    });
    _js.set_rendered_text_query([this](Node* n, size_t from, Node* end, size_t to, std::string& out) -> bool {
        if (!_doc || !n->connected) return false;
        if (_doc->needs_style_recompute() || _styles.empty()) {
            recompute_styles();
            _doc->dirty_paint = true;
        }
        if (n->owner_doc && n->owner_doc != _doc.get()) flush_iframe_layout_if_dirty(n, /*styles_only=*/true);
        const StyleMap* styles = styles_of(*n);
        return styles && (end ? rendered_text(TextSpan{n, from, end, to}, *styles, out) : rendered_text(*n, *styles, out));
    });
    _js.set_enumerate_devices_handler([this]() -> std::string {
        return _media_session.enumerate_devices_json();
    });
    _js.set_capture_open_handler([this](std::string_view stream_id, bool want_v, bool want_a, bool is_screen) -> bool {
        media::ScreenCaptureSource::FrameCallback screen_cb;
        if (is_screen) {
            screen_cb = [this](media::FramebufferView& fb) -> bool {
                if (_sw.width() <= 0 || _sw.height() <= 0 || !_sw.pixels()) return false;
                fb.rgba = _sw.pixels();
                fb.width = static_cast<uint32_t>(_sw.width());
                fb.height = static_cast<uint32_t>(_sw.height());
                fb.stride = fb.width * 4u;
                return true;
            };
        }
        return _media_session.open_stream(std::string(stream_id), want_v, want_a, is_screen, std::move(screen_cb));
    });
    _js.set_attach_stream_handler([this](Node* n, std::string_view stream_id) {
        if (!n) return;
        if (stream_id.empty()) {
            _attached_streams.erase(n->id);
            return;
        }
        _attached_streams[n->id] = std::string(stream_id);
        MediaElementPlayer* mp = ensure_media_player(n);
        if (mp) {
            mp->ready_state = 4;
            mp->network_state = 2;
            mp->paused = false;
            media::VideoFrame vf;
            if (_media_session.capture_stream_video_frame(std::string(stream_id), vf) && vf.valid()) {
                mp->video_width = vf.width;
                mp->video_height = vf.height;
                auto img = std::make_shared<Image>();
                img->width = static_cast<int>(vf.width);
                img->height = static_cast<int>(vf.height);
                img->rgba = std::move(vf.rgba);
                n->media_image = std::move(img);
            }
            mp->sync_node_ui(n);
            if (_doc) { _doc->dirty_layout = true; _doc->dirty_paint = true; }
            const NodeRef ref(n);
            _js.dispatch_event(ref, "loadedmetadata");
            _js.dispatch_event(ref, "canplay");
            _js.dispatch_event(ref, "playing");
        }
    });
    _js.set_recorder_chunk_handler([this](std::string_view stream_id, std::string_view mime, std::vector<uint8_t>& out) -> bool {
        return _media_session.record_chunk(std::string(stream_id), std::string(mime), out);
    });
    _js.set_rtc_offer_handler([this](bool has_a, bool has_v, bool has_d) -> std::string {
        return _media_session.rtc_create_offer(has_a, has_v, has_d);
    });
    _js.set_rtc_answer_handler([this](std::string_view remote_sdp) -> std::string {
        return _media_session.rtc_create_answer(std::string(remote_sdp));
    });
    _js.set_clipboard_read_handler([](std::string& out) -> bool {
        out = PlatformWindow::get_clipboard_text();
        return true;
    });
    _js.set_clipboard_write_handler([](std::string_view text) -> bool {
        PlatformWindow::set_clipboard_text(text);
        return true;
    });
    _js.set_image_loader_handler([this](Node* img_node, std::string_view raw_url, int& out_w, int& out_h) -> bool {
        out_w = 0; out_h = 0;
        std::string_view trimmed = trim_view(raw_url);
        if (trimmed.empty()) return false;
        const ImageCors cors = img_node ? image_cors_of(*img_node) : ImageCors::None;
        const std::string key = image_key(trimmed, cors);
        const ResourceScope scope = resource_scope(img_node);
        ImageCache& images = *scope.images;
        if (img_node) _image_loads.erase(img_node->id);
        auto it = images.find(key);
        if (it != images.end() && it->second && it->second->has_content()) {
            if (img_node) img_node->media_image = it->second;
            out_w = it->second->width;
            out_h = it->second->height;
            return true;
        }
        if (ascii_istarts_with(trimmed, "blob:")) {
            if (!scope.doc || !csp_of(*scope.doc).allows("img-src", trimmed)) return false;
            std::string bdata;
            if (!_js.resolve_blob_url(trimmed, bdata) || bdata.empty()) return false;
            auto img = std::make_shared<Image>();
            if (!decode_image(reinterpret_cast<const uint8_t*>(bdata.data()), bdata.size(), *img) || !img->valid())
                return false;
            out_w = img->width;
            out_h = img->height;
            if (img_node) img_node->media_image = img;
            if (img->is_animated()) _has_animated_images = true;
            images[key] = std::move(img);
            if (_doc) { scope.doc->dirty_layout = _doc->dirty_layout = _doc->dirty_paint = true; }
            return true;
        }
        HttpRequest img_req;
        if (!image_request(scope, trimmed, img_node, false, img_req)) return false;
        if (!img_node) img_req.report.initiator = "img";
        const Url& u = img_req.url;
        const std::string ukey = image_key(u.str(), cors);
        auto it2 = images.find(ukey);
        if (it2 != images.end() && it2->second && it2->second->has_content()) {
            if (ukey != key) images[key] = it2->second;
            if (img_node) img_node->media_image = it2->second;
            out_w = it2->second->width;
            out_h = it2->second->height;
            return true;
        }
        if (auto cached = cross_nav_img_get(scope, ukey)) {
            images[key] = cached;
            if (ukey != key) images[ukey] = cached;
            if (img_node) img_node->media_image = cached;
            if (cached->is_animated()) _has_animated_images = true;
            if (_doc) _doc->dirty_layout = _doc->dirty_paint = true;
            out_w = cached->width;
            out_h = cached->height;
            return true;
        }
        const bool is_local = (u.scheme == "data" || u.scheme == "file");
        if (!is_local) {
            if (_failed_image_urls.count(ukey)) return false;
            if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadTotalBudgetMs) return false;
        }
        if (!is_local && (u.scheme == "http" || u.scheme == "https")) {
            // Queue remote HTMLImageElement.src fetches asynchronously so scripts creating
            // lazy images or analytics pixels never block the main JS thread.
            uint64_t fid = _http.fetch_async_shared(img_req, 6);
            if (fid != 0) {
                if (img_node) _image_loads[img_node->id] = fid;
                _pending_async_images[fid] = PendingImageFetch{key, ukey, scope.frame, img_node ? img_node->id : 0u,
                                                               !img_node || !ascii_ieq(img_node->attr("loading"), "lazy")};
                out_w = -1;
                out_h = -1;
                return false;
            }
        }
        auto res = _http.fetch_shared(img_req);
        if (!res || !res->ok() || res->body.empty()) {
            if (!is_local) _failed_image_urls.insert(ukey);
            return false;
        }
        auto img = std::make_shared<Image>();
        if (!decode_image(res->body.data(), res->body.size(), *img) || !img->valid()) {
            if (!is_local) _failed_image_urls.insert(ukey);
            return false;
        }
        keep_file(*img, {res, &res->body});
        out_w = img->width;
        out_h = img->height;
        if (img_node) img_node->media_image = img;
        if (img->is_animated()) _has_animated_images = true;
        cross_nav_img_put(scope, ukey, img);
        images[key] = img;
        if (ukey != key) images[ukey] = std::move(img);
        if (_doc) { scope.doc->dirty_layout = _doc->dirty_layout = _doc->dirty_paint = true; }
        return true;
    });
    _js.set_user_agent(_http.all().user_agent());
    _js.set_session(_session);
    _js.set_resource_log(_resources = std::make_shared<ResourceLog>());
    _js.attach(_doc.get(), _current_url.str(),
               static_cast<int>(std::round(_layout_w)),
               static_cast<int>(std::round(_layout_h)),
               _dpr, is_touch_device(), _fonts_holder);
    _js.page_step(std::exchange(_nav_kind, "navigate"));
    _first_paint = _first_content = false;
    _paint_seen = _page_dl; // still of the page before
    _parsing = true;
    _js.set_ready_state(nullptr, "loading");
    // The initial paint could not notify the newly attached runtime.
    _layout_notified = false;
    sync_js_visual_viewport();
    collect_media_elements(false);

    auto try_flush_initial_nav = [&]() -> bool {
        if (!has_pending_navigation()) return false;
        _js.set_bootstrap_gc_mode(false);
        if (_pending_nav_depth >= kMaxInitialNavHops) return true; // the next step of the page goes there, this load is over
        ++_pending_nav_depth;
        struct DepthGuard {
            int& d;
            ~DepthGuard() { --d; }
        } guard{_pending_nav_depth};
        return flush_pending_navigation();
    };

    _js.set_bootstrap_gc_mode(true);
    if (_parser) run_markup(more);
    run_scripts(_doc->root.get());
    if (is_cancelled()) { _js.set_bootstrap_gc_mode(false); return false; }
    if (try_flush_initial_nav()) return true;
    load_iframes(false); // a frame loads in a task of its own, after the scripts above it
    drain_async_fetches();
    if (try_flush_initial_nav()) return true;
    end_parsing();
    if (try_flush_initial_nav()) return true;
    _js.page_step("domContentLoadedEventStart");
    _js.dispatch_event(_doc->root.get(), "DOMContentLoaded");
    _js.page_step("domContentLoadedEventEnd");
    if (try_flush_initial_nav()) return true;
    {
        const int64_t dcl_deadline = mono_ms() + 2000;
        pass_load_time(50.0, load_tick_budget_ms());
        if (try_flush_initial_nav()) return true;
        drain_async_fetches();
        if (mono_ms() < dcl_deadline && !is_cancelled()) run_scripts(_doc->root.get());
        if (try_flush_initial_nav()) return true;
    }
    if (is_cancelled()) { _js.set_bootstrap_gc_mode(false); return false; }
    if (sync_stylesheets()) _doc->mark_dirty();
    apply_autofocus();
    if (_on_progress && in_front() && (_doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint)) {
        update();
        report_progress(0.75f, true);
    }

    _load_event_pending = true;

    // Pump timers, async fetches, dynamic scripts, and stylesheets so SPAs hydrate.
    // In interactive threaded mode (_on_progress set), run a single brief settle step and
    // let the background Engine Thread's 60 FPS loop pump subsequent timers & remote iframes
    // progressively without stalling navigation completion.
    if (_on_progress) {
        pass_load_time(50.0);
        if (try_flush_initial_nav()) return true;
        drain_async_fetches();
        if (!is_cancelled()) run_scripts(_doc->root.get());
        if (try_flush_initial_nav()) return true;
        if (!has_pending_navigation() && _meta_refresh.valid && _pending_nav_depth < kMaxInitialNavHops) {
            _pending_nav = {};
            _pending_nav.kind = PendingNavigation::Kind::Get;
            _pending_nav.url = _meta_refresh;
            _pending_nav.push_history = false;
            if (try_flush_initial_nav()) return true;
        }
        _js.set_bootstrap_gc_mode(false);
        if (sync_stylesheets()) _doc->mark_dirty();
        collect_media_elements(true);
        if (!_layout || !_layout_notified || _doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint || _dirty_chrome) {
            update();
        }
        _pending_interactive_iframes = _doc->_has_iframes;
        finish_document_load(); // else a later tick does it
        if (try_flush_initial_nav()) return true;
        finish_initial_load();
        _last_load_ms = mono_ms() - _load_start_ms;
        _browser.record_history(_current_url, _doc ? _doc->title() : std::string());
        log_console("[load] " + _current_url.str() + " (" + std::to_string(_last_load_ms) + " ms)");
        sync_js_console();
        if (_find_open && !_find_query.empty()) update_find_matches(false);
        report_progress(1.0f, true);
        return true;
    }

    // What delays the load event: the images of the first layout, frames, and what their scripts start
    collect_media_elements(true);
    if (!_layout || !_layout_notified || _doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint) update();
    if (try_flush_initial_nav()) return true;
    load_iframes(true);
    if (try_flush_initial_nav()) return true;
    for (const int64_t end = mono_ms() + kLoadEventWaitMs;;) {
        drain_async_fetches();
        run_page_scripts(end - mono_ms());
        run_frame_scripts(end);
        if (try_flush_initial_nav()) return true;
        if (std::exchange(_pending_interactive_iframes, false)) load_iframes(true); // a script has sent a frame elsewhere
        if (try_flush_initial_nav()) return true;
        finish_document_load();
        if (try_flush_initial_nav()) return true;
        if (!_load_event_pending || mono_ms() >= end || is_cancelled()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        run_timers(0.0, kLoadTickMs);
        if (try_flush_initial_nav()) return true;
    }

    // All steps from here on share it: some requests never end, and pages repeat them
    struct FetchPatience {
        JsEngine& js;
        explicit FetchPatience(JsEngine& j) : js(j) { js.set_fetch_patience(kLoadFetchPatienceMs); }
        ~FetchPatience() { js.set_fetch_patience(std::numeric_limits<double>::infinity()); }
    } const patience(_js);

    static constexpr double kSettleSteps[] = { 100.0, 200.0, 1050.0 };
    const int64_t settle_deadline = mono_ms() + 6000;
    for (double step_ms : kSettleSteps) {
        if (mono_ms() >= settle_deadline || is_cancelled()) break;
        if (!_js.has_pending_work() && !_http.has_pending_async() &&
            !_doc->needs_style_recompute() && !_doc->dirty_layout) {
            break;
        }
        pass_load_time(step_ms);
        if (try_flush_initial_nav()) return true;
        drain_async_fetches();
        if (mono_ms() < settle_deadline && !is_cancelled()) {
            run_scripts(_doc->root.get());
            run_frame_scripts(settle_deadline);
            await_fetches(settle_deadline - mono_ms());
        }
        if (try_flush_initial_nav()) return true;
        if (sync_stylesheets()) _doc->mark_dirty();
    }
    _js.set_bootstrap_gc_mode(false);

    collect_media_elements(true);
    if (!_layout || !_layout_notified || _doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint || _dirty_chrome) {
        update();
    }

    // Post-layout settle pass: update() triggers IntersectionObserver/ResizeObserver via
    // run_observers(); pump resulting timers/debouncers BEFORE slow remote
    // iframes run so main-document UI (e.g. Polymer dom-if/consent modals) always settles.
    {
        if (_js.has_pending_work() || _http.has_pending_async() ||
            _doc->needs_style_recompute() || _doc->dirty_layout) {
            pass_load_time(50.0);
            if (try_flush_initial_nav()) return true;
            drain_async_fetches();
            if (initial_load_elapsed_ms() < kInitialLoadScriptBudgetMs + 4000) {
                run_scripts(_doc->root.get());
                run_frame_scripts(mono_ms() + 1000);
                await_fetches(1000);
            }
            if (try_flush_initial_nav()) return true;
            if (sync_stylesheets()) _doc->mark_dirty();
            if (_doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint) {
                collect_media_elements();
                update();
            }
        }
    }

    load_iframes(true);
    if (try_flush_initial_nav()) return true;

    // Pump animation frames, timers, and dynamically injected scripts/stylesheets triggered by
    // post-layout observers, `new Image()` onload handlers, or first-party iframe postMessage
    // handshakes (e.g. player/auth bridges that trigger deferred SPA bundle loading).
    static constexpr double kPostIframeSteps[] = { 50.0, 100.0, 200.0, 16.0, 16.0 };
    const int64_t raf_deadline = mono_ms() + 3500;
    for (double step_ms : kPostIframeSteps) {
        if (mono_ms() >= raf_deadline || is_cancelled()) break;
        if (!_js.has_pending_work() && !_http.has_pending_async() &&
            !_doc->needs_style_recompute() && !_doc->dirty_layout && !_doc->dirty_paint) {
            break;
        }
        pass_load_time(step_ms);
        if (try_flush_initial_nav()) return true;
        drain_async_fetches();
        if (mono_ms() < raf_deadline && initial_load_elapsed_ms() < kInitialLoadScriptBudgetMs + 4000) {
            run_scripts(_doc->root.get());
            await_fetches(raf_deadline - mono_ms());
        }
        if (try_flush_initial_nav()) return true;
        if (sync_stylesheets()) _doc->mark_dirty();
        if (_doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint) {
            update();
        }
    }
    if (!has_pending_navigation() && _meta_refresh.valid && _pending_nav_depth < kMaxInitialNavHops) {
        _pending_nav = {};
        _pending_nav.kind = PendingNavigation::Kind::Get;
        _pending_nav.url = _meta_refresh;
        _pending_nav.push_history = false;
        if (try_flush_initial_nav()) return true;
    }
    finish_initial_load();
    _last_load_ms = mono_ms() - _load_start_ms;
    _browser.record_history(_current_url, _doc ? _doc->title() : std::string());
    log_console("[load] " + _current_url.str() + " (" + std::to_string(_last_load_ms) + " ms)");
    sync_js_console();
    if (_find_open && !_find_query.empty()) update_find_matches(false);
    return true;
}

// Headless ticks wait for fetch(), which must not hold up what the load event waits for
int64_t Page::load_tick_budget_ms() const {
    return _headless ? kLoadTickMs : std::clamp<int64_t>(initial_load_remaining_ms(), 100, 1500);
}

bool Page::load_event_delayed() const {
    const auto open = [](const auto& parser) { return parser && parser->opened(); }; // until document.close()
    return std::any_of(_pending_scripts.begin(), _pending_scripts.end(), [](const PendingScript& s) { return !s.frame; }) || _pending_interactive_iframes || open(_parser) ||
           std::any_of(_iframes.begin(), _iframes.end(), [&](const auto& kv) { return kv.second.load_waits || open(kv.second.parser); }) ||
           std::any_of(_pending_async_images.begin(), _pending_async_images.end(), [](const auto& kv) { return kv.second.delays_load; });
}

// HTML 13.2.7: the document is interactive before the scripts with defer run
void Page::end_parsing() {
    if (_parser || !std::exchange(_parsing, false)) return;
    _js.set_ready_state(nullptr, "interactive");
    _js.page_step("domInteractive");
    _js.dispatch_event(_doc->root.get(), "readystatechange");
}

// The document is complete once nothing delays its load event any more
void Page::finish_document_load() {
    start_loose_images();
    finish_frames();
    if (!_load_event_pending || load_event_delayed()) return;
    if (fire_image_events() && (load_event_delayed() || has_pending_navigation())) return; // the pictures tell first
    _load_event_pending = false;
    _js.set_ready_state(nullptr, "complete");
    _js.page_step("domComplete");
    _js.dispatch_event(_doc->root.get(), "readystatechange");
    if (has_pending_navigation()) return;
    _js.page_step("loadEventStart");
    _js.dispatch_window_event("load");
    _js.page_step("loadEventEnd");
    _js.dispatch_window_event("pageshow");
    _loaded = true;
    print_loaded(0);
}

void Page::collect_resources(Node* root) {
    if (!root) return;
    // Resolve stylesheets & same-origin <include-fragment> elements before scripts run;
    // visible <img>/<video poster>/background-image assets are fetched after styles are computed
    // so display:none subtrees (e.g. mega-menus) never starve visible page media.
    sync_stylesheets();

    std::vector<std::pair<NodeRef, Url>> fragment_reqs;
    walk_nodes(root, false, [&](Node* node) {
        if (node->is_element()) {
            if (node->tag == "noscript" || node->tag == "template") return false;
            if (node->tag == "include-fragment" && node->has_attr("src") && fragment_reqs.size() < 4) {
                Url fu = Url::resolve(base_url(), node->attr("src"));
                if (is_url_allowed_from(_current_url, fu) && fu.host == _current_url.host && !is_tracker_host(fu.host))
                    fragment_reqs.emplace_back(node, fu);
            }
        }
        return true;
    });

    if (!fragment_reqs.empty() && (_initial_load_done || initial_load_elapsed_ms() < kInitialLoadTotalBudgetMs)) {
        std::vector<HttpRequest> freqs;
        for (const auto& fr : fragment_reqs) {
            freqs.push_back(page_request(fr.second, RequestDestination::Empty, RequestMode::SameOrigin));
            freqs.back().xhr = true;
        }
        auto fres = fetch_resources(freqs, 4);
        for (const auto& fr : fragment_reqs) {
            auto it = fres.find(fr.second.str());
            if (it == fres.end() || !it->second || !it->second->ok() || it->second->body.empty()) continue;
            const std::string body_txt = decode_text(bytes_of(*it->second), Encoding::Utf8);
            std::string_view head_trim = trim_view(body_txt);
            // Defensive guard: never splice a full HTML document (e.g. redirect/fallback page) inside a fragment host
            if (ascii_istarts_with(head_trim, "<!doctype") || ascii_istarts_with(head_trim, "<html")) continue;
            if (!fr.first) continue; // an outer fragment replaces the ones nested in it
            auto fbody = _doc->create_element("body");
            parse_html_fragment(*_doc, fbody.get(), body_txt);
            if (fbody->children.empty()) continue;
            fr.first->clear_children();
            fr.first->insert_children_before(0, fbody->take_children());
        }
        _js.tree_changed_by_host();
    }
}

void Page::preload_html_subresources(std::string_view html) {
    preload_html_subresources(html, {_current_url, _current_url, _current_url, csp_of(0u), client_referrer_policy(0u)});
}

void Page::preload_html_subresources(std::string_view html, MarkupScope scope) {
    // Speculative HTML preload scanner: extracts <base href>, skips comments and raw-text
    // elements (<script>, <style>, <template>, <noscript>), triggers DNS/preconnect resource
    // hints, and prefetches critical stylesheets, scripts, and above-the-fold images directly
    // into HttpClient's cache/inflight table without leaving orphaned async completions.
    constexpr size_t kMaxPreload = 128;
    constexpr size_t kMaxPreloadImages = 8;
    constexpr size_t kMaxPreconnect = 8;
    constexpr size_t kMaxDnsPrefetch = 12;
    constexpr size_t kMaxScanBytes = 4u * 1024u * 1024u;

    DocumentCsp& csp = scope.csp;
    ReferrerPolicy referrer_policy = scope.referrer_policy;

    const size_t scan_limit = std::min(html.size(), kMaxScanBytes);

    auto find_tag_end = [&](size_t start) -> size_t {
        size_t i = start;
        char quote = 0;
        while (i < scan_limit) {
            char c = html[i];
            if (quote) {
                if (c == quote) quote = 0;
            } else {
                if (c == '"' || c == '\'') quote = c;
                else if (c == '>') return i;
            }
            ++i;
        }
        return std::string_view::npos;
    };

    auto find_close_tag_icase = [&](size_t start, std::string_view tag_name) -> size_t {
        size_t p = start;
        const size_t tlen = tag_name.size();
        while (p < scan_limit) {
            size_t lt = html.find('<', p);
            if (lt == std::string_view::npos || lt >= scan_limit) return scan_limit;
            if (lt + 2 + tlen <= scan_limit && html[lt + 1] == '/') {
                std::string_view cand = html.substr(lt + 2, tlen);
                if (ascii_ieq(cand, tag_name)) {
                    size_t after = lt + 2 + tlen;
                    if (after >= scan_limit || is_ascii_space(html[after]) || html[after] == '>' || html[after] == '/') {
                        size_t gt = html.find('>', after);
                        return (gt == std::string_view::npos || gt >= scan_limit) ? scan_limit : (gt + 1);
                    }
                }
            }
            p = lt + 1;
        }
        return scan_limit;
    };

    auto extract_attr = [](std::string_view tag, std::string_view name, bool* out_present = nullptr) -> std::string_view {
        if (out_present) *out_present = false;
        size_t i = 0;
        while (i < tag.size()) {
            while (i < tag.size() && (is_ascii_space(tag[i]) || tag[i] == '/')) ++i;
            if (i >= tag.size()) break;
            size_t ks = i;
            while (i < tag.size() && !is_ascii_space(tag[i]) && tag[i] != '=' && tag[i] != '/' && tag[i] != '>') ++i;
            std::string_view k = tag.substr(ks, i - ks);
            while (i < tag.size() && is_ascii_space(tag[i])) ++i;
            std::string_view v;
            if (i < tag.size() && tag[i] == '=') {
                ++i;
                while (i < tag.size() && is_ascii_space(tag[i])) ++i;
                if (i < tag.size() && (tag[i] == '"' || tag[i] == '\'')) {
                    char q = tag[i++];
                    size_t vs = i;
                    size_t ve = tag.find(q, i);
                    if (ve == std::string_view::npos) ve = tag.size();
                    v = tag.substr(vs, ve - vs);
                    i = (ve < tag.size()) ? ve + 1 : tag.size();
                } else {
                    size_t vs = i;
                    while (i < tag.size() && !is_ascii_space(tag[i]) && tag[i] != '>') ++i;
                    v = tag.substr(vs, i - vs);
                }
            }
            if (!k.empty() && ascii_ieq(k, name)) {
                if (out_present) *out_present = true;
                return v;
            }
        }
        return {};
    };

    // Pass 0: quick scan inside <head> (first 32 KB) for <base href="..."> so relative URLs resolve accurately.
    Url scan_base = scope.base;
    {
        size_t p = 0;
        const size_t head_limit = std::min<size_t>(scan_limit, 32768u);
        int tmpl_depth = 0;
        while (p < head_limit) {
            size_t lt = html.find('<', p);
            if (lt == std::string_view::npos || lt + 2 >= head_limit) break;
            p = lt + 1;
            if (html[p] == '!' && p + 3 < head_limit && html[p + 1] == '-' && html[p + 2] == '-') {
                size_t ce = html.find("-->", p + 3);
                if (ce == std::string_view::npos) break;
                p = ce + 3;
                continue;
            }
            size_t gt = find_tag_end(p);
            if (gt == std::string_view::npos) break;
            std::string_view inner = html.substr(p, gt - p);
            p = gt + 1;
            if (inner.empty()) continue;
            bool is_close = (inner[0] == '/');
            size_t ns = is_close ? 1 : 0;
            size_t ne = ns;
            while (ne < inner.size() && !is_ascii_space(inner[ne]) && inner[ne] != '/') ++ne;
            std::string_view tname = inner.substr(ns, ne - ns);
            if (is_close) {
                if (ascii_ieq(tname, "template") && tmpl_depth > 0) --tmpl_depth;
                else if (tmpl_depth == 0 && ascii_ieq(tname, "head")) break;
                continue;
            }
            if (ascii_ieq(tname, "template")) {
                if (inner.back() != '/') ++tmpl_depth;
                continue;
            }
            if (tmpl_depth > 0) continue;
            if (ascii_ieq(tname, "script")) { p = find_close_tag_icase(p, "script"); continue; }
            if (ascii_ieq(tname, "style")) { p = find_close_tag_icase(p, "style"); continue; }
            if (ascii_ieq(tname, "noscript")) { p = find_close_tag_icase(p, "noscript"); continue; }
            if (ascii_ieq(tname, "body")) break;
            if (ascii_ieq(tname, "base")) {
                std::string_view href = trim_view(extract_attr(inner.substr(ne), "href"));
                if (!href.empty()) {
                    Url bu = Url::resolve(scope.own, href);
                    if (bu.valid) scan_base = bu;
                }
                break;
            }
        }
    }

    size_t pos = 0;
    size_t queued = 0;
    size_t img_queued = 0;
    size_t preconnect_queued = 0;
    size_t dns_queued = 0;
    int template_depth = 0;
    std::unordered_set<std::string> seen_res;
    std::unordered_set<std::string> seen_preconnect;
    std::unordered_set<std::string> seen_dns;

    auto try_prefetch_url = [&](std::string_view raw_url, RequestDestination dest, bool cors,
                                std::string_view attrs) -> bool {
        raw_url = trim_view(raw_url);
        if (raw_url.empty() || queued >= kMaxPreload) return false;
        if (ascii_istarts_with(raw_url, "data:") || ascii_istarts_with(raw_url, "blob:") ||
            ascii_istarts_with(raw_url, "javascript:")) return false;
        Url u = Url::resolve(scan_base, raw_url);
        if (!u.valid || (u.scheme != "http" && u.scheme != "https")) return false;
        if (!is_url_allowed_from(scope.client, u) || !is_pna_allowed(_current_url, u) || is_tracker_host(u.host)) return false;
        const std::string_view csp_dir = dest == RequestDestination::Script  ? "script-src-elem"
                                         : dest == RequestDestination::Style ? "style-src-elem"
                                         : dest == RequestDestination::Image ? "img-src" : "";
        if (!csp_dir.empty() && !csp.allows(csp_dir, u.str())) return false;
        std::string k = u.str();
        if (!seen_res.insert(k).second) return false;
        const RequestMode mode = cors ? RequestMode::Cors : RequestMode::NoCors;
        HttpRequest req = page_request(u, dest, mode, scope.client, referrer_policy_or(extract_attr(attrs, "referrerpolicy"), referrer_policy), 0u);
        req.policy.csp = redirect_csp(csp, dest);
        bool has_crossorigin = false;
        const std::string_view crossorigin = extract_attr(attrs, "crossorigin", &has_crossorigin);
        apply_crossorigin(req.policy, has_crossorigin, crossorigin);
        _http.prefetch(std::move(req));
        ++queued;
        return true;
    };

    while (pos < scan_limit && queued < kMaxPreload) {
        size_t lt = html.find('<', pos);
        if (lt == std::string_view::npos || lt + 2 >= scan_limit) break;
        pos = lt + 1;
        if (html[pos] == '!' && pos + 3 < scan_limit && html[pos + 1] == '-' && html[pos + 2] == '-') {
            size_t ce = html.find("-->", pos + 3);
            if (ce == std::string_view::npos) break;
            pos = ce + 3;
            continue;
        }
        size_t gt = find_tag_end(pos);
        if (gt == std::string_view::npos) break;
        std::string_view inner = html.substr(pos, gt - pos);
        pos = gt + 1;
        if (inner.empty()) continue;

        bool is_close = (inner[0] == '/');
        size_t ns = is_close ? 1 : 0;
        size_t ne = ns;
        while (ne < inner.size() && !is_ascii_space(inner[ne]) && inner[ne] != '/') ++ne;
        std::string_view tname = inner.substr(ns, ne - ns);
        if (tname.empty()) continue;

        if (is_close) {
            if (ascii_ieq(tname, "template") && template_depth > 0) --template_depth;
            continue;
        }
        if (ascii_ieq(tname, "template")) {
            if (inner.back() != '/') ++template_depth;
            continue;
        }
        if (template_depth > 0) continue;

        if (ascii_ieq(tname, "meta")) { // counts for what comes after it
            const std::string_view rest = inner.substr(ne);
            const std::string content = decode_html_entities(extract_attr(rest, "content"));
            if (ascii_ieq(extract_attr(rest, "http-equiv"), "content-security-policy")) csp.append(content);
            else if (ReferrerPolicy found{}; ascii_ieq(extract_attr(rest, "name"), "referrer") && parse_referrer_policy(content, found)) referrer_policy = found;
            continue;
        }
        if (ascii_ieq(tname, "style")) {
            pos = find_close_tag_icase(pos, "style");
            continue;
        }
        if (ascii_ieq(tname, "noscript")) {
            pos = find_close_tag_icase(pos, "noscript");
            continue;
        }
        if (ascii_ieq(tname, "script")) {
            std::string_view rest = inner.substr(ne);
            bool has_nomodule = false;
            extract_attr(rest, "nomodule", &has_nomodule);
            if (!has_nomodule) {
                std::string_view type = trim_view(extract_attr(rest, "type"));
                const bool is_js = type.empty() || ascii_ieq(type, "module") || is_js_mime_type(type);
                if (is_js) {
                    std::string_view src = extract_attr(rest, "src");
                    if (!src.empty())
                        try_prefetch_url(src, RequestDestination::Script, ascii_ieq(type, "module"), rest);
                }
            }
            pos = find_close_tag_icase(pos, "script");
            continue;
        }
        if (ascii_ieq(tname, "link")) {
            std::string_view rest = inner.substr(ne);
            std::string_view rel = extract_attr(rest, "rel");
            std::string_view href = trim_view(extract_attr(rest, "href"));
            if (rel.empty() || href.empty()) continue;
            bool is_preconnect = false;
            bool is_dns_prefetch = false;
            bool is_subresource = false;
            for (auto tok : split_ws(rel)) {
                if (ascii_ieq(tok, "preconnect")) is_preconnect = true;
                else if (ascii_ieq(tok, "dns-prefetch")) is_dns_prefetch = true;
                else if (ascii_ieq(tok, "stylesheet")) is_subresource = true;
                else if (ascii_ieq(tok, "modulepreload")) is_subresource = true;
                else if (ascii_ieq(tok, "preload")) is_subresource = true;
            }
            if (is_preconnect || is_dns_prefetch) {
                Url u = Url::resolve(scan_base, href);
                if (u.valid && (u.scheme == "http" || u.scheme == "https") &&
                    is_pna_allowed(_current_url, u) && !u.host.empty() && !is_tracker_host(u.host)) {
                    if (is_dns_prefetch && dns_queued < kMaxDnsPrefetch) {
                        if (seen_dns.insert(ascii_lower(u.host)).second) {
                            _http.all().prefetch_dns(u.host);
                            ++dns_queued;
                        }
                    }
                    if (is_preconnect && preconnect_queued < kMaxPreconnect) {
                        std::string origin = u.scheme + "://" + ascii_lower(u.host) +
                                             (u.port ? (":" + std::to_string(u.port)) : "");
                        if (seen_preconnect.insert(origin).second) {
                            _http.preconnect(origin);
                            ++preconnect_queued;
                        }
                    }
                }
            }
            if (is_subresource) {
                const std::string_view as = trim_view(extract_attr(rest, "as"));
                bool module = false;
                for (auto tok : split_ws(rel)) module = module || ascii_ieq(tok, "modulepreload");
                const bool font = ascii_ieq(as, "font");
                RequestDestination dest = RequestDestination::Empty;
                if (module || ascii_ieq(as, "script")) dest = RequestDestination::Script;
                else if (font) dest = RequestDestination::Font;
                else if (ascii_ieq(as, "image")) dest = RequestDestination::Image;
                else if (as.empty() || ascii_ieq(as, "style")) dest = RequestDestination::Style;
                try_prefetch_url(href, dest, module || font, rest);
            }
            continue;
        }
        if (ascii_ieq(tname, "img") && img_queued < kMaxPreloadImages) {
            std::string_view rest = inner.substr(ne);
            std::string_view loading = trim_view(extract_attr(rest, "loading"));
            if (ascii_ieq(loading, "lazy")) continue;
            std::string_view src = extract_attr(rest, "src");
            if (!src.empty() && try_prefetch_url(src, RequestDestination::Image, false, rest)) {
                ++img_queued;
            }
        }
    }
}

bool& Page::compares_layouts() {
    static bool on = std::getenv("BRWSR_COMPARE_LAYOUT") != nullptr;
    return on;
}

void Page::note_difference(const LayoutBox& whole, const LayoutBox& kept) {
    const std::string found = layout_difference(whole, kept);
    if (found.empty()) return;
    ++_layout_stats.differences;
    std::fprintf(stderr, "layout differs at %s\n", found.c_str());
}

std::unique_ptr<LayoutBox> Page::make_layout(Document& doc, const StyleMap& styles, const ImageCache& images, float w, float h, std::unique_ptr<LayoutBox> last) {
    // Both from here: a page that is too deep for the stack ends where that does
    const auto whole = compares_layouts() ? compute_layout(doc, styles, _fonts, images, w, h, nullptr, true) : nullptr;
    auto root = compute_layout(doc, styles, _fonts, images, w, h, last.get());
    if (whole && root) note_difference(*whole, *root);
    doc.layout_round += 2;
    ++_layout_stats.layouts;
    _has_active_animations |= _scroll_driven; // the ranges may be others now
    if (root) _layout_stats.elements += root->laid_out;
    return root;
}

void Page::layout_page() {
    _doc->skips_far = _doc->has_auto_content;
    _doc->page_x = _scroll_x;
    _doc->page_y = _scroll_y;
    const uint64_t fonts = _fonts.state();
    const bool keeps = !_doc->dirty_layout.all() && !_doc->skips_far && _doc->containers.empty() && fonts == _layout_fonts;
    _layout_fonts = fonts;
    std::unique_ptr<LayoutBox> last = keeps ? std::move(_layout) : nullptr;
    do {
        _layout = make_layout(*_doc, _styles, _images, _layout_w, _layout_h, std::move(last));
        // Every round settles one more level of nested containers
        for (size_t round = 0; _layout && update_containers(*_doc, *_layout, _fresh_containers) && round <= _doc->containers.size(); ++round) {
            recompute_styles();
            _layout = make_layout(*_doc, _styles, _images, _layout_w, _layout_h);
        }
    } while (show_near_content());
    if (snap_after_layout()) _layout = make_layout(*_doc, _styles, _images, _layout_w, _layout_h);
    _fresh_containers = false;
    _marked_svgs.clear();
    _svg_users = nullptr;
    _js.layout_changed();
}

void Page::layout_frame(Document& doc, IframeState& st, const MediaEnv& env) {
    doc.page_y = st.scroll_y;
    st.layout = make_layout(doc, st.styles, st.images, env.vw, env.vh);
    bool fresh = false;
    for (size_t round = 0; st.layout && update_containers(doc, *st.layout, fresh) && round <= doc.containers.size(); ++round) {
        restyle_frame(doc, st, env, fresh);
        st.layout = make_layout(doc, st.styles, st.images, env.vw, env.vh);
    }
    _js.layout_changed();
}

// What was near the window once stays laid out
bool Page::show_near_content() {
    if (!_doc || !_doc->skips_far || !_layout || !_layout->box_index) return false;
    _last_near_check_y = _scroll_y;
    const float vis_h = std::max(1.0f, (static_cast<float>(_h) - chrome_height()) / std::max(0.1f, _zoom)), margin = std::max(vis_h * 1.5f, 600.0f);
    bool more = false;
    for (const auto& [n, box] : *_layout->box_index) {
        if (box->style->content_visibility != ContentVisibility::Auto || n->near_view) continue;
        Rect r;
        if (!_layout->screen_rect(n, r)) continue;
        float sx = _scroll_x, sy = _scroll_y;
        scrolled_by(*_layout, _styles, n, sx, sy);
        if (r.y - sy > vis_h + margin || r.y + r.h - sy < -margin) continue;
        more = n->near_view = true;
    }
    return more;
}

void Page::show_content_of(const Node& n) {
    if (!_doc || !_doc->skips_far || n.owner_doc != _doc.get()) return;
    for (const Node* p = n.parent ? n.parent : n.shadow_host; p; p = p->parent ? p->parent : p->shadow_host) {
        if (p->near_view || p->asked_view) continue;
        const auto st = _styles.find(p);
        if (st == _styles.end() || st->second.content_visibility != ContentVisibility::Auto) continue;
        p->asked_view = true;
        _doc->dirty_layout = true;
    }
}

void Page::view_moved() {
    if (_has_deferred_lazy_images && !_headless && _layout && std::fabs(_scroll_y - _last_lazy_check_scroll_y) >= 150.0f) collect_visible_images();
    if (_doc && _doc->anchored_to_page && (_doc->page_x != _scroll_x || _doc->page_y != _scroll_y)) _doc->dirty_layout = true;
    if (!_doc || !_doc->skips_far || _doc->dirty_layout || std::fabs(_scroll_y - _last_near_check_y) < 150.0f || layout_has_dead_nodes()) return;
    if (show_near_content()) _doc->dirty_layout = true;
}

// Brings style and layout up to date if, and only if, something changed
void Page::flush_layout() {
    if (_in_layout_query || !_doc) return;
    if (!_doc->needs_style_recompute() && !_doc->dirty_layout && _layout) return;
    _in_layout_query = true;
    if (_doc->needs_style_recompute() || _styles.empty()) {
        recompute_styles();
    }
    if (_doc->dirty_layout || !_layout) {
        layout_page();
        _content_w = _layout ? std::max(_layout->border_box.w, _layout->scroll_w) : _layout_w;
        _content_h = _layout ? std::max(_layout->border_box.h, _layout->scroll_h) : _layout_h;
        // Cut short with a script below on the stack: update() lays out again with all of the stack
        _retry_truncated_layout = _layout && _layout->truncated;
        _doc->dirty_layout = false;
        _doc->dirty_paint = true;
        _layout_notified = false;
        _layout_node_died = false;
        request_wanted_fonts();
    }
    _in_layout_query = false;
}

void Page::report_truncated_layout(const LayoutBox* root) {
    if (!root || !root->truncated || _truncated_layout_reported) return;
    _truncated_layout_reported = true;
    log_console("[warning] Elements are nested too deeply: the innermost ones are not displayed");
}

Node* Page::hit_node(float doc_x, float doc_y) {
    if (layout_has_dead_nodes()) flush_layout();
    const Node* hit = _layout ? _layout->hit_test(doc_x, doc_y, _scroll_x, _scroll_y, nullptr, &_inside_svg) : nullptr;
    if (hit && !hit->connected) {
        // Removed since the last layout, but still alive
        flush_layout();
        hit = _layout ? _layout->hit_test(doc_x, doc_y, _scroll_x, _scroll_y, nullptr, &_inside_svg) : nullptr;
    }
    return const_cast<Node*>(hit);
}

namespace {

Rect common_part(const Rect& a, const Rect& b) {
    const float x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - x), std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - y)};
}

// Where the user can scroll to; a width or height of 0: not that way
Rect user_range(const LayoutBox& lb) {
    Rect r = lb.scroll_range();
    const auto allowed = [](Overflow o) { return o == Overflow::Auto || o == Overflow::Scroll; };
    if (!allowed(lb.style->overflow_x)) r.w = 0.0f;
    if (!allowed(lb.style->overflow_y)) r.h = 0.0f;
    return r;
}

} // namespace

float Page::IframeState::max_scroll_y() const {
    return layout ? std::max(0.0f, std::max(layout->border_box.h, layout->scroll_h) - static_cast<float>(height)) : 0.0f;
}

float Page::user_scroll_range(const Node& frame, const IframeState& st) const {
    if (!st.layout || !frame.iframe_doc || ascii_ieq(trim_view(frame.attr("scrolling")), "no")) return 0.0f;
    for (const Node* n : {static_cast<const Node*>(frame.iframe_doc->document_element()), static_cast<const Node*>(frame.iframe_doc->body())}) {
        auto it = n ? st.styles.find(n) : st.styles.end();
        if (it != st.styles.end() && (it->second.overflow_y == Overflow::Hidden || it->second.overflow_y == Overflow::Clip)) return 0.0f;
    }
    return st.max_scroll_y() > 1.0f ? st.max_scroll_y() : 0.0f;
}

void Page::rebuild_scrollable_regions() {
    auto regs = std::make_shared<std::vector<ScrollableRegion>>();
    // One for the wheel, one for touch
    struct Blocking {
        std::vector<Node*> found;
        std::unordered_set<const Node*> listening, seen;
        BlockingRegions regions;
    };
    Blocking kinds[2];
    kinds[0].regions.page = _js.blocking_listeners("wheel", kinds[0].found);
    for (const char* type : {"touchstart", "touchmove"}) kinds[1].regions.page |= _js.blocking_listeners(type, kinds[1].found);
    for (Blocking& k : kinds) {
        k.listening.insert(k.found.begin(), k.found.end());
        for (const Node* n : k.found)
            k.regions.page |= _doc && (n == _doc->root.get() || n == _doc->document_element() || n == _doc->body());
    }

    struct Around {
        float x = 0.0f, y = 0.0f;   // moves into the page
        const Rect* clip = nullptr; // what a frame shows
        bool listening[2] = {};     // an ancestor has a listener
        bool moving = false;        // an ancestor is not where its box says: fixed, sticky or transformed
    };
    const auto listens = [&](const Node* n, size_t kind) {
        Blocking& k = kinds[kind];
        if (k.listening.contains(n)) return k.seen.insert(n), true;
        if (n->is_root_or_body()) return false;
        return kind ? n->has_attr("ontouchstart") || n->has_attr("ontouchmove") : n->has_attr("onwheel");
    };
    const auto on_page = [](Rect r, const Around& at) {
        r.x += at.x;
        r.y += at.y;
        return at.clip ? common_part(r, *at.clip) : r;
    };
    // Inner ones first; a frame adds its own, moved to the page and cut to what it shows
    std::function<void(const LayoutBox&, const Around&)> walk = [&](const LayoutBox& lb, const Around& around) {
        const bool element = lb.node && lb.node->is_element();
        Around in = around;
        const bool pinned = lb.is_sticky || lb.style->position == Position::Fixed;
        in.moving |= pinned || (has_3d_context(lb) && Planar(box_matrix(lb)) != Planar());
        for (size_t k = 0; k < std::size(kinds); ++k) {
            BlockingRegions& to = kinds[k].regions;
            in.listening[k] |= element && listens(lb.node, k);
            if (in.listening[k] && (pinned || (!around.listening[k] && in.moving))) to.page = true;
            if (in.listening[k] && !around.listening[k]) to.rects.push_back(on_page(lb.visual_bounds, around));
        }
        const Node* last = lb.node;
        for (const auto& run : lb.inline_runs) { // inline elements have no box
            for (const Node* n = run.node == last ? nullptr : run.node; n && n != lb.node; n = n->parent ? n->parent : n->shadow_host)
                for (size_t k = 0; k < std::size(kinds) && n->is_element(); ++k)
                    if (listens(n, k) && !in.listening[k]) kinds[k].regions.rects.push_back(on_page(run.rect, around));
            last = run.node;
        }
        for (const auto& ch : lb.children)
            if (ch) walk(*ch, in);
        if (!element || lb.node->is_root_or_body()) return;
        const auto add = [&](const Rect& box, const Rect& range, float x, float y) {
            const Rect r = on_page(box, around);
            const ScrollStyle* s = lb.style->scroll.get();
            if ((range.w > 0.0f || range.h > 0.0f) && !r.empty())
                regs->push_back({r, range.w > 0.0f, range.h > 0.0f, x - range.x, y - range.y, range.w, range.h, s && s->over_x != Overscroll::Auto, s && s->over_y != Overscroll::Auto});
        };
        if (lb.node->tag == "iframe") {
            const auto it = _iframes.find(lb.node->id);
            const Document* doc = lb.node->iframe_doc.get();
            // Its boxes may name dead nodes until render_dirty_iframes() makes new ones, which calls this again
            if (it == _iframes.end() || !it->second.layout || !doc || doc->dirty_layout || doc->needs_style_recompute()) return;
            const IframeState& st = it->second;
            const Rect shown = on_page(lb.content_box, around);
            for (const Node* n : {static_cast<const Node*>(doc->root.get()), static_cast<const Node*>(doc->document_element()), static_cast<const Node*>(doc->body())}) {
                for (Blocking& k : kinds) {
                    if (!n || !k.listening.contains(n)) continue;
                    if (k.seen.insert(n).second) k.regions.rects.push_back(shown);
                    k.regions.page |= in.moving;
                }
            }
            walk(*st.layout, {around.x + lb.content_box.x, around.y + lb.content_box.y - st.scroll_y, &shown, {}, in.moving});
            add(lb.content_box, {0.0f, 0.0f, 0.0f, user_scroll_range(*lb.node, st)}, 0.0f, st.scroll_y);
            return;
        }
        add(lb.border_box, user_range(lb), lb.scroll_left, lb.scroll_top);
    };
    if (_layout) walk(*_layout, {});
    const auto finish = [&](Blocking& k, std::shared_ptr<const BlockingRegions>& out) {
        for (const Node* n : k.found) {
            if (k.seen.contains(n)) continue;
            // No box of its own, but its content may have one (display: contents)
            const IframeState* fr = frame_of(n);
            const StyleMap& styles = fr ? fr->styles : _styles;
            bool hidden = !fr && n->owner_doc != _doc.get();
            for (const Node* up = n; up && !hidden; up = up->parent ? up->parent : up->shadow_host) {
                const auto it = styles.find(up);
                hidden = it != styles.end() && it->second.display == Display::None;
            }
            if (!hidden) k.regions.page = true;
        }
        if (!k.regions.page && k.regions.rects.empty()) out.reset();
        else if (!out || *out != k.regions) out = std::make_shared<BlockingRegions>(std::move(k.regions));
    };
    finish(kinds[0], _wheel_blocking);
    finish(kinds[1], _touch_blocking);
    _scrollable_regions_snap = std::move(regs);
    _regions_listeners = _js.scroll_listeners_version();
    _regions_dirty = false;
}

bool Page::scroll_at(float doc_x, float doc_y, float dx, float dy) {
    return scroll_from(hit_test_page(doc_x, doc_y), dx, dy, 0.5f);
}

bool Page::scroll_from(Node* cur, float dx, float dy, float least) {
    while (cur && _layout && _doc) {
        Node* element = nullptr;
        frame_of(cur, &element);
        if (cur->is_element() && !cur->is_root_or_body()) {
            float x = 0.0f, y = 0.0f;
            if (const LayoutBox* lb = box_of(cur, x, y)) {
                const Rect range = user_range(*lb);
                const float left = range.w > 0.0f ? std::clamp(cur->scroll_left + dx, range.x, range.x + range.w) : cur->scroll_left;
                const float top = range.h > 0.0f ? std::clamp(cur->scroll_top + dy, range.y, range.y + range.h) : cur->scroll_top;
                if (std::fabs(top - cur->scroll_top) > least || std::fabs(left - cur->scroll_left) > least) {
                    stop_smooth_scroll(cur);
                    set_scroll_position(*cur, nullptr, left, top, _headless);
                    return true;
                }
                if (const ScrollStyle* s = lb->style->scroll.get(); s && (range.w > 0.0f || range.h > 0.0f) &&
                    ((dx != 0.0f && s->over_x != Overscroll::Auto) || (dy != 0.0f && s->over_y != Overscroll::Auto))) return true;
            }
        }
        if (cur->parent || !element) {
            cur = cur->parent;
            continue;
        }
        // The top of a frame's document: the frame itself, then what is around it
        IframeState& st = _iframes[element->id];
        const float range = user_scroll_range(*element, st);
        const float to = range > 0.0f ? std::clamp(st.scroll_y + dy, 0.0f, range) : st.scroll_y;
        if (std::fabs(to - st.scroll_y) > least) {
            stop_smooth_scroll(element->iframe_doc->root.get());
            st.scroll_y = to;
            if (element->iframe_doc->anchored_to_page) element->iframe_doc->dirty_layout = true;
            element->iframe_doc->dirty_paint = true;
            return true;
        }
        cur = element;
    }
    return false;
}

void Page::sync_scroll_regions() {
    if (!_regions_dirty && _js.scroll_listeners_version() == _regions_listeners) return;
    // With a layout to come, the boxes may name dead nodes: update() makes new regions then
    if (_layout && _doc && !_layout_node_died && !_doc->dirty_layout && !_doc->needs_style_recompute()) rebuild_scrollable_regions();
}

bool Page::send_wheel(const InputEvent& ev, bool cancelable) {
    if (!_doc || ev.y < static_cast<int>(chrome_height())) return true;
    const float z = std::max(0.1f, _zoom), scale = 96.0f / std::max(0.25f, _zoom);
    const float x = _scroll_x + static_cast<float>(ev.x) / z;
    const float y = _scroll_y + (static_cast<float>(ev.y) - chrome_height()) / z;
    NodeRef hit = hit_test_page(x, y);
    if (!hit) hit = _doc->document_element();
    if (!hit) return true;
    DomWheelEvent we;
    static_cast<DomPointerEvent&>(we) = make_pointer_event(hit, static_cast<float>(ev.x), static_cast<float>(ev.y), x, y, 0, ev.buttons_mask,
                                                           1, "mouse", ev.ctrl, ev.shift, ev.alt, ev.meta, 0, nullptr);
    we.delta_x = static_cast<float>(ev.wheel_x) * scale;
    we.delta_y = -static_cast<float>(ev.wheel_y) * scale;
    we.cancelable = cancelable;
    return _js.dispatch_wheel_event(hit.get(), we);
}

bool Page::scroll_wheel_container(const InputEvent& ev) {
    if (!_layout || !_doc || ev.y < static_cast<int>(chrome_height())) return false;
    const float z = std::max(0.1f, _zoom), scale = 96.0f / std::max(0.25f, _zoom);
    const bool moved = scroll_at(_scroll_x + static_cast<float>(ev.x) / z, _scroll_y + (static_cast<float>(ev.y) - chrome_height()) / z,
                                 static_cast<float>(ev.wheel_x) * scale, -static_cast<float>(ev.wheel_y) * scale);
    if (moved) _dirty_present = true;
    return moved;
}

const ComputedStyle* Page::style_of(const Node& n) const {
    const IframeState* fr = frame_of(&n);
    if (!fr && n.owner_doc != _doc.get()) return nullptr;
    const StyleMap& styles = fr ? fr->styles : _styles;
    const auto it = styles.find(&n);
    return it != styles.end() ? &it->second : nullptr;
}

const LayoutBox* Page::flushed_layout(Node& n, IframeState** frame) {
    if (!n.owner_doc || !_doc) return nullptr;
    flush_layout();
    if (n.owner_doc == _doc.get()) return _layout.get();
    flush_iframe_layout_if_dirty(&n);
    auto* fr = const_cast<IframeState*>(frame_of(&n));
    if (frame) *frame = fr;
    for (const Node* up = containing_frame(n.owner_doc); up; up = containing_frame(up->owner_doc)) { // nothing has a box in a hidden frame
        const LayoutBox* around = layout_around(*up);
        if (around && !around->truncated && !around->find_box(up)) return nullptr;
    }
    return fr ? fr->layout.get() : nullptr;
}

bool Page::box_sizes(Node& n, JsEngine::BoxSizes& out) {
    const LayoutBox* layout = n.connected ? flushed_layout(n) : nullptr;
    const LayoutBox* box = layout ? layout->find_box(&n) : nullptr;
    if (!box || box->inline_fragment) return false;
    const float k = 1.0f / box->style->zoom;
    out = {box->pad_l * k, box->pad_t * k, box->content_box.w * k, box->content_box.h * k, box->border_box.w * k, box->border_box.h * k, box->style->writing_mode != WritingMode::HorizontalTb};
    return true;
}

// Intersection Observer 3.2.7: the target is cut by all that clips it, up to the root
bool Page::intersection(Node& target, Node* root, const JsEngine::RootMargin (&margins)[4], JsEngine::Intersection& out) {
    IframeState* fr = nullptr;
    const LayoutBox* layout = target.connected ? flushed_layout(target, &fr) : nullptr;
    if (!layout || !layout->screen_rect(&target, out.target) || (root && root->owner_doc != target.owner_doc)) return false;
    const float z = std::max(0.1f, _zoom);
    const Rect window{0.0f, 0.0f, static_cast<float>(std::max(1, _w)) / z, std::max(1.0f, static_cast<float>(_h) - chrome_height()) / z};
    const auto port_of = [&](const IframeState* f) { return f ? Rect{0.0f, 0.0f, static_cast<float>(f->width), static_cast<float>(f->height)} : window; };
    const auto in_view = [&](Rect r, const Node* n) { // the layout does not know how far the page or frame is scrolled
        float sx = fr ? 0.0f : _scroll_x, sy = fr ? fr->scroll_y : _scroll_y;
        scrolled_by(*layout, fr ? fr->styles : _styles, n, sx, sy);
        r.x -= sx;
        r.y -= sy;
        return r;
    };
    out.part = out.target = in_view(out.target, &target);
    out.meets = true;
    const auto clip = [&](const Rect& by) { // edges that touch do meet
        Rect& p = out.part;
        const float x0 = std::max(p.x, by.x), y0 = std::max(p.y, by.y), x1 = std::min(p.x + p.w, by.x + by.w), y1 = std::min(p.y + p.h, by.y + by.h);
        out.meets = out.meets && x1 >= x0 && y1 >= y0;
        p = out.meets ? Rect{x0, y0, x1 - x0, y1 - y0} : Rect{};
    };
    const auto at_root = [&](const Rect& port) {
        float m[4];
        for (int i = 0; i < 4; ++i) m[i] = margins[i].percent ? std::trunc((i % 2 ? port.w : port.h) * margins[i].value / 100.0f) : margins[i].value;
        out.root = {port.x - m[3], port.y - m[0], std::max(0.0f, port.w + m[1] + m[3]), std::max(0.0f, port.h + m[0] + m[2])};
        clip(out.root);
    };
    // CSS Overflow 3.3: that of <html>, or else of <body>, is the one of the viewport
    const auto gives_overflow_away = [&](const Node& p) {
        if (p.is_root_element()) return true;
        const ComputedStyle* html = p.is_root_or_body() ? style_of(*p.parent) : nullptr;
        return html && html->overflow_x == Overflow::Visible && html->overflow_y == Overflow::Visible;
    };
    float dx = 0.0f, dy = 0.0f; // from the viewport of the target to that of n
    const Node* n = &target;
    for (;;) {
        const ComputedStyle* st = style_of(*n);
        Position place = st ? st->position : Position::Static;
        for (const Node* p = n; (p = flat_parent(p)) && !p->is_document();) {
            const LayoutBox* box = p->is_element() ? layout->find_box(p) : nullptr;
            if (!box || box->inline_fragment) {
                if (p == root) return false;
                const ComputedStyle* ps = style_of(*p);
                if (place == Position::Absolute && ps && ps->position != Position::Static) place = ps->position;
                continue;
            }
            const bool holds = (place != Position::Fixed && (place != Position::Absolute || box->style->position != Position::Static)) || contains_fixed(p, box->style);
            if (!holds) {
                if (p == root) return false;
                continue;
            }
            Rect r;
            const bool clips = !gives_overflow_away(*p) && visible_part(*box, r);
            if (p == root) {
                at_root(in_view(page_mapping(*box).bounds(clips ? r : box->border_box), p));
                return true;
            }
            if (clips) clip(in_view(page_mapping(*box).bounds(r), p));
            place = box->style->position;
        }
        if (root) {
            if (root != root->owner_doc->root.get()) return false;
            at_root(port_of(fr));
            return true;
        }
        if (!fr) break;
        // On in the document around the frame
        clip(port_of(fr));
        Node* element = nullptr;
        const LayoutBox* box = frame_of(n, &element) && _layout ? _layout->find_box(element) : nullptr;
        if (!box) return false;
        if (client_url(node_document_id(*n)).origin() != _current_url.origin()) out.root_known = false;
        n = element;
        layout = _layout.get();
        fr = nullptr;
        const Rect inner = in_view(box->content_box, n);
        out.part.x += inner.x;
        out.part.y += inner.y;
        dx += inner.x;
        dy += inner.y;
    }
    at_root(window);
    if (out.meets) {
        out.part.x -= dx;
        out.part.y -= dy;
    }
    return true;
}

// CSSOM View: <html>, or <body> in quirks mode. A <body> that scrolls inside of <html> is laid out as the page, too.
Node* Page::scroll_target(Node& n) {
    const Document* doc = n.owner_doc;
    Node* const root = doc ? doc->root.get() : nullptr;
    if (&n == root) return root;
    const Node* const html = doc ? doc->document_element() : nullptr;
    if (&n == html) return doc->quirks ? &n : root;
    if (!html || &n != doc->body()) return &n;
    const ComputedStyle *hs = style_of(*html), *bs = style_of(n);
    const auto scrolls = [](const ComputedStyle* st) { return st && st->overflow_x != Overflow::Visible && st->overflow_x != Overflow::Clip; };
    return doc->quirks || (scrolls(hs) && scrolls(bs)) ? root : &n;
}

bool Page::scroll_metrics(Node& n, JsEngine::ScrollMetrics& out) {
    IframeState* fr = nullptr;
    const LayoutBox* layout = n.connected || (n.owner_doc && &n == n.owner_doc->root.get()) ? flushed_layout(n, &fr) : nullptr;
    if (!layout && !fr) return false;
    Node* const target = scroll_target(n);
    if (!layout && target != n.owner_doc->root.get()) return false;
    if (target == n.owner_doc->root.get()) {
        out.x = fr ? 0.0f : _scroll_x;
        out.y = fr ? fr->scroll_y : _scroll_y;
        out.view_w = fr ? static_cast<float>(fr->width) : _layout_w;
        out.view_h = fr ? static_cast<float>(fr->height) : _layout_h;
        out.width = layout ? std::max({out.view_w, layout->border_box.w, layout->scroll_w}) : out.view_w;
        out.height = layout ? std::max({out.view_h, layout->border_box.h, layout->scroll_h}) : out.view_h;
        return true;
    }
    const LayoutBox* box = layout->find_box(&n);
    if (!box || box->inline_fragment) return false;
    const Rect port = box->padding_box();
    out.left = box->style->border_left;
    out.top = box->style->border_top;
    out.view_w = port.w;
    out.view_h = port.h;
    const bool page = n.is_root_or_body();
    if (!page && box->scroll_w > 0.0f) {
        out.x = box->scroll_left;
        out.y = box->scroll_top;
        out.width = box->scroll_w;
        out.height = box->scroll_h;
        return true;
    }
    Rect all = box->content_extent();
    if (all.empty()) all = port;
    out.width = std::max(port.w, box->scrolls_back_x() ? port.x + port.w - all.x : all.x + all.w - port.x);
    out.height = std::max(port.h, box->scrolls_back_y() ? port.y + port.h - all.y : all.y + all.h - port.y);
    return true;
}

bool Page::offset_from(Node& n, Node* parent, float& x, float& y) {
    if (n.connected) show_content_of(n);
    IframeState* fr = nullptr;
    const LayoutBox* layout = n.connected ? flushed_layout(n, &fr) : nullptr;
    Rect r;
    std::vector<Rect> lines;
    if (const auto st = _styles.find(&n); st != _styles.end() && st->second.display == Display::Contents) return false; // no box
    if (!layout || !layout->node_rect(&n, r, &lines)) return false;
    if (!lines.empty()) r = lines[0]; // CSSOM View 7.1: the first box
    const LayoutBox* outer = parent ? layout->find_box(parent) : nullptr;
    // Transforms do not count, but those that only move are in the boxes; neither does how far a box between the two is scrolled
    const ComputedStyle* own = style_of(n);
    Position place = own ? own->position : Position::Static;
    for (const Node* cur = &n; cur && cur != parent; cur = cur->parent ? cur->parent : cur->shadow_host) {
        const LayoutBox* b = layout->find_box(cur);
        if (!b) continue;
        if (cur != &n && ((place != Position::Fixed && (place != Position::Absolute || b->style->position != Position::Static)) || contains_fixed(cur, b->style))) {
            r.x += b->scroll_left;
            r.y += b->scroll_top;
            place = b->style->position;
        }
        r.x -= b->moved_x;
        r.y -= b->moved_y;
        if (b->is_sticky) r.y += b->sticky.at(fr ? fr->scroll_y : _scroll_y) - b->sticky.orig;
    }
    const Rect from = outer ? outer->padding_box() : Rect{};
    x = r.x - from.x + (outer ? outer->scroll_left : 0.0f);
    y = r.y - from.y + (outer ? outer->scroll_top : 0.0f);
    return true;
}

// CSSOM View 9: a place in the window, in the coordinates of a box from its padding edge
bool Page::point_in(Node& n, float& x, float& y) {
    const Node* shown = &n;
    for (const Node* p = &n; p && p->is_element() && (p == &n || in_svg(p)); p = p->parent) if (p->tag == "svg") shown = p; // its parts have no boxes
    IframeState* fr = nullptr;
    const LayoutBox* layout = n.connected ? flushed_layout(n, &fr) : nullptr;
    const LayoutBox* box = layout ? layout->find_box(shown) : nullptr;
    Rect r;
    if (!layout || (!box && !layout->screen_rect(shown, r))) return false;
    float sx = fr ? 0.0f : _scroll_x, sy = fr ? fr->scroll_y : _scroll_y;
    scrolled_by(*layout, fr ? fr->styles : _styles, shown, sx, sy);
    x += sx;
    y += sy;
    if (box) {
        Planar back;
        if (!page_mapping(*box).invert(back) || !back.map(x, y)) return false;
        r = box->border_box;
    }
    const ComputedStyle* st = style_of(*shown);
    x -= r.x + (st ? st->border_left : 0.0f);
    y -= r.y + (st ? st->border_top : 0.0f);
    return true;
}

void Page::note_scrolled(Node* target, bool ended) {
    if (!target) return;
    _js.scrolled(target, ended);
    const auto it = std::find_if(_scrolling.begin(), _scrolling.end(), [&](const NodeRef& n) { return n.get() == target; });
    if (ended) {
        if (it != _scrolling.end()) _scrolling.erase(it);
        return;
    }
    if (it == _scrolling.end()) _scrolling.emplace_back(target);
    _scroll_quiet_sec = 0.1f;
}

// n is an element or the root node of a document, x and y are in its range
void Page::set_scroll_position(Node& n, IframeState* frame, float x, float y, bool ended) {
    if (&n != n.owner_doc->root.get()) {
        if (n.scroll_left == x && n.scroll_top == y) return;
        n.scroll_left = x;
        n.scroll_top = y;
        n.owner_doc->dirty_layout = n.owner_doc->dirty_paint = true;
        note_scrolled(&n, ended);
    } else if (frame) {
        if (frame->scroll_y == y) return;
        frame->scroll_y = frame->window_scroll_y = y;
        if (n.owner_doc->anchored_to_page) n.owner_doc->dirty_layout = true;
        n.owner_doc->dirty_paint = true;
        Node* element = nullptr;
        frame_of(&n, &element);
        _js.set_frame_scroll(element, y);
        note_scrolled(&n, ended);
    } else {
        if (_scroll_x == x && _scroll_y == y && _target_scroll_x == x && _target_scroll_y == y) return;
        _instant_scroll = ended;
        set_scroll_x(x);
        set_scroll_y(y);
        view_moved();
        _instant_scroll = false;
        _scroll_request_smooth = false;
        _scroll_requests = ++_shared._scroll_requests;
    }
}

void Page::scroll_to(Node& n, float x, float y, JsEngine::ScrollBehavior how) {
    using How = JsEngine::ScrollBehavior;
    IframeState* fr = nullptr;
    const LayoutBox* layout = flushed_layout(n, &fr);
    if (!layout) return;
    Node& target = *scroll_target(n);
    const bool page = &target == n.owner_doc->root.get();
    Rect range;
    const ComputedStyle* st = nullptr;
    JsEngine::ScrollMetrics now;
    if (!scroll_metrics(n, now)) return;
    if (page) {
        if (const Node* html = n.owner_doc->document_element()) st = style_of(*html);
        const float z = std::max(0.1f, _zoom);
        const float vis_w = fr ? now.width : static_cast<float>(std::max(1, _w)) / z; // a frame does not scroll sideways
        const float vis_h = fr ? now.view_h : std::max(1.0f, static_cast<float>(_h) - chrome_height()) / z;
        range = {0.0f, 0.0f, std::max(0.0f, now.width - vis_w), std::max(0.0f, now.height - vis_h)};
    } else {
        const LayoutBox* box = layout->find_box(&target);
        if (!box || box->inline_fragment || target.is_root_or_body()) return;
        range = box->scroll_range();
        st = &*box->style;
    }
    // Whole pixels of the screen, a half goes up
    const auto place = [&](float to, float at, float from, float size) {
        if (std::isnan(to)) return at;
        return std::clamp(std::floor(std::clamp(to, from - 1.0f, from + size + 1.0f) * _dpr + 0.5f) / _dpr, from, from + std::round(size));
    };
    x = place(x, now.x, range.x, range.w);
    y = place(y, now.y, range.y, range.h);
    if (const ScrollStyle* s = st ? st->scroll.get() : nullptr; s && (s->snap_x || s->snap_y)) {
        const LayoutBox* scroller = page ? layout : layout->find_box(&target);
        const Rect port = page ? Rect{0.0f, 0.0f, range.w > 0.0f ? now.width - range.w : now.width, now.height - range.h} : scroller->padding_box();
        if (snap(*scroller, *s, port, range, x, y)) {
            x = place(x, now.x, range.x, range.w);
            y = place(y, now.y, range.y, range.h);
        }
    }
    stop_smooth_scroll(&target);
    const bool smooth = !_headless && (how == How::Smooth || (how == How::Auto && st && st->scroll && st->scroll->smooth));
    if (!smooth) return set_scroll_position(target, fr, x, y, true);
    if (x == now.x && y == now.y) return;
    if (!page || fr) {
        _smooth_scrolls.push_back({NodeRef(&target), x, y});
        return;
    }
    _vel_x = _vel_y = 0.0f;
    _target_scroll_x = x;
    _target_scroll_y = y;
    _scroll_request_smooth = true;
    _scroll_requests = ++_shared._scroll_requests;
    _dirty_present = true;
}

// CSS Scroll Snap 1 6: the nearest position at which the edge or middle of a box meets that of the port
bool Page::snap(const LayoutBox& scroller, const ScrollStyle& how, Rect port, const Rect& range, float& x, float& y) const {
    const auto edge = [&](const Length& l, const ComputedStyle& of, float size) { return l.is_auto() ? 0.0f : l.resolve(size, of.font_size, 16.0f, _layout_w, _layout_h); };
    const float w = port.w, h = port.h, left = edge(how.padding.left, scroller.style, w), top = edge(how.padding.top, scroller.style, h);
    port = {port.x + left, port.y + top, std::max(0.0f, w - left - edge(how.padding.right, scroller.style, w)), std::max(0.0f, h - top - edge(how.padding.bottom, scroller.style, h))};
    struct Axis {
        float from, size, wanted, low, high, best = 0.0f, distance = std::numeric_limits<float>::infinity();
        void meet(float at, float length, SnapAlign align) {
            if (align == SnapAlign::None) return;
            // All of the port may stay inside of a larger box
            const float to = length > size ? std::clamp(std::clamp(wanted, at - from, at + length - from - size), low, high) : std::clamp(at - from + (align == SnapAlign::Start ? 0.0f : align == SnapAlign::End ? length - size : (length - size) * 0.5f), low, high);
            const float way = std::fabs(to - wanted);
            if (way < distance || (way == distance && to < best)) best = to, distance = way;
        }
    };
    Axis ax{port.x, port.w, x, range.x, range.x + range.w}, ay{port.y, port.h, y, range.y, range.y + range.h};
    std::vector<const LayoutBox*> todo{&scroller};
    while (!todo.empty()) {
        const LayoutBox* const b = todo.back();
        todo.pop_back();
        if (b != &scroller) {
            if (const ScrollStyle* s = b->style->scroll.get(); s && (s->snap_block != SnapAlign::None || s->snap_inline != SnapAlign::None)) {
                const Edges& m = s->margin;
                const float l = edge(m.left, b->style, 0.0f), t = edge(m.top, b->style, 0.0f);
                const Rect r{b->border_box.x + scroller.scroll_left - l, b->border_box.y + scroller.scroll_top - t, b->border_box.w + l + edge(m.right, b->style, 0.0f), b->border_box.h + t + edge(m.bottom, b->style, 0.0f)};
                SnapAlign across = s->snap_inline;
                if (scroller.style->direction == Direction::Rtl && (across == SnapAlign::Start || across == SnapAlign::End)) across = across == SnapAlign::Start ? SnapAlign::End : SnapAlign::Start;
                if (how.snap_x) ax.meet(r.x, r.w, across);
                if (how.snap_y) ay.meet(r.y, r.h, s->snap_block);
            }
            const auto scrolls = [](Overflow o) { return o == Overflow::Auto || o == Overflow::Scroll || o == Overflow::Hidden; };
            if (!b->node || (!b->node->is_root_or_body() && (scrolls(b->style->overflow_x) || scrolls(b->style->overflow_y)))) continue; // what is inside snaps there
        }
        for (const auto& ch : b->children) todo.push_back(ch.get());
    }
    bool found = false;
    for (const auto& [axis, to, size] : {std::tuple<const Axis&, float&, float>(ax, x, port.w), std::tuple<const Axis&, float&, float>(ay, y, port.h)}) {
        if (axis.distance > (how.snap_always ? std::numeric_limits<float>::max() : size / 3.0f)) continue;
        to = axis.best;
        found = true;
    }
    return found;
}

bool Page::snap_after_layout() {
    if (!_doc->has_snap || !_layout || !_layout->box_index) return false;
    bool moved = false;
    for (const auto& [n, box] : *_layout->box_index) {
        const ScrollStyle* s = box->style->scroll.get();
        if (!s || !(s->snap_x || s->snap_y) || box->inline_fragment || n->is_root_or_body()) continue;
        const auto scrolls = [&](const auto& list, const auto& node) { return std::any_of(list.begin(), list.end(), [&](const auto& e) { return node(e) == n; }); };
        if (scrolls(_scrolling, [](const NodeRef& e) { return e.get(); }) || scrolls(_smooth_scrolls, [](const SmoothScroll& e) { return e.target.get(); })) continue;
        const Rect range = box->scroll_range();
        float x = box->scroll_left, y = box->scroll_top;
        if ((range.w <= 0.0f && range.h <= 0.0f) || !snap(*box, *s, box->padding_box(), range, x, y)) continue;
        if (std::fabs(x - box->scroll_left) < 0.5f && std::fabs(y - box->scroll_top) < 0.5f) continue;
        Node& node = const_cast<Node&>(*n);
        node.scroll_left = x;
        node.scroll_top = y;
        moved = true;
    }
    return moved;
}

bool Page::snap_to_rest(Node& n) {
    JsEngine::ScrollMetrics was;
    if (!n.connected && !(n.owner_doc && &n == n.owner_doc->root.get())) return false;
    const Node* styled = n.owner_doc && &n == n.owner_doc->root.get() ? n.owner_doc->document_element() : &n;
    const ComputedStyle* st = styled ? style_of(*styled) : nullptr;
    if (!st || !st->scroll || !(st->scroll->snap_x || st->scroll->snap_y) || !scroll_metrics(n, was)) return false;
    const int requests = static_cast<int>(_scroll_requests);
    const size_t moving = _smooth_scrolls.size();
    scroll_to(n, was.x, was.y, JsEngine::ScrollBehavior::Smooth);
    return static_cast<int>(_scroll_requests) != requests || _smooth_scrolls.size() != moving;
}

void Page::stop_smooth_scroll(const Node* target) {
    const auto it = std::find_if(_smooth_scrolls.begin(), _smooth_scrolls.end(), [&](const SmoothScroll& s) { return s.target.get() == target; });
    if (it != _smooth_scrolls.end()) _smooth_scrolls.erase(it);
}

bool Page::step_smooth_scrolls() {
    if (_smooth_scrolls.empty()) return false;
    for (SmoothScroll& s : std::exchange(_smooth_scrolls, {})) {
        IframeState* fr = nullptr;
        JsEngine::ScrollMetrics now;
        if (!s.target || !s.target->owner_doc || !flushed_layout(*s.target, &fr) || !scroll_metrics(*s.target, now)) continue;
        const auto step = [](float at, float to) { return std::fabs(to - at) <= 1.0f ? to : at + std::copysign(std::max(1.0f, std::fabs(to - at) * 0.3f), to - at); };
        const float x = step(now.x, s.x), y = step(now.y, s.y);
        const bool there = x == s.x && y == s.y;
        set_scroll_position(*s.target, fr, x, y, there);
        if (!there) _smooth_scrolls.push_back(std::move(s));
    }
    return true;
}

void Page::scroll_into_view(Node& start, JsEngine::ScrollAlign block, JsEngine::ScrollAlign inline_, JsEngine::ScrollBehavior how) {
    using Align = JsEngine::ScrollAlign;
    // How far to move so that `size` at `at` comes to its place in the view
    const auto distance = [](Align align, float at, float size, float from, float view) {
        const float to_start = at - from, to_end = at + size - from - view;
        if (align == Align::Needed || align == Align::Unneeded) {
            if (to_start >= 0.0f && to_end <= 0.0f) return 0.0f;
            align = align == Align::Needed && (to_start >= view || to_end <= -view) ? Align::Center : Align::Nearest;
        }
        switch (align) {
        case Align::Start: return to_start;
        case Align::End: return to_end;
        case Align::Center: return (to_start + to_end) * 0.5f;
        default: break;
        }
        if ((to_start >= 0.0f) == (to_end <= 0.0f)) return 0.0f; // in view, or on both sides of it
        return std::fabs(to_start) < std::fabs(to_end) ? to_start : to_end;
    };
    NodeRef n(&start);
    show_content_of(start);
    Rect r;
    bool have_rect = false;
    while (n && n->connected) {
        IframeState* fr = nullptr;
        const LayoutBox* layout = flushed_layout(*n, &fr);
        Rect own;
        if (!layout || !layout->node_rect(n, own)) return;
        const ComputedStyle* st = style_of(*n);
        const float root_font = [&] {
            const Node* html = n->owner_doc->document_element();
            const ComputedStyle* hs = html ? style_of(*html) : nullptr;
            return hs ? hs->root_size() : 16.0f;
        }();
        const auto edge = [&](const Length& l, const ComputedStyle& of, float size) { return l.resolve(size, of.font_size, root_font, _layout_w, _layout_h); };
        if (have_rect) { // in the frame that n is
            const LayoutBox* box = layout->find_box(n);
            if (!box) return;
            r.x += box->content_box.x;
            r.y += box->content_box.y;
        } else {
            r = own;
            if (st && st->scroll) {
                const Edges& m = st->scroll->margin;
                const float left = edge(m.left, *st, 0.0f), top = edge(m.top, *st, 0.0f);
                r = {r.x - left, r.y - top, r.w + left + edge(m.right, *st, 0.0f), r.h + top + edge(m.bottom, *st, 0.0f)};
            }
            if (st && st->direction == Direction::Rtl && (inline_ == Align::Start || inline_ == Align::End))
                inline_ = inline_ == Align::Start ? Align::End : Align::Start;
            have_rect = true;
        }
        const auto view_of = [&](Rect port, const ComputedStyle* of) {
            if (!of || !of->scroll) return port;
            const Edges& p = of->scroll->padding;
            const float left = edge(p.left, *of, port.w), top = edge(p.top, *of, port.h);
            return Rect{port.x + left, port.y + top, std::max(0.0f, port.w - left - edge(p.right, *of, port.w)), std::max(0.0f, port.h - top - edge(p.bottom, *of, port.h))};
        };
        // The boxes around it, from the inside; a node without a box of its own begins with that of its block
        const LayoutBox* box = nullptr;
        for (const Node* up = n; up && !box; up = up->parent ? up->parent : up->shadow_host) box = layout->find_box(up);
        struct Step { const LayoutBox* box; size_t from; };
        std::vector<Step> seen{{layout, 0}};
        size_t at = 0;
        while (at < seen.size() && seen[at].box != box) {
            for (const auto& ch : seen[at].box->children) seen.push_back({ch.get(), at});
            ++at;
        }
        if (at == seen.size()) return;
        struct Move { NodeRef target; float x, y; };
        std::vector<Move> moves;
        bool fixed = false;
        for (;; at = seen[at].from) {
            const LayoutBox& b = *seen[at].box;
            const Rect range = b.scroll_range();
            if (&b != box && b.node && b.node->is_element() && !b.node->is_root_or_body() && (range.w > 0.0f || range.h > 0.0f)) {
                const Rect view = view_of(b.padding_box(), &*b.style);
                const float x = std::clamp(std::round(b.scroll_left + distance(inline_, r.x, r.w, view.x, view.w)), range.x, range.x + range.w);
                const float y = std::clamp(std::round(b.scroll_top + distance(block, r.y, r.h, view.y, view.h)), range.y, range.y + range.h);
                r.x -= x - b.scroll_left;
                r.y -= y - b.scroll_top;
                moves.push_back({NodeRef(const_cast<Node*>(b.node)), x, y});
            }
            fixed |= b.style->position == Position::Fixed;
            if (fixed || at == 0) break;
        }
        const NodeRef root(n->owner_doc->root.get());
        const Node* html = n->owner_doc->document_element();
        const float sx = fr ? 0.0f : _scroll_x, sy = fr ? fr->scroll_y : _scroll_y;
        if (fixed) { // where it is in the view
            r.x += sx;
            r.y += sy;
        } else {
            const Rect port{sx, sy, fr ? static_cast<float>(fr->width) : _layout_w, fr ? static_cast<float>(fr->height) : _layout_h};
            const Rect view = view_of(port, html ? style_of(*html) : nullptr);
            moves.push_back({root, sx + distance(inline_, r.x, r.w, view.x, view.w), sy + distance(block, r.y, r.h, view.y, view.h)});
        }
        Node* element = nullptr;
        frame_of(n, &element);
        const NodeRef outer(element);
        const bool same_origin = fr && outer && client_url(node_document_id(*n)).origin() == _current_url.origin();
        for (const Move& m : moves)
            if (m.target) scroll_to(*m.target, m.x, m.y, how);
        if (!same_origin || !root) return;
        // Smooth ones are not there yet; the frame around it goes by the place at the end
        const float end_y = [&] {
            for (const SmoothScroll& s : _smooth_scrolls) if (s.target.get() == root.get()) return s.y;
            const auto it = _iframes.find(outer->id);
            return it != _iframes.end() ? it->second.scroll_y : 0.0f;
        }();
        r.y -= end_y;
        n = outer;
    }
}

bool Page::sync_stylesheets() {
    if (!_doc || !_doc->root) return false;
    if (!_doc->stylesheets_dirty && _sheets_synced) return false;
    _doc->stylesheets_dirty = false;
    _sheets_synced = true;
    const MediaEnv menv = media_env();
    if (!sync_shadow_sheets(resource_scope(0u), menv, _initial_load_done || initial_load_elapsed_ms() < kInitialLoadTotalBudgetMs)) _sheets_synced = false;

    const std::string doc_base_str = base_url().str();
    auto fnv1a_key = [&doc_base_str](const char* prefix, std::string_view s) -> std::string {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : doc_base_str) {
            h ^= static_cast<uint64_t>(c);
            h *= 1099511628211ULL;
        }
        h ^= 0xFFULL;
        h *= 1099511628211ULL;
        for (unsigned char c : s) {
            h ^= static_cast<uint64_t>(c);
            h *= 1099511628211ULL;
        }
        return std::string(prefix) + std::to_string(s.size()) + ":" + std::to_string(h);
    };

    struct SheetSlot { bool is_inline = false; std::string text_or_url; std::string key; std::string base; };
    std::vector<SheetSlot> sheet_slots;
    std::unordered_map<std::string, HttpRequest> css_reqs;

    walk_nodes(_doc->root.get(), false, [&](Node* node) {
        if (node->is_element()) {
            // HTML5 §4.12.2 / §4.12.3: inert <template> and <noscript> (when scripting is active)
            if (node->tag == "noscript" || node->tag == "template") return false;
            if (is_css_style(*node)) {
                if (!node->has_attr("media") || eval_media_query(node->attr("media"), menv)) {
                    std::string txt = node->text_content();
                    if (!csp_of(*node).allows_inline("style-src-elem", _js.element_nonce(*node), txt)) {
                        log_console("[security] Blocked inline <style> by CSP style-src");
                    } else {
                        if (const SheetRules* changed = node->changed_sheet(txt)) txt = changed->text();
                        std::string k = fnv1a_key("inline:", txt);
                        sheet_slots.push_back({true, std::move(txt), std::move(k), {}});
                    }
                }
            } else if (node->tag == "link" && node->has_attr("href") && !node->has_attr("disabled")) {
                std::string rel = ascii_lower(node->attr("rel"));
                bool is_css = false;
                for (auto tok : split_ws(rel)) if (tok == "stylesheet") is_css = true;
                if (is_css && (!node->has_attr("media") || eval_media_query(node->attr("media"), menv))) {
                    Url cu = Url::resolve(base_url(), node->attr("href"));
                    const DocumentCsp& csp = csp_of(*node);
                    csp.upgrade(cu);
                    if (is_url_allowed_from(_current_url, cu) && is_pna_allowed(_current_url, cu) && !is_tracker_host(cu.host)) {
                        std::string ustr = cu.str();
                        if (!csp.allows("style-src-elem", ustr, _js.element_nonce(*node))) {
                            _failed_sheet_urls.insert(ustr);
                            log_console(std::string("[security] Blocked stylesheet by CSP style-src: ") + ustr);
                        } else if (const SheetRules* changed = node->changed_sheet(node->attr("href"))) {
                            std::string txt = changed->text(), k = fnv1a_key("changed:", txt) + ustr;
                            sheet_slots.push_back({true, std::move(txt), std::move(k), ustr});
                        } else {
                            sheet_slots.push_back({false, ustr, sheet_key(ustr, _doc->encoding), {}});
                            HttpRequest req = page_request(cu, RequestDestination::Style);
                            req.policy.referrer_policy = element_referrer_policy(*node, _referrer_policy);
                            req.policy.csp = redirect_csp(csp, RequestDestination::Style, _js.element_nonce(*node));
                            apply_crossorigin(req.policy, node->has_attr("crossorigin"), node->attr("crossorigin"));
                            css_reqs.emplace(ustr, std::move(req));
                        }
                    }
                }
            }
        }
        // CSS Scoping L1 §3: Shadow DOM <style>/<link> are scoped to their shadow tree
        // and collected per-host in compute_styles() — never into the light-document cascade.
        return true;
    });

    // W3C CSSOM: document.adoptedStyleSheets apply after document stylesheets in cascade order
    for (const auto& sheet : _doc->adopted_sheets)
        if (const std::string& css = sheet->text(); !css.empty()) sheet_slots.push_back({true, css, fnv1a_key("adopted:", css), {}});

    // Skip reparsing if the active stylesheet sequence is unchanged
    std::vector<std::string> new_keys;
    new_keys.reserve(sheet_slots.size());
    for (const auto& s : sheet_slots) new_keys.push_back(s.key);
    if (new_keys == _loaded_sheet_keys) return false;
    if (!_initial_load_done && !css_reqs.empty() && initial_load_elapsed_ms() >= kInitialLoadTotalBudgetMs) {
        _sheets_synced = false; // fetched after the load
        return false;
    }
    _loaded_sheet_keys = std::move(new_keys);

    const std::vector<Stylesheet> before = std::exchange(_author_sheets, {});
    _author_sheets.reserve(sheet_slots.size());
    std::vector<HttpRequest> missing_css;
    for (const auto& slot : sheet_slots) {
        if (!slot.is_inline && _parsed_sheet_cache.find(slot.key) == _parsed_sheet_cache.end()) {
            if (auto rit = css_reqs.find(slot.text_or_url); rit != css_reqs.end()) missing_css.push_back(rit->second);
        }
    }
    auto css_res = missing_css.empty() ? FetchedMap{} : fetch_resources(missing_css, 8);

    // Collect uncached external stylesheets (deduplicated by key) for parallel CSS parsing
    std::vector<SheetFile> parse_jobs;
    std::unordered_set<std::string> queued_parse_keys;
    for (const auto& slot : sheet_slots) {
        if (_parsed_sheet_cache.find(slot.key) != _parsed_sheet_cache.end()) continue;
        if (slot.is_inline) continue;
        if (!queued_parse_keys.insert(slot.key).second) continue;
        auto it = css_res.find(slot.text_or_url);
        if (it != css_res.end() && it->second && it->second->ok()) {
            _failed_sheet_urls.erase(slot.text_or_url);
            std::string eff_base = it->second->final_url.valid ? it->second->final_url.str() : slot.text_or_url;
            parse_jobs.push_back({slot.key, std::move(eff_base), it->second.get(), _doc->encoding, {}});
        } else if (it != css_res.end()) {
            _failed_sheet_urls.insert(slot.text_or_url);
        }
    }
    parse_sheets(parse_jobs, menv);
    for (SheetFile& file : parse_jobs) sheet_cache_put(file.key, std::move(file.parsed));

    // Ensure inline stylesheets are parsed and cached before @import expansion
    for (const auto& slot : sheet_slots) {
        if (slot.is_inline && !sheet_cache_get(slot.key)) {
            sheet_cache_put(slot.key, parse_css(slot.text_or_url, menv, slot.base.empty() ? doc_base_str : slot.base));
        }
    }

    add_with_imports(_loaded_sheet_keys, resource_scope(0u), menv, nullptr, true, _author_sheets);
    if (_styles.empty() || !mark_changed_rules(*_doc, before, _author_sheets)) _doc->dirty_style = _doc->dirty_layout = true;
    sheet_cache_trim(_author_sheets.size()); // the sheets of the page were used last
    _fonts_synced = false;
    if (_doc) _doc->resources_dirty = true;
    declare_web_fonts(); // also for a layout before the first drawing
    return true;
}

// CSS Cascade 5, 2: an imported sheet counts as if it stood where its @import is
bool Page::add_with_imports(const std::vector<std::string>& keys, const ResourceScope& scope, const MediaEnv& env, SheetMap* own, bool fetch, std::vector<Stylesheet>& out) {
    constexpr int kMaxDepth = 8;
    const auto get = [&](const std::string& key) -> const Stylesheet* {
        if (!own) return sheet_cache_get(key);
        const auto it = own->find(key);
        return it == own->end() ? nullptr : &it->second;
    };
    const auto around = [&](const Stylesheet& sheet) { return sheet.encoding == Encoding::None ? scope.doc->encoding : sheet.encoding; };
    const auto address = [&](const Stylesheet& sheet, const std::string& raw) {
        if (Url url = Url::parse(raw); url.valid) return url;
        const Url base = Url::parse(sheet.base_url);
        return Url::resolve(base.valid ? base : scope.base, raw);
    };
    bool complete = true;
    std::unordered_set<std::string> seen(keys.begin(), keys.end()), refused;
    std::vector<std::string> level = keys;
    struct Wanted { std::string key, url; Encoding around; };
    for (int depth = 0; depth < kMaxDepth && !level.empty(); ++depth) {
        std::vector<HttpRequest> requests;
        std::vector<Wanted> wanted;
        std::vector<std::string> next;
        for (const std::string& key : level) {
            const Stylesheet* sheet = get(key);
            if (!sheet) continue;
            for (const SheetImport& import : sheet->imports) {
                const Url url = address(*sheet, import.url);
                std::string found = sheet_key(url.str(), around(*sheet));
                if (!url.valid || !seen.insert(found).second) continue;
                HttpRequest req;
                if (!scoped_request(scope, url, RequestDestination::Style, RequestMode::NoCors, req)) {
                    _failed_sheet_urls.insert(url.str());
                    refused.insert(std::move(found));
                    continue;
                }
                if (!get(found) && !_failed_sheet_urls.count(url.str())) {
                    if (!sheet->base_url.empty()) req.policy.referrer = sheet->base_url;
                    req.report.initiator = "css";
                    requests.push_back(std::move(req));
                    wanted.push_back({found, url.str(), around(*sheet)});
                }
                next.push_back(std::move(found));
            }
        }
        if (!requests.empty() && !fetch) complete = false;
        if (!requests.empty() && fetch) {
            const FetchedMap fetched = fetch_resources(requests, 8);
            std::vector<SheetFile> files;
            for (size_t i = 0; i < requests.size(); ++i) {
                const auto it = fetched.find(requests[i].url.str());
                if (it == fetched.end()) continue;
                const HttpResponse* res = it->second.get();
                if (res && res->ok()) files.push_back({wanted[i].key, (res->final_url.valid ? res->final_url : requests[i].url).str(), res, wanted[i].around, {}});
                else _failed_sheet_urls.insert(wanted[i].url);
            }
            parse_sheets(files, env);
            for (SheetFile& file : files) {
                if (own) own->insert_or_assign(file.key, std::move(file.parsed));
                else sheet_cache_put(file.key, std::move(file.parsed));
            }
        }
        level = std::move(next);
    }

    size_t nameless = 0;
    std::vector<std::string> inside; // the chain of importing sheets
    const std::function<void(const std::string&, const std::string&)> add = [&](const std::string& key, const std::string& layer) {
        const Stylesheet* found = refused.count(key) ? nullptr : get(key);
        if (!found || inside.size() > kMaxDepth || std::find(inside.begin(), inside.end(), key) != inside.end()) {
            if (layer.empty()) return;
            put_into_layer(out.emplace_back(), layer); // the layer is there even so
            return;
        }
        inside.push_back(key);
        Stylesheet sheet = *found;
        if (!layer.empty()) put_into_layer(sheet, layer);
        for (const SheetImport& import : found->imports) {
            if (import.layers_before) { // their order is the one of their names in front of the @import
                Stylesheet names;
                names.layer_order.assign(found->layer_order.begin(), found->layer_order.begin() + static_cast<std::ptrdiff_t>(import.layers_before));
                if (!layer.empty()) put_into_layer(names, layer);
                out.push_back(std::move(names));
            }
            std::string into = !import.layered ? std::string() : !import.layer.empty() ? import.layer : "#import" + std::to_string(nameless++);
            if (!layer.empty()) into = into.empty() ? layer : layer + "." + into;
            add(sheet_key(address(*found, import.url).str(), around(*found)), into);
        }
        out.push_back(std::move(sheet));
        inside.pop_back();
    };
    for (const std::string& key : keys) add(key, {});
    return complete;
}

static bool may_import(std::string_view css) {
    for (size_t at = css.find('@'); at != std::string_view::npos; at = css.find('@', at + 1))
        if (ascii_istarts_with(css.substr(at), "@import")) return true;
    return false;
}

// CSS Scoping 3: the linked and imported sheets of the shadow trees in a document
bool Page::sync_shadow_sheets(const ResourceScope& scope, const MediaEnv& env, bool fetch) {
    std::vector<const Node*> found;
    walk_nodes(scope.doc->root.get(), true, [&](const Node* host) {
        if (!host->shadow_root) return;
        walk_nodes(host->shadow_root.get(), false, [&](const Node* n) {
            if (!n->is_element()) return true;
            if (n->tag == "noscript" || n->tag == "template") return false;
            if (((n->tag == "link" && !n->has_attr("disabled")) || is_css_style(*n)) && (!n->has_attr("media") || eval_media_query(n->attr("media"), env))) found.push_back(n);
            return true;
        });
    }, false);
    std::shared_ptr<ShadowSheetStore>& store = scope.doc->shadow_sheet_store;
    if (found.empty() && (!store || store->loaded.empty())) return true;
    if (!store) store = std::make_shared<ShadowSheetStore>();
    const MediaEnv& was = store->loaded_env;
    std::unordered_map<std::string, std::vector<std::shared_ptr<const Stylesheet>>> ready; // what an unchanged key had
    if (was.vw == env.vw && was.vh == env.vh && was.dpr == env.dpr && was.coarse_pointer == env.coarse_pointer)
        for (auto& [id, loaded] : store->loaded) ready.try_emplace(loaded.key, loaded.sheets);
    store->loaded.clear();
    store->loaded_env = env;

    SheetMap parsed;
    std::vector<HttpRequest> requests;
    std::vector<std::string> keys;    // of the requests
    std::vector<std::string> missing; // to be put together
    const auto want = [&](const Node& n, std::string key) {
        const bool fresh = !ready.count(key) && std::find(missing.begin(), missing.end(), key) == missing.end();
        if (fresh) missing.push_back(key);
        store->loaded[n.id].key = std::move(key);
        return fresh;
    };
    for (const Node* n : found) {
        if (n->tag == "style") {
            const std::string text = n->style_text();
            if (!may_import(text)) continue;
            std::string key = "style:" + text;
            if (want(*n, key)) parsed.try_emplace(std::move(key), parse_css(text, env, scope.base.str()));
            continue;
        }
        const std::vector<std::string_view> rel = split_ws(n->attr("rel"));
        if (!n->has_attr("href") || std::none_of(rel.begin(), rel.end(), [](std::string_view word) { return ascii_ieq(word, "stylesheet"); })) continue;
        HttpRequest req;
        const Url url = Url::resolve(scope.base, n->attr("href"));
        if (!url.valid || !scoped_request(scope, url, RequestDestination::Style, RequestMode::NoCors, req)) {
            _failed_sheet_urls.insert(url.str());
            continue;
        }
        if (const SheetRules* changed = n->changed_sheet(n->attr("href"))) {
            const std::string text = changed->text(), address = req.url.str();
            std::string key = "changed:" + address + " " + text;
            if (want(*n, key)) parsed.try_emplace(std::move(key), parse_css(text, env, address));
            continue;
        }
        req.policy.referrer_policy = element_referrer_policy(*n, req.policy.referrer_policy);
        apply_crossorigin(req.policy, n->has_attr("crossorigin"), n->attr("crossorigin"));
        std::string key = sheet_key(req.url.str(), scope.doc->encoding);
        if (!want(*n, key)) continue;
        requests.push_back(std::move(req));
        keys.push_back(std::move(key));
    }
    bool complete = requests.empty() || fetch;
    if (!requests.empty() && fetch) {
        const FetchedMap fetched = fetch_resources(requests, 8);
        std::vector<SheetFile> files;
        for (size_t i = 0; i < requests.size(); ++i) {
            const auto it = fetched.find(requests[i].url.str());
            const HttpResponse* res = it == fetched.end() ? nullptr : it->second.get();
            if (res && res->ok()) files.push_back({keys[i], (res->final_url.valid ? res->final_url : requests[i].url).str(), res, scope.doc->encoding, {}});
            else _failed_sheet_urls.insert(requests[i].url.str());
        }
        parse_sheets(files, env);
        for (SheetFile& file : files) parsed.insert_or_assign(file.key, std::move(file.parsed));
    }
    for (const std::string& key : missing) {
        std::vector<Stylesheet> sheets;
        complete = add_with_imports({key}, scope, env, &parsed, fetch, sheets) && complete;
        auto& list = ready[key];
        for (Stylesheet& sheet : sheets) list.push_back(std::make_shared<const Stylesheet>(std::move(sheet)));
    }
    for (auto& [id, loaded] : store->loaded) loaded.sheets = ready[loaded.key];
    if (!missing.empty()) scope.doc->dirty_style = true;
    if (!complete) store->loaded_env.vw = -1.0f; // all of them again with the next call
    return complete;
}

// HTML 4.2.4 and 4.2.6: a new or changed sheet is there, or it is not
size_t Page::fire_sheet_events(Document& doc, size_t& seen) {
    if (std::exchange(seen, doc.stylesheets_dirty.count() + 1) == doc.stylesheets_dirty.count() + 1) return 0;
    struct Event { NodeRef node; bool sheet; };
    std::vector<Event> events;
    walk_nodes(doc.root.get(), true, [&](Node* n) {
        if (!n->is_element()) return true;
        if (n->tag == "noscript" || n->tag == "template") return false;
        bool sheet = is_css_style(*n), other = false;
        size_t source = 0;
        if (sheet) {
            source = std::hash<std::string>{}(n->text_content());
        } else if (n->tag == "link" && n->has_attr("href") && !n->has_attr("disabled")) {
            for (const std::string_view word : split_ws(n->attr("rel"))) {
                sheet = sheet || ascii_ieq(word, "stylesheet");
                other = other || ascii_ieq(word, "preload") || ascii_ieq(word, "modulepreload");
            }
            source = std::hash<std::string>{}(std::string(n->attr("href")));
        }
        if (!sheet && !other) return true;
        const auto [it, fresh] = _fired_sheets.try_emplace(n->id, source);
        if (fresh || std::exchange(it->second, source) != source) events.push_back({n, sheet});
        return true;
    }, false);
    if (events.empty()) return 0;
    const LoadingNodes loading(*this);
    for (const Event& event : events) _loading_nodes.push_back(event.node->id);
    const uint32_t frame = resource_scope(doc.root.get()).frame;
    const auto sync = [&] {
        if (!frame) {
            if (sync_stylesheets() && _doc) _doc->mark_dirty();
        } else if (const auto it = _iframes.find(frame); it != _iframes.end() && _doc) {
            if (Node* n = _doc->find_by_node_id(frame)) sync_iframe_stylesheets(n, it->second, mono_ms() + 2000);
        }
    };
    sync();
    const auto failed = [&](const Node& n) { // also if a file that it imports is missing
        const ResourceScope scope = resource_scope(&n);
        const Url& client = scope.frame ? client_url(scope.client) : _current_url;
        if (n.tag == "link") {
            const Url url = Url::resolve(scope.base, n.attr("href"));
            return !is_url_allowed_from(client, url) || is_tracker_host(url.host) || _failed_sheet_urls.count(url.str()) > 0;
        }
        const std::string text = n.text_content();
        if (!may_import(text)) return false;
        const Stylesheet sheet = parse_css(text, scope.env, scope.base.str());
        return std::any_of(sheet.imports.begin(), sheet.imports.end(), [&](const SheetImport& import) { return _failed_sheet_urls.count(import.url) > 0; });
    };
    for (const Event& event : events) {
        if (!event.node) continue;
        _js.dispatch_event(event.node, event.sheet && failed(*event.node) ? "error" : "load");
        if (has_pending_navigation() || !_doc || (frame && !shown_frame(frame, &doc))) return events.size();
    }
    sync();
    return events.size();
}

Page::ResourceScope Page::resource_scope(uint32_t frame) {
    if (!frame) return {_doc.get(), &_styles, &_images, &_attempted_image_keys, 0, 0, base_url(), media_env()};
    const auto it = _iframes.find(frame);
    if (it == _iframes.end() || !it->second.doc_keepalive || !it->second.doc_keepalive->root) return {};
    IframeState& st = it->second;
    const uint32_t client = _js.responsible_document_id(*st.doc_keepalive);
    return {st.doc_keepalive.get(), &st.styles, &st.images, &st.attempted_images, frame, client, st.base_url,
            frame_env(st, frame)};
}

// Of the document that the node belongs to
Page::ResourceScope Page::resource_scope(const Node* node) {
    if (node && _doc && node->owner_doc != _doc.get())
        for (const auto& [id, st] : _iframes) if (st.doc_keepalive && st.doc_keepalive.get() == node->owner_doc) return resource_scope(id);
    return resource_scope(0u);
}

std::vector<Page::ResourceScope> Page::resource_scopes() {
    std::vector<ResourceScope> out;
    if (!_doc || !_doc->root) return out;
    out.push_back(resource_scope(0u));
    for (const auto& [id, st] : _iframes) if (ResourceScope scope = resource_scope(id); scope.doc) out.push_back(std::move(scope));
    return out;
}

// The request of a document for an image or font, false if it may not load it
bool Page::scoped_request(const ResourceScope& scope, Url url, RequestDestination dest, RequestMode mode, HttpRequest& req) {
    const Url& client = scope.frame ? client_url(scope.client) : _current_url;
    const DocumentCsp& csp = scope.doc ? csp_of(*scope.doc) : csp_of(0u);
    csp.upgrade(url);
    if (!is_url_allowed_from(client, url) || !is_pna_allowed(client, url) || is_tracker_host(url.host)) return false;
    req = scope.frame ? page_request(url, dest, mode, client, client_referrer_policy(scope.client), scope.doc ? static_cast<uint32_t>(scope.doc->root->id) : 0u) : page_request(url, dest, mode);
    return csp_admits(csp, req);
}

// The picture that an <object> or <embed> shows by its type or, without one, by the name of the file; empty for others
static std::string_view object_image(const Node& n) {
    if (n.tag != "object" && n.tag != "embed") return {};
    const std::string_view url = trim_view(n.attr(n.tag == "object" ? "data" : "src"));
    if (const std::string_view type = trim_view(n.attr("type")); !type.empty()) return ascii_istarts_with(type, "image/") ? url : std::string_view{};
    if (ascii_istarts_with(url, "data:image/")) return url;
    const std::string_view path = url.substr(0, url.find_first_of("?#"));
    for (const std::string_view ext : {".svg", ".png", ".jpg", ".jpeg", ".gif", ".webp"})
        if (path.size() > ext.size() && ascii_ieq(path.substr(path.size() - ext.size()), ext)) return url;
    return {};
}

bool Page::image_request(const ResourceScope& scope, std::string_view raw, const Node* img, bool mask, HttpRequest& req) {
    if (!scoped_request(scope, Url::resolve(scope.base, raw), RequestDestination::Image, RequestMode::NoCors, req)) return false;
    if (img) req.policy.referrer_policy = element_referrer_policy(*img, req.policy.referrer_policy), req.report.initiator = img->tag;
    else req.report.initiator = "css";
    if (img) apply_crossorigin(req.policy, img->has_attr("crossorigin"), img->attr("crossorigin"));
    else if (mask) apply_crossorigin(req.policy, true, "");
    return true;
}

// Gives decoded images to the <img> nodes, for layout and drawImage()
void Page::attach_images(const ResourceScope& scope) {
    if (attach_svg_masks(*scope.doc, *scope.images)) scope.doc->dirty_layout = true;
    walk_nodes(scope.doc->root.get(), true, [&](Node* node) {
        if (!node->is_element()) return true;
        if (takes_svg_picture(node) && in_svg(node)) {
            const auto it = scope.images->find(image_key(svg_href(node), image_cors_of(*node)));
            auto image = it != scope.images->end() && it->second && it->second->has_content() ? it->second : nullptr;
            if (image != node->media_image) scope.doc->dirty_layout = true;
            node->media_image = std::move(image);
            return true;
        }
        if (node->tag != "img") return true;
        for (const char* name : {"data-resolved-src", "src", "data-src"}) {
            const auto it = scope.images->find(image_key(node->attr(name), image_cors_of(*node)));
            if (it == scope.images->end() || !it->second || !it->second->has_content()) continue;
            node->media_image = it->second;
            break;
        }
        return true;
    }, false);
}

// Before the URL of a file for <use> in the cache of images: one that an <img> loaded may come from another origin
constexpr std::string_view kSvgFileKey = "use ";

static std::string svg_file_key(const Url& base, std::string_view href) {
    if (href.empty() || href[0] == '#') return {};
    const Url url = Url::resolve(base, href);
    return url.valid ? std::string(kSvgFileKey) + url.str(false) : std::string();
}

static std::shared_ptr<Image> svg_file_from(const HttpResponse& res) {
    return res.ok() && is_svg_file_type(res.content_type) ? load_svg_file(res.body.data(), res.body.size(), res.final_url.str()) : nullptr;
}

// Gives the <use> elements the files that they take parts of, and asks for those that are not there
void Page::collect_svg_files(const ResourceScope& scope) {
    ImageCache& images = *scope.images;
    std::vector<std::pair<std::string, HttpRequest>> wanted;
    std::vector<std::shared_ptr<Image>> files;
    std::unordered_set<const Image*> seen;
    const bool remote = _initial_load_done || initial_load_elapsed_ms() < kInitialLoadTotalBudgetMs;
    const auto find = [&](const Url& base, std::string_view href) -> std::shared_ptr<Image> {
        const std::string key = svg_file_key(base, href);
        if (key.empty()) return nullptr;
        if (const auto it = images.find(key); it != images.end()) {
            if (it->second && seen.insert(it->second.get()).second) files.push_back(it->second);
            return it->second;
        }
        if (scope.attempted->count(key)) return nullptr;
        if (!remote) {
            _images_left_out = true;
            return nullptr;
        }
        scope.attempted->insert(key);
        _image_events_due = true;
        HttpRequest req;
        const Url url = Url::parse(std::string_view(key).substr(kSvgFileKey.size()));
        if ((url.scheme == "http" || url.scheme == "https") && scoped_request(scope, url, RequestDestination::Image, RequestMode::SameOrigin, req))
            wanted.emplace_back(key, std::move(req));
        return nullptr;
    };
    const std::string own = client_url(scope.frame).str();
    walk_nodes(scope.doc->root.get(), true, [&](Node* n) {
        if (!n->is_element()) return true;
        if (n->tag == "noscript" || n->tag == "template") return false;
        if (n->tag == "svg") if (const auto st = scope.styles->find(n); st != scope.styles->end() && st->second.display == Display::None) return false;
        if (n->tag != "use") return true;
        const std::string_view href = svg_href(n);
        const Url url = !href.empty() && href[0] != '#' && href.find('#') != std::string_view::npos ? Url::resolve(scope.base, href) : Url{};
        if (url.valid && (scope.frame ? url.str().substr(0, url.str().find('#')) == own.substr(0, own.find('#')) : same_document(url))) {
            if (!is_own_page(n)) {
                n->media_image = svg_own_page();
                scope.doc->dirty_layout = true;
            }
            return true;
        }
        auto file = find(scope.base, href);
        if (file != n->media_image) scope.doc->dirty_layout = true;
        n->media_image = std::move(file);
        return true;
    }, false);
    for (size_t i = 0; i < files.size(); ++i) { // the list grows
        const std::shared_ptr<Image> file = files[i];
        const Url base = Url::parse(file->svg_doc->url);
        for (auto& [n, use] : file->svg_doc->uses) {
            const auto other = find(base, use.href);
            if (other && use.file.lock() != other) scope.doc->dirty_layout = true;
            use.file = other;
        }
    }
    if (wanted.empty()) return;
    if (!_headless) {
        for (auto& [key, req] : wanted) _pending_async_images[_http.fetch_async_shared(req, 6)] = PendingImageFetch{key, key, scope.frame, 0, true, mono_ms()};
        return;
    }
    std::vector<HttpRequest> reqs;
    for (const auto& w : wanted) reqs.push_back(w.second);
    const auto got = fetch_resources(reqs, 8);
    bool came = false;
    for (const auto& [key, req] : wanted) {
        const auto it = got.find(req.url.str());
        if (auto file = it != got.end() && it->second ? svg_file_from(*it->second) : nullptr) {
            images[key] = std::move(file);
            came = true;
        }
    }
    if (came && !stack_low()) collect_svg_files(scope);
}

void Page::collect_visible_images() {
    if (_doc && _doc->root) collect_images(resource_scope(0u));
}

// The address that an <img> or <a-img> shows, by its <picture>, srcset and src
Page::SrcsetPick Page::select_source(Node* node, const MediaEnv& menv) {
    const float target_w = std::min(2400.0f, menv.vw * menv.dpr);
    const float target_dpr = menv.dpr;

    auto is_tiny_gif_placeholder = [](std::string_view u) -> bool {
        return ascii_istarts_with(u, "data:image/gif;base64,") && u.size() < 96;
    };

    auto pick_srcset_url = [&menv, target_w, target_dpr, &is_tiny_gif_placeholder](
                               std::string_view srcset, std::string_view fallback_src, std::string_view sizes) -> SrcsetPick {
        // HTML5 §4.8.4.3.1 & §4.8.4.3.6: parse srcset candidates, include non-empty src as an
        // implicit 1x candidate for density descriptors, and return both URL and chosen density.
        struct Candidate {
            std::string_view url;
            float width = 0.0f;
            float density = 1.0f;
            bool is_width = false;
        };
        std::vector<Candidate> cands;
        bool has_width_desc = false;
        bool has_1x_desc = false;

        size_t i = 0, n = srcset.size();
        while (i < n) {
            while (i < n && (is_ascii_space(srcset[i]) || srcset[i] == ',')) ++i;
            if (i >= n) break;

            // Collect URL up to ASCII whitespace (preserves data: and comma-bearing CDN URLs)
            size_t ustart = i;
            while (i < n && !is_ascii_space(srcset[i])) ++i;
            std::string_view cand = srcset.substr(ustart, i - ustart);

            std::string_view desc;
            if (!cand.empty() && cand.back() == ',') {
                while (!cand.empty() && cand.back() == ',') cand.remove_suffix(1);
            } else {
                while (i < n && is_ascii_space(srcset[i])) ++i;
                size_t dstart = i;
                int paren_depth = 0;
                while (i < n) {
                    char c = srcset[i];
                    if (c == '(') ++paren_depth;
                    else if (c == ')' && paren_depth > 0) --paren_depth;
                    else if (c == ',' && paren_depth == 0) break;
                    ++i;
                }
                desc = trim_view(srcset.substr(dstart, i - dstart));
                if (i < n && srcset[i] == ',') ++i;
            }
            if (cand.empty()) continue;

            Candidate c;
            c.url = cand;
            bool valid = true;
            if (!desc.empty()) {
                bool saw_w = false, saw_x = false;
                for (auto tok : split_ws(desc)) {
                    if (tok.size() >= 2 && (tok.back() == 'w' || tok.back() == 'W')) {
                        float v = 0.0f;
                        if (parse_float(tok.substr(0, tok.size() - 1), v) && std::isfinite(v) &&
                            v > 0.0f && !saw_w && !saw_x) {
                            c.is_width = true;
                            c.width = v;
                            c.density = 1.0f;
                            saw_w = true;
                        } else {
                            valid = false;
                        }
                    } else if (tok.size() >= 2 && (tok.back() == 'x' || tok.back() == 'X')) {
                        float v = 0.0f;
                        if (parse_float(tok.substr(0, tok.size() - 1), v) && std::isfinite(v) &&
                            v > 0.0f && !saw_w && !saw_x) {
                            c.is_width = false;
                            c.density = v;
                            saw_x = true;
                        } else {
                            valid = false;
                        }
                    } else if (tok.size() >= 2 && (tok.back() == 'h' || tok.back() == 'H')) {
                        // Ignore optional height descriptor
                    } else {
                        valid = false;
                    }
                }
            }
            if (!valid) continue;
            if (c.is_width) {
                has_width_desc = true;
            } else if (std::fabs(c.density - 1.0f) < 1e-4f) {
                has_1x_desc = true;
            }
            cands.push_back(c);
        }

        // HTML5 §4.8.4.3.1: when srcset uses density descriptors (not width descriptors) and src
        // is non-empty, src is an implicit 1x candidate unless srcset already includes a 1x one.
        std::string_view fb = trim_view(fallback_src);
        if (!has_width_desc && !fb.empty() && !has_1x_desc && !is_tiny_gif_placeholder(fb)) {
            cands.push_back(Candidate{fb, 0.0f, 1.0f, false});
        }

        // The lowest density that is enough for the screen, else the highest
        SrcsetPick best;
        const float slot = has_width_desc ? std::max(1.0f, source_size(sizes, menv)) : 1.0f;
        const float enough = has_width_desc ? std::min(target_dpr, target_w / slot) : target_dpr;
        for (const auto& c : cands) {
            if (c.is_width != has_width_desc) continue;
            const float density = c.is_width ? c.width / slot : c.density;
            const bool better = best.url.empty() || (best.density < enough ? density > best.density : density >= enough && density < best.density);
            if (!better) continue;
            best.url = std::string(c.url);
            best.density = density;
        }
        return best;
    };

    auto pick_picture_src = [&](Node* img) -> SrcsetPick {
        if (!img->parent || !img->parent->is_element() || img->parent->tag != "picture") return {};
        bool img_has_real_src = img->has_attr("src") && !ascii_istarts_with(img->attr("src"), "data:");
        for (const auto& ch : img->parent->children) {
            if (ch.get() == img) break;
            if (!ch->is_element() || ch->tag != "source") continue;
            if (ch->has_attr("media") && !eval_media_query(ch->attr("media"), menv)) continue;
            if (ch->has_attr("type") && !is_supported_image_type(ch->attr("type"))) continue;
            std::string_view ss = ch->has_attr("srcset") ? ch->attr("srcset") : ch->attr("data-srcset");
            if (!ss.empty()) {
                SrcsetPick p = pick_srcset_url(ss, {}, ch->attr("sizes"));
                if (p.url.empty()) continue;
                // Do not let a lazy 1x1 GIF placeholder <source> shadow a real <img src>
                if (img_has_real_src && is_tiny_gif_placeholder(p.url)) continue;
                return p;
            }
        }
        return {};
    };

    SrcsetPick pick;
    if (node->tag == "img") pick = pick_picture_src(node);
    if (pick.url.empty()) {
        std::string_view fallback_src = trim_view(node->attr("src"));
        if (fallback_src.empty()) fallback_src = node->attr("data-src");
        const char* set = node->has_attr("srcset") ? "srcset" : "data-srcset";
        if (node->has_attr(set)) pick = pick_srcset_url(node->attr(set), fallback_src, node->attr("sizes"));
        if (pick.url.empty() && !fallback_src.empty()) pick = {std::string(fallback_src), 1.0f};
    }
    if (node->tag == "img") {
        node->img_density = pick.density;
        if (!pick.url.empty() && pick.url != node->attr("src")) node->set_attr("data-resolved-src", pick.url);
        else if (node->has_attr("data-resolved-src")) node->remove_attr("data-resolved-src");
    }
    return pick;
}

void Page::collect_images(const ResourceScope& scope) {
    ImageCache& images = *scope.images;
    std::unordered_set<std::string>& attempted = *scope.attempted;
    std::vector<std::pair<std::string, HttpRequest>> img_reqs;
    std::unordered_set<std::string> seen_keys;
    std::unordered_set<std::string> lazy_keys;
    const bool allow_remote_imgs = _initial_load_done || (initial_load_elapsed_ms() < kInitialLoadTotalBudgetMs);
    const float z = std::max(0.1f, _zoom);
    const float vis_h = std::max(1.0f, (static_cast<float>(_h) - chrome_height()) / z);
    const float lazy_margin = std::max(vis_h * 1.5f, 600.0f);
    const float lazy_min_y = _scroll_y - lazy_margin;
    const float lazy_max_y = _scroll_y + vis_h + lazy_margin;
    bool any_deferred_lazy = false;
    _last_lazy_check_scroll_y = _scroll_y;

    auto queue_img = [&](const std::string& url, const Node* img = nullptr, bool mask = false) {
        const ImageCors cors = img ? image_cors_of(*img) : mask ? ImageCors::Anonymous : ImageCors::None;
        const std::string raw = image_key(url, cors);
        if (raw.empty() || images.find(raw) != images.end()) return;
        const bool lazy = img && ascii_ieq(img->attr("loading"), "lazy");
        if (!lazy) lazy_keys.erase(raw);
        if (attempted.count(raw) || seen_keys.count(raw)) return;
        HttpRequest req;
        if (!image_request(scope, url, img, mask, req)) {
            attempted.insert(raw); // refused: its error event is due
            return;
        }
        const Url& iu = req.url;
        const std::string ukey = image_key(iu.str(), cors);
        if (!allow_remote_imgs && (iu.scheme == "http" || iu.scheme == "https")) {
            _images_left_out = true;
            return;
        }
        if (auto it = images.find(ukey); it != images.end() && it->second && it->second->has_content()) {
            images[raw] = it->second;
            return;
        }
        if (auto cached = cross_nav_img_get(scope, ukey)) {
            images[raw] = cached;
            if (ukey != raw) images[ukey] = cached;
            if (cached->is_animated()) _has_animated_images = true;
            scope.doc->dirty_layout = true;
            return;
        }
        seen_keys.insert(raw);
        if (lazy) lazy_keys.insert(raw);
        img_reqs.emplace_back(raw, std::move(req));
    };
    auto queue_fills = [&](const ComputedStyle& st) {
        if (st.bg) for (const FillImage& i : st.bg->images) if (!i.url.empty()) queue_img(i.url);
        if (st.mask) for (const FillImage& i : st.mask->images) if (!i.url.empty()) queue_img(i.url, nullptr, true);
        if (st.border_image && !st.border_image.p->source.url.empty()) queue_img(st.border_image.p->source.url);
        if (st.content_parts) for (const auto& p : *st.content_parts) if (!p.url.empty()) queue_img(p.url);
        if (st.list_image && st.display == Display::ListItem && !st.list_image->url.empty()) queue_img(st.list_image->url);
    };

    walk_nodes(scope.doc->root.get(), true, [&](Node* node) {
        if (node->is_element()) {
            if (node->tag == "noscript" || node->tag == "template") return false;
            auto sit = scope.styles->find(node);
            if (sit != scope.styles->end()) {
                if (sit->second.display == Display::None) return false;
                queue_fills(sit->second);
                for (const auto& pseudo : {sit->second.before_style, sit->second.after_style, sit->second.pseudos->backdrop, sit->second.marker_style, sit->second.pseudos->file_button})
                    if (pseudo && pseudo->display != Display::None) queue_fills(*pseudo);
            }
            if (node->tag == "img" || node->tag == "a-img") {
                const SrcsetPick pick = select_source(node, scope.env);
                bool skip_placeholder = (node->tag == "img" && ascii_istarts_with(pick.url, "data:image/svg+xml") &&
                                         node->parent && node->parent->is_element() && node->parent->tag == "a-img" &&
                                         node->parent->has_attr("src"));
                if (!skip_placeholder) {
                    bool lazy = !scope.frame && ascii_ieq(node->attr("loading"), "lazy");
                    if (lazy && !_headless && !pick.url.empty() && !ascii_istarts_with(pick.url, "data:") &&
                        images.find(image_key(pick.url, image_cors_of(*node))) == images.end()) {
                        if (!_layout) {
                            any_deferred_lazy = true;
                        } else if (const LayoutBox* lb = _layout->find_box(node)) {
                            const float by0 = lb->border_box.y;
                            const float by1 = lb->border_box.y + lb->border_box.h;
                            if (by1 < lazy_min_y || by0 > lazy_max_y) {
                                any_deferred_lazy = true;
                            } else {
                                queue_img(pick.url, node);
                            }
                        } else {
                            queue_img(pick.url, node);
                        }
                    } else {
                        queue_img(pick.url, node);
                    }
                }
            } else if (takes_svg_picture(node) && in_svg(node)) {
                if (const std::string_view href = svg_href(node); !href.starts_with("#") && !ascii_istarts_with(href, "data:")) queue_img(std::string(href), node);
            } else if (node->tag == "video" && node->has_attr("poster")) {
                queue_img(std::string(node->attr("poster")));
            } else if (const std::string url(object_image(*node)); !url.empty() && csp_of(*scope.doc).allows("object-src", Url::resolve(scope.base, url).str())) {
                queue_img(url);
                // What is inside is only for the case that it fails
                const auto it = images.find(url);
                if (it != images.end() ? it->second && it->second->has_content() : !attempted.count(url)) return false;
            }
        }
        return true;
    }, false);
    if (!scope.frame) _has_deferred_lazy_images = any_deferred_lazy;
    // Those that are not displayed, if a script waits for them
    walk_nodes(scope.doc->root.get(), true, [&](Node* node) {
        if (!node->is_element()) return true;
        if (node->tag == "noscript" || node->tag == "template") return false;
        if (node->tag != "img" || !(node->img_awaited || _js.awaits_event(node, "load"))) return true;
        const std::string url = select_source(node, scope.env).url, key = image_key(url, image_cors_of(*node));
        if (images.count(key) || attempted.count(key) || seen_keys.count(key)) return true;
        if (!scope.frame && ascii_ieq(node->attr("loading"), "lazy") && !_headless) return true;
        queue_img(url, node);
        return true;
    }, false);
    _image_events_due = true;

    if (!img_reqs.empty()) {
        // Mark keys attempted immediately so failed/in-flight URLs never stall future hover/style passes
        for (const auto& kv : img_reqs) attempted.insert(kv.first);

        // ALWAYS fetch remote images asynchronously via zero-copy shared responses on background
        // HTTP workers so FCP, scripts and layouts never block on image I/O.
        std::vector<std::pair<std::string, HttpRequest>> sync_reqs;
        for (auto& kv : img_reqs) {
            if (kv.second.url.scheme == "http" || kv.second.url.scheme == "https") {
                std::string resolved = image_key(kv.second.url.str(), cors_of_key(kv.first));
                uint64_t fid = _http.fetch_async_shared(kv.second, 6);
                _pending_async_images[fid] = PendingImageFetch{kv.first, std::move(resolved), scope.frame, 0, !lazy_keys.count(kv.first), mono_ms()};
            } else {
                sync_reqs.push_back(std::move(kv));
            }
        }

        if (!sync_reqs.empty()) {
            std::vector<HttpRequest> reqs;
            reqs.reserve(sync_reqs.size());
            for (const auto& kv : sync_reqs) reqs.push_back(kv.second);
            auto img_res = fetch_resources(reqs, 8);
            std::vector<std::shared_ptr<Image>> decoded(sync_reqs.size());
            std::vector<uint8_t> late(sync_reqs.size());
            global_thread_pool().parallel_for(sync_reqs.size(), [&](size_t i) {
                if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadTotalBudgetMs + 2000) {
                    late[i] = 1;
                    return;
                }
                auto it = img_res.find(sync_reqs[i].second.url.str());
                if (it != img_res.end() && it->second && it->second->ok() && !it->second->body.empty()) {
                    auto img = std::make_shared<Image>();
                    if (decode_image(it->second->body.data(), it->second->body.size(), *img)) {
                        keep_file(*img, {it->second, &it->second->body});
                        decoded[i] = std::move(img);
                    }
                }
            }, 8);
            for (size_t i = 0; i < sync_reqs.size(); ++i) {
                if (late[i]) {
                    attempted.erase(sync_reqs[i].first);
                    _images_left_out = true;
                }
                if (decoded[i]) {
                    scope.doc->dirty_layout = true;
                    if (decoded[i]->is_animated()) _has_animated_images = true;
                    cross_nav_img_put(scope, image_key(sync_reqs[i].second.url.str(), cors_of_key(sync_reqs[i].first)), decoded[i]);
                    images[sync_reqs[i].first] = std::move(decoded[i]);
                }
            }
        }
    }
    attach_images(scope);
    collect_svg_files(scope);
}

// Images outside of the document: the collection of resources does not see them
void Page::start_loose_images() {
    if (!_doc) return;
    std::vector<NodeRef> changed = std::exchange(_doc->image_changes, {});
    for (const auto& kv : _iframes) {
        if (!kv.second.doc_keepalive || kv.second.doc_keepalive->image_changes.empty()) continue;
        const auto list = std::exchange(kv.second.doc_keepalive->image_changes, {});
        changed.insert(changed.end(), list.begin(), list.end());
    }
    const auto inert = [](const Node* n) { // in a <template> or <noscript>
        for (; n; n = n->parent) if (n->template_host || n->tag == "template" || n->tag == "noscript") return true;
        return false;
    };
    for (const NodeRef& n : changed) {
        if (!n || !_doc) continue;
        const ResourceScope scope = resource_scope(n);
        if (scope.doc != n->owner_doc || inert(n)) continue;
        if (n->connected) {
            if (!n->img_announced) _image_loads.erase(n->id); // what the src property started is not its source any more
            if (n->img_awaited) _js.drop_image_waits(n);
            continue;
        }
        const bool in_picture = n->parent && n->parent->tag == "picture";
        const bool has_source = in_picture || !trim_view(n->attr("src")).empty() || !trim_view(n->attr("srcset")).empty(); // not data-src
        const std::string url = has_source ? select_source(n, scope.env).url : std::string();
        if (n->img_announced == image_url_hash(url)) continue;
        _image_loads.erase(n->id);
        if (!url.empty() || n->has_attr("src")) {
            _js.load_image(n, url);
        } else {
            n->media_image.reset();
            if (n->img_awaited) _js.drop_image_waits(n);
        }
    }
}

// The request for a script with an address. False if the document may not ask for it
bool Page::script_request(const Node& script, bool is_module, const Url& url, uint32_t frame, HttpRequest& req) {
    Url to = url;
    csp_of(script).upgrade(to);
    const uint32_t client_id = frame ? _js.responsible_document_id(*script.owner_doc) : 0u;
    const Url& client = frame ? client_url(client_id) : _current_url;
    if (!is_url_allowed_from(client, to) || is_tracker_host(to.host) || (!frame && !is_pna_allowed(client, to))) return false;
    const RequestMode mode = is_module ? RequestMode::Cors : RequestMode::NoCors;
    const ReferrerPolicy referrer_policy = element_referrer_policy(script, frame ? client_referrer_policy(client_id) : _referrer_policy);
    req = page_request(to, RequestDestination::Script, mode, client, referrer_policy, frame ? static_cast<uint32_t>(script.owner_doc->root->id) : 0u);
    if (!csp_admits(req, script)) return false;
    apply_crossorigin(req.policy, script.has_attr("crossorigin"), script.attr("crossorigin"));
    return true;
}

// HTML 4.12.1.1: what no parser waits for is asked for as soon as it is inserted, in the page and its frames
void Page::start_script_fetches() {
    if (!_doc || !_js.available()) return;
    const auto start = [&](Document& doc, uint32_t frame) {
        if (!doc.inserted_scripts.empty()) std::erase_if(doc.inserted_scripts, [&](const Document::InsertedScript& s) { return start_script_fetch(s, doc, frame); });
    };
    start(*_doc, 0);
    for (const auto& [id, state] : _iframes)
        if (state.doc_keepalive && state.doc_keepalive->root && state.doc_keepalive->sandbox.allows("allow-scripts") && shown_frame(id, state.doc_keepalive.get())) start(*state.doc_keepalive, id);
}

bool Page::start_script_fetch(const Document::InsertedScript& script, Document& doc, uint32_t frame) {
    const NodeRef& node = script.node;
    if (!node || node->owner_doc != &doc || !script.has_src || (node->parser_inserted && !script.async)) return false;
    const Url& base = !frame ? base_url() : _iframes.at(frame).base_url.valid ? _iframes.at(frame).base_url : _iframes.at(frame).url;
    const Url url = Url::resolve(base, trim_view(script.src));
    if (!url.valid || (url.scheme != "http" && url.scheme != "https")) return false; // at hand, or wrong
    PendingScript pending{node, frame, static_cast<uint32_t>(doc.root->id), script.is_module, !script.async, url.str(), mono_ms()};
    HttpRequest req;
    if (script_request(*node, script.is_module, url, frame, req)) {
        pending.url = req.url.str();
        if (!frame && script.is_module && !_seen_module_urls.insert(pending.url).second) return true;
        if (!frame) ++_total_ext_scripts;
        pending.fetch = _http.fetch_async_shared(req, 6);
    }
    _pending_scripts.push_back(std::move(pending));
    return true;
}

bool Page::run_arrived_scripts() {
    if (_runs_arrived_scripts) return false;
    _runs_arrived_scripts = true;
    bool any = false;
    while (_doc && _js.available() && !is_cancelled() && !has_pending_navigation()) {
        start_script_fetches(); // also what the last one has inserted
        const int64_t now = mono_ms();
        std::unordered_set<uint32_t> held; // documents where an earlier one in order is under way
        auto it = _pending_scripts.begin();
        for (; it != _pending_scripts.end(); ++it) {
            const bool ended = !it->fetch || (_headless && now - it->since >= kArrivalPatienceMs);
            if (ended && !(it->in_order && held.count(it->document))) break;
            if (it->in_order) held.insert(it->document);
        }
        if (it == _pending_scripts.end()) break;
        const PendingScript script = std::move(*it);
        _pending_scripts.erase(it);
        any |= run_arrived_script(script);
    }
    _runs_arrived_scripts = false;
    if (any && _doc && (_doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint)) _dirty_present = true;
    return any;
}

bool Page::run_arrived_script(const PendingScript& script) {
    std::shared_ptr<Document> inner;
    std::string frame_url;
    if (script.frame) {
        const auto state = _iframes.find(script.frame);
        if (state == _iframes.end() || !(inner = state->second.doc_keepalive) || !inner->root || inner->root->id != script.document || !shown_frame(script.frame, inner.get())) return false;
        frame_url = state->second.url.str();
    }
    const Document* const doc = inner ? inner.get() : _doc.get();
    const auto frame = [&] { return inner ? shown_frame(script.frame, inner.get()) : nullptr; };
    const NodeRef& node = script.node;
    if (!node || node->owner_doc != doc) return false; // HTML: not in another document
    const LoadingNodes loading(*this);
    _loading_nodes.push_back(node->id);
    const HttpResponse* const res = script.response.get();
    bool failed = !res || !res->ok();
    if (!failed && node->has_attr("integrity") && !verify_sri(node->attr("integrity"), res->body.data(), res->body.size())) {
        log_console("[security] Blocked script failing SRI: " + script.url);
        failed = true;
    } else if (!failed && script.is_module && !is_valid_script_mime(res->content_type)) {
        log_console("[error] " + script.url + ": a module with the MIME type \"" + res->content_type + "\"");
        failed = true;
    }
    if (failed) {
        _js.dispatch_event(node, "error");
        return true;
    }
    if (const std::string code = script_text(*res, node, *doc, script.is_module); !code.empty()) {
        const std::string came_from = res->final_url.valid ? res->final_url.str() : script.url;
        const Url client = inner ? client_url(_js.responsible_document_id(*inner)) : _current_url;
        const bool muted = !script.is_module && !script_error_readable(node, came_from, client);
        take_arrived_fonts();
        std::string err;
        std::optional<JsEngine::RunningScript> running(std::in_place, _js, node, script.is_module);
        const bool ok = inner ? _js.eval_in_iframe(frame(), code, script.is_module ? came_from : frame_url, &err, script.is_module)
                      : script.is_module ? _js.eval_module(code, script.url, nullptr, &err, came_from)
                                         : _js.eval(code, nullptr, &err, std::string_view(script.url));
        running.reset();
        if (!ok && !err.empty() && (!inner || frame())) script_failed(script.url, err, muted, frame());
    }
    if (node && (!inner || frame())) _js.dispatch_event(node, "load");
    return true;
}

// There is no loop of events behind a step of a headless browser, so that waits for scripts and for images
void Page::await_fetches(int64_t budget_ms, bool scripts) {
    if (!_headless) return;
    const auto waits = [&] {
        const int64_t first = mono_ms() - kArrivalPatienceMs;
        return (scripts && !_pending_scripts.empty()) ||
               std::any_of(_pending_async_images.begin(), _pending_async_images.end(), [&](const auto& kv) { return kv.second.since > first; });
    };
    for (const int64_t end = mono_ms() + budget_ms; waits() && mono_ms() < end && !is_cancelled() && !has_pending_navigation();)
        if (!drain_async_fetches()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

bool Page::drain_async_fetches() {
    start_script_fetches();
    const bool any = take_arrived_fetches();
    return run_arrived_scripts() || any;
}

bool Page::take_arrived_fetches() {
    start_loose_images();
    take_arrived_fonts();
    bool any_download_done = false;
    if (_bg_downloads) {
        std::vector<DownloadRecord> bg_done;
        {
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> lk(_bg_downloads->mu);
#endif
            if (!_bg_downloads->completed.empty()) {
                bg_done.swap(_bg_downloads->completed);
            }
        }
        for (auto& rec : bg_done) {
            if (rec.completed) {
                char size_buf[48];
                if (rec.bytes >= 1024u * 1024u) {
                    std::snprintf(size_buf, sizeof(size_buf), "%.1f MB", static_cast<double>(rec.bytes) / (1024.0 * 1024.0));
                } else if (rec.bytes >= 1024u) {
                    std::snprintf(size_buf, sizeof(size_buf), "%.1f KB", static_cast<double>(rec.bytes) / 1024.0);
                } else {
                    std::snprintf(size_buf, sizeof(size_buf), "%zu B", rec.bytes);
                }
                _browser.show_banner("Downloaded " + rec.filename + " (" + size_buf + ")", 4.0f);
                log_console("[download] Saved " + rec.filename + " (" + size_buf + ") -> " + rec.saved_path);
            } else {
                _browser.show_banner("Download failed: " + rec.filename, 4.0f);
                log_console("[download] Failed: " + rec.url);
            }
            _downloads.push_back(std::move(rec));
            any_download_done = true;
        }
    }
    if (_pending_async_images.empty() && _pending_async_fonts.empty() &&
        _pending_scripts.empty() && _pending_async_media.empty() &&
        _pending_async_downloads.empty() && !_http.has_pending_async()) {
        return any_download_done;
    }
    std::vector<CompletedFetch> done;
    if (_http.poll_completed(done) == 0) return any_download_done;

    struct PendingDecode {
        std::string raw_key;
        std::string resolved_url;
        std::shared_ptr<const HttpResponse> resp;
        std::vector<uint8_t> bytes;
        std::shared_ptr<Image> decoded;
        uint32_t js_node_id = 0;
        uint32_t frame = 0;
        std::string svg_file = {}; // URL of a file for <use>
        bool origin_clean = true;
    };
    struct PendingFontPrepare {
        std::string url;
        std::shared_ptr<const HttpResponse> resp;
        std::vector<uint8_t> bytes; // empty if the load failed
        std::shared_ptr<const PreparedFont> prepared;
    };
    struct ReadyAsyncMedia {
        PendingMediaFetch meta;
        std::shared_ptr<const HttpResponse> resp;
        std::vector<uint8_t> bytes;
        bool ok = false, origin_clean = true;
    };

    std::vector<PendingDecode> jobs;
    std::vector<uint32_t> failed_js_imgs;
    std::vector<PendingFontPrepare> font_jobs;
    std::vector<ReadyAsyncMedia> ready_media;
    jobs.reserve(done.size());
    bool any_font_loaded = false;
    bool any_media_loaded = false;

    for (auto& cf : done) {
        const HttpResponse& eff = cf.effective_response();
        auto fit = _pending_async_fonts.find(cf.id);
        if (fit != _pending_async_fonts.end()) {
            PendingFontPrepare fj;
            fj.url = std::move(fit->second);
            _pending_async_fonts.erase(fit);
            if (eff.ok()) {
                if (cf.shared_response) fj.resp = std::move(cf.shared_response);
                else fj.bytes = std::move(cf.response.body);
            }
            font_jobs.push_back(std::move(fj));
            continue;
        }
        if (const auto script = std::find_if(_pending_scripts.begin(), _pending_scripts.end(), [&](const PendingScript& s) { return s.fetch == cf.id; }); script != _pending_scripts.end()) {
            script->fetch = 0;
            script->response = cf.shared_response ? std::move(cf.shared_response) : std::make_shared<const HttpResponse>(std::move(cf.response));
            continue;
        }
        auto mit = _pending_async_media.find(cf.id);
        if (mit != _pending_async_media.end()) {
            PendingMediaFetch pm = std::move(mit->second);
            _pending_async_media.erase(mit);
            ReadyAsyncMedia rm;
            rm.meta = std::move(pm);
            rm.ok = eff.ok() && !eff.body.empty();
            rm.origin_clean = cf.type != ResponseType::Opaque;
            if (rm.ok) {
                if (cf.shared_response) rm.resp = std::move(cf.shared_response);
                else rm.bytes = std::move(cf.response.body);
            }
            ready_media.push_back(std::move(rm));
            continue;
        }
        auto dit = _pending_async_downloads.find(cf.id);
        if (dit != _pending_async_downloads.end()) {
            std::string durl = std::move(dit->second.first);
            std::string dfname = std::move(dit->second.second);
            _pending_async_downloads.erase(dit);
            if (eff.ok()) {
                for (const auto& h : eff.headers) {
                    if (ascii_ieq(h.first, "content-disposition")) {
                        std::string disp_name = disposition_file_name(h.second);
                        if (!disp_name.empty()) dfname = std::move(disp_name);
                    }
                }
                save_downloaded_bytes(durl, dfname, eff.body);
            } else {
                DownloadRecord rec;
                rec.url = durl;
                rec.filename = dfname;
                rec.failed = true;
                _downloads.push_back(std::move(rec));
                _browser.show_banner("Download failed: " + dfname, 4.0f);
                log_console("[download] Failed: " + durl);
            }
            any_download_done = true;
            continue;
        }
        auto pit = _pending_async_images.find(cf.id);
        if (pit == _pending_async_images.end()) continue;
        PendingImageFetch pif = std::move(pit->second);
        _pending_async_images.erase(pit);
        if (const auto last = _image_loads.find(pif.js_node_id); last != _image_loads.end() && last->second == cf.id) _image_loads.erase(last);
        else pif.js_node_id = 0; // it has another source by now
        const bool svg_file = pif.raw_key.starts_with(kSvgFileKey);
        if (eff.ok() && !eff.body.empty() && (!svg_file || is_svg_file_type(eff.content_type))) {
            std::string file_url = svg_file ? eff.final_url.str() : std::string();
            if (cf.shared_response) {
                jobs.push_back({std::move(pif.raw_key), std::move(pif.resolved_url), std::move(cf.shared_response), {}, nullptr, pif.js_node_id, pif.frame});
            } else {
                jobs.push_back({std::move(pif.raw_key), std::move(pif.resolved_url), nullptr, std::move(cf.response.body), nullptr, pif.js_node_id, pif.frame});
            }
            jobs.back().svg_file = std::move(file_url);
            jobs.back().origin_clean = cf.type != ResponseType::Opaque;
        } else {
            if (!pif.resolved_url.empty()) _failed_image_urls.insert(pif.resolved_url);
            _image_events_due = true;
            if (pif.js_node_id != 0) failed_js_imgs.push_back(pif.js_node_id);
        }
    }

    // Off-thread WOFF2/WOFF1/TTF font preparation (outside FontEngine's exclusive lock)
    auto prepare = [&](size_t i) {
        const auto& body = font_jobs[i].resp ? font_jobs[i].resp->body : font_jobs[i].bytes;
        font_jobs[i].prepared = FontEngine::prepare_font(body.data(), body.size());
    };
    if (font_jobs.size() > 1) global_thread_pool().parallel_for(font_jobs.size(), prepare, 4);
    else if (!font_jobs.empty()) prepare(0);
    if (!font_jobs.empty()) for (auto& [id, st] : _iframes) if (st.doc_keepalive) st.doc_keepalive->dirty_layout = true;
    for (auto& fj : font_jobs) {
        if (!fj.prepared) log_console("[fonts] Not loaded: " + fj.url.substr(fj.url.find(' ') + 1, 200));
        any_font_loaded |= fj.prepared != nullptr;
        _fonts.finish_font(fj.url, std::move(fj.prepared));
    }
    if (!font_jobs.empty()) note_glyph_units();

    if (!jobs.empty()) {
        global_thread_pool().parallel_for(jobs.size(), [&](size_t i) {
            const std::shared_ptr<const std::vector<uint8_t>> file =
                jobs[i].resp ? std::shared_ptr<const std::vector<uint8_t>>(jobs[i].resp, &jobs[i].resp->body)
                             : std::make_shared<const std::vector<uint8_t>>(std::move(jobs[i].bytes));
            if (!jobs[i].svg_file.empty()) {
                jobs[i].decoded = load_svg_file(file->data(), file->size(), std::move(jobs[i].svg_file));
                return;
            }
            auto img = std::make_shared<Image>();
            if (!decode_image(file->data(), file->size(), *img) || !img->valid()) return;
            keep_file(*img, file);
            img->origin_clean = jobs[i].origin_clean;
            jobs[i].decoded = std::move(img);
        }, 8);
    }

    bool any_new = false;
    if (!jobs.empty() || !failed_js_imgs.empty()) _image_events_due = true;
    std::unordered_set<std::string> new_img_keys;
    std::unordered_set<uint32_t> new_in_frames;
    for (auto& j : jobs) {
        const ResourceScope scope = resource_scope(j.frame);
        if (!scope.doc) continue; // the frame is gone
        if (j.decoded && j.raw_key.starts_with(kSvgFileKey)) { // the next collection gives it to its users
            (*scope.images)[j.raw_key] = std::move(j.decoded);
            scope.doc->resources_dirty = true;
            continue;
        }
        if (j.decoded && j.frame) {
            if (j.decoded->is_animated()) _has_animated_images = true;
            cross_nav_img_put(scope, j.resolved_url, j.decoded);
            (*scope.images)[j.resolved_url] = (*scope.images)[j.raw_key] = j.decoded;
            new_in_frames.insert(j.frame);
            if (j.js_node_id != 0) _js.notify_image_loaded(j.js_node_id, std::move(j.decoded), true);
        } else if (j.decoded) {
            if (j.decoded->is_animated()) _has_animated_images = true;
            cross_nav_img_put(scope, j.resolved_url, j.decoded);
            new_img_keys.insert(j.raw_key);
            if (!j.resolved_url.empty() && j.resolved_url != j.raw_key) {
                new_img_keys.insert(j.resolved_url);
                _images[j.resolved_url] = j.decoded;
            }
            std::shared_ptr<Image> notify_img = j.decoded;
            _images[j.raw_key] = std::move(j.decoded);
            if (j.js_node_id != 0) {
                _js.notify_image_loaded(j.js_node_id, std::move(notify_img), true);
            }
            any_new = true;
        } else {
            if (!j.resolved_url.empty()) _failed_image_urls.insert(j.resolved_url);
            if (j.js_node_id != 0) {
                _js.notify_image_loaded(j.js_node_id, nullptr, false);
            }
        }
    }
    for (const uint32_t id : failed_js_imgs) _js.notify_image_loaded(id, nullptr, false);
    for (const uint32_t frame : new_in_frames) {
        const ResourceScope scope = resource_scope(frame);
        if (!scope.doc || !_doc) continue;
        attach_images(scope);
        scope.doc->dirty_layout = _doc->dirty_paint = true;
    }

    const LoadingNodes loading(*this);
    for (const auto& rm : ready_media) _loading_nodes.push_back(rm.meta.node_id);

    // Complete non-blocking interactive media fetches
    if (!ready_media.empty() && _doc) {
        for (auto& rm : ready_media) {
            NodeRef mn = _doc->find_by_node_id(rm.meta.node_id);
            if (!mn) continue;
            MediaElementPlayer* mp = ensure_media_player(mn);
            if (!mp || mp->current_src != rm.meta.url) continue;
            const uint8_t* ptr = rm.resp ? rm.resp->body.data() : rm.bytes.data();
            const size_t sz = rm.resp ? rm.resp->body.size() : rm.bytes.size();
            mp->origin_clean = rm.origin_clean;
            if (!rm.ok || !mp->load_bytes(ptr, sz, mn)) {
                mp->network_state = 3;
                mp->failed_sources.push_back(rm.meta.url);
                load_media_element(mn, {}, !_headless);
            } else {
                if (mn->has_attr("autoplay") && !mp->play_waiting) {
                    mp->play();
                }
                mp->sync_node_ui(mn);
                any_media_loaded = true;
                _js.dispatch_event(mn, "loadedmetadata");
                _js.dispatch_event(mn, "canplay");
                if (!mp->paused) {
                    _js.dispatch_event(mn, "play");
                    _js.dispatch_event(mn, "playing");
                }
            }
        }
    }

    if ((any_new || any_font_loaded || any_media_loaded) && _doc && _doc->root) {
        bool need_relayout = any_font_loaded || any_media_loaded || !_layout || layout_has_dead_nodes();
        if (any_new) {
            need_relayout = attach_svg_masks(*_doc, _images) || need_relayout;
            auto has_explicit_layout_size = [&](const Node* n) -> bool {
                float aw = 0.0f, ah = 0.0f;
                const bool has_attr_w = n->has_attr("width") && parse_float(n->attr("width"), aw) && aw > 0.0f;
                const bool has_attr_h = n->has_attr("height") && parse_float(n->attr("height"), ah) && ah > 0.0f;
                auto sit = _styles.find(n);
                if (sit == _styles.end()) return false;
                const ComputedStyle& st = sit->second;
                if (st.display == Display::None) return true;
                const bool has_css_w = !st.width.is_auto() && !st.width.is_intrinsic();
                const bool has_css_h = !st.height.is_auto() && !st.height.is_intrinsic();
                if (has_css_w && has_css_h) return true;
                if (has_attr_w && has_attr_h && st.width.is_auto() && st.height.is_auto()) return true;
                return false;
            };
            auto key_is_new = [&](std::string_view k) -> bool {
                return !k.empty() && new_img_keys.find(std::string(k)) != new_img_keys.end();
            };
            walk_nodes(_doc->root.get(), true, [&](Node* node) {
                if (node->is_element()) {
                    if (node->tag == "img") {
                        const ImageCors cors = image_cors_of(*node);
                        const std::string k1 = image_key(node->attr("data-resolved-src"), cors);
                        const std::string k2 = image_key(node->attr("src"), cors);
                        const std::string k3 = image_key(node->attr("data-src"), cors);
                        auto try_attach = [&](const std::string& k) -> bool {
                            if (k.empty()) return false;
                            auto it = _images.find(k);
                            if (it != _images.end() && it->second && it->second->has_content()) {
                                node->media_image = it->second;
                                return true;
                            }
                            return false;
                        };
                        if (!try_attach(k1) && !try_attach(k2)) try_attach(k3);
                        if (!need_relayout && (key_is_new(k1) || key_is_new(k2) || key_is_new(k3))) {
                            if (!has_explicit_layout_size(node)) need_relayout = true;
                        }
                    } else if (node->tag == "a-img") {
                        if (!need_relayout && key_is_new(image_key(node->attr("src"), image_cors_of(*node))) && !has_explicit_layout_size(node)) {
                            need_relayout = true;
                        }
                    } else if (takes_svg_picture(node) && in_svg(node)) {
                        const std::string key = image_key(svg_href(node), image_cors_of(*node));
                        if (!key_is_new(key)) return true;
                        node->media_image = _images[key];
                        need_relayout = true;
                    } else if (node->tag == "video" && node->has_attr("poster")) {
                        if (!need_relayout && key_is_new(node->attr("poster")) && !has_explicit_layout_size(node)) {
                            need_relayout = true;
                        }
                    }
                }
                return true;
            }, false);

            // Smart paint-only path: when newly decoded images only attach to fixed-size <img>s
            // or CSS background-images, patch LayoutBox::image / bg_image in-place and skip relayout!
            if (!need_relayout && _layout) {
                std::function<void(LayoutBox*)> patch_boxes = [&](LayoutBox* box) {
                    if (!box) return;
                    box->attach_fill_images(_images);
                    if (box->node && box->node->is_element()) {
                        if (box->node->tag == "img") {
                            if (box->node->media_image && box->node->media_image->has_content()) {
                                box->image = box->node->media_image;
                            } else if (box->node->parent && box->node->parent->is_element() &&
                                       box->node->parent->tag == "a-img") {
                                auto ait = _images.find(image_key(box->node->parent->attr("src"), image_cors_of(*box->node->parent)));
                                if (ait != _images.end() && ait->second && ait->second->has_content()) {
                                    box->image = ait->second;
                                }
                            }
                        } else if (box->node->tag == "video" && !box->node->media_image &&
                                   box->node->has_attr("poster")) {
                            auto pit = _images.find(std::string(box->node->attr("poster")));
                            if (pit != _images.end() && pit->second && pit->second->has_content()) {
                                box->image = pit->second;
                            }
                        }
                    }
                    for (auto& ch : box->children) patch_boxes(ch.get());
                };
                patch_boxes(_layout.get());
            }
        }
        if (need_relayout) _doc->dirty_layout = true;
        _doc->dirty_paint = true;
        _dirty_present = true;
    }

    return any_new || any_font_loaded || any_media_loaded || any_download_done;
}

void Page::script_failed(const std::string& label, const std::string& error, bool muted, const Node* iframe) {
    std::fprintf(stderr, "[js%s] %s: %s\n", iframe ? "-iframe" : "", label.c_str(), error.c_str());
    log_console("[error] " + label + ": " + error);
    _js.report_script_error(muted, iframe);
}

// HTML 8.1.4.3, muted errors: of a script from elsewhere that did not come with CORS
bool Page::script_error_readable(const Node* script, const std::string& url, const Url& client) const {
    const Url u = Url::parse(url);
    return (u.scheme != "http" && u.scheme != "https") || (script && script->has_attr("crossorigin")) || u.origin() == client.origin();
}

bool Page::script_allowed(const Node& script, std::string_view url, std::string_view text) {
    const DocumentCsp& csp = csp_of(script);
    const std::string nonce = _js.element_nonce(script);
    if (url.empty() ? csp.allows_inline("script-src-elem", nonce, text) : csp.allows("script-src-elem", url, nonce, script.parser_inserted)) return true;
    log_console(url.empty() ? "[security] Blocked inline <script> by CSP script-src" : "[security] Blocked by CSP script-src: " + std::string(url.substr(0, 200)));
    return false;
}

// One that a script inserted, while that script goes on. False if no window shows its document
bool Page::run_inline_script(Node* script) {
    if (!_doc) return false;
    Node* frame = nullptr;
    const IframeState* shown = nullptr;
    if (script->owner_doc != _doc.get()) {
        for (const auto& [id, state] : _iframes) {
            Node* n = _doc->find_by_node_id(id);
            if (n && n->iframe_doc.get() == script->owner_doc) { frame = n; shown = &state; break; }
        }
        if (!frame || !frame->iframe_doc->sandbox.allows("allow-scripts")) return false;
    }
    const std::string code = script->text_content();
    if (trim_view(code).empty()) return true;
    if (!script_allowed(*script, {}, code)) return true;
    std::string err;
    const std::string url = frame ? shown->url.str() : std::string(); // the script can remove the frame
    const NodeRef around = _js.current_script(), shower(frame);
    const LoadingNodes outer(*this);
    if (around) _loading_nodes.push_back(around->id);
    std::optional<JsEngine::RunningScript> running(std::in_place, _js, script, false);
    const bool ok = frame ? _js.eval_in_iframe(frame, code, url, &err) : _js.eval(code, nullptr, &err, "<inline>");
    running.reset();
    if (!ok && !err.empty() && (!frame || shower.get())) script_failed("<inline>", err, false, frame);
    return true;
}

// HTML 4.12.1.1, "pending parsing-blocking script": one of the markup that the parser waits for
static bool blocks_parser(const Document::InsertedScript& s) {
    const Node* n = s.node;
    return n && n->parser_inserted && !s.is_module && !(s.has_src && (n->has_attr("async") || n->has_attr("defer")));
}

static std::vector<Document::InsertedScript> take_scripts(Document& doc, bool blocking_only) {
    std::vector<Document::InsertedScript> now, later;
    for (auto& s : std::exchange(doc.inserted_scripts, {})) (!blocking_only || blocks_parser(s) ? now : later).push_back(std::move(s));
    doc.inserted_scripts = std::move(later);
    return now;
}

static void take_base(const Document& doc, const Url& url, Url& base_url) {
    const std::string_view href = find_first_base_href(doc.root.get());
    if (href.empty()) return;
    Url base = Url::resolve(url, href);
    if (!base.valid) return;
    base_url = std::move(base);
    base_url.query_encoding = doc.encoding;
}

Page::IframeState* Page::frame_state(const Document& doc) {
    for (auto& [id, state] : _iframes)
        if (state.doc_keepalive.get() == &doc) return &state;
    return nullptr;
}

std::shared_ptr<DocumentParser> Page::parser_of(const Document& doc) {
    if (&doc == _doc.get()) return _parser;
    const IframeState* const frame = frame_state(doc);
    return frame ? frame->parser : nullptr;
}

void Page::open_document(std::unique_ptr<Document> doc, Encoding encoding) {
    _doc = std::move(doc);
    _doc->encoding = encoding;
    _doc->referrer = _referrer;
    _doc->last_modified = _last_modified;
    _doc->url_hash = _current_url.fragment;
    _scroll_to_fragment = !_doc->url_hash.empty();
    _autofocus_done = false;
    _restore_scroll_y = -1.0f;
    if (_history_idx >= 0 && static_cast<size_t>(_history_idx) < _history.size()) {
        // What is loaded again is the document of all its entries
        const uint64_t was = std::exchange(_history[static_cast<size_t>(_history_idx)].document, ++_last_document);
        if (was && _nav_kind != std::string_view("navigate"))
            for (SessionEntry& e : _history) if (e.document == was) e.document = _last_document;
        SessionEntry& entry = _history[static_cast<size_t>(_history_idx)];
        entry.referrer = _referrer;
        if (_nav_kind != std::string_view("navigate") && !entry.manual_scroll) restore_scroll_to(entry.scroll_y);
    }
    _arrival = std::exchange(_next_arrival, {});
    if (in_history(_history_idx)) {
        name_entry(_history[static_cast<size_t>(_history_idx)]);
        _arrival.entry = _history[static_cast<size_t>(_history_idx)];
    }
    _doc->on_node_destroyed = [this](Node* n) {
        if (_destroying) return;
        if (_doc && _doc->focused_node == n) _doc->focused_node = nullptr;
        if (_hovered_node == n) _hovered_node = nullptr;
        if (_active_node == n) _active_node = nullptr;
        if (_mousedown_node == n) _mousedown_node = nullptr;
        if (_scrubbing_media == n) _scrubbing_media = nullptr;
        if (_dragging_range == n) _dragging_range = nullptr;
        if (_open_select == n) { _open_select = nullptr; _open_select_hover = -1; }
        if (_open_datalist == n) { _open_datalist = nullptr; _open_datalist_hover = -1; }
        if (_open_picker == n) { _open_picker = nullptr; _picker_type_buf.clear(); }
        if (_selection.anchor.node() == n || _selection.focus.node() == n) {
            _selection = {};
            _selection_rects.clear();
            _has_ce_caret = false;
        }
        if (_dnd.candidate.get() == n) { _dnd.candidate = nullptr; _dnd.pending = false; }
        if (_dnd.source.get() == n) { _dnd.source = nullptr; _dnd.active = false; }
        if (_dnd.current_target.get() == n) { _dnd.current_target = nullptr; _dnd.drop_accepted = false; }
        _transitions.erase(n);
        _fired_sheets.erase(n->id);
        _svg_shown.erase(n);
        _marked_svgs.erase(n);
        _svg_users = nullptr;
        forget_script_animations(n);
        if (n->owner_doc) n->owner_doc->animated_custom.erase(n);
        if (_animations.erase(n) > 0) _animated_nodes.erase(std::remove(_animated_nodes.begin(), _animated_nodes.end(), n), _animated_nodes.end());
        if (n->owner_doc && n->owner_doc != _doc.get()) {
            for (auto& kv : _iframes) {
                if (kv.second.doc_keepalive.get() == n->owner_doc) {
                    kv.second.styles.erase(n);
                    break;
                }
            }
            n->owner_doc->dirty_layout = true;
        }
        if (_styles.erase(n) > 0) {
            _layout_node_died = true;
            _doc->dirty_layout.by_nodes(); // its parent is marked
        } else if (!n->is_element() && !n->not_shown && (!n->owner_doc || n->owner_doc == _doc.get())) {
            _layout_node_died = true;
        }
        _js.notify_node_destroyed(n);
    };
    if (!_doc->body()) return; // the parser tells the rest
    walk_nodes(_doc->root.get(), false, [&](Node* n) {
        if (n->tag == "template") return false;
        if (n->tag == "meta") read_meta(*n);
        return true;
    });
    take_base(*_doc, _current_url, _base_url);
}

// A window shows the page before its scripts run, which then have a document of their own that grows with the parser
void Page::show_preview(std::string_view html, Encoding encoding) {
    const DocumentPolicies policies = _csp;
    auto whole = parse_html(html, true);
    const bool final = whole->inserted_scripts.empty();
    open_document(std::move(whole), encoding);
    if (_current_url.scheme == "http" || _current_url.scheme == "https") preload_html_subresources(html);
    update_viewport_metrics();
    sheet_cache_clear();
    collect_resources(_doc->root.get());
    if (is_cancelled()) return;
    _doc->mark_dirty();
    update_page(/*load_page_iframes=*/false); // srcdoc now would keep the frame without its scripts
    report_progress(0.48f, true);
    if (final || is_cancelled()) return;

    close_document();
    _csp = policies;
    _base_url = _current_url;
    _media_players.clear();
    _author_sheets.clear();
    _loaded_sheet_keys.clear();
    _sheets_synced = _fonts_synced = _layout_notified = false;
    _image_loads.clear();
}

void Page::read_meta(const Node& meta) {
    if (!meta.has_attr("content")) return;
    const std::string_view content = meta.attr("content");
    if (!_viewport_meta.present && ascii_ieq(meta.attr("name"), "viewport")) {
        _viewport_meta = parse_viewport_meta(content);
        const float w = _layout_w, h = _layout_h;
        update_viewport_metrics();
        if (std::fabs(_layout_w - w) > 0.5f || std::fabs(_layout_h - h) > 0.5f) {
            sheet_cache_clear();
            _doc->mark_dirty();
        }
    }
    if (ascii_ieq(meta.attr("name"), "referrer")) parse_referrer_meta(meta, _referrer_policy);
    if (_meta_refresh.valid || !ascii_ieq(meta.attr("http-equiv"), "refresh")) return;
    int delay_sec = -1;
    std::string target;
    if (!parse_meta_refresh(content, delay_sec, target) || delay_sec != 0 || target.empty()) return;
    Url to = Url::resolve(base_url(), target);
    if (to.valid && !is_javascript_url(target) && is_url_allowed_from(_current_url, to) && to.str(false) != _current_url.str(false)) _meta_refresh = std::move(to);
}

// Takes in what the parser has added
void Page::note_markup(Document& doc, DocumentParser& parser) {
    const ParsedNodes parsed = parser.take_added();
    IframeState* const frame = &doc == _doc.get() ? nullptr : frame_state(doc);
    bool base = false;
    for (const uint32_t id : parsed.all) {
        const Node* n = doc.find_by_node_id(id);
        if (!n || !n->is_element() || !n->connected) continue;
        if (n->tag == "base") base = true;
        else if (n->tag != "meta") continue;
        else if (!frame) read_meta(*n);
        else if (ascii_ieq(n->attr("name"), "referrer")) parse_referrer_meta(*n, _frame_referrer_policies[doc.root->id]);
    }
    if (base) frame ? take_base(doc, frame->around_base, frame->base_url) : take_base(doc, _current_url, _base_url);
    const Node* last = nullptr;
    for (const auto* ids : {&parsed.top, &parsed.longer}) {
        for (const uint32_t id : *ids) {
            const Node* n = doc.find_by_node_id(id);
            if (n && n->parent != last) mark_children_mutated(&doc, n->parent), last = n->parent;
        }
    }
    if (parsed.moved) doc.mark_dirty();
    if (!parsed.all.empty()) _js.markup_added(doc, parsed);
}

// Each script of the markup runs with the document as it is up to there (HTML 13.2.6.4.8)
void Page::run_markup(bool more) {
    bool runs = true; // a page that is being left reads the rest without them
    while (more) {
        runs = runs && !is_cancelled() && !has_pending_navigation();
        if (runs) run_scripts(_doc->root.get(), true);
        more = _parser->next();
        note_markup(*_doc, *_parser);
    }
    _parser.reset();
    if (!is_cancelled()) collect_resources(_doc->root.get());
}

// The same in a frame. Scripts may remove it or open another document in it
void Page::run_frame_markup(uint32_t frame_id, int64_t deadline_ms, bool allow_remote) {
    const auto state = [&] { auto it = _iframes.find(frame_id); return it == _iframes.end() ? nullptr : &it->second; };
    if (!state()) return;
    const std::shared_ptr<Document> doc = state()->doc_keepalive;
    const std::shared_ptr<DocumentParser> parser = state()->parser;
    const auto shown = [&] { return shown_frame(frame_id, doc.get()); };
    bool started = false;
    for (bool more = true; more && shown();) {
        auto& noted = doc->inserted_scripts;
        if (std::any_of(noted.begin(), noted.end(), blocks_parser)) {
            if (!std::exchange(started, true)) {
                _js.start_frame(shown());
                if (!shown()) break;
                _js.set_ready_state(shown(), "loading");
                if (!shown()) break;
            }
            sync_iframe_stylesheets(shown(), *state(), deadline_ms);
            run_iframe_scripts(frame_id, deadline_ms, allow_remote, true);
            if (!shown()) break;
        }
        more = parser->next();
        note_markup(*doc, *parser);
    }
    if (!shown()) return;
    state()->parser.reset();
    if (!started) _js.start_frame(shown());
}

// What scripts have written, up to a script with an address: that one runs when they have ended, and the text behind it waits
void Page::read_written(Document& doc, const std::shared_ptr<DocumentParser>& parser) {
    auto& noted = doc.inserted_scripts;
    while (std::none_of(noted.begin(), noted.end(), blocks_parser)) {
        const bool more = parser->next_written();
        note_markup(doc, *parser);
        if (!more || parser_of(doc) != parser) break;
        const auto it = std::find_if(noted.begin(), noted.end(), blocks_parser);
        if (it == noted.end() || it->has_src) continue;
        const NodeRef node = it->node;
        noted.erase(it);
        const DocumentParser::ScriptRun running(*parser);
        run_inline_script(node);
        if (parser_of(doc) != parser) break; // the script removed the frame
    }
    if (parser->opened() && (parser->done() || !noted.empty())) _pending_interactive_iframes = true; // for run_opened_document()
}

// document.write(): true if the parser took the text
bool Page::write_markup(Document& doc, std::string_view text) {
    const std::shared_ptr<DocumentParser> parser = parser_of(doc);
    if (!parser || !parser->takes_text()) return false;
    parser->write(text);
    read_written(doc, parser);
    return true;
}

// document.open() (HTML 8.4.1). False if the document is not shown, or its own markup is still read
bool Page::open_markup(Document& doc) {
    doc.first_blank = false;
    if (const auto parser = parser_of(doc); parser && (!parser->opened() || parser->in_script())) return false;
    Node* frame = nullptr;
    std::shared_ptr<Document> keep;
    if (&doc != _doc.get()) {
        frame = _js.frame_element(doc);
        if (!frame || !in_page(*frame)) return false;
        keep = frame->iframe_doc;
        if (!frame_state(doc)) show_blank_frame(*frame); // what was to load there does not come any more
    }
    doc.inserted_scripts.clear();
    _js.empty_document(doc);
    IframeState* const state = frame ? frame_state(doc) : nullptr;
    if (frame && !state) return true; // a custom element that went took the frame with it
    auto parser = std::make_shared<DocumentParser>(doc, std::string(), doc.sandbox.allows("allow-scripts"));
    parser->open();
    if (state) {
        state->parser = std::move(parser);
        state->base_url = state->around_base;
        state->load_event = false;
        // It takes the address of the document whose script opens it
        if (const uint32_t opener = _js.running_document_id(); opener != static_cast<uint32_t>(doc.root->id)) {
            const Node* root = opener && opener != _doc->root->id ? _doc->find_by_node_id(opener) : nullptr;
            const Node* from = root && root->owner_doc ? _js.frame_element(*root->owner_doc) : nullptr;
            const auto shown = from ? _iframes.find(from->id) : _iframes.end();
            Url url = shown != _iframes.end() ? shown->second.url : from ? client_url(opener) : _current_url;
            url.set_fragment({});
            frame_url_changed(*frame, url);
        }
    } else {
        _parser = std::move(parser);
        _base_url = _current_url;
        _parsing = true;
    }
    _js.set_ready_state(state ? shown_frame(frame->id, &doc) : nullptr, "loading");
    return true;
}

// document.close(): what is not complete yet is the end of the document
void Page::close_markup(Document& doc) {
    const std::shared_ptr<DocumentParser> parser = parser_of(doc);
    if (!parser || !parser->opened()) return;
    parser->close();
    if (!parser->in_script()) read_written(doc, parser);
}

// Goes on with a document that scripts opened, 0 = the page. True if all but its load event is done
bool Page::run_opened_document(uint32_t frame_id, int64_t deadline_ms) {
    const auto parser_now = [&] {
        const auto it = _iframes.find(frame_id);
        return !frame_id ? _parser : it != _iframes.end() ? it->second.parser : nullptr;
    };
    const std::shared_ptr<DocumentParser> parser = parser_now();
    if (!parser || !parser->opened() || parser->in_script()) return false;
    const std::shared_ptr<Document> inner = frame_id ? _iframes.at(frame_id).doc_keepalive : nullptr;
    Document& doc = inner ? *inner : *_doc;
    const auto now = [&] { return parser_now() == parser && !has_pending_navigation(); };
    const auto run = [&](bool blocking_only) {
        if (!frame_id) return run_scripts(_doc->root.get(), blocking_only);
        sync_iframe_stylesheets(_doc->find_by_node_id(frame_id), _iframes.at(frame_id), deadline_ms);
        run_iframe_scripts(frame_id, deadline_ms, true, blocking_only); // as for every document that is at hand
    };
    auto& noted = doc.inserted_scripts;
    const auto blocked = [&] { return std::any_of(noted.begin(), noted.end(), blocks_parser); };
    if (!blocked() && !parser->done()) read_written(doc, parser); // tick() has run the script that the text waited for
    while (now() && blocked() && mono_ms() < deadline_ms) {
        run(true);
        if (now() && !blocked()) read_written(doc, parser);
    }
    if (!now()) return false;
    if (!parser->done() || blocked()) {
        if (blocked()) _frames_left = true; // no time for them
        else if (!noted.empty()) run(false);
        return false;
    }
    (frame_id ? _iframes.at(frame_id).parser : _parser).reset();
    const auto shown = [&] { return !frame_id || shown_frame(frame_id, inner.get()); };
    if (frame_id) become_interactive(frame_id, inner.get());
    else end_parsing();
    if (shown()) run(false);
    if (shown() && frame_id) dispatch_content_loaded(frame_id, inner.get());
    else if (shown()) _js.dispatch_event(doc.root.get(), "DOMContentLoaded");
    return shown();
}

// The scripts that wait in the page, and the rest of its markup if scripts have opened it again
void Page::run_page_scripts(int64_t budget_ms) {
    if (!_parser) return run_scripts(_doc->root.get());
    if (run_opened_document(0, mono_ms() + budget_ms)) _load_event_pending = true;
}

void Page::run_scripts(Node* root, bool blocking_only) {
    if (!root || !_js.available()) return;

    constexpr size_t kExtFetchBatchSize = 128;

    struct ScriptSlot {
        uint32_t node_id = 0;
        bool is_inline = false;
        bool is_module = false;
        uint8_t phase = 0; // HTML5 §4.12.1.1: 0=classic, 1=defer/module, 2=async
        bool blocked = false;
        std::string code_or_url;
        std::string url;
    };
    struct RoundResult {
        size_t ran = 0;
        bool hit_batch_limit = false;
    };

    auto run_round = [&]() -> RoundResult {
        std::vector<ScriptSlot> slots;
        std::vector<HttpRequest> phase0_reqs;
        std::vector<HttpRequest> phase1_reqs;
        std::vector<HttpRequest> phase2_reqs;
        size_t ext_count = 0;
        size_t events = 0;
        bool hit_batch_limit = false;

        catch_up_timeline();
        start_script_fetches();
        const auto scripts = take_scripts(*_doc, blocking_only);
        if (blocking_only && sync_stylesheets()) _doc->mark_dirty(); // those before a script block it
        for (size_t si = 0; si < scripts.size(); ++si) {
            const auto& s = scripts[si];
            Node* node = s.node;
            if (!node || node->owner_doc != _doc.get()) continue; // HTML: not in another document
            const bool is_mod = s.is_module, has_src = s.has_src;
            const bool has_async = node->has_attr("async");
            const bool has_defer = node->has_attr("defer");
            // HTML5 §4.12.1.1: parser-blocking classic scripts run first (phase 0)
            // in document order, followed by defer & non-async module scripts (phase 1),
            // and non-blocking async external scripts (phase 2).
            const uint8_t phase = is_mod
                ? (has_async ? 2u : 1u)
                : (has_src ? (has_async ? 2u : (has_defer ? 1u : 0u)) : 0u);
            if (has_src) {
                std::string_view raw_src = trim_view(s.src);
                if (raw_src.empty()) {
                    slots.push_back({node->id, false, is_mod, phase, true, {}, {}});
                } else if (ascii_istarts_with(raw_src, "blob:")) {
                    if (!csp_of(*node).allows("script-src-elem", raw_src, _js.element_nonce(*node), node->parser_inserted)) {
                        log_console(std::string("[security] Blocked blob script by CSP script-src: ") + std::string(raw_src));
                        slots.push_back({node->id, false, is_mod, phase, true, {}, std::string(raw_src)});
                    } else {
                        std::string bcode;
                        if (_js.resolve_blob_url(raw_src, bcode)) {
                            if (!trim_view(bcode).empty()) {
                                slots.push_back({node->id, true, is_mod, phase, false, std::move(bcode), std::string(raw_src)});
                            }
                        } else {
                            slots.push_back({node->id, false, is_mod, phase, true, {}, std::string(raw_src)});
                        }
                    }
                } else {
                    HttpRequest req;
                    if (const Url su = Url::resolve(base_url(), raw_src); !script_request(*node, is_mod, su, 0, req)) {
                        slots.push_back({node->id, false, is_mod, phase, true, {}, {}});
                    } else if (ext_count >= kExtFetchBatchSize) {
                        hit_batch_limit = true; // the rest waits for the next round
                        _doc->inserted_scripts.insert(_doc->inserted_scripts.begin(), scripts.begin() + static_cast<std::ptrdiff_t>(si), scripts.end());
                        break;
                    } else if (const std::string url = req.url.str(); !is_mod || _seen_module_urls.insert(url).second) { // HTML: the module map
                        ++_total_ext_scripts;
                        slots.push_back({node->id, false, is_mod, phase, false, url, url});
                        (phase == 0u ? phase0_reqs : phase == 1u ? phase1_reqs : phase2_reqs).push_back(std::move(req));
                        ++ext_count;
                    }
                }
            } else {
                std::string code = node->text_content();
                if (!trim_view(code).empty()) {
                    if (script_allowed(*node, {}, code)) slots.push_back({node->id, true, is_mod, phase, false, std::move(code), _current_url.str()});
                }
            }
        }

        const LoadingNodes loading(*this);
        for (const ScriptSlot& slot : slots) _loading_nodes.push_back(slot.node_id);
        if (!blocking_only) events = fire_sheet_events(*_doc, _sheet_events_seen);

        if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) {
            return RoundResult{events, false};
        }

        // Preserve document order within each HTML5 §4.12.1.1 execution phase.
        std::stable_sort(slots.begin(), slots.end(), [](const ScriptSlot& a, const ScriptSlot& b) {
            return a.phase < b.phase;
        });

        // Start speculative background prefetches for defer/module (phase 1) scripts while
        // classic (phase 0) scripts fetch and execute — so slow defer bundles never head-of-line
        // block classic/inline scripts yet start downloading immediately!
        for (size_t i = 0; i < std::min<size_t>(phase1_reqs.size(), 16u); ++i) _http.prefetch(phase1_reqs[i]);

        size_t ran = 0;
        auto exec_phase = [&](uint8_t ph, const std::vector<HttpRequest>& reqs) {
            bool has_phase_slot = false;
            for (const auto& s : slots) {
                if (s.phase == ph) { has_phase_slot = true; break; }
            }
            if (!has_phase_slot) return;
            if (is_cancelled() || has_pending_navigation()) return;
            if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) return;

            auto fetched = reqs.empty() ? FetchedMap{} : fetch_resources(reqs, 8);
            for (const auto& slot : slots) {
                if (slot.phase != ph) continue;
                if (is_cancelled() || has_pending_navigation()) break;
                if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) break;
                NodeRef cur_node = (_doc && slot.node_id != 0) ? _doc->find_by_node_id(slot.node_id) : nullptr;
                if (slot.blocked) {
                    if (cur_node) {
                        ++ran;
                        _js.dispatch_event(cur_node, "error");
                        if (has_pending_navigation()) break;
                    }
                    continue;
                }
                std::string code;
                std::string came_from = slot.url; // after redirects
                bool fetch_failed = false;
                if (slot.is_inline) {
                    code = slot.code_or_url;
                } else {
                    auto it = fetched.find(slot.code_or_url);
                    if (it != fetched.end() && it->second && it->second->ok()) {
                        if (cur_node && cur_node->has_attr("integrity") &&
                            !verify_sri(cur_node->attr("integrity"), it->second->body.data(), it->second->body.size())) {
                            log_console(std::string("[security] Blocked script failing SRI: ") + slot.url);
                            fetch_failed = true;
                        } else if (slot.is_module && !is_valid_script_mime(it->second->content_type)) {
                            log_console("[error] " + slot.url + ": a module with the MIME type \"" + it->second->content_type + "\"");
                            fetch_failed = true;
                        } else {
                            if (it->second->final_url.valid) came_from = it->second->final_url.str();
                            code = script_text(*it->second, cur_node, *_doc, slot.is_module);
                        }
                    } else {
                        fetch_failed = true;
                    }
                }
                if (fetch_failed) {
                    if (std::getenv("BRWSR_TRACE")) {
                        std::fprintf(stderr, "[SCRIPT-FAIL] %s (blocked=%d)\n", slot.url.c_str(), (int)slot.blocked);
                    }
                    if (cur_node) {
                        ++ran;
                        _js.dispatch_event(cur_node, "error");
                        if (has_pending_navigation()) break;
                    }
                    continue;
                }
                if (std::getenv("BRWSR_TRACE") && !slot.is_inline) {
                    std::fprintf(stderr, "[SCRIPT-OK] %s (len=%zu)\n", slot.url.c_str(), code.size());
                }
                if (code.empty()) {
                    if (!slot.is_inline && cur_node) _js.dispatch_event(cur_node, "load");
                    if (has_pending_navigation()) break;
                    continue;
                }
                ++ran;
                take_arrived_fonts();
                std::string err;
                std::optional<JsEngine::RunningScript> running(std::in_place, _js, cur_node, slot.is_module);
                std::optional<DocumentParser::ScriptRun> written;
                if (blocking_only) written.emplace(*_parser);
                bool ok = slot.is_module
                    ? _js.eval_module(code, slot.url, nullptr, &err, slot.is_inline ? std::string_view() : std::string_view(came_from))
                    : _js.eval(code, nullptr, &err, slot.is_inline ? std::string_view("<inline>") : std::string_view(slot.url));
                written.reset();
                running.reset();
                start_script_fetches();
                if (!ok && !err.empty()) {
                    script_failed(slot.is_inline ? "<inline>" : slot.url, err, !slot.is_inline && !slot.is_module && !script_error_readable(cur_node, came_from, _current_url));
                }
                if (has_pending_navigation()) break;
                if (!slot.is_inline && cur_node) _js.dispatch_event(cur_node, "load");
                if (has_pending_navigation()) break;
            }
        };

        exec_phase(0u, phase0_reqs);
        if (blocking_only) return RoundResult{ran, hit_batch_limit};
        if (!hit_batch_limit && !has_pending_navigation()) end_parsing();
        exec_phase(1u, phase1_reqs);
        exec_phase(2u, phase2_reqs);
        return RoundResult{ran + events, hit_batch_limit};
    };

    // Execute initial document scripts, then bounded rounds of remaining / dynamically inserted <script>s
    const int64_t t_start_ms = mono_ms();
    int64_t last_progress_update_ms = t_start_ms;
    const bool interactive_tick = _initial_load_done && !_headless;
    const int max_rounds = interactive_tick ? 3 : 10;
    if (blocking_only) { // what one of them writes may have more
        const auto& noted = _doc->inserted_scripts;
        while (std::any_of(noted.begin(), noted.end(), blocks_parser) && !is_cancelled() &&
               !has_pending_navigation() && initial_load_elapsed_ms() < kInitialLoadScriptBudgetMs) run_round();
        return;
    }
    for (int round = 0; round < max_rounds; ++round) {
        if (is_cancelled() || has_pending_navigation()) break;
        if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) {
            break;
        }
        if (interactive_tick && round > 0 && (mono_ms() - t_start_ms) >= 25) break;
        if (_initial_load_done && _headless && round > 0 && (mono_ms() - t_start_ms) >= 5000) break;

        RoundResult rr = run_round();
        if (rr.ran == 0 && !rr.hit_batch_limit) break;
        if (is_cancelled() || has_pending_navigation()) break;

        if (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadScriptBudgetMs) break;
        drain_async_fetches();
        if (sync_stylesheets() && _doc) _doc->mark_dirty();
        run_timers(20.0, _initial_load_done ? 0 : load_tick_budget_ms());
        drain_async_fetches();
        if (!_initial_load_done && _on_progress && in_front() && _doc &&
            (_doc->needs_style_recompute() || _doc->dirty_layout || _doc->dirty_paint)) {
            const int64_t now_ms = mono_ms();
            if ((now_ms - last_progress_update_ms) >= 120) {
                last_progress_update_ms = now_ms;
                update_page(/*load_page_iframes=*/false);
                report_progress(std::min(0.72f, 0.52f + 0.04f * static_cast<float>(round + 1)), true);
            }
        }
    }
}

bool Page::same_document(const Url& u) const {
    // Scripts send addresses with these characters encoded
    const auto key = [](const Url& url) {
        const std::string s = url.str();
        std::string out;
        for (char c : std::string_view(s).substr(0, s.find('#'))) {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc > 0x20 && uc < 0x7F && std::string_view("\"'<>`{}|\\^").find(c) == std::string_view::npos) out += c;
            else {
                out += '%';
                out += "0123456789ABCDEF"[uc >> 4];
                out += "0123456789ABCDEF"[uc & 15];
            }
        }
        return out;
    };
    return _doc && _current_url.valid && u.valid && key(_current_url) == key(u);
}

void Page::go_to_fragment(const Url& u, bool replace, Node* source, bool by_user) {
    const Url to = u; // may be an entry of the history
    if (_js.go_to_place(to.str(), replace, source, by_user)) return; // sends the events
    _doc->url_hash = to.fragment;
    _doc->mark_dirty();
    document_url_changed(to.str(), replace, true, {});
}

void Page::document_url_changed(std::string_view url, bool replace, bool fragment, std::string state) {
    Url u = Url::parse(url);
    if (!u.valid || u.origin() != _current_url.origin()) return;
    if (_doc) keep_frame_bases(*_doc);
    SessionEntry& shown = shown_entry();
    SessionEntry entry = u;
    entry.document = shown.document;
    entry.state = std::move(state);
    entry.manual_scroll = shown.manual_scroll;
    entry.referrer = shown.referrer;
    if (fragment) entry.navigation_state = shown.navigation_state; // HTML 7.4.2.3.3
    if (!replace) {
        shown.scroll_y = _scroll_y;
        _history.erase(_history.begin() + ++_history_idx, _history.end());
        _history.push_back(std::move(entry));
    } else {
        entry.key = std::move(shown.key);
        shown = std::move(entry);
    }
    _current_url = std::move(u);
    if (_doc) _current_url.query_encoding = _doc->encoding;
    _dirty_chrome = true;
    if (fragment) _scroll_to_fragment = true;
}

bool Page::find_fragment(const Document& doc, const LayoutBox& layout, const Node*& target) {
    const std::string name = Url::percent_decode(doc.url_hash);
    const Node* n = doc.get_element_by_id(doc.url_hash);
    if (!n) n = doc.get_element_by_id(name);
    if (!n && !name.empty())
        n = find_in_tree(doc.root.get(), false, [&](const Node* a) { return a->is_element() && a->tag == "a" && a->attr("name") == name; });
    const bool top = !n && (name.empty() || ascii_ieq(name, "top"));
    Rect r;
    while (n && !layout.node_rect(n, r)) n = n->parent;
    target = n;
    return n || top;
}

void Page::scroll_to_fragment() {
    if (_initial_load_done) _scroll_to_fragment = false;
    const Node* target = nullptr;
    if (!_layout || !find_fragment(*_doc, *_layout, target)) return;
    _scroll_to_fragment = false;
    if (target) scroll_into_view(*const_cast<Node*>(target), JsEngine::ScrollAlign::Start, JsEngine::ScrollAlign::Nearest, JsEngine::ScrollBehavior::Auto);
    else scroll_view_to(0.0f);
}

void Page::scroll_view_to(float y) {
    set_scroll_y(std::max(0.0f, y));
    _scroll_request_smooth = false;
    _scroll_requests = ++_shared._scroll_requests;
}

void Page::restore_scroll_to(float y) {
    _restore_scroll_y = y;
    _restored_scroll_y = _scroll_y;
    _restore_requests = _scroll_requests;
    _scroll_to_fragment = false;
    _doc->dirty_layout = true;
}

// A page that still loads may not be long enough yet; who scrolls meanwhile goes first
void Page::restore_scroll() {
    const bool moved = _scroll_requests != _restore_requests || _scroll_y > _restored_scroll_y;
    const float y = _restore_scroll_y;
    if (!moved) scroll_view_to(y);
    _restored_scroll_y = _scroll_y;
    _restore_requests = _scroll_requests;
    if (moved || _scroll_y >= y || _initial_load_done) _restore_scroll_y = -1.0f;
}

void Page::go_back() { traverse_history(-1, false); }

void Page::go_forward() { traverse_history(1, false); }

bool Page::leaves_document(int64_t index) const {
    const uint64_t shown = in_history(_history_idx) ? _history[static_cast<size_t>(_history_idx)].document : 0;
    return !_doc || !shown || _history[static_cast<size_t>(index)].document != shown;
}

bool Page::has_pending_navigation() const {
    if (_pending_nav.kind != PendingNavigation::Kind::Traverse) return _pending_nav.kind != PendingNavigation::Kind::None;
    int64_t at = _history_idx;
    for (const auto& step : _pending_nav.steps) {
        if (int64_t to = at; step_target(step, at, to)) at = to;
        else continue;
        if (leaves_document(at)) return true;
    }
    return false;
}

void Page::traverse_history(int delta, bool from_page, bool asked) {
    const int64_t to = static_cast<int64_t>(_history_idx) + delta;
    if (!in_history(_history_idx) || !in_history(to)) return;
    const bool leaves = leaves_document(to);
    if (leaves && from_page && yields_to_user(false)) return;
    bool taken = asked;
    name_entry(_history[static_cast<size_t>(to)]);
    if (!asked && _doc) {
        const SessionEntry aim = _history[static_cast<size_t>(to)];
        const JsEngine::Travel answer = _js.ask_traversal(aim.key, aim.url.str(), !leaves, !from_page);
        if (answer == JsEngine::Travel::Stop || !in_history(to) || _history[static_cast<size_t>(to)].id != aim.id) return;
        taken = answer == JsEngine::Travel::Taken;
        if (leaves && !may_leave()) return _js.traversal_failed(aim.key, "AbortError");
    }
    _history[static_cast<size_t>(_history_idx)].scroll_y = _scroll_y;
    const SessionEntry entry = _history[static_cast<size_t>(to)];
    if (leaves) {
        if (from_page) tell_navigation(entry.url.str());
        Navigation nav;
        nav.request.url = entry.url;
        nav.request.policy = history_policy(static_cast<int>(to));
        nav.push = false;
        nav.kind = "back_forward";
        nav.entry = entry.id;
        nav.by_browser = !from_page;
        request_document(std::move(nav));
        return;
    }
    _history_idx = static_cast<int>(to);
    if (_doc->url_hash != entry.url.fragment) {
        _doc->url_hash = entry.url.fragment;
        _doc->mark_dirty();
    }
    _current_url = entry.url;
    _dirty_chrome = true;
    _scroll_to_fragment = false;
    // Its handlers may navigate or load another document
    _js.traverse_history(entry.url.str());
    if (!taken && _history_idx == to && _history[static_cast<size_t>(to)].document == entry.document && !_history[static_cast<size_t>(to)].manual_scroll) {
        restore_scroll_to(entry.scroll_y);
    }
}

// A request of the browser itself, which repeats the referrer of the entry it goes to
RequestPolicy Page::history_policy(int entry) const {
    RequestPolicy pol;
    if (in_history(entry)) pol.referrer = _history[static_cast<size_t>(entry)].referrer;
    pol.referrer_policy = ReferrerPolicy::UnsafeUrl; // it is trimmed already
    return pol;
}

void Page::reload(bool from_page) {
    if (_current_url.valid && may_leave()) {
        if (from_page) tell_navigation(_current_url.str());
        _http.all().clear_cache();
        sheet_cache_clear();
        cross_nav_img_clear();
        Navigation nav;
        nav.request.url = _current_url;
        nav.request.policy = from_page ? navigation_policy(_current_url, _referrer_policy) : history_policy(_history_idx);
        nav.push = false;
        nav.kind = "reload";
        nav.by_browser = !from_page;
        request_document(std::move(nav));
    }
}

void Browser::resize(int width, int height) {
    _shared._w = std::max(1, width);
    _shared._h = std::max(1, height);
    _page->_fullscreen_deadline = 0;
    _shared._sw.resize(_shared._w, _shared._h);
    _page->fit_window();
    _shared._dirty_chrome = _shared._dirty_present = true;
}

// Pages behind follow when they come to the front
void Page::fit_window() {
    update_viewport_metrics();
    sheet_cache_clear();
    _loaded_sheet_keys.clear();
    _sheets_synced = false;
    if (_doc) _doc->mark_dirty();
    _js.page_resized(static_cast<int>(std::round(_layout_w)), static_cast<int>(std::round(_layout_h)));
    sync_js_visual_viewport();
    _js.dispatch_window_event("resize");
}

void Page::come_to_front() {
    _address.set(_current_url.for_display());
    _scroll_requests = ++_shared._scroll_requests;
    if (_doc) _doc->dirty_paint = true;
    fit_if_changed();
    _http.group().set_cancel_token(_shared._cancel);
    _http.group().set_behind(false);
    if (const float sec = std::exchange(_behind_sec, 0.0f); sec > 0.0f) tick_css_animations(sec, std::max(_timeline_ms, _js.page_time_ms())); // nobody has seen them
    set_hidden(false);
}

void Page::go_behind() {
    _seen = ++_shared._seen;
    _http.group().set_cancel_token(_shared._quit);
    _http.group().set_behind(true);
    if (_fills_window) leave_fullscreen();
    _touches.clear();
    _ctx_open = false;
    _active_node = nullptr;
    set_hidden(true);
}

Url Page::shown_url() const {
    return _document_request && (!_doc || _document_request->by_browser) ? _document_request->request.url : _current_url;
}

void Page::clamp_scroll(bool allow_overscroll) {
    const float z = std::max(0.1f, _zoom);
    const float vis_w = static_cast<float>(std::max(1, _w)) / z;
    const float vis_h = std::max(1.0f, static_cast<float>(_h) - chrome_height()) / z;
    const float max_x = std::max(0.0f, std::max(_layout_w, _content_w) - vis_w);
    const float max_y = std::max(0.0f, _content_h - vis_h);

    if (!allow_overscroll) {
        _scroll_x = std::clamp(_scroll_x, 0.0f, max_x);
        _target_scroll_x = std::clamp(_target_scroll_x, 0.0f, max_x);
        _scroll_y = std::clamp(_scroll_y, 0.0f, max_y);
        _target_scroll_y = std::clamp(_target_scroll_y, 0.0f, max_y);
    } else {
        auto clamp_axis = [&](float& pos, float& target, float max_v, float& over) {
            if (pos < 0.0f) {
                over = std::clamp(over - pos * z * 0.35f, -90.0f, 90.0f);
                pos = 0.0f;
            } else if (pos > max_v) {
                over = std::clamp(over - (pos - max_v) * z * 0.35f, -90.0f, 90.0f);
                pos = max_v;
            }
            target = std::clamp(pos, 0.0f, max_v);
        };
        clamp_axis(_scroll_x, _target_scroll_x, max_x, _overscroll_x);
        clamp_axis(_scroll_y, _target_scroll_y, max_y, _overscroll_y);
    }
}

void Page::set_scroll_x(float x) {
    float prev = _scroll_x;
    _scroll_x = _target_scroll_x = x;
    _vel_x = 0.0f;
    _overscroll_x = 0.0f;
    clamp_scroll();
    if (_scroll_x != prev) {
        _dirty_present = true;
        sync_js_visual_viewport();
        if (_paints_scrollbars) _scrollbars.scrolled(scrollbar_clock_ms());
    }
}

void Page::set_scroll_y(float y) {
    float prev = _scroll_y;
    if (y > prev) _scroll_dir = 1;
    else if (y < prev) _scroll_dir = -1;
    _scroll_y = y;
    _target_scroll_y = y;
    _vel_y = 0.0f;
    _overscroll_y = 0.0f;
    clamp_scroll();
    if (_scroll_y != prev) {
        _dirty_present = true;
        sync_js_visual_viewport();
        view_moved();
        if (_paints_scrollbars) _scrollbars.scrolled(scrollbar_clock_ms());
    }
}

ViewportBarGeometry Page::scrollbar_geometry() const {
    ViewportBarGeometry g;
    const float z = std::max(0.1f, _zoom), ch = chrome_height();
    g.view = {0.0f, ch, static_cast<float>(_w), std::max(0.0f, static_cast<float>(_h) - ch)};
    g.visible_w = static_cast<float>(std::max(1, _w)) / z;
    g.visible_h = std::max(1.0f, g.view.h) / z;
    g.content_w = std::max(_layout_w, _content_w);
    g.content_h = _content_h;
    g.scroll_x = _scroll_x;
    g.scroll_y = _scroll_y;
    return g;
}

void Page::scroll_by(float dy, bool smooth) {
    scroll_by_2d(0.0f, dy, smooth);
}

void Page::scroll_by_2d(float dx, float dy, bool smooth) {
    if (dy > 0.0f) _scroll_dir = 1;
    else if (dy < 0.0f) _scroll_dir = -1;
    float prev_tx = _target_scroll_x, prev_ty = _target_scroll_y;
    _target_scroll_x += dx;
    _target_scroll_y += dy;
    if (!smooth) {
        _scroll_x = _target_scroll_x;
        _scroll_y = _target_scroll_y;
    }
    clamp_scroll();
    if (_target_scroll_x != prev_tx || _target_scroll_y != prev_ty || !smooth) {
        _dirty_present = true;
        sync_js_visual_viewport();
    }
}

void Page::set_zoom(float scale, bool smooth) {
    const float cx = static_cast<float>(_w) * 0.5f;
    const float cy = chrome_height() + (static_cast<float>(_h) - chrome_height()) * 0.5f;
    zoom_at(scale, cx, cy, smooth);
}

void Page::zoom_at(float new_scale, float focal_screen_x, float focal_screen_y, bool smooth) {
    if (!_user_scalable) return;
    const float clamped = std::clamp(new_scale, _zoom_min, _zoom_max);
    float doc_x = 0.0f, doc_y = 0.0f;
    screen_to_doc(focal_screen_x, focal_screen_y, doc_x, doc_y);

    if (smooth) {
        _target_zoom = clamped;
        _zoom_anchor_x = focal_screen_x;
        _zoom_anchor_y = focal_screen_y;
        _zoom_anchor_doc_x = doc_x;
        _zoom_anchor_doc_y = doc_y;
        _zoom_animating = (std::fabs(_target_zoom - _zoom) > 1e-3f);
        _dirty_present = true;
        return;
    }

    _zoom = clamped;
    _target_zoom = clamped;
    _zoom_animating = false;
    _scroll_x = doc_x - (focal_screen_x - _overscroll_x) / _zoom;
    _scroll_y = doc_y - (focal_screen_y - chrome_height() - _overscroll_y) / _zoom;
    _target_scroll_x = _scroll_x;
    _target_scroll_y = _scroll_y;
    clamp_scroll();
    if (!_pinch_active) {
        float settled = std::clamp(_zoom, 0.25f, 3.0f);
        if (std::fabs(settled - _tile_scale) > 0.08f) _tile_scale = settled;
    }
    _dirty_chrome = true;
    _dirty_present = true;
    sync_js_visual_viewport();
}

void Page::reset_zoom(bool smooth) {
    const float cx = static_cast<float>(_w) * 0.5f;
    const float cy = chrome_height() + (static_cast<float>(_h) - chrome_height()) * 0.5f;
    zoom_at(_base_zoom, cx, cy, smooth);
}

bool Page::needs_redraw() const {
    if (_dirty_present || _dirty_chrome) return true;
    if (_address.scrolling_selection()) return true;
    if (!_smooth_scrolls.empty() || !_scrolling.empty()) return true;
    if (_has_active_animations || _has_animated_images || !_transitions.empty()) return true;
    if (_banner_timer_sec > 0.0f) return true;
    if (_http.has_completed()) return true;
    if (_doc && (_doc->dirty_style || _doc->dirty_layout || _doc->dirty_paint || _doc->resources_dirty)) return true;
    if (std::fabs(_target_scroll_y - _scroll_y) >= 0.25f) return true;
    if (std::fabs(_target_scroll_x - _scroll_x) >= 0.25f) return true;
    if (std::hypot(_vel_x, _vel_y) >= 12.0f) return true;
    if (std::fabs(_overscroll_x) >= 0.25f || std::fabs(_overscroll_y) >= 0.25f) return true;
    if (_zoom_animating && std::fabs(_target_zoom - _zoom) >= 1e-3f) return true;
    return false;
}

// What comes in and what scripts do; `left`: the document may be another one now
bool Page::step_page(float dt, bool& left) {
    bool moved = take_document();
    if (drain_async_fetches()) moved = true;
    if (!_hidden) {
        if (tick_css_animations(dt, _js.page_time_ms() + (_headless ? static_cast<double>(dt) * 1000.0 : 0.0))) moved = true; // virtual time goes on behind this
        if (tick_css_transitions()) moved = true;
        send_animation_events();
    }
    step_script_fonts();
    if (tick_media_players(dt)) moved = true;
    if (!_hidden && tick_animated_images(dt)) moved = true;
    if (!_hidden && _banner_timer_sec > 0.0f) {
        _banner_timer_sec -= dt;
        if (_banner_timer_sec <= 0.0f) {
            _banner_timer_sec = 0.0f;
            _banner_text.clear();
            _dirty_chrome = true;
            _dirty_present = true;
        }
    }
    _js.set_audible(is_audible());
    run_timers(static_cast<double>(dt) * 1000.0, _headless ? 0 : 16, false);
    _js.run_animation_frame();
    for (const NodeRef& link : std::exchange(_script_links, {}))
        if (link && _doc) execute_javascript_url(link->attr("href"), link);
    if (!_asked_handlers.empty() && !_hidden) ask_for_handlers();
    left = has_any_pending_navigation();
    if (!left && _doc) {
        if (_pending_interactive_iframes || _frames_left) {
            _pending_interactive_iframes = false;
            load_iframes(true);
        } else if (_headless || _doc->dirty_layout || _doc->dirty_style || new_frames_possible()) {
            load_iframes(true);
        }
        if (_headless || _doc->dirty_layout || _doc->dirty_style || !_doc->inserted_scripts.empty() || _parser) {
            run_page_scripts(_headless ? 4000 : 1500);
        }
        load_inserted_media();
        run_frame_scripts(mono_ms() + (_headless ? 4000 : 1500));
        await_fetches(4000);
        left = has_any_pending_navigation();
        if (!left) finish_document_load();
        left = has_any_pending_navigation();
    }
    if (left) flush_pending_navigation();
    return moved;
}

// Nothing is laid out or drawn. Its timers wake up once a second, when it has been behind for a while
void Page::tick_behind(float dt_sec) {
    _behind_sec += dt_sec;
    bool left = false;
    step_page(std::max(dt_sec, 0.001f), left);
}

bool Page::is_audible() const {
    return std::any_of(_media_players.begin(), _media_players.end(), [](const auto& kv) { return kv.second && !kv.second->paused && !kv.second->muted && kv.second->volume > 0.0; });
}

bool Page::tick_frame(bool allow_idle_prerender, float dt_sec) {
    const float dt = std::clamp(dt_sec, 0.001f, 0.05f);
    _effect_watch.tick(dt);
    if (_effect_watch.rested() && _doc) _doc->dirty_paint = true;
    for (auto& [id, st] : _iframes) {
        st.watch.tick(dt);
        if (st.watch.rested() && st.doc_keepalive && _doc) st.doc_keepalive->dirty_paint = _doc->dirty_paint = true;
    }
    if (_address.tick_drag(dt)) _dirty_chrome = _dirty_present = true;
    if (_invalid_control && (_invalid_shown_s += dt) > 6.0f) show_validation_message(nullptr, {});
    bool moved = false;

    // 1. Smooth animated zoom (double-tap / keyboard zoom) anchored at focal point
    if (_zoom_animating) {
        float diff = _target_zoom - _zoom;
        float k = 1.0f - std::exp(-dt * 16.0f);
        if (std::fabs(diff) < 0.004f) {
            _zoom = _target_zoom;
            _zoom_animating = false;
        } else {
            _zoom += diff * k;
        }
        _scroll_x = _zoom_anchor_doc_x - _zoom_anchor_x / _zoom;
        _scroll_y = _zoom_anchor_doc_y - (_zoom_anchor_y - chrome_height()) / _zoom;
        _target_scroll_x = _scroll_x;
        _target_scroll_y = _scroll_y;
        clamp_scroll();
        if (!_zoom_animating && !_pinch_active) {
            float settled = std::clamp(_zoom, 0.25f, 3.0f);
            if (std::fabs(settled - _tile_scale) > 0.06f) _tile_scale = settled;
            _dirty_chrome = true;
        }
        moved = true;
    }

    // 2. Kinetic touch inertial fling physics (when no finger is currently touching)
    if (_touches.empty() && _pan_in_container && std::hypot(_vel_x, _vel_y) >= 12.0f) {
        const float friction = std::exp(-dt * 4.5f);
        const bool moving = pan_container(_vel_x * dt, _vel_y * dt);
        _vel_x *= moving ? friction : 0.0f;
        _vel_y *= moving ? friction : 0.0f;
        moved = true;
    } else if (_touches.empty() && std::hypot(_vel_x, _vel_y) >= 12.0f) {
        const float z = std::max(0.1f, _zoom);
        const float vis_w = static_cast<float>(std::max(1, _w)) / z;
        const float vis_h = std::max(1.0f, static_cast<float>(_h) - chrome_height()) / z;
        const float max_x = std::max(0.0f, std::max(_layout_w, _content_w) - vis_w);
        const float max_y = std::max(0.0f, _content_h - vis_h);

        _scroll_x += _vel_x * dt;
        _scroll_y += _vel_y * dt;
        if (_vel_y > 1.0f) _scroll_dir = 1;
        else if (_vel_y < -1.0f) _scroll_dir = -1;

        // Transfer boundary impact into bounded rubber-band overscroll bounce
        if (_scroll_y < 0.0f) {
            _overscroll_y = std::clamp(_overscroll_y - _scroll_y * z * 0.45f, -72.0f, 72.0f);
            _scroll_y = 0.0f;
            _vel_y *= 0.25f;
        } else if (_scroll_y > max_y) {
            _overscroll_y = std::clamp(_overscroll_y - (_scroll_y - max_y) * z * 0.45f, -72.0f, 72.0f);
            _scroll_y = max_y;
            _vel_y *= 0.25f;
        }
        if (_scroll_x < 0.0f) {
            _overscroll_x = std::clamp(_overscroll_x - _scroll_x * z * 0.45f, -72.0f, 72.0f);
            _scroll_x = 0.0f;
            _vel_x *= 0.25f;
        } else if (_scroll_x > max_x) {
            _overscroll_x = std::clamp(_overscroll_x - (_scroll_x - max_x) * z * 0.45f, -72.0f, 72.0f);
            _scroll_x = max_x;
            _vel_x *= 0.25f;
        }
        _target_scroll_x = _scroll_x;
        _target_scroll_y = _scroll_y;

        // Exponential friction decay tuned for snappy mobile feel
        const float friction = std::exp(-dt * 4.5f);
        _vel_x *= friction;
        _vel_y *= friction;
        if (std::hypot(_vel_x, _vel_y) < 12.0f) _vel_x = _vel_y = 0.0f;
        moved = true;
    }

    // 3. Smooth spring snap-back for rubber-band overscroll once released
    if (_touches.empty() && (std::fabs(_overscroll_x) >= 0.25f || std::fabs(_overscroll_y) >= 0.25f)) {
        const float spring = std::exp(-dt * 14.0f);
        _overscroll_x *= spring;
        _overscroll_y *= spring;
        if (std::fabs(_overscroll_x) < 0.25f) _overscroll_x = 0.0f;
        if (std::fabs(_overscroll_y) < 0.25f) _overscroll_y = 0.0f;
        moved = true;
    }

    // 4. Desktop smooth wheel / keyboard scroll easing
    auto ease_axis = [&](float& cur, float target) {
        float diff = target - cur;
        if (std::fabs(diff) >= 0.25f) {
            float step = diff * 0.30f;
            if (std::fabs(step) < 0.5f) step = (diff > 0.0f) ? 0.5f : -0.5f;
            if (std::fabs(step) >= std::fabs(diff)) cur = target;
            else cur += step;
            moved = true;
        } else if (cur != target) {
            cur = target;
            moved = true;
        }
    };
    ease_axis(_scroll_x, _target_scroll_x);
    ease_axis(_scroll_y, _target_scroll_y);
    if (step_smooth_scrolls()) moved = true;
    if (!_scrolling.empty() && _touches.empty() && !moved && (_scroll_quiet_sec -= dt) <= 0.0f)
        for (const NodeRef& n : std::exchange(_scrolling, {})) {
            if (n && snap_to_rest(*n)) note_scrolled(n, false);
            else _js.scroll_ended(n);
        }

    bool left = false;
    if (step_page(dt, left)) moved = true;
    if (left) return true;
    if (_doc) {
        render_dirty_iframes();
        sync_scroll_regions();
    }

    if (moved) {
        clamp_scroll();
        _dirty_present = true;
        sync_js_visual_viewport();
        view_moved();
    }

    if (needs_redraw()) return true;

    // 5. While idle, pre-render 1 off-screen overscan tile per frame at settled scale
    if (allow_idle_prerender && _doc && _page_dl && _page_dl->generation > 0) {
        const float page_h = std::max(1.0f, static_cast<float>(_h) - chrome_height());
        const int tile_w = std::max(1, static_cast<int>(std::ceil(_layout_w * _tile_scale)));
        _tiles.prerender_one_overscan(*_page_dl, _fonts, tile_w, _scroll_y, page_h / std::max(0.1f, _zoom), _scroll_dir, _tile_scale);
    }
    return false;
}

bool Page::wants_images(const Node* n, const ComputedStyle* old_style, const ComputedStyle& st, const ImageCache& images, const std::unordered_set<std::string>& tried) {
    if (st.display == Display::None) return false;
    if ((!old_style || old_style->display == Display::None) && (n->tag == "img" || n->tag == "video" || n->tag == "use")) return true;
    const auto missing = [&](const std::string& url, ImageCors cors = ImageCors::None) { const std::string key = image_key(url, cors); return !key.empty() && !images.count(key) && !tried.count(key); };
    const auto any = [&](const ComputedStyle& s) {
        for (const FillStyleRef* fill : {&s.bg, &s.mask})
            if (*fill) for (const FillImage& i : (*fill)->images) if (missing(i.url, fill == &s.mask ? ImageCors::Anonymous : ImageCors::None)) return true;
        if (s.border_image && missing(s.border_image.p->source.url)) return true;
        if (s.list_image && s.display == Display::ListItem && missing(s.list_image->url)) return true;
        return s.content_parts && std::any_of(s.content_parts->begin(), s.content_parts->end(), [&](const auto& p) { return missing(p.url); });
    };
    if (any(st)) return true;
    for (const auto* pseudo : {&st.before_style, &st.after_style, &st.pseudos->backdrop, &st.marker_style, &st.pseudos->file_button}) if (*pseudo && (*pseudo)->display != Display::None && any(**pseudo)) return true;
    return false;
}

// Whether the boxes stay as they are; adds the node to `repaint` when its box or text runs must be repainted.
bool Page::can_keep_layout(const Node* n, const ComputedStyle& old_style, const ComputedStyle& new_style,
                              std::vector<const Node*>& repaint) const {
    const StyleChange change = compare_styles(old_style, new_style);
    if (change == StyleChange::None) {
        if (svg_vars_changed(*n, old_style, new_style)) repaint.push_back(n);
        return true;
    }
    if (!n->is_element()) return false;
    if (is_svg_part(n, _styles)) {
        repaint.push_back(n);
        return true;
    }
    if (change == StyleChange::Layout) return false;
    const std::string& t = n->tag;
    // Layout gives these boxes or their contents a style of their own
    if (t == "input" || t == "select" || t == "textarea" || t == "svg" || new_style.display == Display::Table) return false;
    const bool lines = old_style.underline || old_style.line_through || old_style.overline || new_style.underline || new_style.line_through || new_style.overline;
    const bool text = old_style.color != new_style.color || lines;
    // List markers have the color only, vertical text has no background
    const bool background = old_style.background != new_style.background;
    if (has_marker(new_style) &&
        (!new_style.background.transparent() || text_lines(_styles, n, &new_style).any())) return false;
    if ((new_style.refers_to_svg() || old_style.refers_to_svg()) && (new_style.mask != old_style.mask || *new_style.clip_path != *old_style.clip_path)) return false; // drawn by the layout
    for (const auto list : {&ComputedStyle::filters, &ComputedStyle::backdrop_filters}) {
        const auto &a = old_style.*list, &b = new_style.*list;
        if (a != b && (ComputedStyle::refers(a) || ComputedStyle::refers(b)) && !(a && b && *a == *b)) return false;
    }
    // Images that are not there have to be loaded first
    for (const FillStyleRef* fill : {&new_style.bg, &new_style.mask})
        if (*fill) for (const FillImage& i : (*fill)->images) if (!i.url.empty() && !_images.count(image_key(i.url, fill == &new_style.mask ? ImageCors::Anonymous : ImageCors::None))) return false;
    if (new_style.border_image && !new_style.border_image.p->source.url.empty() && !_images.count(new_style.border_image.p->source.url)) return false;
    if (background && new_style.writing_mode != WritingMode::HorizontalTb) return false;
    if (text && (new_style.before_style || new_style.after_style || new_style.marker_style || n->shadow_root)) return false;
    // The lines go on in the elements inside, which are repainted along
    std::vector<const Node*> inside;
    if (lines) inside.push_back(n);
    for (size_t i = 0; i < inside.size(); ++i) {
        for (const auto& ch : inside[i]->children) {
            if (!ch->is_element()) continue;
            const auto it = _styles.find(ch.get());
            if (it == _styles.end() || it->second.display == Display::None) continue;
            const ComputedStyle& st = it->second;
            if (st.float_mode != FloatMode::None || st.position == Position::Absolute || st.position == Position::Fixed || st.display == Display::InlineBlock ||
                st.display == Display::InlineFlex || st.display == Display::InlineGrid) continue;
            const std::string& ct = ch->tag;
            if (st.display == Display::Table || st.display == Display::ListItem || st.before_style || st.after_style || ch->shadow_root ||
                ct == "slot" || ct == "input" || ct == "select" || ct == "textarea") return false;
            inside.push_back(ch.get());
        }
    }
    const LayoutBox* box = _layout->find_box(n);
    if (box && box->next_part) return false;
    if (box && box->inline_fragment && (new_style.before_style || new_style.after_style || (!box->lasting && !needs_inline_box(new_style)))) return false;
    if (!box) {
        // Inline text: the runs have a copy of the color and decoration only
        ComputedStyle rest = old_style;
        rest.color = new_style.color;
        rest.underline = new_style.underline;
        rest.line_through = new_style.line_through;
        rest.overline = new_style.overline;
        rest.skip_ink = new_style.skip_ink;
        rest.decoration_style = new_style.decoration_style;
        rest.decoration_color_set = new_style.decoration_color_set;
        rest.decoration_color = new_style.decoration_color;
        rest.decoration_thickness = new_style.decoration_thickness;
        rest.underline_offset = new_style.underline_offset;
        rest.text_ink = new_style.text_ink;
        // Colors of lines that are not there
        for (const BorderSide& side : kBorderSides) if (new_style.*side.width <= 0.0f) rest.*side.color = new_style.*side.color;
        if (new_style.outline_style == BorderStyle::None) rest.outline_color = new_style.outline_color;
        if (new_style.before_style || new_style.after_style || compare_styles(rest, new_style) != StyleChange::None) return false;
    }
    repaint.push_back(n);
    if (inside.size() > 1) repaint.insert(repaint.end(), inside.begin() + 1, inside.end());
    return true;
}

// Copies paint-only changes to the boxes and text runs; false when the text of a node is not where it is expected.
bool Page::repaint_in_place(const std::vector<const Node*>& nodes) {
    std::unordered_map<const Node*, const ComputedStyle*> runs_of;
    std::unordered_set<LayoutBox*> boxes;
    auto box_of = [&](const Node* n) { return const_cast<LayoutBox*>(_layout->find_box(n)); };
    // An inline element has a box on each line, inside the boxes of the inline elements around it
    auto fragments_of = [&](const Node* n) {
        std::vector<LayoutBox*> out, work;
        LayoutBox* around = nullptr;
        for (const Node* p = n->parent; p && (!around || around->inline_fragment); p = p->parent)
            if (LayoutBox* b = box_of(p)) around = b;
        if (around) work.push_back(around);
        while (!work.empty()) {
            LayoutBox* b = work.back();
            work.pop_back();
            for (const auto& ch : b->children) {
                if (!ch->inline_fragment && ch->node && ch->node != around->node) continue; // the parts of an anonymous table have its node
                if (ch->inline_fragment && ch->node == n) out.push_back(ch.get());
                work.push_back(ch.get());
            }
        }
        return out;
    };
    attach_svg_masks(*_doc, _images);
    for (const Node* n : nodes) {
        const auto it = _styles.find(n);
        if (it == _styles.end()) return false;
        const ComputedStyle& st = it->second;
        if (n->tag == "svg" || is_svg_part(n, _styles)) {
            if (!mark_svg(n)) return false;
            continue;
        }
        LayoutBox* box = box_of(n);
        if (box && box->inline_fragment) {
            for (LayoutBox* f : fragments_of(n)) {
                copy_paint_style(f->style.edit(), st);
                if (f->block_part) undecorated(f->style.edit());
                f->attach_fill_images(_images);
                boxes.insert(f);
            }
        } else if (box) {
            copy_paint_style(box->style.edit(), st);
            box->attach_fill_images(_images);
        }
        bool has_text = false;
        for (const auto& ch : n->children) {
            if (!ch->is_text() || trim_view(ch->text).empty()) continue;
            has_text = true;
            if (LayoutBox* tb = box_of(ch.get())) {
                // Text directly in a flex or grid container: a box without background and effects
                const StyleRef before = tb->style;
                ComputedStyle& own = tb->style.edit();
                copy_paint_style(own, st);
                own.background = before->background;
                own.bg = before->bg;
                own.mask = before->mask;
                own.shadows = before->shadows;
                own.opacity = before->opacity;
                boxes.insert(tb);
            }
        }
        // The text of an inline element is in any of the boxes on the lines of its block
        for (const Node* p = n; p && (!box || box->inline_fragment); p = p->parent)
            if (LayoutBox* b = box_of(p)) box = b;
        if (box) boxes.insert(box);
        if (has_text || has_marker(st)) runs_of.emplace(n, &st);
    }
    std::unordered_set<const Node*> found;
    std::vector<LayoutBox*> todo(boxes.begin(), boxes.end());
    while (!todo.empty()) {
        LayoutBox* const box = todo.back();
        todo.pop_back();
        for (const auto& ch : box->children) if (ch->inline_fragment && !boxes.count(ch.get())) todo.push_back(ch.get());
        for (InlineRun& run : box->inline_runs) {
            const auto it = runs_of.find(run.node);
            if (it == runs_of.end()) continue;
            run.color = it->second->color;
            run.ink = it->second->text_ink;
            run.lines = text_lines(_styles, run.node);
            found.insert(run.node);
        }
    }
    return found.size() == runs_of.size();
}

void Page::recompute_styles() {
    _hidden_styles.clear();
    _boxless_styles.clear();
    if (!_doc) return;
    stop_removed();
    bool sheets_came = false;
    if (_doc->stylesheets_dirty || !_sheets_synced) {
        sheets_came = sync_stylesheets();
    }
    _doc->dirty_style.sheets_done();
    _doc->dirty_layout.sheets_done();
    if (!_doc->needs_style_recompute() && !_styles.empty()) return; // the new rules are for nothing in the page
    // Subtree-only restyle (e.g. range slider drag / single-node mutation) or the whole document
    const bool subtrees = !_doc->dirty_style && _doc->has_subtree_dirty_style && !_styles.empty();
    bool need_layout = !subtrees || _doc->dirty_layout.all() || !_layout; // of everything, otherwise of the marked nodes
    bool moves = _doc->dirty_layout || _layout_node_died;
    const auto mark = [&](const Node* n) {
        _doc->mark_layout_dirty(n, true);
        moves = true;
    };
    std::vector<Restyled> restyled;
    std::vector<const Node*> repaint; // changed, but not in a way that moves anything
    std::vector<BoxMove> placed;      // changed in nothing but their place

    std::unordered_map<const Node*, ComputedStyle> before; // where something can change slowly, without the animations
    auto snap = [&](const Node* n, const ComputedStyle& shown) { before.emplace(n, unanimated_style(n, shown)); };
    std::unordered_map<const Node*, ComputedStyle> shown_before; // of what is or becomes animated
    const StyleObserver observe = [&](const Node* n, const ComputedStyle* old_style, const ComputedStyle* new_style) {
        if (new_style && !_doc->resources_dirty && wants_images(n, old_style, *new_style, _images, _attempted_image_keys)) _doc->resources_dirty = need_layout = true;
        if (!need_layout && old_style && new_style && is_animated(n, new_style)) {
            shown_before.emplace(n, *old_style);
        } else if (!need_layout) {
            if (!moves && old_style && new_style && show_insets(n, *new_style, placed)) {
                _doc->dirty_paint = true;
            } else if (!old_style || !new_style || !can_keep_layout(n, *old_style, *new_style, repaint)) {
                mark(n);
                const auto lines = [](const ComputedStyle* st) { return st && (st->underline || st->line_through || st->overline); };
                need_layout = lines(old_style) || lines(new_style); // all text inside shows them
            }
        }
        if (old_style && new_style) note_placed(_effect_watch, n, *old_style, *new_style);
        // A style sheet that arrives must not fade in what had no transition before
        const bool fades = new_style && has_transitions(*new_style) && !_fresh_containers && !(sheets_came && old_style && !has_transitions(*old_style));
        if (old_style && !n->left_page && (fades || _transitions.count(n))) snap(n, *old_style);
    };
    StartingStyles starting;
    if (subtrees) {
        update_styles(*_doc, _author_sheets, media_env(), _styles, &_style_rule_cache, &restyled, observe, &starting);
    } else {
        for (const auto& [n, ps] : _styles) if (!n->left_page && (has_transitions(ps) || _transitions.count(n))) snap(n, ps);
        const StyleMap old = std::exchange(_styles, StyleMap());
        starting.before = &old;
        _styles = compute_styles(*_doc, _author_sheets, media_env(), &_style_rule_cache, &starting);
        _doc->resources_dirty = true;
        restyled.push_back({_doc->root.get(), true});
    }

    take_starting_styles(starting, before, _styles);
    Recolored recolored;
    if (settle_animations(style_scope(_doc.get()), before, shown_before, restyled, !subtrees, recolored)) need_layout = true;
    for (const auto& [n, old_style] : shown_before) {
        if (need_layout) break;
        const auto it = _styles.find(n);
        if (it == _styles.end() || !can_keep_layout(n, old_style, it->second, repaint)) mark(n);
    }
    for (const auto& [n, c] : recolored) {
        if (need_layout) break;
        // The boxes still show the previous style, so compare with any other color
        const auto it = _styles.find(n);
        if (it == _styles.end()) continue;
        ComputedStyle shown = it->second;
        shown.color.r ^= 1;
        if (!can_keep_layout(n, shown, it->second, repaint)) mark(n);
    }
    _doc->dirty_style = false;
    if (need_layout) _doc->dirty_layout = true;
    else if (moves || !repaint_in_place(repaint)) {
        _doc->dirty_layout.by_nodes();
        for (const Node* n : repaint) mark(n);
        for (const BoxMove& m : placed) mark(m.box->node);
    } else {
        move_animated_boxes(placed);
    }
    _doc->dirty_paint = true;
}

// Sets a color that is not the computed one, also where the previous one was inherited, and lists the elements
void Page::set_animated_color(const Node* n, Color color, Recolored& changed, StyleMap& styles) {
    const auto it = styles.find(n);
    if (it == styles.end() || color_eq(it->second.color, color)) return;
    const Color before = it->second.color;
    auto set_pseudo = [&](const Node* of, size_t part, std::shared_ptr<ComputedStyle>& ps) {
        if (!ps || is_in_transition(of, part, "color") || !color_eq(ps->color, before)) return;
        if (ps.use_count() > 1) ps = std::make_shared<ComputedStyle>(*ps);
        ps->color = color;
    };
    std::vector<const Node*> todo{n};
    while (!todo.empty()) {
        const Node* cur = todo.back();
        todo.pop_back();
        const auto cit = styles.find(cur);
        if (cit == styles.end() || !color_eq(cit->second.color, before)) continue;
        if (cur != n)
            if (is_in_transition(cur, kElement, "color")) continue;
        if (const auto an = cur != n ? _animations.find(cur) : _animations.end(); an != _animations.end())
            if (AnimatedPart* own = an->second.parts[0].get(); own && color_eq(own->base.color, before)) own->base.color = color;
        ComputedStyle& st = styles.edit(cur);
        st.color = color;
        set_pseudo(cur, kBefore, st.before_style);
        set_pseudo(cur, kAfter, st.after_style);
        set_pseudo(cur, kMarker, st.marker_style);
        changed.emplace(cur, std::make_pair(before, color)).first->second.second = color; // boxes show the first one
        for (const auto& ch : cur->children)
            if (ch->is_element()) todo.push_back(ch.get());
        if (cur->shadow_root)
            for (const auto& ch : cur->shadow_root->children)
                if (ch->is_element()) todo.push_back(ch.get());
    }
}

// Moves the boxes and texts, generated ones included, to the new color; false when that needs a layout
bool Page::recolor_boxes(const Recolored& changed) {
    if (changed.empty()) return true;
    for (const auto& [n, c] : changed)
        if (n->tag == "input" || n->tag == "select" || n->tag == "textarea" || n->tag == "svg") return false;
    std::vector<LayoutBox*> todo{_layout.get()};
    while (!todo.empty()) {
        LayoutBox* box = todo.back();
        todo.pop_back();
        auto move = [&changed](const Node* n, Color& c) {
            if (n && n->is_text()) n = n->parent;
            if (const auto it = changed.find(n); it != changed.end() && color_eq(c, it->second.first)) c = it->second.second;
        };
        Color own = box->style->color;
        move(box->node, own);
        if (!color_eq(own, box->style->color)) box->style.edit().color = own;
        for (InlineRun& run : box->inline_runs) {
            move(run.node, run.color);
            move(run.lines.under_from, run.lines.under_color);
            move(run.lines.through_from, run.lines.through_color);
            move(run.lines.over_from, run.lines.over_color);
        }
        for (const auto& ch : box->children) todo.push_back(ch.get());
    }
    return true;
}

// Shows an animated opacity or background; false when that needs a layout
bool Page::show_animated_style(const Node* n, const ComputedStyle& old_style, std::vector<const Node*>& repaint, std::vector<BoxMove>& moves) {
    const ComputedStyle& st = _styles.find(n)->second;
    if (!same_transform(old_style, st)) {
        if (!show_effects(const_cast<LayoutBox*>(_layout->find_box(n)), old_style, st, moves)) return false;
        ComputedStyle rest = old_style;
        copy_effects(rest, st);
        return show_animated_style(n, rest, repaint, moves);
    }
    if (can_keep_layout(n, old_style, st, repaint) || show_insets(n, st, moves)) return true;
    auto* box = const_cast<LayoutBox*>(_layout->find_box(n));
    const bool marker = has_marker(st);
    if (!box || box->inline_fragment || box->next_part || (marker && !color_eq(old_style.background, st.background))) return false;
    ComputedStyle rest = old_style;
    rest.opacity = st.opacity;
    rest.background = st.background;
    if (compare_styles(rest, st) != StyleChange::None) return false;
    ComputedStyle& own = box->style.edit();
    own.opacity = st.opacity;
    own.background = st.background;
    return true;
}

// From now on there is no time limit, so what it left out is fetched.
void Page::finish_initial_load() {
    apply_autofocus();
    _initial_load_done = true;
    if (!std::exchange(_images_left_out, false)) return;
    for (const ResourceScope& scope : resource_scopes()) scope.doc->resources_dirty = true;
}

void Page::update() {
    update_page(/*load_page_iframes=*/true);
    note_first_paint();
    trim_images();
    if (fire_image_events() && wants_update()) update_page(/*load_page_iframes=*/true);
}

// Paint Timing 4.1: the first picture of the page that is not blank, and the first with a text or an image
void Page::note_first_paint() {
    if (_first_content || !_page_dl || _page_dl == _paint_seen) return;
    _paint_seen = _page_dl;
    bool any = false;
    const auto look = [&](const std::vector<DrawCmd>& cmds) {
        for (const DrawCmd& c : cmds) {
            any |= c.op <= DrawOp::Image;
            _first_content |= c.op == DrawOp::Text || c.op == DrawOp::Image;
        }
    };
    look(_page_dl->cmds);
    for (const MovingLayer& layer : _page_dl->layers) look(layer.cmds);
    if (any && !std::exchange(_first_paint, true)) _js.page_step("first-paint");
    if (_first_content) _js.page_step("first-contentful-paint");
}

// Tells the page about each <img> whose picture came or failed (HTML 4.8.4.3.5). new Image() reports by itself.
bool Page::fire_image_events(std::optional<uint32_t> only) {
    if (!_image_events_due || !_doc || !_doc->root) return false;
    if (!only) _image_events_due = false;
    std::set<std::pair<uint32_t, std::string_view>> pending;
    for (const auto& [id, fetch] : _pending_async_images) pending.emplace(fetch.frame, fetch.raw_key);
    struct Event { NodeRef node; std::shared_ptr<Image> image; };
    std::vector<Event> events;
    bool changed = false;
    for (const ResourceScope& scope : only ? std::vector{resource_scope(*only)} : resource_scopes()) {
        if (!scope.doc) continue;
        walk_nodes(scope.doc->root.get(), true, [&](Node* node) {
            if (!node->is_element()) return true;
            std::string_view url = object_image(*node);
            const bool object = !url.empty();
            if (!object && node->tag != "img" && node->tag != "use" && node->tag != "image") return true;
            if (!object) url = node->tag == "image" ? svg_href(node) : node->attr("data-resolved-src");
            if (url.empty()) url = trim_view(node->attr("src"));
            const std::string file = node->tag == "use" ? svg_file_key(scope.base, svg_href(node)) : std::string();
            if (node->tag == "use") url = file;
            const std::string key = image_key(url, image_cors_of(*node));
            const uint32_t hash = image_url_hash(url);
            if (url.empty() && node->tag == "img" && node->has_attr("src") && !(node->img_settled && node->img_announced == hash)) { // HTML 4.8.4.3.5, step 10
                node->img_announced = hash;
                events.push_back({node, nullptr});
                return true;
            }
            if (url.empty() || (node->tag == "use" && node->img_announced == hash)) return true;
            const auto it = scope.images->find(key);
            const bool loaded = it != scope.images->end() && it->second && it->second->has_content();
            if (!loaded && (pending.count({scope.frame, key}) || !scope.attempted->count(key))) return true;
            if (node->tag == "img" && node->img_failed == loaded) {
                if (loaded || !is_tracker_host(Url::resolve(scope.base, url).host)) {
                    scope.doc->set_picture_failed(node, !loaded);
                    changed = true;
                }
            }
            if (node->img_announced == hash) return true;
            node->img_announced = hash;
            if (object && node->shows_image != loaded) node->shows_image = loaded, scope.doc->dirty_layout = true;
            // Without its picture it shows ::before and ::after
            if (const auto st = scope.styles->find(node); !loaded && st != scope.styles->end() && (st->second.before_style || st->second.after_style)) scope.doc->dirty_layout = true;
            events.push_back({node, loaded ? it->second : nullptr});
            return true;
        }, false);
    }
    for (Event& e : events) {
        const bool ok = e.image != nullptr;
        if (e.node && _doc && e.node->tag != "img") _js.dispatch_event(e.node, ok ? "load" : "error");
        else if (e.node && _doc) _js.notify_image_loaded(e.node->id, std::move(e.image), ok);
    }
    return changed || !events.empty();
}

bool Page::wants_update() const {
    auto dirty = [](const Document& d) { return d.needs_style_recompute() || d.dirty_layout || d.dirty_paint || d.resources_dirty; };
    if (!_doc) return false;
    return dirty(*_doc) || std::any_of(_iframes.begin(), _iframes.end(), [&](const auto& f) { return f.second.doc_keepalive && dirty(*f.second.doc_keepalive); });
}

bool Page::new_frames_possible() const {
    return _doc->resources_dirty || std::any_of(_iframes.begin(), _iframes.end(), [](const auto& f) {
        const Document* d = f.second.doc_keepalive.get();
        return d && d->_has_iframes && (d->resources_dirty || d->dirty_layout || d->dirty_style);
    });
}

void Page::update_page(bool load_page_iframes) {
    drain_async_fetches();
    if (!_doc) return;
    if (load_page_iframes && (_headless || new_frames_possible())) {
        load_iframes();
    }
    render_dirty_iframes();
    if (_headless && !_load_event_pending && !_pending_async_images.empty()) { // the load waits by itself, and runs events
        await_fetches(kArrivalPatienceMs, false);
        render_dirty_iframes();
    }
    _js.run_scroll_steps();
    if (_doc && _doc->focused_node && !can_focus(_doc->focused_node)) focus_node(nullptr); // HTML 6.6.4: it was hidden or disabled
    if (!_doc) return;

    if (_doc->needs_style_recompute()) {
        recompute_styles();
    }
    if (load_wanted_fonts()) _doc->dirty_layout = true; // those of canvas text, or left over by the initial load
    if (_retry_truncated_layout) _doc->dirty_layout = true;
    _retry_truncated_layout = false;
    if (_doc->dirty_layout || !_layout || _layout_node_died || !_layout_notified || _doc->resources_dirty || !_fonts_synced) {
        if (_doc->resources_dirty || !_fonts_synced) {
            declare_web_fonts();
            collect_visible_images();
            if (_headless && !_load_event_pending && !_pending_async_images.empty()) {
                await_fetches(kArrivalPatienceMs, false);
                if (!_doc) return;
            }
            _fonts_synced = true;
            _doc->resources_dirty = false;
        }
        if (_doc->dirty_layout || !_layout || _layout_node_died) {
            do {
                if (_doc->needs_style_recompute()) recompute_styles(); // for the size of glyphs in a new font
                layout_page();
            } while (load_wanted_fonts());
            _layout_node_died = false;
            report_truncated_layout(_layout.get());
            if (_has_deferred_lazy_images && !_headless && _layout) {
                // Now that layout boxes exist, load any loading="lazy" images near the initial viewport
                collect_visible_images();
            }
            _doc->dirty_layout = false;
            _doc->dirty_paint = true;
            if (!_iframes.empty()) {
                // Re-render any iframe whose laid-out content box size changed from its initial 300x150 default
                render_dirty_iframes();
            }
        }
        rebuild_scrollable_regions();
        _content_w = _layout ? std::max(_layout->border_box.w, _layout->scroll_w) : _layout_w;
        _content_h = _layout ? std::max(_layout->border_box.h, _layout->scroll_h) : _layout_h;
        clamp_scroll();
        if (_find_open && !_find_query.empty()) {
            update_find_matches(false);
        }
        _layout_notified = true;
        _js.run_observers();
        if (!_doc) return;
        for (int pass = 0; pass < 2 && (_doc->needs_style_recompute() || _doc->dirty_layout || _layout_node_died || layout_has_dead_nodes()); ++pass) {
            if (_layout_node_died) _doc->dirty_layout.by_nodes();
            if (_doc->needs_style_recompute()) recompute_styles();
            if (_doc->dirty_layout || !_layout || _layout_node_died) {
                do {
                    if (_doc->needs_style_recompute()) recompute_styles();
                    layout_page();
                } while (load_wanted_fonts());
                _layout_node_died = false;
                report_truncated_layout(_layout.get());
                _doc->dirty_layout = false;
                _doc->dirty_paint = true;
                if (!_iframes.empty()) {
                    render_dirty_iframes();
                }
            }
            rebuild_scrollable_regions();
            _content_w = _layout ? std::max(_layout->border_box.w, _layout->scroll_w) : _layout_w;
            _content_h = _layout ? std::max(_layout->border_box.h, _layout->scroll_h) : _layout_h;
            clamp_scroll();
            if (_find_open && !_find_query.empty()) {
                update_find_matches(false);
            }
        }
    }
    sync_scroll_regions();
    if (_restore_scroll_y >= 0.0f) restore_scroll();
    if (_scroll_to_fragment) scroll_to_fragment();
    if (draw_marked_svgs()) _doc->dirty_paint = true;
    if (_doc->dirty_paint) {
        // Build viewport-independent DisplayList directly into a fresh shared_ptr
        // so page_display_list_snapshot() is truly zero-copy with no concurrent mutation!
        auto next_dl = std::make_shared<DisplayList>();
        next_dl->generation = _dl_gen;
        build_display_list(_layout.get(), *next_dl, false, &_fonts, own_layers(_effect_watch));
        _dl_gen = next_dl->generation;

        // Native modern form input rendering (<input type="color|date|time"> swatches & cues)
        paint_modern_input_widgets(next_dl->cmds);

        // Multi-node text selection highlights & active contenteditable caret
        recompute_selection_visuals();
        for (const Rect& sr : _selection_rects) {
            DisplayList::fill_rect_into(next_dl->top_cmds(), sr, Color::rgba(59, 130, 246, 95), 2.0f);
        }
        Color ce_caret_col = Color::rgb(15, 23, 42);
        _has_ce_caret = compute_contenteditable_caret(_ce_caret_rect, ce_caret_col);
        if (_has_ce_caret) {
            DisplayList::fill_rect_into(next_dl->top_cmds(), _ce_caret_rect, ce_caret_col, 0.0f);
        }

        // Find-in-Page translucent yellow/orange highlight rects over matched InlineRuns
        if (_find_open && !_find_matches.empty()) {
            for (size_t i = 0; i < _find_matches.size(); ++i) {
                const bool is_active = (static_cast<int>(i) == _find_active);
                Color hc = is_active ? Color::rgba(249, 115, 22, 175) : Color::rgba(250, 204, 21, 130);
                DisplayList::fill_rect_into(next_dl->top_cmds(), _find_matches[i].rect, hc, 2.0f);
            }
        }

        _page_dl_snap = next_dl;
        _page_dl = std::move(next_dl);
        _doc->dirty_paint = false;
        _dirty_present = true;
    }
    if (_paints_scrollbars && _scrollbars.tick(scrollbar_geometry(), viewport_bar_style(), scrollbar_clock_ms())) _dirty_chrome = true;
    if (_dirty_chrome) {
        if (_devtools_open) sync_js_console();
        _chrome_cmds.clear();
        if (!_headless) paint_chrome(_chrome_cmds);
        _overlay_cmds.clear();
        paint_overlays(_overlay_cmds);
        if (_paints_scrollbars) _scrollbars.paint(_chrome_cmds, scrollbar_geometry(), viewport_bar_style());
        _chrome_cmds.insert(_chrome_cmds.end(), _overlay_cmds.begin(), _overlay_cmds.end());
        _dirty_chrome = false;
        _dirty_present = true;
    }
}

void Page::paint_chrome(std::vector<DrawCmd>& dst) {
    if (_fills_window) return;
    const float ch = chrome_height();
    const float tbh = tab_bar_height();
    const float tlh = toolbar_height();
    const float fbh = find_bar_height();
    DisplayList::fill_rect_into(dst, {0, 0, static_cast<float>(_w), ch}, Color::rgb(15, 23, 42));
    DisplayList::fill_rect_into(dst, {0, ch - 1.0f, static_cast<float>(_w), 1.0f}, Color::rgb(51, 65, 85));

    // 1. Compact Tab Bar Strip (shown when > 1 tab and not on ultra-small watch viewport)
    if (tbh > 0.0f) {
        DisplayList::fill_rect_into(dst, {0, 0, static_cast<float>(_w), tbh}, Color::rgb(11, 17, 32));
        const int ntabs = static_cast<int>(_tabs.size());
        const float plus_w = 26.0f;
        const float avail_w = std::max(60.0f, static_cast<float>(_w) - plus_w - 12.0f);
        const float tab_w = std::clamp(avail_w / std::max(1, ntabs), 64.0f, 180.0f);
        for (int i = 0; i < ntabs; ++i) {
            float tx = 6.0f + static_cast<float>(i) * (tab_w + 3.0f);
            if (tx + 36.0f > static_cast<float>(_w) - plus_w - 6.0f) break;
            const bool active = (i == _active_tab);
            DisplayList::fill_rect_into(dst, {tx, 3.0f, tab_w, tbh - 4.0f},
                                        active ? Color::rgb(30, 41, 59) : Color::rgb(19, 28, 46), 5.0f);
            if (active) {
                DisplayList::fill_rect_into(dst, {tx + 4.0f, 3.0f, std::max(0.0f, tab_w - 8.0f), 2.0f},
                                            Color::rgb(56, 189, 248));
            }
            std::string label = _browser.tab_label(static_cast<size_t>(i));
            DisplayList::push_clip_into(dst, {tx + 6.0f, 4.0f, std::max(0.0f, tab_w - 24.0f), tbh - 6.0f});
            DrawCmd tt;
            tt.op = DrawOp::Text;
            tt.rect = {tx + 6.0f, 6.0f, std::max(0.0f, tab_w - 24.0f), tbh - 8.0f};
            tt.text = std::move(label);
            tt.color = active ? Color::rgb(241, 245, 249) : Color::rgb(148, 163, 184);
            tt.font_size = 11.5f;
            dst.push_back(std::move(tt));
            DisplayList::pop_clip_into(dst);

            // Close 'x' button on each tab
            DrawCmd xt;
            xt.op = DrawOp::Text;
            xt.rect = {tx + tab_w - 16.0f, 6.0f, 14.0f, tbh - 8.0f};
            xt.text = "x";
            xt.color = Color::rgb(148, 163, 184);
            xt.font_size = 11.5f;
            xt.font_weight = 700;
            dst.push_back(std::move(xt));
        }
        float px = std::min(static_cast<float>(_w) - plus_w - 4.0f,
                            6.0f + static_cast<float>(ntabs) * (tab_w + 3.0f));
        DisplayList::fill_rect_into(dst, {px, 3.0f, plus_w, tbh - 4.0f}, Color::rgb(30, 41, 59), 5.0f);
        DrawCmd pt;
        pt.op = DrawOp::Text;
        pt.rect = {px + 8.0f, 5.0f, 14.0f, tbh - 6.0f};
        pt.text = "+";
        pt.color = Color::rgb(226, 232, 240);
        pt.font_size = 14.0f;
        pt.font_weight = 700;
        dst.push_back(std::move(pt));
    }

    // 2. Navigation Toolbar
    const float pad_y = tbh + (tlh - 28.0f) * 0.5f;
    auto draw_btn = [&](float x, const char* label, bool enabled, Color fg = Color::rgb(226, 232, 240)) {
        DisplayList::fill_rect_into(dst, {x, pad_y, 28, 28}, Color::rgb(30, 41, 59), 6.0f);
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {x + 8, pad_y, 20, 28};
        t.text = label;
        t.color = enabled ? fg : Color::rgb(100, 116, 139);
        t.font_size = 15.0f;
        t.font_weight = 700;
        dst.push_back(std::move(t));
    };

    draw_btn(8, "<", _history_idx > 0);
    draw_btn(42, ">", _history_idx + 1 < static_cast<int>(_history.size()));
    draw_btn(76, "R", _current_url.valid);

    const bool show_zoom = std::fabs(_zoom - _base_zoom) > 0.04f;
    const float zoom_badge_w = show_zoom ? 52.0f : 0.0f;
    const bool show_star = (_w >= 260);
    const bool show_inline_plus = (!show_tab_bar() && !is_touch_device() && _w >= 320);
    float right_used = 12.0f;
    if (show_zoom) right_used += zoom_badge_w + 6.0f;
    if (show_inline_plus) right_used += 34.0f;
    if (show_star) right_used += 34.0f;

    float bar_x = 114.0f;
    float bar_w = std::max(80.0f, static_cast<float>(_w) - bar_x - right_used);
    DisplayList::fill_rect_into(dst, {bar_x, pad_y, bar_w, 28}, Color::rgb(30, 41, 59), 6.0f);
    if (_url_focused) {
        DrawCmd b;
        b.op = DrawOp::BorderRect;
        b.rect = {bar_x, pad_y, bar_w, 28};
        b.radius = 6.0f;
        b.bt = b.br = b.bb = b.bl = 1.5f;
        b.ct = b.cr = b.cb = b.cl = Color::rgb(56, 189, 248);
        dst.push_back(std::move(b));
    }

    _address.paint(dst, _fonts, {bar_x + 10, pad_y, bar_w - 20, 28}, _url_focused);

    float rx = bar_x + bar_w + 6.0f;
    if (show_star) {
        bool bm = _browser.is_current_bookmarked();
        draw_btn(rx, "*", true, bm ? Color::rgb(250, 204, 21) : Color::rgb(148, 163, 184));
        rx += 34.0f;
    }
    if (show_inline_plus) {
        draw_btn(rx, "+", true);
        rx += 34.0f;
    }
    if (show_zoom) {
        DisplayList::fill_rect_into(dst, {rx, pad_y, zoom_badge_w, 28}, Color::rgb(30, 41, 59), 6.0f);
        char zbuf[16];
        std::snprintf(zbuf, sizeof(zbuf), "%d%%", static_cast<int>(std::round(_zoom * 100.0f)));
        DrawCmd zt;
        zt.op = DrawOp::Text;
        zt.rect = {rx + 6, pad_y + 2, zoom_badge_w - 12, 24};
        zt.text = zbuf;
        zt.color = Color::rgb(125, 211, 252);
        zt.font_size = 12.0f;
        zt.font_family = FontFamily::Mono;
        dst.push_back(std::move(zt));
    }

    // 3. Find-in-Page Bar (Ctrl+F)
    if (fbh > 0.0f) {
        const float fy = tbh + tlh;
        DisplayList::fill_rect_into(dst, {0, fy, static_cast<float>(_w), fbh}, Color::rgb(20, 30, 48));
        DisplayList::fill_rect_into(dst, {0, fy, static_cast<float>(_w), 1.0f}, Color::rgb(51, 65, 85));

        float fbar_w = std::clamp(static_cast<float>(_w) - 180.0f, 100.0f, 280.0f);
        DisplayList::fill_rect_into(dst, {10.0f, fy + 5.0f, fbar_w, 26.0f}, Color::rgb(30, 41, 59), 5.0f);
        if (_find_focused) {
            DrawCmd fb;
            fb.op = DrawOp::BorderRect;
            fb.rect = {10.0f, fy + 5.0f, fbar_w, 26.0f};
            fb.radius = 5.0f;
            fb.bt = fb.br = fb.bb = fb.bl = 1.5f;
            fb.ct = fb.cr = fb.cb = fb.cl = Color::rgb(250, 204, 21);
            dst.push_back(std::move(fb));
        }
        DisplayList::push_clip_into(dst, {16.0f, fy + 5.0f, fbar_w - 12.0f, 26.0f});
        DrawCmd ft;
        ft.op = DrawOp::Text;
        ft.rect = {16.0f, fy + 8.0f, fbar_w - 12.0f, 22.0f};
        ft.text = _find_query.empty() ? (_find_focused ? "|" : "Find in page...")
                                      : (_find_focused ? (_find_query + "|") : _find_query);
        ft.color = _find_query.empty() ? Color::rgb(100, 116, 139) : Color::rgb(241, 245, 249);
        ft.font_size = 12.5f;
        ft.font_family = FontFamily::Mono;
        dst.push_back(std::move(ft));
        DisplayList::pop_clip_into(dst);

        char cnt_buf[64];
        if (_find_matches.empty()) {
            std::snprintf(cnt_buf, sizeof(cnt_buf), "0 / 0");
        } else {
            std::snprintf(cnt_buf, sizeof(cnt_buf), "%d / %zu", _find_active + 1, _find_matches.size());
        }
        DrawCmd ct;
        ct.op = DrawOp::Text;
        ct.rect = {10.0f + fbar_w + 10.0f, fy + 9.0f, 64.0f, 20.0f};
        ct.text = cnt_buf;
        ct.color = (!_find_query.empty() && _find_matches.empty()) ? Color::rgb(248, 113, 113)
                                                                   : Color::rgb(203, 213, 225);
        ct.font_size = 12.0f;
        ct.font_family = FontFamily::Mono;
        dst.push_back(std::move(ct));

        float bx = 10.0f + fbar_w + 76.0f;
        auto draw_fbtn = [&](float x, const char* lbl) {
            DisplayList::fill_rect_into(dst, {x, fy + 5.0f, 24.0f, 26.0f}, Color::rgb(30, 41, 59), 5.0f);
            DrawCmd t;
            t.op = DrawOp::Text;
            t.rect = {x + 7.0f, fy + 7.0f, 16.0f, 22.0f};
            t.text = lbl;
            t.color = Color::rgb(226, 232, 240);
            t.font_size = 13.0f;
            t.font_weight = 700;
            dst.push_back(std::move(t));
        };
        draw_fbtn(bx, "<");
        draw_fbtn(bx + 28.0f, ">");
        draw_fbtn(bx + 56.0f, "x");
    }
}

std::string Page::font_document(uint32_t frame) {
    const ResourceScope scope = resource_scope(frame);
    return scope.doc && scope.doc->root ? std::to_string(_id) + '.' + std::to_string(_page_number) + '.' + std::to_string(scope.doc->root->id) + ' ' : std::string();
}

FontFaceDecl Page::font_decl(const FontFaceRule& rule, const Url& base, const DocumentCsp& csp, uint32_t frame) {
    FontFaceDecl d;
    const std::string document = font_document(frame);
    if (document.empty()) return d;
    for (const auto& src : rule.srcs) {
        if (is_local_font(src)) { d.urls.push_back(src); continue; }
        Url u = Url::resolve(base, src);
        csp.upgrade(u);
        if (!u.valid) continue;
        d.urls.push_back(document + u.str());
        _font_sources.emplace(d.urls.back(), FontSource{frame, u.str()});
    }
    d.family = rule.family;
    d.scope = font_scope(_id, frame);
    d.weight_min = rule.weight_min;
    d.weight_max = rule.weight_max;
    d.stretch_min = rule.stretch_min;
    d.stretch_max = rule.stretch_max;
    d.italic = rule.italic;
    d.upright = rule.upright;
    d.auto_weight = rule.auto_weight;
    d.auto_stretch = rule.auto_stretch;
    d.auto_style = rule.auto_style;
    d.ranges = rule.ranges;
    d.size = rule.size;
    d.ascent = rule.ascent;
    d.descent = rule.descent;
    d.line_gap = rule.line_gap;
    return d;
}

void Page::declare_web_fonts() {
    std::vector<FontFaceDecl> decls;
    _font_sources.clear();
    _css_fonts.clear();
    auto declare = [&](const std::vector<Stylesheet>& sheets, const Url& doc_base, const DocumentCsp& csp, uint32_t frame) {
        for (const auto& sheet : sheets) {
            const Url sbase = sheet.base_url.empty() ? doc_base : Url::parse(sheet.base_url);
            for (const auto& ff : sheet.font_faces) {
                FontFaceDecl d = font_decl(ff, sbase.valid ? sbase : doc_base, csp, frame);
                if (ff.family.empty() || d.urls.empty()) continue;
                _css_fonts.push_back({0, d, ff.descriptors});
                decls.push_back(std::move(d));
            }
        }
    };
    declare(_author_sheets, base_url(), csp_of(0u), 0);
    for (const auto& [id, st] : _iframes)
        if (st.doc_keepalive) declare(st.sheets, st.base_url.valid ? st.base_url : st.url, csp_of(*st.doc_keepalive), id);
    declare_script_fonts(decls);
    if (!_fonts.declare_fonts(std::move(decls), _id)) return;
    note_glyph_units();
    for (const ResourceScope& scope : resource_scopes()) scope.doc->dirty_layout = true;
}

// Takes the fonts that text needs, with their requests
void Page::take_wanted_fonts(std::vector<FontLoad>& loads) {
    if (!_initial_load_done && initial_load_remaining_ms() < 3000) return;
    while (_fonts.wants_fonts(_id)) { // a refused one is replaced by the next of its rule
        for (std::string& key : _fonts.take_wanted_fonts(_id)) {
            const auto of = _font_sources.find(key);
            const ResourceScope scope = of == _font_sources.end() ? ResourceScope{} : resource_scope(of->second.frame);
            HttpRequest req;
            if (scope.doc && scoped_request(scope, Url::parse(of->second.url), RequestDestination::Font, RequestMode::Cors, req)) loads.push_back({std::move(key), std::move(req)});
            else _fonts.finish_font(key, nullptr);
        }
    }
}

// A layout for a script starts the requests and does not wait for them
void Page::request_wanted_fonts() {
#ifndef BRWSR_KRNL
    if (!_headless) {
        load_wanted_fonts();
        return;
    }
    const size_t before = _requested_fonts.size();
    take_wanted_fonts(_requested_fonts);
    for (size_t i = before; i < _requested_fonts.size(); ++i) _requested_fonts[i].done = _http.prefetch(_requested_fonts[i].req);
#endif
}

// Those whose requests have ended are for the next script, as they are in a window
void Page::take_arrived_fonts() {
    std::vector<FontLoad> arrived, rest;
    for (FontLoad& l : _requested_fonts) (l.done && l.done->load(std::memory_order_acquire) ? arrived : rest).push_back(std::move(l));
    _requested_fonts = std::move(rest);
    if (!arrived.empty()) load_fonts(arrived);
}

bool Page::load_wanted_fonts() {
    std::vector<FontLoad> loads = std::exchange(_requested_fonts, {});
    take_wanted_fonts(loads);
    if (!_headless) {
        // The text is shown in another font until its own arrives
        for (FontLoad& l : loads) _pending_async_fonts[_http.fetch_async_shared(l.req, 6)] = std::move(l.key);
        return false;
    }
    if (loads.empty()) return false;
    load_fonts(loads);
    return true;
}

void Page::load_fonts(std::vector<FontLoad>& loads) {
    std::vector<HttpRequest> reqs;
    for (FontLoad& l : loads) reqs.push_back(std::move(l.req));
    const auto fetched = _http.fetch_batch_shared(reqs, 8);
    std::vector<std::shared_ptr<const PreparedFont>> fonts(reqs.size());
    global_thread_pool().parallel_for(reqs.size(), [&](size_t i) {
        if (fetched[i] && fetched[i]->ok()) fonts[i] = FontEngine::prepare_font(fetched[i]->body.data(), fetched[i]->body.size());
    }, 4);
    for (size_t i = 0; i < reqs.size(); ++i) {
        if (!fonts[i]) log_console("[fonts] Not loaded: " + loads[i].key.substr(loads[i].key.find(' ') + 1, 200));
        _fonts.finish_font(loads[i].key, std::move(fonts[i]));
        // A frame may have been laid out for a script before
        if (const auto of = _font_sources.find(loads[i].key); of != _font_sources.end())
            if (const ResourceScope scope = resource_scope(of->second.frame); scope.doc) scope.doc->dirty_layout = true;
    }
    note_glyph_units();
}

namespace {
constexpr float kFrameSideMax = 16384.0f; // a frame is drawn as one texture
}

// Of the document that the node is in
const LayoutBox* Page::layout_around(const Node& n) const {
    if (!n.owner_doc || n.owner_doc == _doc.get()) return _layout.get();
    for (const auto& kv : _iframes) if (kv.second.doc_keepalive.get() == n.owner_doc) return kv.second.layout.get();
    return nullptr;
}

void Page::frame_size(const Node& frame, int& w, int& h) const {
    const LayoutBox* layout = layout_around(frame);
    const LayoutBox* box = layout ? layout->find_box(&frame) : nullptr;
    if (!box) return;
    const float fw = box->content_box.w / box->style->zoom, fh = box->content_box.h / box->style->zoom; // its picture is scaled
    w = static_cast<int>(std::clamp(fw, 0.0f, kFrameSideMax));
    h = static_cast<int>(std::clamp(fh, 0.0f, kFrameSideMax));
}

bool Page::fit_frame(Node& frame, IframeState& st) {
    int w = st.width, h = st.height;
    frame_size(frame, w, h);
    if (w == st.width && h == st.height) return false;
    st.width = w;
    st.height = h;
    _js.frame_resized(frame, w, h);
    st.sheets_synced = false;
    st.loaded_sheet_keys.clear(); // sheets are parsed for one size, see parse_css
    return true;
}

bool Page::sync_iframe_stylesheets(Node* iframe_node, IframeState& st, int64_t deadline_ms) {
    if (!iframe_node || !iframe_node->iframe_doc || !iframe_node->iframe_doc->root) return false;
    Document* sdoc = iframe_node->iframe_doc.get();
    if (!sdoc->stylesheets_dirty && st.sheets_synced) return false;
    sdoc->stylesheets_dirty = false;
    st.sheets_synced = true;

    const MediaEnv menv = frame_env(st, iframe_node->id);
    const Url& ibase = st.base_url.valid ? st.base_url : st.url;
    if (!sync_shadow_sheets(resource_scope(iframe_node->id), menv, deadline_ms <= 0 || mono_ms() < deadline_ms)) st.sheets_synced = false;
    const std::string doc_base_str = base_url().str();
    auto fnv1a_key = [&doc_base_str](const char* prefix, std::string_view s) -> std::string {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : doc_base_str) {
            h ^= static_cast<uint64_t>(c);
            h *= 1099511628211ULL;
        }
        h ^= 0xFFULL;
        h *= 1099511628211ULL;
        for (unsigned char c : s) {
            h ^= static_cast<uint64_t>(c);
            h *= 1099511628211ULL;
        }
        return std::string(prefix) + std::to_string(s.size()) + ":" + std::to_string(h);
    };

    struct SheetSlot { bool is_inline = false; std::string text_or_url; std::string key; std::string base; };
    std::vector<SheetSlot> slots;
    std::vector<HttpRequest> css_reqs;
    const uint32_t client_id = _js.responsible_document_id(*iframe_node->iframe_doc);
    const Url client = client_url(client_id);

    walk_nodes(sdoc->root.get(), false, [&](Node* node) {
        if (node->is_element()) {
            if (node->tag == "noscript" || node->tag == "template") return false;
            if (is_css_style(*node)) {
                if (!node->has_attr("media") || eval_media_query(node->attr("media"), menv)) {
                    std::string txt = node->text_content();
                    if (!csp_of(*node).allows_inline("style-src-elem", _js.element_nonce(*node), txt)) return true;
                    if (const SheetRules* changed = node->changed_sheet(txt)) txt = changed->text();
                    std::string k = fnv1a_key("inline:", txt);
                    slots.push_back({true, std::move(txt), std::move(k), {}});
                }
            } else if (node->tag == "link" && node->has_attr("href") && !node->has_attr("disabled")) {
                std::string rel = ascii_lower(node->attr("rel"));
                bool is_css = false;
                for (auto tok : split_ws(rel)) if (tok == "stylesheet") { is_css = true; break; }
                if (is_css && (!node->has_attr("media") || eval_media_query(node->attr("media"), menv))) {
                    Url cu = Url::resolve(ibase, node->attr("href"));
                    if (is_url_allowed_from(client, cu) && !is_tracker_host(cu.host)) {
                        HttpRequest req = page_request(cu, RequestDestination::Style, RequestMode::NoCors, client, element_referrer_policy(*node, client_referrer_policy(client_id)), static_cast<uint32_t>(iframe_node->iframe_doc->root->id));
                        if (!csp_admits(req, *node)) return true;
                        std::string ustr = req.url.str();
                        if (const SheetRules* changed = node->changed_sheet(node->attr("href"))) {
                            std::string txt = changed->text(), k = fnv1a_key("changed:", txt) + ustr;
                            slots.push_back({true, std::move(txt), std::move(k), ustr});
                            return true;
                        }
                        slots.push_back({false, ustr, sheet_key(ustr, sdoc->encoding), {}});
                        css_reqs.push_back(std::move(req));
                        apply_crossorigin(css_reqs.back().policy, node->has_attr("crossorigin"), node->attr("crossorigin"));
                    }
                }
            }
        }
        // CSS Scoping L1 §3: Shadow DOM <style>/<link> are scoped to their shadow tree
        // and collected per-host in compute_styles() — never into the light-document cascade.
        return true;
    });

    for (const auto& sheet : sdoc->adopted_sheets)
        if (const std::string& css = sheet->text(); !css.empty()) slots.push_back({true, css, fnv1a_key("adopted:", css), {}});

    std::vector<std::string> new_keys;
    new_keys.reserve(slots.size());
    for (const auto& s : slots) new_keys.push_back(s.key);
    if (new_keys == st.loaded_sheet_keys) return false;
    st.loaded_sheet_keys = std::move(new_keys);

    const std::vector<Stylesheet> before = std::exchange(st.sheets, {});
    st.sheets.reserve(slots.size());
    const bool late = !css_reqs.empty() && deadline_ms > 0 && mono_ms() >= deadline_ms;
    auto css_res = (css_reqs.empty() || late) ? FetchedMap{} : fetch_resources(css_reqs, 6);
    if (late) { // the linked sheets follow with the next update
        st.sheets_synced = false;
        st.loaded_sheet_keys.clear();
    }
    const std::string ibase_str = ibase.str();
    SheetMap parsed;
    for (const auto& slot : slots) {
        if (slot.is_inline) {
            parsed.try_emplace(slot.key, parse_css(slot.text_or_url, menv, slot.base.empty() ? ibase_str : slot.base));
        } else {
            auto it = css_res.find(slot.text_or_url);
            if (it != css_res.end() && it->second && it->second->ok() && !it->second->body.empty()) {
                std::string eff_base = it->second->final_url.valid ? it->second->final_url.str() : slot.text_or_url;
                parsed.try_emplace(slot.key, parse_sheet(*it->second, sdoc->encoding, menv, eff_base));
            } else if (it != css_res.end() && !(it->second && it->second->ok())) {
                _failed_sheet_urls.insert(slot.text_or_url);
            }
        }
    }
    std::vector<std::string> keys;
    for (const SheetSlot& slot : slots) keys.push_back(slot.key);
    if (!add_with_imports(keys, resource_scope(iframe_node->id), menv, &parsed, deadline_ms <= 0 || mono_ms() < deadline_ms, st.sheets)) {
        st.sheets_synced = false;
        st.loaded_sheet_keys.clear();
    }
    st.rule_cache.clear();
    if (st.styles.empty() || !mark_changed_rules(*sdoc, before, st.sheets)) sdoc->dirty_style = true;
    st.sheets_came = true;
    sdoc->dirty_layout = true;
    sdoc->dirty_paint = true;
    declare_web_fonts();
    return true;
}

size_t Page::run_iframe_scripts(uint32_t iframe_nid, int64_t deadline_ms, bool allow_remote, bool blocking_only) {
    if (!_doc || !_js.available()) return 0;
    const int64_t per_iframe_start = mono_ms();
    const auto phase = [](const Document::InsertedScript& s) { // as in run_scripts()
        const bool async = s.node && s.node->has_attr("async"), defer = s.node && s.node->has_attr("defer");
        if (s.is_module) return async ? 2 : 1;
        return !s.has_src ? 0 : async ? 2 : defer ? 1 : 0;
    };

    size_t total_ran = 0;
    for (int round = 0; round < 6; ++round) {
        const int64_t rnow = mono_ms();
        if ((rnow - per_iframe_start) >= kPerIframeScriptBudgetMs ||
            (deadline_ms > 0 && rnow >= deadline_ms)) {
            break;
        }
        Node* cur_n = _doc ? _doc->find_by_node_id(iframe_nid) : nullptr;
        if (!cur_n || !in_page(*cur_n) || !cur_n->iframe_doc || !cur_n->iframe_doc->root || !cur_n->iframe_doc->sandbox.allows("allow-scripts")) break;
        auto sit0 = _iframes.find(iframe_nid);
        if (sit0 == _iframes.end()) break;
        const Url iframe_base_url = sit0->second.base_url.valid ? sit0->second.base_url : sit0->second.url;

        const std::shared_ptr<Document> doc = cur_n->iframe_doc;
        size_t events = 0;
        if (!blocking_only) {
            size_t seen = sit0->second.sheet_events_seen;
            events = fire_sheet_events(*doc, seen);
            sit0 = _iframes.find(iframe_nid);
            if (!shown_frame(iframe_nid, doc.get()) || sit0->second.doc_keepalive != doc) break; // a handler has taken it away
            sit0->second.sheet_events_seen = seen;
        }
        start_script_fetches();
        auto scripts = take_scripts(*doc, blocking_only);
        if (scripts.empty() && events) continue;
        if (scripts.empty()) break;

        // HTML5 §4.12.1.1: classic scripts first, then defer/module, then async
        std::stable_sort(scripts.begin(), scripts.end(), [&](const auto& a, const auto& b) { return phase(a) < phase(b); });

        // Batch-fetch all non-tracker external scripts in parallel
        std::vector<HttpRequest> sc_reqs;
        const Url client = client_url(_js.responsible_document_id(*doc));
        std::unordered_map<uint32_t, std::string> script_urls; // as requested
        const LoadingNodes loading(*this);
        for (const auto& s : scripts)
            if (s.node) _loading_nodes.push_back(s.node->id);
        for (const auto& s : scripts) {
            const Node* sc = s.node;
            if (!sc || !s.has_src) continue;
            std::string_view raw_src = trim_view(s.src);
            if (raw_src.empty() || ascii_istarts_with(raw_src, "blob:")) continue;
            Url su = Url::resolve(iframe_base_url, raw_src);
            if (!allow_remote && (su.scheme == "http" || su.scheme == "https")) continue;
            HttpRequest req;
            if (!script_request(*sc, s.is_module, su, iframe_nid, req)) continue;
            script_urls[sc->id] = req.url.str();
            sc_reqs.push_back(std::move(req));
        }
        auto sc_res = (sc_reqs.empty() || (deadline_ms > 0 && mono_ms() >= deadline_ms))
            ? FetchedMap{} : fetch_resources(sc_reqs, 8);

        size_t ran_in_round = 0;
        size_t taken = 0;
        for (; taken < scripts.size(); ++taken) {
            const auto& s = scripts[taken];
            const int64_t now = mono_ms();
            if ((now - per_iframe_start) >= kPerIframeScriptBudgetMs ||
                (deadline_ms > 0 && now >= deadline_ms)) {
                break;
            }
            // Re-resolve iframe element, iframe state, and script node each iteration
            // because earlier scripts can mutate/remove DOM nodes or navigate the iframe.
            Node* rn = shown_frame(iframe_nid, doc.get());
            if (!rn) break;
            auto sit = _iframes.find(iframe_nid);
            if (sit == _iframes.end()) break;
            Node* sc = s.node;
            if (!sc || sc->owner_doc != doc.get()) continue; // HTML: not in another document
            const uint32_t sc_id = sc->id;
            const bool is_module = s.is_module, has_src = s.has_src;
            std::string code;
            Url sc_url = iframe_base_url;
            bool fetch_failed = false;
            if (has_src) {
                std::string_view raw_src = trim_view(s.src);
                if (raw_src.empty()) {
                    fetch_failed = true;
                } else if (ascii_istarts_with(raw_src, "blob:")) {
                    if (!csp_of(*sc).allows("script-src-elem", raw_src, _js.element_nonce(*sc), sc->parser_inserted)) fetch_failed = true;
                    else if (!_js.resolve_blob_url(raw_src, code)) fetch_failed = true;
                } else {
                    Url su = Url::resolve(iframe_base_url, raw_src);
                    if (!is_url_allowed_from(client, su) || is_tracker_host(su.host)) {
                        fetch_failed = true;
                    } else {
                        auto it = sc_res.find(script_urls[sc_id]);
                        if (it == sc_res.end() || !it->second || !it->second->ok() ||
                            (sc->has_attr("integrity") &&
                             !verify_sri(sc->attr("integrity"), it->second->body.data(), it->second->body.size()))) {
                            fetch_failed = true;
                        } else {
                            sc_url = it->second->final_url.valid ? it->second->final_url : su;
                            code = script_text(*it->second, sc, *sc->owner_doc, is_module);
                        }
                    }
                }
            } else {
                code = sc->text_content();
                if (!script_allowed(*sc, {}, code)) continue;
            }
            if (fetch_failed) {
                ++ran_in_round;
                _js.dispatch_event(sc, "error");
                continue;
            }
            if (code.empty()) {
                if (has_src) _js.dispatch_event(sc, "load");
                continue;
            }
            ++ran_in_round;
            std::string err;
            // Preserve the iframe document's URL (including query parameters & hash) as its
            // window.location; only module scripts need the script URL as module base_url.
            const std::string eval_url = is_module ? sc_url.str() : sit->second.url.str();
            const std::shared_ptr<DocumentParser> parser = blocking_only ? sit->second.parser : nullptr;
            std::optional<DocumentParser::ScriptRun> written;
            if (parser) written.emplace(*parser);
            std::optional<JsEngine::RunningScript> running(std::in_place, _js, sc, is_module);
            const bool muted = has_src && !is_module && !script_error_readable(sc, sc_url.str(), client);
            const bool ok = _js.eval_in_iframe(rn, code, eval_url, &err, is_module);
            running.reset();
            written.reset();
            start_script_fetches();
            if (!ok && !err.empty())
                if (const Node* frame = _doc ? _doc->find_by_node_id(iframe_nid) : nullptr) script_failed(sc_url.str(), err, muted, frame);
            if (has_src) {
                Node* sc2 = shown_frame(iframe_nid, doc.get()) ? doc->find_by_node_id(sc_id) : nullptr;
                if (sc2) _js.dispatch_event(sc2, "load");
            }
        }
        doc->inserted_scripts.insert(doc->inserted_scripts.begin(), scripts.begin() + static_cast<std::ptrdiff_t>(taken), scripts.end()); // no time for these
        total_ran += ran_in_round;
        if (ran_in_round == 0) break;
    }
    return total_ran;
}

// What scripts have put into the frames since these were loaded
void Page::run_frame_scripts(int64_t deadline_ms) {
    std::vector<uint32_t> shown;
    shown.reserve(_iframes.size());
    for (const auto& [id, _] : _iframes) shown.push_back(id);
    for (const uint32_t id : shown) {
        if (mono_ms() >= deadline_ms || has_pending_navigation()) break;
        run_iframe_scripts(id, deadline_ms, true);
    }
}

// HTML 4.8.5: a frame without an address keeps the blank document that it starts with; scripts may fill it
bool Page::adopt_blank_frame(Node* frame) {
    if (!frame->iframe_doc || !frame->iframe_doc->root || _iframes.count(frame->id) || _frame_navs.count(frame->id) || frame->has_attr("srcdoc")) return false;
    const std::string_view src = trim_view(frame->attr("src"));
    const Url address = Url::resolve(base_around(*frame), src);
    if (!src.empty() && address.scheme != "about") return false;
    show_blank_frame(*frame);
    _iframes[frame->id].load_event = !src.empty();
    return true;
}

// As if what the element asks for had loaded already
void Page::show_blank_frame(Node& frame) {
    const Url base = base_around(frame);
    IframeState st;
    if (frame.has_attr("srcdoc")) st.loaded_key = "srcdoc:" + std::string(frame.attr("srcdoc"));
    else if (const std::string_view src = trim_view(frame.attr("src")); !src.empty()) st.loaded_key = "src:" + Url::resolve(base, src).str();
    st.loaded_nav_gen = frame.iframe_nav_gen;
    st.url = Url::parse("about:blank");
    st.base_url = st.around_base = base;
    csp_of(*frame.iframe_doc); // it starts with what its maker has now
    st.doc_keepalive = frame.iframe_doc;
    frame.iframe_doc->mark_dirty();
    _iframes[frame.id] = std::move(st);
    _frame_navs.erase(frame.id);
    _frame_bases.erase(frame.id);
}

// HTML "about base URL": what a frame loads next, or its blank document, has the base from when that began
Url Page::base_around(const Node& frame) const {
    const auto it = _frame_bases.find(frame.id);
    return it != _frame_bases.end() && it->second.nav_gen == frame.iframe_nav_gen ? it->second.url : document_base(frame);
}

// The address of the document is about to change, which is none for the frames that are to load
void Page::keep_frame_bases(const Document& doc) {
    if (!doc._has_iframes || !doc.root) return;
    walk_nodes(doc.root.get(), true, [&](Node* n) {
        if (!n->is_element() || n->tag != "iframe") return true;
        const auto shown = _iframes.find(n->id);
        if (shown == _iframes.end() || shown->second.loaded_nav_gen != n->iframe_nav_gen) _frame_bases[n->id] = {n->iframe_nav_gen, base_around(*n)};
        return true;
    });
}

// HTML "URL and history update steps" in a frame
void Page::frame_url_changed(Node& frame, const Url& url) {
    const auto it = _iframes.find(frame.id);
    if (!url.valid || it == _iframes.end() || !frame.iframe_doc || it->second.doc_keepalive != frame.iframe_doc) return;
    const Document& doc = *frame.iframe_doc;
    keep_frame_bases(doc);
    IframeState& st = it->second;
    st.url = url;
    if (url.scheme != "about") {
        st.around_base = url;
        st.around_base.query_encoding = doc.encoding;
        st.base_url = st.around_base;
        take_base(doc, st.around_base, st.base_url);
        if (const auto own = _frame_urls.find(doc.root->id); own != _frame_urls.end() && own->second.valid) own->second = url;
    }
    _js.frame_address_changed(frame, url.str());
}

// styles_only: a layout waits for who needs it, unless the styles depend on the sizes of containers
void Page::flush_iframe_layout_if_dirty(Node* target_node, bool styles_only) {
    if (!target_node || !target_node->owner_doc || target_node->owner_doc == _doc.get() || !_doc) return;
    Document* target_doc = target_node->owner_doc;
    if (Node* around = containing_frame(target_doc); around && around->owner_doc != _doc.get()) flush_iframe_layout_if_dirty(around); // its size comes from there
    if (std::none_of(_iframes.begin(), _iframes.end(), [&](const auto& kv) { return kv.second.doc_keepalive.get() == target_doc; })) {
        Node* frame = _js.frame_element(*target_doc);
        if (!frame || !in_page(*frame) || !adopt_blank_frame(frame)) return;
    }
    for (auto& kv : _iframes) {
        if (kv.second.doc_keepalive.get() != target_doc) continue;
        Node* iframe_node = _doc->find_by_node_id(kv.first);
        if (!iframe_node || !iframe_node->iframe_doc || !iframe_node->iframe_doc->root) return;
        IframeState& st = kv.second;
        if (fit_frame(*iframe_node, st)) {
            target_doc->dirty_style = true;
            target_doc->dirty_layout = true;
        }
        if (target_doc->stylesheets_dirty || !st.sheets_synced) {
            sync_iframe_stylesheets(iframe_node, st, mono_ms() + 2000);
        }
        if (!st.layout || st.styles.empty() || target_doc->needs_style_recompute() || target_doc->dirty_layout) {
            MediaEnv menv = frame_env(st, iframe_node->id);
            if (st.styles.empty() || target_doc->needs_style_recompute()) {
                restyle_frame(*target_doc, st, menv);
                target_doc->dirty_layout = target_doc->resources_dirty = true;
            }
            if ((!st.layout || target_doc->dirty_layout) && (!styles_only || !target_doc->containers.empty())) {
                layout_frame(*target_doc, st, menv);
                st.retry_truncated_layout = st.layout && st.layout->truncated;
                target_doc->dirty_layout = false;
                target_doc->dirty_paint = true;
                request_wanted_fonts();
            }
        }
        return;
    }
}

// A frame that is to load
static constexpr const char* kBlank = "<!doctype html><html><head></head><body></body></html>";

struct Page::PendingFrame {
    NodeRef node;
    std::string key;
    uint32_t nav_gen = 0;
    std::string html;
    Url url;
    bool need_fetch = false;
    bool navigated = false; // by a link or form, with `req`
    HttpRequest req;
    uint32_t client_document = 0;
    int priority = 0; // 0 = local/same-origin, 1 = visible cross-origin, 2 = hidden/zero-size cross-origin
    Sandbox sandbox;
    std::string csp; // of its header
    ReferrerPolicy referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin;
    Encoding encoding = Encoding::Utf8;
    std::shared_ptr<const HttpResponse> response;
    std::string script; // of a javascript: address
    std::optional<DocumentCsp> policies; // of the document that it came from
    std::optional<bool> shows; // read_frame(), once that is done
    bool preloaded = false;
    void show(const BlobFile* file); // in place of an answer from the network
    void refuse(); // for an address that fails or is refused: an empty document of no origin, which has a load event
};

void Page::PendingFrame::show(const BlobFile* file) {
    if (!file) return refuse();
    auto res = std::make_shared<HttpResponse>();
    res->status = 200;
    res->final_url = url;
    res->body.assign(file->bytes.begin(), file->bytes.end());
    res->content_type = file->type;
    res->headers["x-content-type-options"] = "nosniff"; // without a type it is text
    response = std::move(res);
}

void Page::PendingFrame::refuse() {
    html = kBlank;
    sandbox = {true, {}};
}

// A document whose frames load now
struct Page::FrameHost {
    uint32_t frame = 0; // the element around it, 0 = the page
    std::shared_ptr<Document> doc; // not for the page
    bool loads = false; // its load event follows those of its frames
    std::vector<PendingFrame> pending;
    std::vector<uint32_t> shown; // frames that are there already; new ones may be in them
    size_t next = 0;
};

// HTML 4.8.5: no frame for the address of a document around it
bool Page::shown_around(uint32_t frame, const Url& url) const {
    const std::string address = url.str(false);
    const auto same = [&](const Url& other) { return other.str(false) == address; };
    for (const Node* n = frame ? _doc->find_by_node_id(frame) : nullptr; n; n = containing_frame(n->owner_doc))
        if (const auto it = _iframes.find(n->id); it != _iframes.end() && same(it->second.url)) return true;
    return same(_current_url);
}

std::vector<std::string> Page::frame_ancestors(const Node& frame) const {
    std::vector<std::string> origins;
    const Document* doc = frame.owner_doc;
    for (const Node* n = containing_frame(doc); n; doc = n->owner_doc, n = containing_frame(doc))
        origins.push_back(document_origin(client_url(_js.responsible_document_id(*doc))));
    origins.push_back(document_origin(_current_url));
    return origins;
}

// Finds the frames of a document that are to load, and asks for them
void Page::collect_frames(FrameHost& host, int64_t deadline, bool allow_remote) {
    const ResourceScope scope = resource_scope(host.frame);
    if (!scope.doc || !scope.doc->root || !scope.doc->_has_iframes) return;
    const Url client = client_url(scope.client), address = host.frame ? _iframes.at(host.frame).url : _current_url;
    const StyleMap& styles = *scope.styles;
    std::vector<NodeRef> blank_loaded;
    walk_nodes(scope.doc->root.get(), true, [&](Node* n) {
        // HTML5 §4.12.2 / §4.12.3: inert <template> and <noscript> (when scripting is active)
        if (n->is_element() && (n->tag == "noscript" || n->tag == "template")) return false;
        if (!n->is_element() || n->tag != "iframe") return true;
        const bool adopted = adopt_blank_frame(n); // or a script that asked for its layout did it
        const auto loaded = _iframes.find(n->id);
        const bool there = loaded != _iframes.end();
        if (there && std::exchange(loaded->second.load_event, false)) blank_loaded.push_back(n);
        if (there) host.shown.push_back(n->id);
        if (adopted) return true;
        PendingFrame item;
        item.node = n;
        item.nav_gen = n->iframe_nav_gen;
        item.url = address;
        item.sandbox = sandbox_of(*n);
        auto nav = _frame_navs.find(n->id);
        if (nav != _frame_navs.end() && nav->second.nav_gen != n->iframe_nav_gen) {
            _frame_navs.erase(nav);
            nav = _frame_navs.end();
        }
        if (nav != _frame_navs.end()) {
            item.key = "nav:" + std::to_string(n->id) + ":" + std::to_string(n->iframe_nav_gen);
            if (there && loaded->second.loaded_key == item.key) return true;
            item.navigated = true;
            item.req = nav->second.req;
            item.client_document = nav->second.client_document;
            item.url = item.req.url;
            if (item.url.scheme == "about") item.html = kBlank;
            else if (item.url.scheme == "blob") item.show(nav->second.file.get());
        } else if (n->has_attr("srcdoc")) {
            item.key = "srcdoc:" + std::string(n->attr("srcdoc"));
            if (there && loaded->second.loaded_key == item.key && loaded->second.loaded_nav_gen == n->iframe_nav_gen) return true;
            item.html = n->attr("srcdoc");
            item.url = Url::parse("about:srcdoc");
            if (item.html.empty()) item.html = kBlank;
        } else {
            const std::string raw(n->attr("src"));
            if (raw.empty()) return true;
            item.url = Url::resolve(_frame_bases.count(n->id) ? base_around(*n) : scope.base, raw);
            item.key = "src:" + item.url.str();
            if (there && loaded->second.loaded_key == item.key && loaded->second.loaded_nav_gen == n->iframe_nav_gen) return true;
            if (item.url.scheme == "about") item.html = kBlank;
            else if (is_javascript_url(raw)) item.script = javascript_url_code(raw);
            else if (item.url.valid && shown_around(host.frame, item.url)) return true;
            else if (!may_frame(*n, client, item.url)) item.refuse();
            else if (item.url.scheme == "blob") item.show(take_frame_blob(*n, item.url).get());
        }
        item.need_fetch = item.html.empty() && item.script.empty() && !item.response;
        if (item.need_fetch && !allow_remote) {
            _frames_left = true;
            return true;
        }
        float w = -1.0f, h = -1.0f;
        bool hidden = n->has_attr("hidden");
        if (n->has_attr("width") && parse_float(n->attr("width"), w)) hidden |= w <= 1.0f;
        if (n->has_attr("height") && parse_float(n->attr("height"), h)) hidden |= h <= 1.0f;
        if (const auto it = styles.find(n); it != styles.end()) hidden |= it->second.display == Display::None || !it->second.visible;
        if (!hidden && n->has_attr("style")) {
            const std::string style = ascii_lower(n->attr("style"));
            for (const char* off : {"display:none", "display: none", "visibility:hidden", "visibility: hidden"}) hidden |= style.find(off) != style.npos;
        }
        const bool same_origin = !item.need_fetch || ascii_ieq(item.url.host, _current_url.host);
        const bool same_site = same_origin || urls_same_site(_current_url, item.url);
        // Hidden frames of other sites (sign-on, telemetry) wait until the page is there, those of the same site do not
        if (!_initial_load_done && item.need_fetch && hidden && !same_site) {
            _frames_left = true;
            return false;
        }
        item.priority = same_origin ? 0 : hidden ? (same_site ? 1 : 2) : (same_site ? 0 : 1);
        host.pending.push_back(std::move(item));
        return true;
    }, false);
    for (const NodeRef& n : blank_loaded) {
        if (n && n->connected) _js.dispatch_iframe_window_event(n, "load");
        if (n && n->connected) _js.dispatch_event(n, "load");
    }

    std::erase_if(host.pending, [&](PendingFrame& item) { // the document that is there may ask to stay
        const auto it = item.node ? _iframes.find(item.node->id) : _iframes.end();
        if (it == _iframes.end() || !item.script.empty() || may_leave(item.node)) return false;
        it->second.loaded_key = item.key;
        it->second.loaded_nav_gen = item.nav_gen;
        return true;
    });
    std::stable_sort(host.pending.begin(), host.pending.end(), [](const PendingFrame& a, const PendingFrame& b) { return a.priority < b.priority; });
    const auto fetch = [&](bool hidden, int at_once) {
        std::vector<HttpRequest> reqs;
        std::vector<PendingFrame*> frames;
        for (PendingFrame& item : host.pending) {
            if (!item.need_fetch || item.navigated || (item.priority >= 2) != hidden) continue;
            reqs.push_back(page_request(item.url, RequestDestination::Iframe, RequestMode::Navigate, client,
                                        element_referrer_policy(*item.node, client_referrer_policy(scope.client)), host.doc ? static_cast<uint32_t>(host.doc->root->id) : 0u));
            reqs.back().policy.csp = redirect_csp(csp_of(*item.node), RequestDestination::Iframe);
            frames.push_back(&item);
        }
        if (reqs.empty()) return;
        auto responses = _http.fetch_batch_shared(reqs, at_once);
        for (size_t i = 0; i < frames.size(); ++i) frames[i]->response = std::move(responses[i]);
    };
    if (mono_ms() < deadline) fetch(false, 6);
    if (deadline - mono_ms() >= 1500) fetch(true, 4);
    // What they need is asked for now, as one starts after the other. Those without a policy of their own have that of their maker
    for (PendingFrame& item : host.pending) {
        if (!item.need_fetch || !item.response || !item.node) continue;
        item.shows = read_frame(item);
        if (!*item.shows || !item.sandbox.allows("allow-scripts") || (item.url.scheme != "http" && item.url.scheme != "https")) continue;
        Url from = item.url;
        from.query_encoding = item.encoding;
        DocumentCsp csp{nullptr, item.url.origin()};
        if (!item.csp.empty()) csp.append(item.csp);
        preload_html_subresources(item.html, {item.url, from, item.sandbox.allows("allow-same-origin") ? item.url : Url{}, std::move(csp), item.referrer_policy});
        item.preloaded = true;
    }
}

std::shared_ptr<const BlobFile> Page::take_frame_blob(Node& frame, const Url& url) {
    std::shared_ptr<const BlobFile> file;
    std::erase_if(frame.owner_doc->blob_frames, [&](const Document::BlobFrame& b) {
        if (b.frame != &frame) return false;
        if (b.nav_gen == frame.iframe_nav_gen) file = b.file;
        return true;
    });
    return file ? file : _js.read_blob(node_document_id(frame), url.str(false));
}

// The document around it says which frames it holds, and about:blank is asked for nowhere
bool Page::may_frame(const Node& frame, const Url& client, const Url& url) {
    if (!url.valid || !is_url_allowed_from(client, url) || !is_pna_allowed(_current_url, url) || is_tracker_host(url.host)) return false;
    if (url.scheme == "about" || csp_of(frame).allows("frame-src", url.str())) return true;
    log_console("[security] Blocked iframe by CSP frame-src: " + url.str());
    return false;
}

// HTML 7.4.2.3.2: a javascript: address runs in the document that the frame shows; a string is the next document
bool Page::start_script_frame(PendingFrame& item, int64_t deadline, bool allow_remote) {
    Node* n = item.node;
    if (!n) return false;
    const uint32_t id = static_cast<uint32_t>(n->id);
    const std::string code = std::exchange(item.script, {});
    const bool first = !_iframes.count(id); // has a load event, whatever the script does
    if (first && n->iframe_doc) {
        show_blank_frame(*n);
    } else if (first) {
        PendingFrame blank = item;
        blank.url = Url::parse("about:blank");
        blank.html = kBlank;
        if (!start_frame(blank, deadline, allow_remote) || !(n = item.node)) return false;
    }
    IframeState& st = _iframes.at(id);
    st.loaded_key = item.key;
    st.loaded_nav_gen = item.nav_gen;
    const std::shared_ptr<Document> doc = st.doc_keepalive;
    const uint32_t outer = _js.responsible_document_id(*n->owner_doc), inner = _js.responsible_document_id(*doc);
    const std::string origin = document_origin(client_url(inner));
    if (outer != inner && (origin == "null" || origin != document_origin(client_url(outer)))) return first;
    if (!doc->sandbox.allows("allow-scripts")) return first;
    if (!csp_of(*n).allows("script-src-elem", "")) {
        log_console("[security] Blocked javascript: URL by Content-Security-Policy");
        return first;
    }
    std::string err;
    std::optional<std::string> text;
    const std::string address = st.url.str();
    if (!_js.eval_in_iframe(n, code, address, &err, false, &text) && !err.empty() && item.node) script_failed(address, err, false, item.node);
    n = item.node;
    if (!n || !shown_frame(id, doc.get()) || n->iframe_nav_gen != item.nav_gen) return false;
    if (!text) return first;
    item.html = text->empty() ? kBlank : std::move(*text);
    item.url = _iframes.at(id).url;
    item.policies = csp_of(*doc);
    item.referrer_policy = client_referrer_policy(inner);
    return start_frame(item, deadline, allow_remote);
}

// What came for a frame, as markup. False if there is no document in it
bool Page::read_frame(PendingFrame& item) {
    if (!item.need_fetch && !item.response) return true;
    const HttpResponse* res = item.response.get();
    if (!item.node || (res && (res->status == 204 || res->status == 205))) return false;
    if (res && res->final_url.valid) item.url = res->final_url;
    if (!res || res->status == 0) {
        item.refuse();
    } else if (!is_framing_allowed(res->headers, item.url, frame_ancestors(*item.node))) {
        log_console("[security] Blocked iframe by X-Frame-Options / CSP frame-ancestors: " + item.url.str());
        item.refuse();
    } else {
        const Document& around = *item.node->owner_doc;
        const Url& client = client_url(_js.responsible_document_id(around));
        const bool same_origin = client.valid && item.sandbox.allows("allow-same-origin") && (item.url.scheme == "blob" || item.url.origin() == client.origin());
        item.html = page_markup(*res, item.url, item.encoding, same_origin ? around.encoding : Encoding::None);
        if (const auto rit = res->headers.find("referrer-policy"); rit != res->headers.end()) item.referrer_policy = parse_referrer_policy(rit->second);
        if (const auto cit = res->headers.find("content-security-policy"); cit != res->headers.end()) item.csp = cit->second;
    }
    return true;
}

// Shows the document of a frame and runs its scripts. False if there is none, or its scripts took the frame away
bool Page::start_frame(PendingFrame& item, int64_t deadline, bool allow_remote) {
    if (item.need_fetch) {
        if (!item.response && mono_ms() >= deadline) {
            _frames_left = true;
            return false;
        }
        if (item.navigated) item.response = _http.fetch_shared(item.req, 8);
    }
    if (!item.shows) item.shows = read_frame(item);
    if (!*item.shows) return false;
    if (item.node) leave_document(item.node);
    Node* n = item.node;
    if (!n || !in_page(*n)) return false;
    auto sdoc = std::make_unique<Document>();
    sdoc->url_hash = item.url.fragment;
    sdoc->encoding = item.encoding;
    sdoc->join_page(*_doc);
    sdoc->sandbox = item.sandbox;
    if (item.need_fetch && item.response && (item.url.scheme == "http" || item.url.scheme == "https")) {
        sdoc->referrer = item.response->referrer;
        sdoc->last_modified = last_modified_of(*item.response);
    } else {
        const uint32_t around = _js.responsible_document_id(*n->owner_doc);
        sdoc->referrer = local_document_referrer(client_url(around).str(), element_referrer_policy(*n, client_referrer_policy(around)));
        if (item.url.scheme == "about" && !n->has_attr("srcdoc") && !sdoc->referrer.empty()) sdoc->referrer = client_url(around).str();
    }

    const bool srcdoc = !item.navigated && n->has_attr("srcdoc");
    IframeState st;
    st.loaded_key = std::move(item.key);
    st.scroll_to_fragment = !sdoc->url_hash.empty();
    st.loaded_nav_gen = item.nav_gen;
    st.url = item.url;
    st.base_url = srcdoc || item.url.scheme == "about" ? base_around(*n) : item.url;
    _frame_bases.erase(n->id);
    st.base_url.query_encoding = item.encoding;
    st.around_base = st.base_url;
    sdoc->is_srcdoc = srcdoc;
    st.parser = std::make_shared<DocumentParser>(*sdoc, item.html, item.sandbox.allows("allow-scripts"));
    if (const auto before = _iframes.find(n->id); before != _iframes.end()) st.width = before->second.width, st.height = before->second.height;
    flushed_layout(*n); // its scripts ask for the size at once
    frame_size(*n, st.width, st.height);

    // The old document goes before the new one is there, so nobody who hears of its nodes sees half a frame
    const uint32_t id = n->id;
    {
        std::shared_ptr<Document> old_doc = std::move(n->iframe_doc);
        _iframes.erase(id);
        old_doc.reset();
    }

    const uint32_t blank_owner = item.navigated ? item.client_document : _js.blank_frame_owner(*n);
    n->iframe_doc = std::shared_ptr<Document>(std::move(sdoc));
    const std::shared_ptr<Document> doc = st.doc_keepalive = n->iframe_doc;
    doc->first_blank = !item.navigated && !srcdoc && st.url.scheme == "about";
    // about:blank, about:srcdoc and blob: have the origin of another document, a sandboxed frame an opaque one
    const bool inherits = srcdoc || st.url.scheme == "about";
    const Url frame_url = !item.sandbox.allows("allow-same-origin") ? Url{} : inherits || st.url.scheme == "blob" ? client_url(blank_owner) : st.url;
    _frame_urls[doc->root->id] = frame_url;
    // HTML "policy container": a document without an address of its own has the policies of the one that made it
    DocumentCsp csp{nullptr, st.url.origin()};
    if (item.policies) csp = *item.policies;
    else if (inherits || st.url.scheme == "data" || st.url.scheme == "blob") csp = csp_of(blank_owner);
    else if (!item.csp.empty()) csp.append(item.csp);
    _frame_csps[doc->root->id] = {std::move(csp), {}};
    _frame_referrer_policies[doc->root->id] = inherits ? client_referrer_policy(blank_owner) : item.referrer_policy;
    auto& saved = (_iframes[id] = std::move(st));
    if (item.sandbox.allows("allow-scripts") && (allow_remote || !item.need_fetch) && !item.preloaded) {
        const uint32_t client = _js.responsible_document_id(*doc);
        preload_html_subresources(item.html, {saved.url, saved.base_url, client_url(client), csp_of(static_cast<uint32_t>(doc->root->id)), client_referrer_policy(client)});
    }
    sync_iframe_stylesheets(n, saved, deadline);
    {
        MediaEnv menv = frame_env(saved, id);
        restyle_frame(*doc, saved, menv);
        layout_frame(*doc, saved, menv);
        report_truncated_layout(saved.layout.get());
        doc->dirty_style = false;
        doc->has_subtree_dirty_style = false;
        doc->dirty_layout = false;
    }
    const std::string address = saved.url.str();
    _js.frame_loaded(n, address, saved.width, saved.height);

    const int64_t script_deadline = item.need_fetch ? deadline : mono_ms() + kPerIframeScriptBudgetMs;
    run_frame_markup(id, script_deadline, allow_remote || !item.need_fetch);
    become_interactive(id, doc.get());
    run_iframe_scripts(id, script_deadline, allow_remote || !item.need_fetch);
    dispatch_content_loaded(id, doc.get());
    run_iframe_scripts(id, script_deadline, allow_remote || !item.need_fetch);
    return shown_frame(id, doc.get());
}

// The element of a frame, if that still shows this document. One that a script took out of the page shows none
Node* Page::shown_frame(uint32_t id, const Document* doc) const {
    Node* n = _doc ? _doc->find_by_node_id(id) : nullptr;
    return n && n->iframe_doc.get() == doc && doc->root && _iframes.count(id) && in_page(*n) ? n : nullptr;
}

void Page::become_interactive(uint32_t frame, const Document* doc) {
    if (Node* n = shown_frame(frame, doc)) _js.page_step("domInteractive", n), _js.set_ready_state(n, "interactive");
}

void Page::dispatch_content_loaded(uint32_t frame, const Document* doc) {
    Node* n = shown_frame(frame, doc);
    if (!n) return;
    _js.page_step("domContentLoadedEventStart", n);
    _js.dispatch_event(doc->root.get(), "DOMContentLoaded");
    if ((n = shown_frame(frame, doc))) _js.page_step("domContentLoadedEventEnd", n);
}

void Page::finish_frame(const FrameHost& host) {
    const auto shown = [&] { return shown_frame(host.frame, host.doc.get()); };
    if (Node* n = shown()) _js.page_step("domComplete", n), _js.set_ready_state(n, "complete");
    if (Node* n = shown()) _js.page_step("loadEventStart", n), _js.dispatch_iframe_window_event(n, "load");
    if (Node* n = shown()) _js.page_step("loadEventEnd", n);
    if (Node* n = shown_frame(host.frame, host.doc.get())) _js.dispatch_event(n, "load");
    // Drawn again with what the scripts did
    if (Node* n = shown_frame(host.frame, host.doc.get())) {
        n->iframe_doc->mark_dirty();
        n->owner_doc->dirty_layout = n->owner_doc->dirty_paint = true;
    }
    _doc->dirty_layout = _doc->dirty_paint = true;
}

// Loads the frames of the page, and of its frames: depth is a list here, not stack
void Page::load_iframes(bool allow_remote) {
    if (!_doc || !_doc->root || (!_doc->_has_iframes && _iframes.empty())) return;
    const int64_t start = mono_ms();
    int64_t budget = (_headless || _initial_load_done) ? 6000 : 1500;
    if (!_initial_load_done) budget = std::min(std::max<int64_t>(0, kInitialLoadIframeBudgetMs - _iframe_load_ms), initial_load_remaining_ms());
    const int64_t deadline = start + budget;
    allow_remote = allow_remote && budget > 0;
    _frames_left = false;
    std::vector<FrameHost> hosts(1);
    collect_frames(hosts.back(), deadline, allow_remote);
    const auto enter = [&](uint32_t frame, bool loads) {
        FrameHost inner;
        inner.frame = frame;
        inner.loads = loads;
        if (const auto it = _iframes.find(frame); it != _iframes.end()) inner.doc = it->second.doc_keepalive;
        if (inner.doc && shown_frame(frame, inner.doc.get())) collect_frames(inner, deadline, allow_remote);
        if (inner.loads || !inner.pending.empty() || !inner.shown.empty()) hosts.push_back(std::move(inner));
    };
    bool loaded = false;
    while (!hosts.empty() && _doc) {
        FrameHost& host = hosts.back();
        if (host.frame && !shown_frame(host.frame, host.doc.get())) {
            hosts.pop_back(); // taken away, and its frames with it
        } else if (host.next < host.pending.size()) {
            PendingFrame& item = host.pending[host.next++];
            const uint32_t id = item.node ? static_cast<uint32_t>(item.node->id) : 0u;
            loaded = true;
            if (id && (item.script.empty() ? start_frame(item, deadline, allow_remote) : start_script_frame(item, deadline, allow_remote))) enter(id, true);
        } else if (!host.shown.empty()) {
            const uint32_t id = host.shown.back();
            host.shown.pop_back();
            const bool again = std::any_of(host.pending.begin(), host.pending.end(), [&](const PendingFrame& p) { return p.node && p.node->id == id; });
            if (!again) enter(id, run_opened_document(id, deadline));
        } else {
            const FrameHost done = std::move(host);
            hosts.pop_back();
            if (!done.loads || !shown_frame(done.frame, done.doc.get())) continue;
            _iframes.at(done.frame).load_waits = true;
            done.doc->resources_dirty = true; // again with the styles of what its scripts did
            collect_images(resource_scope(done.frame));
            finish_frames();
        }
    }
    if (loaded && !_initial_load_done) _iframe_load_ms += mono_ms() - start;
    render_dirty_iframes();
}

// The load event of a frame comes after those of its images and frames
void Page::finish_frames() {
    const auto waits = [&] {
        std::vector<uint32_t> ids;
        for (const auto& [id, st] : _iframes) if (st.load_waits) ids.push_back(id);
        return ids;
    };
    for (std::vector<uint32_t> waiting; _doc && !(waiting = waits()).empty() && !has_any_pending_navigation();) {
        std::unordered_set<uint32_t> held;
        const auto hold = [&](uint32_t frame) { // and those around it
            for (const Node* n = _doc->find_by_node_id(frame); n && held.insert(n->id).second; n = containing_frame(n->owner_doc)) {}
        };
        for (const auto& [id, image] : _pending_async_images) if (image.frame && image.delays_load) hold(image.frame);
        for (const PendingScript& s : _pending_scripts) if (s.frame) hold(s.frame);
        for (const uint32_t id : waiting)
            if (const Node* n = _doc->find_by_node_id(id)) if (const Node* around = containing_frame(n->owner_doc)) hold(around->id);
        std::vector<Node*> ready;
        for (const uint32_t id : waiting) {
            Node* n = _doc->find_by_node_id(id);
            if (!n) _iframes.at(id).load_waits = false;
            else if (!held.count(id)) ready.push_back(n);
        }
        if (ready.empty()) return;
        const auto first = *std::min_element(ready.begin(), ready.end(), [](const Node* a, const Node* b) { return a->id < b->id; });
        FrameHost host;
        host.frame = first->id;
        if (fire_image_events(host.frame)) continue; // its handlers may have started others
        const auto it = _iframes.find(host.frame);
        if (it == _iframes.end()) continue;
        it->second.load_waits = false;
        host.doc = it->second.doc_keepalive;
        finish_frame(host);
        if (host.doc && host.doc->root) print_loaded(static_cast<uint32_t>(host.doc->root->id));
    }
}

// Lays out from the page inwards, for the sizes, and draws from the inside outwards: a frame is a picture in what is around it
void Page::render_dirty_iframes() {
    if (!_doc || !_doc->root || _iframes.empty()) return;
    std::vector<std::pair<size_t, uint32_t>> order;
    for (auto it = _iframes.begin(); it != _iframes.end();) {
        const Node* n = _doc->find_by_node_id(it->first);
        if (!n || !n->is_element() || n->tag != "iframe" || !in_page(*n) || !n->iframe_doc || !n->iframe_doc->root) {
            _fonts_synced = false; // without its fonts
            it = _iframes.erase(it); // one that was removed loads again when it is inserted
            continue;
        }
        it->second.doc_keepalive = n->iframe_doc;
        size_t depth = 0;
        for (const Node* up = containing_frame(n->owner_doc); up; up = containing_frame(up->owner_doc)) ++depth;
        order.emplace_back(depth, it->first);
        ++it;
    }
    std::sort(order.begin(), order.end());
    const auto each = [&](const auto& entry, auto&& work) {
        const auto it = _iframes.find(entry.second);
        Node* n = it != _iframes.end() ? _doc->find_by_node_id(entry.second) : nullptr;
        if (n && n->iframe_doc && n->iframe_doc->root) work(*n, it->second);
    };
    for (auto it = order.begin(); it != order.end(); ++it) each(*it, [&](Node& n, IframeState& st) { lay_out_frame(n, st); });
    for (auto it = order.rbegin(); it != order.rend(); ++it) each(*it, [&](Node& n, IframeState& st) { draw_frame(n, st); });
}

void Page::lay_out_frame(Node& n, IframeState& st) {
    Document* sdoc = n.iframe_doc.get();
    const bool size_changed = fit_frame(n, st);
    if (sdoc->stylesheets_dirty || !st.sheets_synced) sync_iframe_stylesheets(&n, st, mono_ms() + 2000);
    // Animations out of view wait for it, and for their end
    const Node* outer = &n;
    while (const Node* up = containing_frame(outer->owner_doc)) outer = up;
    if (st.animated && sdoc->shown && !size_changed && !st.retry_truncated_layout && !sdoc->needs_style_recompute() && !sdoc->resources_dirty &&
        (_has_active_animations || !_transitions.empty()) && !is_near_view(outer)) return;
    st.animated = false;
    if (st.retry_truncated_layout) sdoc->dirty_layout = true;
    st.retry_truncated_layout = false;
    if (sdoc->shown && st.layout && !size_changed && !sdoc->needs_style_recompute() && !sdoc->dirty_layout && !sdoc->dirty_paint && !sdoc->resources_dirty) return;
    const MediaEnv menv = frame_env(st, n.id);
    if (st.styles.empty() || size_changed || sdoc->needs_style_recompute()) {
        if (size_changed) sdoc->dirty_style = true;
        restyle_frame(*sdoc, st, menv);
        sdoc->dirty_layout = sdoc->resources_dirty = true;
    }
    if (std::exchange(sdoc->resources_dirty, false)) collect_images(resource_scope(n.id));
    if (!st.layout || size_changed || sdoc->dirty_layout) {
        do {
            if (sdoc->needs_style_recompute()) restyle_frame(*sdoc, st, menv);
            layout_frame(*sdoc, st, menv);
        } while (load_wanted_fonts());
        sdoc->dirty_layout = false;
        report_truncated_layout(st.layout.get());
    }
    if (const Node* target = nullptr; st.scroll_to_fragment && st.layout && find_fragment(*sdoc, *st.layout, target)) {
        Rect r;
        st.scroll_y = target && st.layout->node_rect(target, r) ? r.y : 0.0f;
        st.scroll_to_fragment = false;
    }
    st.scroll_y = std::clamp(st.scroll_y, 0.0f, st.max_scroll_y());
    if (st.scroll_y != st.window_scroll_y) {
        st.window_scroll_y = st.scroll_y;
        _js.set_frame_scroll(&n, st.scroll_y);
        note_scrolled(sdoc->root.get(), _headless);
    }
    _regions_dirty = true;
    sdoc->dirty_paint = true;
}

// Three quarters of what the renderer keeps are for all documents, and for one texture as much as four windows
OwnLayer Page::own_layers(EffectWatch& watch) {
    if (!_on_gpu) return {};
    const double per_px = static_cast<double>(_tile_scale) * static_cast<double>(_tile_scale), window = static_cast<double>(_w) * static_cast<double>(_h);
    double others = _effect_watch.used() - watch.used();
    for (const auto& [id, st] : _iframes) others += st.watch.used();
    return watch.start(static_cast<double>(GlRenderer::kMaxLayerBytes / 4u * 3u / 4u) / per_px - others, 4.0 * window / per_px);
}

void Page::draw_frame(Node& n, IframeState& st) {
    Document* sdoc = n.iframe_doc.get();
    if (!st.layout || (sdoc->shown && (st.animated || !sdoc->dirty_paint))) return;
    auto list = std::make_shared<DisplayList>();
    // CSS Color Adjustment 1 §2.4: the canvas is seen through only in the same scheme
    const StyleScope around = style_scope(static_cast<const Document*>(n.owner_doc));
    const auto own = around.styles ? around.styles->find(&n) : _styles.end();
    const bool same_scheme = st.layout->style->dark == (around.styles && own != around.styles->end() && own->second.dark);
    build_display_list(st.layout.get(), *list, /*transparent_canvas=*/same_scheme, &_fonts, own_layers(st.watch));
    flatten_layers(*list, st.scroll_y, static_cast<float>(st.width), static_cast<float>(st.height));
    sdoc->shown = std::move(list);
    sdoc->dirty_paint = false;
    n.owner_doc->dirty_paint = _doc->dirty_paint = true;
}

void Page::busy_nodes(std::vector<uint32_t>& ids) const {
    ids = _loading_nodes;
    const auto add = [&](const NodeRef& n) { if (n) ids.push_back(n->id); };
    const auto add_waiting = [&](const Document& d) {
        for (const auto& s : d.inserted_scripts) add(s.node);
        for (const auto* list : {&d.inserted_media, &d.removed_media, &d.image_changes}) for (const NodeRef& n : *list) add(n);
    };
    if (_doc) add_waiting(*_doc);
    for (const auto& kv : _iframes)
        if (kv.second.doc_keepalive) add_waiting(*kv.second.doc_keepalive);
    for (const NodeRef& n : _media_to_load) add(n);
    add(_js.current_script());
    for (const PendingScript& s : _pending_scripts) add(s.node);
    for (const auto& kv : _pending_async_media) ids.push_back(kv.second.node_id);
    for (const auto& kv : _image_loads) ids.push_back(kv.first);
    for (const auto& kv : _attached_streams) ids.push_back(kv.first);
    // One whose sources all failed waits for the page to add another
    const auto no_source = [](const MediaElementPlayer& p) { return p.network_state == 3 && !p.failed_sources.empty() && p.sources_told == p.failed_sources.size(); };
    for (const auto& kv : _media_players)
        if (kv.second && (!kv.second->paused || (kv.second->play_waiting && !no_source(*kv.second)) || (kv.second->is_live_stream() && kv.second->ready_state == 0 && kv.second->network_state == 2))) ids.push_back(kv.first);
    for (const NodeRef& n : {_dnd.candidate, _dnd.source, _dnd.current_target}) add(n);
    for (const auto& t : _touches) add(t.target);
    for (const NodeRef& n : _script_links) add(n);
    if (_scrubbing_media) ids.push_back(_scrubbing_media->id);
}

MediaElementPlayer* Page::ensure_media_player(Node* node) {
    if (!node || !node->is_element() || (node->tag != "audio" && node->tag != "video")) return nullptr;
    auto& slot = _media_players[node->id];
    if (!slot) {
        slot = std::make_unique<MediaElementPlayer>();
        slot->muted = node->has_attr("muted");
        slot->loop = node->has_attr("loop");
    }
    return slot.get();
}

// What the element plays: its src or the first <source> that may work
std::string Page::media_source(const Node& node, const MediaElementPlayer& player, const Url& base, std::string& mime_hint) const {
    if (!node.attr("src").empty()) return std::string(node.attr("src"));
    const auto& failed = player.failed_sources;
    for (const auto& ch : node.children) {
        if (!ch->is_element() || ch->tag != "source" || !ch->has_attr("src")) continue;
        const std::string_view type = trim_view(ch->attr("type"));
        if (!type.empty() && play_support(type) == MediaSupport::No) continue;
        if (std::find(failed.begin(), failed.end(), Url::resolve(base, ch->attr("src")).str()) != failed.end()) continue;
        if (mime_hint.empty()) mime_hint = std::string(type);
        return std::string(ch->attr("src"));
    }
    return {};
}

void Page::start_media_element(NodeRef node, bool allow_async, bool allow_remote) {
    if (ascii_ieq(trim_view(node->attr("preload")), "none")) {
        const auto it = _media_players.find(node->id);
        const MediaElementPlayer* mp = it == _media_players.end() ? nullptr : it->second.get();
        const bool held = mp && mp->network_state == 1 && mp->ready_state == 0; // then autoplay comes too late
        if (!(mp && (mp->play_waiting || !mp->paused)) && (held || !node->has_attr("autoplay"))) return hold_media_element(node);
    }
    load_media_element(node, {}, allow_async, allow_remote);
}

// HTML 4.8.11.5, "waiting state": the element has chosen what it will play and asks for nothing
void Page::hold_media_element(NodeRef node) {
    MediaElementPlayer* mp = ensure_media_player(node);
    if (!mp) return;
    std::string mime_hint;
    const Url base = document_base(*node);
    const std::string raw = media_source(*node, *mp, base, mime_hint);
    if (raw.empty() || ascii_istarts_with(raw, "blob:")) return;
    const std::string address = Url::resolve(base, raw).str();
    if (mp->network_state != 0 && mp->current_src == address) return;
    mp->pause();
    mp->clear();
    mp->current_src = address;
    mp->network_state = 1;
    _held_media.push_back(node);
}

void Page::load_media_element(NodeRef node, std::string_view override_src, bool allow_async,
                                 bool allow_remote) {
    MediaElementPlayer* mp = ensure_media_player(node);
    if (!mp) return;
    std::string mime_hint(node->attr("type"));
    const bool from_list = override_src.empty() && node->attr("src").empty();
    const Url base = !node->owner_doc || node->owner_doc == _doc.get() ? base_url() : document_base(*node);
    const std::string raw = override_src.empty() ? media_source(*node, *mp, base, mime_hint) : std::string(override_src);
    if (raw.empty() || ascii_istarts_with(raw, "blob:")) return;
    const uint32_t client_id = node_document_id(*node);
    const Url& client = client_url(client_id);
    HttpRequest req = page_request(Url::resolve(base, raw), node->tag == "audio" ? RequestDestination::Audio : RequestDestination::Video, RequestMode::NoCors,
                                   client, client_referrer_policy(client_id), node->owner_doc && node->owner_doc != _doc.get() ? static_cast<uint32_t>(node->owner_doc->root->id) : 0u);
    const Url& u = req.url;
    const std::string ustr = u.str();
    // HTML 4.8.11.5: a <source> that fails hands over to the next one
    const auto failed = [&] {
        mp->network_state = 3;
        if (!from_list) return;
        mp->failed_sources.push_back(ustr);
        load_media_element(node, {}, allow_async, allow_remote);
    };
    if (!is_url_allowed_from(client, u) || is_tracker_host(u.host) || !csp_admits(req, *node)) {
        if (mp->network_state == 3 && mp->current_src == ustr && override_src.empty()) return;
        const bool waits = from_list && mp->play_waiting; // for the next one
        mp->pause();
        mp->clear();
        mp->play_waiting = waits;
        mp->current_src = ustr;
        return failed();
    }
    const bool is_remote = (u.scheme == "http" || u.scheme == "https");
    if (!allow_remote && is_remote) return;
    if ((mp->ready_state > 0 || mp->is_live_stream() || (mp->network_state == 3 && override_src.empty())) && mp->current_src == ustr) return;
    if (!_initial_load_done && is_remote &&
        initial_load_elapsed_ms() >= kInitialLoadTotalBudgetMs) return;
    if (!mp->current_src.empty() && mp->current_src != ustr) {
        mp->stop_live_stream();
        mp->ready_state = 0;
        mp->current_time = 0.0;
    }
    mp->current_src = ustr;
    mp->error_sent = false;
    apply_crossorigin(req.policy, node->has_attr("crossorigin"), node->attr("crossorigin"));
#ifndef BRWSR_KRNL
    if (is_remote && node->tag == "audio") {
        // Use bounded incremental live HTTP streaming for remote <audio> streams
        // (Icecast/Shoutcast MP3/AAC/Ogg/FLAC/WAV and extensionless live endpoints)
        // so infinite radio streams start playing immediately without buffering to EOF.
        std::string p_low = ascii_lower(u.path);
        std::string m_low = ascii_lower(mime_hint);
        auto ends_with_ci = [](const std::string& s, std::string_view suf) {
            return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
        };
        const bool needs_container_demux =
            ends_with_ci(p_low, ".mp4") || ends_with_ci(p_low, ".m4a") || ends_with_ci(p_low, ".m4v") ||
            ends_with_ci(p_low, ".webm") || ends_with_ci(p_low, ".mkv") ||
            ends_with_ci(p_low, ".m3u8") || ends_with_ci(p_low, ".mpd") ||
            m_low.find("mp4") != std::string::npos || m_low.find("webm") != std::string::npos ||
            m_low.find("mpegurl") != std::string::npos;
        if (!needs_container_demux) {
            if (mp->start_live_stream(_http.all(), u, node, mime_hint, &req.policy)) {
                if (node->has_attr("autoplay")) {
                    if (!mp->play_waiting) mp->play();
                    _js.dispatch_event(node, "play");
                }
                mp->sync_node_ui(node);
                if (_doc) { _doc->dirty_paint = true; _dirty_present = true; }
                return;
            }
        }
    }
#endif
    if (allow_async && !_headless && is_remote) {
        for (const auto& kv : _pending_async_media) {
            if (kv.second.node_id == node->id && kv.second.url == ustr) return;
        }
        mp->network_state = 2;
        uint64_t fid = _http.fetch_async_shared(req, 6);
        _pending_async_media[fid] = PendingMediaFetch{node->id, ustr};
        return;
    }
    std::shared_ptr<const HttpResponse> res;
    std::vector<uint8_t> streamed_bytes;
    const uint8_t* media_data = nullptr;
    size_t media_size = 0;
    ResponseType type = ResponseType::Basic;
    if (is_remote && _headless) {
        // Bound remote <video>/<audio> fetches in headless mode (max 8 MiB / 4 s)
        // so 100+ MB hero background videos never stall page load while still decoding MP4 keyframes.
        constexpr size_t kMaxHeadlessMediaBytes = 8u * 1024u * 1024u;
        const int64_t media_deadline = mono_ms() + 4000;
        bool head_ok = false;
        HttpStreamResult sr = _http.fetch_stream(
            req,
            [&](const HttpStreamHead& head) -> bool {
                head_ok = (head.status >= 200 && head.status < 300);
                if (!head_ok) return false;
                if (head.content_length > 0 && static_cast<size_t>(head.content_length) <= kMaxHeadlessMediaBytes) {
                    streamed_bytes.reserve(static_cast<size_t>(head.content_length));
                }
                return true;
            },
            [&](const uint8_t* data, size_t len) -> bool {
                if (!head_ok) return false;
                const size_t avail = (streamed_bytes.size() < kMaxHeadlessMediaBytes)
                    ? (kMaxHeadlessMediaBytes - streamed_bytes.size()) : 0u;
                const size_t take = std::min(len, avail);
                append_bytes(streamed_bytes, data, take);
                return streamed_bytes.size() < kMaxHeadlessMediaBytes && mono_ms() < media_deadline;
            },
            6, {}, 3500);
        if (!head_ok || streamed_bytes.empty()) {
            return failed();
        }
        type = sr.type;
        media_data = streamed_bytes.data();
        media_size = streamed_bytes.size();
    } else {
        res = _http.fetch_shared(req, 8, {}, &type);
        if (!res || !res->ok() || res->body.empty()) return failed();
        media_data = res->body.data();
        media_size = res->body.size();
    }
    mp->origin_clean = type != ResponseType::Opaque;
    if (!mp->load_bytes(media_data, media_size, node)) return failed();
    if (node->has_attr("autoplay") && !mp->play_waiting) {
        mp->play();
    }
    mp->sync_node_ui(node);
    if (_doc) { _doc->dirty_layout = true; _doc->dirty_paint = true; }
    _js.dispatch_event(node, "loadedmetadata");
    _js.dispatch_event(node, "canplay");
    if (!mp->paused) {
        _js.dispatch_event(node, "play");
        _js.dispatch_event(node, "playing");
    }
}

// The user starts or pauses it
void Page::toggle_playback(NodeRef media) {
    MediaElementPlayer* mp = ensure_media_player(media);
    if (!mp) return;
    const bool start = mp->paused && !mp->play_waiting;
    if (start) {
        if (mp->ready_state == 0) load_media_element(media, {}, !_headless); // its events may drop the player
        if (!media || !(mp = ensure_media_player(media))) return;
        if (!mp->play() && mp->network_state == 3) return mp->pause();
    } else {
        mp->pause();
    }
    const bool playing = start && !mp->play_waiting;
    mp->sync_node_ui(media);
    _doc->dirty_paint = true;
    _js.dispatch_event(media, start ? "play" : "pause");
    if (playing) _js.dispatch_event(media, "playing");
    if (!start) _js.settle_play(media, "AbortError");
}

static void take_media(std::vector<NodeRef>& from, std::vector<NodeRef>& to) {
    to.insert(to.end(), from.begin(), from.end());
    from.clear();
}

void Page::run_timers(double advance_ms, int64_t budget_ms, bool run_frames) {
    pause_removed_media(); // a timer may look whether it has
    if (const uint64_t n = _http.all().cookie_changes(); n != _cookies_seen) _cookies_seen = n, _js.cookies_changed();
    tick_fullscreen();
    _js.tick_timers(advance_ms, budget_ms, run_frames);
}

void Page::pause_removed_media() {
    if (!_doc) return;
    std::vector<NodeRef> removed;
    take_media(_doc->removed_media, removed);
    for (const auto& kv : _iframes)
        if (kv.second.doc_keepalive) take_media(kv.second.doc_keepalive->removed_media, removed);
    for (const NodeRef& n : removed) {
        const auto it = n && !n->connected ? _media_players.find(n->id) : _media_players.end();
        if (it == _media_players.end() || !it->second || (it->second->paused && !it->second->play_waiting)) continue;
        it->second->pause();
        it->second->sync_node_ui(n);
        _js.dispatch_event(n, "pause");
        _js.settle_play(n, "AbortError");
    }
}

// What scripts put into a document since the last step
void Page::load_inserted_media() {
    if (!_doc) return;
    for (const ResourceScope& scope : resource_scopes()) take_media(scope.doc->inserted_media, _media_to_load);
    const int64_t deadline = _headless ? mono_ms() + 4000 : 0; // there each load waits for its data
    size_t done = 0;
    while (done < _media_to_load.size() && (!deadline || mono_ms() < deadline)) {
        const NodeRef n = _media_to_load[done++];
        if (!n) continue;
        if (n->has_attr("controls")) n->media_ui.has_controls = true;
        if (n->has_attr("src") || !n->children.empty()) start_media_element(n, !_headless);
    }
    tell_held_media();
    _media_to_load.erase(_media_to_load.begin(), _media_to_load.begin() + static_cast<std::ptrdiff_t>(std::min(done, _media_to_load.size())));
}

void Page::tell_held_media() {
    for (const NodeRef& n : std::exchange(_held_media, {}))
        for (const char* type : {"loadstart", "suspend"}) if (n) _js.dispatch_event(n, type);
}

void Page::collect_media_elements(bool allow_remote) {
    if (!_doc || !_doc->root) return;
    const int64_t media_pass_deadline = (_headless && allow_remote) ? (mono_ms() + 6000) : 0;
    // Loading runs event handlers: collect first
    std::vector<NodeRef> media;
    walk_nodes(_doc->root.get(), false, [&](Node* n) {
        if (n->is_element() && (n->tag == "audio" || n->tag == "video")) media.emplace_back(n);
        return true;
    });
    for (const NodeRef& n : media) {
        if (media_pass_deadline > 0 && mono_ms() >= media_pass_deadline) return;
        if (!n) continue;
        if (n->has_attr("controls")) n->media_ui.has_controls = true;
        if (n->has_attr("src") || !n->children.empty()) start_media_element(n, !_headless, allow_remote);
    }
    if (allow_remote) tell_held_media();
}

AudioOutput* BrowserShared::audio_output() {
    if (!_audio && !_headless && mono_ms() >= _audio_retry_ms) {
        _audio = AudioOutput::open();
        _audio_retry_ms = mono_ms() + 5000; // a device may be plugged in
    }
    return _audio.get();
}

bool Page::tick_media_players(float dt_sec) {
    if (!_doc || (_media_players.empty() && _attached_streams.empty())) return false;
    bool any_dirty = false;
    // Handlers may destroy nodes and create or drop players: look the player up again after every event
    auto player_of = [this](const NodeRef& n) -> MediaElementPlayer* {
        const auto it = n ? _media_players.find(n->id) : _media_players.end();
        return it != _media_players.end() ? it->second.get() : nullptr;
    };
    std::vector<NodeRef> nodes;
    nodes.reserve(_media_players.size());
    for (auto it = _media_players.begin(); it != _media_players.end();) {
        nodes.emplace_back(_doc->find_by_node_id(it->first));
        it = nodes.back() ? std::next(it) : _media_players.erase(it);
    }
    for (const NodeRef& n : nodes) {
        MediaElementPlayer* player = player_of(n);
        if (!player) continue;
        // HTML 4.8.11.8: an element that leaves the page pauses; one that never was in it plays
        const bool left = std::exchange(player->in_page, in_page(*n)) && !player->in_page;
        if (left && (!player->paused || player->play_waiting)) {
            player->pause();
            player->sync_node_ui(n);
            _js.dispatch_event(n, "timeupdate");
            _js.dispatch_event(n, "pause");
            _js.settle_play(n, "AbortError");
            any_dirty = true;
            if (!(player = player_of(n))) continue;
        }
        // HTML 4.8.11.5: the element gets the error of its own address, each <source> that of its one
        const bool from_list = !n->has_attr("src"), refused = from_list && player->network_state == 3 && player->note_failed_source();
        if (!from_list && player->network_state == 3 && !std::exchange(player->error_sent, true)) {
            const bool waited = std::exchange(player->play_waiting, false);
            _js.dispatch_event(n, "error");
            if (waited) _js.settle_play(n, "NotSupportedError");
        }
        while ((player = player_of(n)) && player->sources_told < player->failed_sources.size()) {
            const std::string url = player->failed_sources[player->sources_told++];
            const Url base = document_base(*n);
            const auto source = std::find_if(n->children.begin(), n->children.end(), [&](const auto& c) { return c->tag == "source" && c->has_attr("src") && Url::resolve(base, c->attr("src")).str() == url; });
            if (source != n->children.end()) _js.dispatch_event(source->get(), "error");
        }
        if (player && refused) load_media_element(n, {}, !_headless); // a stream: what it has is known late
        if (!(player = player_of(n))) continue;
        const int prev_ready = player->ready_state;
        bool timeupdate = false, ended = false;
        if (player->tick(static_cast<double>(dt_sec), player->paused ? nullptr : _shared.audio_output(), n, timeupdate, ended)) {
            any_dirty = true;
        }
        const bool starts = player->play_waiting && player->ready_state > 0;
        if (starts) {
            player->play();
            player->sync_node_ui(n);
            any_dirty = true;
        }
        if (prev_ready == 0 && player->ready_state >= 3) {
            _js.dispatch_event(n, "loadedmetadata");
            _js.dispatch_event(n, "canplay");
            _js.dispatch_event(n, "canplaythrough");
            player = player_of(n);
            if (player && !player->paused && !starts) _js.dispatch_event(n, "playing");
        }
        if (starts) {
            _js.dispatch_event(n, "playing");
            _js.settle_play(n, {});
        }
        if (timeupdate) _js.dispatch_event(n, "timeupdate");
        if (ended) _js.dispatch_event(n, "ended");
    }
    for (const auto& kv : _attached_streams) {
        Node* n = _doc->find_by_node_id(kv.first);
        if (!n) continue;
        media::VideoFrame vf;
        if (_media_session.capture_stream_video_frame(kv.second, vf) && vf.valid()) {
            auto img = std::make_shared<Image>();
            img->width = static_cast<int>(vf.width);
            img->height = static_cast<int>(vf.height);
            img->rgba = std::move(vf.rgba);
            n->media_image = std::move(img);
            any_dirty = true;
        }
    }
    if (any_dirty) {
        _doc->dirty_paint = true;
        _dirty_present = true;
    }
    return any_dirty;
}

bool Page::tick_animated_images(float dt_sec) {
    if (!_doc || !_has_animated_images) return false;
    const double dt_ms = static_cast<double>(dt_sec) * 1000.0;
    bool any_changed = false;
    bool any_still_playing = false;
    std::unordered_map<Image*, bool> seen; // whether it shows another picture now
    for (const ResourceScope& scope : resource_scopes()) {
        for (const auto& [url, image] : *scope.images) {
            Image* img = image.get();
            if (!img || !img->is_animated()) continue;
            const auto [it, first] = seen.emplace(img, false);
            if (first) it->second = img->advance_animation(dt_ms);
            if (it->second) any_changed = scope.doc->dirty_paint = true;
            if (img->loop_count == 0 || img->completed_loops < img->loop_count) any_still_playing = true;
        }
    }
    _has_animated_images = any_still_playing;
    if (any_changed) {
        _doc->dirty_paint = true;
        _dirty_present = true;
    }
    return any_changed;
}

void Page::paint_select_popup(std::vector<DrawCmd>& dst) const {
    Rect pr;
    std::vector<Node*> opts;
    if (!select_popup_rect(pr, opts) || opts.empty()) return;
    const float row_h = 26.0f;
    DisplayList::fill_rect_into(dst, pr, Color::white(), 6.0f);
    DrawCmd border;
    border.op = DrawOp::BorderRect;
    border.rect = pr;
    border.radius = 6.0f;
    border.bt = border.br = border.bb = border.bl = 1.0f;
    border.ct = border.cr = border.cb = border.cl = Color::rgb(100, 116, 139);
    dst.push_back(std::move(border));

    DisplayList::push_clip_into(dst, {pr.x + 1.0f, pr.y + 1.0f, std::max(0.0f, pr.w - 2.0f), std::max(0.0f, pr.h - 2.0f)});
    const int sel_idx = _open_select ? _open_select->selected_option_index() : -1;
    const int max_vis = std::min(static_cast<int>(opts.size()), 8);
    for (int i = 0; i < max_vis; ++i) {
        float ry = pr.y + 2.0f + static_cast<float>(i) * row_h;
        bool hl = (i == _open_select_hover) || (_open_select_hover < 0 && i == sel_idx);
        if (hl) {
            DisplayList::fill_rect_into(dst, {pr.x + 2.0f, ry, std::max(0.0f, pr.w - 4.0f), row_h},
                                        Color::rgb(37, 99, 235), 4.0f);
        }
        std::string label = opts[static_cast<size_t>(i)]->text_content();
        if (label.empty()) label = std::string(opts[static_cast<size_t>(i)]->attr("label"));
        if (label.empty()) label = std::string(opts[static_cast<size_t>(i)]->attr("value"));
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {pr.x + 8.0f, ry + 4.0f, std::max(0.0f, pr.w - 16.0f), row_h - 6.0f};
        t.text = std::string(trim_view(label));
        t.color = hl ? Color::white() : Color::rgb(15, 23, 42);
        t.font_size = 13.0f;
        dst.push_back(std::move(t));
    }
    DisplayList::pop_clip_into(dst);
}

void Page::paint_autocomplete_popup(std::vector<DrawCmd>& dst) const {
    if (_headless || !_url_focused || _autocomplete_items.empty()) return;
    const float tbh = tab_bar_height();
    const float tlh = toolbar_height();
    const float row_h = 26.0f;
    const float px = 114.0f;
    const float pw = std::max(160.0f, static_cast<float>(_w) - px - 52.0f);
    const float py = tbh + tlh;
    const float ph = static_cast<float>(_autocomplete_items.size()) * row_h + 6.0f;

    DisplayList::fill_rect_into(dst, {px, py, pw, ph}, Color::rgb(15, 23, 42), 6.0f);
    DrawCmd b;
    b.op = DrawOp::BorderRect;
    b.rect = {px, py, pw, ph};
    b.radius = 6.0f;
    b.bt = b.br = b.bb = b.bl = 1.0f;
    b.ct = b.cr = b.cb = b.cl = Color::rgb(71, 85, 105);
    dst.push_back(std::move(b));

    DisplayList::push_clip_into(dst, {px + 2.0f, py + 2.0f, std::max(0.0f, pw - 4.0f), std::max(0.0f, ph - 4.0f)});
    for (size_t i = 0; i < _autocomplete_items.size(); ++i) {
        const auto& item = _autocomplete_items[i];
        float ry = py + 3.0f + static_cast<float>(i) * row_h;
        bool hl = (static_cast<int>(i) == _autocomplete_idx);
        if (hl) {
            DisplayList::fill_rect_into(dst, {px + 3.0f, ry, std::max(0.0f, pw - 6.0f), row_h},
                                        Color::rgb(37, 99, 235), 4.0f);
        }
        std::string line = (item.is_bookmark ? "* " : "  ") + item.url;
        if (!item.title.empty()) line += "  -  " + item.title;
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {px + 8.0f, ry + 5.0f, std::max(0.0f, pw - 16.0f), row_h - 6.0f};
        t.text = std::move(line);
        t.color = hl ? Color::white()
                     : (item.is_bookmark ? Color::rgb(253, 224, 71) : Color::rgb(226, 232, 240));
        t.font_size = 12.0f;
        t.font_family = FontFamily::Mono;
        dst.push_back(std::move(t));
    }
    DisplayList::pop_clip_into(dst);
}

void Page::paint_context_menu(std::vector<DrawCmd>& dst) const {
    if (!_ctx_open || _ctx_items.empty()) return;
    const float menu_w = 196.0f;
    const float row_h = 26.0f;
    const float menu_h = static_cast<float>(_ctx_items.size()) * row_h + 8.0f;
    const float mx = std::clamp(_ctx_x, 4.0f, std::max(4.0f, static_cast<float>(_w) - menu_w - 4.0f));
    const float my = std::clamp(_ctx_y, chrome_height() + 2.0f,
                                std::max(chrome_height() + 2.0f, static_cast<float>(_h) - menu_h - 4.0f));

    DisplayList::fill_rect_into(dst, {mx + 2.0f, my + 2.0f, menu_w, menu_h}, Color::rgba(0, 0, 0, 90), 6.0f);
    DisplayList::fill_rect_into(dst, {mx, my, menu_w, menu_h}, Color::rgb(15, 23, 42), 6.0f);
    DrawCmd border;
    border.op = DrawOp::BorderRect;
    border.rect = {mx, my, menu_w, menu_h};
    border.radius = 6.0f;
    border.bt = border.br = border.bb = border.bl = 1.0f;
    border.ct = border.cr = border.cb = border.cl = Color::rgb(71, 85, 105);
    dst.push_back(std::move(border));

    for (size_t i = 0; i < _ctx_items.size(); ++i) {
        const auto& item = _ctx_items[i];
        float ry = my + 4.0f + static_cast<float>(i) * row_h;
        bool hl = (static_cast<int>(i) == _ctx_hover) && item.enabled;
        if (hl) {
            DisplayList::fill_rect_into(dst, {mx + 4.0f, ry, menu_w - 8.0f, row_h},
                                        Color::rgb(37, 99, 235), 4.0f);
        }
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {mx + 12.0f, ry + 5.0f, menu_w - 24.0f, row_h - 6.0f};
        t.text = item.label;
        t.color = !item.enabled ? Color::rgb(100, 116, 139)
                                : (hl ? Color::white() : Color::rgb(226, 232, 240));
        t.font_size = 12.5f;
        dst.push_back(std::move(t));
    }
}

void Page::paint_devtools_drawer(std::vector<DrawCmd>& dst) const {
    if (!_devtools_open) return;
    const float dh = std::clamp(static_cast<float>(_h) * 0.28f, 120.0f, 220.0f);
    const float dy = std::max(chrome_height(), static_cast<float>(_h) - dh);
    const float dw = static_cast<float>(_w);

    DisplayList::fill_rect_into(dst, {0.0f, dy, dw, dh}, Color::rgba(15, 23, 42, 246));
    DisplayList::fill_rect_into(dst, {0.0f, dy, dw, 2.0f}, Color::rgb(56, 189, 248));
    DisplayList::fill_rect_into(dst, {0.0f, dy + 2.0f, dw, 24.0f}, Color::rgb(30, 41, 59));

    char hdr[256];
    std::snprintf(hdr, sizeof(hdr), "DevTools | DOM:%zu | Boxes:%zu | Load:%lldms | Zoom:%d%% | %s",
                  dom_node_count(), layout_box_count(), static_cast<long long>(_last_load_ms),
                  static_cast<int>(std::round(_zoom * 100.0f)),
                  _current_url.valid ? _current_url.str().c_str() : "about:blank");

    DisplayList::push_clip_into(dst, {8.0f, dy + 4.0f, std::max(0.0f, dw - 38.0f), 20.0f});
    DrawCmd ht;
    ht.op = DrawOp::Text;
    ht.rect = {8.0f, dy + 6.0f, std::max(0.0f, dw - 38.0f), 18.0f};
    ht.text = hdr;
    ht.color = Color::rgb(125, 211, 252);
    ht.font_size = 11.5f;
    ht.font_family = FontFamily::Mono;
    dst.push_back(std::move(ht));
    DisplayList::pop_clip_into(dst);

    // Close [x] button on right of DevTools header
    DisplayList::fill_rect_into(dst, {dw - 26.0f, dy + 4.0f, 20.0f, 20.0f}, Color::rgb(51, 65, 85), 4.0f);
    DrawCmd xt;
    xt.op = DrawOp::Text;
    xt.rect = {dw - 20.0f, dy + 6.0f, 12.0f, 16.0f};
    xt.text = "x";
    xt.color = Color::rgb(241, 245, 249);
    xt.font_size = 12.0f;
    xt.font_weight = 700;
    dst.push_back(std::move(xt));

    // Element inspector summary line
    float iy = dy + 30.0f;
    DisplayList::fill_rect_into(dst, {0.0f, iy - 2.0f, dw, 22.0f}, Color::rgb(20, 30, 48));
    DisplayList::push_clip_into(dst, {8.0f, iy, std::max(0.0f, dw - 16.0f), 18.0f});
    DrawCmd it;
    it.op = DrawOp::Text;
    it.rect = {8.0f, iy, std::max(0.0f, dw - 16.0f), 18.0f};
    it.text = "Inspect: " + inspector_summary();
    it.color = Color::rgb(253, 224, 71);
    it.font_size = 11.5f;
    it.font_family = FontFamily::Mono;
    dst.push_back(std::move(it));
    DisplayList::pop_clip_into(dst);

    // Console log messages
    float cy = iy + 24.0f;
    const float line_h = 16.0f;
    int max_lines = std::max(1, static_cast<int>((dy + dh - cy - 4.0f) / line_h));
    size_t start_idx = (_console_logs.size() > static_cast<size_t>(max_lines))
                           ? (_console_logs.size() - static_cast<size_t>(max_lines)) : 0;
    DisplayList::push_clip_into(dst, {8.0f, cy, std::max(0.0f, dw - 16.0f), std::max(0.0f, dy + dh - cy - 4.0f)});
    for (size_t i = start_idx; i < _console_logs.size(); ++i) {
        DrawCmd lt;
        lt.op = DrawOp::Text;
        lt.rect = {8.0f, cy, std::max(0.0f, dw - 16.0f), line_h};
        lt.text = _console_logs[i];
        bool is_err = ascii_istarts_with(_console_logs[i], "[error]");
        bool is_warn = ascii_istarts_with(_console_logs[i], "[warn]");
        lt.color = is_err ? Color::rgb(248, 113, 113)
                          : (is_warn ? Color::rgb(251, 191, 36) : Color::rgb(203, 213, 225));
        lt.font_size = 11.5f;
        lt.font_family = FontFamily::Mono;
        dst.push_back(std::move(lt));
        cy += line_h;
    }
    DisplayList::pop_clip_into(dst);
}

void Page::paint_status_banner(std::vector<DrawCmd>& dst) const {
    if (_banner_text.empty()) return;
    const float bh = 28.0f;
    const float bw = std::clamp(static_cast<float>(_banner_text.size()) * 7.6f + 24.0f, 140.0f,
                                std::max(140.0f, static_cast<float>(_w) - 24.0f));
    float by = static_cast<float>(_h) - bh - 10.0f;
    if (_devtools_open) {
        const float dh = std::clamp(static_cast<float>(_h) * 0.28f, 120.0f, 220.0f);
        by = std::max(chrome_height() + 4.0f, static_cast<float>(_h) - dh - bh - 8.0f);
    }
    DisplayList::fill_rect_into(dst, {10.0f, by, bw, bh}, Color::rgba(15, 23, 42, 238), 6.0f);
    DrawCmd b;
    b.op = DrawOp::BorderRect;
    b.rect = {10.0f, by, bw, bh};
    b.radius = 6.0f;
    b.bt = b.br = b.bb = b.bl = 1.0f;
    b.ct = b.cr = b.cb = b.cl = Color::rgb(56, 189, 248);
    dst.push_back(std::move(b));

    DisplayList::push_clip_into(dst, {18.0f, by + 4.0f, bw - 16.0f, bh - 8.0f});
    DrawCmd t;
    t.op = DrawOp::Text;
    t.rect = {18.0f, by + 6.0f, bw - 16.0f, bh - 8.0f};
    t.text = _banner_text;
    t.color = Color::rgb(226, 232, 240);
    t.font_size = 12.0f;
    t.font_family = FontFamily::Mono;
    dst.push_back(std::move(t));
    DisplayList::pop_clip_into(dst);
}

void Page::paint_overlays(std::vector<DrawCmd>& dst) const {
    paint_select_popup(dst);
    paint_datalist_popup(dst);
    paint_picker_popup(dst);
    paint_validation_message(dst);
    paint_autocomplete_popup(dst);
    paint_devtools_drawer(dst);
    paint_status_banner(dst);
    paint_context_menu(dst);
    _address.paint_menu(dst);
}

void Page::copy_overlay_cmds(std::vector<DrawCmd>& out) const {
    out = _overlay_cmds;
}

namespace {

bool is_modern_picker_input(const Node* n) {
    if (!n || !n->is_element() || n->tag != "input") return false;
    std::string_view t = n->attr("type");
    return ascii_ieq(t, "color") || ascii_ieq(t, "date") || ascii_ieq(t, "time");
}

bool is_native_form_widget(const Node* n) {
    if (!n || !n->is_element()) return false;
    return n->tag == "input" || n->tag == "textarea" || n->tag == "select" || n->tag == "button";
}

bool is_focusable_node(const Node* n) {
    if (!n || !n->is_element()) return false;
    if (n->is_disabled() || n->has_attr("hidden")) return false;
    if (n->tag == "input" && ascii_ieq(n->attr("type"), "hidden")) return false;
    if (n->tag == "input" || n->tag == "textarea" || n->tag == "select" || n->tag == "button") return true;
    if ((n->tag == "video" || n->tag == "audio") && n->has_attr("controls")) return true;
    if ((n->tag == "a" && n->has_attr("href")) || n->summarized_details()) return true;
    if (n->has_attr("tabindex") || (n->tag == "dialog" && n->has_attr("open"))) return true;
    if (n->has_attr("contenteditable") && !ascii_ieq(n->attr("contenteditable"), "false")) return true;
    return false;
}

bool is_tab_focusable(const Node* n, const StyleMap& styles) {
    if (!is_focusable_node(n)) return false;
    auto it = styles.find(n);
    if (it != styles.end() && (it->second.display == Display::None || !it->second.visible)) return false;
    if (n->has_attr("tabindex")) {
        float ti = 0.0f;
        if (parse_float(n->attr("tabindex"), ti) && ti < 0.0f) return false;
    } else if (n->tag == "dialog") return false;
    return true;
}

Node* nearest_focusable(Node* n) {
    bool blocked_ce = false;
    for (Node* p = n; p; p = p->parent) {
        if (!p->is_element()) continue;
        if (const std::string* ce = p->find_attr_lower("contenteditable")) {
            if (ascii_ieq(*ce, "false")) blocked_ce = true;
            else if (!blocked_ce && (ce->empty() || ascii_ieq(*ce, "true") || ascii_ieq(*ce, "plaintext-only"))) {
                return editable_host(p);
            }
        }
        if (is_focusable_node(p)) {
            if (!(p->has_attr("contenteditable") && blocked_ce)) return p;
        }
    }
    return nullptr;
}

Node* find_draggable_ancestor(Node* n) {
    for (Node* cur = n; cur; cur = cur->parent) {
        if (!cur->is_element()) continue;
        if (const std::string* d = cur->find_attr_lower("draggable")) {
            if (ascii_ieq(*d, "true")) return cur;
            if (ascii_ieq(*d, "false")) return nullptr;
        }
        if (cur->tag == "img") return cur;
        if (cur->tag == "a" && cur->has_attr("href")) return cur;
        // Stop climbing out of an editable host unless an ancestor has explicit draggable="true"
        if (cur->has_attr("contenteditable") && !ascii_ieq(cur->attr("contenteditable"), "false")) return nullptr;
    }
    return nullptr;
}

static constexpr const char* kColorPalette[18] = {
    "#ef4444", "#f97316", "#f59e0b", "#10b981", "#06b6d4", "#3b82f6",
    "#6366f1", "#8b5cf6", "#ec4899", "#f43f5e", "#84cc16", "#14b8a6",
    "#000000", "#334155", "#64748b", "#94a3b8", "#e2e8f0", "#ffffff",
};

int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_hex_rgb(std::string_view hex, Color& out) {
    std::string norm;
    if (!normalize_hex_color(hex, norm)) return false;
    int r = hex_digit_val(norm[1]) * 16 + hex_digit_val(norm[2]);
    int g = hex_digit_val(norm[3]) * 16 + hex_digit_val(norm[4]);
    int b = hex_digit_val(norm[5]) * 16 + hex_digit_val(norm[6]);
    out = Color::rgb(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b));
    return true;
}

LetterStep same_text(std::string_view run, size_t ri, std::string_view text, size_t ti) {
    if (const LetterStep step = same_letters(run, ri, text, ti); step.run) return step;
    if (run[ri] != ' ' || !is_ascii_space(text[ti])) return {};
    size_t to = ti;
    while (to < text.size() && is_ascii_space(text[to])) ++to;
    return {1, to - ti};
}

// Goes through both texts until one has reached its place
void walk_run(std::string_view run, std::string_view text, size_t& ri, size_t& ti, size_t run_to, size_t text_to) {
    while (ri < run_to && ti < text_to) {
        const LetterStep step = same_text(run, ri, text, ti);
        if (step.run) ri += step.run, ti += step.text;
        else if (is_ascii_space(text[ti])) ++ti;
        else ri = next_letter(run, ri), ti = next_letter(text, ti);
    }
}

size_t map_run_byte_to_text_byte(std::string_view node_text, size_t text_start, size_t text_end,
                                 std::string_view run_slice, size_t target_run_byte) {
    if (target_run_byte == 0) return text_start;
    if (target_run_byte >= run_slice.size()) return text_end;
    size_t ri = 0, ti = text_start;
    walk_run(run_slice, node_text, ri, ti, target_run_byte, text_end);
    return std::min(ti, text_end);
}

size_t map_text_byte_to_run_byte(std::string_view node_text, size_t text_start, size_t text_end,
                                 std::string_view run_slice, size_t target_text_byte) {
    if (target_text_byte <= text_start) return 0;
    if (target_text_byte >= text_end) return run_slice.size();
    size_t ri = 0, ti = text_start;
    walk_run(run_slice, node_text, ri, ti, run_slice.size(), target_text_byte);
    return std::min(ri, run_slice.size());
}

void collect_editable_text_nodes(Node* host, std::vector<Node*>& out) {
    if (!host) return;
    walk_nodes(host, false, [&](Node* n) {
        if (n != host && n->is_element()) {
            if (const std::string* ce = n->find_attr_lower("contenteditable")) {
                if (ascii_ieq(*ce, "false")) return false;
            }
        }
        if (n->is_text()) out.push_back(n);
        return true;
    });
}

// What a double click at `pos` selects: a word also when it is hit at its end
utf8::Word clicked_word(std::string_view text, size_t pos) {
    const utf8::Word word = word_at(text, pos);
    if (word.letters || word.from != pos || pos == 0) return word;
    const utf8::Word before = word_at(text, pos - 1);
    return before.letters ? before : word;
}

bool node_contains(const Node* anc, const Node* desc) {
    for (const Node* p = desc; p; p = p->parent) {
        if (p == anc) return true;
    }
    return false;
}

Node* common_ancestor(Node* a, Node* b) {
    for (Node* p = a; p; p = p->parent) {
        if (node_contains(p, b)) return p;
    }
    return nullptr;
}

} // namespace

bool Page::select_popup_rect(Rect& out_rect, std::vector<Node*>& out_opts) const {
    out_opts.clear();
    if (!_open_select || !_layout) return false;
    out_opts = _open_select->select_options();
    if (out_opts.empty()) return false;
    float ox = 0.0f, oy = 0.0f;
    const LayoutBox* box = box_of(_open_select, ox, oy);
    if (!box) return false;
    const float sx = _overscroll_x + (box->border_box.x - ox - _scroll_x) * _zoom;
    const float sy = chrome_height() + _overscroll_y + (box->border_box.y - oy + box->border_box.h - _scroll_y) * _zoom;
    const float w = std::max(120.0f, box->border_box.w * _zoom);
    const int vis_n = std::min(static_cast<int>(out_opts.size()), 8);
    const float h = static_cast<float>(vis_n) * 26.0f + 4.0f;
    float py = sy + 2.0f;
    if (py + h > static_cast<float>(_h) && sy - box->border_box.h * _zoom - h - 2.0f >= chrome_height()) {
        py = sy - box->border_box.h * _zoom - h - 2.0f;
    }
    float px = std::clamp(sx, 2.0f, std::max(2.0f, static_cast<float>(_w) - w - 2.0f));
    out_rect = {px, py, std::min(w, static_cast<float>(_w) - 4.0f), h};
    return true;
}

// ---------------------------------------------------------------------------
// Text Run Mapping, Multi-Node Text Selection & Contenteditable Editing
// ---------------------------------------------------------------------------

void Page::collect_mapped_text_runs(std::vector<MappedTextRun>& out, const Node* scope, const LayoutBox* from) const {
    out.clear();
    if (!from) from = _layout.get();
    if (!from || !_doc) return;
    struct ParentCursor {
        size_t child_idx = 0;
        size_t byte_off = 0;
    };
    std::unordered_map<const Node*, ParentCursor> cursors;

    std::vector<const LayoutBox*> stack;
    stack.push_back(from);
    while (!stack.empty()) {
        const LayoutBox* box = stack.back();
        stack.pop_back();
        if (!box) continue;
        // Skip synthetic runs inside native form controls
        const bool is_ctrl = box->node && box->node->is_element() &&
                             (box->node->tag == "input" || box->node->tag == "textarea" || box->node->tag == "select");
        if (!is_ctrl) {
            for (const InlineRun& run : box->inline_runs) {
                if (!run.visible || run.text.empty() || !run.node || !run.node->is_element()) continue;
                if (scope && !node_contains(scope, run.node)) continue;
                Node* parent = const_cast<Node*>(run.node);
                ParentCursor& cur = cursors[parent];

                size_t run_pos = 0;
                float slice_x = run.rect.x + run.pad_x;
                const size_t nch = parent->children.size();
                ParentCursor saved_cur = cur;
                size_t emitted = 0;

                while (run_pos < run.text.size()) {
                    // Find next direct Text child with remaining characters matching run.text[run_pos]
                    size_t scan_ci = cur.child_idx;
                    size_t scan_bo = cur.byte_off;
                    bool found = false;
                    while (scan_ci < nch) {
                        Node* ch = parent->children[scan_ci].get();
                        if (!ch || !ch->is_text() || scan_bo >= ch->text.size()) {
                            ++scan_ci;
                            scan_bo = 0;
                            continue;
                        }
                        const std::string& nt = ch->text;
                        size_t try_bo = scan_bo;
                        if (run.text[run_pos] != ' ') {
                            while (try_bo < nt.size() && is_ascii_space(nt[try_bo])) ++try_bo;
                        }
                        if (try_bo >= nt.size()) {
                            ++scan_ci;
                            scan_bo = 0;
                            continue;
                        }
                        // The space at the end of a line is not shown: this one is of the next text
                        if (run.text[run_pos] == ' ' && run_pos + 1 < run.text.size() && trim_view(std::string_view(nt).substr(try_bo)).empty()) {
                            size_t next = scan_ci + 1;
                            while (next < nch && !(parent->children[next]->is_text() && !parent->children[next]->text.empty())) ++next;
                            if (next < nch && is_ascii_space(parent->children[next]->text[0])) {
                                scan_ci = next;
                                scan_bo = 0;
                                continue;
                            }
                        }
                        if (!same_text(run.text, run_pos, nt, try_bo).run) {
                            // Try skipping whitespace-only text node or advance to next text child
                            if (trim_view(std::string_view(nt).substr(scan_bo)).empty()) {
                                ++scan_ci;
                                scan_bo = 0;
                                continue;
                            }
                            break;
                        }
                        // Match as far as possible within this Text node
                        size_t r0 = run_pos;
                        size_t t0 = try_bo;
                        size_t r1 = r0;
                        size_t t1 = t0;
                        while (r1 < run.text.size() && t1 < nt.size()) {
                            if (const LetterStep step = same_text(run.text, r1, nt, t1); step.run) r1 += step.run, t1 += step.text;
                            else if (is_ascii_space(nt[t1]) && r1 > r0 && run.text[r1 - 1] == ' ') ++t1;
                            else break;
                        }
                        if (r1 > r0) {
                            float slice_w = std::max(1.0f, run.rect.w - run.pad_x * 2.0f);
                            if (r0 > 0 || r1 < run.text.size()) {
                                const auto parts = _fonts.text_parts(run.text, r0, r1, text_font(run));
                                if (!parts.empty()) slice_x = run.rect.x + run.pad_x + parts.front().first;
                                slice_w = parts.empty() ? 1.0f : std::max(1.0f, parts.back().second - parts.front().first);
                            }
                            MappedTextRun mr;
                            mr.run = &run;
                            mr.box = box;
                            mr.text_node = ch;
                            mr.run_byte_start = r0;
                            mr.run_byte_end = r1;
                            mr.text_byte_start = t0;
                            mr.text_byte_end = t1;
                            mr.rect = {slice_x, run.rect.y, slice_w, run.rect.h};
                            out.push_back(mr);
                            ++emitted;
                            run_pos = r1;
                            cur.child_idx = scan_ci;
                            cur.byte_off = t1;
                            if (cur.byte_off >= nt.size()) {
                                ++cur.child_idx;
                                cur.byte_off = 0;
                            }
                            found = true;
                            break;
                        }
                        ++scan_ci;
                        scan_bo = 0;
                    }
                    if (!found) {
                        if (emitted == 0) cur = saved_cur; // Likely a list bullet or pseudo-element run
                        break;
                    }
                }
            }
        }
        for (size_t i = box->children.size(); i-- > 0;) {
            stack.push_back(box->children[i].get());
        }
    }
}

// The place in the run for one in the text
size_t Page::run_byte(const MappedTextRun& m, size_t at) {
    return m.run_byte_start + map_text_byte_to_run_byte(m.text_node->text, m.text_byte_start, m.text_byte_end,
                                                        std::string_view(m.run->text).substr(m.run_byte_start, m.run_byte_end - m.run_byte_start), at);
}

void Page::text_rects(const LayoutBox& layout, const Node& text, size_t from, size_t to, std::vector<Rect>& out) const {
    const LayoutBox* block = nullptr;
    for (const Node* up = text.parent; up; up = up->parent ? up->parent : up->shadow_host)
        if ((block = layout.find_box(up)) && !block->inline_fragment) break;
    if (!block || block->inline_fragment) return;
    std::vector<MappedTextRun> runs;
    collect_mapped_text_runs(runs, text.parent, block);
    for (const MappedTextRun& m : runs) {
        if (m.text_node != &text || to < m.text_byte_start || from > m.text_byte_end) continue;
        const size_t a = std::max(from, m.text_byte_start), b = std::min(to, m.text_byte_end);
        if (a == b && from != to) continue;
        const InlineRun& run = *m.run;
        const Rect r = run.text_rect();
        const float left = run.rect.x + run.pad_x;
        const size_t first = run_byte(m, a), last = run_byte(m, b);
        if (a == b) out.push_back({left + _fonts.text_x(run.text, first, text_font(run)), r.y, 0.0f, r.h});
        else if (first == 0 && last == run.text.size()) out.push_back({m.rect.x, r.y, m.rect.w, r.h});
        else for (const auto& [x0, x1] : _fonts.text_parts(run.text, first, last, text_font(run))) out.push_back({left + x0, r.y, x1 - x0, r.h});
        if (from == to) break;
    }
}

bool Page::hit_test_text_point(float doc_x, float doc_y, DomPoint& out, const Node* scope) {
    if (layout_has_dead_nodes()) flush_layout(); // a handler may have removed them
    std::vector<MappedTextRun> runs;
    collect_mapped_text_runs(runs, scope);
    if (runs.empty()) return false;

    const MappedTextRun* best = nullptr;
    float best_score = 1e30f;
    for (const auto& m : runs) {
        if (!m.text_node || !m.run) continue;
        float dy = 0.0f;
        if (doc_y < m.rect.y) dy = m.rect.y - doc_y;
        else if (doc_y > m.rect.y + m.rect.h) dy = doc_y - (m.rect.y + m.rect.h);
        float dx = 0.0f;
        if (doc_x < m.rect.x) dx = m.rect.x - doc_x;
        else if (doc_x > m.rect.x + m.rect.w) dx = doc_x - (m.rect.x + m.rect.w);
        // Strongly prioritize runs on the same vertical line, then horizontal proximity
        float score = dy * 1000.0f + dx;
        if (score < best_score) {
            best_score = score;
            best = &m;
        }
    }
    if (!best) return false;

    out.node = best->text_node;
    const InlineRun& r = *best->run;
    const size_t at = std::clamp(_fonts.text_at(r.text, doc_x - r.rect.x - r.pad_x, text_font(r)), best->run_byte_start, best->run_byte_end);
    out.offset = map_run_byte_to_text_byte(best->text_node->text, best->text_byte_start, best->text_byte_end,
                                           std::string_view(r.text).substr(best->run_byte_start, best->run_byte_end - best->run_byte_start), at - best->run_byte_start);
    return true;
}

const StyleMap* Page::styles_of(const Node& n) const {
    if (!n.owner_doc || n.owner_doc == _doc.get()) return &_styles;
    for (const auto& [id, frame] : _iframes)
        if (frame.doc_keepalive.get() == n.owner_doc) return &frame.styles;
    return nullptr;
}

std::string Page::selected_text() const {
    if (!_doc || !_selection.active) return {};
    Node* an = _selection.anchor.node();
    Node* fn = _selection.focus.node();
    if (!an || !fn) return {};
    size_t ao = _selection.anchor.offset();
    size_t fo = _selection.focus.offset();
    int cmp = compare_points(an, ao, fn, fo);
    if (cmp == 0) return {};
    Node* sn = (cmp < 0) ? an : fn;
    size_t so = (cmp < 0) ? ao : fo;
    Node* en = (cmp < 0) ? fn : an;
    size_t eo = (cmp < 0) ? fo : ao;

    std::string out;
    if (const StyleMap* styles = styles_of(*sn)) rendered_text(TextSpan{sn, so, en, eo}, *styles, out);
    return out;
}

void Page::sync_selection_to_js(bool fire_selectionchange) {
    if (!_doc) return;
    if (!_selection.active || !_selection.anchor.node() || !_selection.focus.node()) {
        _js.clear_selection(fire_selectionchange);
        return;
    }
    _js.set_selection(_selection.anchor.node(), _selection.anchor.offset(),
                      _selection.focus.node(), _selection.focus.offset(),
                      fire_selectionchange);
}

void Page::clear_page_selection(bool fire_selectionchange) {
    const bool had = _selection.active || !_selection_rects.empty();
    _selection = {};
    _selection_rects.clear();
    _has_ce_caret = false;
    _ce_caret_rect = {};
    if (had) {
        _js.clear_selection(fire_selectionchange);
        if (_doc) _doc->dirty_paint = true;
        _dirty_present = true;
    }
}

void Page::recompute_selection_visuals() {
    _selection_rects.clear();
    if (!_doc || !_layout || !_selection.active) return;
    Node* an = _selection.anchor.node();
    Node* fn = _selection.focus.node();
    if (!an || !fn) return;
    int cmp = compare_points(an, _selection.anchor.offset(), fn, _selection.focus.offset());
    if (cmp == 0) return;

    Node* sn = (cmp < 0) ? an : fn;
    size_t so = (cmp < 0) ? _selection.anchor.offset() : _selection.focus.offset();
    Node* en = (cmp < 0) ? fn : an;
    size_t eo = (cmp < 0) ? _selection.focus.offset() : _selection.anchor.offset();

    std::vector<MappedTextRun> runs;
    collect_mapped_text_runs(runs, nullptr);
    for (const auto& m : runs) {
        if (!m.text_node || !m.run) continue;
        // Skip runs wholly before start or wholly after end
        if (compare_points(m.text_node, m.text_byte_end, sn, so) <= 0) continue;
        if (compare_points(m.text_node, m.text_byte_start, en, eo) >= 0) continue;

        size_t sel_s = m.text_byte_start;
        size_t sel_e = m.text_byte_end;
        if (m.text_node == sn) sel_s = std::max(sel_s, so);
        if (m.text_node == en) sel_e = std::min(sel_e, eo);
        if (sel_e <= sel_s) continue;

        const InlineRun& r = *m.run;
        const size_t first = run_byte(m, sel_s), last = run_byte(m, sel_e);
        if (first == 0 && last == r.text.size()) _selection_rects.push_back({m.rect.x, m.rect.y, std::max(2.0f, m.rect.w), m.rect.h});
        else for (const auto& [x0, x1] : _fonts.text_parts(r.text, first, last, text_font(r)))
            _selection_rects.push_back({r.rect.x + r.pad_x + x0, m.rect.y, std::max(2.0f, x1 - x0), m.rect.h});
    }
}

bool Page::compute_contenteditable_caret(Rect& out_rect, Color& out_color) const {
    if (!_doc || !_layout || !_doc->focused_node || !_selection.active) return false;
    Node* host = editable_host(_doc->focused_node);
    if (!host) return false;
    Node* fn = _selection.focus.node();
    if (!fn || !node_contains(host, fn)) return false;

    const LayoutBox* host_box = _layout->find_box(host);
    out_color = host_box ? host_box->style->color : Color::rgb(15, 23, 42);
    if (out_color.transparent()) out_color = Color::rgb(15, 23, 42);

    std::vector<MappedTextRun> runs;
    collect_mapped_text_runs(runs, host);

    if (fn->is_text()) {
        const size_t off = std::min(_selection.focus.offset(), fn->text.size());
        const MappedTextRun* matched = nullptr;
        for (const auto& m : runs) {
            if (m.text_node != fn) continue;
            if (off >= m.text_byte_start && off <= m.text_byte_end) {
                matched = &m;
                break;
            }
            if (!matched || m.text_byte_end <= off) matched = &m;
        }
        if (matched && matched->run) {
            const InlineRun& r = *matched->run;
            const float cx = r.rect.x + r.pad_x + _fonts.text_x(r.text, run_byte(*matched, off), text_font(r));
            out_color = r.color.transparent() ? out_color : r.color;
            out_rect = {cx, matched->rect.y + 1.0f, 1.5f, std::max(10.0f, matched->rect.h - 2.0f)};
            return true;
        }
        // Empty text node right after a <br> (e.g. pressing Enter at end of line)
        if (fn->prev_sibling && fn->prev_sibling->is_element() && fn->prev_sibling->tag == "br" && !runs.empty()) {
            const MappedTextRun* prev_r = nullptr;
            for (const auto& m : runs) {
                if (compare_points(m.text_node, m.text_byte_end, fn, 0) <= 0) prev_r = &m;
            }
            if (prev_r) {
                float lx = host_box ? host_box->content_box.x : prev_r->rect.x;
                out_rect = {lx, prev_r->rect.y + prev_r->rect.h + 1.0f, 1.5f, std::max(10.0f, prev_r->rect.h - 2.0f)};
                return true;
            }
        }
        if (fn->parent) {
            if (const LayoutBox* pbox = _layout->find_box(fn->parent)) {
                float lh = std::max(12.0f, used_line_height(pbox->style, _fonts));
                out_rect = {pbox->content_box.x, pbox->content_box.y + 1.0f, 1.5f, std::max(10.0f, lh - 2.0f)};
                return true;
            }
        }
    }

    if (const LayoutBox* fbox = _layout->find_box(fn->is_element() ? fn : host)) {
        float lh = std::max(12.0f, used_line_height(fbox->style, _fonts));
        out_rect = {fbox->content_box.x, fbox->content_box.y + 1.0f, 1.5f, std::max(10.0f, lh - 2.0f)};
        return true;
    }
    if (host_box) {
        float lh = std::max(12.0f, used_line_height(host_box->style, _fonts));
        out_rect = {host_box->content_box.x, host_box->content_box.y + 1.0f, 1.5f, std::max(10.0f, lh - 2.0f)};
        return true;
    }
    return false;
}

bool Page::contenteditable_caret_rect(Rect& out) const {
    if (!_has_ce_caret) return false;
    out = _ce_caret_rect;
    return true;
}

void Page::move_contenteditable_caret(Node* host, KeyCode key, bool extend_selection) {
    if (!host || !_doc) return;
    std::vector<Node*> tnodes;
    collect_editable_text_nodes(host, tnodes);

    if (!_selection.active || !_selection.focus.node() || !node_contains(host, _selection.focus.node())) {
        if (!tnodes.empty()) {
            _selection.anchor = {tnodes.back(), tnodes.back()->text.size()};
            _selection.focus = _selection.anchor;
        } else {
            _selection.anchor = {host, 0};
            _selection.focus = _selection.anchor;
        }
        _selection.active = true;
    }

    DomPoint cur = _selection.focus;
    const bool collapsed = (compare_points(_selection.anchor.node(), _selection.anchor.offset(),
                                           _selection.focus.node(), _selection.focus.offset()) == 0);

    // Collapsing an existing selection on Left/Right without Shift
    if (!extend_selection && !collapsed && (key == KeyCode::Left || key == KeyCode::Right)) {
        int cmp = compare_points(_selection.anchor.node(), _selection.anchor.offset(),
                                 _selection.focus.node(), _selection.focus.offset());
        DomPoint dst = ((key == KeyCode::Left) == (cmp < 0)) ? _selection.anchor : _selection.focus;
        _selection.anchor = dst;
        _selection.focus = dst;
        sync_selection_to_js(true);
        _doc->dirty_paint = true;
        _dirty_present = true;
        return;
    }

    auto find_tidx = [&](const Node* n) -> int {
        for (size_t i = 0; i < tnodes.size(); ++i) {
            if (tnodes[i] == n) return static_cast<int>(i);
        }
        return -1;
    };

    if (key == KeyCode::Left) {
        if (cur.node && cur.node->is_text()) {
            if (cur.offset > 0) {
                cur.offset = previous_grapheme(cur.node->text, cur.offset);
            } else {
                int idx = find_tidx(cur.node.get());
                if (idx > 0) {
                    Node* prev = tnodes[static_cast<size_t>(idx - 1)];
                    cur.node = prev;
                    cur.offset = prev->text.size();
                    // If moving between adjacent inline text nodes with no <br>/block break, step 1 char left
                    if (!prev->text.empty() && prev->parent == _selection.focus.node()->parent &&
                        prev->next_sibling == _selection.focus.node()) {
                        cur.offset = previous_grapheme(prev->text, prev->text.size());
                    }
                }
            }
        } else if (!tnodes.empty()) {
            cur = {tnodes.front(), 0};
        }
    } else if (key == KeyCode::Right) {
        if (cur.node && cur.node->is_text()) {
            if (cur.offset < cur.node->text.size()) {
                cur.offset = next_grapheme(cur.node->text, cur.offset);
            } else {
                int idx = find_tidx(cur.node.get());
                if (idx >= 0 && static_cast<size_t>(idx + 1) < tnodes.size()) {
                    Node* next = tnodes[static_cast<size_t>(idx + 1)];
                    cur.node = next;
                    cur.offset = 0;
                    if (!next->text.empty() && next->parent == _selection.focus.node()->parent &&
                        _selection.focus.node()->next_sibling == next) {
                        cur.offset = next_grapheme(next->text, 0);
                    }
                }
            }
        } else if (!tnodes.empty()) {
            cur = {tnodes.back(), tnodes.back()->text.size()};
        }
    } else if (key == KeyCode::Home || key == KeyCode::End) {
        // Jump to visual line start/end if mapped runs exist; otherwise start/end of editable host
        if (layout_has_dead_nodes()) flush_layout();
        std::vector<MappedTextRun> runs;
        collect_mapped_text_runs(runs, host);
        Rect caret_r{};
        Color tmp_c;
        bool moved_line = false;
        if (!runs.empty() && compute_contenteditable_caret(caret_r, tmp_c)) {
            const float cy = caret_r.y + caret_r.h * 0.5f;
            const MappedTextRun* target_run = nullptr;
            for (const auto& m : runs) {
                if (cy >= m.rect.y - 2.0f && cy <= m.rect.y + m.rect.h + 2.0f) {
                    if (!target_run || key == KeyCode::End) target_run = &m; // in the order of the text
                }
            }
            if (target_run && target_run->text_node) {
                cur.node = target_run->text_node;
                cur.offset = (key == KeyCode::Home) ? target_run->text_byte_start : target_run->text_byte_end;
                moved_line = true;
            }
        }
        if (!moved_line && !tnodes.empty()) {
            if (key == KeyCode::Home) cur = {tnodes.front(), 0};
            else cur = {tnodes.back(), tnodes.back()->text.size()};
        }
    }

    _selection.focus = cur;
    if (!extend_selection) _selection.anchor = cur;
    _selection.active = true;
    sync_selection_to_js(true);
    _doc->dirty_paint = true;
    _dirty_present = true;
}

bool Page::delete_selection_in_host(Node* host) {
    if (!host || !_doc || !_selection.active) return false;
    Node* an = _selection.anchor.node();
    Node* fn = _selection.focus.node();
    if (!an || !fn || !node_contains(host, an) || !node_contains(host, fn)) return false;
    int cmp = compare_points(an, _selection.anchor.offset(), fn, _selection.focus.offset());
    if (cmp == 0) return false;

    Node* sn = (cmp < 0) ? an : fn;
    size_t so = (cmp < 0) ? _selection.anchor.offset() : _selection.focus.offset();
    Node* en = (cmp < 0) ? fn : an;
    size_t eo = (cmp < 0) ? _selection.focus.offset() : _selection.anchor.offset();

    if (sn == en && sn->is_text()) {
        size_t s0 = std::min(so, sn->text.size());
        size_t s1 = std::min(eo, sn->text.size());
        if (s1 > s0) sn->replace_text(s0, s1 - s0, {});
        _selection.anchor = {sn, s0};
        _selection.focus = _selection.anchor;
        return true;
    }

    // Multi-node deletion inside host: collect affected nodes before mutating
    std::vector<Node*> to_clear_text;
    std::vector<Node*> to_remove;
    walk_nodes(host, false, [&](Node* n) {
        if (n == host) return true;
        if (n == sn || n == en) return true;
        if (node_contains(n, sn) || node_contains(n, en)) return true;
        int c0 = compare_points(n, 0, sn, so);
        int c1 = compare_points(n, n->is_text() ? n->text.size() : n->children.size(), en, eo);
        if (c0 >= 0 && c1 <= 0) {
            to_remove.push_back(n);
            return false; // remove entire enclosed subtree
        }
        return true;
    });

    if (sn->is_text()) {
        size_t s0 = std::min(so, sn->text.size());
        sn->replace_text(s0, std::string::npos, {});
    }
    if (en->is_text()) {
        size_t e0 = std::min(eo, en->text.size());
        en->replace_text(0, e0, {});
    }
    for (Node* rem : to_remove) {
        if (rem && rem->parent && rem != host && !node_contains(rem, sn) && !node_contains(rem, en)) {
            rem->parent->remove_child(rem);
        }
    }
    if (sn->is_text()) {
        size_t caret_off = std::min(so, sn->text.size());
        if (en != sn && en->is_text() && en->parent == sn->parent) {
            sn->replace_text(sn->text.size(), 0, en->text);
            en->parent->remove_child(en);
        }
        _selection.anchor = {sn, caret_off};
        _selection.focus = _selection.anchor;
    } else if (en->is_text()) {
        _selection.anchor = {en, 0};
        _selection.focus = _selection.anchor;
    } else {
        _selection.anchor = {host, 0};
        _selection.focus = _selection.anchor;
    }
    return true;
}

bool Page::handle_contenteditable_text_input(NodeRef host, std::string_view text, std::string_view input_type) {
    if (!host || !_doc || text.empty()) return false;
    _typed = true;
    DomInputEvent bi{std::string(text), std::string(input_type)};
    if (!_js.dispatch_input_event(host, "beforeinput", bi) || !host) return false;

    const bool had_sel = delete_selection_in_host(host);
    // Ensure caret points to a Text node inside host
    Node* tnode = nullptr;
    size_t off = 0;
    if (_selection.active && _selection.focus.node() && node_contains(host, _selection.focus.node())) {
        Node* fn = _selection.focus.node();
        if (fn->is_text()) {
            tnode = fn;
            off = std::min(_selection.focus.offset(), fn->text.size());
        } else if (fn->is_element()) {
            size_t idx = std::min(_selection.focus.offset(), fn->children.size());
            auto nt = _doc->create_text("");
            tnode = fn->insert_child_before(std::move(nt), idx);
            off = 0;
        }
    }
    if (!tnode) {
        std::vector<Node*> tnodes;
        collect_editable_text_nodes(host, tnodes);
        if (!tnodes.empty()) {
            tnode = tnodes.back();
            off = tnode->text.size();
        } else {
            tnode = host->append_child(_doc->create_text(""));
            off = 0;
        }
    }

    tnode->replace_text(off, 0, text);
    off += text.size();
    _selection.anchor = {tnode, off};
    _selection.focus = _selection.anchor;
    _selection.active = true;

    mark_dom_mutated(_doc.get(), host, had_sel, true);
    _js.tree_changed_by_host();
    sync_selection_to_js(true);
    _js.dispatch_input_event(host, "input", bi);
    return true;
}

bool Page::handle_contenteditable_key(NodeRef host, const InputEvent& ev) {
    if (!host || !_doc) return false;

    if (ev.ctrl && ev.key == KeyCode::CharA) {
        std::vector<Node*> tnodes;
        collect_editable_text_nodes(host, tnodes);
        if (!tnodes.empty()) {
            _selection.anchor = {tnodes.front(), 0};
            _selection.focus = {tnodes.back(), tnodes.back()->text.size()};
        } else {
            _selection.anchor = {host, 0};
            _selection.focus = {host, host->children.size()};
        }
        _selection.active = true;
        sync_selection_to_js(true);
        _doc->dirty_paint = true;
        _dirty_present = true;
        return true;
    }

    if (ev.ctrl && ev.key == KeyCode::CharC) {
        std::string txt = selected_text();
        if (!txt.empty()) PlatformWindow::set_clipboard_text(txt);
        return true;
    }

    if (ev.ctrl && ev.key == KeyCode::CharX) {
        std::string txt = selected_text();
        if (!txt.empty()) {
            PlatformWindow::set_clipboard_text(txt);
            DomInputEvent bi{"", "deleteByCut"};
            if (_js.dispatch_input_event(host, "beforeinput", bi) && host) {
                if (delete_selection_in_host(host)) {
                    mark_dom_mutated(_doc.get(), host, true, true);
                    _js.tree_changed_by_host();
                    sync_selection_to_js(true);
                    _js.dispatch_input_event(host, "input", bi);
                }
            }
        }
        return true;
    }

    if (ev.ctrl && ev.key == KeyCode::CharV) {
        std::string clip = PlatformWindow::get_clipboard_text();
        if (!clip.empty()) {
            handle_contenteditable_text_input(host, clip, "insertFromPaste");
        }
        return true;
    }

    if (ev.key == KeyCode::Left || ev.key == KeyCode::Right || ev.key == KeyCode::Home || ev.key == KeyCode::End) {
        move_contenteditable_caret(host, ev.key, ev.shift);
        return true;
    }

    if (ev.key == KeyCode::Backspace) {
        DomInputEvent bi{"", "deleteContentBackward"};
        if (!_js.dispatch_input_event(host, "beforeinput", bi) || !host) return true;
        bool changed = false;
        bool elem_changed = false;
        if (delete_selection_in_host(host)) {
            changed = true;
            elem_changed = true;
        } else if (_selection.active && _selection.focus.node() && node_contains(host, _selection.focus.node())) {
            Node* fn = _selection.focus.node();
            if (fn->is_text()) {
                size_t off = std::min(_selection.focus.offset(), fn->text.size());
                if (off > 0) {
                    size_t prev = previous_grapheme(fn->text, off);
                    fn->replace_text(prev, off - prev, {});
                    _selection.anchor = {fn, prev};
                    _selection.focus = _selection.anchor;
                    changed = true;
                } else {
                    // At offset 0 of a text node: check preceding <br>, block merge, or previous text node
                    if (fn->prev_sibling && fn->prev_sibling->is_element() && fn->prev_sibling->tag == "br") {
                        Node* br = fn->prev_sibling;
                        Node* before_br = br->prev_sibling;
                        br->parent->remove_child(br);
                        if (before_br && before_br->is_text()) {
                            size_t join_off = before_br->text.size();
                            before_br->replace_text(join_off, 0, fn->text);
                            fn->parent->remove_child(fn);
                            _selection.anchor = {before_br, join_off};
                            _selection.focus = _selection.anchor;
                        }
                        changed = true;
                        elem_changed = true;
                    } else if (fn->parent && fn->parent != host && fn->parent->parent == host &&
                               (fn->parent->tag == "p" || fn->parent->tag == "div") &&
                               fn->parent->prev_sibling && fn->parent->prev_sibling->is_element()) {
                        Node* cur_blk = fn->parent;
                        Node* prev_blk = cur_blk->prev_sibling;
                        std::vector<Node*> prev_ts;
                        collect_editable_text_nodes(prev_blk, prev_ts);
                        Node* join_node = prev_ts.empty() ? nullptr : prev_ts.back();
                        size_t join_off = join_node ? join_node->text.size() : 0;
                        auto moved = cur_blk->take_children();
                        for (auto& ch : moved) prev_blk->append_child(std::move(ch));
                        host->remove_child(cur_blk);
                        if (join_node) {
                            _selection.anchor = {join_node, join_off};
                            _selection.focus = _selection.anchor;
                        } else {
                            _selection.anchor = {fn, 0};
                            _selection.focus = _selection.anchor;
                        }
                        changed = true;
                        elem_changed = true;
                    } else {
                        std::vector<Node*> tnodes;
                        collect_editable_text_nodes(host, tnodes);
                        for (size_t i = 1; i < tnodes.size(); ++i) {
                            if (tnodes[i] == fn) {
                                Node* prev = tnodes[i - 1];
                                if (!prev->text.empty()) {
                                    size_t p = previous_grapheme(prev->text, prev->text.size());
                                    prev->replace_text(p, std::string::npos, {});
                                    _selection.anchor = {prev, p};
                                    _selection.focus = _selection.anchor;
                                    changed = true;
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (changed) {
            mark_dom_mutated(_doc.get(), host, elem_changed, true);
            _js.tree_changed_by_host();
            sync_selection_to_js(true);
            _js.dispatch_input_event(host, "input", bi);
        }
        return true;
    }

    if (ev.key == KeyCode::Delete) {
        DomInputEvent bi{"", "deleteContentForward"};
        if (!_js.dispatch_input_event(host, "beforeinput", bi) || !host) return true;
        bool changed = false;
        bool elem_changed = false;
        if (delete_selection_in_host(host)) {
            changed = true;
            elem_changed = true;
        } else if (_selection.active && _selection.focus.node() && node_contains(host, _selection.focus.node())) {
            Node* fn = _selection.focus.node();
            if (fn->is_text()) {
                size_t off = std::min(_selection.focus.offset(), fn->text.size());
                if (off < fn->text.size()) {
                    size_t next = next_grapheme(fn->text, off);
                    fn->replace_text(off, next - off, {});
                    _selection.anchor = {fn, off};
                    _selection.focus = _selection.anchor;
                    changed = true;
                } else if (fn->next_sibling && fn->next_sibling->is_element() && fn->next_sibling->tag == "br") {
                    Node* br = fn->next_sibling;
                    Node* after_br = br->next_sibling;
                    br->parent->remove_child(br);
                    if (after_br && after_br->is_text()) {
                        fn->replace_text(fn->text.size(), 0, after_br->text);
                        after_br->parent->remove_child(after_br);
                    }
                    changed = true;
                    elem_changed = true;
                } else if (fn->parent && fn->parent != host && fn->parent->parent == host &&
                           (fn->parent->tag == "p" || fn->parent->tag == "div") &&
                           fn->parent->next_sibling && fn->parent->next_sibling->is_element()) {
                    Node* cur_blk = fn->parent;
                    Node* next_blk = cur_blk->next_sibling;
                    auto moved = next_blk->take_children();
                    for (auto& ch : moved) cur_blk->append_child(std::move(ch));
                    host->remove_child(next_blk);
                    changed = true;
                    elem_changed = true;
                } else {
                    std::vector<Node*> tnodes;
                    collect_editable_text_nodes(host, tnodes);
                    for (size_t i = 0; i + 1 < tnodes.size(); ++i) {
                        if (tnodes[i] == fn) {
                            Node* next = tnodes[i + 1];
                            if (!next->text.empty()) {
                                size_t n1 = next_grapheme(next->text, 0);
                                next->replace_text(0, n1, {});
                                changed = true;
                            }
                            break;
                        }
                    }
                }
            }
        }
        if (changed) {
            mark_dom_mutated(_doc.get(), host, elem_changed, true);
            _js.tree_changed_by_host();
            sync_selection_to_js(true);
            _js.dispatch_input_event(host, "input", bi);
        }
        return true;
    }

    if (ev.key == KeyCode::Return) {
        const bool plaintext = is_plaintext_only_editable(host);
        if (plaintext) {
            return handle_contenteditable_text_input(host, "\n", "insertLineBreak");
        }
        const std::string itype = ev.shift ? "insertLineBreak" : "insertParagraph";
        DomInputEvent bi{ev.shift ? "\n" : "", itype};
        if (!_js.dispatch_input_event(host, "beforeinput", bi) || !host) return true;

        delete_selection_in_host(host);
        Node* fn = (_selection.active && _selection.focus.node() && node_contains(host, _selection.focus.node()))
                       ? _selection.focus.node() : nullptr;
        size_t off = _selection.focus.offset();
        if (!fn) {
            std::vector<Node*> tnodes;
            collect_editable_text_nodes(host, tnodes);
            if (!tnodes.empty()) {
                fn = tnodes.back();
                off = fn->text.size();
            } else {
                fn = host->append_child(_doc->create_text(""));
                off = 0;
            }
        }

        // If inside a direct <p>/<div> block child of host (and not Shift+Enter), split the block cleanly
        Node* split_blk = nullptr;
        if (!ev.shift) {
            for (Node* p = fn->is_element() ? fn : fn->parent; p && p != host; p = p->parent) {
                if (p->parent == host && p->is_element() && (p->tag == "p" || p->tag == "div")) {
                    split_blk = p;
                    break;
                }
            }
        }

        if (split_blk && fn->is_text() && fn->parent == split_blk) {
            off = std::min(off, fn->text.size());
            std::string tail = fn->text.substr(off);
            fn->replace_text(off, std::string::npos, {});
            auto new_blk_u = _doc->create_element(split_blk->tag);
            Node* new_blk = new_blk_u.get();
            Node* tail_node = new_blk->append_child(_doc->create_text(tail));
            // Move any following siblings inside split_blk into new_blk
            size_t fn_idx = split_blk->children.index_of(fn);
            while (fn_idx + 1 < split_blk->children.size()) {
                auto mv = split_blk->remove_child(split_blk->children[fn_idx + 1].get());
                if (mv) new_blk->append_child(std::move(mv));
            }
            size_t blk_idx = host->children.index_of(split_blk);
            host->insert_child_before(std::move(new_blk_u), blk_idx + 1);
            _selection.anchor = {tail_node, 0};
            _selection.focus = _selection.anchor;
            _selection.active = true;
        } else if (fn->is_text() && fn->parent) {
            off = std::min(off, fn->text.size());
            std::string tail = fn->text.substr(off);
            fn->replace_text(off, std::string::npos, {});
            Node* parent = fn->parent;
            size_t idx = parent->children.index_of(fn);
            parent->insert_child_before(_doc->create_element("br"), idx + 1);
            Node* tail_node = parent->insert_child_before(_doc->create_text(tail), idx + 2);
            _selection.anchor = {tail_node, 0};
            _selection.focus = _selection.anchor;
            _selection.active = true;
        } else {
            Node* container = fn->is_element() ? fn : host.get();
            size_t idx = std::min(off, container->children.size());
            container->insert_child_before(_doc->create_element("br"), idx);
            Node* tail_node = container->insert_child_before(_doc->create_text(""), idx + 1);
            _selection.anchor = {tail_node, 0};
            _selection.focus = _selection.anchor;
            _selection.active = true;
        }

        mark_dom_mutated(_doc.get(), host, true, true);
        _js.tree_changed_by_host();
        sync_selection_to_js(true);
        _js.dispatch_input_event(host, "input", bi);
        return true;
    }

    if (ev.key == KeyCode::Escape) {
        focus_node(nullptr);
        return true;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Interactive <datalist> Dropdown & Modern Form Inputs (color, date, time)
// ---------------------------------------------------------------------------

bool Page::datalist_popup_rect(Rect& out_rect, std::vector<DatalistOption>& out_opts) const {
    out_opts.clear();
    if (!_open_datalist || !_layout || !_open_datalist->owner_doc) return false;
    std::string_view list_id = _open_datalist->attr("list");
    if (list_id.empty()) return false;
    Node* dl = _open_datalist->owner_doc->get_element_by_id(list_id);
    if (!dl || !dl->is_element() || dl->tag != "datalist") return false;

    const std::string typed = utf8::folded(_open_datalist->get_control_value());
    walk_nodes(dl, false, [&](Node* n) {
        if (n == dl) return true;
        if (n->is_element() && n->tag == "option" && !n->has_attr("disabled")) {
            std::string val = n->has_attr("value") ? std::string(n->attr("value")) : std::string(trim_view(n->text_content()));
            std::string lbl = n->has_attr("label") ? std::string(n->attr("label")) : std::string(trim_view(n->text_content()));
            if (lbl.empty()) lbl = val;
            if (!val.empty() && (typed.empty() || utf8::folded(val).find(typed) != std::string::npos || utf8::folded(lbl).find(typed) != std::string::npos)) {
                out_opts.push_back({std::move(val), std::move(lbl)});
            }
        }
        return true;
    });
    if (out_opts.empty()) return false;

    float ox = 0.0f, oy = 0.0f;
    const LayoutBox* box = box_of(_open_datalist, ox, oy);
    if (!box) return false;
    const float sx = _overscroll_x + (box->border_box.x - ox - _scroll_x) * _zoom;
    const float sy = chrome_height() + _overscroll_y + (box->border_box.y - oy + box->border_box.h - _scroll_y) * _zoom;
    const float w = std::max(140.0f, box->border_box.w * _zoom);
    const int vis_n = std::min(static_cast<int>(out_opts.size()), 8);
    const float h = static_cast<float>(vis_n) * 26.0f + 4.0f;
    float py = sy + 2.0f;
    if (py + h > static_cast<float>(_h) && sy - box->border_box.h * _zoom - h - 2.0f >= chrome_height()) {
        py = sy - box->border_box.h * _zoom - h - 2.0f;
    }
    float px = std::clamp(sx, 2.0f, std::max(2.0f, static_cast<float>(_w) - w - 2.0f));
    out_rect = {px, py, std::min(w, static_cast<float>(_w) - 4.0f), h};
    return true;
}

void Page::refresh_datalist_popup(Node* input) {
    if (!input || !input->is_element() || input->tag != "input" || !input->has_attr("list") ||
        input->has_attr("disabled") || input->has_attr("readonly")) {
        if (_open_datalist) {
            _open_datalist = nullptr;
            _open_datalist_hover = -1;
            _dirty_chrome = true;
        }
        return;
    }
    _open_datalist = input;
    Rect pr;
    std::vector<DatalistOption> opts;
    if (!datalist_popup_rect(pr, opts) || opts.empty()) {
        _open_datalist = nullptr;
        _open_datalist_hover = -1;
    } else if (_open_datalist_hover >= static_cast<int>(opts.size())) {
        _open_datalist_hover = static_cast<int>(opts.size()) - 1;
    }
    _dirty_chrome = true;
    _dirty_present = true;
}

void Page::paint_datalist_popup(std::vector<DrawCmd>& dst) const {
    Rect pr;
    std::vector<DatalistOption> opts;
    if (!datalist_popup_rect(pr, opts) || opts.empty()) return;
    const float row_h = 26.0f;
    DisplayList::fill_rect_into(dst, pr, Color::white(), 6.0f);
    DrawCmd border;
    border.op = DrawOp::BorderRect;
    border.rect = pr;
    border.radius = 6.0f;
    border.bt = border.br = border.bb = border.bl = 1.0f;
    border.ct = border.cr = border.cb = border.cl = Color::rgb(100, 116, 139);
    dst.push_back(std::move(border));

    DisplayList::push_clip_into(dst, {pr.x + 1.0f, pr.y + 1.0f, std::max(0.0f, pr.w - 2.0f), std::max(0.0f, pr.h - 2.0f)});
    const int max_vis = std::min(static_cast<int>(opts.size()), 8);
    for (int i = 0; i < max_vis; ++i) {
        float ry = pr.y + 2.0f + static_cast<float>(i) * row_h;
        bool hl = (i == _open_datalist_hover);
        if (hl) {
            DisplayList::fill_rect_into(dst, {pr.x + 2.0f, ry, std::max(0.0f, pr.w - 4.0f), row_h},
                                        Color::rgb(37, 99, 235), 4.0f);
        }
        const auto& opt = opts[static_cast<size_t>(i)];
        std::string text = opt.value;
        if (!opt.label.empty() && opt.label != opt.value) text += "  (" + opt.label + ")";
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {pr.x + 8.0f, ry + 4.0f, std::max(0.0f, pr.w - 16.0f), row_h - 6.0f};
        t.text = std::move(text);
        t.color = hl ? Color::white() : Color::rgb(15, 23, 42);
        t.font_size = 13.0f;
        dst.push_back(std::move(t));
    }
    DisplayList::pop_clip_into(dst);
}

void Page::show_validation_message(NodeRef control, const std::string& message) {
    _invalid_control = message.empty() ? NodeRef() : control;
    _invalid_message = message;
    _invalid_shown_s = 0.0f;
    if (_invalid_control) {
        float ox = 0.0f, oy = 0.0f;
        if (const LayoutBox* box = _layout ? box_of(control, ox, oy) : nullptr) {
            const float view = std::max(1.0f, (static_cast<float>(_h) - chrome_height()) / std::max(0.1f, _zoom)), y = box->border_box.y - oy;
            if (y < _scroll_y || y + box->border_box.h > _scroll_y + view) scroll_view_to(y - view / 3.0f);
        }
    }
    _dirty_chrome = _dirty_present = true;
}

void Page::paint_validation_message(std::vector<DrawCmd>& dst) const {
    if (!_invalid_control || !_layout) return;
    float ox = 0.0f, oy = 0.0f;
    const LayoutBox* box = box_of(_invalid_control.get(), ox, oy);
    if (!box) return;
    constexpr float kFont = 13.0f, kLine = 18.0f, kPad = 9.0f;
    const auto width = [&](std::string_view s) { return _fonts.measure_text(s, FontFamily::Sans, kFont, 400, false); };
    const float widest = std::max(60.0f, std::min(300.0f, static_cast<float>(_w) - 24.0f));
    std::vector<std::string> lines(1);
    const std::string title(validity(*_invalid_control) & kPatternMismatch ? _invalid_control->attr("title") : std::string_view());
    for (const std::string& text : {_invalid_message, title}) {
        if (text.empty()) continue;
        if (!lines.back().empty()) lines.emplace_back();
        for (const std::string_view word : split_ws(text)) {
            std::string longer = lines.back().empty() ? std::string(word) : lines.back() + " " + std::string(word);
            if (!lines.back().empty() && width(longer) > widest) lines.emplace_back(word);
            else lines.back() = std::move(longer);
        }
    }
    float w = 0.0f;
    for (const std::string& l : lines) w = std::max(w, std::min(width(l), widest));
    w = std::ceil(w) + 2.0f * kPad;
    const float h = static_cast<float>(lines.size()) * kLine + 2.0f * kPad - 4.0f;
    const float x = _overscroll_x + (box->border_box.x - ox - _scroll_x) * _zoom;
    const float top = chrome_height() + _overscroll_y + (box->border_box.y - oy - _scroll_y) * _zoom, bottom = top + box->border_box.h * _zoom;
    if (bottom < chrome_height() || top > static_cast<float>(_h)) return;
    const bool above = bottom + 6.0f + h > static_cast<float>(_h) && top - h - 6.0f >= chrome_height();
    const Rect r{std::clamp(x, 2.0f, std::max(2.0f, static_cast<float>(_w) - w - 2.0f)), above ? top - h - 6.0f : bottom + 6.0f, w, h};
    DisplayList::fill_rect_into(dst, r, Color::white(), 6.0f);
    DrawCmd border;
    border.op = DrawOp::BorderRect;
    border.rect = r;
    border.radius = 6.0f;
    border.bt = border.br = border.bb = border.bl = 1.0f;
    border.ct = border.cr = border.cb = border.cl = Color::rgb(217, 119, 6);
    dst.push_back(std::move(border));
    for (size_t i = 0; i < lines.size(); ++i) {
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {r.x + kPad, r.y + kPad - 2.0f + static_cast<float>(i) * kLine, w - 2.0f * kPad, kLine};
        t.text = lines[i];
        t.color = Color::rgb(15, 23, 42);
        t.font_size = kFont;
        dst.push_back(std::move(t));
    }
}

bool Page::picker_popup_rect(Rect& out_rect) const {
    if (!_open_picker || !_layout || !is_modern_picker_input(_open_picker)) return false;
    float ox = 0.0f, oy = 0.0f;
    const LayoutBox* box = box_of(_open_picker, ox, oy);
    if (!box) return false;
    std::string_view type = _open_picker->attr("type");
    float w = 188.0f, h = 110.0f;
    if (ascii_ieq(type, "color")) { w = 188.0f; h = 104.0f; }
    else if (ascii_ieq(type, "date")) { w = 218.0f; h = 186.0f; }
    else if (ascii_ieq(type, "time")) { w = 168.0f; h = 112.0f; }

    const float sx = _overscroll_x + (box->border_box.x - ox - _scroll_x) * _zoom;
    const float sy = chrome_height() + _overscroll_y + (box->border_box.y - oy + box->border_box.h - _scroll_y) * _zoom;
    float py = sy + 2.0f;
    if (py + h > static_cast<float>(_h) && sy - box->border_box.h * _zoom - h - 2.0f >= chrome_height()) {
        py = sy - box->border_box.h * _zoom - h - 2.0f;
    }
    float px = std::clamp(sx, 2.0f, std::max(2.0f, static_cast<float>(_w) - w - 2.0f));
    out_rect = {px, py, std::min(w, static_cast<float>(_w) - 4.0f), h};
    return true;
}

void Page::paint_picker_popup(std::vector<DrawCmd>& dst) const {
    Rect pr;
    if (!picker_popup_rect(pr)) return;
    DisplayList::fill_rect_into(dst, {pr.x + 2.0f, pr.y + 2.0f, pr.w, pr.h}, Color::rgba(0, 0, 0, 64), 6.0f);
    DisplayList::fill_rect_into(dst, pr, Color::white(), 6.0f);
    DrawCmd border;
    border.op = DrawOp::BorderRect;
    border.rect = pr;
    border.radius = 6.0f;
    border.bt = border.br = border.bb = border.bl = 1.0f;
    border.ct = border.cr = border.cb = border.cl = Color::rgb(100, 116, 139);
    dst.push_back(std::move(border));

    std::string_view type = _open_picker->attr("type");
    if (ascii_ieq(type, "color")) {
        const std::string cur = _open_picker->get_control_value();
        for (int i = 0; i < 18; ++i) {
            int col = i % 6;
            int row = i / 6;
            Rect sr{pr.x + 8.0f + static_cast<float>(col) * 29.0f,
                    pr.y + 8.0f + static_cast<float>(row) * 29.0f,
                    24.0f, 24.0f};
            Color sw = Color::black();
            parse_hex_rgb(kColorPalette[i], sw);
            DisplayList::fill_rect_into(dst, sr, sw, 4.0f);
            DrawCmd sb;
            sb.op = DrawOp::BorderRect;
            sb.rect = sr;
            sb.radius = 4.0f;
            const bool active = ascii_ieq(cur, kColorPalette[i]);
            sb.bt = sb.br = sb.bb = sb.bl = active ? 2.0f : 1.0f;
            sb.ct = sb.cr = sb.cb = sb.cl = active ? Color::rgb(37, 99, 235) : Color::rgb(148, 163, 184);
            dst.push_back(std::move(sb));
        }
    } else if (ascii_ieq(type, "date")) {
        // Header: [<]  YYYY-MM  [>]
        DisplayList::fill_rect_into(dst, {pr.x + 6.0f, pr.y + 6.0f, 24.0f, 22.0f}, Color::rgb(241, 245, 249), 4.0f);
        DisplayList::fill_rect_into(dst, {pr.x + pr.w - 30.0f, pr.y + 6.0f, 24.0f, 22.0f}, Color::rgb(241, 245, 249), 4.0f);
        char hdr[32];
        std::snprintf(hdr, sizeof(hdr), "%04d-%02d", _picker_view_year, _picker_view_month);
        auto emit_txt = [&](Rect r, std::string txt, Color c, float sz = 12.0f) {
            DrawCmd t;
            t.op = DrawOp::Text;
            t.rect = r;
            t.text = std::move(txt);
            t.color = c;
            t.font_size = sz;
            dst.push_back(std::move(t));
        };
        emit_txt({pr.x + 13.0f, pr.y + 9.0f, 12.0f, 16.0f}, "<", Color::rgb(15, 23, 42));
        emit_txt({pr.x + 76.0f, pr.y + 9.0f, 70.0f, 16.0f}, hdr, Color::rgb(15, 23, 42), 13.0f);
        emit_txt({pr.x + pr.w - 22.0f, pr.y + 9.0f, 12.0f, 16.0f}, ">", Color::rgb(15, 23, 42));

        int sel_y = 0, sel_m = 0, sel_d = 0;
        const bool has_sel = parse_iso_date(_open_picker->get_control_value(), sel_y, sel_m, sel_d);
        const int dim = days_in_month(_picker_view_year, _picker_view_month);
        for (int d = 1; d <= dim; ++d) {
            int col = (d - 1) % 7;
            int row = (d - 1) / 7;
            Rect cr{pr.x + 8.0f + static_cast<float>(col) * 29.0f,
                    pr.y + 34.0f + static_cast<float>(row) * 28.0f,
                    26.0f, 24.0f};
            const bool is_sel = has_sel && sel_y == _picker_view_year && sel_m == _picker_view_month && sel_d == d;
            if (is_sel) DisplayList::fill_rect_into(dst, cr, Color::rgb(37, 99, 235), 4.0f);
            char dbuf[16];
            std::snprintf(dbuf, sizeof(dbuf), "%d", d);
            emit_txt({cr.x + 5.0f, cr.y + 5.0f, 20.0f, 16.0f}, dbuf, is_sel ? Color::white() : Color::rgb(15, 23, 42));
        }
    } else if (ascii_ieq(type, "time")) {
        int hh = 12, mm = 0;
        parse_iso_time(_open_picker->get_control_value(), hh, mm);
        auto emit_btn = [&](Rect r, const char* lbl) {
            DisplayList::fill_rect_into(dst, r, Color::rgb(241, 245, 249), 4.0f);
            DrawCmd t;
            t.op = DrawOp::Text;
            t.rect = {r.x + 14.0f, r.y + 4.0f, r.w - 16.0f, r.h - 4.0f};
            t.text = lbl;
            t.color = Color::rgb(15, 23, 42);
            t.font_size = 13.0f;
            dst.push_back(std::move(t));
        };
        emit_btn({pr.x + 16.0f, pr.y + 10.0f, 44.0f, 24.0f}, "+H");
        emit_btn({pr.x + 108.0f, pr.y + 10.0f, 44.0f, 24.0f}, "+M");
        emit_btn({pr.x + 16.0f, pr.y + 76.0f, 44.0f, 24.0f}, "-H");
        emit_btn({pr.x + 108.0f, pr.y + 76.0f, 44.0f, 24.0f}, "-M");
        DrawCmd val_t;
        val_t.op = DrawOp::Text;
        val_t.rect = {pr.x + 56.0f, pr.y + 44.0f, 64.0f, 22.0f};
        val_t.text = format_iso_time(hh, mm);
        val_t.color = Color::rgb(15, 23, 42);
        val_t.font_size = 16.0f;
        val_t.font_weight = 700;
        dst.push_back(std::move(val_t));
    }
}

bool Page::handle_picker_click(float mx, float my) {
    Rect pr;
    if (!picker_popup_rect(pr) || !pr.contains(mx, my)) return false;
    const NodeRef inp = _open_picker;
    std::string_view type = inp->attr("type");
    if (ascii_ieq(type, "color")) {
        for (int i = 0; i < 18; ++i) {
            int col = i % 6;
            int row = i / 6;
            Rect sr{pr.x + 8.0f + static_cast<float>(col) * 29.0f,
                    pr.y + 8.0f + static_cast<float>(row) * 29.0f,
                    24.0f, 24.0f};
            if (sr.contains(mx, my)) {
                _open_picker = nullptr;
                _dirty_chrome = true;
                apply_modern_input_value(inp, kColorPalette[i], true);
                return true;
            }
        }
        return true;
    }
    if (ascii_ieq(type, "date")) {
        Rect prev_r{pr.x + 6.0f, pr.y + 6.0f, 24.0f, 22.0f};
        Rect next_r{pr.x + pr.w - 30.0f, pr.y + 6.0f, 24.0f, 22.0f};
        if (prev_r.contains(mx, my)) {
            int d = 1;
            step_iso_date(_picker_view_year, _picker_view_month, d, 1, -1);
            _dirty_chrome = true;
            return true;
        }
        if (next_r.contains(mx, my)) {
            int d = 1;
            step_iso_date(_picker_view_year, _picker_view_month, d, 1, 1);
            _dirty_chrome = true;
            return true;
        }
        const int dim = days_in_month(_picker_view_year, _picker_view_month);
        for (int d = 1; d <= dim; ++d) {
            int col = (d - 1) % 7;
            int row = (d - 1) / 7;
            Rect cr{pr.x + 8.0f + static_cast<float>(col) * 29.0f,
                    pr.y + 34.0f + static_cast<float>(row) * 28.0f,
                    26.0f, 24.0f};
            if (cr.contains(mx, my)) {
                _open_picker = nullptr;
                _dirty_chrome = true;
                apply_modern_input_value(inp, format_iso_date(_picker_view_year, _picker_view_month, d), true);
                return true;
            }
        }
        return true;
    }
    if (ascii_ieq(type, "time")) {
        int hh = 12, mm = 0;
        parse_iso_time(inp->get_control_value(), hh, mm);
        Rect plus_h{pr.x + 16.0f, pr.y + 10.0f, 44.0f, 24.0f};
        Rect plus_m{pr.x + 108.0f, pr.y + 10.0f, 44.0f, 24.0f};
        Rect minus_h{pr.x + 16.0f, pr.y + 76.0f, 44.0f, 24.0f};
        Rect minus_m{pr.x + 108.0f, pr.y + 76.0f, 44.0f, 24.0f};
        if (plus_h.contains(mx, my)) step_iso_time(hh, mm, 0, 1);
        else if (minus_h.contains(mx, my)) step_iso_time(hh, mm, 0, -1);
        else if (plus_m.contains(mx, my)) step_iso_time(hh, mm, 1, 1);
        else if (minus_m.contains(mx, my)) step_iso_time(hh, mm, 1, -1);
        else return true;
        _dirty_chrome = true;
        apply_modern_input_value(inp, format_iso_time(hh, mm), true);
        return true;
    }
    return true;
}

void Page::paint_modern_input_widgets(std::vector<DrawCmd>& dst) const {
    if (!_layout) return;
    std::vector<const LayoutBox*> stack;
    stack.push_back(_layout.get());
    while (!stack.empty()) {
        const LayoutBox* box = stack.back();
        stack.pop_back();
        if (!box) continue;
        if (box->style->visible && box->node && box->node->is_element() && box->node->tag == "input") {
            std::string_view type = box->node->attr("type");
            const Rect& bb = box->border_box;
            const Rect& cb = box->content_box;
            if ((ascii_ieq(type, "date") || ascii_ieq(type, "time")) && bb.w >= 24.0f && bb.h >= 12.0f) {
                if (box->node->get_control_value().empty() && !cb.empty()) {
                    DrawCmd ph;
                    ph.op = DrawOp::Text;
                    ph.rect = cb;
                    ph.text = ascii_ieq(type, "date") ? "yyyy-mm-dd" : "--:--";
                    ph.color = Color::rgb(148, 163, 184);
                    ph.font_size = box->style->font_size;
                    ph.font_family = box->style->font_family;
                    ph.font_families = box->style->font_families;
                    dst.push_back(std::move(ph));
                }
                // Subtle right-side indicator glyph (calendar / clock badge)
                const float iw = 12.0f;
                const float ih = 12.0f;
                Rect ir{bb.x + bb.w - iw - 5.0f, bb.y + (bb.h - ih) * 0.5f, iw, ih};
                DrawCmd ib;
                ib.op = DrawOp::BorderRect;
                ib.rect = ir;
                ib.radius = ascii_ieq(type, "time") ? 6.0f : 2.0f;
                ib.bt = ib.br = ib.bb = ib.bl = 1.0f;
                ib.ct = ib.cr = ib.cb = ib.cl = Color::rgb(100, 116, 139);
                dst.push_back(std::move(ib));
                if (ascii_ieq(type, "date")) {
                    DisplayList::fill_rect_into(dst, {ir.x + 1.0f, ir.y + 1.0f, ir.w - 2.0f, 3.0f},
                                                Color::rgb(100, 116, 139));
                } else {
                    DisplayList::fill_rect_into(dst, {ir.x + 5.5f, ir.y + 3.0f, 1.0f, 4.0f}, Color::rgb(100, 116, 139));
                    DisplayList::fill_rect_into(dst, {ir.x + 5.5f, ir.y + 6.0f, 3.5f, 1.0f}, Color::rgb(100, 116, 139));
                }
            }
        }
        for (size_t i = box->children.size(); i-- > 0;) {
            stack.push_back(box->children[i].get());
        }
    }
}

bool Page::apply_modern_input_value(NodeRef input, std::string_view next_val, bool fire_change) {
    if (!input || !input->is_element() || input->has_attr("disabled") || input->has_attr("readonly")) return false;
    std::string_view type = input->attr("type");
    std::string final_val(next_val);

    // Respect min/max bounds for date and time inputs
    if (ascii_ieq(type, "date") && !final_val.empty()) {
        int y = 0, m = 0, d = 0;
        if (!parse_iso_date(final_val, y, m, d)) return false;
        int my = 0, mm = 0, md = 0;
        if (input->has_attr("min") && parse_iso_date(input->attr("min"), my, mm, md)) {
            if (y < my || (y == my && (m < mm || (m == mm && d < md)))) { y = my; m = mm; d = md; }
        }
        if (input->has_attr("max") && parse_iso_date(input->attr("max"), my, mm, md)) {
            if (y > my || (y == my && (m > mm || (m == mm && d > md)))) { y = my; m = mm; d = md; }
        }
        final_val = format_iso_date(y, m, d);
    } else if (ascii_ieq(type, "time") && !final_val.empty()) {
        int hh = 0, mm = 0;
        if (!parse_iso_time(final_val, hh, mm)) return false;
        int mh = 0, mmin = 0;
        if (input->has_attr("min") && parse_iso_time(input->attr("min"), mh, mmin)) {
            if (hh * 60 + mm < mh * 60 + mmin) { hh = mh; mm = mmin; }
        }
        if (input->has_attr("max") && parse_iso_time(input->attr("max"), mh, mmin)) {
            if (hh * 60 + mm > mh * 60 + mmin) { hh = mh; mm = mmin; }
        }
        final_val = format_iso_time(hh, mm);
    } else if (ascii_ieq(type, "color")) {
        std::string norm;
        if (!normalize_hex_color(final_val, norm)) return false;
        final_val = std::move(norm);
    }

    const bool changed = (input->get_control_value() != final_val);
    if (!changed) return false;
    input->set_user_value(final_val);
    if (input->owner_doc) input->owner_doc->mark_dirty();
    _dirty_present = true;
    DomInputEvent ie{final_val, "insertReplacementText"};
    _js.dispatch_input_event(input, "input", ie);
    if (fire_change && input) {
        _focus_initial_value = final_val;
        commit_change(input);
    }
    return true;
}

bool Page::handle_modern_input_key(NodeRef input, const InputEvent& ev) {
    if (!input || !is_modern_picker_input(input)) return false;
    if (input->has_attr("disabled") || input->has_attr("readonly")) return true;
    std::string_view type = input->attr("type");

    if (ev.key == KeyCode::Escape) {
        if (_open_picker == input.get()) {
            _open_picker = nullptr;
            _dirty_chrome = true;
        } else {
            focus_node(nullptr);
        }
        return true;
    }

    if (ascii_ieq(type, "color")) {
        if (ev.key == KeyCode::Space || ev.key == KeyCode::Return) {
            if (!_picker_type_buf.empty()) {
                std::string buf = _picker_type_buf;
                _picker_type_buf.clear();
                if (!buf.empty() && buf[0] != '#') buf.insert(buf.begin(), '#');
                if (apply_modern_input_value(input, buf, true)) return true;
            }
            _open_picker = (_open_picker == input.get()) ? nullptr : input.get();
            _dirty_chrome = true;
            return true;
        }
        if (ev.key == KeyCode::Up || ev.key == KeyCode::Down || ev.key == KeyCode::Left || ev.key == KeyCode::Right) {
            const std::string cur = input->get_control_value();
            int idx = 0;
            for (int i = 0; i < 18; ++i) {
                if (ascii_ieq(cur, kColorPalette[i])) { idx = i; break; }
            }
            int delta = (ev.key == KeyCode::Right || ev.key == KeyCode::Down) ? 1 : -1;
            idx = ((idx + delta) % 18 + 18) % 18;
            apply_modern_input_value(input, kColorPalette[idx], true);
            return true;
        }
        return true;
    }

    if (ascii_ieq(type, "date")) {
        if (ev.key == KeyCode::Left) {
            _picker_segment = std::max(0, _picker_segment - 1);
            return true;
        }
        if (ev.key == KeyCode::Right) {
            _picker_segment = std::min(2, _picker_segment + 1);
            return true;
        }
        if (ev.key == KeyCode::Up || ev.key == KeyCode::Down) {
            int y = 2026, m = 1, d = 1;
            bool had = parse_iso_date(input->get_control_value(), y, m, d);
            if (!had && input->has_attr("min")) parse_iso_date(input->attr("min"), y, m, d);
            int delta = (ev.key == KeyCode::Up) ? 1 : -1;
            if (had) step_iso_date(y, m, d, _picker_segment, delta);
            _picker_view_year = y;
            _picker_view_month = m;
            apply_modern_input_value(input, format_iso_date(y, m, d), true);
            return true;
        }
        if (ev.key == KeyCode::Backspace || ev.key == KeyCode::Delete) {
            _picker_type_buf.clear();
            apply_modern_input_value(input, "", true);
            return true;
        }
        if (ev.key == KeyCode::Space || ev.key == KeyCode::Return) {
            int y = 2026, m = 1, d = 1;
            if (parse_iso_date(input->get_control_value(), y, m, d)) {
                _picker_view_year = y;
                _picker_view_month = m;
            }
            _open_picker = (_open_picker == input.get()) ? nullptr : input.get();
            _dirty_chrome = true;
            return true;
        }
        return true;
    }

    if (ascii_ieq(type, "time")) {
        if (ev.key == KeyCode::Left) {
            _picker_segment = 0;
            return true;
        }
        if (ev.key == KeyCode::Right) {
            _picker_segment = 1;
            return true;
        }
        if (ev.key == KeyCode::Up || ev.key == KeyCode::Down) {
            int hh = 0, mm = 0;
            bool had = parse_iso_time(input->get_control_value(), hh, mm);
            if (!had && input->has_attr("min")) parse_iso_time(input->attr("min"), hh, mm);
            int delta = (ev.key == KeyCode::Up) ? 1 : -1;
            if (had) step_iso_time(hh, mm, _picker_segment, delta);
            apply_modern_input_value(input, format_iso_time(hh, mm), true);
            return true;
        }
        if (ev.key == KeyCode::Backspace || ev.key == KeyCode::Delete) {
            _picker_type_buf.clear();
            apply_modern_input_value(input, "", true);
            return true;
        }
        if (ev.key == KeyCode::Space || ev.key == KeyCode::Return) {
            _open_picker = (_open_picker == input.get()) ? nullptr : input.get();
            _dirty_chrome = true;
            return true;
        }
        return true;
    }
    return false;
}

bool Page::handle_modern_input_text(NodeRef input, std::string_view text) {
    if (!input || !is_modern_picker_input(input) || text.empty()) return false;
    if (input->has_attr("disabled") || input->has_attr("readonly")) return true;
    std::string_view type = input->attr("type");
    _picker_type_buf.append(text.data(), text.size());
    if (_picker_type_buf.size() > 16) _picker_type_buf.erase(0, _picker_type_buf.size() - 16);

    if (ascii_ieq(type, "color")) {
        std::string cand = _picker_type_buf;
        size_t hash = cand.rfind('#');
        if (hash != std::string::npos) cand = cand.substr(hash);
        if (cand.size() == 6 && cand[0] != '#') cand.insert(cand.begin(), '#');
        std::string norm;
        if (cand.size() >= 7 && normalize_hex_color(std::string_view(cand).substr(0, 7), norm)) {
            _picker_type_buf.clear();
            apply_modern_input_value(input, norm, true);
        }
        return true;
    }
    if (ascii_ieq(type, "date")) {
        int y = 0, m = 0, d = 0;
        if (parse_iso_date(_picker_type_buf, y, m, d)) {
            _picker_type_buf.clear();
            _picker_view_year = y;
            _picker_view_month = m;
            apply_modern_input_value(input, format_iso_date(y, m, d), true);
            return true;
        }
        // Also support 8 contiguous digits YYYYMMDD
        std::string digits;
        for (char c : _picker_type_buf) if (c >= '0' && c <= '9') digits.push_back(c);
        if (digits.size() == 8) {
            std::string formatted = digits.substr(0, 4) + "-" + digits.substr(4, 2) + "-" + digits.substr(6, 2);
            if (parse_iso_date(formatted, y, m, d)) {
                _picker_type_buf.clear();
                _picker_view_year = y;
                _picker_view_month = m;
                apply_modern_input_value(input, format_iso_date(y, m, d), true);
            }
        }
        return true;
    }
    if (ascii_ieq(type, "time")) {
        int hh = 0, mm = 0;
        if (parse_iso_time(_picker_type_buf, hh, mm)) {
            _picker_type_buf.clear();
            apply_modern_input_value(input, format_iso_time(hh, mm), true);
            return true;
        }
        std::string digits;
        for (char c : _picker_type_buf) if (c >= '0' && c <= '9') digits.push_back(c);
        if (digits.size() == 4) {
            std::string formatted = digits.substr(0, 2) + ":" + digits.substr(2, 2);
            if (parse_iso_time(formatted, hh, mm)) {
                _picker_type_buf.clear();
                apply_modern_input_value(input, format_iso_time(hh, mm), true);
            }
        }
        return true;
    }
    return true;
}

DomPointerEvent Page::make_pointer_event(const Node* target, float sx, float sy, float dx, float dy, int button,
                                            uint32_t buttons, int64_t pid, const char* ptype,
                                            bool ctrl, bool shift, bool alt, bool meta,
                                            int detail, Node* related) const {
    DomPointerEvent pe;
    pe.client_x = (sx - _overscroll_x) / std::max(0.1f, _zoom);
    pe.client_y = (sy - chrome_height() - _overscroll_y) / std::max(0.1f, _zoom);
    if (const IframeState* fr = frame_of(target, nullptr, &dx, &dy)) {
        pe.client_x = dx;
        pe.client_y = dy - fr->scroll_y;
    }
    pe.page_x = dx;
    pe.page_y = dy;
    pe.button = button;
    pe.buttons = buttons;
    pe.pointer_id = pid;
    pe.pointer_type = ptype ? ptype : "mouse";
    pe.is_primary = true;
    pe.ctrl = ctrl;
    pe.shift = shift;
    pe.alt = alt;
    pe.meta = meta;
    pe.detail = detail;
    pe.related_target = related_for(target, related);
    return pe;
}

DomKeyboardEvent Page::make_keyboard_event(const InputEvent& ev) const {
    DomKeyboardEvent ke;
    ke.key = ev.key_name;
    ke.code = ev.key_code;
    ke.key_code = ev.dom_key_code;
    ke.ctrl = ev.ctrl;
    ke.shift = ev.shift;
    ke.alt = ev.alt;
    ke.meta = ev.meta;
    ke.repeat = ev.repeat;
    if (ke.key.empty()) {
        switch (ev.key) {
        case KeyCode::Backspace: ke.key = "Backspace"; ke.code = "Backspace"; ke.key_code = 8; break;
        case KeyCode::Delete:    ke.key = "Delete";    ke.code = "Delete";    ke.key_code = 46; break;
        case KeyCode::Return:    ke.key = "Enter";     ke.code = "Enter";     ke.key_code = 13; break;
        case KeyCode::Escape:    ke.key = "Escape";    ke.code = "Escape";    ke.key_code = 27; break;
        case KeyCode::Tab:       ke.key = "Tab";       ke.code = "Tab";       ke.key_code = 9; break;
        case KeyCode::Space:     ke.key = " ";         ke.code = "Space";     ke.key_code = 32; break;
        case KeyCode::Up:        ke.key = "ArrowUp";   ke.code = "ArrowUp";   ke.key_code = 38; break;
        case KeyCode::Down:      ke.key = "ArrowDown"; ke.code = "ArrowDown"; ke.key_code = 40; break;
        case KeyCode::Left:      ke.key = "ArrowLeft"; ke.code = "ArrowLeft"; ke.key_code = 37; break;
        case KeyCode::Right:     ke.key = "ArrowRight";ke.code = "ArrowRight";ke.key_code = 39; break;
        case KeyCode::PageUp:    ke.key = "PageUp";    ke.code = "PageUp";    ke.key_code = 33; break;
        case KeyCode::PageDown:  ke.key = "PageDown";  ke.code = "PageDown";  ke.key_code = 34; break;
        case KeyCode::Home:      ke.key = "Home";      ke.code = "Home";      ke.key_code = 36; break;
        case KeyCode::End:       ke.key = "End";       ke.code = "End";       ke.key_code = 35; break;
        case KeyCode::F5:        ke.key = "F5";        ke.code = "F5";        ke.key_code = 116; break;
        case KeyCode::F11:       ke.key = "F11";       ke.code = "F11";       ke.key_code = 122; break;
        case KeyCode::F12:       ke.key = "F12";       ke.code = "F12";       ke.key_code = 123; break;
        case KeyCode::CharA:     ke.key = ev.shift ? "A" : "a"; ke.code = "KeyA"; ke.key_code = 65; break;
        case KeyCode::CharC:     ke.key = ev.shift ? "C" : "c"; ke.code = "KeyC"; ke.key_code = 67; break;
        case KeyCode::CharD:     ke.key = ev.shift ? "D" : "d"; ke.code = "KeyD"; ke.key_code = 68; break;
        case KeyCode::CharF:     ke.key = ev.shift ? "F" : "f"; ke.code = "KeyF"; ke.key_code = 70; break;
        case KeyCode::CharI:     ke.key = ev.shift ? "I" : "i"; ke.code = "KeyI"; ke.key_code = 73; break;
        case KeyCode::CharL:     ke.key = ev.shift ? "L" : "l"; ke.code = "KeyL"; ke.key_code = 76; break;
        case KeyCode::CharR:     ke.key = ev.shift ? "R" : "r"; ke.code = "KeyR"; ke.key_code = 82; break;
        case KeyCode::CharS:     ke.key = ev.shift ? "S" : "s"; ke.code = "KeyS"; ke.key_code = 83; break;
        case KeyCode::CharT:     ke.key = ev.shift ? "T" : "t"; ke.code = "KeyT"; ke.key_code = 84; break;
        case KeyCode::CharV:     ke.key = ev.shift ? "V" : "v"; ke.code = "KeyV"; ke.key_code = 86; break;
        case KeyCode::CharW:     ke.key = ev.shift ? "W" : "w"; ke.code = "KeyW"; ke.key_code = 87; break;
        case KeyCode::CharX:     ke.key = ev.shift ? "X" : "x"; ke.code = "KeyX"; ke.key_code = 88; break;
        case KeyCode::Plus:      ke.key = "+"; ke.code = "Equal";  ke.key_code = 187; break;
        case KeyCode::Minus:     ke.key = "-"; ke.code = "Minus";  ke.key_code = 189; break;
        case KeyCode::Zero:      ke.key = "0"; ke.code = "Digit0"; ke.key_code = 48; break;
        default: break;
        }
    }
    return ke;
}

// HTML 6.6.7: not if something has the focus already, or if the address points to a place in the page
void Page::apply_autofocus() {
    if (_autofocus_done || !_doc || !_doc->root) return;
    if (_doc->focused_node || !_doc->url_hash.empty()) {
        _autofocus_done = true;
        return;
    }
    std::vector<NodeRef> asking;
    find_in_tree(_doc->root.get(), false, [&](Node* n) {
        if (n->is_element() && n->has_attr("autofocus") && is_focusable_node(n)) asking.push_back(NodeRef(n));
        return false;
    });
    if (asking.empty()) return;
    flush_layout();
    for (const NodeRef& n : asking) {
        Rect r;
        if (!n || !n->connected || !_layout || !_layout->node_rect(n, r)) continue;
        _autofocus_done = true;
        const NodeRef target = n;
        focus_node(target);
        if (target && target->connected)
            scroll_into_view(*target, JsEngine::ScrollAlign::Needed, JsEngine::ScrollAlign::Needed, JsEngine::ScrollBehavior::Instant);
        return;
    }
}

// HTML 6.6.3: the first one inside that asks for the focus, or else that can have it. In dialogs also in all shadow trees
Node* Page::focus_delegate(Node& root, bool dialog) {
    for (const bool asked : {true, false}) {
        std::vector<Node*> todo(1, &root);
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n != &root && n->is_element() && (!asked || n->has_attr("autofocus")) && can_focus(n)) return n;
            for (size_t i = n->children.size(); i-- > 0;) todo.push_back(n->children[i].get());
            if (n != &root && n->shadow_root && (dialog || n->shadow_root->shadow_delegates_focus)) todo.push_back(n->shadow_root.get());
        }
    }
    return nullptr;
}

bool Page::can_focus(const Node* n) {
    if (!_doc || !is_focusable_node(n) || !n->connected || !n->owner_doc) return false;
    const Node* modal = nullptr; // all outside of it is inert
    for (const NodeRef& d : n->owner_doc->modal_dialogs) if (d && d->connected && d->top_layer) modal = d;
    for (const Node* p = n; p; p = p->parent ? p->parent : p->shadow_host) {
        if (p->has_attr("inert")) return false;
        if (p == modal) modal = nullptr;
    }
    if (modal) return false;
    const StyleMap* styles = &_styles;
    if (n->owner_doc == _doc.get()) {
        if ((_doc->needs_style_recompute() || _styles.empty()) && !_in_layout_query) recompute_styles();
    } else {
        flush_iframe_layout_if_dirty(const_cast<Node*>(n));
        const auto frame = std::find_if(_iframes.begin(), _iframes.end(), [&](const auto& f) { return f.second.doc_keepalive.get() == n->owner_doc; });
        if (frame == _iframes.end()) return false;
        styles = &frame->second.styles;
    }
    const auto it = styles->find(n);
    return it != styles->end() && it->second.display != Display::None && it->second.display != Display::Contents && it->second.visible;
}

void Page::focus_node(NodeRef target) {
    if (!_doc) return;
    if (target && !is_focusable_node(target)) target = nullptr;
    NodeRef prev = _doc->focused_node;
    if (prev == target) return;

    if (prev && (is_text_editable_input(prev) || is_modern_picker_input(prev))) {
        if (prev->get_control_value() != _focus_initial_value) {
            const bool had_target = target;
            commit_change(prev);
            if (had_target && (!target || !is_focusable_node(target))) target = nullptr;
        }
    }
    if (_open_select && _open_select != target) {
        _open_select = nullptr;
        _open_select_hover = -1;
        _dirty_chrome = true;
    }
    if (_open_datalist && _open_datalist != target) {
        _open_datalist = nullptr;
        _open_datalist_hover = -1;
        _dirty_chrome = true;
    }
    if (_open_picker && _open_picker != target) {
        _open_picker = nullptr;
        _dirty_chrome = true;
    }
    _picker_type_buf.clear();

    _doc->set_focused(target);
    if (target) ++_focus_changes;
    if (prev && prev->tag == "input") prev->scroll_left = 0.0f; // shows its beginning again
    _dragging_field = nullptr;
    for (const NodeRef& n : {prev, target}) {
        if (n && n->owner_doc != _doc.get()) n->owner_doc->dirty_layout = n->owner_doc->dirty_paint = true;
    }
    if (target) {
        if (_url_focused) { _url_focused = false; _dirty_chrome = true; }
        _focus_initial_value = (is_text_editable_input(target) || is_modern_picker_input(target))
                                   ? target->get_control_value() : std::string{};
        _caret_column = -1.0f;
        if (is_modern_picker_input(target)) {
            std::string_view t = target->attr("type");
            _picker_segment = ascii_ieq(t, "date") ? 2 : (ascii_ieq(t, "time") ? 1 : 0);
        }
        if (target->tag == "input" && target->has_attr("list")) {
            refresh_datalist_popup(target);
        }
        if (Node* ce_host = editable_host(target)) {
            if (!_selection.active || !_selection.focus.node() || !node_contains(ce_host, _selection.focus.node())) {
                std::vector<Node*> tnodes;
                collect_editable_text_nodes(ce_host, tnodes);
                if (!tnodes.empty()) {
                    _selection.anchor = {tnodes.back(), tnodes.back()->text.size()};
                } else {
                    _selection.anchor = {ce_host, 0};
                }
                _selection.focus = _selection.anchor;
                _selection.active = true;
                sync_selection_to_js(true);
            }
            _doc->dirty_paint = true;
        }
        _doc->dirty_layout = true;
    } else {
        _focus_initial_value.clear();
        if (prev && editable_host(prev)) _doc->dirty_paint = true;
    }

    if (prev) {
        _js.dispatch_focus_event(prev, "blur", related_for(prev, target));
        _js.dispatch_focus_event(prev, "focusout", related_for(prev, target));
    }
    if (target) {
        _js.dispatch_focus_event(target, "focus", related_for(target, prev));
        _js.dispatch_focus_event(target, "focusin", related_for(target, prev));
    }
}

void Page::clear_active_state() {
    set_active_state(nullptr);
}

void Page::set_active_state(Node* node) {
    if (_active_node == node && (node || _active_path.empty())) return;
    move_path_state(_active_path, node_path(node), StyleState::Active);
    _active_node = node;
}

namespace {

// Where the word ends or begins that Ctrl with an arrow goes to
size_t word_end_after(std::string_view text, size_t pos) {
    while (pos < text.size()) {
        const utf8::Word word = word_at(text, pos);
        if (word.to <= pos) break;
        pos = word.to;
        if (word.letters) break;
    }
    return pos;
}

size_t word_start_before(std::string_view text, size_t pos) {
    while (pos > 0) {
        const utf8::Word word = word_at(text, previous_grapheme(text, pos));
        if (word.from >= pos) break;
        pos = word.from;
        if (word.letters) break;
    }
    return pos;
}

bool is_password(const Node& field) { return field.tag == "input" && input_type(field) == InputType::Password; }

} // namespace

std::string Page::selected_field_text() const {
    const Node* field = _doc ? _doc->focused_node : nullptr;
    if (!field || !is_text_editable_input(field) || is_password(*field)) return {};
    const size_t from = std::min(field->selection_anchor, field->caret), to = std::max(field->selection_anchor, field->caret);
    const std::string value = field->get_control_value();
    return from < value.size() ? value.substr(from, to - from) : std::string();
}

size_t Page::field_position(Node* field, float x, float y) {
    const LayoutBox* box = field && _layout ? box_of(field, x, y) : nullptr;
    if (!box) return 0;
    const Rect& at = box->content_box;
    return FieldText(*field, box->style, _fonts, at.w).position_at(x - at.x + field->scroll_left, field->tag == "textarea" ? y - at.y + field->scroll_top : 0.0f);
}

// Scrolls a field so that its caret is in view
void Page::reveal_caret(Node& field) {
    float x = 0.0f, y = 0.0f;
    const LayoutBox* box = _layout ? box_of(&field, x, y) : nullptr;
    if (!box) return;
    const FieldText text(field, box->style, _fonts, box->content_box.w);
    const Rect caret = text.caret(field.caret);
    if (field.tag == "textarea") {
        const float top = caret.y - 1.0f, h = box->content_box.h;
        const float to = std::max(0.0f, std::clamp(field.scroll_top, top + text.line_h - h, std::max(top, top + text.line_h - h)));
        set_scroll_position(field, nullptr, field.scroll_left, to, true);
        return;
    }
    const float w = box->content_box.w, most = std::max(0.0f, text.lines[0].w + 2.0f - w);
    field.scroll_left = std::clamp(std::clamp(field.scroll_left, std::min(caret.x, caret.x + caret.w - w), std::max(0.0f, caret.x)), 0.0f, most);
}

void Page::select_in_field(NodeRef field, size_t anchor, size_t caret) {
    const auto before = std::pair(field->selection_anchor, field->caret);
    field->select_text(anchor, caret);
    reveal_caret(*field);
    field->owner_doc->dirty_layout = field->owner_doc->dirty_paint = true;
    if (before != std::pair(field->selection_anchor, field->caret)) _js.field_selected(field, field->selection_anchor != field->caret);
}

// What a click or drag selects there: nothing yet, a word or a line
std::pair<size_t, size_t> Page::field_unit_at(Node* field, float x, float y) {
    const size_t pos = field_position(field, x, y);
    if (_field_unit == SelectBy::Character) return {pos, pos};
    const std::string value = field->get_control_value();
    if (_field_unit == SelectBy::Word && !is_password(*field)) {
        const utf8::Word word = clicked_word(value, pos);
        return {word.from, word.to};
    }
    if (field->tag != "textarea") return {0, value.size()};
    return {pos ? value.rfind('\n', pos - 1) + 1 : 0, std::min(value.find('\n', pos), value.size() - 1) + 1};
}

void Page::drag_in_field(float x, float y) {
    const NodeRef field = _dragging_field;
    const auto [from, to] = field_unit_at(field, x, y);
    if (from < _field_from) select_in_field(field, _field_to, from);
    else select_in_field(field, _field_from, std::max(_field_to, to));
}

// Replaces a part of a field's value; false if the page does not want it
bool Page::edit_field(NodeRef field, size_t from, size_t to, std::string_view text, const char* input_type) {
    _typed = true;
    const DomInputEvent event{std::string(text), input_type};
    if (!_js.dispatch_input_event(field, "beforeinput", event) || !field) return false;
    std::string value = field->get_control_value();
    from = utf8::start(value.data(), value.size(), from); // the page may have changed the value
    to = std::max(from, utf8::start(value.data(), value.size(), to));
    std::string insert;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
        const bool newline = text[i] == '\r' || text[i] == '\n';
        insert += newline ? (field->tag == "input" ? ' ' : '\n') : text[i];
    }
    const bool removed = to > from;
    value.erase(from, to - from);
    insert = room_for(*field, value, insert);
    if (insert.empty() && !removed) return false;
    value.insert(from, insert);
    field->set_user_value(value);
    field->select_text(from + insert.size(), from + insert.size());
    _caret_column = -1.0f;
    reveal_caret(*field);
    field->owner_doc->mark_dirty();
    if (field->tag == "input" && field->has_attr("list")) refresh_datalist_popup(field);
    _js.field_selected(field, false);
    _js.dispatch_input_event(field, "input", event);
    return true;
}

void Page::handle_field_key(NodeRef foc, const InputEvent& ev) {
    const bool editable = !foc->has_attr("disabled") && !foc->has_attr("readonly"), area = foc->tag == "textarea";
    const std::string val = foc->get_control_value();
    const size_t pos = std::min<size_t>(foc->caret, val.size()), anchor = std::min<size_t>(foc->selection_anchor, val.size());
    const size_t from = std::min(pos, anchor), to = std::max(pos, anchor);
    const bool secret = is_password(*foc);
    const auto word_before = [&] { return secret ? 0 : word_start_before(val, pos); };
    const auto word_after = [&] { return secret ? val.size() : word_end_after(val, pos); };
    const auto move = [&](size_t at, bool keep_column = false) {
        if (!keep_column) _caret_column = -1.0f;
        select_in_field(foc, ev.shift ? anchor : at, at);
    };

    if (ev.ctrl && ev.key == KeyCode::CharA) return select_in_field(foc, 0, val.size());
    if (ev.ctrl && (ev.key == KeyCode::CharC || ev.key == KeyCode::CharX)) {
        if (from == to || secret) return;
        PlatformWindow::set_clipboard_text(val.substr(from, to - from));
        if (ev.key == KeyCode::CharX && editable) edit_field(foc, from, to, "", "deleteByCut");
        return;
    }
    if (ev.ctrl && ev.key == KeyCode::CharV) {
        const std::string clip = PlatformWindow::get_clipboard_text();
        if (editable && !clip.empty()) edit_field(foc, from, to, clip, "insertFromPaste");
        return;
    }
    switch (ev.key) {
        case KeyCode::Backspace:
            if (!editable) return;
            if (from < to) edit_field(foc, from, to, "", "deleteContentBackward");
            else if (pos > 0) edit_field(foc, ev.ctrl ? word_before() : previous_grapheme(val, pos), pos, "", ev.ctrl ? "deleteWordBackward" : "deleteContentBackward");
            return;
        case KeyCode::Delete:
            if (!editable) return;
            if (from < to) edit_field(foc, from, to, "", "deleteContentForward");
            else if (pos < val.size()) edit_field(foc, pos, ev.ctrl ? word_after() : next_grapheme(val, pos), "", ev.ctrl ? "deleteWordForward" : "deleteContentForward");
            return;
        case KeyCode::Left:
            return move(ev.ctrl ? word_before() : from < to && !ev.shift ? from : pos > 0 ? previous_grapheme(val, pos) : 0);
        case KeyCode::Right:
            return move(ev.ctrl ? word_after() : from < to && !ev.shift ? to : pos < val.size() ? next_grapheme(val, pos) : pos);
        case KeyCode::Home:
        case KeyCode::End:
        case KeyCode::Up:
        case KeyCode::Down:
        case KeyCode::PageUp:
        case KeyCode::PageDown: {
            const bool back = ev.key == KeyCode::Home || ev.key == KeyCode::Up || ev.key == KeyCode::PageUp;
            const bool in_line = ev.key == KeyCode::Home || ev.key == KeyCode::End;
            float x = 0.0f, y = 0.0f;
            const LayoutBox* box = area && !(in_line && ev.ctrl) && _layout ? box_of(foc, x, y) : nullptr;
            if (!box) {
                if (in_line) move(back ? 0 : val.size());
                return;
            }
            const FieldText text(*foc, box->style, _fonts, box->content_box.w);
            const size_t line = text.line_of(pos);
            if (in_line) return move(back ? text.line_start(line) : text.position_in(line, 1e9f));
            const bool page = ev.key == KeyCode::PageUp || ev.key == KeyCode::PageDown;
            const size_t by = page ? std::max<size_t>(1, static_cast<size_t>(box->content_box.h / std::max(1.0f, text.line_h))) : 1;
            const size_t next = back ? line - std::min(line, by) : std::min(line + by, text.lines.size() - 1);
            if (_caret_column < 0.0f) _caret_column = text.x_of(pos);
            if (next != line) move(text.position_in(next, _caret_column), true);
            return;
        }
        case KeyCode::Return:
            if (area) {
                if (editable) edit_field(foc, from, to, "\n", "insertLineBreak");
                return;
            }
            if (val != _focus_initial_value) {
                _focus_initial_value = val;
                commit_change(foc);
            }
            if (Node* form = foc ? form_owner(foc) : nullptr) submit_form(form, foc, true);
            return;
        case KeyCode::Escape: return focus_node(nullptr);
        default: return;
    }
}

bool Page::update_range_from_pointer(NodeRef n, float doc_x, float doc_y, bool fire_change) {
    if (!n || !n->is_element() || n->tag != "input" || !ascii_ieq(n->attr("type"), "range") || !_layout || !_doc)
        return false;
    const LayoutBox* lb = box_of(n, doc_x, doc_y);
    if (!lb || lb->border_box.w < 1.0f || lb->border_box.h < 1.0f) return false;
    const Rect bb = lb->border_box;
    float rmin = 0.0f, rmax = 100.0f, rstep = 1.0f;
    bool step_any = false;
    if (n->has_attr("min")) parse_float(n->attr("min"), rmin);
    if (n->has_attr("max")) parse_float(n->attr("max"), rmax);
    if (rmax <= rmin) rmax = rmin + 100.0f;
    if (n->has_attr("step")) {
        std::string_view sv = trim_view(n->attr("step"));
        if (ascii_ieq(sv, "any")) step_any = true;
        else if (parse_float(sv, rstep) && rstep <= 0.0f) rstep = 1.0f;
    }
    const float frac = (bb.w >= bb.h)
        ? std::clamp((doc_x - bb.x) / std::max(1.0f, bb.w), 0.0f, 1.0f)
        : std::clamp(1.0f - (doc_y - bb.y) / std::max(1.0f, bb.h), 0.0f, 1.0f);
    float val = rmin + frac * (rmax - rmin);
    if (!step_any && rstep > 0.0f) {
        val = rmin + std::round((val - rmin) / rstep) * rstep;
        val = std::clamp(val, rmin, rmax);
    }
    char buf[64];
    if (std::fabs(val - std::round(val)) < 1e-4f) {
        std::snprintf(buf, sizeof(buf), "%.0f", std::round(val));
    } else {
        std::snprintf(buf, sizeof(buf), "%.4g", val);
    }
    std::string next_val(buf);
    const bool changed = (n->get_control_value() != next_val);
    if (changed) {
        n->set_user_value(next_val);
        _doc->dirty_paint = true;
        _dirty_present = true;
        DomInputEvent ie;
        ie.data = next_val;
        ie.input_type = "insertReplacementText";
        _js.dispatch_input_event(n, "input", ie);
    }
    if (fire_change) {
        commit_change(n);
    }
    return changed;
}

void Page::update_hover(int mx, int my, const InputEvent* src_ev) {
    _last_mouse_x = mx;
    _last_mouse_y = my;
    if (_ctx_open && !_ctx_items.empty()) {
        const float menu_w = 196.0f;
        const float row_h = 26.0f;
        const float menu_h = static_cast<float>(_ctx_items.size()) * row_h + 8.0f;
        const float rx = std::clamp(_ctx_x, 4.0f, std::max(4.0f, static_cast<float>(_w) - menu_w - 4.0f));
        const float ry = std::clamp(_ctx_y, chrome_height() + 2.0f,
                                    std::max(chrome_height() + 2.0f, static_cast<float>(_h) - menu_h - 4.0f));
        Rect mr{rx, ry, menu_w, menu_h};
        int nh = -1;
        if (mr.contains(static_cast<float>(mx), static_cast<float>(my))) {
            nh = std::clamp(static_cast<int>((static_cast<float>(my) - ry - 4.0f) / row_h),
                            0, static_cast<int>(_ctx_items.size()) - 1);
        }
        if (nh != _ctx_hover) {
            _ctx_hover = nh;
            _dirty_chrome = true;
        }
        return;
    }
    if (_open_select) {
        Rect pr;
        std::vector<Node*> opts;
        if (select_popup_rect(pr, opts) && pr.contains(static_cast<float>(mx), static_cast<float>(my))) {
            int idx = static_cast<int>((static_cast<float>(my) - pr.y - 2.0f) / 26.0f);
            idx = std::clamp(idx, 0, static_cast<int>(opts.size()) - 1);
            if (idx != _open_select_hover) {
                _open_select_hover = idx;
                _dirty_chrome = true;
            }
            return;
        }
    }
    if (_open_datalist) {
        Rect pr;
        std::vector<DatalistOption> opts;
        if (datalist_popup_rect(pr, opts) && pr.contains(static_cast<float>(mx), static_cast<float>(my))) {
            int idx = static_cast<int>((static_cast<float>(my) - pr.y - 2.0f) / 26.0f);
            idx = std::clamp(idx, 0, static_cast<int>(opts.size()) - 1);
            if (idx != _open_datalist_hover) {
                _open_datalist_hover = idx;
                _dirty_chrome = true;
            }
            return;
        }
    }
    if (!_layout || !_doc) return;
    float ch = chrome_height();
    float dx = 0.0f, dy = 0.0f;
    NodeRef hit;
    if (static_cast<float>(my) >= ch) {
        screen_to_doc(static_cast<float>(mx), static_cast<float>(my), dx, dy);
        hit = hit_test_page(dx, dy);
    }

    const bool ctrl = src_ev ? src_ev->ctrl : false;
    const bool shift = src_ev ? src_ev->shift : false;
    const bool alt = src_ev ? src_ev->alt : false;
    const bool meta = src_ev ? src_ev->meta : false;
    const uint32_t btns = src_ev ? src_ev->buttons_mask : _pointer_buttons;
    hit = _js.pointer_target(hit, make_pointer_event(hit, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                                     0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, nullptr));
    if (!_layout || !_doc) return;

    if (hit != _hovered_node) {
        const NodeRef old = _hovered_node;
        // Handlers may destroy or move any of these nodes: fix both paths before the first event
        const std::vector<NodeRef> unhovered = hover_path(old), path = hover_path(hit);
        size_t left = unhovered.size(), entered = path.size();
        while (left > 0 && entered > 0 && unhovered[left - 1] == path[entered - 1]) --left, --entered;
        auto send = [&](const NodeRef& to, const char* pointer_type, const char* mouse_type, Node* related) {
            if (!to) return;
            const auto pe = make_pointer_event(to, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                               0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, related);
            _js.dispatch_pointer_event(to, pointer_type, pe);
            _js.dispatch_mouse_event(to, mouse_type, pe);
        };
        send(old, "pointerout", "mouseout", hit);
        for (size_t i = 0; i < left; ++i) send(unhovered[i], "pointerleave", "mouseleave", hit);
        _hovered_node = hit;
        move_path_state(_hover_path, hover_path(hit), StyleState::Hover);
        if (_devtools_open) _dirty_chrome = true;

        send(hit, "pointerover", "mouseover", old);
        for (size_t i = entered; i-- > 0;) {
            if (path[i] && path[i]->is_element()) send(path[i], "pointerenter", "mouseenter", old);
        }
    }

    if (hit) {
        auto pe_mv = make_pointer_event(hit, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                        0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, nullptr);
        _js.dispatch_pointer_event(hit, "pointermove", pe_mv);
        _js.dispatch_mouse_event(hit, "mousemove", pe_mv);
    }

    // Native HTML Drag-and-Drop gesture tracking (threshold -> dragstart -> dragenter/dragover/dragleave)
    if (_dnd.pending && (btns & 1u)) {
        const float dist = std::hypot(static_cast<float>(mx) - _dnd.start_x,
                                      static_cast<float>(my) - _dnd.start_y);
        if (dist >= 5.0f) {
            _dnd.pending = false;
            NodeRef cand = _dnd.candidate;
            if (cand) {
                std::string def_text;
                std::string def_uri;
                if (cand->tag == "a" && cand->has_attr("href")) {
                    Url u = Url::resolve(document_base(*cand), cand->attr("href"));
                    def_uri = u.valid ? u.str() : std::string(cand->attr("href"));
                    def_text = def_uri;
                } else if (cand->tag == "img" && cand->has_attr("src")) {
                    Url u = Url::resolve(document_base(*cand), cand->attr("src"));
                    def_uri = u.valid ? u.str() : std::string(cand->attr("src"));
                }
                _js.begin_drag_session(cand, def_text, def_uri);
                auto pe_ds = make_pointer_event(cand, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                                0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, nullptr);
                bool start_ok = _js.dispatch_drag_event(cand, "dragstart", pe_ds);
                if (start_ok && cand) {
                    _dnd.active = true;
                    _dnd.source = cand;
                    _dnd.current_target = nullptr;
                    _dnd.drop_accepted = false;
                    _selection.dragging = false;
                } else {
                    _js.end_drag_session();
                    _dnd = {};
                }
            }
        }
    }
    if (_dnd.active && (btns & 1u)) {
        NodeRef prev_t = _dnd.current_target;
        if (hit != prev_t) {
            if (hit) {
                auto pe_en = make_pointer_event(hit, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                                0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, prev_t);
                _js.dispatch_drag_event(hit, "dragenter", pe_en);
            }
            if (prev_t) {
                auto pe_lv = make_pointer_event(prev_t, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                                0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, hit);
                _js.dispatch_drag_event(prev_t, "dragleave", pe_lv);
            }
            _dnd.current_target = hit;
            _dnd.drop_accepted = false;
        }
        if (_dnd.current_target) {
            auto pe_ov = make_pointer_event(_dnd.current_target, static_cast<float>(mx), static_cast<float>(my), dx, dy,
                                            0, btns, 1, "mouse", ctrl, shift, alt, meta, 0, nullptr);
            bool ov_allowed = _js.dispatch_drag_event(_dnd.current_target, "dragover", pe_ov);
            // Per HTML DnD spec: calling preventDefault() on dragover accepts the drop
            _dnd.drop_accepted = !ov_allowed;
        }
        return;
    }

    if (_dragging_field && (btns & 1u) && _layout) drag_in_field(dx, dy);

    // Live mouse drag text selection across inline text nodes
    if (_selection.dragging && (btns & 1u) && _layout) {
        Node* scope = (_selection.anchor.node() && editable_host(_selection.anchor.node()))
                          ? editable_host(_selection.anchor.node()) : nullptr;
        DomPoint pt;
        if (hit_test_text_point(dx, dy, pt, scope)) {
            if (pt.node.get() != _selection.focus.node() || pt.offset != _selection.focus.offset()) {
                _selection.focus = pt;
                _selection.active = true;
                sync_selection_to_js(true);
                _doc->dirty_paint = true;
                _dirty_present = true;
            }
        }
    }

    if (_resizing.node && (btns & 1u)) resize_to(dx, dy);

    // Live <input type="range"> drag scrubbing while left mouse button is held
    if (_dragging_range && (btns & 1u) && _layout) {
        update_range_from_pointer(_dragging_range, dx, dy, false);
    }

    // Live <video>/<audio> seekbar drag-scrubbing while left mouse button is held
    if (_scrubbing_media && (btns & 1u) && _layout) {
        if (const LayoutBox* mb = box_of(_scrubbing_media, dx, dy)) {
            if (MediaElementPlayer* mp = ensure_media_player(_scrubbing_media)) {
                if (mp->duration > 0.0) {
                    mp->seek(static_cast<double>(MediaBar(mb->border_box, _scrubbing_media->tag == "video").moment(dx)) * mp->duration, _scrubbing_media);
                    _doc->dirty_paint = true;
                    _dirty_present = true;
                    _js.dispatch_event(_scrubbing_media, "timeupdate");
                }
            }
        }
    }
}

void Page::handle_mouse_down(const InputEvent& ev) {
    if (_doc) _doc->pointer_input = true;
    _last_mouse_x = ev.x;
    _last_mouse_y = ev.y;
    const uint32_t bit = (ev.button == 0) ? 1u : (ev.button == 2 ? 2u : 4u);
    _pointer_buttons = ev.buttons_mask ? ev.buttons_mask : (_pointer_buttons | bit);

    // 0. Check open floating Context Menu first
    if (_ctx_open) {
        const float menu_w = 196.0f;
        const float row_h = 26.0f;
        const float menu_h = static_cast<float>(_ctx_items.size()) * row_h + 8.0f;
        const float rx = std::clamp(_ctx_x, 4.0f, std::max(4.0f, static_cast<float>(_w) - menu_w - 4.0f));
        const float ry = std::clamp(_ctx_y, chrome_height() + 2.0f,
                                    std::max(chrome_height() + 2.0f, static_cast<float>(_h) - menu_h - 4.0f));
        Rect mr{rx, ry, menu_w, menu_h};
        if (ev.button == 0 && mr.contains(static_cast<float>(ev.x), static_cast<float>(ev.y)) && !_ctx_items.empty()) {
            int idx = std::clamp(static_cast<int>((static_cast<float>(ev.y) - ry - 4.0f) / row_h),
                                 0, static_cast<int>(_ctx_items.size()) - 1);
            ContextAction act = _ctx_items[static_cast<size_t>(idx)].action;
            bool en = _ctx_items[static_cast<size_t>(idx)].enabled;
            close_context_menu();
            if (en) execute_context_action(act);
            _mousedown_node = nullptr;
            return;
        }
        close_context_menu();
        if (ev.button == 0) {
            _mousedown_node = nullptr;
            return;
        }
    }

    // 0b. Check DevTools drawer close button / intercept clicks inside drawer
    if (_devtools_open) {
        const float dh = std::clamp(static_cast<float>(_h) * 0.28f, 120.0f, 220.0f);
        const float dy = std::max(chrome_height(), static_cast<float>(_h) - dh);
        if (static_cast<float>(ev.y) >= dy) {
            if (ev.button == 0 && ev.x >= _w - 28 && ev.y <= static_cast<int>(dy + 26.0f)) {
                set_devtools_open(false);
            }
            _mousedown_node = nullptr;
            return;
        }
    }

    // 0c. Check URL autocomplete suggestion dropdown
    if (!_headless && _url_focused && !_autocomplete_items.empty()) {
        const float py = tab_bar_height() + toolbar_height();
        const float px = 114.0f;
        const float pw = std::max(160.0f, static_cast<float>(_w) - px - 52.0f);
        const float row_h = 26.0f;
        const float ph = static_cast<float>(_autocomplete_items.size()) * row_h + 6.0f;
        Rect ar{px, py, pw, ph};
        if (ev.button == 0 && ar.contains(static_cast<float>(ev.x), static_cast<float>(ev.y))) {
            int idx = std::clamp(static_cast<int>((static_cast<float>(ev.y) - py - 3.0f) / row_h),
                                 0, static_cast<int>(_autocomplete_items.size()) - 1);
            std::string chosen = _autocomplete_items[static_cast<size_t>(idx)].url;
            _url_focused = false;
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            _dirty_chrome = true;
            navigate(chosen, true);
            _mousedown_node = nullptr;
            return;
        }
    }

    // 1. Check open <select>, <datalist>, and color/date/time picker popups first
    if (_open_picker) {
        Rect pr;
        if (ev.button == 0 && picker_popup_rect(pr) && pr.contains(static_cast<float>(ev.x), static_cast<float>(ev.y))) {
            handle_picker_click(static_cast<float>(ev.x), static_cast<float>(ev.y));
            _mousedown_node = nullptr;
            return;
        }
        _open_picker = nullptr;
        _dirty_chrome = true;
    }
    if (_open_datalist) {
        Rect pr;
        std::vector<DatalistOption> opts;
        if (ev.button == 0 && datalist_popup_rect(pr, opts) &&
            pr.contains(static_cast<float>(ev.x), static_cast<float>(ev.y))) {
            int idx = std::clamp(static_cast<int>((static_cast<float>(ev.y) - pr.y - 2.0f) / 26.0f),
                                 0, static_cast<int>(opts.size()) - 1);
            const NodeRef inp = _open_datalist;
            std::string chosen = opts[static_cast<size_t>(idx)].value;
            _open_datalist = nullptr;
            _open_datalist_hover = -1;
            _dirty_chrome = true;
            if (inp) {
                bool changed = (inp->get_control_value() != chosen);
                inp->set_user_value(chosen);
                inp->select_text(chosen.size(), chosen.size());
                if (inp->owner_doc) inp->owner_doc->mark_dirty();
                if (changed) {
                    _focus_initial_value = chosen;
                    _js.dispatch_input_event(inp, "input", DomInputEvent{chosen, "insertReplacementText"});
                    if (inp) commit_change(inp);
                }
            }
            _mousedown_node = nullptr;
            return;
        }
        _open_datalist = nullptr;
        _open_datalist_hover = -1;
        _dirty_chrome = true;
    }
    if (_open_select) {
        Rect pr;
        std::vector<Node*> opts;
        if (select_popup_rect(pr, opts) && pr.contains(static_cast<float>(ev.x), static_cast<float>(ev.y))) {
            int idx = std::clamp(static_cast<int>((static_cast<float>(ev.y) - pr.y - 2.0f) / 26.0f),
                                 0, static_cast<int>(opts.size()) - 1);
            const NodeRef sel = _open_select;
            int prev_idx = sel->selected_option_index();
            _open_select = nullptr;
            _open_select_hover = -1;
            _dirty_chrome = true;
            if (idx != prev_idx) {
                choose_option(sel, idx);
            }
            _mousedown_node = nullptr;
            return;
        }
        _open_select = nullptr;
        _open_select_hover = -1;
        _dirty_chrome = true;
    }

    // 2. Check browser chrome (Tab Bar, Toolbar, Find Bar)
    const float ch = chrome_height();
    if (!_headless && static_cast<float>(ev.y) < ch) {
        const float tbh = tab_bar_height();
        const float tlh = toolbar_height();
        // 2a. Tab bar hit test
        if (tbh > 0.0f && static_cast<float>(ev.y) < tbh) {
            if (ev.button == 0 || ev.button == 1) {
                const int ntabs = static_cast<int>(_tabs.size());
                const float plus_w = 26.0f;
                const float avail_w = std::max(60.0f, static_cast<float>(_w) - plus_w - 12.0f);
                const float tab_w = std::clamp(avail_w / std::max(1, ntabs), 64.0f, 180.0f);
                for (int i = 0; i < ntabs; ++i) {
                    float tx = 6.0f + static_cast<float>(i) * (tab_w + 3.0f);
                    if (ev.x >= static_cast<int>(tx) && ev.x < static_cast<int>(tx + tab_w)) {
                        if (ev.button == 1 || ev.x >= static_cast<int>(tx + tab_w - 18.0f)) {
                            _browser.close_tab(i);
                        } else {
                            _browser.switch_tab(i);
                        }
                        return;
                    }
                }
                float px = std::min(static_cast<float>(_w) - plus_w - 4.0f,
                                    6.0f + static_cast<float>(ntabs) * (tab_w + 3.0f));
                if (ev.button == 0 && ev.x >= static_cast<int>(px) && ev.x <= static_cast<int>(px + plus_w)) {
                    _browser.new_tab(kHomePage, true);
                }
            }
            return;
        }
        // 2b. Find bar hit test
        if (_find_open && static_cast<float>(ev.y) >= tbh + tlh) {
            if (ev.button == 0) {
                float fbar_w = std::clamp(static_cast<float>(_w) - 180.0f, 100.0f, 280.0f);
                float bx = 10.0f + fbar_w + 76.0f;
                if (ev.x >= 10 && ev.x < static_cast<int>(10.0f + fbar_w)) {
                    _find_focused = true;
                    _url_focused = false;
                    _dirty_chrome = true;
                } else if (ev.x >= static_cast<int>(bx) && ev.x < static_cast<int>(bx + 24.0f)) {
                    find_next(true);
                } else if (ev.x >= static_cast<int>(bx + 28.0f) && ev.x < static_cast<int>(bx + 52.0f)) {
                    find_next(false);
                } else if (ev.x >= static_cast<int>(bx + 56.0f) && ev.x < static_cast<int>(bx + 80.0f)) {
                    close_find();
                }
            }
            return;
        }
        // 2c. Main toolbar hit test
        if (ev.button == 0) {
            focus_node(nullptr);
            _find_focused = false;
            if (ev.x >= 8 && ev.x < 36) { _url_focused = false; _autocomplete_items.clear(); _dirty_chrome = true; go_back(); return; }
            if (ev.x >= 42 && ev.x < 70) { _url_focused = false; _autocomplete_items.clear(); _dirty_chrome = true; go_forward(); return; }
            if (ev.x >= 76 && ev.x < 104) { _url_focused = false; _autocomplete_items.clear(); _dirty_chrome = true; reload(); return; }

            const bool show_zoom = std::fabs(_zoom - _base_zoom) > 0.04f;
            const float zoom_badge_w = show_zoom ? 52.0f : 0.0f;
            const bool show_star = (_w >= 260);
            const bool show_inline_plus = (!show_tab_bar() && !is_touch_device() && _w >= 320);
            float right_used = 12.0f;
            if (show_zoom) right_used += zoom_badge_w + 6.0f;
            if (show_inline_plus) right_used += 34.0f;
            if (show_star) right_used += 34.0f;
            float bar_x = 114.0f;
            float bar_w = std::max(80.0f, static_cast<float>(_w) - bar_x - right_used);
            float rx = bar_x + bar_w + 6.0f;
            if (show_star) {
                if (ev.x >= static_cast<int>(rx) && ev.x < static_cast<int>(rx + 28.0f)) {
                    _browser.toggle_bookmark();
                    return;
                }
                rx += 34.0f;
            }
            if (show_inline_plus) {
                if (ev.x >= static_cast<int>(rx) && ev.x < static_cast<int>(rx + 28.0f)) {
                    _browser.new_tab(kHomePage, true);
                    return;
                }
                rx += 34.0f;
            }
            if (show_zoom && ev.x >= static_cast<int>(rx)) {
                reset_zoom(true);
                return;
            }
            if (ev.x >= 114) {
                _address.press(_fonts, ev, _url_focused);
                _autocomplete_idx = -1;
                _find_focused = false;
                _url_focused = true;
                update_autocomplete();
                _dirty_chrome = true;
                return;
            }
        }
        return;
    }
    if (_url_focused) { _url_focused = false; _autocomplete_items.clear(); _autocomplete_idx = -1; _dirty_chrome = true; }
    if (_find_focused) { _find_focused = false; _dirty_chrome = true; }
    if (!_layout || !_doc) return;

    float dx = 0.0f, dy = 0.0f;
    screen_to_doc(static_cast<float>(ev.x), static_cast<float>(ev.y), dx, dy);
    const NodeRef hit = hit_test_page(dx, dy);
    _mousedown_node = hit;
    if (!hit) {
        focus_node(nullptr);
        return;
    }

    const uint64_t ts = ev.timestamp_ms ? ev.timestamp_ms : (_synthetic_ms += 16);
    if (ev.button == 0 && _last_click_ms > 0 && ts >= _last_click_ms && (ts - _last_click_ms) <= 400 &&
        std::abs(ev.x - _last_click_x) <= 6 && std::abs(ev.y - _last_click_y) <= 6) {
        ++_click_detail;
    } else {
        _click_detail = 1;
    }
    _last_click_ms = ts;
    _last_click_x = ev.x;
    _last_click_y = ev.y;

    set_active_state(hit);

    auto pe = make_pointer_event(hit, static_cast<float>(ev.x), static_cast<float>(ev.y), dx, dy,
                                 ev.button, _pointer_buttons, 1, "mouse",
                                 ev.ctrl, ev.shift, ev.alt, ev.meta, _click_detail, nullptr);
    if (hit->owner_doc) _js.note_user_activation(*hit->owner_doc);
    if (!ev.from_touch) _js.pointer_down(hit, pe);
    bool pd_ok = ev.from_touch || _js.dispatch_pointer_event(hit, "pointerdown", pe);
    if (has_pending_navigation()) return;
    bool md_ok = _js.dispatch_mouse_event(hit, "mousedown", pe);
    if (has_pending_navigation()) return;

    if (ev.button == 0 && pd_ok && md_ok) {
        const NodeRef foc = nearest_focusable(hit);
        focus_node(foc);
        if (foc && is_text_editable_input(foc)) {
            _dragging_field = foc;
            _caret_column = -1.0f;
            _field_unit = _click_detail == 1 ? SelectBy::Character : _click_detail == 2 ? SelectBy::Word : SelectBy::Line;
            if (ev.shift) _field_from = _field_to = std::min<size_t>(foc->selection_anchor, foc->get_control_value().size());
            else std::tie(_field_from, _field_to) = field_unit_at(foc, dx, dy);
            drag_in_field(dx, dy);
            if (foc->tag == "input" && foc->has_attr("list")) refresh_datalist_popup(foc);
            clear_page_selection(true);
        } else if (foc && editable_host(foc)) {
            Node* host = editable_host(foc);
            Node* explicit_drag = nullptr;
            for (Node* cur = hit; cur && cur != host->parent; cur = cur->parent) {
                if (cur->is_element() && cur->has_attr("draggable") && ascii_ieq(cur->attr("draggable"), "true")) {
                    explicit_drag = cur;
                    break;
                }
            }
            if (explicit_drag) {
                _dnd = {};
                _dnd.candidate = explicit_drag;
                _dnd.start_x = static_cast<float>(ev.x);
                _dnd.start_y = static_cast<float>(ev.y);
                _dnd.pending = true;
            } else {
                DomPoint pt;
                if (!hit_test_text_point(dx, dy, pt, host)) {
                    pt = {host, 0};
                }
                if (ev.shift && _selection.active && _selection.anchor.node() &&
                    node_contains(host, _selection.anchor.node())) {
                    _selection.focus = pt;
                } else if (_click_detail == 2 && pt.node && pt.node->is_text()) {
                    const utf8::Word word = clicked_word(pt.node->text, pt.offset);
                    _selection.anchor = {pt.node, word.from};
                    _selection.focus = {pt.node, word.to};
                } else {
                    _selection.anchor = pt;
                    _selection.focus = pt;
                }
                _selection.active = true;
                _selection.dragging = true;
                sync_selection_to_js(true);
                _doc->dirty_paint = true;
                _dirty_present = true;
            }
        } else if (!is_native_form_widget(hit)) {
            Node* drag_el = find_draggable_ancestor(hit);
            if (drag_el) {
                _dnd = {};
                _dnd.candidate = drag_el;
                _dnd.start_x = static_cast<float>(ev.x);
                _dnd.start_y = static_cast<float>(ev.y);
                _dnd.pending = true;
            } else {
                DomPoint pt;
                if (hit_test_text_point(dx, dy, pt, nullptr)) {
                    if (ev.shift && _selection.active && _selection.anchor.node()) {
                        _selection.focus = pt;
                    } else if (_click_detail == 2 && pt.node && pt.node->is_text()) {
                        const utf8::Word word = clicked_word(pt.node->text, pt.offset);
                        _selection.anchor = {pt.node, word.from};
                        _selection.focus = {pt.node, word.to};
                    } else {
                        _selection.anchor = pt;
                        _selection.focus = pt;
                    }
                    _selection.active = true;
                    _selection.dragging = true;
                    sync_selection_to_js(true);
                    _doc->dirty_paint = true;
                    _dirty_present = true;
                } else {
                    clear_page_selection(true);
                }
            }
        }
        // Start <input type="range"> drag-scrubbing immediately on left mouse press
        if (hit && hit->is_element() && hit->tag == "input" && ascii_ieq(hit->attr("type"), "range")) {
            _dragging_range = hit;
            update_range_from_pointer(hit, dx, dy, false);
        }
        // Start seekbar drag-scrubbing if pressing directly on a media element's controls timeline
        for (NodeRef cur = hit; cur && _layout; cur = cur->parent) {
            if (cur->is_element() && (cur->tag == "video" || cur->tag == "audio") && cur->has_attr("controls")) {
                if (const LayoutBox* mb = box_of(cur, dx, dy)) {
                    const MediaBar bar(mb->border_box, cur->tag == "video");
                    if (bar.on(bar.track, dx, dy)) {
                        if (MediaElementPlayer* mp = ensure_media_player(cur); mp && mp->duration > 0.0) {
                            _scrubbing_media = cur;
                            _js.dispatch_event(cur, "seeking");
                            if (cur) mp->seek(static_cast<double>(bar.moment(dx)) * mp->duration, cur);
                            _doc->dirty_paint = true;
                            _dirty_present = true;
                        }
                    }
                }
                break;
            }
        }
        // The slider has the press: no drag of what it is in, no text selection
        const bool resizing = start_resizing(hit, dx, dy);
        if (resizing) _dragging_field = nullptr;
        if (_dragging_range || _scrubbing_media || resizing) _dnd.pending = _selection.dragging = false;
    }
}

void Page::handle_mouse_up(const InputEvent& ev) {
    _last_mouse_x = ev.x;
    _last_mouse_y = ev.y;
    const uint32_t bit = (ev.button == 0) ? 1u : (ev.button == 2 ? 2u : 4u);
    _pointer_buttons = ev.buttons_mask ? ev.buttons_mask : (_pointer_buttons & ~bit);
    clear_active_state();

    if (_dragging_range && ev.button == 0) {
        const NodeRef rg = _dragging_range;
        _dragging_range = nullptr;
        _mousedown_node = nullptr;
        float rdx = 0.0f, rdy = 0.0f;
        if (static_cast<float>(ev.y) >= chrome_height()) {
            screen_to_doc(static_cast<float>(ev.x), static_cast<float>(ev.y), rdx, rdy);
            update_range_from_pointer(rg, rdx, rdy, true);
        } else {
            commit_change(rg);
        }
        return;
    }

    if (_scrubbing_media && ev.button == 0) {
        const NodeRef sm = _scrubbing_media;
        _scrubbing_media = nullptr;
        _mousedown_node = nullptr;
        _js.dispatch_event(sm, "seeked");
        _js.dispatch_event(sm, "timeupdate");
        return;
    }

    if (_dnd.active && ev.button == 0) {
        float ddx = 0.0f, ddy = 0.0f;
        NodeRef drop_hit;
        if (_layout && _doc && static_cast<float>(ev.y) >= chrome_height()) {
            screen_to_doc(static_cast<float>(ev.x), static_cast<float>(ev.y), ddx, ddy);
            drop_hit = hit_test_page(ddx, ddy);
        }
        NodeRef drop_target = _dnd.current_target ? _dnd.current_target : drop_hit;
        NodeRef src = _dnd.source;
        const bool accepted = _dnd.drop_accepted;
        if (accepted && drop_target) {
            auto pe_dr = make_pointer_event(drop_target, static_cast<float>(ev.x), static_cast<float>(ev.y), ddx, ddy,
                                            0, _pointer_buttons, 1, "mouse",
                                            ev.ctrl, ev.shift, ev.alt, ev.meta, 0, nullptr);
            _js.dispatch_drag_event(drop_target, "drop", pe_dr);
        }
        if (src) {
            auto pe_end = make_pointer_event(src, static_cast<float>(ev.x), static_cast<float>(ev.y), ddx, ddy,
                                             0, _pointer_buttons, 1, "mouse",
                                             ev.ctrl, ev.shift, ev.alt, ev.meta, 0, nullptr);
            _js.dispatch_drag_event(src, "dragend", pe_end);
        }
        _js.end_drag_session();
        _dnd = {};
        _mousedown_node = nullptr;
        return;
    }
    if (_dnd.pending && ev.button == 0) {
        _dnd = {};
    }

    if (ev.button == 0) _dragging_field = nullptr;
    if (ev.button == 0) _resizing = {};
    if (ev.button == 0) _selection.dragging = false;

    if (!_layout || !_doc) { _mousedown_node = nullptr; return; }
    float dx = 0.0f, dy = 0.0f;
    NodeRef hit;
    if (static_cast<float>(ev.y) >= chrome_height()) {
        screen_to_doc(static_cast<float>(ev.x), static_cast<float>(ev.y), dx, dy);
        hit = hit_test_page(dx, dy);
    }

    const auto pointer_event = [&] {
        return make_pointer_event(hit, static_cast<float>(ev.x), static_cast<float>(ev.y), dx, dy,
                                  ev.button, _pointer_buttons, 1, "mouse",
                                  ev.ctrl, ev.shift, ev.alt, ev.meta, _click_detail, nullptr);
    };
    if (!ev.from_touch) hit = _js.pointer_target(hit, pointer_event());
    if (!_doc) { _mousedown_node = nullptr; return; }
    const auto pe = pointer_event();
    if (hit && !ev.from_touch) _js.dispatch_pointer_event(hit, "pointerup", pe);
    if (hit && !has_pending_navigation()) _js.dispatch_mouse_event(hit, "mouseup", pe);
    if (!ev.from_touch && !_pointer_buttons) _js.pointer_up(pe);
    if (has_pending_navigation()) { _mousedown_node = nullptr; return; }

    Node* down_node = _mousedown_node;
    _mousedown_node = nullptr;

    if (ev.button == 0 && hit && down_node) { // also after text was selected
        Node* click_target = common_ancestor(down_node, hit);
        if (click_target) activate_element(click_target, ev, dx, dy);
    } else if (ev.button == 1 && hit) {
        // Middle-click (button == 1): open link in a new background tab
        if (!_js.dispatch_mouse_event(hit, "auxclick", pe) || !_doc || !hit->connected) return;
        for (Node* cur = hit; cur; cur = cur->event_parent()) {
            if (cur->is_element() && (cur->tag == "a" || cur->tag == "area") && cur->has_attr("href")) {
                const Url next = openable(Url::resolve(document_base(*cur), cur->attr("href")), cur->attr("href"));
                if (next.valid && !is_javascript_url(cur->attr("href"))) open_in_tab(*cur, next);
                break;
            }
        }
    } else if (ev.button == 2 && static_cast<float>(ev.y) >= chrome_height()) {
        // Right-click (button == 2): fire W3C contextmenu event, then open floating menu unless prevented
        bool allow_menu = true;
        if (hit) _js.dispatch_mouse_event(hit, "auxclick", pe);
        if (!_doc) return;
        if (hit) {
            auto pe = make_pointer_event(hit, static_cast<float>(ev.x), static_cast<float>(ev.y), dx, dy,
                                         2, _pointer_buttons, 1, "mouse",
                                         ev.ctrl, ev.shift, ev.alt, ev.meta, 1, nullptr);
            allow_menu = _js.dispatch_mouse_event(hit, "contextmenu", pe);
        }
        if (allow_menu) {
            open_context_menu(ev.x, ev.y, hit);
        }
    }
}

void Page::handle_click(int mx, int my, bool from_touch) {
    InputEvent md{};
    md.from_touch = from_touch;
    md.type = EventType::MouseDown; md.x = mx; md.y = my; md.button = 0; md.buttons_mask = 1;
    handle_mouse_down(md);
    _dnd.pending = _selection.dragging = false; // a click does not move
    if (flush_pending_navigation()) return;
    InputEvent mu{};
    mu.from_touch = from_touch;
    mu.type = EventType::MouseUp; mu.x = mx; mu.y = my; mu.button = 0; mu.buttons_mask = 0;
    handle_mouse_up(mu);
    flush_pending_navigation();
}

const Page::IframeState* Page::frame_of(const Node* n, Node** element, float* x, float* y) const {
    const Document* d = n ? static_cast<const Document*>(n->owner_doc) : nullptr;
    if (!d || !_doc || d == _doc.get()) return nullptr;
    for (const auto& [id, st] : _iframes) {
        if (st.doc_keepalive.get() != d) continue;
        Node* el = _doc->find_by_node_id(id);
        if (!el || el->iframe_doc.get() != d) return nullptr;
        if (element) *element = el;
        const IframeState* inner = &st;
        std::vector<std::pair<const LayoutBox*, float>> way; // the boxes of the frames and how far they are scrolled, the innermost first
        for (const Node* at = el; x && y && at; at = containing_frame(at->owner_doc)) {
            const LayoutBox* layout = layout_around(*at);
            const LayoutBox* fb = layout ? layout->find_box(at) : nullptr;
            const auto around = _iframes.find(at->id);
            if (!fb || around == _iframes.end()) return nullptr;
            way.emplace_back(fb, around->second.scroll_y);
        }
        for (auto it = way.rbegin(); it != way.rend(); ++it) {
            const auto& [fb, scrolled] = *it;
            *x = (*x - fb->content_box.x) / fb->style->zoom;
            *y = (*y - fb->content_box.y) / fb->style->zoom + scrolled;
        }
        return inner;
    }
    return nullptr;
}

const LayoutBox* Page::box_of(const Node* n, float& x, float& y) const {
    if (!n || !_doc || !_layout) return nullptr;
    if (n->owner_doc == _doc.get()) return _layout->find_box(n);
    const IframeState* fr = frame_of(n, nullptr, &x, &y);
    return fr && fr->layout ? fr->layout->find_box(n) : nullptr;
}

Node* Page::related_for(const Node* target, Node* related) const {
    while (target && related && target->owner_doc != related->owner_doc) related = containing_frame(related->owner_doc);
    return related;
}

std::vector<NodeRef> Page::hover_path(Node* n) const {
    std::vector<NodeRef> path;
    while (n) {
        path.emplace_back(n);
        Node* up = n->parent;
        if (!up) frame_of(n, &up);
        n = up;
    }
    return path;
}

Node* Page::hit_test_page(float dx, float dy) {
    Node* hit = hit_node(dx, dy);
    while (hit && hit->iframe_doc && hit->iframe_doc->root && hit->tag == "iframe") {
        // The frame's layout holds raw node pointers, too: bring it up to date first
        Node* root = hit->iframe_doc->root.get();
        flush_iframe_layout_if_dirty(root);
        const LayoutBox* layout = layout_around(*hit);
        const LayoutBox* box = layout ? layout->find_box(hit) : nullptr;
        const auto fr = _iframes.find(hit->id);
        if (!box || !box->content_box.contains(dx, dy) || fr == _iframes.end() || !fr->second.layout || root->owner_doc->dirty_layout) return hit;
        dx = (dx - box->content_box.x) / box->style->zoom;
        dy = (dy - box->content_box.y) / box->style->zoom + fr->second.scroll_y;
        const Node* inner = fr->second.layout->hit_test(dx, dy, 0.0f, 0.0f, nullptr, &_inside_svg);
        if (!inner || !inner->connected) return hit;
        hit = const_cast<Node*>(inner);
    }
    return hit;
}

void Page::open_in_tab(const Node& link, const Url& url) {
    const uint32_t client_id = node_document_id(link);
    const Url& client = client_url(client_id);
    if (!is_url_allowed_from(client, url)) return;
    if (!frame_allows(containing_frame(static_cast<const Document*>(link.owner_doc)), "allow-popups")) return log_console("[security] Blocked new tab of a frame: " + url.str());
    _browser.new_tab(url.str(), false, navigation_policy(client, element_referrer_policy(link, client_referrer_policy(client_id))));
}

void Page::follow_link(NodeRef link, bool by_script, ClickActivation::Tab tab) {
    if (!link || !_doc) return;
    const std::string_view raw_href = link->attr("href");
    if (is_javascript_url(raw_href)) {
        if (by_script) _script_links.push_back(link); // not inside the script that runs
        else execute_javascript_url(raw_href, link);
        return;
    }
    PendingNavigation nav;
    nav.kind = PendingNavigation::Kind::Get;
    nav.url = openable(Url::resolve(document_base(*link), raw_href), raw_href);
    nav.fragment = raw_href.find('#') != std::string_view::npos;
    nav.source = link;
    nav.by_user = _user_activation;
    if (!nav.url.valid) return;
    if (nav.url.scheme == "blob" && link->has_attr("download")) return log_console("blob: addresses cannot be downloaded yet: " + nav.url.str());
    const Node* frame = containing_frame(link->owner_doc);
    if (link->has_attr("download")) {
        // A frame needs the user for it
        if (frame && (!frame_allows(frame, "allow-downloads") || !_user_activation))
            return log_console("[security] Blocked download of a frame: " + nav.url.str());
        const uint32_t client_id = node_document_id(*link);
        const Url& client = client_url(client_id);
        if (!is_url_allowed_from(client, nav.url)) return;
        const std::string url = nav.url.str(), name(link->attr("download"));
        const RequestPolicy policy = navigation_policy(client, element_referrer_policy(*link, client_referrer_policy(client_id)));
        JsEngine::NavigationAsk ask;
        ask.url = url, ask.source = link, ask.user = _user_activation, ask.download = &name;
        if (frame || _js.ask_navigation(ask)) start_download(nav.url, name, policy);
        return;
    }
    if (tab != ClickActivation::Tab::Same && !_user_activation) return log_console("[security] Blocked new tab of a script: " + nav.url.str());
    if (tab == ClickActivation::Tab::Behind) return open_in_tab(*link, nav.url);
    nav.new_tab = tab == ClickActivation::Tab::Front;
    Node* to = nullptr;
    if (!nav.new_tab && !_user_activation && choose_navigable(*link, navigation_target(*link), to) == Navigable::NewTab)
        return log_console("[security] Blocked new tab of a frame: " + nav.url.str());
    start_navigation(std::move(nav), *link, navigation_target(*link));
}

// The element that a click on `hit` activates (DOM 2.9). A checkbox and a radio button change before the event.
ClickActivation Page::begin_activation(Node* hit, bool bubbles, bool composed) {
    ClickActivation act;
    for (Node* cur = hit; cur; cur = !bubbles || (!cur->parent && !composed) ? nullptr : cur->event_parent()) {
        if (!cur->is_element()) continue;
        const std::string& tag = cur->tag;
        if (tag == "label") {
            act.target = cur;
            Node* control = cur->labeled_control();
            for (Node* n = hit; n != cur; n = n->event_parent()) // not for a click on a control inside
                if (n == control || n->is_interactive()) return act;
            act.other = control;
            return act;
        }
        if (tag != "input" && tag != "button" && tag != "select" && !((tag == "a" || tag == "area") && cur->has_attr("href")) &&
            !((tag == "audio" || tag == "video") && cur->has_attr("controls")) && !cur->summarized_details()) continue;
        act.target = cur;
        const bool radio = tag == "input" && ascii_ieq(cur->attr("type"), "radio");
        if (!radio && !(tag == "input" && ascii_ieq(cur->attr("type"), "checkbox"))) return act;
        act.was_on = cur->is_checked();
        act.was_indeterminate = cur->is_indeterminate();
        if (radio) act.other = cur->checked_in_group();
        cur->set_checked(radio || !act.was_on);
        cur->set_indeterminate(false);
        if (cur->owner_doc) cur->owner_doc->mark_dirty();
        return act;
    }
    return act;
}

// After the event of the click. In a script navigations wait until it has ended
void Page::end_activation(ClickActivation& act, bool prevented, bool by_script) {
    const NodeRef cur = act.target;
    if (!cur || !_doc) return;
    const bool input = cur->tag == "input";
    const std::string_view type = input || cur->tag == "button" ? cur->attr("type") : std::string_view();
    if (input && (ascii_ieq(type, "checkbox") || ascii_ieq(type, "radio"))) {
        if (prevented) {
            cur->set_checked(act.was_on);
            cur->set_indeterminate(act.was_indeterminate);
            if (act.other) act.other->set_checked(true);
            if (cur->owner_doc) cur->owner_doc->mark_dirty();
        } else if (cur->connected && cur->is_checked() != act.was_on) {
            _js.dispatch_input_event(cur, "input", DomInputEvent{"", ""});
            commit_change(cur);
        }
        return;
    }
    if (prevented || cur->is_disabled()) return;
    if (cur->tag == "label") {
        if (!act.other || act.other->is_disabled()) return;
        const NodeRef control = act.other;
        if (can_focus(control)) focus_node(control);
        if (!control || !_doc) return;
        DomPointerEvent pe;
        pe.detail = 1;
        ClickActivation of_control = begin_activation(control, true, true);
        const bool run = _js.dispatch_mouse_event(control, "click", pe);
        end_activation(of_control, !run, by_script);
    } else if (ascii_ieq(type, "reset")) {
        if (Node* form = form_owner(cur)) reset_form(form);
    } else if (input ? ascii_ieq(type, "submit") || ascii_ieq(type, "image") : cur->tag == "button" && !ascii_ieq(type, "button")) {
        if (Node* form = form_owner(cur); form && form->connected) submit_form(form, cur, true, by_script);
    } else if (Node* details = cur->summarized_details()) {
        const std::string_view open;
        _js.change_attribute(details, "open", details->has_attr("open") ? nullptr : &open);
        if (_doc) _doc->mark_dirty();
    } else if (cur->tag == "a" || cur->tag == "area") {
        follow_link(cur, by_script, act.tab);
    }
}

void Page::activate_element(NodeRef hit, const InputEvent& ev, float dx, float dy) {
    if (!hit || !_doc || (hit->is_disabled() && hit->tag != "fieldset")) return;
    struct Activation {
        bool& on;
        explicit Activation(bool& b) : on(b) { on = true; }
        ~Activation() { on = false; }
    } activation(_user_activation);
    auto pe = make_pointer_event(hit, static_cast<float>(ev.x), static_cast<float>(ev.y), dx, dy,
                                 0, 0, 1, "mouse", ev.ctrl, ev.shift, ev.alt, ev.meta,
                                 std::max(1, _click_detail), nullptr);
    ClickActivation act = begin_activation(hit, true, true);
    act.tab = ClickActivation::tab_of(ev.ctrl, ev.shift);
    const bool run = _js.dispatch_mouse_event(hit, "click", pe);
    if (!run) end_activation(act, true, false);
    if (has_pending_navigation()) return; // onclick already queued form.submit() / location navigation

    if (_click_detail == 2) {
        _js.dispatch_mouse_event(hit, "dblclick", pe);
        if (has_pending_navigation()) return;
    }
    const NodeRef cur = act.target;
    if (!run || !cur) return;
    end_activation(act, false, false);
    if (_doc && cur && cur->connected && !cur->is_disabled()) open_control(cur, dx, dy);
}

// What only the user can open: the pickers, lists, and the controls of a player
void Page::open_control(NodeRef cur, float dx, float dy) {
    if (cur->tag == "input") {
        if (is_modern_picker_input(cur)) {
            if (ascii_ieq(cur->attr("type"), "date")) {
                int y = 2026, m = 1, d = 1;
                if (parse_iso_date(cur->get_control_value(), y, m, d)) {
                    _picker_view_year = y;
                    _picker_view_month = m;
                }
            }
            _open_picker = (_open_picker == cur.get()) ? nullptr : cur.get();
            _dirty_chrome = true;
        } else if (cur->has_attr("list")) {
            refresh_datalist_popup(cur);
        }
    } else if (cur->tag == "select") {
        _open_select = (_open_select == cur) ? nullptr : cur;
        _open_select_hover = _open_select ? cur->selected_option_index() : -1;
        _dirty_chrome = true;
    } else if ((cur->tag == "audio" || cur->tag == "video") && _layout) {
        if (const LayoutBox* mb = box_of(cur, dx, dy)) {
            const MediaBar bar(mb->border_box, cur->tag == "video");
            if (bar.on(bar.full, dx, dy)) {
                const bool shown = ask_fullscreen(FullscreenAsk::Element, *cur, 0, false) == cur.get();
                ask_fullscreen(shown ? FullscreenAsk::Leave : FullscreenAsk::Enter, *cur, 0, false);
                return;
            }
            MediaElementPlayer* mp = ensure_media_player(cur);
            if (mp) {
                if (bar.on(bar.mute, dx, dy)) {
                    mp->muted = !mp->muted;
                    mp->sync_node_ui(cur);
                    _doc->dirty_paint = true;
                    _js.dispatch_event(cur, "volumechange");
                } else if (bar.on(bar.track, dx, dy) && mp->duration > 0.0) {
                    _js.dispatch_event(cur, "seeking");
                    if (!cur) return;
                    mp->seek(static_cast<double>(bar.moment(dx)) * mp->duration, cur);
                    _doc->dirty_paint = true;
                    _js.dispatch_event(cur, "seeked");
                    _js.dispatch_event(cur, "timeupdate");
                } else {
                    toggle_playback(cur);
                }
            }
        }
    }
}

void Page::cycle_focus(bool backwards) {
    if (!_doc || !_doc->root) return;
    struct FocusCand {
        Node* node = nullptr;
        int tabindex = 0; // >0 sorted first ascending, 0 follows in DOM order
    };
    std::vector<FocusCand> positive;
    std::vector<FocusCand> regular;
    walk_nodes(_doc->root.get(), false, [&](Node* n) {
        if (n->is_element()) {
            auto sit = _styles.find(n);
            if (sit != _styles.end() && sit->second.display == Display::None) return false;
            if (is_tab_focusable(n, _styles)) {
                int ti = 0;
                if (n->has_attr("tabindex")) {
                    float fv = 0.0f;
                    if (parse_float(n->attr("tabindex"), fv)) ti = static_cast<int>(fv);
                }
                if (ti > 0) positive.push_back({n, ti});
                else regular.push_back({n, 0});
            }
        }
        return true;
    });
    std::stable_sort(positive.begin(), positive.end(),
                     [](const FocusCand& a, const FocusCand& b) { return a.tabindex < b.tabindex; });

    std::vector<Node*> focusables;
    focusables.reserve(positive.size() + regular.size());
    for (const auto& c : positive) focusables.push_back(c.node);
    for (const auto& c : regular) focusables.push_back(c.node);
    if (focusables.empty()) return;

    Node* cur = _doc->focused_node;
    auto it = std::find(focusables.begin(), focusables.end(), cur);
    size_t next_idx = 0;
    if (it == focusables.end()) {
        next_idx = backwards ? (focusables.size() - 1) : 0;
    } else {
        size_t pos = static_cast<size_t>(it - focusables.begin());
        if (backwards) next_idx = (pos == 0) ? (focusables.size() - 1) : (pos - 1);
        else next_idx = (pos + 1) % focusables.size();
    }
    const NodeRef chosen = focusables[next_idx];
    focus_node(chosen);
    if (chosen && chosen->tag == "input" && is_text_editable_input(chosen)) select_in_field(chosen, 0, chosen->get_control_value().size());
    if (_doc) _doc->dirty_paint = true;
    // Scroll newly focused element into view if off-screen
    if (chosen && _layout) {
        if (const LayoutBox* box = _layout->find_box(chosen)) {
            const float vis_h = std::max(1.0f, (static_cast<float>(_h) - chrome_height()) / std::max(0.1f, _zoom));
            if (box->border_box.y < _scroll_y) {
                scroll_view_to(box->border_box.y - 24.0f);
            } else if (box->border_box.y + box->border_box.h > _scroll_y + vis_h) {
                scroll_view_to(box->border_box.y + box->border_box.h - vis_h + 24.0f);
            }
        }
    }
}

void Page::reset_form(NodeRef form) {
    if (!form || !_doc) return;
    bool dp = false;
    _js.dispatch_event(form, "reset", &dp);
    if (dp || !form) return;
    for (Node* n : form_controls(form))
        if (n->tag == "input" || n->tag == "textarea" || n->tag == "select") n->reset_control();
    _js.form_was_reset(form);
    if (!_doc) return;
    if (_doc->focused_node && is_text_editable_input(_doc->focused_node)) {
        _focus_initial_value = _doc->focused_node->get_control_value();
    }
    _doc->mark_dirty();
}

// The user takes another option of a <select>
void Page::choose_option(NodeRef select, int index) {
    select->select_option_index(index);
    select->owner_doc->mark_dirty();
    _js.choice_changed(select);
    _js.dispatch_input_event(select, "input", DomInputEvent{"", "insertReplacementText"});
    if (!has_pending_navigation()) commit_change(select);
}

// The user is done with a new value
void Page::commit_change(NodeRef control) {
    if (!control) return;
    control->set_user_interacted();
    _js.dispatch_event(control, "change");
}

void Page::submit_form(NodeRef form, NodeRef submitter, bool fire_event, bool defer) {
    if (!form || !_doc || !in_page(*form)) return; // HTML 4.10.21.3: it cannot navigate
    if (!frame_allows(containing_frame(static_cast<const Document*>(form->owner_doc)), "allow-forms"))
        return log_console("[security] Blocked form submission in a sandboxed frame");
    const bool unchecked = form->has_attr("novalidate") || (submitter && submitter->has_attr("formnovalidate"));
    if (fire_event) for (Node* n : form_controls(form)) n->set_user_interacted(); // also without a check
    if (fire_event && !unchecked && (!_js.validate_form(form) || !form || !_doc)) return;
    if (fire_event && !_js.dispatch_submit_event(form, submitter)) return;
    if (!form || !in_page(*form) || (fire_event && has_pending_navigation())) return;

    // The button that submits may replace each of the form's own settings
    const auto setting = [&](std::string_view of_button, std::string_view of_form) -> std::string_view {
        return submitter && submitter->has_attr(of_button) ? submitter->attr(of_button) : form->attr(of_form);
    };
    if (ascii_ieq(setting("formmethod", "method"), "dialog")) return _js.close_dialog_of(form, submitter);

    // HTML 4.10.21.4 "pick an encoding for the form"
    Encoding encoding = Encoding::None;
    for (const std::string_view label : split_ws(form->attr("accept-charset")))
        if (encoding = encoding_of_label(label); encoding != Encoding::None) break;
    if (encoding == Encoding::None) encoding = form->has_attr("accept-charset") ? Encoding::Utf8 : form->owner_doc->encoding;
    encoding = output_encoding(encoding);
    std::vector<FormEntry> entries;
    if (!_js.form_entries(form, submitter, encoding_name(encoding), entries) || !form || !_doc) return;

    std::string_view action_attr = setting("formaction", "action");
    Url action_url = document_base(*form);
    if (!action_attr.empty()) action_url = Url::resolve(action_url, action_attr);
    else if (form->owner_doc == _doc.get()) action_url = _current_url;
    else if (const Url& own = client_url(node_document_id(*form)); own.valid) action_url = own;
    if (!action_url.valid) return;
    // A navigation runs it in the page, which is not for the form of a frame to do
    if (is_javascript_url(action_attr) && form->owner_doc != _doc.get()) return;

    std::string_view method = setting("formmethod", "method");
    PendingNavigation nav;
    if (ascii_ieq(method, "post")) {
        nav.kind = PendingNavigation::Kind::PostForm;
        nav.url = std::move(action_url);
        nav.body = encode_form(entries, form_encoding(setting("formenctype", "enctype")), encoding, nav.content_type);
        nav.entries = std::move(entries);
    } else {
        if (!is_javascript_url(action_attr)) action_url.set_query(encode_form(entries, FormEncoding::Url, encoding, nav.content_type));
        action_url.set_fragment({});
        nav.kind = PendingNavigation::Kind::Get;
        nav.url = std::move(action_url);
    }
    nav.ask = true;
    nav.by_user = _user_activation;
    nav.push_history = _loaded || form->owner_doc != _doc.get(); // HTML 4.10.22.3: before the page is loaded the entry is replaced
    nav.source = submitter ? submitter : form;
    start_navigation(std::move(nav), *form, submitter && submitter->has_attr("formtarget") ? trim_view(submitter->attr("formtarget"))
                                                                                              : navigation_target(*form));
    if (!defer) flush_pending_navigation();
}

bool Page::flush_pending_navigation() {
    if (_pending_nav.kind == PendingNavigation::Kind::None) return false;
    PendingNavigation nav = std::move(_pending_nav);
    _pending_nav = {};
    const Url client = nav.in_frame ? nav.client : _current_url;
    const ReferrerPolicy referrer_policy = nav.referrer_policy.value_or(_referrer_policy);

    if (nav.kind != PendingNavigation::Kind::Traverse && !nav.new_tab && yields_to_user(nav.by_user)) return false;
    if (nav.kind == PendingNavigation::Kind::Reload) {
        reload(true);
        return true;
    }
    if (nav.kind == PendingNavigation::Kind::Traverse) {
        for (const auto& step : nav.steps) {
            const uint64_t shown = _last_document;
            int64_t to = 0;
            if (step_target(step, _history_idx, to)) traverse_history(static_cast<int>(to - _history_idx), true, step.asked);
            else if (!step.key.empty()) _js.traversal_failed(step.key, "InvalidStateError");
            if (_last_document != shown || _document_request || has_any_pending_navigation()) return _last_document != shown || _document_request; // its handlers decide
        }
        return false;
    }
    if (nav.ask && !agreed(nav)) return false;
    if (nav.kind == PendingNavigation::Kind::Get) {
        if (!is_url_allowed_from(client, nav.url)) return true;
        if (nav.new_tab) {
            _browser.new_tab(nav.url.str(), true, navigation_policy(client, referrer_policy));
            return true;
        }
        if (!may_leave()) return false;
        tell_navigation(nav.url.str());
        _push_same = nav.push_same;
        navigate(nav.url.str(), nav.push_history, navigation_policy(client, referrer_policy), false);
        _push_same = false;
        return true;
    }
    if (nav.kind == PendingNavigation::Kind::PostForm) {
        if (!is_url_allowed_from(client, nav.url)) return true;
        if (!may_leave()) return false;
        tell_navigation(nav.url.str());
        Navigation post;
        post.request.url = nav.url;
        post.request.method = "POST";
        post.request.body = std::move(nav.body);
        post.request.headers.emplace_back("Content-Type", nav.content_type.empty() ? "application/x-www-form-urlencoded" : nav.content_type);
        post.request.policy = navigation_policy(client, referrer_policy);
        post.push = nav.push_history;
        request_document(std::move(post));
        return true;
    }
    return false;
}

void Page::handle_text_input(const InputEvent& ev) {
    if (ev.text.empty()) return;
    if (_find_focused) {
        set_find_query(_find_query + ev.text);
        return;
    }
    if (_url_focused) {
        _address.insert(ev.text);
        _autocomplete_idx = -1;
        update_autocomplete();
        _dirty_chrome = true;
        return;
    }
    if (!_doc) return;
    const NodeRef foc = _doc->focused_node;
    if (!foc) return;
    if (is_modern_picker_input(foc)) {
        handle_modern_input_text(foc, ev.text);
        return;
    }
    if (Node* ce_host = editable_host(foc)) {
        handle_contenteditable_text_input(ce_host, ev.text, "insertText");
        return;
    }
    if (!is_text_editable_input(foc) || foc->has_attr("disabled") || foc->has_attr("readonly")) return;

    edit_field(foc, std::min(foc->selection_anchor, foc->caret), std::max(foc->selection_anchor, foc->caret), ev.text, "insertText");
}

void Page::handle_key_event(const InputEvent& ev, bool is_down) {
    if (_doc && is_down) _doc->pointer_input = false;
    // Browser-level shortcuts always handled first on KeyDown
    if (is_down) {
        if (ev.key == KeyCode::Escape && _ctx_open) {
            close_context_menu();
            return;
        }
        if (ev.key == KeyCode::Escape && _fills_window) return leave_fullscreen();
        if (ev.key == KeyCode::F12 || (ev.ctrl && ev.shift && ev.key == KeyCode::CharI)) {
            toggle_devtools();
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::CharT) {
            _browser.new_tab(kHomePage, true);
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::CharW) {
            _browser.close_tab(_active_tab);
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::Tab) {
            _browser.cycle_tab(ev.shift);
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::CharF) {
            open_find();
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::CharD) {
            _browser.toggle_bookmark();
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::CharL) {
            _address.select_all();
            _autocomplete_idx = -1;
            _url_focused = true;
            _find_focused = false;
            update_autocomplete();
            _dirty_chrome = true;
            return;
        }
        if (ev.ctrl && ev.key == KeyCode::Plus) { set_zoom(_zoom * 1.2f, true); return; }
        if (ev.ctrl && ev.key == KeyCode::Minus) { set_zoom(_zoom / 1.2f, true); return; }
        if (ev.ctrl && ev.key == KeyCode::Zero) { reset_zoom(true); return; }
        if (ev.key == KeyCode::F5 || (ev.ctrl && ev.key == KeyCode::CharR)) { reload(); return; }
        if (ev.alt && ev.key == KeyCode::Left) { go_back(); return; }
        if (ev.alt && ev.key == KeyCode::Right) { go_forward(); return; }

        if (_find_focused) {
            if (ev.key == KeyCode::Escape) {
                close_find();
            } else if (ev.key == KeyCode::Return) {
                find_next(ev.shift);
            } else if (ev.key == KeyCode::Backspace && !_find_query.empty()) {
                std::string q = _find_query;
                q.resize(previous_grapheme(q, q.size()));
                set_find_query(q);
            } else if (ev.ctrl && ev.key == KeyCode::CharC) {
                PlatformWindow::set_clipboard_text(_find_query);
            } else if (ev.ctrl && ev.key == KeyCode::CharV) {
                set_find_query(_find_query + PlatformWindow::get_clipboard_text());
            } else if (ev.ctrl && ev.key == KeyCode::CharA) {
                set_find_query("");
            }
            return;
        }

        if (_url_focused) {
            if (_address.handle_key(ev)) {
                _autocomplete_idx = -1;
                update_autocomplete();
                _dirty_chrome = true;
            } else if (ev.key == KeyCode::Down && !_autocomplete_items.empty()) {
                _autocomplete_idx = (_autocomplete_idx + 1) % static_cast<int>(_autocomplete_items.size());
                _dirty_chrome = true;
            } else if (ev.key == KeyCode::Up && !_autocomplete_items.empty()) {
                _autocomplete_idx = (_autocomplete_idx <= 0)
                    ? static_cast<int>(_autocomplete_items.size()) - 1 : (_autocomplete_idx - 1);
                _dirty_chrome = true;
            } else if (ev.key == KeyCode::Return) {
                const bool chosen = _autocomplete_idx >= 0 && _autocomplete_idx < static_cast<int>(_autocomplete_items.size());
                const std::string target = chosen ? _autocomplete_items[static_cast<size_t>(_autocomplete_idx)].url : _address.text();
                _url_focused = false;
                _autocomplete_items.clear();
                _autocomplete_idx = -1;
                _dirty_chrome = true;
                chosen ? navigate(target) : open_typed(target);
            } else if (ev.key == KeyCode::Escape) {
                _url_focused = false;
                _autocomplete_items.clear();
                _autocomplete_idx = -1;
                _address.set(_current_url.for_display());
                _dirty_chrome = true;
            }
            return;
        }
        if (ev.key == KeyCode::Escape && _find_open) {
            close_find();
            return;
        }
    } else if (_url_focused || _find_focused) {
        return;
    }

    if (!_doc) return;
    NodeRef foc = _doc->focused_node;
    Node* target = foc ? foc.get() : _doc->body();
    if (!target) target = _doc->document_element();

    auto ke = make_keyboard_event(ev);
    if (is_down && ev.key != KeyCode::Escape && target && target->owner_doc) _js.note_user_activation(*target->owner_doc);
    bool allowed = _js.dispatch_keyboard_event(target, is_down ? "keydown" : "keyup", ke);
    if (!is_down || !allowed) return;
    foc = _doc->focused_node; // the handler may have moved focus

    // 1. Open <select> dropdown keyboard navigation
    if (_open_select) {
        const std::vector<Node*> opts = _open_select->select_options();
        if (ev.key == KeyCode::Escape) {
            _open_select = nullptr;
            _open_select_hover = -1;
            _dirty_chrome = true;
            return;
        }
        if (ev.key == KeyCode::Down && !opts.empty()) {
            _open_select_hover = std::min(static_cast<int>(opts.size()) - 1,
                                          (_open_select_hover < 0 ? _open_select->selected_option_index() : _open_select_hover) + 1);
            _dirty_chrome = true;
            return;
        }
        if (ev.key == KeyCode::Up && !opts.empty()) {
            _open_select_hover = std::max(0,
                                          (_open_select_hover < 0 ? _open_select->selected_option_index() : _open_select_hover) - 1);
            _dirty_chrome = true;
            return;
        }
        if ((ev.key == KeyCode::Return || ev.key == KeyCode::Space) && !opts.empty()) {
            const NodeRef sel = _open_select;
            int idx = (_open_select_hover >= 0) ? _open_select_hover : sel->selected_option_index();
            int prev_idx = sel->selected_option_index();
            _open_select = nullptr;
            _open_select_hover = -1;
            _dirty_chrome = true;
            if (idx != prev_idx) {
                choose_option(sel, idx);
            }
            return;
        }
    }

    // 1b. Open <datalist> dropdown keyboard navigation
    if (_open_datalist && _open_datalist == foc.get()) {
        Rect pr;
        std::vector<DatalistOption> opts;
        if (datalist_popup_rect(pr, opts) && !opts.empty()) {
            if (ev.key == KeyCode::Escape) {
                _open_datalist = nullptr;
                _open_datalist_hover = -1;
                _dirty_chrome = true;
                return;
            }
            if (ev.key == KeyCode::Down) {
                _open_datalist_hover = (_open_datalist_hover + 1) % static_cast<int>(opts.size());
                _dirty_chrome = true;
                return;
            }
            if (ev.key == KeyCode::Up) {
                _open_datalist_hover = (_open_datalist_hover <= 0)
                                           ? static_cast<int>(opts.size()) - 1
                                           : (_open_datalist_hover - 1);
                _dirty_chrome = true;
                return;
            }
            if (ev.key == KeyCode::Return && _open_datalist_hover >= 0 &&
                _open_datalist_hover < static_cast<int>(opts.size())) {
                const NodeRef inp = _open_datalist;
                std::string chosen = opts[static_cast<size_t>(_open_datalist_hover)].value;
                _open_datalist = nullptr;
                _open_datalist_hover = -1;
                _dirty_chrome = true;
                bool changed = (inp->get_control_value() != chosen);
                inp->set_user_value(chosen);
                inp->select_text(chosen.size(), chosen.size());
                if (inp->owner_doc) inp->owner_doc->mark_dirty();
                if (changed) {
                    _focus_initial_value = chosen;
                    _js.dispatch_input_event(inp, "input", DomInputEvent{chosen, "insertReplacementText"});
                    if (inp) commit_change(inp);
                }
                return;
            }
        }
    }

    // 2. Tab / Shift+Tab focus cycling
    if (ev.key == KeyCode::Tab) {
        cycle_focus(ev.shift);
        return;
    }

    // 3. Focused form control & contenteditable keyboard handling
    if (foc) {
        if (is_modern_picker_input(foc)) {
            if (handle_modern_input_key(foc, ev)) return;
        }
        if (Node* ce_host = editable_host(foc)) {
            if (handle_contenteditable_key(ce_host, ev)) return;
        }
        if (is_text_editable_input(foc)) return handle_field_key(foc, ev);

        if (foc->tag == "select") {
            const std::vector<Node*> opts = foc->select_options();
            if ((ev.key == KeyCode::Down || ev.key == KeyCode::Up) && !opts.empty()) {
                int cur = foc->selected_option_index();
                int next = std::clamp(cur + (ev.key == KeyCode::Down ? 1 : -1), 0, static_cast<int>(opts.size()) - 1);
                if (next != cur) {
                    choose_option(foc, next);
                }
                return;
            }
            if (ev.key == KeyCode::Space || ev.key == KeyCode::Return) {
                _open_select = foc;
                _open_select_hover = foc->selected_option_index();
                _dirty_chrome = true;
                return;
            }
        }

        if (foc->tag == "input" && (ascii_ieq(foc->attr("type"), "checkbox") || ascii_ieq(foc->attr("type"), "radio"))) {
            if (ev.key == KeyCode::Space) {
                activate_element(foc, ev, 0.0f, 0.0f);
                return;
            }
        }

        if (foc->tag == "button" || (foc->tag == "input" && (ascii_ieq(foc->attr("type"), "submit") || ascii_ieq(foc->attr("type"), "button") || ascii_ieq(foc->attr("type"), "reset")))) {
            if (ev.key == KeyCode::Return || ev.key == KeyCode::Space) {
                activate_element(foc, ev, 0.0f, 0.0f);
                return;
            }
        }

        if (foc->summarized_details() && (ev.key == KeyCode::Return || ev.key == KeyCode::Space)) {
            activate_element(foc, ev, 0.0f, 0.0f);
            return;
        }

        if (foc->tag == "a" && foc->has_attr("href") && ev.key == KeyCode::Return) {
            activate_element(foc, ev, 0.0f, 0.0f);
            return;
        }

        if ((foc->tag == "video" || foc->tag == "audio") && foc->has_attr("controls")) {
            if (MediaElementPlayer* mp = ensure_media_player(foc)) {
                if (ev.key == KeyCode::Space || ev.key == KeyCode::Return) {
                    return toggle_playback(foc);
                }
                if ((ev.key == KeyCode::Left || ev.key == KeyCode::Right) && mp->duration > 0.0) {
                    double delta = (ev.key == KeyCode::Right) ? 5.0 : -5.0;
                    double target_t = std::clamp(mp->current_time + delta, 0.0, mp->duration);
                    _js.dispatch_event(foc, "seeking");
                    if (!foc) return;
                    mp->seek(target_t, foc);
                    _doc->dirty_paint = true;
                    _js.dispatch_event(foc, "seeked");
                    _js.dispatch_event(foc, "timeupdate");
                    return;
                }
                if (ev.key_name == "m" || ev.key_name == "M") {
                    mp->muted = !mp->muted;
                    mp->sync_node_ui(foc);
                    _doc->dirty_paint = true;
                    _js.dispatch_event(foc, "volumechange");
                    return;
                }
            }
        }
    }

    // 4. Page-level Ctrl+C (copies active selection, focused/hovered text, or current URL) & default page scrolling
    if (ev.ctrl && ev.key == KeyCode::CharC) {
        std::string txt = selected_text();
        if (txt.empty() && foc) txt = trim(foc->text_content());
        if (txt.empty() && _hovered_node) txt = trim(_hovered_node->text_content());
        if (txt.empty() && _current_url.valid) txt = _current_url.str();
        if (!txt.empty()) PlatformWindow::set_clipboard_text(txt);
        return;
    }
    const float step = 72.0f / std::max(0.25f, _zoom);
    if (ev.key == KeyCode::Down) scroll_by(step, true);
    else if (ev.key == KeyCode::Up) scroll_by(-step, true);
    else if (ev.key == KeyCode::Left) scroll_by_2d(-step, 0.0f, true);
    else if (ev.key == KeyCode::Right) scroll_by_2d(step, 0.0f, true);
    else if (ev.key == KeyCode::PageDown) scroll_by(static_cast<float>(_h) * 0.85f / std::max(0.25f, _zoom), true);
    else if (ev.key == KeyCode::PageUp) scroll_by(-static_cast<float>(_h) * 0.85f / std::max(0.25f, _zoom), true);
    else if (ev.key == KeyCode::Space) scroll_by((ev.shift ? -1.0f : 1.0f) * static_cast<float>(_h) * 0.85f / std::max(0.25f, _zoom), true);
    else if (ev.key == KeyCode::Home) { _scroll_dir = -1; _target_scroll_y = 0.0f; _dirty_present = true; }
    else if (ev.key == KeyCode::End) { _scroll_dir = 1; _target_scroll_y = _content_h; clamp_scroll(); _dirty_present = true; }
}

Page::ActiveTouch* Page::find_touch(int64_t id) {
    auto it = std::find_if(_touches.begin(), _touches.end(), [&](const ActiveTouch& t) { return t.id == id; });
    return it == _touches.end() ? nullptr : &*it;
}

// The pointer and the touch event of a finger, to where it came down. Handlers may change _touches.
bool Page::send_touch(int64_t id, std::string_view type, std::string_view pointer_type, const InputEvent& ev, bool cancelable) {
    const ActiveTouch* touch = find_touch(id);
    if (!touch) return true;
    const NodeRef target = touch->target;
    if (!target || !_doc) return !touch->stopped;
    const bool ends = type == "touchend" || type == "touchcancel";
    const auto pointer = [&](const ActiveTouch& t) {
        float x = 0.0f, y = 0.0f;
        screen_to_doc(t.cur_x, t.cur_y, x, y);
        return make_pointer_event(target, t.cur_x, t.cur_y, x, y, 0, ends ? 0 : 1, t.id, "touch", ev.ctrl, ev.shift, ev.alt, ev.meta, 0, nullptr);
    };
    DomTouchEvent te;
    for (const ActiveTouch& t : _touches) {
        if (!t.target || t.target->owner_doc != target->owner_doc) continue;
        const DomPointerEvent pe = pointer(t);
        const DomTouch point{t.id, pe.client_x, pe.client_y, pe.page_x, pe.page_y, t.target};
        if (t.id == id) te.changed = point;
        if (t.id != id || !ends) te.touches.push_back(point);
    }
    te.cancelable = cancelable;
    te.ctrl = ev.ctrl;
    te.shift = ev.shift;
    te.alt = ev.alt;
    te.meta = ev.meta;
    if (type == "touchend" && target->owner_doc) _js.note_user_activation(*target->owner_doc);
    if (!touch->panning) {
        DomPointerEvent pe = pointer(*touch);
        NodeRef to = target;
        if (type == "touchstart") _js.pointer_down(target, pe);
        else if (to = _js.pointer_target({}, pe); !to) to = hit_test_page(pe.page_x, pe.page_y); // a script released it
        _js.dispatch_pointer_event(to, pointer_type, pe);
        if (ends) _js.pointer_up(pe);
    }
    const bool allowed = !target || _js.dispatch_touch_event(type, te);
    ActiveTouch* now = find_touch(id);
    if (now && !allowed) now->stopped = true;
    return allowed && (!now || !now->stopped);
}

void Page::start_panning(int64_t id, const InputEvent& ev) {
    ActiveTouch* t = find_touch(id);
    if (!t || t->panning) return;
    t->panning = true;
    const NodeRef target = t->target;
    if (!target) return;
    float x = 0.0f, y = 0.0f;
    screen_to_doc(t->cur_x, t->cur_y, x, y);
    const DomPointerEvent pe = make_pointer_event(target, t->cur_x, t->cur_y, x, y, 0, 0, id, "touch", ev.ctrl, ev.shift, ev.alt, ev.meta, 0, nullptr);
    _js.dispatch_pointer_event(_js.pointer_target(target, pe), "pointercancel", pe);
    _js.pointer_up(pe);
}

bool Page::track_touch(const InputEvent& ev, bool cancelable, bool panning) {
    ActiveTouch* t = find_touch(ev.finger_id);
    if (ev.type == EventType::TouchDown) {
        if (!t) t = &_touches.emplace_back();
        *t = ActiveTouch{};
        t->id = ev.finger_id;
        t->start_x = t->cur_x = ev.fx;
        t->start_y = t->cur_y = ev.fy;
        float x = 0.0f, y = 0.0f;
        screen_to_doc(ev.fx, ev.fy, x, y);
        Node* hit = hit_test_page(x, y);
        t->target = hit ? hit : _doc ? _doc->document_element() : nullptr;
        if (_touches.size() == 1) _pan_target = t->target;
        return send_touch(ev.finger_id, "touchstart", "pointerdown", ev, cancelable);
    }
    if (!t) return true;
    t->cur_x = ev.fx;
    t->cur_y = ev.fy;
    if (panning) start_panning(ev.finger_id, ev);
    if (ev.type == EventType::TouchMove) return send_touch(ev.finger_id, "touchmove", "pointermove", ev, cancelable);
    const bool cancelled = ev.type == EventType::TouchCancel;
    const bool allowed = send_touch(ev.finger_id, cancelled ? "touchcancel" : "touchend", cancelled ? "pointercancel" : "pointerup", ev, cancelable);
    if (const ActiveTouch* done = find_touch(ev.finger_id)) _touches.erase(_touches.begin() + (done - _touches.data()));
    return allowed;
}

bool Page::pan_container(float dx, float dy) {
    if (!_pan_target || !_layout || !scroll_from(_pan_target, dx, dy, 0.0f)) return false;
    _dirty_present = true;
    return true;
}

void Page::tap(float x, float y) {
    handle_click(static_cast<int>(std::round(x)), static_cast<int>(std::round(y)), true);
}

void Page::handle_touch_down(const InputEvent& ev) {
    const uint64_t ts = ev.timestamp_ms ? ev.timestamp_ms : (_synthetic_ms += 16);
    const float sx = (ev.fx != 0.0f || ev.fy != 0.0f) ? ev.fx : static_cast<float>(ev.x);
    const float sy = (ev.fx != 0.0f || ev.fy != 0.0f) ? ev.fy : static_cast<float>(ev.y);

    // Instant touch catch: arrest any active inertial fling or zoom animation immediately
    _vel_x = _vel_y = 0.0f;
    _zoom_animating = false;

    auto it = std::find_if(_touches.begin(), _touches.end(), [&](const ActiveTouch& t) { return t.id == ev.finger_id; });
    if (it == _touches.end()) {
        _touches.push_back({ev.finger_id, sx, sy, sx, sy, sx, sy, ts, ts, {}, false, false});
    } else {
        it->start_x = it->cur_x = it->prev_x = sx;
        it->start_y = it->cur_y = it->prev_y = sy;
        it->start_ms = it->last_ms = ts;
    }

    if (_touches.size() == 1) {
        _touch_dragging = false;
        _pinch_active = false;
    } else if (_touches.size() >= 2) {
        _pinch_active = true;
        _touch_dragging = true;
        const auto& a = _touches[0];
        const auto& b = _touches[1];
        _pinch_prev_dist = std::max(8.0f, std::hypot(b.cur_x - a.cur_x, b.cur_y - a.cur_y));
        _pinch_prev_mid_x = (a.cur_x + b.cur_x) * 0.5f;
        _pinch_prev_mid_y = (a.cur_y + b.cur_y) * 0.5f;
    }

    ActiveTouch* t = find_touch(ev.finger_id);
    t->target = nullptr;
    t->stopped = t->panning = false;
    if (_layout && _doc && sy >= chrome_height()) {
        float dx = 0.0f, dy = 0.0f;
        screen_to_doc(sx, sy, dx, dy);
        t->target = hit_test_page(dx, dy);
    }
    if (_touches.size() == 1) {
        _pan_target = t->target;
        _pan_in_container = false;
    }
    send_touch(ev.finger_id, "touchstart", "pointerdown", ev, true);
}

void Page::handle_touch_move(const InputEvent& ev) {
    const uint64_t ts = ev.timestamp_ms ? ev.timestamp_ms : (_synthetic_ms += 16);
    const float sx = (ev.fx != 0.0f || ev.fy != 0.0f) ? ev.fx : static_cast<float>(ev.x);
    const float sy = (ev.fx != 0.0f || ev.fy != 0.0f) ? ev.fy : static_cast<float>(ev.y);

    auto it = std::find_if(_touches.begin(), _touches.end(), [&](const ActiveTouch& t) { return t.id == ev.finger_id; });
    if (it == _touches.end()) return;

    const float dt = std::clamp(static_cast<float>(ts > it->last_ms ? (ts - it->last_ms) : 16) * 0.001f, 0.004f, 0.1f);
    it->prev_x = it->cur_x;
    it->prev_y = it->cur_y;
    it->cur_x = sx;
    it->cur_y = sy;
    it->last_ms = ts;

    // The script first: it may stop what follows
    const bool goes_on = send_touch(ev.finger_id, "touchmove", "pointermove", ev, !it->panning);
    ActiveTouch* t = find_touch(ev.finger_id);
    if (!t || (!goes_on && !t->panning)) return;

    if (_touches.size() >= 2) {
        if (std::any_of(_touches.begin(), _touches.end(), [](const ActiveTouch& f) { return f.stopped && !f.panning; })) return;
        const int64_t first = _touches[0].id, second = _touches[1].id;
        start_panning(first, ev);
        start_panning(second, ev);
        if (_touches.size() < 2) return;

        // Two-finger focal-point pinch-to-zoom + simultaneous two-finger pan
        _pinch_active = true;
        _touch_dragging = true;
        const auto& a = _touches[0];
        const auto& b = _touches[1];
        const float dist = std::max(8.0f, std::hypot(b.cur_x - a.cur_x, b.cur_y - a.cur_y));
        const float mid_x = (a.cur_x + b.cur_x) * 0.5f;
        const float mid_y = (a.cur_y + b.cur_y) * 0.5f;
        if (_pinch_prev_dist > 1.0f && _user_scalable) {
            const float factor = dist / _pinch_prev_dist;
            float doc_x = 0.0f, doc_y = 0.0f;
            screen_to_doc(_pinch_prev_mid_x, _pinch_prev_mid_y, doc_x, doc_y);
            _zoom = std::clamp(_zoom * factor, _zoom_min, _zoom_max);
            _target_zoom = _zoom;
            _scroll_x = doc_x - (mid_x - _overscroll_x) / _zoom;
            _scroll_y = doc_y - (mid_y - chrome_height() - _overscroll_y) / _zoom;
            _target_scroll_x = _scroll_x;
            _target_scroll_y = _scroll_y;
            clamp_scroll();
            _dirty_chrome = true;
            _dirty_present = true;
            sync_js_visual_viewport();
        }
        _pinch_prev_dist = dist;
        _pinch_prev_mid_x = mid_x;
        _pinch_prev_mid_y = mid_y;
        return;
    }

    // Single-finger 1:1 pan + velocity tracking + rubber-band overscroll
    const float moved_dist = std::hypot(t->cur_x - t->start_x, t->cur_y - t->start_y);
    if (!_touch_dragging && moved_dist >= 6.0f) {
        _touch_dragging = true;
    }
    if (_touch_dragging) {
        const float z = std::max(0.1f, _zoom);
        const float d_css_x = (t->prev_x - t->cur_x) / z;
        const float d_css_y = (t->prev_y - t->cur_y) / z;
        if (d_css_y > 0.0f) _scroll_dir = 1;
        else if (d_css_y < 0.0f) _scroll_dir = -1;
        start_panning(ev.finger_id, ev);

        _pan_in_container = pan_container(d_css_x, d_css_y);
        if (!_pan_in_container) {
            _scroll_x += d_css_x;
            _scroll_y += d_css_y;
            clamp_scroll(true);
            _target_scroll_x = _scroll_x;
            _target_scroll_y = _scroll_y;
        }

        // Exponentially smoothed velocity sample for crisp inertial fling on release
        const float inst_vx = std::clamp(d_css_x / dt, -3500.0f, 3500.0f);
        const float inst_vy = std::clamp(d_css_y / dt, -3500.0f, 3500.0f);
        _vel_x = _vel_x * 0.45f + inst_vx * 0.55f;
        _vel_y = _vel_y * 0.45f + inst_vy * 0.55f;
        _dirty_present = true;
        sync_js_visual_viewport();
    }
}

void Page::handle_touch_up(const InputEvent& ev, bool cancelled) {
    const uint64_t ts = ev.timestamp_ms ? ev.timestamp_ms : (_synthetic_ms += 16);
    const float sx = (ev.fx != 0.0f || ev.fy != 0.0f) ? ev.fx : static_cast<float>(ev.x);
    const float sy = (ev.fx != 0.0f || ev.fy != 0.0f) ? ev.fy : static_cast<float>(ev.y);

    ActiveTouch* t = find_touch(ev.finger_id);
    if (!t) return;
    const bool was_single_tap = (!cancelled && !_touch_dragging && !_pinch_active && _touches.size() == 1);
    t->cur_x = sx;
    t->cur_y = sy;
    const bool goes_on = send_touch(ev.finger_id, cancelled ? "touchcancel" : "touchend", cancelled ? "pointercancel" : "pointerup", ev, !cancelled && !t->panning);
    t = find_touch(ev.finger_id);
    const bool stopped = !goes_on && !(t && t->panning);
    if (const ActiveTouch* done = find_touch(ev.finger_id)) _touches.erase(_touches.begin() + (done - _touches.data()));

    if (_touches.size() < 2 && _pinch_active) {
        _pinch_active = false;
        _vel_x = _vel_y = 0.0f;
        // Re-rasterize tiles crisply at settled zoom level once pinch finishes
        float settled = std::clamp(_zoom, 0.25f, 3.0f);
        if (std::fabs(settled - _tile_scale) > 0.06f) {
            _tile_scale = settled;
            _dirty_present = true;
        }
    }

    if (_touches.empty()) {
        if (stopped) {
            _vel_x = _vel_y = 0.0f;
        } else if (was_single_tap) {
            _vel_x = _vel_y = 0.0f;
            const bool is_double_tap = (_last_tap_ms > 0 && ts >= _last_tap_ms &&
                                        (ts - _last_tap_ms) <= 320 &&
                                        std::hypot(sx - _last_tap_x, sy - _last_tap_y) <= 28.0f &&
                                        sy >= chrome_height());
            if (is_double_tap && _user_scalable) {
                _last_tap_ms = 0;
                float target = (std::fabs(_zoom - _base_zoom) < 0.15f)
                    ? std::min(_zoom_max, _base_zoom * 2.0f)
                    : _base_zoom;
                zoom_at(target, sx, sy, true);
            } else {
                _last_tap_ms = ts;
                _last_tap_x = sx;
                _last_tap_y = sy;
                tap(sx, sy);
            }
        } else if (cancelled) {
            _vel_x = _vel_y = 0.0f;
        }
        _touch_dragging = false;
    }
}

bool Page::handle_event(const InputEvent& ev) {
    catch_up_timeline();
    if (_doc && _doc->focused_node && !in_page(*_doc->focused_node)) _doc->focused_node = nullptr; // its frame is gone
    if (_address.handle_drag(_fonts, ev)) {
        _dirty_chrome = _dirty_present = true;
        return true;
    }
    const auto result = _address.handle_menu(ev, _url_focused, _w, _h);
    if (result == AddressBar::MenuResult::Dismissed) {
        _dirty_chrome = _dirty_present = true;
    } else if (result != AddressBar::MenuResult::Pass) {
        if (result == AddressBar::MenuResult::Consumed) return true;
        if (result == AddressBar::MenuResult::Opened) {
            _ctx_open = false;
            _url_focused = true;
            _find_focused = false;
            _autocomplete_idx = -1;
            _autocomplete_items.clear();
        } else if (result == AddressBar::MenuResult::Edited) {
            _autocomplete_idx = -1;
            update_autocomplete();
        }
        _dirty_chrome = _dirty_present = true;
        return true;
    }
    if (_invalid_control && (ev.type == EventType::MouseDown || ev.type == EventType::TouchDown || ev.type == EventType::KeyDown || ev.type == EventType::MouseWheel))
        show_validation_message(nullptr, {});
    switch (ev.type) {
    case EventType::Quit:
        return false;
    case EventType::Resize:
        _browser.resize(ev.x, ev.y);
        break;
    case EventType::MouseMove:
        update_hover(ev.x, ev.y, &ev);
        break;
    case EventType::MouseDown:
        handle_mouse_down(ev);
        break;
    case EventType::MouseUp:
        handle_mouse_up(ev);
        break;
    case EventType::MouseWheel:
        if (!send_wheel(ev, true)) break;
        if (ev.ctrl) {
            float factor = (ev.wheel_y > 0) ? 1.15f : (1.0f / 1.15f);
            float fx = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fx : static_cast<float>(_w) * 0.5f;
            float fy = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fy : static_cast<float>(_h) * 0.5f;
            zoom_at(_zoom * factor, fx, fy, false);
        } else if (!scroll_wheel_container(ev)) {
            // Smooth scrolling: never rebuilds DisplayList, just eases scroll_x/y over pre-rendered tiles!
            const float scale = 96.0f / std::max(0.25f, _zoom);
            scroll_by_2d(static_cast<float>(ev.wheel_x) * scale, -static_cast<float>(ev.wheel_y) * scale, true);
        }
        break;
    case EventType::TouchDown:
        handle_touch_down(ev);
        break;
    case EventType::TouchMove:
        handle_touch_move(ev);
        break;
    case EventType::TouchUp:
        handle_touch_up(ev, false);
        break;
    case EventType::TouchCancel:
        handle_touch_up(ev, true);
        break;
    case EventType::PinchZoom:
        if (_touches.size() < 2 && _user_scalable && ev.pinch_scale > 0.05f) { // tracked fingers zoom by themselves
            float fx = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fx : static_cast<float>(_w) * 0.5f;
            float fy = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fy : static_cast<float>(_h) * 0.5f;
            zoom_at(_zoom * ev.pinch_scale, fx, fy, false);
        }
        break;
    case EventType::TextInput:
        handle_text_input(ev);
        break;
    case EventType::KeyDown:
        handle_key_event(ev, true);
        break;
    case EventType::KeyUp:
        handle_key_event(ev, false);
        break;
    default:
        break;
    }
    flush_pending_navigation();
    return true;
}

void Page::render_software() {
    update();
    _sw.render_tiled(_tiles, *_page_dl, _fonts, view_transform(), &_chrome_cmds);
    _dirty_present = false;
}

void Page::render_gl(GlRenderer& gl) {
    _on_gpu = true;
    update();
    gl.render_tiled(_tiles, *_page_dl, _fonts, view_transform(), _w, _h, &_chrome_cmds);
    _dirty_present = false;
}

void Page::sync_scroll_from_compositor(float sx, float sy, float zoom) {
    _scroll_x = _target_scroll_x = sx;
    _scroll_y = _target_scroll_y = sy;
    if (zoom > 0.0f) {
        _zoom = _target_zoom = std::clamp(zoom, _zoom_min, _zoom_max);
    }
    clamp_scroll();
    sync_js_visual_viewport();
    view_moved();
}

void Page::copy_page_display_list(DisplayList& out) const {
    if (_page_dl) {
        out = *_page_dl;
        out.chrome_cmds.clear();
    } else {
        out.clear();
    }
}

// ---------------------------------------------------------------------------
// Multi-Tab UI
// ---------------------------------------------------------------------------

std::string Browser::tab_label(size_t index) const {
    const TabState& t = _shared._tabs[index];
    const std::string title = !t.page ? t.kept->title : t.page->_doc ? t.page->_doc->title() : std::string();
    if (!title.empty()) return title;
    const Url u = t.page ? t.page->shown_url() : t.kept->url;
    return !u.valid ? kNewTabTitle : u.host.empty() ? u.str() : u.host;
}

Page& Browser::add_page(TabState& tab) {
    tab.page = std::make_unique<Page>(*this, _shared, tab.session);
    tab.page->set_wakeup(_shared._wakeup);
    tab.page->update_viewport_metrics();
    tab.page->go_behind();
    return *tab.page;
}

void Browser::show(const Page& page) {
    const auto& tabs = _shared._tabs;
    const auto it = std::find_if(tabs.begin(), tabs.end(), [&](const TabState& t) { return t.page.get() == &page; });
    if (it != tabs.end() && &page != _page) show(static_cast<int>(it - tabs.begin()));
}

// Brings the page of a tab to the front; one that was given up is loaded again
void Browser::show(int index) {
    TabState& tab = _shared._tabs[static_cast<size_t>(index)];
    const std::unique_ptr<KeptPage> kept = std::move(tab.kept);
    if (!tab.page) add_page(tab);
    Page* const before = std::exchange(_page, tab.page.get());
    Page* const now = _page;
    _shared._active_tab = index;
    _shared._url_focused = false;
    _shared._autocomplete_items.clear();
    _shared._tiles.clear();
    _shared._dirty_chrome = _shared._dirty_present = true;
    if (before && before != now) before->go_behind();
    if (_page != now) return; // a handler has opened or closed a tab
    now->come_to_front();
    if (!kept || _page != now) return;
    now->_history = std::move(kept->history);
    now->_last_document = kept->last_document;
    Page::Navigation nav;
    nav.request.url = kept->url;
    nav.request.policy = now->history_policy(kept->history_idx);
    nav.push = false;
    nav.kind = "back_forward";
    nav.zoom = kept->zoom;
    nav.discarded = true;
    if (now->in_history(kept->history_idx)) {
        SessionEntry& entry = now->_history[static_cast<size_t>(kept->history_idx)];
        now->name_entry(entry);
        nav.entry = entry.id;
    }
    now->request_document(std::move(nav));
}

int Browser::new_tab(std::string_view url, bool switch_to, const RequestPolicy& policy) {
    Url u = Url::parse(trim(url));
    if (!u.valid) u = Url::parse(kHomePage);
    _shared._tabs.emplace_back();
    const int index = static_cast<int>(_shared._tabs.size()) - 1;
    Page& page = add_page(_shared._tabs.back());
    if (switch_to) show(index);
    else _page->fit_if_changed(); // the bar of the tabs
    page.navigate(u.str(), true, policy, false);
    if (!switch_to) show_banner("Opened in new tab: " + u.str(), 2.5f);
    _shared._dirty_chrome = true;
    _shared._dirty_present = true;
    return index;
}

void Browser::close_tab(int index) {
    if (index < 0) index = _shared._active_tab;
    if (index >= static_cast<int>(_shared._tabs.size())) return;
    Page* const page = _shared._tabs[static_cast<size_t>(index)].page.get();
    if (page && !page->may_leave()) return;
    if (page) page->leave_document(nullptr);
    // Its handlers may have opened or closed others
    const auto at = [&] {
        const auto& tabs = _shared._tabs;
        return page ? static_cast<int>(std::find_if(tabs.begin(), tabs.end(), [&](const TabState& t) { return t.page.get() == page; }) - tabs.begin()) : index;
    };
    if ((index = at()) >= static_cast<int>(_shared._tabs.size())) return;
    if (_shared._tabs.size() == 1) new_tab(kHomePage, true); // the last one leaves a new one
    else if (index == _shared._active_tab) show(index + 1 < static_cast<int>(_shared._tabs.size()) ? index + 1 : index - 1);
    if ((index = at()) >= static_cast<int>(_shared._tabs.size()) || index == _shared._active_tab) return;
    if (page) {
        page->_closed = true;
        _closed_pages.push_back(std::move(_shared._tabs[static_cast<size_t>(index)].page));
    }
    _shared._tabs.erase(_shared._tabs.begin() + index);
    if (index < _shared._active_tab) --_shared._active_tab;
    _page->fit_if_changed();
    _shared._dirty_chrome = true;
    _shared._dirty_present = true;
}

void Browser::switch_tab(int index) {
    if (index < 0 || index >= static_cast<int>(_shared._tabs.size()) || index == _shared._active_tab) return;
    show(index);
}

void Browser::cycle_tab(bool backwards) {
    if (_shared._tabs.size() <= 1) return;
    const int n = static_cast<int>(_shared._tabs.size());
    const int next = (_shared._active_tab + (backwards ? (n - 1) : 1)) % n;
    switch_tab(next);
}

bool Page::may_be_given_up() {
    return _doc && !_document_request && !_load_event_pending && !_typed && !is_audible() && !_unloading && !has_any_pending_navigation() && may_leave(nullptr, false);
}

// What is needed to load it again
std::unique_ptr<KeptPage> Page::give_up() {
    auto kept = std::make_unique<KeptPage>();
    kept->url = _current_url;
    kept->title = _doc->title();
    leave_document(nullptr);
    if (in_history(_history_idx)) _history[static_cast<size_t>(_history_idx)].scroll_y = _scroll_y;
    kept->history = std::move(_history);
    kept->history_idx = _history_idx;
    kept->last_document = _last_document;
    if (std::fabs(_zoom - _base_zoom) > 0.04f) kept->zoom = _zoom;
    return kept;
}

// When memory runs short the page that was seen longest ago goes, one at a time
void Browser::save_memory(float dt_sec) {
    if (_shared._tabs.size() < 2 || (_memory_sec += dt_sec) < 1.0f) return;
    _memory_sec = 0.0f;
    const MemoryState now = _memory_check();
    if (now.available >= now.total / 10) return;
    std::vector<Page*> pages;
    for (const TabState& t : _shared._tabs) if (t.page && t.page.get() != _page) pages.push_back(t.page.get());
    std::sort(pages.begin(), pages.end(), [](const Page* a, const Page* b) { return a->_seen < b->_seen; });
    for (Page* p : pages) {
        if (!p->may_be_given_up()) continue;
        const auto tab = std::find_if(_shared._tabs.begin(), _shared._tabs.end(), [&](const TabState& t) { return t.page.get() == p; });
        if (tab == _shared._tabs.end() || p == _page) return; // by a handler
        tab->kept = p->give_up();
        p->_closed = true;
        _closed_pages.push_back(std::move(tab->page));
        return;
    }
}

bool Browser::tick_frame(bool allow_idle_prerender, float dt_sec) {
    if (!_closed_pages.empty()) {
        _closed_pages.clear();
        return_free_memory();
    }
    save_memory(dt_sec);
    Page* const front = _page;
    bool changed = front->tick_frame(allow_idle_prerender, dt_sec);
    std::vector<Page*> behind;
    for (const TabState& t : _shared._tabs) if (t.page && t.page.get() != front) behind.push_back(t.page.get());
    for (Page* p : behind) if (!p->_closed && p != _page) p->tick_behind(dt_sec);
    return changed || _page != front;
}

bool Browser::has_active_work() const {
    return std::any_of(_shared._tabs.begin(), _shared._tabs.end(), [](const TabState& t) { return t.page && t.page->has_active_work(); });
}

double Browser::next_js_wakeup_ms() const {
    double next = -1.0;
    for (const TabState& t : _shared._tabs)
        if (const double ms = t.page ? t.page->next_js_wakeup_ms() : -1.0; ms >= 0.0) next = next < 0.0 ? ms : std::min(next, ms);
    return next;
}

// The window closes: each page may ask, and nothing is left before all have agreed
bool Browser::close_page() {
    std::vector<Page*> pages;
    for (const TabState& t : _shared._tabs) if (t.page) pages.push_back(t.page.get());
    for (Page* p : pages) {
        if (!p->_closed && !p->may_leave()) return false;
    }
    for (Page* p : pages) if (!p->_closed) p->leave_document(nullptr);
    return true;
}

// ---------------------------------------------------------------------------
// Find-in-Page (Ctrl+F)
// ---------------------------------------------------------------------------

void Page::open_find() {
    if (_fills_window) leave_fullscreen();
    const bool was_open = _find_open;
    _find_open = true;
    _find_focused = true;
    _url_focused = false;
    _autocomplete_items.clear();
    _autocomplete_idx = -1;
    if (!was_open && !_headless) {
        update_viewport_metrics();
    }
    if (!_find_query.empty()) update_find_matches(true);
    _dirty_chrome = true;
    _dirty_present = true;
}

void Page::close_find() {
    if (!_find_open && !_find_focused) return;
    _find_open = false;
    _find_focused = false;
    _find_matches.clear();
    _find_active = -1;
    if (!_headless) update_viewport_metrics();
    if (_doc) _doc->dirty_paint = true;
    _dirty_chrome = true;
    _dirty_present = true;
}

void Page::set_find_query(std::string_view query) {
    _find_query.assign(query.data(), query.size());
    update_find_matches(true);
    _dirty_chrome = true;
    _dirty_present = true;
}

void Page::update_find_matches(bool scroll_to_first) {
    _find_matches.clear();
    if (_find_query.empty() || !_layout) {
        _find_active = -1;
        if (_doc) _doc->dirty_paint = true;
        return;
    }

    const std::string needle = utf8::folded(_find_query);
    std::vector<size_t> places;
    if (needle.empty()) {
        _find_active = -1;
        if (_doc) _doc->dirty_paint = true;
        return;
    }

    std::function<void(const LayoutBox*)> walk = [&](const LayoutBox* box) {
        if (!box) return;
        if (box->style->display == Display::None || !box->style->visible) return;
        for (const auto& run : box->inline_runs) {
            if (!run.visible || run.text.empty()) continue;
            const std::string hay = utf8::folded(run.text, places);
            size_t pos = 0;
            while ((pos = hay.find(needle, pos)) != std::string::npos) {
                const size_t from = places[pos], last = places[pos + needle.size() - 1];
                pos += needle.size(); // to the end of the last character, of which a part may have matched
                while (places[pos] == last) ++pos;
                const size_t to = places[pos];
                const auto parts = _fonts.text_parts(run.text, from, to, text_font(run));
                const float x0 = parts.empty() ? 0.0f : std::clamp(run.pad_x + parts.front().first, 0.0f, std::max(0.0f, run.rect.w));
                const float mw = std::clamp(parts.empty() ? 0.0f : parts.back().second - parts.front().first, 4.0f, std::max(4.0f, run.rect.w - x0));
                FindMatch fm;
                fm.rect = {run.rect.x + x0, run.rect.y, mw, std::max(10.0f, run.rect.h)};
                fm.node = run.node;
                _find_matches.push_back(fm);
            }
        }
        for (const auto& ch : box->children) walk(ch.get());
    };
    walk(_layout.get());

    if (_find_matches.empty()) {
        _find_active = -1;
    } else {
        if (scroll_to_first || _find_active < 0 || _find_active >= static_cast<int>(_find_matches.size())) {
            _find_active = 0;
        }
        if (scroll_to_first) {
            const float vis_h = std::max(1.0f, (static_cast<float>(_h) - chrome_height()) / std::max(0.1f, _zoom));
            scroll_view_to(_find_matches[static_cast<size_t>(_find_active)].rect.y - vis_h * 0.35f);
        }
    }
    if (_doc) _doc->dirty_paint = true;
}

void Page::find_next(bool backwards) {
    if (_find_matches.empty()) {
        _find_active = -1;
        return;
    }
    const int n = static_cast<int>(_find_matches.size());
    if (_find_active < 0 || _find_active >= n) {
        _find_active = backwards ? (n - 1) : 0;
    } else {
        _find_active = (_find_active + (backwards ? (n - 1) : 1)) % n;
    }
    const float vis_h = std::max(1.0f, (static_cast<float>(_h) - chrome_height()) / std::max(0.1f, _zoom));
    scroll_view_to(_find_matches[static_cast<size_t>(_find_active)].rect.y - vis_h * 0.35f);
    if (_doc) _doc->dirty_paint = true;
    _dirty_chrome = true;
    _dirty_present = true;
}

// ---------------------------------------------------------------------------
// Bookmarks, Persistent History & URL Autocomplete
// ---------------------------------------------------------------------------

void Browser::set_config_dir(std::string_view dir) {
    _shared._config_dir.assign(dir.data(), dir.size());
    _shared._config_dir_explicit = !_shared._config_dir.empty();
    load_persistent_data();
}

void Browser::load_persistent_data() {
#ifndef BRWSR_KRNL
    if (_shared._config_dir.empty()) return;
    _shared._bookmarks.clear();
    _shared._browsing_history.clear();

    // Load bookmarks.tsv (url \t title)
    {
        std::string path = _shared._config_dir + "/bookmarks.tsv";
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            char buf[2048];
            while (std::fgets(buf, sizeof(buf), f)) {
                std::string_view line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
                if (line.empty()) continue;
                size_t tab = line.find('\t');
                BookmarkEntry bm;
                if (tab == std::string_view::npos) {
                    bm.url = std::string(line);
                } else {
                    bm.url = std::string(line.substr(0, tab));
                    bm.title = std::string(line.substr(tab + 1));
                }
                if (!bm.url.empty() && !is_bookmarked(bm.url)) {
                    _shared._bookmarks.push_back(std::move(bm));
                }
            }
            std::fclose(f);
        }
    }

    // Load history.tsv (timestamp \t url \t title)
    {
        std::string path = _shared._config_dir + "/history.tsv";
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            char buf[2048];
            while (std::fgets(buf, sizeof(buf), f)) {
                std::string_view line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
                if (line.empty()) continue;
                size_t t1 = line.find('\t');
                if (t1 == std::string_view::npos) continue;
                size_t t2 = line.find('\t', t1 + 1);
                HistoryEntry he;
                int ts_i = 0;
                if (parse_int(line.substr(0, t1), ts_i)) he.timestamp = ts_i;
                if (t2 == std::string_view::npos) {
                    he.url = std::string(line.substr(t1 + 1));
                } else {
                    he.url = std::string(line.substr(t1 + 1, t2 - t1 - 1));
                    he.title = std::string(line.substr(t2 + 1));
                }
                if (!he.url.empty()) _shared._browsing_history.push_back(std::move(he));
            }
            std::fclose(f);
        }
    }
    _shared._http.load_cookies(_shared._config_dir + "/cookies.tsv");
    _shared._handlers.load(_shared._config_dir + "/handlers.tsv");
#endif
}

void Browser::save_handlers() const {
#ifndef BRWSR_KRNL
    if (_shared._config_dir.empty() || (_shared._headless && !_shared._config_dir_explicit) || !ensure_dir_recursive(_shared._config_dir)) return;
    _shared._handlers.save(_shared._config_dir + "/handlers.tsv");
#endif
}

void Browser::save_bookmarks() const {
#ifndef BRWSR_KRNL
    if (_shared._config_dir.empty() || (_shared._headless && !_shared._config_dir_explicit)) return;
    if (!ensure_dir_recursive(_shared._config_dir)) return;
    std::string path = _shared._config_dir + "/bookmarks.tsv";
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        for (const auto& bm : _shared._bookmarks) {
            std::string u = sanitize_tsv_field(bm.url);
            std::string t = sanitize_tsv_field(bm.title);
            std::fprintf(f, "%s\t%s\n", u.c_str(), t.c_str());
        }
        std::fclose(f);
    }
#endif
}

void Browser::save_history() const {
#ifndef BRWSR_KRNL
    if (_shared._config_dir.empty() || (_shared._headless && !_shared._config_dir_explicit)) return;
    std::string dir = _shared._config_dir;
    std::string payload;
    payload.reserve(_shared._browsing_history.size() * 64u);
    for (const auto& he : _shared._browsing_history) {
        std::string u = sanitize_tsv_field(he.url);
        std::string t = sanitize_tsv_field(he.title);
        payload += std::to_string(static_cast<long long>(he.timestamp));
        payload.push_back('\t');
        payload += u;
        payload.push_back('\t');
        payload += t;
        payload.push_back('\n');
    }
    auto writer = _shared._bg_history;
    if (!writer) return;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(writer->mu);
        gen = ++writer->latest_gen;
        ++writer->inflight;
    }
    global_io_pool().submit([writer, gen, dir = std::move(dir), payload = std::move(payload)]() {
        {
            std::lock_guard<std::mutex> lk(writer->mu);
            if (gen == writer->latest_gen && ensure_dir_recursive(dir)) {
                std::string tmp_path = dir + "/history.tsv.tmp";
                std::string final_path = dir + "/history.tsv";
                if (FILE* f = std::fopen(tmp_path.c_str(), "wb")) {
                    bool ok = payload.empty() ||
                              (std::fwrite(payload.data(), 1, payload.size(), f) == payload.size());
                    if (std::fclose(f) != 0) ok = false;
#ifdef _WIN32
                    // CRT rename fails when the previous history file exists.
                    std::error_code ec;
                    if (ok) std::filesystem::rename(tmp_path, final_path, ec);
                    if (ec) ok = false;
#else
                    if (ok) ok = std::rename(tmp_path.c_str(), final_path.c_str()) == 0;
#endif
                    if (!ok) std::remove(tmp_path.c_str());
                }
            }
            --writer->inflight;
        }
        writer->cv.notify_all();
    });
#endif
}

void Browser::record_history(const Url& url, std::string_view title) {
    if (!url.valid) return;
    if (url.scheme == "about" && url.path == "error") return;
    const std::string ustr = url.str();
    if (ustr.empty()) return;
    for (auto it = _shared._browsing_history.begin(); it != _shared._browsing_history.end(); ++it) {
        if (it->url == ustr) {
            _shared._browsing_history.erase(it);
            break;
        }
    }
    HistoryEntry he;
    he.url = ustr;
    he.title = std::string(title);
    he.timestamp = static_cast<int64_t>(std::time(nullptr));
    _shared._browsing_history.insert(_shared._browsing_history.begin(), std::move(he));
    if (_shared._browsing_history.size() > 2000u) _shared._browsing_history.resize(2000u);
    save_history();
}

bool Browser::is_bookmarked(std::string_view url) const {
    for (const auto& bm : _shared._bookmarks) {
        if (bm.url == url) return true;
    }
    return false;
}

bool Browser::is_current_bookmarked() const {
    return _page->_current_url.valid && is_bookmarked(_page->_current_url.str());
}

bool Browser::toggle_bookmark() {
    if (!_page->_current_url.valid) return false;
    const std::string ustr = _page->_current_url.str();
    for (auto it = _shared._bookmarks.begin(); it != _shared._bookmarks.end(); ++it) {
        if (it->url == ustr) {
            _shared._bookmarks.erase(it);
            save_bookmarks();
            show_banner("Bookmark removed", 2.5f);
            _shared._dirty_chrome = true;
            _shared._dirty_present = true;
            return false;
        }
    }
    BookmarkEntry bm;
    bm.url = ustr;
    bm.title = _page->_doc ? _page->_doc->title() : std::string();
    if (bm.title.empty()) bm.title = ustr;
    _shared._bookmarks.insert(_shared._bookmarks.begin(), std::move(bm));
    save_bookmarks();
    show_banner("Bookmarked: " + _shared._bookmarks.front().title, 2.5f);
    _shared._dirty_chrome = true;
    _shared._dirty_present = true;
    return true;
}

std::vector<AutocompleteItem> Browser::autocomplete_suggestions(std::string_view query, size_t limit) const {
    std::vector<AutocompleteItem> out;
    std::string q = utf8::folded(trim_view(query));
    if (q.empty() || limit == 0) return out;

    struct Scored {
        AutocompleteItem item;
        int score = 0;
    };
    std::vector<Scored> scored;
    std::unordered_set<std::string> seen;

    auto score_match = [&](const std::string& url, const std::string& title, bool is_bm) {
        if (!seen.insert(url).second) return;
        std::string lu = utf8::folded(shown_address(url));
        std::string lt = utf8::folded(title);
        size_t upos = lu.find(q);
        size_t tpos = lt.find(q);
        if (upos == std::string::npos && tpos == std::string::npos) return;
        int sc = is_bm ? 200 : 100;
        if (upos == 0) sc += 80;
        else if (lu.find("://" + q) != std::string::npos || lu.find("://www." + q) != std::string::npos) sc += 60;
        else if (upos != std::string::npos) sc += 30;
        if (tpos == 0) sc += 40;
        else if (tpos != std::string::npos) sc += 15;
        scored.push_back({AutocompleteItem{url, title, is_bm}, sc});
    };

    for (const auto& bm : _shared._bookmarks) score_match(bm.url, bm.title, true);
    for (const auto& he : _shared._browsing_history) score_match(he.url, he.title, false);

    std::stable_sort(scored.begin(), scored.end(),
                     [](const Scored& a, const Scored& b) { return a.score > b.score; });
    out.reserve(std::min(limit, scored.size()));
    for (size_t i = 0; i < scored.size() && i < limit; ++i) {
        out.push_back(std::move(scored[i].item));
    }
    return out;
}

void Page::update_autocomplete() {
    if (!_url_focused) {
        _autocomplete_items.clear();
        _autocomplete_idx = -1;
        return;
    }
    _autocomplete_items = _browser.autocomplete_suggestions(_address.text(), 6);
    if (_autocomplete_idx >= static_cast<int>(_autocomplete_items.size())) {
        _autocomplete_idx = -1;
    }
}

// ---------------------------------------------------------------------------
// Floating Right-Click Context Menu
// ---------------------------------------------------------------------------

void Page::open_context_menu(int mx, int my, Node* hit) {
    _ctx_items.clear();
    _ctx_link_url.clear();
    _ctx_image_url.clear();
    _ctx_copy_text.clear();

    for (Node* cur = hit; cur; cur = cur->parent) {
        if (!cur->is_element()) continue;
        if (_ctx_link_url.empty() && cur->tag == "a" && cur->has_attr("href")) {
            Url u = openable(Url::resolve(document_base(*cur), cur->attr("href")), cur->attr("href"));
            if (u.valid && !is_javascript_url(cur->attr("href")) && is_url_allowed_from(_current_url, u)) _ctx_link_url = u.str();
        }
        if (_ctx_image_url.empty() && cur->tag == "img") {
            std::string_view src = cur->has_attr("data-resolved-src") ? cur->attr("data-resolved-src") : cur->attr("src");
            if (!src.empty()) {
                Url u = Url::resolve(document_base(*cur), src);
                if (u.valid && is_url_allowed_from(_current_url, u)) _ctx_image_url = u.str();
            }
        }
    }

    std::string sel_txt = selected_text();
    if (!sel_txt.empty()) {
        _ctx_copy_text = std::move(sel_txt);
    } else if (_doc && _doc->focused_node && is_text_editable_input(_doc->focused_node)) {
        _ctx_copy_text = selected_field_text();
    } else if (!_ctx_link_url.empty()) {
        _ctx_copy_text = _ctx_link_url;
    } else if (hit) {
        _ctx_copy_text = trim(hit->text_content());
    }
    if (_ctx_copy_text.empty() && _current_url.valid) _ctx_copy_text = _current_url.str();

    if (!_ctx_link_url.empty()) {
        _ctx_items.push_back({"Open Link in New Tab", ContextAction::OpenLinkInNewTab, true});
    }
    _ctx_items.push_back({"Back", ContextAction::Back, can_go_back()});
    _ctx_items.push_back({"Forward", ContextAction::Forward, can_go_forward()});
    _ctx_items.push_back({"Reload", ContextAction::Reload, _current_url.valid});
    _ctx_items.push_back({"Copy", ContextAction::Copy, !_ctx_copy_text.empty()});
    const bool can_paste = !PlatformWindow::get_clipboard_text().empty() &&
                           (_url_focused || (_doc && _doc->focused_node &&
                            (is_text_editable_input(_doc->focused_node) || editable_host(_doc->focused_node) != nullptr)));
    _ctx_items.push_back({"Paste", ContextAction::Paste, can_paste});
    if (!_ctx_image_url.empty()) {
        _ctx_items.push_back({"Save Image...", ContextAction::SaveImage, true});
    }
    _ctx_items.push_back({"Save Page...", ContextAction::SavePage, _current_url.valid});
    _ctx_items.push_back({_devtools_open ? "Close DevTools" : "Inspect / DevTools", ContextAction::ToggleDevTools, true});

    _ctx_x = static_cast<float>(mx);
    _ctx_y = static_cast<float>(my);
    _ctx_hover = -1;
    _ctx_open = true;
    _dirty_chrome = true;
    _dirty_present = true;
}

void Page::close_context_menu() {
    if (!_ctx_open) return;
    _ctx_open = false;
    _ctx_hover = -1;
    _dirty_chrome = true;
    _dirty_present = true;
}

bool Page::execute_context_action(ContextAction action) {
    switch (action) {
    case ContextAction::Back:
        go_back();
        return true;
    case ContextAction::Forward:
        go_forward();
        return true;
    case ContextAction::Reload:
        reload();
        return true;
    case ContextAction::Copy:
        if (!_ctx_copy_text.empty()) {
            PlatformWindow::set_clipboard_text(_ctx_copy_text);
            _browser.show_banner("Copied to clipboard", 2.0f);
            return true;
        }
        return false;
    case ContextAction::Paste: {
        std::string clip = PlatformWindow::get_clipboard_text();
        if (clip.empty()) return false;
        InputEvent ti{};
        ti.type = EventType::TextInput;
        ti.text = std::move(clip);
        handle_text_input(ti);
        return true;
    }
    case ContextAction::OpenLinkInNewTab:
        if (!_ctx_link_url.empty()) {
            _browser.new_tab(_ctx_link_url, false, navigation_policy(_current_url, _referrer_policy));
            return true;
        }
        return false;
    case ContextAction::SaveImage:
        if (!_ctx_image_url.empty()) {
            Url u = Url::parse(_ctx_image_url);
            if (u.valid) return start_download(u, path_file_name(u.path), navigation_policy(_current_url, _referrer_policy));
        }
        return false;
    case ContextAction::SavePage: {
        std::string fname = _current_url.valid ? path_file_name(_current_url.path) : "page.html";
        if (fname == "download.bin" || fname.find('.') == std::string::npos) fname = "page.html";
        std::vector<uint8_t> bytes(_active_html_source.begin(), _active_html_source.end());
        if (_doc && _doc->encoding != Encoding::Utf8) bytes.insert(bytes.begin(), {0xEF, 0xBB, 0xBF}); // wins over its <meta>
        return save_downloaded_bytes(_current_url.str(), fname, bytes);
    }
    case ContextAction::ToggleDevTools:
        toggle_devtools();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Minimal DevTools / Console Drawer
// ---------------------------------------------------------------------------

void Page::toggle_devtools() {
    set_devtools_open(!_devtools_open);
}

void Page::set_devtools_open(bool open) {
    if (_devtools_open == open) return;
    _devtools_open = open;
    if (_devtools_open) sync_js_console();
    _dirty_chrome = true;
    _dirty_present = true;
}

size_t Page::dom_node_count() const {
    if (!_doc || !_doc->root) return 0;
    size_t count = 0;
    walk_nodes(_doc->root.get(), true, [&](const Node*) {
        ++count;
        return true;
    }, false);
    return count;
}

size_t Page::layout_box_count() const {
    if (!_layout) return 0;
    size_t count = 0;
    std::function<void(const LayoutBox*)> walk = [&](const LayoutBox* b) {
        if (!b) return;
        ++count;
        for (const auto& ch : b->children) walk(ch.get());
    };
    walk(_layout.get());
    return count;
}

void Page::log_console(std::string msg) {
    if (msg.empty()) return;
    if (std::getenv("BRWSR_TRACE") && ascii_istarts_with(msg, "[security]")) {
        std::fprintf(stderr, "%s\n", msg.c_str());
    }
    _console_logs.push_back(std::move(msg));
    if (_console_logs.size() > 200u) {
        _console_logs.erase(_console_logs.begin(),
                            _console_logs.begin() + static_cast<ptrdiff_t>(_console_logs.size() - 200u));
    }
    if (_devtools_open) {
        _dirty_chrome = true;
        _dirty_present = true;
    }
}

void Page::sync_js_console() {
    if (!_js.available()) return;
    std::vector<std::string> lines;
    _js.drain_console_logs(lines);
    for (auto& line : lines) {
        if (!line.empty()) log_console(std::move(line));
    }
}

std::string Page::inspector_summary() const {
    const Node* target = _hovered_node ? _hovered_node : (_doc ? _doc->focused_node : nullptr);
    if (!target) return "(hover or focus an element to inspect)";
    std::string s;
    if (target->is_element()) {
        s = "<" + target->tag;
        if (target->has_attr("id")) s += "#" + std::string(target->id_attr());
        if (target->has_attr("class")) {
            s += "." + std::string(cut_text(target->attr("class"), 28));
        }
        s += ">";
    } else {
        s = "#text";
    }
    if (_layout) {
        if (const LayoutBox* box = _layout->find_box(target)) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), " %.0fx%.0f @(%.0f,%.0f) fs=%.0fpx op=%.2f",
                          box->border_box.w, box->border_box.h,
                          box->border_box.x, box->border_box.y,
                          box->style->font_size, box->style->opacity);
            s += buf;
        }
    }
    return s;
}

// ---------------------------------------------------------------------------
// Download Manager & Status Banner
// ---------------------------------------------------------------------------

void Browser::set_download_dir(std::string_view dir) {
    _shared._download_dir.assign(dir.data(), dir.size());
}

void Browser::show_banner(std::string msg, float seconds) {
    _shared._banner_text = std::move(msg);
    _shared._banner_timer_sec = std::max(0.5f, seconds);
    _shared._dirty_chrome = true;
    _shared._dirty_present = true;
}

bool Page::save_downloaded_bytes(std::string_view url_str, std::string_view suggested_name,
                                    const std::vector<uint8_t>& data) {
    std::string fname = safe_file_name(suggested_name);
    DownloadRecord rec;
    rec.url = std::string(url_str);
    rec.filename = fname;
    rec.bytes = data.size();

#ifndef BRWSR_KRNL
    std::string dir = _download_dir.empty() ? default_download_dir() : _download_dir;
    if (!ensure_dir_recursive(dir)) {
        rec.failed = true;
        _downloads.push_back(rec);
        _browser.show_banner("Download failed (cannot create dir): " + fname, 4.0f);
        log_console("[download] Failed to create dir: " + dir);
        return false;
    }
    std::string full_path = dir + "/" + fname;
    FILE* f = std::fopen(full_path.c_str(), "wb");
    if (!f) {
        rec.failed = true;
        _downloads.push_back(rec);
        _browser.show_banner("Download failed: " + fname, 4.0f);
        log_console("[download] Failed to write: " + full_path);
        return false;
    }
    bool write_ok = true;
    if (!data.empty()) {
        write_ok = (std::fwrite(data.data(), 1, data.size(), f) == data.size());
    }
    std::fclose(f);
    if (!write_ok) {
        rec.failed = true;
        _downloads.push_back(rec);
        _browser.show_banner("Download write error: " + fname, 4.0f);
        return false;
    }
    rec.saved_path = std::move(full_path);
#else
    rec.saved_path = fname;
#endif
    rec.completed = true;
    _downloads.push_back(rec);

    char size_buf[48];
    if (data.size() >= 1024u * 1024u) {
        std::snprintf(size_buf, sizeof(size_buf), "%.1f MB", static_cast<double>(data.size()) / (1024.0 * 1024.0));
    } else if (data.size() >= 1024u) {
        std::snprintf(size_buf, sizeof(size_buf), "%.1f KB", static_cast<double>(data.size()) / 1024.0);
    } else {
        std::snprintf(size_buf, sizeof(size_buf), "%zu B", data.size());
    }
    _browser.show_banner("Downloaded " + fname + " (" + size_buf + ")", 4.0f);
    log_console("[download] Saved " + fname + " (" + size_buf + ") -> " + rec.saved_path);
    return true;
}

bool Page::has_active_work() const {
    if (_hidden) { // nothing of it is drawn
        return has_any_pending_navigation() || !_script_links.empty() || _pending_interactive_iframes || _frames_left || (_load_event_pending && !load_event_delayed()) ||
               _http.has_completed() || _js.has_pending_work() || _js_fetches.has_ready() || !_fullscreen_asks.empty() ||
               std::any_of(_media_players.begin(), _media_players.end(), [](const auto& kv) { return kv.second && !kv.second->paused; });
    }
    if (_effect_watch.waits() || std::any_of(_iframes.begin(), _iframes.end(), [](const auto& f) { return f.second.watch.waits(); }) || needs_redraw() || has_any_pending_navigation() || !_script_links.empty() || _pending_interactive_iframes || _frames_left || (_load_event_pending && !load_event_delayed())) return true;
    if (_doc && (!_doc->image_changes.empty() || std::any_of(_iframes.begin(), _iframes.end(), [](const auto& kv) { return kv.second.doc_keepalive && !kv.second.doc_keepalive->image_changes.empty(); }))) return true;
    if ((_fonts.wants_fonts(_id) || !_requested_fonts.empty()) && !_font_watch.empty()) return true;
    if (_has_active_animations || !_transitions.empty() || _has_animated_images) return true;
    if (_http.has_completed()) return true; // what is on its way wakes the thread when it comes
    if (_bg_downloads && _bg_downloads->active_count.load(std::memory_order_relaxed) > 0) return true;
    if (_banner_timer_sec > 0.0f || _zoom_animating) return true;
    if (std::hypot(_vel_x, _vel_y) >= 12.0f) return true;
    for (const auto& kv : _media_players) {
        if (kv.second && (!kv.second->paused || (kv.second->is_live_stream() && kv.second->network_state == 2))) return true;
    }
    if (_js.has_pending_work() || _js_fetches.has_ready() || !_fullscreen_asks.empty()) return true;
    return false;
}

bool Page::start_download(const Url& url, std::string_view suggested_name, const RequestPolicy& policy) {
    if (!url.valid) return false;
    HttpRequest req;
    req.url = url;
    req.policy = policy;
    std::string fname = trim_view(suggested_name).empty()
                            ? path_file_name(url.path) : safe_file_name(suggested_name);
#ifndef BRWSR_KRNL
    if (url.scheme == "http" || url.scheme == "https") {
        std::string dir = _download_dir.empty() ? default_download_dir() : _download_dir;
        if (!dir.empty() && ensure_dir_recursive(dir)) {
            if (!_headless && _bg_downloads) {
                // Non-blocking background streaming download on I/O Pool (never starves CPU tile
                // rasterization and uses an independent CancelToken so navigation never aborts it!)
                auto state = _bg_downloads;
                const uint64_t expected_gen = state->cancel_gen.load(std::memory_order_acquire);
                std::string url_str = url.str();
                std::string init_fname = fname;
                std::string dl_dir = dir;
                state->active_count.fetch_add(1, std::memory_order_relaxed);
                _browser.show_banner("Downloading " + fname + "...", 4.0f);
                log_console("[download] Streaming in background: " + url_str);
                global_io_pool().submit([state, expected_gen, &http = _shared._http, req = std::move(req), url_str = std::move(url_str),
                                         init_fname = std::move(init_fname), dl_dir = std::move(dl_dir)]() mutable {
                    CancelToken ctok{&state->cancel_gen, expected_gen};
                    std::string full_path = dl_dir + "/" + init_fname;
                    FILE* fp = std::fopen(full_path.c_str(), "wb");
                    DownloadRecord rec;
                    rec.url = url_str;
                    rec.filename = init_fname;
                    if (fp) {
                        size_t total_written = 0;
                        bool write_err = false;
                        std::string final_name = init_fname;
                        auto res = http.fetch_stream(
                            req,
                            [&](const HttpStreamHead& head) -> bool {
                                for (const auto& h : head.headers) {
                                    if (ascii_ieq(h.first, "content-disposition")) {
                                        std::string dn = disposition_file_name(h.second);
                                        if (!dn.empty()) final_name = std::move(dn);
                                    }
                                }
                                return true;
                            },
                            [&](const uint8_t* data, size_t len) -> bool {
                                if (len == 0) return true;
                                if (std::fwrite(data, 1, len, fp) != len) {
                                    write_err = true;
                                    return false;
                                }
                                total_written += len;
                                return true;
                            },
                            8, ctok, 15000);
                        std::fclose(fp);
                        if (res.ok() && !write_err) {
                            if (final_name != init_fname) {
                                std::string new_path = dl_dir + "/" + final_name;
                                if (std::rename(full_path.c_str(), new_path.c_str()) == 0) {
                                    full_path = std::move(new_path);
                                    rec.filename = std::move(final_name);
                                }
                            }
                            rec.saved_path = std::move(full_path);
                            rec.bytes = total_written;
                            rec.completed = true;
                        } else {
                            std::remove(full_path.c_str());
                            rec.failed = true;
                        }
                    } else {
                        rec.failed = true;
                    }
                    {
                        std::lock_guard<std::mutex> lk(state->mu);
                        state->completed.push_back(std::move(rec));
                        state->active_count.fetch_sub(1, std::memory_order_release);
                        state->cv.notify_all();
                        if (state->wakeup_cb) state->wakeup_cb();
                    }
                });
                return true;
            }
            // Headless synchronous streaming fallback (e.g. unit tests / CLI)
            std::string full_path = dir + "/" + fname;
            FILE* fp = std::fopen(full_path.c_str(), "wb");
            if (fp) {
                size_t total_written = 0;
                bool write_err = false;
                std::string final_name = fname;
                auto res = _http.fetch_stream(
                    req,
                    [&](const HttpStreamHead& head) -> bool {
                        for (const auto& h : head.headers) {
                            if (ascii_ieq(h.first, "content-disposition")) {
                                std::string dn = disposition_file_name(h.second);
                                if (!dn.empty()) final_name = std::move(dn);
                            }
                        }
                        return true;
                    },
                    [&](const uint8_t* data, size_t len) -> bool {
                        if (len == 0) return true;
                        if (std::fwrite(data, 1, len, fp) != len) {
                            write_err = true;
                            return false;
                        }
                        total_written += len;
                        return true;
                    });
                std::fclose(fp);
                if (res.ok() && !write_err) {
                    if (final_name != fname) {
                        std::string new_path = dir + "/" + final_name;
                        if (std::rename(full_path.c_str(), new_path.c_str()) == 0) {
                            full_path = std::move(new_path);
                            fname = std::move(final_name);
                        }
                    }
                    DownloadRecord rec;
                    rec.url = url.str();
                    rec.filename = fname;
                    rec.saved_path = full_path;
                    rec.bytes = total_written;
                    rec.completed = true;
                    _downloads.push_back(std::move(rec));
                    return true;
                }
                std::remove(full_path.c_str());
                DownloadRecord rec;
                rec.url = url.str();
                rec.filename = fname;
                rec.failed = true;
                _downloads.push_back(std::move(rec));
                return false;
            }
        }
    }
#endif
    if (!_headless && (url.scheme == "http" || url.scheme == "https")) {
        uint64_t fid = _http.fetch_async_shared(req, 8, AsyncCancelGroup::Download);
        _pending_async_downloads[fid] = {url.str(), fname};
        _browser.show_banner("Downloading " + fname + "...", 4.0f);
        log_console("[download] Started: " + url.str());
        return true;
    }
    HttpResponse res = _http.send(req, 8);
    if (!res.ok()) {
        DownloadRecord rec;
        rec.url = url.str();
        rec.filename = fname;
        rec.failed = true;
        _downloads.push_back(std::move(rec));
        _browser.show_banner("Download failed: " + fname, 4.0f);
        log_console("[download] Failed: " + url.str());
        return false;
    }
    for (const auto& h : res.headers) {
        if (ascii_ieq(h.first, "content-disposition")) {
            std::string dn = disposition_file_name(h.second);
            if (!dn.empty()) fname = std::move(dn);
        }
    }
    return save_downloaded_bytes(url.str(), fname, res.body);
}

} // namespace brwsr
