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

bool AsyncBrowserHost::show_tab_bar() const {
    return _active_snap && _active_snap->tab_titles && _active_snap->tab_titles->size() > 1 && _w >= 320 && _h >= 240;
}

float AsyncBrowserHost::tab_bar_height() const {
    return show_tab_bar() ? Browser::kTabBarHeight : 0.0f;
}

float AsyncBrowserHost::toolbar_height() const {
    return (_profile != DeviceProfile::Desktop) ? Browser::kTouchChromeHeight : Browser::kChromeHeight;
}

float AsyncBrowserHost::find_bar_height() const {
    return _find_open ? Browser::kFindBarHeight : 0.0f;
}

float AsyncBrowserHost::chrome_height() const {
    return tab_bar_height() + toolbar_height() + find_bar_height();
}

void AsyncBrowserHost::update_autocomplete() {
    _autocomplete_items.clear();
    if (!_url_focused || !_active_snap) {
        _autocomplete_idx = -1;
        return;
    }
    std::string q = ascii_lower(trim_view(_address.text()));
    if (q.empty()) {
        _autocomplete_idx = -1;
        return;
    }
    std::unordered_set<std::string> seen;
    auto push_if = [&](const std::string& url, const std::string& title, bool bm) {
        if (_autocomplete_items.size() >= 6) return;
        if (!seen.insert(url).second) return;
        if (ascii_lower(url).find(q) != std::string::npos ||
            ascii_lower(title).find(q) != std::string::npos) {
            _autocomplete_items.push_back(AutocompleteItem{url, title, bm});
        }
    };
    if (_active_snap->bookmarks) {
        for (const auto& bm : *_active_snap->bookmarks) push_if(bm.url, bm.title, true);
    }
    if (_active_snap->recent_history) {
        for (const auto& he : *_active_snap->recent_history) push_if(he.url, he.title, false);
    }
    if (_autocomplete_idx >= static_cast<int>(_autocomplete_items.size())) _autocomplete_idx = -1;
}

