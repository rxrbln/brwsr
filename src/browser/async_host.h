// Multi-threaded interactive browser host: Main-Thread GUI/Compositor + Background Engine Thread
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "browser/address_bar.h"

#include "browser/browser.h"
#include "browser/dialog.h"
#include "gfx/font.h"
#include "gfx/gl_renderer.h"
#ifdef BRWSR_HAS_METAL
#include "gfx/metal_renderer.h"
#endif
#include "gfx/sw_raster.h"
#include "gfx/tile_cache.h"
#include "platform/platform.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace brwsr {

// What the window shows around the page and how the view may move. It can change without a new display
// list, so the engine compares it after every tick. Lists are shared until their content changes.
struct WindowState {
    float content_w = 0.0f;
    float content_h = 0.0f;
    float layout_w = 1280.0f;
    float layout_h = 800.0f;
    float base_zoom = 1.0f;
    float zoom_min = 0.25f;
    float zoom_max = 5.0f;
    bool  user_scalable = true;
    std::string title;
    std::string cursor = "default";
    bool  fills_window = false; // full screen: no toolbar
    std::string url;
    bool  can_back = false;
    bool  can_forward = false;
    std::shared_ptr<const std::vector<std::string>> tab_titles;
    int   active_tab = 0;
    bool  is_bookmarked = false;
    bool  find_open = false;
    std::string find_query;
    size_t find_matches = 0;
    int   find_active = -1;
    uint64_t scroll_requests = 0;
    std::shared_ptr<const std::vector<BookmarkEntry>> bookmarks;
    std::shared_ptr<const std::vector<HistoryEntry>> recent_history;
    std::shared_ptr<const BlockingRegions> wheel_blocking, touch_blocking;

    bool operator==(const WindowState&) const = default;
};

// Immutable snapshot published from the Engine Thread to the Main GUI/Compositor Thread.
struct FrameSnapshot : WindowState {
    std::shared_ptr<const DisplayList> dl;
    bool  loading = false;
    float load_progress = 0.0f;
    uint64_t nav_gen = 0;
    uint32_t page = 0; // another one is another tab, with a view of its own
    bool  has_overlay = false;
    std::shared_ptr<const std::vector<DrawCmd>> overlay_cmds;
    std::shared_ptr<const std::vector<ScrollableRegion>> scrollable_regions;
    bool  restore_view = false;
    bool  scroll_smooth = false; // the last request of a script: the window goes there step by step
    float view_scroll_x = 0.0f;
    float view_scroll_y = 0.0f;
    float view_zoom = 1.0f;
};

// Decouples interactive OS input, 120 FPS smooth scrolling/pinch-zoom, top chrome & URL bar
// editing, and GPU/SW tile compositing (Main Thread) from networking, HTML/CSS/Layout,
// rivr JS execution, and image/media decoding (Background Engine Thread + Worker Pools).
class AsyncBrowserHost {
public:
    AsyncBrowserHost(int width, int height, DeviceProfile profile = DeviceProfile::Desktop);
    ~AsyncBrowserHost();

    AsyncBrowserHost(const AsyncBrowserHost&) = delete;
    AsyncBrowserHost& operator=(const AsyncBrowserHost&) = delete;

    void set_dpr(float dpr);
    // Framebuffer px per window px: events and layout stay in window px, frames are rendered this much finer
    void set_device_scale(float scale);
    float device_scale() const { return _device_scale; }
    void set_initial_zoom(float zoom);
    // A pause this long ends a wheel gesture; the longest wait for a script that may stop it or a touch
    void set_input_timing(int64_t gesture_gap_ms, int64_t max_wait_ms) { _wheel_gap_ms = gesture_gap_ms; _input_wait_ms = max_wait_ms; }
    void navigate(std::string_view url, bool typed = false); // typed: as text of the address bar
    void stop_load();

