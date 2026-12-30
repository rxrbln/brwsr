// Multi-threaded interactive browser host: Main-Thread GUI/Compositor + Background Engine Thread
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"

#include "core/str.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace brwsr {

namespace {

int64_t now_monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

AsyncBrowserHost::AsyncBrowserHost(int width, int height, DeviceProfile profile)
    : _w(std::max(1, width)), _h(std::max(1, height)), _profile(profile) {
    _sw.resize(_w, _h);
    _engine_thread = std::thread([this]() { engine_loop(); });
}

AsyncBrowserHost::~AsyncBrowserHost() {
    shutdown();
}

void AsyncBrowserHost::shutdown() {
    if (_quit.exchange(true)) return;
    _cancel_gen.fetch_add(1, std::memory_order_release);
    _cmd_cv.notify_all();
    if (_engine_thread.joinable()) _engine_thread.join();
}

float AsyncBrowserHost::chrome_height() const {
    return (_profile != DeviceProfile::Desktop) ? Browser::kTouchChromeHeight : Browser::kChromeHeight;
}

void AsyncBrowserHost::enqueue(UiCmd cmd) {
    {
        std::lock_guard<std::mutex> lk(_cmd_mu);
        // Coalesce high-frequency pointer/resize/scroll events so the Engine Thread
        // always processes the latest state without backlogging.
        if (cmd.kind == CmdKind::Resize || cmd.kind == CmdKind::ScrollSync ||
            (cmd.kind == CmdKind::ForwardEvent && cmd.ev.type == EventType::MouseMove)) {
            for (auto it = _cmds.rbegin(); it != _cmds.rend(); ++it) {
                if (it->kind == cmd.kind &&
                    (cmd.kind != CmdKind::ForwardEvent || it->ev.type == EventType::MouseMove)) {
                    *it = std::move(cmd);
                    _cmd_cv.notify_one();
                    return;
                }
            }
        }
        _cmds.push_back(std::move(cmd));
    }
    _cmd_cv.notify_one();
}

void AsyncBrowserHost::set_dpr(float dpr) {
    UiCmd c;
    c.kind = CmdKind::SetDpr;
    c.fx = dpr;
    enqueue(std::move(c));
}

void AsyncBrowserHost::set_initial_zoom(float zoom) {
    if (zoom > 0.0f) {
        _zoom = _target_zoom = _tile_scale = std::clamp(zoom, 0.25f, 5.0f);
    }
    UiCmd c;
    c.kind = CmdKind::SetZoom;
    c.fx = zoom;
    enqueue(std::move(c));
}

void AsyncBrowserHost::navigate(std::string_view url) {
    uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    _url_input = std::string(url);
    _url_focused = false;
    _local_loading = true;
    _local_progress = 0.06f;
    _dirty_chrome = true;
    _dirty_present = true;

    UiCmd c;
    c.kind = CmdKind::Navigate;
    c.text = std::string(url);
    c.gen = g;
    enqueue(std::move(c));
}

void AsyncBrowserHost::stop_load() {
    _cancel_gen.fetch_add(1, std::memory_order_acq_rel);
    _local_loading = false;
    _local_progress = 0.0f;
    _dirty_chrome = true;
    _dirty_present = true;
}

void AsyncBrowserHost::publish_snapshot(Browser& browser, bool loading, float progress, uint64_t nav_gen) {
    auto snap = std::make_shared<FrameSnapshot>();
    snap->dl = browser.page_display_list_snapshot();
    if (!snap->dl) {
        auto copy = std::make_shared<DisplayList>();
        browser.copy_page_display_list(*copy);
        snap->dl = std::move(copy);
    }
    snap->content_w = browser.content_width();
    snap->content_h = browser.content_height();
    snap->layout_w = browser.layout_width();
    snap->layout_h = browser.layout_height();
    snap->base_zoom = browser.base_zoom();
    snap->zoom_min = browser.zoom_min();
    snap->zoom_max = browser.zoom_max();
    snap->user_scalable = browser.user_scalable();
    snap->title = browser.window_title();
    snap->url = browser.current_url().valid ? browser.current_url().str() : std::string();
    snap->loading = loading;
    snap->load_progress = progress;
    snap->can_back = browser.can_go_back();
    snap->can_forward = browser.can_go_forward();
    snap->nav_gen = nav_gen;

    std::lock_guard<std::mutex> lk(_snap_mu);
    _published_snap = std::move(snap);
}

void AsyncBrowserHost::engine_loop() {
    // Engine Thread owns the Browser instance exclusively (DOM, CSS, Layout, JS/rivr, HTTP).
    // Uses headless=false so interactive async image streaming, media players, and device
    // profiles behave identically to desktop/mobile browsers, while main thread handles chrome.
    auto browser = std::make_unique<Browser>(_w, _h, false, _profile);
    uint64_t active_nav_gen = 0;
    uint64_t last_pub_dl_gen = 0;

    browser->set_cancel_check([this, &active_nav_gen]() -> bool {
        return _quit.load(std::memory_order_acquire) ||
               _cancel_gen.load(std::memory_order_acquire) != active_nav_gen;
    });
    browser->set_begin_navigation_callback([this, &browser, &active_nav_gen](std::string_view url) {
        if (_quit.load(std::memory_order_acquire)) return;
        active_nav_gen = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
        auto snap = std::make_shared<FrameSnapshot>();
        snap->dl = browser->page_display_list_snapshot();
        snap->content_w = browser->content_width();
        snap->content_h = browser->content_height();
        snap->layout_w = browser->layout_width();
        snap->layout_h = browser->layout_height();
        snap->base_zoom = browser->base_zoom();
        snap->zoom_min = browser->zoom_min();
        snap->zoom_max = browser->zoom_max();
        snap->user_scalable = browser->user_scalable();
        snap->title = browser->window_title();
        snap->url = std::string(url);
        snap->loading = true;
        snap->load_progress = 0.08f;
        snap->can_back = browser->can_go_back();
        snap->can_forward = browser->can_go_forward();
        snap->nav_gen = active_nav_gen;
        std::lock_guard<std::mutex> lk(_snap_mu);
        _published_snap = std::move(snap);
    });
    browser->set_progress_callback([this, &browser, &active_nav_gen, &last_pub_dl_gen](float prog, bool has_dl) {
        if (_quit.load(std::memory_order_acquire)) return;
        const bool still_loading = (prog < 0.999f);
        if (has_dl) last_pub_dl_gen = browser->display_list().generation;
        publish_snapshot(*browser, still_loading, prog, active_nav_gen);
    });

    auto last_tick = std::chrono::steady_clock::now();

    while (!_quit.load(std::memory_order_acquire)) {
        std::deque<UiCmd> batch;
        {
            std::unique_lock<std::mutex> lk(_cmd_mu);
            if (_cmds.empty()) {
                _cmd_cv.wait_for(lk, std::chrono::milliseconds(16), [this]() {
                    return !_cmds.empty() || _quit.load(std::memory_order_acquire);
                });
            }
            batch.swap(_cmds);
        }
        if (_quit.load(std::memory_order_acquire)) break;

        bool force_publish = false;
        while (!batch.empty() && !_quit.load(std::memory_order_acquire)) {
            UiCmd cmd = std::move(batch.front());
            batch.pop_front();

            switch (cmd.kind) {
            case CmdKind::SetDpr:
                browser->set_dpr(cmd.fx);
                break;
            case CmdKind::SetZoom:
                if (cmd.fx > 0.0f) browser->set_zoom(cmd.fx, false);
                break;
            case CmdKind::Resize:
                browser->resize(cmd.w, cmd.h);
                browser->update();
                force_publish = true;
                break;
            case CmdKind::ScrollSync:
                browser->sync_scroll_from_compositor(cmd.fx, cmd.fy, cmd.fz);
                break;
            case CmdKind::Navigate:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                publish_snapshot(*browser, true, 0.08f, active_nav_gen);
                browser->navigate(cmd.text);
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    browser->update();
                    last_pub_dl_gen = browser->display_list().generation;
                    publish_snapshot(*browser, false, 1.0f, active_nav_gen);
                }
                break;
            case CmdKind::Back:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                publish_snapshot(*browser, true, 0.10f, active_nav_gen);
                browser->go_back();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    browser->update();
                    last_pub_dl_gen = browser->display_list().generation;
                    publish_snapshot(*browser, false, 1.0f, active_nav_gen);
                }
                break;
            case CmdKind::Forward:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                publish_snapshot(*browser, true, 0.10f, active_nav_gen);
                browser->go_forward();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    browser->update();
                    last_pub_dl_gen = browser->display_list().generation;
                    publish_snapshot(*browser, false, 1.0f, active_nav_gen);
                }
                break;
            case CmdKind::Reload:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                publish_snapshot(*browser, true, 0.10f, active_nav_gen);
                browser->reload();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    browser->update();
                    last_pub_dl_gen = browser->display_list().generation;
                    publish_snapshot(*browser, false, 1.0f, active_nav_gen);
                }
                break;
            case CmdKind::ForwardEvent: {
                // Ensure a previously cancelled load never aborts a fresh user-triggered click/submit
                active_nav_gen = _cancel_gen.load(std::memory_order_acquire);
                const Url before_url = browser->current_url();
                const bool is_move = (cmd.ev.type == EventType::MouseMove);
                browser->handle_event(cmd.ev);
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    const bool url_changed = (browser->current_url().str() != before_url.str());
                    browser->update();
                    if (url_changed || !is_move || browser->display_list().generation != last_pub_dl_gen) {
                        force_publish = true;
                    }
                }
                break;
            }
            }
        }

        if (_quit.load(std::memory_order_acquire)) break;

        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last_tick).count();
        last_tick = now;
        dt = std::clamp(dt, 0.001f, 0.05f);

        // Background page tick: drains completed async images, ticks CSS animations,
        // media playback, and JS timers — never touching GPU or OS window.
        bool changed = browser->tick_frame(false, dt);
        if (changed || force_publish) {
            browser->update();
            uint64_t cur_gen = browser->display_list().generation;
            if (cur_gen != last_pub_dl_gen || force_publish) {
                last_pub_dl_gen = cur_gen;
                publish_snapshot(*browser, false, 0.0f, active_nav_gen);
            }
        }
    }
}

