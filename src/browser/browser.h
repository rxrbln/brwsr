// Browser engine shell: navigation, chrome UI, resource loading, layout, and JS orchestration
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/gl_renderer.h"
#include "gfx/image.h"
#include "gfx/sw_raster.h"
#include "gfx/tile_cache.h"
#include "html/dom.h"
#include "js/js_engine.h"
#include "layout/layout.h"
#include "media/live_stream.h"
#include "media/player.h"
#include "net/http.h"
#include "platform/platform.h"

#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace brwsr {

enum class DeviceProfile : uint8_t {
    Desktop = 0,
    Mobile,
    Tablet,
};

struct ViewportMeta {
    bool  present = false;
    bool  width_device = false;
    float width = 0.0f;          // explicit CSS px width (0 = unspecified)
    float initial_scale = 0.0f;  // 0 = unspecified
    float min_scale = 0.25f;
    float max_scale = 5.0f;
    bool  user_scalable = true;
};

ViewportMeta parse_viewport_meta(std::string_view content);

class Browser {
public:
    static constexpr float kChromeHeight = 44.0f;
    static constexpr float kTouchChromeHeight = 48.0f;

    Browser(int width = 1280, int height = 800, bool headless = false,
            DeviceProfile profile = DeviceProfile::Desktop);

    void set_device_profile(DeviceProfile profile);
    DeviceProfile device_profile() const { return _profile; }
    bool is_touch_device() const { return _profile != DeviceProfile::Desktop; }
    void set_dpr(float dpr);
    float dpr() const { return _dpr; }
    float chrome_height() const { return _headless ? 0.0f : (is_touch_device() ? kTouchChromeHeight : kChromeHeight); }
    MediaEnv media_env() const;

    bool navigate(std::string_view url_str, bool push_history = true);
    bool load_html(std::string_view html, const Url& base_url);
    void go_back();
    void go_forward();
    void reload();

    void resize(int width, int height);
    bool handle_event(const InputEvent& ev);
    void update();

    // Advances smooth scroll easing, kinetic touch fling, rubber-band overscroll bounce,
    // zoom animation, JS timers, and optional idle overscan tile pre-rendering.
    // Returns true if a frame redraw/present is needed.
    bool tick_frame(bool allow_idle_prerender = true, float dt_sec = 1.0f / 60.0f);
    bool needs_redraw() const;

    void set_scroll_x(float x);
    void set_scroll_y(float y);
    void scroll_by(float dy, bool smooth = true);
    void scroll_by_2d(float dx, float dy, bool smooth = true);
    void set_zoom(float scale, bool smooth = false);
    void zoom_at(float new_scale, float focal_screen_x, float focal_screen_y, bool smooth = false);
    void reset_zoom(bool smooth = true);

    float scroll_x() const { return _scroll_x; }
    float scroll_y() const { return _scroll_y; }
    float target_scroll_y() const { return _target_scroll_y; }
    float zoom_scale() const { return _zoom; }
    float target_zoom_scale() const { return _target_zoom; }
    float layout_width() const { return _layout_w; }
    float layout_height() const { return _layout_h; }
    float overscroll_x() const { return _overscroll_x; }
    float overscroll_y() const { return _overscroll_y; }
    const ViewportMeta& viewport_meta() const { return _viewport_meta; }
    ViewTransform view_transform() const;

    void render_software();
    void render_gl(GlRenderer& gl);

    using ProgressCallback = std::function<void(float progress, bool has_content)>;
    using BeginNavigationCallback = std::function<void(std::string_view url)>;
    using CancelCheck = std::function<bool()>;
    void set_progress_callback(ProgressCallback cb) { _on_progress = std::move(cb); }
    void set_begin_navigation_callback(BeginNavigationCallback cb) { _on_begin_navigation = std::move(cb); }
    void set_cancel_check(CancelCheck cb) { _is_cancelled = std::move(cb); }
    bool has_pending_navigation() const { return _pending_nav.kind != PendingNavigation::Kind::None; }
    bool flush_pending_navigation();
    bool can_go_back() const { return _history_idx > 0; }
    bool can_go_forward() const { return _history_idx + 1 < static_cast<int>(_history.size()); }
    float content_width() const { return _content_w; }
    float content_height() const { return _content_h; }
    float base_zoom() const { return _base_zoom; }
    float zoom_min() const { return _zoom_min; }
    float zoom_max() const { return _zoom_max; }
    bool user_scalable() const { return _user_scalable; }
    void sync_scroll_from_compositor(float sx, float sy, float zoom);
    void copy_page_display_list(DisplayList& out) const;
    std::shared_ptr<const DisplayList> page_display_list_snapshot() const { return _page_dl_snap; }