    // Main-thread interactive loop entry points (non-blocking, sub-millisecond).
    bool handle_event(const InputEvent& ev);
    bool tick_compositor(bool allow_idle_prerender = true, float dt_sec = 1.0f / 60.0f);
    int  idle_wait_ms() const;
    void render_gl(GlRenderer& gl);
#ifdef BRWSR_HAS_METAL
    void render_metal(MetalRenderer& metal);
#endif
    void render_software();
    // Device pixels per window unit: tiles are rasterized this much finer.
    void set_pixel_scale(float scale);
    const SoftwareRenderer& software_renderer() const { return _sw; }
    std::string window_title() const;
    bool fills_window() const { return _active_snap && _active_snap->fills_window; }
    void leave_fullscreen();
    std::string cursor() const { return _active_snap ? _active_snap->cursor : "default"; }
    float scroll_y() const { return _scroll_y; }
    float zoom_scale() const { return _zoom; }
    uint64_t published_snapshots() const { return _n_published.load(std::memory_order_acquire); }
    std::shared_ptr<const FrameSnapshot> latest_snapshot() const;

    bool asks() const { return _box != nullptr; } // a dialog of the page is open
    bool closing() const { return _closing_since != 0; }
    bool closed() const; // the page was left, after the user wanted to close the window

    void shutdown();

private:
    enum class CmdKind : uint8_t {
        Navigate,
        Back,
        Forward,
        Reload,
        Stop,
        Resize,
        ScrollSync,
        SetDpr,
        SetZoom,
        ForwardEvent,
        Wheel,
        Touch,
        Pan,
        NewTab,
        CloseTab,
        SwitchTab,
        CycleTab,
        ToggleBookmark,
        OpenFind,
        LeaveFullscreen,
        CloseFind,
        SetFindQuery,
        FindNext,
        ToggleDevTools,
        CloseWindow,
    };
    // Who scrolls for a wheel or touch event that a script may stop. The window takes it back when the script is slow.
    struct InputTicket {
        enum State : uint8_t { Waiting, Deciding, Stopped, Container, Page, TakenBack, Late };
        std::atomic<uint8_t> state{Waiting};
        bool take(State to) {
            uint8_t expected = Waiting;
            return state.compare_exchange_strong(expected, to, std::memory_order_acq_rel);
        }
    };
    struct WaitingWheel {
        std::shared_ptr<InputTicket> ticket;
        InputEvent ev;
        int64_t since_ms = 0;
        bool cancelable = false;
    };
    struct WaitingTouch {
        std::shared_ptr<InputTicket> ticket;
        bool    decides = false; // the first move that scrolls
        int64_t since_ms = 0;
    };
    // Of the first finger on the page: may the browser scroll and zoom?
    enum class Gesture : uint8_t { Undecided, Flows, Stopped };
    struct UiCmd {
        CmdKind    kind = CmdKind::ForwardEvent;
        std::string text;
        int        w = 0, h = 0;
        float      fx = 0.0f, fy = 0.0f, fz = 1.0f;
        uint64_t   gen = 0;
        uint64_t   turn = 0; // _tab_turn
        bool       typed = false; // Navigate: text is what stood in the address bar
        InputEvent ev;
        std::shared_ptr<InputTicket> ticket; // Wheel, Touch: null if nobody waits
        bool       scrolled = false;         // Wheel, Touch: the window did it already, only scripts want to know
        bool       cancelable = false;       // Wheel, Touch
        bool       tap = false;              // Touch: a click follows, unless a script stops it
    };
    struct ActiveTouch {
        int64_t  id = 0;
        float    start_x = 0.0f, start_y = 0.0f;
        float    cur_x = 0.0f, cur_y = 0.0f;
        float    prev_x = 0.0f, prev_y = 0.0f;
        uint64_t start_ms = 0;
        uint64_t last_ms = 0;
        bool     on_page = false;
    };