void AsyncBrowserHost::sync_snapshot_on_main() {
    std::shared_ptr<const FrameSnapshot> latest;
    {
        std::lock_guard<std::mutex> lk(_snap_mu);
        latest = _published_snap;
    }
    if (!latest || latest == _active_snap) return;

    const bool nav_changed = (latest->nav_gen != _last_nav_gen);
    _active_snap = std::move(latest);
    _base_zoom = _active_snap->base_zoom;
    _zoom_min = _active_snap->zoom_min;
    _zoom_max = _active_snap->zoom_max;
    _user_scalable = _active_snap->user_scalable;

    if (nav_changed) {
        _last_nav_gen = _active_snap->nav_gen;
        _scroll_x = _target_scroll_x = 0.0f;
        _scroll_y = _target_scroll_y = 0.0f;
        _vel_x = _vel_y = 0.0f;
        _overscroll_x = _overscroll_y = 0.0f;
        _zoom = _target_zoom = _base_zoom;
        _tile_scale = std::clamp(_zoom, 0.25f, 3.0f);
        _zoom_animating = false;
        _tiles.clear();
    }
    if (!_url_focused && !_active_snap->url.empty()) {
        _url_input = _active_snap->url;
    }
    if (_active_snap->nav_gen == _cancel_gen.load(std::memory_order_acquire)) {
        _local_loading = _active_snap->loading;
        _local_progress = _active_snap->load_progress;
    }
    if (_active_snap->dl && _active_snap->dl->generation != _last_dl_gen) {
        _last_dl_gen = _active_snap->dl->generation;
        _compositor_dl = *_active_snap->dl;
    }
    clamp_scroll();
    _dirty_chrome = true;
    _dirty_present = true;
}