    const DisplayList& display_list() const { return _dl; }
    const SoftwareRenderer& software_renderer() const { return _sw; }
    const TileCache& tile_cache() const { return _tiles; }
    const Document* document() const { return _doc.get(); }
    const LayoutBox* layout_root() const { return _layout.get(); }
    Node* focused_node() const { return _doc ? _doc->focused_node : nullptr; }
    Node* open_select_node() const { return _open_select; }
    const Url& current_url() const { return _current_url; }
    JsEngine& js_engine() { return _js; }
    BrowserMediaSession& media_session() { return _media_session; }
    void click_at(int mx, int my) { handle_click(mx, my); }
    std::string window_title() const;

private:
    struct ActiveTouch {
        int64_t  id = 0;
        float    start_x = 0.0f, start_y = 0.0f;
        float    cur_x = 0.0f, cur_y = 0.0f;
        float    prev_x = 0.0f, prev_y = 0.0f;
        uint64_t start_ms = 0;
        uint64_t last_ms = 0;
    };

    void apply_device_user_agent();
    void update_viewport_metrics();
    void sync_js_visual_viewport();
    void screen_to_doc(float sx, float sy, float& doc_x, float& doc_y) const;
    void collect_resources(Node* node);
    bool sync_stylesheets();
    void load_web_fonts();
    void load_iframes(bool allow_remote = true);
    void render_dirty_iframes();
    void collect_visible_images();
    bool drain_async_fetches();
    void run_scripts(Node* node);
    int64_t initial_load_elapsed_ms() const;
    int64_t initial_load_remaining_ms() const;
    void paint_chrome(DisplayList& dl);
    void paint_select_popup(DisplayList& dl);
    bool tick_css_animations(float dt_sec);
    bool tick_media_players(float dt_sec);
    MediaElementPlayer* ensure_media_player(Node* node);
    void load_media_element(Node* node, std::string_view override_src = {});
    void collect_media_elements();
    void clamp_scroll(bool allow_overscroll = false);
    void focus_node(Node* target);
    void clear_active_state();
    void set_active_state(Node* node);
    DomPointerEvent make_pointer_event(float sx, float sy, float dx, float dy, int button,
                                       uint32_t buttons, int64_t pid, const char* ptype,
                                       bool ctrl, bool shift, bool alt, bool meta,
                                       int detail, Node* related) const;
    DomKeyboardEvent make_keyboard_event(const InputEvent& ev) const;
    void update_hover(int mx, int my, const InputEvent* src_ev = nullptr);
    void handle_mouse_down(const InputEvent& ev);
    void handle_mouse_up(const InputEvent& ev);
    void handle_click(int mx, int my);
    void activate_element(Node* hit, const InputEvent& ev, float dx, float dy);
    void handle_key_event(const InputEvent& ev, bool is_down);
    void handle_text_input(const InputEvent& ev);
    void cycle_focus(bool backwards);
    void submit_form(Node* form, Node* submitter, bool fire_event, bool defer = false);
    void reset_form(Node* form);
    void position_caret_at(Node* node, float doc_x, float doc_y);
    bool select_popup_rect(Rect& out_rect, std::vector<Node*>& out_opts) const;
    void handle_touch_down(const InputEvent& ev);
    void handle_touch_move(const InputEvent& ev);
    void handle_touch_up(const InputEvent& ev, bool cancelled);

    int  _w = 1280, _h = 800;
    bool _headless = false;
    bool _in_layout_query = false;
    int64_t _last_layout_flush_ms = 0;
    DeviceProfile _profile = DeviceProfile::Desktop;
    float _dpr = 1.0f;
    ViewportMeta _viewport_meta;
    float _layout_w = 1280.0f, _layout_h = 800.0f;
    float _base_zoom = 1.0f;
    float _zoom = 1.0f, _target_zoom = 1.0f;
    float _tile_scale = 1.0f;
    float _zoom_min = 0.25f, _zoom_max = 5.0f;
    bool  _user_scalable = true;
    float _zoom_anchor_x = 0.0f, _zoom_anchor_y = 0.0f;
    float _zoom_anchor_doc_x = 0.0f, _zoom_anchor_doc_y = 0.0f;
    bool  _zoom_animating = false;