    struct EngineSnapCache {
        WindowState published;
        std::shared_ptr<const std::vector<DrawCmd>>       overlay_cmds;
        std::shared_ptr<const std::vector<DrawCmd>>       empty_overlay;
        std::vector<DrawCmd> scratch_overlay;
    };

    // A dialog of a page: the engine waits for the answer, unless the user goes on with something else
    struct Asking {
        Dialog dialog;
        DialogAnswer answer;
        bool answered = false;
    };
    DialogAnswer ask_user(const Dialog& dialog, uint64_t nav_gen); // on the engine thread
    void sync_dialog();
    void answer_dialog(DialogAnswer answer);
    bool dialog_takes(const InputEvent& ev);

    void engine_loop();
    // The state now; reuses the lists of `last` that did not change
    static WindowState window_state(const Browser& browser, const WindowState& last);
    void publish(std::shared_ptr<const FrameSnapshot> snap);
    void publish_snapshot(Browser& browser, EngineSnapCache& cache, bool loading, float progress, uint64_t nav_gen);
    static bool changes_tab(const UiCmd& cmd);
    uint64_t user_gen();
    uint64_t engine_gen();
    bool take_gen(const UiCmd& cmd, uint64_t& active);
    void enqueue(UiCmd cmd);
    void sync_snapshot_on_main();
    void clamp_scroll(bool allow_overscroll = false);
    bool show_tab_bar() const;
    float tab_bar_height() const;
    float toolbar_height() const;
    float find_bar_height() const;
    float chrome_height() const;
    void update_autocomplete();
    ViewTransform view_transform() const;
    void paint_chrome_into(std::vector<DrawCmd>& dst) const;
    void zoom_at(float new_scale, float focal_screen_x, float focal_screen_y, bool smooth);
    void send_scroll_sync();
    bool handle_chrome_mousedown(const InputEvent& ev);
    bool handle_chrome_key(const InputEvent& ev);
    void handle_wheel(const InputEvent& ev);
    void settle_wheels();
    void send_wheel(const InputEvent& ev, bool cancelable, std::shared_ptr<InputTicket> ticket);
    bool container_takes_wheel(const InputEvent& ev) const;
    bool container_takes(float x, float y, float dx, float dy) const;
    void send_touch(const InputEvent& ev, bool panning, std::shared_ptr<InputTicket> ticket, bool tap = false);
    void wait_for_touch(const InputEvent& ev, bool dragging);
    void settle_touches();
    void zoom_by_double_tap();
    void pan_by(float dx, float dy);
    void scroll_by_wheel(const InputEvent& ev);
    void handle_touch_down(const InputEvent& ev);
    void handle_touch_move(const InputEvent& ev);
    void handle_touch_up(const InputEvent& ev, bool cancelled);
    void resize_framebuffer();
    int  tab_count() const;

    // Compositor / Main-Thread-only state (never touched by Engine Thread)
    int           _w = 1280, _h = 800;
    float         _device_scale = 1.0f;
    DeviceProfile _profile = DeviceProfile::Desktop;
    std::shared_ptr<FontEngine> _fonts = std::make_shared<FontEngine>();
    TileCache     _tiles;
    SoftwareRenderer _sw;
    std::shared_ptr<const FrameSnapshot> _active_snap;
    std::shared_ptr<const DisplayList>   _active_page_dl;
    DisplayList                          _empty_dl;
    std::vector<DrawCmd>                 _chrome_cmds;
    uint64_t      _last_dl_gen = 0;
    uint64_t      _last_nav_gen = 0;
    uint32_t      _last_page = 0;
    uint64_t      _last_scroll_request = 0;