void AsyncBrowserHost::clamp_scroll(bool allow_overscroll) {
    const float z = std::max(0.1f, _zoom);
    const float layout_w = _active_snap ? _active_snap->layout_w : static_cast<float>(_w);
    const float content_w = _active_snap ? _active_snap->content_w : layout_w;
    const float content_h = _active_snap ? _active_snap->content_h : 0.0f;
    const float vis_w = static_cast<float>(std::max(1, _w)) / z;
    const float vis_h = std::max(1.0f, static_cast<float>(_h) - chrome_height()) / z;
    const float max_x = std::max(0.0f, std::max(layout_w, content_w) - vis_w);
    const float max_y = std::max(0.0f, content_h - vis_h);

    if (!allow_overscroll) {
        _scroll_x = std::clamp(_scroll_x, 0.0f, max_x);
        _target_scroll_x = std::clamp(_target_scroll_x, 0.0f, max_x);
        _scroll_y = std::clamp(_scroll_y, 0.0f, max_y);
        _target_scroll_y = std::clamp(_target_scroll_y, 0.0f, max_y);
    } else {
        auto clamp_axis = [](float& s, float max_v, float& ov) {
            if (s < 0.0f) {
                ov = std::clamp(ov - s * 0.45f, -96.0f, 96.0f);
                s = 0.0f;
            } else if (s > max_v) {
                ov = std::clamp(ov - (s - max_v) * 0.45f, -96.0f, 96.0f);
                s = max_v;
            }
        };
        clamp_axis(_scroll_x, max_x, _overscroll_x);
        clamp_axis(_scroll_y, max_y, _overscroll_y);
        _target_scroll_x = _scroll_x;
        _target_scroll_y = _scroll_y;
    }
}