    HttpClient _http;
    FontEngine _fonts;
    JsEngine   _js;
    PlatformAudio _audio;
    SoftwareRenderer _sw;
    TileCache  _tiles;
    std::unordered_map<uint32_t, std::unique_ptr<MediaElementPlayer>> _media_players;
    BrowserMediaSession _media_session;
    std::unordered_map<uint32_t, std::string> _attached_streams;
    struct IframeState {
        std::string loaded_key;
        Url url;
        int width = 300;
        int height = 150;
        std::vector<Stylesheet> sheets;
        std::shared_ptr<Document> doc_keepalive;
        std::unique_ptr<LayoutBox> layout;
        std::unordered_set<uint32_t> executed_scripts;
    };
    std::unordered_map<uint32_t, IframeState> _iframes;

    Url _current_url;
    std::vector<Url> _history;
    int _history_idx = -1;

    std::unique_ptr<Document> _doc;
    std::vector<Stylesheet> _author_sheets;
    std::vector<std::string> _loaded_sheet_keys;
    std::unordered_map<std::string, Stylesheet> _parsed_sheet_cache;
    StyleMap _styles;
    ImageCache _images;
    std::unique_ptr<LayoutBox> _layout;
    DisplayList _dl;
    std::shared_ptr<const DisplayList> _page_dl_snap;
    bool _has_hover_rules = false;
    std::vector<const Node*> _animated_nodes;

    std::unordered_set<uint32_t>    _executed_scripts;
    std::unordered_set<std::string> _seen_module_urls;
    std::unordered_set<std::string> _loaded_font_urls;
    std::unordered_set<uint32_t>    _fired_links;
    std::unordered_set<std::string> _attempted_image_keys;
    std::unordered_set<std::string> _failed_image_urls;
    std::unordered_set<std::string> _failed_iframe_keys;
    std::unordered_map<uint64_t, std::string> _pending_async_images;
    bool                            _initial_load_done = false;
    int64_t                         _load_start_ms = 0;
    int64_t                         _iframe_load_ms = 0;
    size_t                          _total_ext_scripts = 0;

    float _scroll_x = 0.0f, _target_scroll_x = 0.0f;
    float _scroll_y = 0.0f, _target_scroll_y = 0.0f;
    float _vel_x = 0.0f, _vel_y = 0.0f;
    float _overscroll_x = 0.0f, _overscroll_y = 0.0f;
    int   _scroll_dir = 1; // +1 down, -1 up (biases overscan pre-rendering)
    float _content_w = 0.0f;
    float _content_h = 0.0f;
    bool  _dirty_chrome = true;
    bool  _dirty_present = true;
    bool  _url_focused = false;
    std::string _url_input;
    Node* _hovered_node = nullptr;
    Node* _active_node = nullptr;
    Node* _mousedown_node = nullptr;
    Node* _scrubbing_media = nullptr;
    Node* _open_select = nullptr;
    int   _open_select_hover = -1;
    std::string _focus_initial_value;
    uint32_t _pointer_buttons = 0;
    int   _last_mouse_x = 0, _last_mouse_y = 0;
    uint64_t _last_click_ms = 0;
    int   _click_detail = 0;
    int   _last_click_x = 0, _last_click_y = 0;
    std::string _status_text;

    // Multi-touch gesture state (pan, kinetic fling, pinch-to-zoom, double-tap)
    std::vector<ActiveTouch> _touches;
    bool     _touch_dragging = false;
    bool     _pinch_active = false;
    float    _pinch_prev_dist = 0.0f;
    float    _pinch_prev_mid_x = 0.0f, _pinch_prev_mid_y = 0.0f;
    uint64_t _last_tap_ms = 0;
    float    _last_tap_x = 0.0f, _last_tap_y = 0.0f;
    uint64_t _synthetic_ms = 0;
    float    _anim_time_sec = 0.0f;
    bool     _has_active_animations = false;
    bool     _pending_interactive_iframes = false;
    struct PendingNavigation {
        enum class Kind { None, Get, PostForm, Reload };
        Kind kind = Kind::None;
        Url url;
        std::string body;
        std::string content_type;
        bool push_history = true;
    };
    PendingNavigation _pending_nav;
    ProgressCallback _on_progress;
    BeginNavigationCallback _on_begin_navigation;
    CancelCheck      _is_cancelled;
};

} // namespace brwsr
