// Multi-threaded interactive browser host: Main-Thread GUI/Compositor + Background Engine Thread
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"
#include "browser/typed_address.h"

#include "core/str.h"
#include "core/text.h"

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
    resize_framebuffer();
    _engine_thread = std::thread([this]() { engine_loop(); });
}

AsyncBrowserHost::~AsyncBrowserHost() {
    shutdown();
}

void AsyncBrowserHost::shutdown() {
    if (_quit.exchange(true)) return;
    _cancel_gen.fetch_add(1, std::memory_order_release);
    _quit_gen.fetch_add(1, std::memory_order_release);
    _cmd_cv.notify_all();
    if (_engine_thread.joinable()) _engine_thread.join();
}

bool AsyncBrowserHost::show_tab_bar() const {
    return !fills_window() && _active_snap && _active_snap->tab_titles && _active_snap->tab_titles->size() > 1 && _w >= 320 && _h >= 240;
}

float AsyncBrowserHost::tab_bar_height() const {
    return show_tab_bar() ? Browser::kTabBarHeight : 0.0f;
}

float AsyncBrowserHost::toolbar_height() const {
    if (fills_window()) return 0.0f;
    return (_profile != DeviceProfile::Desktop) ? Browser::kTouchChromeHeight : Browser::kChromeHeight;
}