ViewTransform AsyncBrowserHost::view_transform() const {
    ViewTransform vt;
    vt.scroll_x = _scroll_x;
    vt.scroll_y = _scroll_y;
    vt.zoom = _zoom;
    vt.tile_scale = _tile_scale;
    vt.overscroll_x = _overscroll_x;
    vt.overscroll_y = _overscroll_y;
    vt.chrome_y = chrome_height();
    vt.layout_w = _active_snap ? _active_snap->layout_w : static_cast<float>(_w);
    vt.scroll_dir = _scroll_dir;
    return vt;
}

void AsyncBrowserHost::zoom_at(float new_scale, float focal_screen_x, float focal_screen_y, bool smooth) {
    float clamped = std::clamp(new_scale, _zoom_min, _zoom_max);
    float doc_x = _scroll_x + focal_screen_x / std::max(0.1f, _zoom);
    float doc_y = _scroll_y + (focal_screen_y - chrome_height()) / std::max(0.1f, _zoom);
    _target_zoom = clamped;
    if (smooth) {
        _zoom_anchor_x = focal_screen_x;
        _zoom_anchor_y = focal_screen_y;
        _zoom_anchor_doc_x = doc_x;
        _zoom_anchor_doc_y = doc_y;
        _zoom_animating = true;
    } else {
        _zoom = clamped;
        _zoom_animating = false;
        _scroll_x = doc_x - focal_screen_x / _zoom;
        _scroll_y = doc_y - (focal_screen_y - chrome_height()) / _zoom;
        _target_scroll_x = _scroll_x;
        _target_scroll_y = _scroll_y;
        clamp_scroll();
        if (!_pinch_active) {
            float settled = std::clamp(_zoom, 0.25f, 3.0f);
            if (std::fabs(settled - _tile_scale) > 0.06f) _tile_scale = settled;
        }
    }
    _dirty_chrome = true;
    _dirty_present = true;
    _scroll_sync_pending = true;
}

void AsyncBrowserHost::send_scroll_sync() {
    UiCmd c;
    c.kind = CmdKind::ScrollSync;
    c.fx = _scroll_x;
    c.fy = _scroll_y;
    c.fz = _zoom;
    enqueue(std::move(c));
    _last_scroll_sync_ms = now_monotonic_ms();
    _scroll_sync_pending = false;
}

void AsyncBrowserHost::paint_chrome_into(DisplayList& dl) const {
    auto& dst = dl.chrome_cmds;
    dst.clear();
    const float ch = chrome_height();
    const float pad_y = (ch - 28.0f) * 0.5f;
    DisplayList::fill_rect_into(dst, {0, 0, static_cast<float>(_w), ch}, Color::rgb(15, 23, 42));
    DisplayList::fill_rect_into(dst, {0, ch - 1.0f, static_cast<float>(_w), 1.0f}, Color::rgb(51, 65, 85));

    auto draw_btn = [&](float x, const char* label, bool enabled) {
        DisplayList::fill_rect_into(dst, {x, pad_y, 28, 28}, Color::rgb(30, 41, 59), 6.0f);
        DrawCmd t;
        t.op = DrawOp::Text;
        t.rect = {x + 8, pad_y, 20, 28};
        t.text = label;
        t.color = enabled ? Color::rgb(226, 232, 240) : Color::rgb(100, 116, 139);
        t.font_size = 15.0f;
        t.font_weight = 700;
        dst.push_back(std::move(t));
    };

    const bool can_back = _active_snap && _active_snap->can_back;
    const bool can_fwd = _active_snap && _active_snap->can_forward;
    draw_btn(8, "<", can_back);
    draw_btn(42, ">", can_fwd);
    draw_btn(76, _local_loading ? "X" : "R", true);

    const bool show_zoom = std::fabs(_zoom - _base_zoom) > 0.04f;
    const float zoom_badge_w = show_zoom ? 52.0f : 0.0f;
    float bar_x = 114.0f;
    float bar_w = std::max(80.0f, static_cast<float>(_w) - bar_x - 12.0f - (show_zoom ? (zoom_badge_w + 6.0f) : 0.0f));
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

    DisplayList::push_clip_into(dst, {bar_x + 8, pad_y, bar_w - 16, 28});
    DrawCmd ut;
    ut.op = DrawOp::Text;
    ut.rect = {bar_x + 10, pad_y, bar_w - 20, 28};
    ut.text = _url_focused ? (_url_input + "|") : _url_input;
    ut.color = Color::rgb(241, 245, 249);
    ut.font_size = 13.0f;
    ut.font_family = FontFamily::Mono;
    dst.push_back(std::move(ut));
    DisplayList::pop_clip_into(dst);

    if (show_zoom) {
        float zx = bar_x + bar_w + 6.0f;
        DisplayList::fill_rect_into(dst, {zx, pad_y, zoom_badge_w, 28}, Color::rgb(30, 41, 59), 6.0f);
        char zbuf[16];
        std::snprintf(zbuf, sizeof(zbuf), "%d%%", static_cast<int>(std::round(_zoom * 100.0f)));
        DrawCmd zt;
        zt.op = DrawOp::Text;
        zt.rect = {zx + 6, pad_y + 2, zoom_badge_w - 12, 24};
        zt.text = zbuf;
        zt.color = Color::rgb(125, 211, 252);
        zt.font_size = 12.0f;
        zt.font_family = FontFamily::Mono;
        dst.push_back(std::move(zt));
    }

    // Live loading progress bar along bottom edge of chrome (animated on Main Thread)
    if (_local_loading && _local_progress > 0.0f) {
        float pw = std::max(24.0f, static_cast<float>(_w) * std::clamp(_local_progress, 0.05f, 1.0f));
        DisplayList::fill_rect_into(dst, {0.0f, ch - 3.0f, pw, 3.0f}, Color::rgb(56, 189, 248));
    }
}

