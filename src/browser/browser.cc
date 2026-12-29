// Browser engine shell implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/str.h"
#include "gfx/paint.h"
#include "html/parser.h"

#include <algorithm>
#include <cstdio>

namespace brwsr {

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
        // Render plain text cleanly in <pre>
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
    _hovered_node = nullptr;
    _author_sheets.clear();
    _images.clear();

    _doc = parse_html(html);
    if (!_doc) return false;

    const float page_h = _headless ? static_cast<float>(_h) : std::max(1.0f, static_cast<float>(_h) - kChromeHeight);
    collect_resources(_doc->root.get());

    _js.attach(_doc.get(), _current_url.str(), _w, static_cast<int>(page_h));
    run_scripts(_doc->root.get());

    _doc->mark_dirty();
    update();
    return true;
}

void Browser::collect_resources(Node* node) {
    if (!node) return;
    const float page_h = _headless ? static_cast<float>(_h) : std::max(1.0f, static_cast<float>(_h) - kChromeHeight);
    if (node->is_element()) {
        if (node->tag == "style") {
            _author_sheets.push_back(parse_css(node->text_content(), static_cast<float>(_w), page_h));
        } else if (node->tag == "link" && ascii_ieq(node->attr("rel"), "stylesheet") && node->has_attr("href")) {
            Url css_url = Url::resolve(_current_url, node->attr("href"));
            if (css_url.valid) {
                HttpResponse r = _http.fetch(css_url);
                if (r.ok()) _author_sheets.push_back(parse_css(r.body_text(), static_cast<float>(_w), page_h));
            }
        } else if (node->tag == "img" && node->has_attr("src")) {
            std::string raw_src(node->attr("src"));
            if (_images.find(raw_src) == _images.end()) {
                Url img_url = Url::resolve(_current_url, raw_src);
                if (img_url.valid) {
                    HttpResponse r = _http.fetch(img_url);
                    if (r.ok() && !r.body.empty()) {
                        auto img = std::make_shared<Image>();
                        if (decode_image(r.body.data(), r.body.size(), *img))
                            _images[raw_src] = std::move(img);
                    }
                }
            }
        }
    }
    for (const auto& ch : node->children) collect_resources(ch.get());
}

void Browser::run_scripts(Node* node) {
    if (!node || !_js.available()) return;
    if (node->is_element() && node->tag == "script") {
        std::string_view type = node->attr("type");
        bool is_js = type.empty() || ascii_ieq(type, "text/javascript") ||
                     ascii_ieq(type, "application/javascript") || ascii_ieq(type, "module");
        if (is_js) {
            std::string code;
            if (node->has_attr("src")) {
                Url su = Url::resolve(_current_url, node->attr("src"));
                if (su.valid) {
                    HttpResponse r = _http.fetch(su);
                    if (r.ok()) code = r.body_text();
                }
            } else {
                code = node->text_content();
            }
            if (!code.empty()) {
                std::string err;
                if (!_js.eval(code, nullptr, &err) && !err.empty()) {
                    std::fprintf(stderr, "[js] %s\n", err.c_str());
                }
            }
        }
    }
    for (const auto& ch : node->children) run_scripts(ch.get());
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
    if (_current_url.valid) navigate(_current_url.str(), false);
}

void Browser::resize(int width, int height) {
    _w = std::max(1, width);
    _h = std::max(1, height);
    _sw.resize(_w, _h);
    if (_doc) _doc->mark_dirty();
}

void Browser::clamp_scroll() {
    float view_h = _headless ? static_cast<float>(_h) : std::max(1.0f, static_cast<float>(_h) - kChromeHeight);
    float max_scroll = std::max(0.0f, _content_h - view_h);
    _scroll_y = std::clamp(_scroll_y, 0.0f, max_scroll);
}

void Browser::update() {
    _js.tick_timers();
    if (!_doc) return;

    const float chrome_y = _headless ? 0.0f : kChromeHeight;
    const float page_h = std::max(1.0f, static_cast<float>(_h) - chrome_y);

    if (_doc->dirty_style) {
        _styles = compute_styles(*_doc, _author_sheets, static_cast<float>(_w), page_h);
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
        _dl.clear();
        if (!_headless) _dl.push_clip({0, chrome_y, static_cast<float>(_w), page_h});
        build_display_list(_layout.get(), _dl, _scroll_y, chrome_y);
        if (!_headless) {
            _dl.pop_clip();
            paint_chrome(_dl);
        }
        _doc->dirty_paint = false;
    }
}