float AsyncBrowserHost::find_bar_height() const {
    return _find_open && !fills_window() ? Browser::kFindBarHeight : 0.0f;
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
    std::string q = utf8::folded(trim_view(_address.text()));
    if (q.empty()) {
        _autocomplete_idx = -1;
        return;
    }
    std::unordered_set<std::string> seen;
    auto push_if = [&](const std::string& url, const std::string& title, bool bm) {
        if (_autocomplete_items.size() >= 6) return;
        if (!seen.insert(url).second) return;
        if (utf8::folded(shown_address(url)).find(q) != std::string::npos ||
            utf8::folded(title).find(q) != std::string::npos) {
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

bool AsyncBrowserHost::changes_tab(const UiCmd& cmd) {
    return cmd.kind == CmdKind::NewTab || cmd.kind == CmdKind::CloseTab || cmd.kind == CmdKind::SwitchTab || cmd.kind == CmdKind::CycleTab;
}

// The number of what the user starts or stops now. It ends the load of the page in front, unless the user has left that for another tab
uint64_t AsyncBrowserHost::user_gen() {
    const std::lock_guard<std::mutex> lk(_cmd_mu);
    _user_gen = ++_last_gen;
    _user_turn = _tab_turn;
    if (_tab_commands.load(std::memory_order_relaxed) == 0) _cancel_gen.store(_last_gen, std::memory_order_release);
    return _last_gen;
}

// The same for what a page starts
uint64_t AsyncBrowserHost::engine_gen() {
    const std::lock_guard<std::mutex> lk(_cmd_mu);
    _cancel_gen.store(++_last_gen, std::memory_order_release);
    return _last_gen;
}

// False if the user has started something newer meanwhile, in the same tab
bool AsyncBrowserHost::take_gen(const UiCmd& cmd, uint64_t& active) {
    const std::lock_guard<std::mutex> lk(_cmd_mu);
    if (cmd.turn == _user_turn && cmd.gen < _user_gen) return false;
    active = _cancel_gen.load(std::memory_order_relaxed);
    return true;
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
            if (cmd.kind == CmdKind::Wheel && back.kind == CmdKind::Wheel && cmd.scrolled && back.scrolled && cmd.ev.wheel_precise == back.ev.wheel_precise &&
                cmd.ev.ctrl == back.ev.ctrl && cmd.ev.shift == back.ev.shift && cmd.ev.alt == back.ev.alt && cmd.ev.meta == back.ev.meta) {
                cmd.ev.wheel_x += back.ev.wheel_x;
                cmd.ev.wheel_y += back.ev.wheel_y;
                cmd.ev.wheel_px_x += back.ev.wheel_px_x;
                cmd.ev.wheel_px_y += back.ev.wheel_px_y;
                back = std::move(cmd);
                _cmd_cv.notify_one();
                return;
            }
            if (cmd.kind == CmdKind::Pan && back.kind == CmdKind::Pan) {
                back.fx += cmd.fx;
                back.fy += cmd.fy;
                _cmd_cv.notify_one();
                return;
            }
            if (cmd.kind == CmdKind::Touch && back.kind == CmdKind::Touch && !cmd.ticket && !back.ticket &&
                cmd.ev.type == EventType::TouchMove && back.ev.type == EventType::TouchMove &&
                cmd.ev.finger_id == back.ev.finger_id && cmd.scrolled == back.scrolled) {
                back = std::move(cmd);
                _cmd_cv.notify_one();
                return;
            }
        }
        if (changes_tab(cmd)) ++_tab_commands, ++_tab_turn;
        cmd.turn = _tab_turn;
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

void AsyncBrowserHost::navigate(std::string_view url, bool typed) {
    uint64_t g = user_gen();
    _address.set(shown_address(typed ? typed_address(url).url : std::string(url)));
    _url_focused = false;
    _local_loading = true;
    _local_progress = 0.06f;
    _last_progress_paint_ms = now_monotonic_ms();
    _dirty_chrome = true;
    _dirty_present = true;

    UiCmd c;
    c.kind = CmdKind::Navigate;
    c.text = std::string(url);
    c.typed = typed;
    c.gen = g;
    enqueue(std::move(c));
}

void AsyncBrowserHost::stop_load() {
    UiCmd c;
    c.kind = CmdKind::Stop;
    c.gen = user_gen();
    enqueue(std::move(c));
    _local_loading = false;
    _local_progress = 0.0f;
    _dirty_chrome = true;
    _dirty_present = true;
}

WindowState AsyncBrowserHost::window_state(const Browser& browser, const WindowState& last) {
    WindowState st;
    st.content_w = browser.content_width();
    st.content_h = browser.content_height();
    st.layout_w = browser.layout_width();
    st.layout_h = browser.layout_height();
    st.base_zoom = browser.base_zoom();
    st.zoom_min = browser.zoom_min();
    st.zoom_max = browser.zoom_max();
    st.user_scalable = browser.user_scalable();
    st.title = browser.window_title();
    st.cursor = browser.cursor();
    st.fills_window = browser.fills_window();
    const Url url = browser.shown_url();
    st.url = url.valid ? url.str() : std::string();
    st.can_back = browser.can_go_back();
    st.can_forward = browser.can_go_forward();
    st.active_tab = browser.active_tab_index();
    st.is_bookmarked = browser.is_current_bookmarked();
    st.find_open = browser.find_open();
    st.find_query = browser.find_query();
    st.find_matches = browser.find_match_count();
    st.find_active = browser.find_active_index();
    st.scroll_requests = browser.scroll_requests();
    st.wheel_blocking = browser.wheel_blocking_regions();
    st.touch_blocking = browser.touch_blocking_regions();

    std::vector<std::string> titles;
    titles.reserve(browser.tabs().size());
    for (size_t i = 0; i < browser.tabs().size(); ++i) titles.push_back(browser.tab_label(i));
    st.tab_titles = last.tab_titles && *last.tab_titles == titles
        ? last.tab_titles : std::make_shared<std::vector<std::string>>(std::move(titles));

    const auto& bms = browser.bookmarks();
    const bool same_bms = last.bookmarks && std::equal(bms.begin(), bms.end(), last.bookmarks->begin(), last.bookmarks->end(),
        [](const BookmarkEntry& a, const BookmarkEntry& b) { return a.url == b.url && a.title == b.title; });
    st.bookmarks = same_bms ? last.bookmarks : std::make_shared<std::vector<BookmarkEntry>>(bms);

    const auto& hist = browser.browsing_history();
    const auto hist_end = hist.begin() + static_cast<ptrdiff_t>(std::min<size_t>(64, hist.size()));
    const bool same_hist = last.recent_history && std::equal(hist.begin(), hist_end, last.recent_history->begin(), last.recent_history->end(),
        [](const HistoryEntry& a, const HistoryEntry& b) { return a.timestamp == b.timestamp && a.url == b.url && a.title == b.title; });
    st.recent_history = same_hist ? last.recent_history : std::make_shared<std::vector<HistoryEntry>>(hist.begin(), hist_end);
    return st;
}

void AsyncBrowserHost::publish(std::shared_ptr<const FrameSnapshot> snap) {
    {
        std::lock_guard<std::mutex> lk(_snap_mu);
        _published_snap = std::move(snap);
    }
    _n_published.fetch_add(1, std::memory_order_acq_rel);
    PlatformWindow::wake_event_loop();
}

void AsyncBrowserHost::publish_snapshot(Browser& browser, EngineSnapCache& cache,
                                        bool loading, float progress, uint64_t nav_gen) {
    browser.sync_scroll_regions();
    auto snap = std::make_shared<FrameSnapshot>();
    static_cast<WindowState&>(*snap) = cache.published = window_state(browser, cache.published);
    snap->dl = browser.page_display_list_snapshot();
    if (!snap->dl) {
        auto copy = std::make_shared<DisplayList>();
        browser.copy_page_display_list(*copy);
        snap->dl = std::move(copy);
    }
    snap->loading = loading;
    snap->load_progress = progress;
    snap->nav_gen = nav_gen;
    snap->page = browser.page_id();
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
    snap->scrollable_regions = browser.scrollable_regions_snapshot();
    snap->scroll_smooth = browser.scroll_request_smooth();
    snap->view_scroll_x = snap->scroll_smooth ? browser.target_scroll_x() : browser.scroll_x();
    snap->view_scroll_y = snap->scroll_smooth ? browser.target_scroll_y() : browser.scroll_y();
    snap->view_zoom = browser.zoom_scale();
    publish(std::move(snap));
}

DialogAnswer AsyncBrowserHost::ask_user(const Dialog& dialog, uint64_t nav_gen) {
    auto asking = std::make_shared<Asking>();
    asking->dialog = dialog;
    std::unique_lock<std::mutex> lk(_cmd_mu);
    _asking = asking;
    PlatformWindow::wake_event_loop();
    _cmd_cv.wait(lk, [&] {
        return asking->answered || _quit.load(std::memory_order_acquire) || _tab_commands.load(std::memory_order_relaxed) > 0 ||
               _cancel_gen.load(std::memory_order_acquire) != nav_gen;
    });
    _asking = nullptr;
    PlatformWindow::wake_event_loop();
    return std::move(asking->answer);
}

void AsyncBrowserHost::sync_dialog() {
    std::shared_ptr<Asking> now;
    {
        const std::lock_guard<std::mutex> lk(_cmd_mu);
        if (_asking && !_asking->answered) now = _asking;
    }
    if (now == _shown_asking) return;
    _shown_asking = std::move(now);
    _box = _shown_asking ? std::make_unique<DialogBox>(_shown_asking->dialog) : nullptr;
    if (_box) {
        _url_focused = _find_focused = _pointer_captured_by_page = false;
        _autocomplete_items.clear();
    }
    _dirty_chrome = _dirty_present = true;
}

void AsyncBrowserHost::answer_dialog(DialogAnswer answer) {
    {
        const std::lock_guard<std::mutex> lk(_cmd_mu);
        if (_asking && _asking == _shown_asking) {
            _asking->answer = std::move(answer);
            _asking->answered = true;
        }
    }
    _cmd_cv.notify_one();
    sync_dialog();
}

// The page below gets nothing while a dialog is open; the bars of the window go on
bool AsyncBrowserHost::dialog_takes(const InputEvent& ev) {
    if (!_box || ev.type == EventType::Quit || ev.type == EventType::Resize) return false;
    const bool pointer = ev.type == EventType::MouseDown || ev.type == EventType::MouseUp || ev.type == EventType::MouseMove;
    if (pointer && ev.y < static_cast<int>(chrome_height())) return false;
    if (ev.type == EventType::KeyDown || ev.type == EventType::KeyUp || ev.type == EventType::TextInput) {
        if (_url_focused || _find_focused) return false;
        const bool edits = ev.key == KeyCode::CharA || ev.key == KeyCode::CharC || ev.key == KeyCode::CharV || ev.key == KeyCode::CharX;
        if (ev.type == EventType::KeyDown && (((ev.ctrl || ev.primary() || ev.alt) && !edits) || ev.key == KeyCode::F5)) {
            handle_chrome_key(ev);
            return true;
        }
    }
    if (ev.type == EventType::MouseDown || ev.type == EventType::TouchDown) _url_focused = _find_focused = false;
    _dirty_chrome = _dirty_present = true;
    if (_box->handle(*_fonts, ev)) answer_dialog(_box->answer());
    return true;
}

bool AsyncBrowserHost::closed() const {
    constexpr int64_t kPatienceMs = 1500; // for a page that is busy
    return _closing_since && (_close.load(std::memory_order_acquire) == CloseAgreed || (!_shown_asking && now_monotonic_ms() - _closing_since > kPatienceMs));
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
    browser->set_quit_token(CancelToken{&_quit_gen, 0});
    browser->set_navigate_async(true);
    browser->set_cancel_check([this, &active_nav_gen]() -> bool {
        return _quit.load(std::memory_order_acquire) ||
               _cancel_gen.load(std::memory_order_acquire) != active_nav_gen;
    });
    browser->set_dialog_handler([this, &active_nav_gen](const Dialog& dialog) { return ask_user(dialog, active_nav_gen); });
    browser->set_leave_check([this] { return _tab_commands.load(std::memory_order_relaxed) > 0; });
    browser->set_wait_check([this] {
        const std::lock_guard<std::mutex> lk(_cmd_mu);
        return !_cmds.empty();
    });
    browser->set_begin_navigation_callback([this, &browser, &snap_cache, &active_nav_gen, &last_pub_loading, &last_pub_nav_gen](std::string_view) {
        if (_quit.load(std::memory_order_acquire)) return;
        active_nav_gen = engine_gen();
        browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
        auto snap = std::make_shared<FrameSnapshot>();
        // The old tabs and page stay visible until the new page arrives
        static_cast<WindowState&>(*snap) = window_state(*browser, snap_cache.published);
        snap_cache.published = *snap;
        snap->dl = browser->page_display_list_snapshot();
        snap->loading = true;
        snap->load_progress = 0.08f;
        snap->nav_gen = active_nav_gen;
        snap->page = browser->page_id();
        snap->overlay_cmds = snap_cache.empty_overlay;
        last_pub_loading = true;
        last_pub_nav_gen = active_nav_gen;
        publish(std::move(snap));
    });
    browser->set_progress_callback([this, &browser, &snap_cache, &active_nav_gen, &last_pub_dl_gen, &last_pub_loading, &last_pub_nav_gen](float prog, bool has_dl) {
        if (_quit.load(std::memory_order_acquire)) return;
        const bool still_loading = (prog < 0.999f);
        if (has_dl) last_pub_dl_gen = browser->display_list().generation;
        last_pub_loading = still_loading;
        last_pub_nav_gen = active_nav_gen;
        publish_snapshot(*browser, snap_cache, still_loading, prog, active_nav_gen);
    });

    // A viewport queued before a document reset or fragment jump is stale.
    auto sync_view = [&](const UiCmd& cmd) {
        if (cmd.gen == browser->scroll_requests())
            browser->sync_scroll_from_compositor(cmd.fx, cmd.fy, cmd.fz);
    };

    auto finish_nav_publish = [&]() {
        if (_cancel_gen.load(std::memory_order_acquire) != active_nav_gen || browser->waits_for_document()) return;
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
            browser->set_on_gpu(_on_gpu.load(std::memory_order_relaxed));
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
            case CmdKind::Stop: // the page stays, its scripts and requests go on
                if (!take_gen(cmd, active_nav_gen)) break;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                browser->stop_load();
                break;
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
                sync_view(cmd);
                break;
            case CmdKind::Navigate:
                if (!take_gen(cmd, active_nav_gen)) break;
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                last_pub_loading = true;
                last_pub_nav_gen = active_nav_gen;
                publish_snapshot(*browser, snap_cache, true, 0.08f, active_nav_gen);
                cmd.typed ? browser->open_typed(cmd.text) : browser->navigate(cmd.text);
                finish_nav_publish();
                if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    batch_needs_update = false;
                }
                break;
            case CmdKind::Back:
                if (!take_gen(cmd, active_nav_gen)) break;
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
                if (!take_gen(cmd, active_nav_gen)) break;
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
                if (!take_gen(cmd, active_nav_gen)) break;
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
            case CmdKind::Wheel: {
                active_nav_gen = _cancel_gen.load(std::memory_order_acquire);
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                sync_view(cmd);
                const bool waits = cmd.ticket && cmd.ticket->state.load(std::memory_order_acquire) == InputTicket::Waiting;
                const bool allowed = browser->send_wheel(cmd.ev, cmd.cancelable && waits);
                bool container = false;
                if (!cmd.ticket) break; // already scrolled by the window
                if (cmd.ticket->take(InputTicket::Deciding)) {
                    container = allowed && !cmd.ev.ctrl && browser->scroll_wheel_container(cmd.ev);
                    cmd.ticket->state.store(!allowed ? InputTicket::Stopped : container ? InputTicket::Container : InputTicket::Page,
                                            std::memory_order_release);
                    PlatformWindow::wake_event_loop();
                } else {
                    cmd.ticket->state.store(InputTicket::Late, std::memory_order_release);
                }
                if (container && _cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                    batch_needs_update = true;
                    force_publish = true;
                }
                break;
            }
            case CmdKind::Touch: {
                active_nav_gen = _cancel_gen.load(std::memory_order_acquire);
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                sync_view(cmd);
                const bool waits = !cmd.ticket || cmd.ticket->state.load(std::memory_order_acquire) == InputTicket::Waiting;
                const bool allowed = browser->track_touch(cmd.ev, cmd.cancelable && waits, cmd.scrolled);
                if (cmd.ticket) {
                    const bool answers = cmd.ticket->take(allowed ? InputTicket::Page : InputTicket::Stopped);
                    if (!answers) cmd.ticket->state.store(InputTicket::Late, std::memory_order_release);
                    PlatformWindow::wake_event_loop();
                }
                if (cmd.tap && allowed) {
                    browser->tap(cmd.ev.fx, cmd.ev.fy);
                    if (_cancel_gen.load(std::memory_order_acquire) == active_nav_gen) {
                        batch_needs_update = true;
                        force_publish = true;
                    }
                }
                break;
            }
            case CmdKind::Pan:
                if (browser->pan_container(cmd.fx, cmd.fy)) {
                    batch_needs_update = true;
                    force_publish = true;
                }
                break;
            case CmdKind::NewTab:
            case CmdKind::CloseTab:
            case CmdKind::SwitchTab:
            case CmdKind::CycleTab:
                if (cmd.kind == CmdKind::NewTab) browser->new_tab(cmd.text.empty() ? kHomePage : cmd.text, true);
                else if (cmd.kind == CmdKind::CloseTab) browser->close_tab(cmd.w);
                else if (cmd.kind == CmdKind::SwitchTab) browser->switch_tab(cmd.w);
                else browser->cycle_tab(cmd.w != 0);
                {
                    const std::lock_guard<std::mutex> lk(_cmd_mu);
                    if (--_tab_commands == 0) _cancel_gen.store(_last_gen, std::memory_order_release);
                }
                active_nav_gen = _cancel_gen.load(std::memory_order_acquire);
                browser->set_cancel_token(CancelToken{&_cancel_gen, active_nav_gen});
                browser->update();
                last_pub_dl_gen = browser->display_list().generation;
                last_pub_loading = browser->waits_for_document();
                publish_snapshot(*browser, snap_cache, last_pub_loading, last_pub_loading ? 0.08f : 1.0f, active_nav_gen);
                batch_needs_update = false;
                break;
            case CmdKind::ToggleBookmark:
                browser->toggle_bookmark();
                batch_needs_update = true;
                force_publish = true;
                break;
            case CmdKind::LeaveFullscreen:
                browser->leave_fullscreen();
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
            case CmdKind::CloseWindow:
                _close.store(browser->close_page() ? CloseAgreed : CloseRefused, std::memory_order_release);
                PlatformWindow::wake_event_loop();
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
        if (changed || batch_needs_update || force_publish) browser->update();
        const uint64_t cur_gen = browser->display_list().generation;
        const bool loading = browser->waits_for_document();
        if (cur_gen != last_pub_dl_gen || force_publish || loading != last_pub_loading ||
            window_state(*browser, snap_cache.published) != snap_cache.published) {
            last_pub_dl_gen = cur_gen;
            last_pub_loading = loading;
            publish_snapshot(*browser, snap_cache, loading, loading ? 0.08f : 0.0f, active_nav_gen);
        }

        if (had_cmds || changed || force_publish || browser->needs_redraw() || browser->has_any_pending_navigation()) {
            idle_streak = 0;
        } else if (idle_streak < 16) {
            ++idle_streak;
        }
    }
    browser->set_async_wakeup_callback(nullptr);
}

std::shared_ptr<const FrameSnapshot> AsyncBrowserHost::latest_snapshot() const {
    std::lock_guard<std::mutex> lk(_snap_mu);
    return _published_snap;
}

void AsyncBrowserHost::sync_snapshot_on_main() {
    std::shared_ptr<const FrameSnapshot> latest = latest_snapshot();
    if (!latest || latest == _active_snap) return;

    const bool nav_changed = latest->nav_gen != _last_nav_gen || latest->page != _last_page;
    _active_snap = std::move(latest);
    _base_zoom = _active_snap->base_zoom;
    _zoom_min = _active_snap->zoom_min;
    _zoom_max = _active_snap->zoom_max;
    _user_scalable = _active_snap->user_scalable;

    if (nav_changed) {
        _last_nav_gen = _active_snap->nav_gen;
        _last_page = _active_snap->page;
        _scroll_x = _target_scroll_x = _active_snap->view_scroll_x;
        _scroll_y = _target_scroll_y = _active_snap->view_scroll_y;
        _vel_x = _vel_y = 0.0f;
        _overscroll_x = _overscroll_y = 0.0f;
        _zoom = _target_zoom = (_active_snap->view_zoom > 0.05f)
            ? std::clamp(_active_snap->view_zoom, _zoom_min, _zoom_max) : _base_zoom;
        _tile_scale = std::clamp(_zoom, 0.25f, 3.0f);
        _zoom_animating = false;
        _wheels.clear();
        _late_wheel.reset();
        _waiting_touches.clear();
        _late_touch.reset();
        _gesture = Gesture::Flows;
        _held_x = _held_y = 0.0f;
        _held_zoom = false;
        _pan_in_container = false;
        _tiles.clear();
    }
    if (_active_snap->scroll_requests != _last_scroll_request) {
        _last_scroll_request = _active_snap->scroll_requests;
        _target_scroll_x = _active_snap->view_scroll_x;
        _target_scroll_y = _active_snap->view_scroll_y;
        if (!_active_snap->scroll_smooth) {
            _scroll_x = _target_scroll_x;
            _scroll_y = _target_scroll_y;
        }
        _vel_x = _vel_y = _overscroll_x = _overscroll_y = 0.0f;
        _scroll_sync_pending = true;
    }
    if (!_url_focused && !_active_snap->url.empty()) {
        _address.set(shown_address(_active_snap->url));
    }
    if (_active_snap->nav_gen >= _user_gen) {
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

int AsyncBrowserHost::tab_count() const {
    return _active_snap && _active_snap->tab_titles ? std::max<int>(1, static_cast<int>(_active_snap->tab_titles->size())) : 1;
}

void AsyncBrowserHost::resize_framebuffer() {
    _sw.resize(static_cast<int>(std::lround(static_cast<float>(_w) * _device_scale)),
               static_cast<int>(std::lround(static_cast<float>(_h) * _device_scale)));
}

void AsyncBrowserHost::set_device_scale(float scale) {
    scale = std::clamp(scale, 1.0f, 4.0f);
    if (scale == _device_scale) return;
    _device_scale = scale;
    resize_framebuffer();
    _dirty_chrome = true;
    _dirty_present = true;
}

ViewTransform AsyncBrowserHost::view_transform() const {
    ViewTransform vt;
    vt.scroll_x = _scroll_x;
    vt.scroll_y = _scroll_y;
    vt.zoom = _zoom;
    vt.tile_scale = _tile_scale * _px_scale;
    vt.overscroll_x = _overscroll_x;
    vt.overscroll_y = _overscroll_y;
    vt.chrome_y = chrome_height();
    vt.layout_w = _active_snap ? _active_snap->layout_w : static_cast<float>(_w);
    vt.scroll_dir = _scroll_dir;
    vt.device_scale = _device_scale;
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
    c.gen = _last_scroll_request;
    c.fx = _scroll_x;
    c.fy = _scroll_y;
    c.fz = _zoom;
    enqueue(std::move(c));
    _last_scroll_sync_ms = now_monotonic_ms();
    _scroll_sync_pending = false;
}

void AsyncBrowserHost::paint_chrome_into(std::vector<DrawCmd>& dst) const {
    dst.clear();
    if (fills_window()) return;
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
    if (_box) _box->paint(dst, *_fonts, {0, ch, static_cast<float>(_w), std::max(0.0f, static_cast<float>(_h) - ch)});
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
                c.text = kHomePage;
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
            uint64_t g = user_gen();
            _local_loading = true;
            _local_progress = 0.08f;
            _last_progress_paint_ms = now_monotonic_ms();
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::Back; c.gen = g; enqueue(std::move(c));
            return true;
        }
        if (ev.x >= 42 && ev.x <= 70) {
            uint64_t g = user_gen();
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
                uint64_t g = user_gen();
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
                UiCmd c; c.kind = CmdKind::NewTab; c.text = kHomePage; enqueue(std::move(c));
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
    if (ev.key == KeyCode::F12 || (ev.primary() && ev.shift && ev.key == KeyCode::CharI)) {
        UiCmd c; c.kind = CmdKind::ToggleDevTools; enqueue(std::move(c));
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::CharT) {
        UiCmd c; c.kind = CmdKind::NewTab; c.text = kHomePage; enqueue(std::move(c));
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::CharW) {
        UiCmd c; c.kind = CmdKind::CloseTab; c.w = -1; enqueue(std::move(c));
        return true;
    }
    // Cmd/Ctrl+1..8 select that tab, 9 the last one
    if (const int digit = key_digit(ev.key); digit && ev.primary()) {
        const int ntabs = tab_count();
        const int index = digit == 9 ? ntabs - 1 : digit - 1;
        if (index < ntabs) {
            _cancel_gen.fetch_add(1, std::memory_order_acq_rel);
            UiCmd c; c.kind = CmdKind::SwitchTab; c.w = index; enqueue(std::move(c));
        }
        return true;
    }
    if (ev.ctrl && ev.key == KeyCode::Tab) {
        UiCmd c; c.kind = CmdKind::CycleTab; c.w = ev.shift ? 1 : 0; enqueue(std::move(c));
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::CharD) {
        UiCmd c; c.kind = CmdKind::ToggleBookmark; enqueue(std::move(c));
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::CharF) {
        _find_open = true;
        _find_focused = true;
        _url_focused = false;
        _autocomplete_items.clear();
        _dirty_chrome = _dirty_present = true;
        UiCmd c; c.kind = CmdKind::OpenFind; enqueue(std::move(c));
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::CharL) {
        leave_fullscreen();
        _address.select_all();
        _autocomplete_idx = -1;
        _url_focused = true;
        _find_focused = false;
        update_autocomplete();
        _dirty_chrome = true;
        _dirty_present = true;
        return true;
    }
    if (ev.key == KeyCode::F5 || (ev.primary() && ev.key == KeyCode::CharR)) {
        uint64_t g = user_gen();
        _local_loading = true;
        _local_progress = 0.08f;
        _last_progress_paint_ms = now_monotonic_ms();
        _dirty_chrome = _dirty_present = true;
        UiCmd c; c.kind = CmdKind::Reload; c.gen = g; enqueue(std::move(c));
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::Plus) {
        zoom_at(_target_zoom * 1.15f, static_cast<float>(_w) * 0.5f, static_cast<float>(_h) * 0.5f, true);
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::Minus) {
        zoom_at(_target_zoom / 1.15f, static_cast<float>(_w) * 0.5f, static_cast<float>(_h) * 0.5f, true);
        return true;
    }
    if (ev.primary() && ev.key == KeyCode::Zero) {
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
            _find_query.resize(previous_grapheme(_find_query, _find_query.size()));
            _dirty_chrome = _dirty_present = true;
            UiCmd c; c.kind = CmdKind::SetFindQuery; c.text = _find_query; enqueue(std::move(c));
            return true;
        }
        if (ev.primary() && ev.key == KeyCode::CharC) {
            PlatformWindow::set_clipboard_text(_find_query);
            return true;
        }
        if (ev.primary() && ev.key == KeyCode::CharV) {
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
            const bool chosen = _autocomplete_idx >= 0 && _autocomplete_idx < static_cast<int>(_autocomplete_items.size());
            const std::string target = chosen ? _autocomplete_items[static_cast<size_t>(_autocomplete_idx)].url : _address.text();
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            if (chosen || !trim_view(target).empty()) navigate(target, !chosen);
            return true;
        }
        if (ev.key == KeyCode::Escape) {
            _url_focused = false;
            _autocomplete_items.clear();
            _autocomplete_idx = -1;
            if (_active_snap && !_active_snap->url.empty()) _address.set(shown_address(_active_snap->url));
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
#ifdef __APPLE__
    if (ev.key == KeyCode::Up && ev.meta) {
        _target_scroll_y = 0.0f;
        _scroll_dir = -1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    if (ev.key == KeyCode::Down && ev.meta) {
        _target_scroll_y = _active_snap ? _active_snap->content_h : 0.0f;
        _scroll_dir = 1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
#endif
    if (ev.key == KeyCode::Home && ev.primary()) {
        _target_scroll_y = 0.0f;
        _scroll_dir = -1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    if (ev.key == KeyCode::End && ev.primary()) {
        _target_scroll_y = _active_snap ? _active_snap->content_h : 0.0f;
        _scroll_dir = 1;
        clamp_scroll();
        _dirty_present = true;
        _scroll_sync_pending = true;
        return true;
    }
    return false;
}

void AsyncBrowserHost::send_wheel(const InputEvent& ev, bool cancelable, std::shared_ptr<InputTicket> ticket) {
    UiCmd c;
    c.kind = CmdKind::Wheel;
    c.ev = ev;
    c.gen = _last_scroll_request;
    c.fx = _scroll_x;
    c.fy = _scroll_y;
    c.fz = _zoom;
    c.scrolled = !ticket;
    c.cancelable = cancelable;
    c.ticket = std::move(ticket);
    enqueue(std::move(c));
    _last_scroll_sync_ms = now_monotonic_ms();
    _scroll_sync_pending = false;
}

bool AsyncBrowserHost::container_takes(float x, float y, float dx, float dy) const {
    if (!_active_snap || !_active_snap->scrollable_regions) return false;
    return std::any_of(_active_snap->scrollable_regions->begin(), _active_snap->scrollable_regions->end(), [&](const ScrollableRegion& r) {
        return r.rect.contains(x, y) && ((r.keeps_y && dy != 0.0f) || (r.keeps_x && dx != 0.0f) || (r.can_y && ((dy > 0.0f && r.scroll_y < r.max_y - 0.5f) || (dy < 0.0f && r.scroll_y > 0.5f))) ||
                                         (r.can_x && ((dx > 0.0f && r.scroll_x < r.max_x - 0.5f) || (dx < 0.0f && r.scroll_x > 0.5f))));
    });
}

bool AsyncBrowserHost::container_takes_wheel(const InputEvent& ev) const {
    const float z = std::max(0.1f, _zoom);
    return !ev.ctrl && container_takes(_scroll_x + static_cast<float>(ev.x) / z, _scroll_y + (static_cast<float>(ev.y) - chrome_height()) / z,
                                       ev.wheel_dx(_zoom), ev.wheel_dy(_zoom));
}

void AsyncBrowserHost::scroll_by_wheel(const InputEvent& ev) {
    if (ev.ctrl) {
        const float factor = ev.wheel_zoom_factor();
        float fx = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fx : static_cast<float>(_w) * 0.5f;
        float fy = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fy : static_cast<float>(_h) * 0.5f;
        zoom_at(_zoom * factor, fx, fy, false);
        return;
    }
    const float dx = ev.wheel_dx(_zoom), dy = ev.wheel_dy(_zoom);
    _target_scroll_x += dx;
    _target_scroll_y += dy;
    if (dy > 0.0f) _scroll_dir = 1;
    else if (dy < 0.0f) _scroll_dir = -1;
    if (ev.wheel_precise) { // the fingers move the page, the trackpad brings its own momentum
        _scroll_x = _target_scroll_x;
        _scroll_y = _target_scroll_y;
    }
    clamp_scroll();
    _dirty_present = true;
    _scroll_sync_pending = true;
}

void AsyncBrowserHost::handle_wheel(const InputEvent& ev) {
    if (ev.y < static_cast<int>(chrome_height())) return scroll_by_wheel(ev);
    const int64_t now = now_monotonic_ms();
    if (now - _last_wheel_ms > _wheel_gap_ms || ev.ctrl != _wheel_ctrl) _wheel_flows = false;
    _last_wheel_ms = now;
    _wheel_ctrl = ev.ctrl;

    const bool busy = _late_wheel && _late_wheel->state.load(std::memory_order_acquire) != InputTicket::Late;
    const float z = std::max(0.1f, _zoom);
    const bool blocks = _active_snap && _active_snap->wheel_blocking &&
                        _active_snap->wheel_blocking->contains(_scroll_x + static_cast<float>(ev.x) / z,
                                                               _scroll_y + (static_cast<float>(ev.y) - chrome_height()) / z);
    // A scrollable rectangle may be covered by another element. Let the engine
    // hit-test it and return the wheel to the window if nothing there scrolls.
    const bool cancelable = (!_wheels.empty() && _wheels.back().cancelable) || (blocks && !_wheel_flows && !busy);
    if (!_wheels.empty() || cancelable || container_takes_wheel(ev)) {
        _wheels.push_back({std::make_shared<InputTicket>(), ev, now, cancelable});
        return send_wheel(ev, cancelable, _wheels.back().ticket);
    }
    send_wheel(ev, false, nullptr);
    scroll_by_wheel(ev);
}

// Scrolls for the answered events; a script that is too slow is not waited for any longer
void AsyncBrowserHost::settle_wheels() {
    while (!_wheels.empty()) {
        const WaitingWheel w = _wheels.front();
        uint8_t state = w.ticket->state.load(std::memory_order_acquire);
        if (state == InputTicket::Waiting) {
            // Only the engine can scroll a container
            const bool give_up = _wheel_flows || now_monotonic_ms() - w.since_ms >= _input_wait_ms;
            if (!give_up || container_takes_wheel(w.ev) || !w.ticket->take(InputTicket::TakenBack)) return;
            _late_wheel = w.ticket;
            state = InputTicket::Page;
        }
        if (state == InputTicket::Deciding) return;
        if (w.cancelable) _wheel_flows = state != InputTicket::Stopped;
        if (state == InputTicket::Page) scroll_by_wheel(w.ev);
        _wheels.pop_front();
    }
}

void AsyncBrowserHost::send_touch(const InputEvent& ev, bool panning, std::shared_ptr<InputTicket> ticket, bool tap) {
    UiCmd c;
    c.kind = CmdKind::Touch;
    c.ev = ev;
    c.gen = _last_scroll_request;
    c.fx = _scroll_x;
    c.fy = _scroll_y;
    c.fz = _zoom;
    c.scrolled = panning;
    c.cancelable = !panning && ev.type != EventType::TouchCancel && (_gesture != Gesture::Flows || ev.type == EventType::TouchUp);
    c.ticket = std::move(ticket);
    c.tap = tap;
    enqueue(std::move(c));
    _last_scroll_sync_ms = now_monotonic_ms();
    _scroll_sync_pending = false;
}

// Tells the scripts; as long as they may stop the gesture their answer is waited for
void AsyncBrowserHost::wait_for_touch(const InputEvent& ev, bool dragging) {
    std::shared_ptr<InputTicket> ticket;
    if (_gesture == Gesture::Undecided) {
        ticket = std::make_shared<InputTicket>();
        _waiting_touches.push_back({ticket, dragging, now_monotonic_ms()});
    }
    send_touch(ev, _gesture == Gesture::Flows && dragging, std::move(ticket));
}

void AsyncBrowserHost::pan_by(float dx, float dy) {
    if (dy > 0.5f) _scroll_dir = 1;
    else if (dy < -0.5f) _scroll_dir = -1;
    _pan_in_container = container_takes(_pan_x, _pan_y, dx, dy);
    if (_pan_in_container) {
        UiCmd c;
        c.kind = CmdKind::Pan;
        c.fx = dx;
        c.fy = dy;
        return enqueue(std::move(c));
    }
    _scroll_x += dx;
    _scroll_y += dy;
    clamp_scroll(true);
    _dirty_present = true;
    _scroll_sync_pending = true;
}

// Ends the waiting when a script has answered for the first move that scrolls, stopped the gesture or is too slow
void AsyncBrowserHost::settle_touches() {
    while (_gesture == Gesture::Undecided && !_waiting_touches.empty()) {
        const WaitingTouch& w = _waiting_touches.front();
        const uint8_t state = w.ticket->state.load(std::memory_order_acquire);
        if (state == InputTicket::Stopped) {
            _gesture = Gesture::Stopped;
        } else if (state == InputTicket::Page) {
            if (w.decides) _gesture = Gesture::Flows;
            _waiting_touches.pop_front();
        } else {
            if (now_monotonic_ms() - w.since_ms < _input_wait_ms || !w.ticket->take(InputTicket::TakenBack)) return;
            for (const WaitingTouch& other : _waiting_touches) other.ticket->take(InputTicket::TakenBack);
            _late_touch = _waiting_touches.back().ticket;
            _gesture = Gesture::Flows;
        }
    }
    if (_gesture == Gesture::Undecided) return;
    _waiting_touches.clear();
    const float x = std::exchange(_held_x, 0.0f), y = std::exchange(_held_y, 0.0f);
    const bool zoom = std::exchange(_held_zoom, false);
    if (_gesture == Gesture::Stopped) _vel_x = _vel_y = 0.0f;
    else if (zoom) zoom_by_double_tap();
    else if (x != 0.0f || y != 0.0f) pan_by(x, y);
}

void AsyncBrowserHost::zoom_by_double_tap() {
    const float target = (std::fabs(_zoom - _base_zoom) < 0.15f) ? std::min(_zoom_max, _base_zoom * 2.0f) : _base_zoom;
    zoom_at(target, _last_tap_x, _last_tap_y, true);
}

void AsyncBrowserHost::handle_touch_down(const InputEvent& ev) {
    ActiveTouch t;
    t.id = ev.finger_id;
    t.start_x = t.cur_x = t.prev_x = ev.fx;
    t.start_y = t.cur_y = t.prev_y = ev.fy;
    t.start_ms = t.last_ms = ev.timestamp_ms;
    t.on_page = ev.fy >= chrome_height();
    _touches.push_back(t);
    _vel_x = _vel_y = 0.0f;
    _zoom_animating = false;
    if (_touches.size() == 1) {
        const float z = std::max(0.1f, _zoom);
        _pan_x = _scroll_x + ev.fx / z;
        _pan_y = _scroll_y + (ev.fy - chrome_height()) / z;
        _pan_in_container = false;
        _held_x = _held_y = 0.0f;
        _held_zoom = false;
        _waiting_touches.clear();
        const bool busy = _late_touch && _late_touch->state.load(std::memory_order_acquire) != InputTicket::Late;
        const bool blocks = t.on_page && _active_snap && _active_snap->touch_blocking && _active_snap->touch_blocking->contains(_pan_x, _pan_y);
        _gesture = blocks && !busy ? Gesture::Undecided : Gesture::Flows;
    }
    if (t.on_page) wait_for_touch(ev, false);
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

    const bool dragging = _touch_dragging || _touches.size() >= 2 || std::hypot(cur->cur_x - cur->start_x, cur->cur_y - cur->start_y) > 8.0f;
    if (cur->on_page) wait_for_touch(ev, dragging);
    if (_gesture == Gesture::Stopped) return;

    if (_touches.size() >= 2 && _user_scalable) {
        if (_gesture != Gesture::Flows) return; // the first pinch after the answer has it all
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
        if (_gesture == Gesture::Flows) {
            pan_by(-dx / z, -dy / z);
        } else {
            _held_x -= dx / z;
            _held_y -= dy / z;
        }
        float dt_s = std::max(0.004f, static_cast<float>(dt_ms) * 0.001f);
        _vel_x = _vel_x * 0.4f + (-dx / z / dt_s) * 0.6f;
        _vel_y = _vel_y * 0.4f + (-dy / z / dt_s) * 0.6f;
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
    if (!found) return;
    const uint64_t since_tap = (ev.timestamp_ms > _last_tap_ms) ? (ev.timestamp_ms - _last_tap_ms) : 9999;
    const bool tap = !cancelled && _touches.empty() && !_touch_dragging && !_pinch_active && ended.on_page && ended.cur_y >= chrome_height();
    const bool double_tap = tap && _user_scalable && since_tap < 300 && std::hypot(ended.cur_x - _last_tap_x, ended.cur_y - _last_tap_y) < 36.0f;
    if (double_tap && _gesture == Gesture::Undecided) wait_for_touch(ev, true); // the last event decides about the zoom
    else if (ended.on_page) send_touch(ev, _gesture == Gesture::Flows && (_touch_dragging || _pinch_active), nullptr, tap && !double_tap);
    if (_touches.size() < 2 && _pinch_active) {
        _pinch_active = false;
        float settled = std::clamp(_zoom, 0.25f, 3.0f);
        if (std::fabs(settled - _tile_scale) > 0.06f) _tile_scale = settled;
        _dirty_present = true;
    }
    if (_touches.empty()) {
        if (tap) {
            _last_tap_ms = double_tap ? 0 : ev.timestamp_ms;
            _last_tap_x = ended.cur_x;
            _last_tap_y = ended.cur_y;
            _held_zoom = double_tap && _gesture == Gesture::Undecided;
            if (double_tap && _gesture == Gesture::Flows) zoom_by_double_tap();
        } else if (!cancelled && !_touch_dragging && ended.cur_y < chrome_height()) {
            InputEvent click_ev;
            click_ev.type = EventType::MouseDown;
            click_ev.x = static_cast<int>(ended.cur_x);
            click_ev.y = static_cast<int>(ended.cur_y);
            handle_chrome_mousedown(click_ev);
        }
        if (_gesture == Gesture::Undecided && !_touch_dragging && !_held_zoom) _waiting_touches.clear();
        if (cancelled || _gesture == Gesture::Stopped) _vel_x = _vel_y = 0.0f;
        _touch_dragging = false;
    }
}

bool AsyncBrowserHost::handle_event(const InputEvent& ev) {
    if (dialog_takes(ev)) return true;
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
    case EventType::Quit: {
        if (_closing_since) return false; // the user insists
        if (_box) answer_dialog({});
        if (_local_loading) stop_load();
        _close.store(CloseWaits, std::memory_order_release);
        _closing_since = now_monotonic_ms();
        UiCmd c;
        c.kind = CmdKind::CloseWindow;
        enqueue(std::move(c));
        break;
    }
    case EventType::Resize: {
        _w = std::max(1, ev.x);
        _h = std::max(1, ev.y);
        resize_framebuffer();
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
        handle_wheel(ev);
        break;
    case EventType::PinchZoom:
        if (_touches.size() < 2 && _user_scalable && ev.pinch_scale > 0.05f) { // tracked fingers zoom by themselves
            float fx = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fx : static_cast<float>(_w) * 0.5f;
            float fy = (ev.fx > 0.0f || ev.fy > 0.0f) ? ev.fy : static_cast<float>(_h) * 0.5f;
            zoom_at(_zoom * ev.pinch_scale, fx, fy, false);
        }
        break;
    case EventType::SmartZoom:
        if (_user_scalable && ev.fy >= chrome_height()) {
            _last_tap_x = ev.fx;
            _last_tap_y = ev.fy;
            zoom_by_double_tap();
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
#ifdef __APPLE__
        // As in Safari, closing the last tab closes the window
        if (ev.primary() && ev.key == KeyCode::CharW && tab_count() <= 1) return false;
#endif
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
    sync_dialog();
    if (_box && _box->tick(std::clamp(dt_sec, 0.001f, 0.05f))) _dirty_chrome = _dirty_present = true;
    if (_close.load(std::memory_order_acquire) == CloseRefused) _closing_since = 0;
    settle_wheels();
    settle_touches();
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

    const bool fling = _touches.empty() && _gesture == Gesture::Flows && std::hypot(_vel_x, _vel_y) >= 12.0f;
    if (fling && _pan_in_container) {
        const float friction = std::exp(-dt * 4.5f);
        if (container_takes(_pan_x, _pan_y, _vel_x, _vel_y)) {
            pan_by(_vel_x * dt, _vel_y * dt);
            _vel_x *= friction;
            _vel_y *= friction;
        } else {
            _vel_x = _vel_y = 0.0f;
        }
    } else if (fling) {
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
        // The scale the compositor paints tiles at: Metal sets the pixel scale, the software path the device scale
        const float raster_scale = _tile_scale * _px_scale * _device_scale;
        const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * raster_scale)));
        _did_idle_prerender = _tiles.prerender_one_overscan(
            *_active_page_dl, *_fonts, tile_w, _scroll_y,
            page_h / std::max(0.1f, _zoom), _scroll_dir, raster_scale);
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
    if (_scroll_sync_pending || !_wheels.empty() || !_waiting_touches.empty() || _address.scrolling_selection() || (_box && _box->selecting())) return 16;
    if (_local_loading) return 66;
    return 250;
}

void AsyncBrowserHost::render_gl(GlRenderer& gl) {
    _on_gpu.store(true, std::memory_order_relaxed);
    if (_dirty_chrome || _chrome_cmds.empty()) {
        paint_chrome_into(_chrome_cmds);
        _dirty_chrome = false;
    }
    const DisplayList& page_dl = _active_page_dl ? *_active_page_dl : _empty_dl;
    gl.render_tiled(_tiles, page_dl, *_fonts, view_transform(), _w, _h, &_chrome_cmds);
    _dirty_present = false;
}

#ifdef BRWSR_HAS_METAL
void AsyncBrowserHost::render_metal(MetalRenderer& metal) {
    _on_gpu.store(true, std::memory_order_relaxed);
    if (_dirty_chrome || _chrome_cmds.empty()) {
        paint_chrome_into(_chrome_cmds);
        _dirty_chrome = false;
    }
    const DisplayList& page_dl = _active_page_dl ? *_active_page_dl : _empty_dl;
    metal.render_tiled(_tiles, page_dl, *_fonts, view_transform(), _w, _h, &_chrome_cmds);
    _dirty_present = false;
}
#endif

void AsyncBrowserHost::set_pixel_scale(float scale) {
    scale = std::clamp(scale, 1.0f, 4.0f);
    if (scale == _px_scale) return;
    _px_scale = scale;
    _dirty_present = true;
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

void AsyncBrowserHost::leave_fullscreen() {
    if (!fills_window()) return;
    UiCmd c;
    c.kind = CmdKind::LeaveFullscreen;
    enqueue(std::move(c));
}

std::string AsyncBrowserHost::window_title() const {
    if (_active_snap && !_active_snap->title.empty()) return _active_snap->title;
    return BRWSR_NAME;
}

} // namespace brwsr