bool AsyncBrowserHost::handle_chrome_mousedown(const InputEvent& ev) {
    const float ch = chrome_height();
    if (ev.y >= static_cast<int>(ch)) {
        if (_url_focused) {
            _url_focused = false;
            _dirty_chrome = true;
            _dirty_present = true;
        }
        return false;
    }

    const float pad_y = (ch - 28.0f) * 0.5f;
    if (ev.y >= static_cast<int>(pad_y) && ev.y <= static_cast<int>(pad_y + 28.0f)) {
        if (ev.x >= 8 && ev.x <= 36) {
            uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            _local_loading = true;
            _local_progress = 0.08f;
            _dirty_chrome = _dirty_present = true;
            UiCmd c;
            c.kind = CmdKind::Back;
            c.gen = g;
            enqueue(std::move(c));
            return true;
        }
        if (ev.x >= 42 && ev.x <= 70) {
            uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            _local_loading = true;
            _local_progress = 0.08f;
            _dirty_chrome = _dirty_present = true;
            UiCmd c;
            c.kind = CmdKind::Forward;
            c.gen = g;
            enqueue(std::move(c));
            return true;
        }
        if (ev.x >= 76 && ev.x <= 104) {
            if (_local_loading) {
                stop_load();
            } else {
                uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
                _local_loading = true;
                _local_progress = 0.08f;
                _dirty_chrome = _dirty_present = true;
                UiCmd c;
                c.kind = CmdKind::Reload;
                c.gen = g;
                enqueue(std::move(c));
            }
            return true;
        }
        if (ev.x >= 114) {
            _url_focused = true;
            _dirty_chrome = true;
            _dirty_present = true;
            return true;
        }
    }
    return true;
}

