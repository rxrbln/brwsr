// Browser engine shell implementation with parallel subresource batching & media filtering
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/str.h"
#include "gfx/paint.h"
#include "html/parser.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_set>

namespace brwsr {

namespace {

// Skip known third-party ad/analytics scripts that stall page loads without contributing UI
bool is_tracker_host(std::string_view host) {
    static constexpr std::string_view kSkip[] = {
        "googletagmanager.com", "google-analytics.com", "doubleclick.net",
        "googlesyndication.com", "adservice.google", "scorecardresearch.com",
        "quantserve.com", "facebook.net", "connect.facebook.net", "chartbeat.com",
        "ioam.de", "ivwbox.de", "wt-eu02.net", "consentmanager.net", "sourcepoint",
        "criteo.", "outbrain.", "taboola.", "amazon-adsystem.", "adsafeprotected.",
    };
    for (auto s : kSkip)
        if (host.find(s) != std::string_view::npos) return true;
    return false;
}

} // namespace

Browser::Browser(int width, int height, bool headless)
    : _w(width), _h(height), _headless(headless) {
    _sw.resize(width, height);
}

std::string Browser::window_title() const {
    if (_doc && !_doc->title.empty()) return _doc->title + " — brwsr";
    return "brwsr";
}

bool Browser::navigate(std::string_view url_str, bool push_history) {
    std::string trimmed = trim(url_str);
    if (trimmed.empty()) return false;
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

    HttpResponse res = _http.fetch(u);
    if (!res.error.empty() && res.body.empty()) {
        std::string err_html =
            "<!doctype html><html><head><title>Load Error</title><style>"
            "body{font-family:sans-serif;padding:40px;background:#0f172a;color:#f8fafc;}"
            ".err{max-width:600px;margin:0 auto;padding:24px;background:#1e293b;border:1px solid #ef4444;border-radius:10px;}"
            "h1{color:#f87171;margin-top:0;}"
            "</style></head><body><div class=\"err\"><h1>Unable to load page</h1><p>" +
            res.error + "</p><p>URL: " + u.str() + "</p></div></body></html>";
        load_html(err_html, u);
        return false;
    }

    Url final_u = res.final_url.valid ? res.final_url : u;
    if (push_history) {
        if (_history_idx + 1 < static_cast<int>(_history.size()))
            _history.resize(static_cast<size_t>(_history_idx + 1));
        _history.push_back(final_u);
        _history_idx = static_cast<int>(_history.size()) - 1;
    }

    std::string html;
    if (ascii_lower(res.content_type).find("text/html") == std::string::npos &&
        ascii_lower(res.content_type).find("xhtml") == std::string::npos &&
        !res.content_type.empty() && final_u.scheme != "about") {
        html = "<!doctype html><html><head><title>" + final_u.str() + "</title></head><body><pre>";
        for (uint8_t b : res.body) {
            if (b == '<') html += "&lt;";
            else if (b == '>') html += "&gt;";
            else if (b == '&') html += "&amp;";
            else html.push_back(static_cast<char>(b));
        }
        html += "</pre></body></html>";
    } else {
        html = res.body_text();
    }

    return load_html(html, final_u);
}

bool Browser::load_html(std::string_view html, const Url& base_url) {
    _current_url = base_url;
    _url_input = base_url.str();
    _scroll_y = 0.0f;
    _target_scroll_y = 0.0f;
    _scroll_dir = 1;
    _hovered_node = nullptr;
    _author_sheets.clear();
    _images.clear();
    _tiles.clear();
    _dirty_chrome = true;
    _dirty_present = true;

    _doc = parse_html(html);
    if (!_doc) return false;

    // Respect <base href="..."> if present
    auto bases = _doc->get_elements_by_tag("base");
    if (!bases.empty() && bases[0]->has_attr("href")) {
        Url bu = Url::resolve(_current_url, bases[0]->attr("href"));
        if (bu.valid) _current_url = bu;
    }

    const float page_h = _headless ? static_cast<float>(_h) : std::max(1.0f, static_cast<float>(_h) - kChromeHeight);
    collect_resources(_doc->root.get());

    _js.attach(_doc.get(), _current_url.str(), _w, static_cast<int>(page_h));
    run_scripts(_doc->root.get());
    _js.dispatch_event(_doc->root.get(), "DOMContentLoaded");

    _doc->mark_dirty();
    update();
    return true;
}

void Browser::collect_resources(Node* root) {
    if (!root) return;
    const float vw = static_cast<float>(_w);
    const float page_h = _headless ? static_cast<float>(_h) : std::max(1.0f, static_cast<float>(_h) - kChromeHeight);

    // 1. Walk DOM in source order to preserve stylesheet cascade order and collect image URLs
    struct SheetSlot { bool is_inline = false; std::string text_or_url; };
    std::vector<SheetSlot> sheet_slots;
    std::vector<Url> css_urls;
    std::vector<std::pair<std::string, Url>> img_reqs;
    std::vector<std::pair<Node*, Url>> fragment_reqs;
    std::unordered_set<std::string> seen_img_keys;

    std::function<void(Node*)> walk = [&](Node* node) {
        if (!node) return;
        if (node->is_element()) {
            if (node->tag == "include-fragment" && node->has_attr("src") && fragment_reqs.size() < 4) {
                Url fu = Url::resolve(_current_url, node->attr("src"));
                if (fu.valid && fu.host == _current_url.host && !is_tracker_host(fu.host))
                    fragment_reqs.emplace_back(node, fu);
            } else if (node->tag == "style") {
                if (!node->has_attr("media") || eval_media_query(node->attr("media"), vw, page_h))
                    sheet_slots.push_back({true, node->text_content()});
            } else if (node->tag == "link" && node->has_attr("href") && !node->has_attr("disabled")) {
                std::string rel = ascii_lower(node->attr("rel"));
                bool is_css = false;
                for (auto tok : split_ws(rel)) if (tok == "stylesheet") is_css = true;
                if (is_css && (!node->has_attr("media") || eval_media_query(node->attr("media"), vw, page_h))) {
                    Url cu = Url::resolve(_current_url, node->attr("href"));
                    if (cu.valid && !is_tracker_host(cu.host)) {
                        sheet_slots.push_back({false, cu.str()});
                        css_urls.push_back(cu);
                    }
                }
            } else if (node->tag == "img" || node->tag == "a-img") {
                std::string raw_src(node->attr("src"));
                if (raw_src.empty()) raw_src = std::string(node->attr("data-src"));
                // Skip gray SVG data-URI placeholder inside <a-img src="...">
                bool skip_placeholder = (node->tag == "img" && ascii_istarts_with(raw_src, "data:image/svg+xml") &&
                                         node->parent && node->parent->is_element() && node->parent->tag == "a-img" &&
                                         node->parent->has_attr("src"));
                if (!skip_placeholder && !raw_src.empty() && seen_img_keys.insert(raw_src).second) {
                    bool lazy = ascii_ieq(node->attr("loading"), "lazy");
                    // Always decode data: URLs; cap remote images to keep huge pages snappy
                    if (ascii_istarts_with(raw_src, "data:") || (!lazy && img_reqs.size() < 64) || img_reqs.size() < 40) {
                        Url iu = Url::resolve(_current_url, raw_src);
                        if (iu.valid && !is_tracker_host(iu.host))
                            img_reqs.emplace_back(raw_src, iu);
                    }
                }
            }
        }
        for (const auto& ch : node->children) walk(ch.get());
    };
    walk(root);

    // 2. Parallel-fetch stylesheets & parse in exact document order
    auto css_res = _http.fetch_batch(css_urls, 8);
    for (const auto& slot : sheet_slots) {
        if (slot.is_inline) {
            _author_sheets.push_back(parse_css(slot.text_or_url, vw, page_h));
        } else {
            auto it = css_res.find(slot.text_or_url);
            if (it != css_res.end() && it->second.ok())
                _author_sheets.push_back(parse_css(it->second.body_text(), vw, page_h));
        }
    }

    // 3. Parallel-fetch images & decode
    std::vector<Url> img_urls;
    img_urls.reserve(img_reqs.size());
    for (const auto& kv : img_reqs) img_urls.push_back(kv.second);
    auto img_res = _http.fetch_batch(img_urls, 8);
    for (const auto& kv : img_reqs) {
        auto it = img_res.find(kv.second.str());
        if (it != img_res.end() && it->second.ok() && !it->second.body.empty()) {
            auto img = std::make_shared<Image>();
            if (decode_image(it->second.body.data(), it->second.body.size(), *img))
                _images[kv.first] = std::move(img);
        }
    }

    // 4. Resolve same-origin <include-fragment src="..."> HTML fragments (e.g., GitHub contributions)
    if (!fragment_reqs.empty()) {
        std::vector<Url> furls;
        for (const auto& fr : fragment_reqs) furls.push_back(fr.second);
        auto fres = _http.fetch_batch(furls, 4, true);
        for (const auto& fr : fragment_reqs) {
            auto it = fres.find(fr.second.str());
            if (it == fres.end() || !it->second.ok() || it->second.body.empty()) continue;
            auto fdoc = parse_html(it->second.body_text());
            Node* fbody = fdoc ? fdoc->body() : nullptr;
            if (!fbody || fbody->children.empty()) continue;
            fr.first->children.clear();
            for (auto& ch : fbody->children) fr.first->append_child(std::move(ch));
        }
    }
}

void Browser::run_scripts(Node* root) {
    if (!root || !_js.available()) return;

    // Collect inline and same-origin non-tracker scripts (skip giant third-party bundles on headless fast path)
    struct ScriptSlot { bool is_inline = false; std::string code_or_url; };
    std::vector<ScriptSlot> slots;
    std::vector<Url> ext_urls;

    std::function<void(Node*)> walk = [&](Node* node) {
        if (!node) return;
        if (node->is_element() && node->tag == "script") {
            std::string_view type = node->attr("type");
            bool is_js = type.empty() || ascii_ieq(type, "text/javascript") ||
                         ascii_ieq(type, "application/javascript") || ascii_ieq(type, "module");
            if (is_js) {
                if (node->has_attr("src")) {
                    Url su = Url::resolve(_current_url, node->attr("src"));
                    if (su.valid && !is_tracker_host(su.host) && ext_urls.size() < 12) {
                        slots.push_back({false, su.str()});
                        ext_urls.push_back(su);
                    }
                } else {
                    std::string code = node->text_content();
                    if (!trim_view(code).empty()) slots.push_back({true, std::move(code)});
                }
            }
        }
        for (const auto& ch : node->children) walk(ch.get());
    };
    walk(root);

    auto fetched = _http.fetch_batch(ext_urls, 6);
    for (const auto& slot : slots) {
        std::string code;
        if (slot.is_inline) {
            code = slot.code_or_url;
        } else {
            auto it = fetched.find(slot.code_or_url);
            if (it != fetched.end() && it->second.ok() && it->second.body.size() < (512u << 10))
                code = it->second.body_text();
        }
        if (code.empty()) continue;
        std::string err;
        if (!_js.eval(code, nullptr, &err) && !err.empty()) {
            std::fprintf(stderr, "[js] %s\n", err.c_str());
        }
    }
}

void Browser::go_back() {
    if (_history_idx > 0) {
        --_history_idx;
        navigate(_history[static_cast<size_t>(_history_idx)].str(), false);
    }
}

void Browser::go_forward() {
    if (_history_idx + 1 < static_cast<int>(_history.size())) {
        ++_history_idx;
        navigate(_history[static_cast<size_t>(_history_idx)].str(), false);
    }
}

void Browser::reload() {
    if (_current_url.valid) {
        _http.clear_cache();
        navigate(_current_url.str(), false);
    }
}

void Browser::resize(int width, int height) {
    _w = std::max(1, width);
    _h = std::max(1, height);
    _sw.resize(_w, _h);
    _dirty_chrome = true;
    _dirty_present = true;
    if (_doc) _doc->mark_dirty();
}

void Browser::clamp_scroll() {
    float view_h = _headless ? static_cast<float>(_h) : std::max(1.0f, static_cast<float>(_h) - kChromeHeight);
    float max_scroll = std::max(0.0f, _content_h - view_h);
    _scroll_y = std::clamp(_scroll_y, 0.0f, max_scroll);
    _target_scroll_y = std::clamp(_target_scroll_y, 0.0f, max_scroll);
}

void Browser::set_scroll_y(float y) {
    float prev = _scroll_y;
    if (y > prev) _scroll_dir = 1;
    else if (y < prev) _scroll_dir = -1;
    _scroll_y = y;
    _target_scroll_y = y;
    clamp_scroll();
    if (_scroll_y != prev) _dirty_present = true;
}

void Browser::scroll_by(float dy, bool smooth) {
    if (dy > 0.0f) _scroll_dir = 1;
    else if (dy < 0.0f) _scroll_dir = -1;
    float prev_target = _target_scroll_y;
    _target_scroll_y += dy;
    if (!smooth) _scroll_y = _target_scroll_y;
    clamp_scroll();
    if (_target_scroll_y != prev_target || !smooth) _dirty_present = true;
}

bool Browser::needs_redraw() const {
    if (_dirty_present || _dirty_chrome) return true;
    if (_doc && (_doc->dirty_style || _doc->dirty_layout || _doc->dirty_paint)) return true;
    if (std::fabs(_target_scroll_y - _scroll_y) >= 0.25f) return true;
    return false;
}

bool Browser::tick_frame(bool allow_idle_prerender) {
    _js.tick_timers();
    float diff = _target_scroll_y - _scroll_y;
    if (std::fabs(diff) >= 0.25f) {
        // Exponential ease-out toward target scroll for crisp 60-120fps momentum scrolling
        float step = diff * 0.30f;
        if (std::fabs(step) < 0.5f) step = (diff > 0.0f) ? 0.5f : -0.5f;
        if (std::fabs(step) >= std::fabs(diff)) _scroll_y = _target_scroll_y;
        else _scroll_y += step;
        clamp_scroll();
        _dirty_present = true;
    } else if (_scroll_y != _target_scroll_y) {
        _scroll_y = _target_scroll_y;
        _dirty_present = true;
    }

    if (needs_redraw()) return true;

    // While idle, pre-render 1 off-screen overscan tile per frame so future scrolling is instant
    if (allow_idle_prerender && _doc && _dl.generation > 0) {
        const float chrome_y = _headless ? 0.0f : kChromeHeight;
        const float page_h = std::max(1.0f, static_cast<float>(_h) - chrome_y);
        _tiles.prerender_one_overscan(_dl, _fonts, _w, _scroll_y, page_h, _scroll_dir);
    }
    return false;
}

void Browser::update() {
    _js.tick_timers();
    if (!_doc) return;

    const float chrome_y = _headless ? 0.0f : kChromeHeight;
    const float page_h = std::max(1.0f, static_cast<float>(_h) - chrome_y);

    if (_doc->dirty_style) {
        _styles = compute_styles(*_doc, _author_sheets, static_cast<float>(_w), page_h);
        // Batch-load any CSS background-image URLs discovered during style resolution
        std::vector<std::pair<std::string, Url>> bg_reqs;
        std::unordered_set<std::string> seen;
        for (const auto& kv : _styles) {
            const std::string& raw = kv.second.background_image;
            if (!raw.empty() && _images.find(raw) == _images.end() && seen.insert(raw).second && bg_reqs.size() < 24) {
                Url u = Url::resolve(_current_url, raw);
                if (u.valid && !is_tracker_host(u.host)) bg_reqs.emplace_back(raw, u);
            }
        }
        if (!bg_reqs.empty()) {
            std::vector<Url> urls;
            for (const auto& r : bg_reqs) urls.push_back(r.second);
            auto res = _http.fetch_batch(urls, 6);
            for (const auto& r : bg_reqs) {
                auto it = res.find(r.second.str());
                if (it != res.end() && it->second.ok() && !it->second.body.empty()) {
                    auto img = std::make_shared<Image>();
                    if (decode_image(it->second.body.data(), it->second.body.size(), *img))
                        _images[r.first] = std::move(img);
                }
            }
        }
        _doc->dirty_style = false;
        _doc->dirty_layout = true;
    }
    if (_doc->dirty_layout) {
        _layout = compute_layout(*_doc, _styles, _fonts, _images, static_cast<float>(_w), page_h);
        _content_h = _layout ? _layout->border_box.h : page_h;
        clamp_scroll();
        _doc->dirty_layout = false;
        _doc->dirty_paint = true;
    }
    if (_doc->dirty_paint) {
        // Build viewport-independent DisplayList ONCE per layout/style change (never on scroll!)
        build_display_list(_layout.get(), _dl);
        _doc->dirty_paint = false;
        _dirty_present = true;
    }
    if (_dirty_chrome) {
        _dl.chrome_cmds.clear();
        if (!_headless) paint_chrome(_dl);
        _dirty_chrome = false;
        _dirty_present = true;
    }
}

void Browser::paint_chrome(DisplayList& dl) {
    auto& dst = dl.chrome_cmds;
    DisplayList::fill_rect_into(dst, {0, 0, static_cast<float>(_w), kChromeHeight}, Color::rgb(15, 23, 42));
    DisplayList::fill_rect_into(dst, {0, kChromeHeight - 1.0f, static_cast<float>(_w), 1.0f}, Color::rgb(51, 65, 85));

    auto draw_btn = [&](float x, const char* label, bool enabled) {
        DisplayList::fill_rect_into(dst, {x, 8, 28, 28}, Color::rgb(30, 41, 59), 6.0f);
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {x + 8, 8, 20, 28};
        t.text = label;
        t.color = enabled ? Color::rgb(226, 232, 240) : Color::rgb(100, 116, 139);
        t.font_size = 15.0f;
        t.font_weight = 700;
        dst.push_back(std::move(t));
    };

    draw_btn(8, "<", _history_idx > 0);
    draw_btn(42, ">", _history_idx + 1 < static_cast<int>(_history.size()));
    draw_btn(76, "R", _current_url.valid);

    float bar_x = 114.0f;
    float bar_w = std::max(80.0f, static_cast<float>(_w) - bar_x - 12.0f);
    DisplayList::fill_rect_into(dst, {bar_x, 8, bar_w, 28}, Color::rgb(30, 41, 59), 6.0f);
    if (_url_focused) {
        DrawCmd b;
        b.op = DrawOp::BorderRect;
        b.rect = {bar_x, 8, bar_w, 28};
        b.radius = 6.0f;
        b.bt = b.br = b.bb = b.bl = 1.5f;
        b.ct = b.cr = b.cb = b.cl = Color::rgb(56, 189, 248);
        dst.push_back(std::move(b));
    }

    DisplayList::push_clip_into(dst, {bar_x + 8, 8, bar_w - 16, 28});
    DrawCmd ut;
    ut.op = DrawOp::Text;
    ut.rect = {bar_x + 10, 8, bar_w - 20, 28};
    ut.text = _url_focused ? (_url_input + "|") : _url_input;
    ut.color = Color::rgb(241, 245, 249);
    ut.font_size = 13.0f;
    ut.font_family = FontFamily::Mono;
    dst.push_back(std::move(ut));
    DisplayList::pop_clip_into(dst);
}

void Browser::update_hover(int mx, int my) {
    if (!_layout || !_doc) return;
    float chrome_y = _headless ? 0.0f : kChromeHeight;
    Node* hit = nullptr;
    if (my >= chrome_y) {
        hit = const_cast<Node*>(_layout->hit_test(static_cast<float>(mx), static_cast<float>(my) - chrome_y + _scroll_y));
    }
    if (hit == _hovered_node) return;
    for (Node* p = _hovered_node; p; p = p->parent) p->hovered = false;
    _hovered_node = hit;
    for (Node* p = _hovered_node; p; p = p->parent) p->hovered = true;
    _doc->dirty_style = true;
}

void Browser::handle_click(int mx, int my) {
    if (!_headless && my < kChromeHeight) {
        if (mx >= 8 && mx < 36) { _url_focused = false; _dirty_chrome = true; go_back(); return; }
        if (mx >= 42 && mx < 70) { _url_focused = false; _dirty_chrome = true; go_forward(); return; }
        if (mx >= 76 && mx < 104) { _url_focused = false; _dirty_chrome = true; reload(); return; }
        if (mx >= 114) { _url_focused = true; _dirty_chrome = true; return; }
    }
    if (_url_focused) { _url_focused = false; _dirty_chrome = true; }
    if (!_layout || !_doc) return;
    float chrome_y = _headless ? 0.0f : kChromeHeight;
    Node* hit = const_cast<Node*>(_layout->hit_test(static_cast<float>(mx), static_cast<float>(my) - chrome_y + _scroll_y));
    if (!hit) return;

    _js.dispatch_event(hit, "click");

    for (Node* cur = hit; cur; cur = cur->parent) {
        if (cur->is_element() && cur->tag == "a" && cur->has_attr("href")) {
            Url next = Url::resolve(_current_url, cur->attr("href"));
            if (next.valid) navigate(next.str(), true);
            return;
        }
    }
}

bool Browser::handle_event(const InputEvent& ev) {
    switch (ev.type) {
    case EventType::Quit:
        return false;
    case EventType::Resize:
        resize(ev.x, ev.y);
        break;
    case EventType::MouseMove:
        update_hover(ev.x, ev.y);
        break;
    case EventType::MouseDown:
        if (ev.button == 0) handle_click(ev.x, ev.y);
        break;
    case EventType::MouseWheel:
        // Smooth scrolling: never rebuilds DisplayList, just eases scroll_y over pre-rendered tiles!
        scroll_by(-static_cast<float>(ev.wheel_y) * 96.0f, true);
        break;
    case EventType::TextInput:
        if (_url_focused) {
            _url_input += ev.text;
            _dirty_chrome = true;
        }
        break;
    case EventType::KeyDown:
        if (ev.ctrl && ev.key == KeyCode::CharL) {
            _url_focused = true;
            _dirty_chrome = true;
        } else if (ev.key == KeyCode::F5) {
            reload();
        } else if (ev.alt && ev.key == KeyCode::Left) {
            go_back();
        } else if (ev.alt && ev.key == KeyCode::Right) {
            go_forward();
        } else if (_url_focused) {
            if (ev.key == KeyCode::Backspace && !_url_input.empty()) {
                _url_input.pop_back();
                _dirty_chrome = true;
            } else if (ev.key == KeyCode::Return) {
                _url_focused = false;
                _dirty_chrome = true;
                navigate(_url_input, true);
            } else if (ev.key == KeyCode::Escape) {
                _url_focused = false;
                _url_input = _current_url.str();
                _dirty_chrome = true;
            }
        } else {
            if (ev.key == KeyCode::Down) scroll_by(72.0f, true);
            else if (ev.key == KeyCode::Up) scroll_by(-72.0f, true);
            else if (ev.key == KeyCode::PageDown) scroll_by(static_cast<float>(_h) * 0.85f, true);
            else if (ev.key == KeyCode::PageUp) scroll_by(-static_cast<float>(_h) * 0.85f, true);
            else if (ev.key == KeyCode::Home) { _scroll_dir = -1; _target_scroll_y = 0.0f; _dirty_present = true; }
            else if (ev.key == KeyCode::End) { _scroll_dir = 1; _target_scroll_y = _content_h; clamp_scroll(); _dirty_present = true; }
        }
        break;
    default:
        break;
    }
    return true;
}

void Browser::render_software() {
    update();
    const float chrome_y = _headless ? 0.0f : kChromeHeight;
    _sw.render_tiled(_tiles, _dl, _fonts, _scroll_y, chrome_y, _scroll_dir);
    _dirty_present = false;
}

void Browser::render_gl(GlRenderer& gl) {
    update();
    const float chrome_y = _headless ? 0.0f : kChromeHeight;
    gl.render_tiled(_tiles, _dl, _fonts, _scroll_y, chrome_y, _scroll_dir, _w, _h);
    _dirty_present = false;
}

} // namespace brwsr