    float _scroll_x = 0.0f, _target_scroll_x = 0.0f;
    float _scroll_y = 0.0f, _target_scroll_y = 0.0f;
    float _vel_x = 0.0f, _vel_y = 0.0f;
    float _overscroll_x = 0.0f, _overscroll_y = 0.0f;
    int   _scroll_dir = 1;
    float _base_zoom = 1.0f;
    float _zoom = 1.0f, _target_zoom = 1.0f;
    float _tile_scale = 1.0f;
    float _px_scale = 1.0f;
    float _zoom_min = 0.25f, _zoom_max = 5.0f;
    bool  _user_scalable = true;
    float _zoom_anchor_x = 0.0f, _zoom_anchor_y = 0.0f;
    float _zoom_anchor_doc_x = 0.0f, _zoom_anchor_doc_y = 0.0f;
    bool  _zoom_animating = false;

    bool        _url_focused = false;
    AddressBar  _address;
    bool        _find_open = false;
    bool        _find_focused = false;
    std::string _find_query;
    std::vector<AutocompleteItem> _autocomplete_items;
    int         _autocomplete_idx = -1;
    bool        _local_loading = false;
    float       _local_progress = 0.0f;
    int64_t     _last_progress_paint_ms = 0;
    bool        _dirty_chrome = true;
    bool        _dirty_present = true;
    bool        _did_idle_prerender = false;
    bool        _pointer_captured_by_page = false;
    int64_t     _last_scroll_sync_ms = 0;
    bool        _scroll_sync_pending = false;

    std::deque<WaitingWheel>     _wheels;     // in order, until the engine answers
    std::shared_ptr<InputTicket> _late_wheel; // taken back, the engine is still busy with it
    bool     _wheel_flows = false; // the scripts let this gesture scroll: no more waiting
    bool     _wheel_ctrl = false;
    int64_t  _last_wheel_ms = 0;
    int64_t  _wheel_gap_ms = 500, _input_wait_ms = 200;

    std::deque<WaitingTouch>     _waiting_touches;
    std::shared_ptr<InputTicket> _late_touch;
    Gesture  _gesture = Gesture::Flows;
    float    _held_x = 0.0f, _held_y = 0.0f; // moved while waiting
    bool     _held_zoom = false;             // a double tap while waiting
    float    _pan_x = 0.0f, _pan_y = 0.0f;   // where the gesture began, on the page
    bool     _pan_in_container = false;

    std::shared_ptr<Asking>    _shown_asking;
    std::unique_ptr<DialogBox> _box;
    int64_t  _closing_since = 0; // 0: nobody closes the window

    std::vector<ActiveTouch> _touches;
    bool     _touch_dragging = false;
    bool     _pinch_active = false;
    float    _pinch_prev_dist = 0.0f;
    float    _pinch_prev_mid_x = 0.0f, _pinch_prev_mid_y = 0.0f;
    uint64_t _last_tap_ms = 0;
    float    _last_tap_x = 0.0f, _last_tap_y = 0.0f;

    // Cross-thread synchronization
    mutable std::mutex                   _snap_mu;
    std::shared_ptr<const FrameSnapshot> _published_snap;
    std::atomic<uint64_t>                _n_published{0};

    std::mutex              _cmd_mu;
    std::condition_variable _cmd_cv;
    std::deque<UiCmd>       _cmds;
    std::shared_ptr<Asking> _asking; // with _cmd_mu
    enum Close : uint8_t { CloseWaits, CloseAgreed, CloseRefused };
    std::atomic<uint8_t>    _close{CloseWaits};
    std::atomic<bool>       _async_wakeup{false};
    std::atomic<bool>       _on_gpu{false}; // render_gl() or render_metal() draws the window
    std::atomic<uint64_t>   _cancel_gen{0}; // a load with an older number ends
    std::atomic<uint64_t>   _quit_gen{0};
    uint64_t                _last_gen = 0, _user_gen = 0; // under _cmd_mu, and the second one is changed by the window alone
    uint64_t                _tab_turn = 0, _user_turn = 0; // tab commands so far; those at the time of _user_gen
    std::atomic<int>        _tab_commands{0}; // that wait for the engine
    std::atomic<bool>       _quit{false};
    std::thread             _engine_thread;
};

} // namespace brwsr