bool AsyncBrowserHost::handle_chrome_key(const InputEvent& ev) {
    if (ev.ctrl && ev.key == KeyCode::CharL) {
        _url_focused = true;
        _dirty_chrome = true;
        _dirty_present = true;
        return true;
    }
    if (ev.key == KeyCode::F5) {
        uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
        _local_loading = true;
        _local_progress = 0.08f;
        _dirty_chrome = _dirty_present = true;
        UiCmd c;
        c.kind = CmdKind::Reload;
        c.gen = g;
        enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::Plus) {
        zoom_at(_target_zoom * 1.15f, static_cast<float>(_w) * 0.5f, static_cast<float>(_h) * 0.5f, true);
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::Minus) {
        zoom_at(_target_zoom / 1.15f, static_cast<float>(_w) * 0.5f, static_cast<float>(_h) * 0.5f, true);
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::Zero) {
        zoom_at(_base_zoom, static_cast<float>(_w) * 0.5f, static_cast<float>(_h) * 0.5f, true);
        return true;
    }
    if (_url_focused) {
        if (ev.key == KeyCode::Return) {
            navigate(_url_input);
            return true;
        }
        if (ev.key == KeyCode::Escape) {
            _url_focused = false;
            if (_active_snap && !_active_snap->url.empty()) _url_input = _active_snap->url;
            _dirty_chrome = true;
            _dirty_present = true;
            return true;
        }
        if (ev.key == KeyCode::Backspace && !_url_input.empty()) {
            // Pop one UTF-8 codepoint
            while (!_url_input.empty() && (static_cast<unsigned char>(_url_input.back()) & 0xC0u) == 0x80u)
                _url_input.pop_back();
            if (!_url_input.empty()) _url_input.pop_back();
            _dirty_chrome = true;
            _dirty_present = true;
            return true;
        }
        return true;
    }
    // Instant local keyboard scrolling on Main Thread (PageUp/PageDown/Home/End)
    const float page_step = std::max(100.0f, (static_cast<float>(_h) - chrome_height() - 60.0f) / std::max(0.25f, _zoom));
    if (ev.key == KeyCode::PageDown) {
        _target_scroll_y += page_step;
        _scroll_dir = 1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    if (ev.key == KeyCode::PageUp) {
        _target_scroll_y -= page_step;
        _scroll_dir = -1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    if (ev.key == KeyCode::Home && ev.ctrl) {
        _target_scroll_y = 0.0f;
        _scroll_dir = -1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    if (ev.key == KeyCode::End && ev.ctrl) {
        _target_scroll_y = _active_snap ? _active_snap->content_h : 0.0f;
        _scroll_dir = 1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    return false;
}

void AsyncBrowserHost::handle_touch_down(const InputEvent& ev) {
    ActiveTouch t;
    t.id = ev.finger_id;
    t.start_x = t.cur_x = t.prev_x = ev.fx;
    t.start_y = t.cur_y = t.prev_y = ev.fy;
    t.start_ms = t.last_ms = ev.timestamp_ms;
    _touches.push_back(t);
    _vel_x = _vel_y = 0.0f;
    _zoom_animating = false;
    if (_touches.size() == 2) {
        _pinch_active = true;
        _pinch_prev_dist = std::hypot(_touches[1].cur_x - _touches[0].cur_x, _touches[1].cur_y - _touches[0].cur_y);
        _pinch_prev_mid_x = (_touches[0].cur_x + _touches[1].cur_x) * 0.5f;
        _pinch_prev_mid_y = (_touches[0].cur_y + _touches[1].cur_y) * 0.5f;
    }
}

void AsyncBrowserHost::handle_touch_move(const InputEvent& ev) {
    ActiveTouch* cur = nullptr;
    for (auto& t : _touches) {
        if (t.id == ev.finger_id) { cur = &t; break; }
    }
    if (!cur) return;
    cur->prev_x = cur->cur_x;
    cur->prev_y = cur->cur_y;
    cur->cur_x = ev.fx;
    cur->cur_y = ev.fy;
    const uint64_t dt_ms = (ev.timestamp_ms > cur->last_ms) ? (ev.timestamp_ms - cur->last_ms) : 16;
    cur->last_ms = ev.timestamp_ms;

    if (_touches.size() >= 2 && _user_scalable) {
        float dist = std::hypot(_touches[1].cur_x - _touches[0].cur_x, _touches[1].cur_y - _touches[0].cur_y);
        float mid_x = (_touches[0].cur_x + _touches[1].cur_x) * 0.5f;
        float mid_y = (_touches[0].cur_y + _touches[1].cur_y) * 0.5f;
        if (_pinch_prev_dist > 8.0f && dist > 8.0f) {
            zoom_at(_zoom * (dist / _pinch_prev_dist), mid_x, mid_y, false);
        }
        float z = std::max(0.1f, _zoom);
        _scroll_x -= (mid_x - _pinch_prev_mid_x) / z;
        _scroll_y -= (mid_y - _pinch_prev_mid_y) / z;
        clamp_scroll(true);
        _pinch_prev_dist = dist;
        _pinch_prev_mid_x = mid_x;
        _pinch_prev_mid_y = mid_y;
        _dirty_present = true;
        _scroll_sync_pending = true;
        return;
    }

    float dx = cur->cur_x - cur->prev_x;
    float dy = cur->cur_y - cur->prev_y;
    if (!_touch_dragging && std::hypot(cur->cur_x - cur->start_x, cur->cur_y - cur->start_y) > 8.0f)
        _touch_dragging = true;
    if (_touch_dragging) {
        float z = std::max(0.1f, _zoom);
        _scroll_x -= dx / z;
        _scroll_y -= dy / z;
        if (dy < -0.5f) _scroll_dir = 1;
        else if (dy > 0.5f) _scroll_dir = -1;
        clamp_scroll(true);
        float dt_s = std::max(0.004f, static_cast<float>(dt_ms) * 0.001f);
        _vel_x = _vel_x * 0.4f + (-dx / z / dt_s) * 0.6f;
        _vel_y = _vel_y * 0.4f + (-dy / z / dt_s) * 0.6f;
        _dirty_present = true;
        _scroll_sync_pending = true;
    }
}

void AsyncBrowserHost::handle_touch_up(const InputEvent& ev, bool cancelled) {
    ActiveTouch ended;
    bool found = false;
    for (auto it = _touches.begin(); it != _touches.end(); ++it) {
        if (it->id == ev.finger_id) {
            ended = *it;
            _touches.erase(it);
            found = true;
            break;
        }
    }
    if (_touches.size() < 2 && _pinch_active) {
        _pinch_active = false;
        float settled = std::clamp(_zoom, 0.25f, 3.0f);
        if (std::fabs(settled - _tile_scale) > 0.06f) _tile_scale = settled;
        _dirty_present = true;
    }
    if (_touches.empty()) {
        if (!cancelled && found && !_touch_dragging) {
            if (ended.cur_y < chrome_height()) {
                InputEvent click_ev;
                click_ev.type = EventType::MouseDown;
                click_ev.x = static_cast<int>(ended.cur_x);
                click_ev.y = static_cast<int>(ended.cur_y);
                handle_chrome_mousedown(click_ev);
            } else {
                const uint64_t since_tap = (ev.timestamp_ms > _last_tap_ms) ? (ev.timestamp_ms - _last_tap_ms) : 9999;
                if (_user_scalable && since_tap < 300 && std::hypot(ended.cur_x - _last_tap_x, ended.cur_y - _last_tap_y) < 36.0f) {
                    float target = (std::fabs(_zoom - _base_zoom) < 0.15f) ? std::min(_zoom_max, _base_zoom * 2.0f) : _base_zoom;
                    zoom_at(target, ended.cur_x, ended.cur_y, true);
                    _last_tap_ms = 0;
                } else {
                    _last_tap_ms = ev.timestamp_ms;
                    _last_tap_x = ended.cur_x;
                    _last_tap_y = ended.cur_y;
                    InputEvent md;
                    md.type = EventType::MouseDown;
                    md.x = static_cast<int>(ended.cur_x);
                    md.y = static_cast<int>(ended.cur_y);
                    UiCmd c1; c1.kind = CmdKind::ForwardEvent; c1.ev = md;
                    enqueue(std::move(c1));
                    md.type = EventType::MouseUp;
                    UiCmd c2; c2.kind = CmdKind::ForwardEvent; c2.ev = md;
                    enqueue(std::move(c2));
                }
            }
        }
        _touch_dragging = false;
    }
}

bool AsyncBrowserHost::handle_event(const InputEvent& ev) {
    switch (ev.type) {
    case EventType::Quit:
        return false;
    case EventType::Resize: {
        _w = std::max(1, ev.x);
        _h = std::max(1, ev.y);
        _sw.resize(_w, _h);
        clamp_scroll();
        _dirty_chrome = true;
        _dirty_present = true;
        UiCmd c;
        c.kind = CmdKind::Resize;
        c.w = _w;
        c.h = _h;
        enqueue(std::move(c));
        break;
    }
    case EventType::MouseWheel:
        if (ev.ctrl) {
            float factor = (ev.wheel_y > 0) ? 1.15f : (1.0f / 1.15f);
            float fx = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fx : static_cast<float>(_w) * 0.5f;
            float fy = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fy : static_cast<float>(_h) * 0.5f;
            zoom_at(_zoom * factor, fx, fy, false);
        } else {
            const float scale = 96.0f / std::max(0.25f, _zoom);
            const float dx = static_cast<float>(ev.wheel_x) * scale;
            const float dy = -static_cast<float>(ev.wheel_y) * scale;
            _target_scroll_x += dx;
            _target_scroll_y += dy;
            if (dy > 0.0f) _scroll_dir = 1;
            else if (dy < 0.0f) _scroll_dir = -1;
            clamp_scroll();
            _dirty_present = true;
            _scroll_sync_pending = true;
        }
        break;
    case EventType::PinchZoom:
        if (_user_scalable && ev.pinch_scale > 0.05f) {
            float fx = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fx : static_cast<float>(_w) * 0.5f;
            float fy = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fy : static_cast<float>(_h) * 0.5f;
            zoom_at(_zoom * ev.pinch_scale, fx, fy, false);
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
    case EventType::MouseDown:
        if (handle_chrome_mousedown(ev)) break;
        if (_scroll_sync_pending) send_scroll_sync();
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    case EventType::MouseUp:
    case EventType::MouseMove:
        if (ev.y < static_cast<int>(chrome_height())) break;
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    case EventType::TextInput:
        if (_url_focused) {
            _url_input += ev.text;
            _dirty_chrome = true;
            _dirty_present = true;
        } else {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    case EventType::KeyDown:
        if (handle_chrome_key(ev)) break;
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    case EventType::KeyUp:
        if (_url_focused) break;
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    }
    return true;
}

bool AsyncBrowserHost::tick_compositor(bool allow_idle_prerender, float dt_sec) {
    sync_snapshot_on_main();
    const float dt = std::clamp(dt_sec, 0.001f, 0.05f);
    bool moved = false;

    // Gentle progress-bar creep while network/JS is working so UI feels alive
    if (_local_loading && _local_progress < 0.92f) {
        _local_progress = std::min(0.92f, _local_progress + dt * 0.08f);
        _dirty_chrome = true;
        _dirty_present = true;
    }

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

    if (_touches.empty() && std::hypot(_vel_x, _vel_y) >= 12.0f) {
        const float z = std::max(0.1f, _zoom);
        const float layout_w = _active_snap ? _active_snap->layout_w : static_cast<float>(_w);
        const float content_w = _active_snap ? _active_snap->content_w : layout_w;
        const float content_h = _active_snap ? _active_snap->content_h : 0.0f;
        const float vis_w = static_cast<float>(std::max(1, _w)) / z;
        const float vis_h = std::max(1.0f, static_cast<float>(_h) - chrome_height()) / z;
        const float max_x = std::max(0.0f, std::max(layout_w, content_w) - vis_w);
        const float max_y = std::max(0.0f, content_h - vis_h);

        _scroll_x += _vel_x * dt;
        _scroll_y += _vel_y * dt;
        if (_vel_y > 1.0f) _scroll_dir = 1;
        else if (_vel_y < -1.0f) _scroll_dir = -1;

        if (_scroll_y < 0.0f) {
            _overscroll_y = std::clamp(_overscroll_y - _scroll_y * z * 0.45f, -72.0f, 72.0f);
            _scroll_y = 0.0f; _vel_y *= 0.25f;
        } else if (_scroll_y > max_y) {
            _overscroll_y = std::clamp(_overscroll_y - (_scroll_y - max_y) * z * 0.45f, -72.0f, 72.0f);
            _scroll_y = max_y; _vel_y *= 0.25f;
        }
        if (_scroll_x < 0.0f) {
            _overscroll_x = std::clamp(_overscroll_x - _scroll_x * z * 0.45f, -72.0f, 72.0f);
            _scroll_x = 0.0f; _vel_x *= 0.25f;
        } else if (_scroll_x > max_x) {
            _overscroll_x = std::clamp(_overscroll_x - (_scroll_x - max_x) * z * 0.45f, -72.0f, 72.0f);
            _scroll_x = max_x; _vel_x *= 0.25f;
        }
        _target_scroll_x = _scroll_x;
        _target_scroll_y = _scroll_y;
        const float friction = std::exp(-dt * 4.5f);
        _vel_x *= friction;
        _vel_y *= friction;
        if (std::hypot(_vel_x, _vel_y) < 12.0f) _vel_x = _vel_y = 0.0f;
        moved = true;
    }

    if (_touches.empty() && (std::fabs(_overscroll_x) >= 0.25f || std::fabs(_overscroll_y) >= 0.25f)) {
        const float spring = std::exp(-dt * 14.0f);
        _overscroll_x *= spring;
        _overscroll_y *= spring;
        if (std::fabs(_overscroll_x) < 0.25f) _overscroll_x = 0.0f;
        if (std::fabs(_overscroll_y) < 0.25f) _overscroll_y = 0.0f;
        moved = true;
    }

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

    if (moved) {
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
    }
    if (_scroll_sync_pending && (now_monotonic_ms() - _last_scroll_sync_ms) >= 50) {
        send_scroll_sync();
    }

    if (_dirty_chrome || _dirty_present) return true;

    if (allow_idle_prerender && _compositor_dl.generation > 0) {
        const float layout_w = _active_snap ? _active_snap->layout_w : static_cast<float>(_w);
        const float page_h = std::max(1.0f, static_cast<float>(_h) - chrome_height());
        const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * _tile_scale)));
        _tiles.prerender_one_overscan(_compositor_dl, _fonts, tile_w, _scroll_y,
                                      page_h / std::max(0.1f, _zoom), _scroll_dir, _tile_scale);
    }
    return false;
}

void AsyncBrowserHost::render_gl(GlRenderer& gl) {
    if (_dirty_chrome || _compositor_dl.chrome_cmds.empty()) {
        paint_chrome_into(_compositor_dl);
        _dirty_chrome = false;
    }
    gl.render_tiled(_tiles, _compositor_dl, _fonts, view_transform(), _w, _h);
    _dirty_present = false;
}

void AsyncBrowserHost::render_software() {
    if (_dirty_chrome || _compositor_dl.chrome_cmds.empty()) {
        paint_chrome_into(_compositor_dl);
        _dirty_chrome = false;
    }
    _sw.render_tiled(_tiles, _compositor_dl, _fonts, view_transform());
    _dirty_present = false;
}

std::string AsyncBrowserHost::window_title() const {
    if (_active_snap && !_active_snap->title.empty()) return _active_snap->title;
    return "brwsr";
}

} // namespace brwsr