void Browser::paint_chrome(DisplayList& dl) {
    // Minimal dark toolbar (Back, Forward, Reload, Address bar)
    dl.fill_rect({0, 0, static_cast<float>(_w), kChromeHeight}, Color::rgb(15, 23, 42));
    dl.fill_rect({0, kChromeHeight - 1.0f, static_cast<float>(_w), 1.0f}, Color::rgb(51, 65, 85));

    auto draw_btn = [&](float x, const char* label, bool enabled) {
        dl.fill_rect({x, 8, 28, 28}, Color::rgb(30, 41, 59), 6.0f);
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {x + 8, 8, 20, 28};
        t.text = label;
        t.color = enabled ? Color::rgb(226, 232, 240) : Color::rgb(100, 116, 139);
        t.font_size = 15.0f;
        t.font_weight = 700;
        dl.cmds.push_back(std::move(t));
    };

    draw_btn(8, "<", _history_idx > 0);
    draw_btn(42, ">", _history_idx + 1 < static_cast<int>(_history.size()));
    draw_btn(76, "R", _current_url.valid);

    float bar_x = 114.0f;
    float bar_w = std::max(80.0f, static_cast<float>(_w) - bar_x - 12.0f);
    dl.fill_rect({bar_x, 8, bar_w, 28}, Color::rgb(30, 41, 59), 6.0f);
    if (_url_focused) {
        DrawCmd b;
        b.op = DrawOp::BorderRect;
        b.rect = {bar_x, 8, bar_w, 28};
        b.radius = 6.0f;
        b.bt = b.br = b.bb = b.bl = 1.5f;
        b.ct = b.cr = b.cb = b.cl = Color::rgb(56, 189, 248);
        dl.cmds.push_back(std::move(b));
    }

    dl.push_clip({bar_x + 8, 8, bar_w - 16, 28});
    DrawCmd ut;
    ut.op = DrawOp::Text;
    ut.rect = {bar_x + 10, 8, bar_w - 20, 28};
    ut.text = _url_focused ? (_url_input + "|") : _url_input;
    ut.color = Color::rgb(241, 245, 249);
    ut.font_size = 13.0f;
    ut.font_family = FontFamily::Mono;
    dl.cmds.push_back(std::move(ut));
    dl.pop_clip();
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
        if (mx >= 8 && mx < 36) { _url_focused = false; go_back(); return; }
        if (mx >= 42 && mx < 70) { _url_focused = false; go_forward(); return; }
        if (mx >= 76 && mx < 104) { _url_focused = false; reload(); return; }
        if (mx >= 114) { _url_focused = true; if (_doc) _doc->dirty_paint = true; return; }
    }
    _url_focused = false;
    if (!_layout || !_doc) return;
    float chrome_y = _headless ? 0.0f : kChromeHeight;
    Node* hit = const_cast<Node*>(_layout->hit_test(static_cast<float>(mx), static_cast<float>(my) - chrome_y + _scroll_y));
    if (!hit) return;

    _js.dispatch_event(hit, "click");

    // Walk up for <a href="..."> navigation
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
        _scroll_y -= static_cast<float>(ev.wheel_y) * 48.0f;
        clamp_scroll();
        if (_doc) _doc->dirty_paint = true;
        break;
    case EventType::TextInput:
        if (_url_focused) {
            _url_input += ev.text;
            if (_doc) _doc->dirty_paint = true;
        }
        break;
    case EventType::KeyDown:
        if (ev.ctrl && ev.key == KeyCode::CharL) {
            _url_focused = true;
            if (_doc) _doc->dirty_paint = true;
        } else if (ev.key == KeyCode::F5) {
            reload();
        } else if (ev.alt && ev.key == KeyCode::Left) {
            go_back();
        } else if (ev.alt && ev.key == KeyCode::Right) {
            go_forward();
        } else if (_url_focused) {
            if (ev.key == KeyCode::Backspace && !_url_input.empty()) {
                _url_input.pop_back();
                if (_doc) _doc->dirty_paint = true;
            } else if (ev.key == KeyCode::Return) {
                _url_focused = false;
                navigate(_url_input, true);
            } else if (ev.key == KeyCode::Escape) {
                _url_focused = false;
                _url_input = _current_url.str();
                if (_doc) _doc->dirty_paint = true;
            }
        } else {
            if (ev.key == KeyCode::Down) { _scroll_y += 40.0f; clamp_scroll(); if (_doc) _doc->dirty_paint = true; }
            else if (ev.key == KeyCode::Up) { _scroll_y -= 40.0f; clamp_scroll(); if (_doc) _doc->dirty_paint = true; }
            else if (ev.key == KeyCode::PageDown) { _scroll_y += static_cast<float>(_h) * 0.8f; clamp_scroll(); if (_doc) _doc->dirty_paint = true; }
            else if (ev.key == KeyCode::PageUp) { _scroll_y -= static_cast<float>(_h) * 0.8f; clamp_scroll(); if (_doc) _doc->dirty_paint = true; }
            else if (ev.key == KeyCode::Home) { _scroll_y = 0.0f; if (_doc) _doc->dirty_paint = true; }
            else if (ev.key == KeyCode::End) { _scroll_y = _content_h; clamp_scroll(); if (_doc) _doc->dirty_paint = true; }
        }
        break;
    default:
        break;
    }
    return true;
}

void Browser::render_software() {
    update();
    _sw.render(_dl, _fonts);
}

void Browser::render_gl(GlRenderer& gl) {
    update();
    gl.render(_dl, _fonts, _w, _h);
}

} // namespace brwsr