void AsyncBrowserHost::enqueue(UiCmd cmd) {
    {
        std::lock_guard<std::mutex> lk(_cmd_mu);
        // Only coalesce against the tail command so ordering across clicks/keys is strictly preserved.
        if (!_cmds.empty()) {
            UiCmd& back = _cmds.back();
            if ((cmd.kind == CmdKind::Resize && back.kind == CmdKind::Resize) ||
                (cmd.kind == CmdKind::ScrollSync && back.kind == CmdKind::ScrollSync) ||
                (cmd.kind == CmdKind::ForwardEvent && cmd.ev.type == EventType::MouseMove &&
                 back.kind == CmdKind::ForwardEvent && back.ev.type == EventType::MouseMove &&
                 back.ev.buttons_mask == cmd.ev.buttons_mask)) {
                back = std::move(cmd);
                _cmd_cv.notify_one();
                return;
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
    _address.set(url);
    _url_focused = false;
    _local_loading = true;
    _local_progress = 0.06f;
    _last_progress_paint_ms = now_monotonic_ms();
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

void AsyncBrowserHost::publish_snapshot(Browser& browser, EngineSnapCache& cache,
                                        bool loading, float progress, uint64_t nav_gen) {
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

    // Rebuild tab_titles only when titles/count changed
    const auto& tabs = browser.tabs();
    bool tabs_changed = (!cache.tab_titles || cache.tab_titles->size() != tabs.size());
    if (!tabs_changed) {
        for (size_t i = 0; i < tabs.size(); ++i) {
            const auto& t = tabs[i];
            std::string lbl = t.title;
            if (lbl.empty()) lbl = t.url.valid ? (t.url.host.empty() ? t.url.str() : t.url.host) : "New Tab";
            if ((*cache.tab_titles)[i] != lbl) { tabs_changed = true; break; }
        }
    }
    if (tabs_changed) {
        auto titles = std::make_shared<std::vector<std::string>>();
        titles->reserve(tabs.size());
        for (const auto& t : tabs) {
            std::string lbl = t.title;
            if (lbl.empty()) lbl = t.url.valid ? (t.url.host.empty() ? t.url.str() : t.url.host) : "New Tab";
            titles->push_back(std::move(lbl));
        }
        cache.tab_titles = std::move(titles);
    }
    snap->tab_titles = cache.tab_titles;

    snap->active_tab = browser.active_tab_index();
    snap->is_bookmarked = browser.is_current_bookmarked();
    snap->find_open = browser.find_open();
    snap->find_query = browser.find_query();
    snap->find_matches = browser.find_match_count();
    snap->find_active = browser.find_active_index();
    snap->has_overlay = browser.has_interactive_overlay();

    // Reuse a shared empty overlay vector when no overlays/banners are active
    cache.scratch_overlay.clear();
    browser.copy_overlay_cmds(cache.scratch_overlay);
    if (cache.scratch_overlay.empty()) {
        if (!cache.empty_overlay) cache.empty_overlay = std::make_shared<std::vector<DrawCmd>>();
        cache.overlay_cmds = cache.empty_overlay;
    } else {
        auto ov = std::make_shared<std::vector<DrawCmd>>();
        ov->swap(cache.scratch_overlay);
        cache.overlay_cmds = std::move(ov);
    }
    snap->overlay_cmds = cache.overlay_cmds;

    // Rebuild bookmarks shared_ptr only when bookmarks changed
    const auto& bms = browser.bookmarks();
    bool bms_changed = (!cache.bookmarks || cache.bookmarks->size() != bms.size());
    if (!bms_changed) {
        for (size_t i = 0; i < bms.size(); ++i) {
            if ((*cache.bookmarks)[i].url != bms[i].url || (*cache.bookmarks)[i].title != bms[i].title) {
                bms_changed = true;
                break;
            }
        }
    }
    if (bms_changed) {
        cache.bookmarks = std::make_shared<std::vector<BookmarkEntry>>(bms);
    }
    snap->bookmarks = cache.bookmarks;
    snap->recent_history = cache.recent_history;
    snap->scrollable_regions = browser.scrollable_regions_snapshot();
    snap->view_scroll_x = browser.scroll_x();
    snap->view_scroll_y = browser.scroll_y();
    snap->view_zoom = browser.zoom_scale();
    const auto& hist = browser.browsing_history();
    const size_t hlim = std::min<size_t>(64, hist.size());
    bool hist_changed = (!cache.recent_history || cache.recent_history->size() != hlim);
    if (!hist_changed && hlim > 0) {
        const auto& c0 = cache.recent_history->front();
        const auto& cl = cache.recent_history->back();
        const auto& h0 = hist.front();
        const auto& hl = hist[hlim - 1];
        if (c0.url != h0.url || c0.timestamp != h0.timestamp || c0.title != h0.title ||
            cl.url != hl.url || cl.timestamp != hl.timestamp) {
            hist_changed = true;
        }
    }
    if (hist_changed) {
        auto rh = std::make_shared<std::vector<HistoryEntry>>();
        rh->assign(hist.begin(), hist.begin() + static_cast<ptrdiff_t>(hlim));
        cache.recent_history = std::move(rh);
    }
    snap->recent_history = cache.recent_history;

    {
        std::lock_guard<std::mutex> lk(_snap_mu);
        _published_snap = std::move(snap);
    }
    PlatformWindow::wake_event_loop();
}

void AsyncBrowserHost::engine_loop() {
    // Engine Thread owns the Browser instance exclusively (DOM, CSS, Layout, JS/rivr, HTTP).
    // Uses headless=false so interactive async image streaming, media players, and device
    // profiles behave identically to desktop/mobile browsers, while main thread handles chrome.
    auto browser = std::make_unique<Browser>(_w, _h, false, _profile, _fonts);
    EngineSnapCache snap_cache;
    uint64_t active_nav_gen = 0;
    uint64_t last_pub_dl_gen = 0;
    bool last_pub_loading = true;
    uint64_t last_pub_nav_gen = 0;

    browser->set_async_wakeup_callback([this]() {
        if (_quit.load(std::memory_order_acquire)) return;
        {
            std::lock_guard<std::mutex> lk(_cmd_mu);
            _async_wakeup.store(true, std::memory_order_release);
        }
        _cmd_cv.notify_one();
    });
    browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
    browser->set_cancel_check([this, &active_nav_gen]() -> bool {
        return _quit.load(std::memory_order_acquire) ||
               _cancel_gen.load(std::memory_order_acquire) != active_nav_gen;
    });
    browser->set_begin_navigation_callback([this, &browser, &snap_cache, &active_nav_gen, &last_pub_loading, &last_pub_nav_gen](std::string_view url) {
        if (_quit.load(std::memory_order_acquire)) return;
        active_nav_gen = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
        browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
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
        // Preserve cached tab bar & chrome metadata so UI never flashes/collapses on link clicks
        snap->tab_titles = snap_cache.tab_titles;
        snap->active_tab = browser->active_tab_index();
        snap->is_bookmarked = browser->is_current_bookmarked();
        snap->find_open = browser->find_open();
        snap->find_query = browser->find_query();
        snap->find_matches = browser->find_match_count();
        snap->find_active = browser->find_active_index();
        snap->has_overlay = false;
        snap->overlay_cmds = snap_cache.empty_overlay;
        snap->bookmarks = snap_cache.bookmarks;
        snap->recent_history = snap_cache.recent_history;
        last_pub_loading = true;
        last_pub_nav_gen = active_nav_gen;
        {
            std::lock_guard<std::mutex> lk(_snap_mu);
            _published_snap = std::move(snap);
        }
        PlatformWindow::wake_event_loop();
    });
    browser->set_progress_callback([this, &browser, &snap_cache, &active_nav_gen, &last_pub_dl_gen, &last_pub_loading, &last_pub_nav_gen](float prog, bool has_dl) {
        if (_quit.load(std::memory_order_acquire)) return;
        const bool still_loading = (prog < 0.999f);
        if (has_dl) last_pub_dl_gen = browser->display_list().generation;
        last_pub_loading = still_loading;
        last_pub_nav_gen = active_nav_gen;
        publish_snapshot(*browser, snap_cache, still_loading, prog, active_nav_gen);
    });

    auto finish_nav_publish = [&]() {
        if (_cancel_gen.load(std::memory_order_acquire) != active_nav_gen) return;
        const Document* d = browser->document();
        const bool doc_dirty = d && (d->needs_style_recompute() || d->dirty_layout || d->dirty_paint);
        const uint64_t cur_gen = browser->display_list().generation;
        const bool already_published = !last_pub_loading &&
                                       last_pub_nav_gen == active_nav_gen &&
                                       cur_gen > 0 &&
                                       last_pub_dl_gen == cur_gen &&
                                       !doc_dirty;
        if (!already_published) {
            browser->update();
            last_pub_dl_gen = browser->display_list().generation;
            last_pub_loading = false;
            last_pub_nav_gen = active_nav_gen;
            publish_snapshot(*browser, snap_cache, false, 1.0f, active_nav_gen);
        }
    };

    auto last_tick = std::chrono::steady_clock::now();
    int idle_streak = 0;

    while (!_quit.load(std::memory_order_acquire)) {
        std::deque<UiCmd> batch;
        bool woke_async = false;
        {
            std::unique_lock<std::mutex> lk(_cmd_mu);
            if (_cmds.empty() && !_async_wakeup.load(std::memory_order_acquire)) {
                if (!browser->has_active_work() && idle_streak >= 8) {
                    _cmd_cv.wait(lk, [this]() {
                        return !_cmds.empty() ||
                               _async_wakeup.load(std::memory_order_acquire) ||
                               _quit.load(std::memory_order_acquire);
                    });
                } else {
                    int wait_ms = (idle_streak == 0) ? 16 : std::min(200, 16 + idle_streak * 24);
                    if (const double js_ms = browser->next_js_wakeup_ms(); js_ms >= 0.0)
                        wait_ms = static_cast<int>(std::ceil(std::clamp<double>(js_ms, 1.0, wait_ms)));
                    _cmd_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [this]() {
                        return !_cmds.empty() ||
                               _async_wakeup.load(std::memory_order_acquire) ||
                               _quit.load(std::memory_order_acquire);
                    });
                }
            }
            woke_async = _async_wakeup.exchange(false, std::memory_order_acq_rel);
            batch.swap(_cmds);
        }
        if (_quit.load(std::memory_order_acquire)) break;

        const bool had_cmds = !batch.empty() || woke_async;
        bool batch_needs_update = false;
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
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::ScrollSync:
                browser->sync_scroll_from_compositor(cmd.fx, cmd.fy, cmd.fz);
                break;
            case CmdKind::Navigate:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                last_pub_loading = true;
                last_pub_nav_gen = active_nav_gen;
                publish_snapshot(*browser, snap_cache, true, 0.08f, active_nav_gen);
                browser->navigate(cmd.text);
                finish_nav_publish();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    batch_needs_update = false;
                }
                break;
            case CmdKind::Back:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                last_pub_loading = true;
                last_pub_nav_gen = active_nav_gen;
                publish_snapshot(*browser, snap_cache, true, 0.10f, active_nav_gen);
                browser->go_back();
                finish_nav_publish();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    batch_needs_update = false;
                }
                break;
            case CmdKind::Forward:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                last_pub_loading = true;
                last_pub_nav_gen = active_nav_gen;
                publish_snapshot(*browser, snap_cache, true, 0.10f, active_nav_gen);
                browser->go_forward();
                finish_nav_publish();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    batch_needs_update = false;
                }
                break;
            case CmdKind::Reload:
                if (cmd.gen < _cancel_gen.load(std::memory_order_acquire)) break;
                active_nav_gen = cmd.gen;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                last_pub_loading = true;
                last_pub_nav_gen = active_nav_gen;
                publish_snapshot(*browser, snap_cache, true, 0.10f, active_nav_gen);
                browser->reload();
                finish_nav_publish();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    batch_needs_update = false;
                }
                break;
            case CmdKind::ForwardEvent: {
                // Ensure a previously cancelled load never aborts a fresh user-triggered click/submit
                active_nav_gen = _cancel_gen.load(std::memory_order_acquire);
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                const Url before_url = browser->current_url();
                const size_t before_tabs = browser->tab_count();
                const bool before_ctx = browser->context_menu_open();
                const bool before_dt = browser->devtools_open();
                const bool is_move = (cmd.ev.type == EventType::MouseMove);
                browser->handle_event(cmd.ev);
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    const bool url_changed = (browser->current_url().str() != before_url.str());
                    const bool ui_changed = (browser->tab_count() != before_tabs) ||
                                            (browser->context_menu_open() != before_ctx) ||
                                            (browser->devtools_open() != before_dt);
                    batch_needs_update = true;
                    if (url_changed || ui_changed || !is_move) {
                        force_publish = true;
                    }
                }
                break;
            }
            case CmdKind::NewTab:
                active_nav_gen = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                browser->new_tab(cmd.text.empty() ? "about:home" : cmd.text, true);
                browser->update();
                last_pub_dl_gen = browser->display_list().generation;
                publish_snapshot(*browser, snap_cache, false, 1.0f, active_nav_gen);
                batch_needs_update = false;
                break;
            case CmdKind::CloseTab:
                active_nav_gen = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                browser->close_tab(cmd.w);
                browser->update();
                last_pub_dl_gen = browser->display_list().generation;
                publish_snapshot(*browser, snap_cache, false, 1.0f, active_nav_gen);
                batch_needs_update = false;
                break;
            case CmdKind::SwitchTab:
                active_nav_gen = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                browser->switch_tab(cmd.w);
                browser->update();
                last_pub_dl_gen = browser->display_list().generation;
                publish_snapshot(*browser, snap_cache, false, 1.0f, active_nav_gen);
                batch_needs_update = false;
                break;
            case CmdKind::CycleTab:
                active_nav_gen = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                browser->cycle_tab(cmd.w != 0);
                browser->update();
                last_pub_dl_gen = browser->display_list().generation;
                publish_snapshot(*browser, snap_cache, false, 1.0f, active_nav_gen);
                batch_needs_update = false;
                break;
            case CmdKind::ToggleBookmark:
                browser->toggle_bookmark();
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::OpenFind:
                browser->open_find();
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::CloseFind:
                browser->close_find();
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::SetFindQuery:
                browser->set_find_query(cmd.text);
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::FindNext:
                browser->find_next(cmd.w != 0);
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::ToggleDevTools:
                browser->toggle_devtools();
                batch_needs_update = true;
                force_publish = true;
                break;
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
        if (changed || batch_needs_update || force_publish) {
            browser->update();
            uint64_t cur_gen = browser->display_list().generation;
            if (cur_gen != last_pub_dl_gen || force_publish) {
                last_pub_dl_gen = cur_gen;
                publish_snapshot(*browser, snap_cache, false, 0.0f, active_nav_gen);
            }
        }

        if (had_cmds || changed || force_publish || browser->needs_redraw() || browser->has_pending_navigation()) {
            idle_streak = 0;
        } else if (idle_streak < 16) {
            ++idle_streak;
        }
    }
    browser->set_async_wakeup_callback(nullptr);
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
        _scroll_x = _target_scroll_x = _active_snap->view_scroll_x;
        _scroll_y = _target_scroll_y = _active_snap->view_scroll_y;
        _vel_x = _vel_y = 0.0f;
        _overscroll_x = _overscroll_y = 0.0f;
        _zoom = _target_zoom = (_active_snap->view_zoom > 0.05f)
            ? std::clamp(_active_snap->view_zoom, _zoom_min, _zoom_max) : _base_zoom;
        _tile_scale = std::clamp(_zoom, 0.25f, 3.0f);
        _zoom_animating = false;
        _tiles.clear();
    }
    if (!_url_focused && !_active_snap->url.empty()) {
        _address.set(_active_snap->url);
    }
    if (_active_snap->nav_gen == _cancel_gen.load(std::memory_order_acquire)) {
        _local_loading = _active_snap->loading;
        _local_progress = _active_snap->load_progress;
        _last_progress_paint_ms = now_monotonic_ms();
    }
    if (_active_snap->dl && _active_snap->dl->generation != _last_dl_gen) {
        _last_dl_gen = _active_snap->dl->generation;
        _active_page_dl = _active_snap->dl; // zero-copy shared_ptr handoff!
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

void AsyncBrowserHost::paint_chrome_into(std::vector<DrawCmd>& dst) const {
    dst.clear();
    const float ch = chrome_height();
    const float tbh = tab_bar_height();
    const float tlh = toolbar_height();
    const float fbh = find_bar_height();
    DisplayList::fill_rect_into(dst, {0, 0, static_cast<float>(_w), ch}, Color::rgb(15, 23, 42));
    DisplayList::fill_rect_into(dst, {0, ch - 1.0f, static_cast<float>(_w), 1.0f}, Color::rgb(51, 65, 85));

    // 1. Compact Tab Bar Strip (when > 1 tab and not watch-sized)
    if (tbh > 0.0f && _active_snap && _active_snap->tab_titles) {
        const auto& titles = *_active_snap->tab_titles;
        DisplayList::fill_rect_into(dst, {0, 0, static_cast<float>(_w), tbh}, Color::rgb(11, 17, 32));
        const int ntabs = static_cast<int>(titles.size());
        const float plus_w = 26.0f;
        const float avail_w = std::max(60.0f, static_cast<float>(_w) - plus_w - 12.0f);
        const float tab_w = std::clamp(avail_w / std::max(1, ntabs), 64.0f, 180.0f);
        for (int i = 0; i < ntabs; ++i) {
            float tx = 6.0f + static_cast<float>(i) * (tab_w + 3.0f);
            if (tx + 36.0f > static_cast<float>(_w) - plus_w - 6.0f) break;
            const bool active = (i == _active_snap->active_tab);
            DisplayList::fill_rect_into(dst, {tx, 3.0f, tab_w, tbh - 4.0f},
                                        active ? Color::rgb(30, 41, 59) : Color::rgb(19, 28, 46), 5.0f);
            if (active) {
                DisplayList::fill_rect_into(dst, {tx + 4.0f, 3.0f, std::max(0.0f, tab_w - 8.0f), 2.0f},
                                            Color::rgb(56, 189, 248));
            }
            DisplayList::push_clip_into(dst, {tx + 6.0f, 4.0f, std::max(0.0f, tab_w - 24.0f), tbh - 6.0f});
            DrawCmd tt;
            tt.op = DrawOp::Text;
            tt.rect = {tx + 6.0f, 6.0f, std::max(0.0f, tab_w - 24.0f), tbh - 8.0f};
            tt.text = titles[static_cast<size_t>(i)];
            tt.color = active ? Color::rgb(241, 245, 249) : Color::rgb(148, 163, 184);
            tt.font_size = 11.5f;
            dst.push_back(std::move(tt));
            DisplayList::pop_clip_into(dst);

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

    const bool can_back = _active_snap && _active_snap->can_back;
    const bool can_fwd = _active_snap && _active_snap->can_forward;
    draw_btn(8, "<", can_back);
    draw_btn(42, ">", can_fwd);
    draw_btn(76, _local_loading ? "X" : "R", true);

    const bool show_zoom = std::fabs(_zoom - _base_zoom) > 0.04f;
    const float zoom_badge_w = show_zoom ? 52.0f : 0.0f;
    const bool show_star = (_w >= 260);
    const bool show_inline_plus = (!show_tab_bar() && _profile == DeviceProfile::Desktop && _w >= 320);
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

    _address.paint(dst, *_fonts, {bar_x + 10, pad_y, bar_w - 20, 28}, _url_focused);

    float rx = bar_x + bar_w + 6.0f;
    if (show_star) {
        bool bm = _active_snap && _active_snap->is_bookmarked;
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

    // 3. Find-in-Page Bar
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
        size_t total = _active_snap ? _active_snap->find_matches : 0;
        int act = _active_snap ? _active_snap->find_active : -1;
        if (total == 0) std::snprintf(cnt_buf, sizeof(cnt_buf), "0 / 0");
        else std::snprintf(cnt_buf, sizeof(cnt_buf), "%d / %zu", act + 1, total);
        DrawCmd ct;
        ct.op = DrawOp::Text;
        ct.rect = {10.0f + fbar_w + 10.0f, fy + 9.0f, 64.0f, 20.0f};
        ct.text = cnt_buf;
        ct.color = (!_find_query.empty() && total == 0) ? Color::rgb(248, 113, 113) : Color::rgb(203, 213, 225);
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

    // Live loading progress bar along bottom edge of chrome (animated on Main Thread)
    if (_local_loading && _local_progress > 0.0f) {
        float pw = std::max(24.0f, static_cast<float>(_w) * std::clamp(_local_progress, 0.05f, 1.0f));
        DisplayList::fill_rect_into(dst, {0.0f, ch - 3.0f, pw, 3.0f}, Color::rgb(56, 189, 248));
    }

    // 4. URL Autocomplete dropdown (Main Thread zero-latency)
    if (_url_focused && !_autocomplete_items.empty()) {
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

    // 5. Engine-rendered overlays (context menu, DevTools drawer, <select> popup, download banner)
    if (_active_snap && _active_snap->overlay_cmds && !_active_snap->overlay_cmds->empty()) {
        dst.insert(dst.end(), _active_snap->overlay_cmds->begin(), _active_snap->overlay_cmds->end());
    }
    _address.paint_menu(dst);
}

bool AsyncBrowserHost::handle_chrome_mousedown(const InputEvent& ev) {
    // Check URL autocomplete dropdown first
    if (_url_focused && !_autocomplete_items.empty()) {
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
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            navigate(chosen);
            return true;
        }
    }

    const float ch = chrome_height();
    if (ev.y >= static_cast<int>(ch)) {
        if (_url_focused) {
            _url_focused = false;
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            _dirty_chrome = true;
            _dirty_present = true;
        }
        if (_find_focused) {
            _find_focused = false;
            _dirty_chrome = true;
            _dirty_present = true;
        }
        return false;
    }

    const float tbh = tab_bar_height();
    const float tlh = toolbar_height();

    // 1. Tab bar strip
    if (tbh > 0.0f && static_cast<float>(ev.y) < tbh && _active_snap && _active_snap->tab_titles) {
        if (ev.button == 0 || ev.button == 1) {
            const int ntabs = static_cast<int>(_active_snap->tab_titles->size());
            const float plus_w = 26.0f;
            const float avail_w = std::max(60.0f, static_cast<float>(_w) - plus_w - 12.0f);
            const float tab_w = std::clamp(avail_w / std::max(1, ntabs), 64.0f, 180.0f);
            for (int i = 0; i < ntabs; ++i) {
                float tx = 6.0f + static_cast<float>(i) * (tab_w + 3.0f);
                if (ev.x >= static_cast<int>(tx) && ev.x < static_cast<int>(tx + tab_w)) {
                    _cancel_gen.fetch_add(1, std::memory_order_acq_rel);
                    UiCmd c;
                    if (ev.button == 1 || ev.x >= static_cast<int>(tx + tab_w - 18.0f)) {
                        c.kind = CmdKind::CloseTab;
                        c.w = i;
                    } else {
                        c.kind = CmdKind::SwitchTab;
                        c.w = i;
                    }
                    enqueue(std::move(c));
                    return true;
                }
            }
            float px = std::min(static_cast<float>(_w) - plus_w - 4.0f,
                                6.0f + static_cast<float>(ntabs) * (tab_w + 3.0f));
            if (ev.button == 0 && ev.x >= static_cast<int>(px) && ev.x <= static_cast<int>(px + plus_w)) {
                UiCmd c;
                c.kind = CmdKind::NewTab;
                c.text = "about:home";
                enqueue(std::move(c));
            }
        }
        return true;
    }

    // 2. Find bar
    if (_find_open && static_cast<float>(ev.y) >= tbh + tlh) {
        if (ev.button == 0) {
            float fbar_w = std::clamp(static_cast<float>(_w) - 180.0f, 100.0f, 280.0f);
            float bx = 10.0f + fbar_w + 76.0f;
            if (ev.x >= 10 && ev.x < static_cast<int>(10.0f + fbar_w)) {
                _find_focused = true;
                _url_focused = false;
                _dirty_chrome = _dirty_present = true;
            } else if (ev.x >= static_cast<int>(bx) && ev.x < static_cast<int>(bx + 24.0f)) {
                UiCmd c; c.kind = CmdKind::FindNext; c.w = 1; enqueue(std::move(c));
            } else if (ev.x >= static_cast<int>(bx + 28.0f) && ev.x < static_cast<int>(bx + 52.0f)) {
                UiCmd c; c.kind = CmdKind::FindNext; c.w = 0; enqueue(std::move(c));
            } else if (ev.x >= static_cast<int>(bx + 56.0f) && ev.x < static_cast<int>(bx + 80.0f)) {
                _find_open = false;
                _find_focused = false;
                _dirty_chrome = _dirty_present = true;
                UiCmd c; c.kind = CmdKind::CloseFind; enqueue(std::move(c));
            }
        }
        return true;
    }

    // 3. Main toolbar
    const float pad_y = tbh + (tlh - 28.0f) * 0.5f;
    if (ev.button == 0 && ev.y >= static_cast<int>(pad_y) && ev.y <= static_cast<int>(pad_y + 28.0f)) {
        if (ev.x >= 8 && ev.x <= 36) {
            uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            _local_loading = true;
            _local_progress = 0.08f;
            _last_progress_paint_ms = now_monotonic_ms();
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::Back; c.gen = g; enqueue(std::move(c));
            return true;
        }
        if (ev.x >= 42 && ev.x <= 70) {
            uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
            _local_loading = true;
            _local_progress = 0.08f;
            _last_progress_paint_ms = now_monotonic_ms();
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::Forward; c.gen = g; enqueue(std::move(c));
            return true;
        }
        if (ev.x >= 76 && ev.x <= 104) {
            if (_local_loading) {
                stop_load();
            } else {
                uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
                _local_loading = true;
                _local_progress = 0.08f;
                _last_progress_paint_ms = now_monotonic_ms();
                _dirty_chrome = _dirty_present = true;
                UiCmd c; c.kind = CmdKind::Reload; c.gen = g; enqueue(std::move(c));
            }
            return true;
        }
        const bool show_zoom = std::fabs(_zoom - _base_zoom) > 0.04f;
        const float zoom_badge_w = show_zoom ? 52.0f : 0.0f;
        const bool show_star = (_w >= 260);
        const bool show_inline_plus = (!show_tab_bar() && _profile == DeviceProfile::Desktop && _w >= 320);
        float right_used = 12.0f;
        if (show_zoom) right_used += zoom_badge_w + 6.0f;
        if (show_inline_plus) right_used += 34.0f;
        if (show_star) right_used += 34.0f;
        float bar_x = 114.0f;
        float bar_w = std::max(80.0f, static_cast<float>(_w) - bar_x - right_used);
        float rx = bar_x + bar_w + 6.0f;
        if (show_star) {
            if (ev.x >= static_cast<int>(rx) && ev.x < static_cast<int>(rx + 28.0f)) {
                UiCmd c; c.kind = CmdKind::ToggleBookmark; enqueue(std::move(c));
                return true;
            }
            rx += 34.0f;
        }
        if (show_inline_plus) {
            if (ev.x >= static_cast<int>(rx) && ev.x < static_cast<int>(rx + 28.0f)) {
                _cancel_gen.fetch_add(1, std::memory_order_acq_rel);
                UiCmd c; c.kind = CmdKind::NewTab; c.text = "about:home"; enqueue(std::move(c));
                return true;
            }
            rx += 34.0f;
        }
        if (show_zoom && ev.x >= static_cast<int>(rx)) {
            zoom_at(_base_zoom, static_cast<float>(_w) * 0.5f, static_cast<float>(_h) * 0.5f, true);
            return true;
        }
        if (ev.x >= 114) {
            _address.press(*_fonts, ev, _url_focused);
            _autocomplete_idx = -1;
            _url_focused = true;
            _find_focused = false;
            update_autocomplete();
            _dirty_chrome = true;
            _dirty_present = true;
            return true;
        }
    }
    return true;
}

bool AsyncBrowserHost::handle_chrome_key(const InputEvent& ev) {
    if (ev.key == KeyCode::F12 || (ev.ctrl && ev.shift && ev.key == KeyCode::CharI)) {
        UiCmd c; c.kind = CmdKind::ToggleDevTools; enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::CharT) {
        UiCmd c; c.kind = CmdKind::NewTab; c.text = "about:home"; enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::CharW) {
        UiCmd c; c.kind = CmdKind::CloseTab; c.w = -1; enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::Tab) {
        UiCmd c; c.kind = CmdKind::CycleTab; c.w = ev.shift ? 1 : 0; enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::CharD) {
        UiCmd c; c.kind = CmdKind::ToggleBookmark; enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::CharF) {
        _find_open = true;
        _find_focused = true;
        _url_focused = false;
        _autocomplete_items.clear();
        _dirty_chrome = _dirty_present = true;
        UiCmd c; c.kind = CmdKind::OpenFind; enqueue(std::move(c));
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::CharL) {
        _address.select_all();
        _autocomplete_idx = -1;
        _url_focused = true;
        _find_focused = false;
        update_autocomplete();
        _dirty_chrome = true;
        _dirty_present = true;
        return true;
    }
    if (ev.key == KeyCode::F5 || (ev.ctrl && ev.key == KeyCode::CharR)) {
        uint64_t g = _cancel_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
        _local_loading = true;
        _local_progress = 0.08f;
        _last_progress_paint_ms = now_monotonic_ms();
        _dirty_chrome = _dirty_present = true;
        UiCmd c; c.kind = CmdKind::Reload; c.gen = g; enqueue(std::move(c));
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
    if (_find_focused) {
        if (ev.key == KeyCode::Escape) {
            _find_open = false;
            _find_focused = false;
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::CloseFind; enqueue(std::move(c));
            return true;
        }
        if (ev.key == KeyCode::Return) {
            UiCmd c; c.kind = CmdKind::FindNext; c.w = ev.shift ? 1 : 0; enqueue(std::move(c));
            return true;
        }
        if (ev.key == KeyCode::Backspace && !_find_query.empty()) {
            while (!_find_query.empty() && (static_cast<unsigned char>(_find_query.back()) & 0xC0u) == 0x80u)
                _find_query.pop_back();
            if (!_find_query.empty()) _find_query.pop_back();
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::SetFindQuery; c.text = _find_query; enqueue(std::move(c));
            return true;
        }
        if (ev.ctrl && ev.key == KeyCode::CharC) {
            PlatformWindow::set_clipboard_text(_find_query);
            return true;
        }
        if (ev.ctrl && ev.key == KeyCode::CharV) {
            _find_query += PlatformWindow::get_clipboard_text();
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::SetFindQuery; c.text = _find_query; enqueue(std::move(c));
            return true;
        }
        return true;
    }
    if (_url_focused) {
        if (_address.handle_key(ev)) {
            _autocomplete_idx = -1;
            update_autocomplete();
            _dirty_chrome = _dirty_present = true;
            return true;
        }
        if (ev.key == KeyCode::Down && !_autocomplete_items.empty()) {
            _autocomplete_idx = (_autocomplete_idx + 1) % static_cast<int>(_autocomplete_items.size());
            _dirty_chrome = _dirty_present = true;
            return true;
        }
        if (ev.key == KeyCode::Up && !_autocomplete_items.empty()) {
            _autocomplete_idx = (_autocomplete_idx <= 0)
                ? static_cast<int>(_autocomplete_items.size()) - 1 : (_autocomplete_idx - 1);
            _dirty_chrome = _dirty_present = true;
            return true;
        }
        if (ev.key == KeyCode::Return) {
            std::string target = _address.text();
            if (_autocomplete_idx >= 0 && _autocomplete_idx < static_cast<int>(_autocomplete_items.size())) {
                target = _autocomplete_items[static_cast<size_t>(_autocomplete_idx)].url;
            }
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            navigate(target);
            return true;
        }
        if (ev.key == KeyCode::Escape) {
            _url_focused = false;
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            if (_active_snap && !_active_snap->url.empty()) _address.set(_active_snap->url);
            _dirty_chrome = true;
            _dirty_present = true;
            return true;
        }
        return true;
    }
    if (ev.key == KeyCode::Escape && _find_open) {
        _find_open = false;
        _find_focused = false;
        _dirty_chrome = _dirty_present = true;
        UiCmd c; c.kind = CmdKind::CloseFind; enqueue(std::move(c));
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
    if (_address.handle_drag(*_fonts, ev)) {
        _dirty_chrome = _dirty_present = true;
        return true;
    }
    const auto result = _address.handle_menu(ev, _url_focused, _w, _h);
    if (result == AddressBar::MenuResult::Dismissed) {
        _dirty_chrome = _dirty_present = true;
    } else if (result != AddressBar::MenuResult::Pass) {
        if (result == AddressBar::MenuResult::Consumed) return true;
        if (result == AddressBar::MenuResult::Opened) {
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
            // Forward wheel to Engine Thread when cursor is over a scrollable overflow:auto/scroll sub-container
            bool forwarded_sub = false;
            if (_active_snap && _active_snap->scrollable_regions && !_active_snap->scrollable_regions->empty() &&
                ev.y >= static_cast<int>(chrome_height())) {
                const float z = std::max(0.1f, _zoom);
                const float doc_x = _scroll_x + static_cast<float>(ev.x) / z;
                const float doc_y = _scroll_y + (static_cast<float>(ev.y) - chrome_height()) / z;
                for (const auto& sr : *_active_snap->scrollable_regions) {
                    if (!sr.rect.contains(doc_x, doc_y)) continue;
                    const bool absorbs_y = sr.can_y && ((dy > 0.0f && sr.scroll_y < sr.max_y - 0.5f) ||
                                                        (dy < 0.0f && sr.scroll_y > 0.5f));
                    const bool absorbs_x = sr.can_x && ((dx > 0.0f && sr.scroll_x < sr.max_x - 0.5f) ||
                                                        (dx < 0.0f && sr.scroll_x > 0.5f));
                    if (absorbs_y || absorbs_x) {
                        send_scroll_sync();
                        UiCmd c;
                        c.kind = CmdKind::ForwardEvent;
                        c.ev = ev;
                        enqueue(std::move(c));
                        forwarded_sub = true;
                        break;
                    }
                }
            }
            if (!forwarded_sub) {
                _target_scroll_x += dx;
                _target_scroll_y += dy;
                if (dy > 0.0f) _scroll_dir = 1;
                else if (dy < 0.0f) _scroll_dir = -1;
                clamp_scroll();
                _dirty_present = true;
                _scroll_sync_pending = true;
            }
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
        _pointer_captured_by_page = true;
        if (_scroll_sync_pending) send_scroll_sync();
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    case EventType::MouseUp: {
        const bool was_captured = _pointer_captured_by_page;
        _pointer_captured_by_page = false;
        if (!was_captured && ev.y < static_cast<int>(chrome_height())) break;
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    }
    case EventType::MouseMove:
        if (!_pointer_captured_by_page && ev.y < static_cast<int>(chrome_height())) break;
        {
            UiCmd c; c.kind = CmdKind::ForwardEvent; c.ev = ev;
            enqueue(std::move(c));
        }
        break;
    case EventType::TextInput:
        if (_find_focused) {
            _find_query += ev.text;
            _dirty_chrome = true;
            _dirty_present = true;
            UiCmd c; c.kind = CmdKind::SetFindQuery; c.text = _find_query;
            enqueue(std::move(c));
        } else if (_url_focused) {
            _address.insert(ev.text);
            _autocomplete_idx = -1;
            update_autocomplete();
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
        if (_url_focused || _find_focused) break;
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
    if (_address.tick_drag(dt)) _dirty_chrome = _dirty_present = true;
    bool moved = false;

    // Gentle progress-bar creep while network/JS is working so UI feels alive,
    // throttled to ~15 Hz (66 ms) so progress animation doesn't burn 60/120 Hz repaints.
    if (_local_loading && _local_progress < 0.92f) {
        _local_progress = std::min(0.92f, _local_progress + dt * 0.08f);
        const int64_t now_ms = now_monotonic_ms();
        if ((now_ms - _last_progress_paint_ms) >= 66) {
            _last_progress_paint_ms = now_ms;
            _dirty_chrome = true;
            _dirty_present = true;
        }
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

    const float ease_k = 1.0f - std::exp(-dt * 22.0f);
    auto ease_axis = [&](float& cur, float target) {
        float diff = target - cur;
        if (std::fabs(diff) >= 0.25f) {
            float step = diff * ease_k;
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

    _did_idle_prerender = false;
    if (_dirty_chrome || _dirty_present) return true;

    if (allow_idle_prerender && _active_page_dl && _active_page_dl->generation > 0) {
        const float layout_w = _active_snap ? _active_snap->layout_w : static_cast<float>(_w);
        const float page_h = std::max(1.0f, static_cast<float>(_h) - chrome_height());
        const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * _tile_scale)));
        _did_idle_prerender = _tiles.prerender_one_overscan(
            *_active_page_dl, *_fonts, tile_w, _scroll_y,
            page_h / std::max(0.1f, _zoom), _scroll_dir, _tile_scale);
    }
    return false;
}

int AsyncBrowserHost::idle_wait_ms() const {
    if (_dirty_chrome || _dirty_present || _did_idle_prerender || _zoom_animating) return 0;
    if (std::fabs(_target_scroll_y - _scroll_y) >= 0.25f ||
        std::fabs(_target_scroll_x - _scroll_x) >= 0.25f ||
        std::hypot(_vel_x, _vel_y) >= 12.0f ||
        std::fabs(_overscroll_x) >= 0.25f ||
        std::fabs(_overscroll_y) >= 0.25f) {
        return 0;
    }
    if (_scroll_sync_pending || _address.scrolling_selection()) return 16;
    if (_local_loading) return 66;
    return 250;
}

void AsyncBrowserHost::render_gl(GlRenderer& gl) {
    if (_dirty_chrome || _chrome_cmds.empty()) {
        paint_chrome_into(_chrome_cmds);
        _dirty_chrome = false;
    }
    const DisplayList& page_dl = _active_page_dl ? *_active_page_dl : _empty_dl;
    gl.render_tiled(_tiles, page_dl, *_fonts, view_transform(), _w, _h, &_chrome_cmds);
    _dirty_present = false;
}

void AsyncBrowserHost::render_software() {
    if (_dirty_chrome || _chrome_cmds.empty()) {
        paint_chrome_into(_chrome_cmds);
        _dirty_chrome = false;
    }
    const DisplayList& page_dl = _active_page_dl ? *_active_page_dl : _empty_dl;
    _sw.render_tiled(_tiles, page_dl, *_fonts, view_transform(), &_chrome_cmds);
    _dirty_present = false;
}

std::string AsyncBrowserHost::window_title() const {
    if (_active_snap && !_active_snap->title.empty()) return _active_snap->title;
    return "brwsr";
}

} // namespace brwsr
