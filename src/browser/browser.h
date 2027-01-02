// Browser engine shell: navigation, chrome UI, resource loading, layout, and JS orchestration
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "browser/address_bar.h"
#include "browser/dialog.h"
#include "browser/protocol_handlers.h"

#include "core/defaults.h"
#include "core/memory_profile.h"
#include "core/url.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/effect_watch.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/gl_renderer.h"
#include "gfx/glyph_units.h"
#include "gfx/image.h"
#include "gfx/svg.h"
#include "gfx/sw_raster.h"
#include "gfx/tile_cache.h"
#include "html/dom.h"
#include "js/js_engine.h"
#include "layout/layout.h"
#include "media/live_stream.h"
#include "media/player.h"
#include "net/fetch_queue.h"
#include "net/http.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>
#ifndef BRWSR_KRNL
#include <condition_variable>
#include <mutex>
#endif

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

// Entry of a tab's history. Entries with the same document number differ only in address, state and scroll position.
// From whom a document has its origin and policies if its address says nothing about that (HTML 7.1.7 and 7.4.2)
struct DocumentMaker {
    Url url, base;
    DocumentCsp csp;
    ReferrerPolicy referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin;
};

struct SessionEntry {
    SessionEntry(Url u) : url(std::move(u)) {}
    Url url;
    uint64_t document = 0;
    std::string state;        // history.state, serialized; empty = null
    bool manual_scroll = false; // history.scrollRestoration
    float scroll_y = 0.0f;
    std::string referrer; // as its document shows it
    std::string key, id;    // Navigation API: of the place in the history and of this entry; made when first needed
    std::string navigation_state; // NavigationHistoryEntry.getState(), serialized; empty = undefined
    bool hide_url = false;  // from other documents: it was asked for with a policy that hides it
    std::optional<DocumentMaker> maker{};
    std::shared_ptr<const BlobFile> file{}; // what a blob: address stood for
};

std::string document_origin(const Url& u); // "null" for one that has none
bool is_url_allowed_from(const Url& initiator, const Url& target);
bool is_javascript_url(std::string_view s);
Sandbox loaded_sandbox(const Node& frame);

class Page;

// What is left of a page that was given up for its memory
struct KeptPage {
    Url url;
    std::string title;
    std::vector<SessionEntry> history;
    int history_idx = -1;
    uint64_t last_document = 0; // number in the history
    float zoom = 0.0f; // if the user has changed it
};

struct TabState {
    std::unique_ptr<Page> page; // or
    std::unique_ptr<KeptPage> kept;
    std::shared_ptr<SessionAreas> session = JsEngine::new_session();

    TabState();
    ~TabState();
    TabState(TabState&&) noexcept;
    TabState& operator=(TabState&&) noexcept;
};

struct FindMatch {
    Rect rect;
    const Node* node = nullptr;
};

struct BookmarkEntry {
    std::string url;
    std::string title;
};

struct HistoryEntry {
    std::string url;
    std::string title;
    int64_t timestamp = 0;
};

struct AutocompleteItem {
    std::string url;
    std::string title;
    bool is_bookmark = false;
};

enum class ContextAction : uint8_t {
    Back,
    Forward,
    Reload,
    Copy,
    Paste,
    OpenLinkInNewTab,
    SavePage,
    SaveImage,
    ToggleDevTools,
};

struct ContextMenuItem {
    std::string label;
    ContextAction action = ContextAction::Reload;
    bool enabled = true;
};

struct DownloadRecord {
    std::string url;
    std::string filename;
    std::string saved_path;
    size_t bytes = 0;
    bool completed = false;
    bool failed = false;
};

struct ScrollableRegion {
    Rect  rect;
    bool  can_x = false;
    bool  can_y = false;
    float scroll_x = 0.0f;
    float scroll_y = 0.0f;
    float max_x = 0.0f;
    float max_y = 0.0f;
    bool  keeps_x = false, keeps_y = false; // overscroll-behavior: nothing around it scrolls on
};

// Where a listener can stop scrolling, in page coordinates. The window waits for scripts only there.
struct BlockingRegions {
    bool page = false; // everywhere
    std::vector<Rect> rects;

    bool contains(float x, float y) const {
        return page || std::any_of(rects.begin(), rects.end(), [&](const Rect& r) { return r.contains(x, y); });
    }
    bool operator==(const BlockingRegions&) const = default;
};

// How far scrolling to (sx, sy) moves what a node shows: fixed boxes stay, sticky ones partly
void scrolled_by(const LayoutBox& root, const StyleMap& styles, const Node* node, float& sx, float& sy);
class DocumentParser;

// What the pages of a browser share: the window, the network, fonts and what the user keeps
struct BrowserShared {
    using ProgressCallback = std::function<void(float progress, bool has_content)>;
    using BeginNavigationCallback = std::function<void(std::string_view url)>;
    using CancelCheck = std::function<bool()>;
    using AsyncWakeupCallback = std::function<void()>;

    int _w = 1280, _h = 800;
    bool _headless = false;
    DeviceProfile _profile = DeviceProfile::Desktop;
    float _dpr = 1.0f;
    HttpClient _http;
    FetchQueue _documents{[this](const HttpRequest& req, CancelToken cancel, const HttpBodySink*) { return _http.send(req, 8, cancel); }};
    std::shared_ptr<FontEngine> _fonts_holder;
    FontEngine& _fonts;
    std::shared_ptr<AudioOutput> _audio; // opened by the first sound
    int64_t _audio_retry_ms = 0;
    SoftwareRenderer _sw;
    TileCache _tiles;
    bool _on_gpu = false;
    DialogHandler _dialogs;
    ProtocolHandlers _handlers;
    std::shared_ptr<WindowWorld> _world = JsEngine::new_world(); // what the windows of the tabs have in common
    std::vector<TabState> _tabs;
    int _active_tab = 0;
    uint64_t _scroll_requests = 0, _dl_gen = 0, _seen = 0; // numbers that no two pages have
    AsyncWakeupCallback _wakeup;
    std::string _config_dir;
    bool _config_dir_explicit = false;
    std::vector<BookmarkEntry> _bookmarks;
    std::vector<HistoryEntry> _browsing_history;
    std::vector<AutocompleteItem> _autocomplete_items;
    int _autocomplete_idx = -1;
    bool _devtools_open = false;
    std::string _download_dir;
    std::vector<DownloadRecord> _downloads;
    std::string _banner_text;
    float _banner_timer_sec = 0.0f;
    std::vector<DrawCmd> _chrome_cmds;
    bool _dirty_chrome = true;
    bool _dirty_present = true;
    bool _url_focused = false;
    AddressBar _address;
    ProgressCallback _on_progress;
    BeginNavigationCallback _on_begin_navigation;
    CancelCheck _is_cancelled, _page_is_left, _user_waits;
    bool _navigate_async = false;
    CancelToken _cancel, _quit; // of the page in front, and of those behind
    struct BgDownloadState {
        std::atomic<uint64_t> cancel_gen{0};
        std::atomic<int> active_count{0};
#ifndef BRWSR_KRNL
        std::mutex mu;
        std::condition_variable cv;
#endif
        std::vector<DownloadRecord> completed;
        AsyncWakeupCallback wakeup_cb;
    };
    std::shared_ptr<BgDownloadState> _bg_downloads = std::make_shared<BgDownloadState>();
    struct BgHistoryWriter {
#ifndef BRWSR_KRNL
        std::mutex mu;
        std::condition_variable cv;
#endif
        uint64_t latest_gen = 0;
        int inflight = 0;
    };
    std::shared_ptr<BgHistoryWriter> _bg_history = std::make_shared<BgHistoryWriter>();

    AudioOutput* audio_output();         // null without a sound device

    BrowserShared(int width, int height, bool headless, DeviceProfile profile, std::shared_ptr<FontEngine> fonts)
        : _w(std::max(1, width)), _h(std::max(1, height)), _headless(headless), _profile(profile),
          _fonts_holder(fonts ? std::move(fonts) : std::make_shared<FontEngine>()), _fonts(*_fonts_holder) {}
};

class Browser;

// One page: its document with frames, scripts, styles and layout, where it is scrolled to and how it is used
class Page {
public:
    Page(Browser& browser, BrowserShared& shared, std::shared_ptr<SessionAreas> session);
    ~Page();
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    static constexpr float kChromeHeight = 44.0f;
    static constexpr float kTouchChromeHeight = 48.0f;
    static constexpr float kTabBarHeight = 28.0f;
    static constexpr float kFindBarHeight = 36.0f;

    void set_device_profile(DeviceProfile profile);
    DeviceProfile device_profile() const { return _profile; }
    bool is_touch_device() const { return _profile != DeviceProfile::Desktop; }
    void set_dpr(float dpr);
    float dpr() const { return _dpr; }
    bool fills_window() const { return _fills_window; }
    bool show_tab_bar() const { return !_headless && !_fills_window && _tabs.size() > 1 && _w >= 320 && _h >= 240; }
    float tab_bar_height() const { return show_tab_bar() ? kTabBarHeight : 0.0f; }
    float toolbar_height() const { return _headless || _fills_window ? 0.0f : (is_touch_device() ? kTouchChromeHeight : kChromeHeight); }
    float find_bar_height() const { return (!_headless && !_fills_window && _find_open) ? kFindBarHeight : 0.0f; }
    float chrome_height() const {
        if (_headless) return 0.0f;
        return tab_bar_height() + toolbar_height() + find_bar_height();
    }
    MediaEnv media_env() const;
    void note_glyph_units();

    // The default policy is a navigation by the browser UI; pages navigate with navigation_policy().
    // ask: a beforeunload handler may hold the page. `search` is loaded in its place when the server can not be reached
    bool navigate(std::string_view url_str, bool push_history = true, const RequestPolicy& policy = {}, bool ask = true, std::string_view search = {});
    bool open_typed(std::string_view text); // of the address bar
    bool load_html(std::string_view html, const Url& base_url, std::string_view csp_header = {},
                   ReferrerPolicy referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin,
                   Encoding encoding = Encoding::Utf8, // what the bytes had, `html` is UTF-8
                   std::string_view referrer = {}, int64_t last_modified = 0);
    const DocumentCsp& csp_policy() { return csp_of(0u); }
    void go_back();
    void go_forward();
    void reload(bool from_page = false);
    RequestPolicy history_policy(int entry) const;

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
    float target_scroll_x() const { return _target_scroll_x; }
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

    bool may_leave(Node* frame = nullptr, bool asks = true); // asks the documents in the page or frame; false if the user wants to stay, or would have to be asked
    void set_hidden(bool hidden);            // HTML 6.2: nobody sees the page, as in a tab behind
    bool close_page();                       // with the window: false if the user wants to stay
    // One that leaves the document; history.back() to another entry of it does not, and scripts go on
    bool has_pending_navigation() const;
    bool has_any_pending_navigation() const { return _pending_nav.kind != PendingNavigation::Kind::None; }
    bool flush_pending_navigation(); // true if the document was left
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
    void copy_overlay_cmds(std::vector<DrawCmd>& out) const;
    bool has_interactive_overlay() const {
        return _open_select != nullptr || _open_datalist != nullptr || _open_picker != nullptr ||
               _invalid_control || _ctx_open || _devtools_open;
    }
    std::shared_ptr<const DisplayList> page_display_list_snapshot() const { return _page_dl_snap; }
    std::shared_ptr<const std::vector<ScrollableRegion>> scrollable_regions_snapshot() const { return _scrollable_regions_snap; }
    void sync_scroll_regions(); // before the regions are published
    // The same object until something changes; null if there are none
    std::shared_ptr<const BlockingRegions> wheel_blocking_regions() const { return _wheel_blocking; }
    std::shared_ptr<const BlockingRegions> touch_blocking_regions() const { return _touch_blocking; }
    // Sends the wheel event to the scripts; false if one stopped its default action
    bool send_wheel(const InputEvent& ev, bool cancelable);
    // Scrolls the container or frame under the pointer; false if it is up to the page
    bool scroll_wheel_container(const InputEvent& ev);
    // Touch input for a window that scrolls the page and recognizes taps itself. Sends the events of the finger;
    // false once a script stopped the gesture.
    bool track_touch(const InputEvent& ev, bool cancelable, bool panning);
    // Scrolls the container or frame in which the last touch began
    bool pan_container(float dx, float dy);
    void tap(float x, float y);

    // Find-in-Page (Ctrl+F)
    void open_find();
    void close_find();
    bool find_open() const { return _find_open; }
    void set_find_query(std::string_view query);
    const std::string& find_query() const { return _find_query; }
    void find_next(bool backwards = false);
    size_t find_match_count() const { return _find_matches.size(); }
    int find_active_index() const { return _find_active; }
    const std::vector<FindMatch>& find_matches() const { return _find_matches; }

    // Context Menu
    bool context_menu_open() const { return _ctx_open; }
    const std::vector<ContextMenuItem>& context_menu_items() const { return _ctx_items; }
    void open_context_menu(int mx, int my, Node* hit);
    void close_context_menu();
    bool execute_context_action(ContextAction action);

    // Minimal DevTools / Console Drawer
    void toggle_devtools();
    void set_devtools_open(bool open);
    bool devtools_open() const { return _devtools_open; }
    size_t dom_node_count() const;
    size_t layout_box_count() const;
    int64_t last_load_time_ms() const { return _last_load_ms; }
    const std::vector<std::string>& console_messages() const { return _console_logs; }
    std::string inspector_summary() const;

    // Download Manager & Status Banner
    bool start_download(const Url& url, std::string_view suggested_name = {}, const RequestPolicy& policy = {});

    // CSS Transitions Runtime & Engine Activity Queries
    size_t active_transition_count() const { return _transitions.size(); }
    bool has_animated_images() const { return _has_animated_images; }
    bool has_active_work() const;
    double next_js_wakeup_ms() const { return _js.next_wakeup_ms(); }
    // `source`: the activated element, which may belong to a frame
    bool execute_javascript_url(std::string_view href);

    const DisplayList& display_list() const { return *_page_dl; }
    const SoftwareRenderer& software_renderer() const { return _sw; }
    const TileCache& tile_cache() const { return _tiles; }
    const Document* document() const { return _doc.get(); }
    const LayoutBox* layout_root() const { return _layout.get(); }
    struct LayoutStats { uint64_t layouts = 0, elements = 0, differences = 0; }; // of the page and its frames; elements count each time
    const LayoutStats& layout_stats() const { return _layout_stats; }
    static bool& compares_layouts(); // for tests: each layout that keeps boxes with one that does not
    const LayoutBox* frame_layout(const Node& frame) const {
        const auto it = _iframes.find(frame.id);
        return it != _iframes.end() ? it->second.layout.get() : nullptr;
    }
    Node* focused_node() const { return _doc ? _doc->focused_node : nullptr; }
    Node* open_select_node() const { return _open_select; }
    Node* open_datalist_node() const { return _open_datalist; }
    Node* open_picker_node() const { return _open_picker; }
    std::string selected_text() const;
    const StyleMap* styles_of(const Node& n) const; // of its document, nullptr if that is not shown
    std::string selected_field_text() const; // of the focused text field, never of a password
    const std::vector<Rect>& selection_highlight_rects() const { return _selection_rects; }
    bool contenteditable_caret_rect(Rect& out) const;
    const Url& current_url() const { return _current_url; }
    // Counts scrolls of the view that the page or a command asked for
    uint64_t scroll_requests() const { return _scroll_requests; }
    bool scroll_request_smooth() const { return _scroll_request_smooth; } // the last one goes to target_scroll_x() and _y()
    const Url& base_url() const { return _base_url.valid ? _base_url : around(); }
    JsEngine& js_engine() { return _js; }
    BrowserMediaSession& media_session() { return _media_session; }
    void click_at(int mx, int my) { handle_click(mx, my); }
    std::string window_title() const;
    std::string cursor() const; // keyword for the element under the mouse

private:
    friend class Browser;
    using CancelCheck = BrowserShared::CancelCheck;
    using AsyncWakeupCallback = BrowserShared::AsyncWakeupCallback;
    struct ActiveTouch {
        int64_t  id = 0;
        float    start_x = 0.0f, start_y = 0.0f;
        float    cur_x = 0.0f, cur_y = 0.0f;
        float    prev_x = 0.0f, prev_y = 0.0f;
        uint64_t start_ms = 0;
        uint64_t last_ms = 0;
        NodeRef  target;         // where it came down: gets all its events and scrolls first
        bool     stopped = false; // a script wants no scrolling, zooming or click
        bool     panning = false; // the browser scrolls: pointer events have ended
    };

    // Drops the document after everything that points into it: scripts, layout, styles, frames, node handles.
    void close_document();
    bool is_leaving(const Document* doc) const;
    void leave_document(Node* frame); // tells the scripts in it and in its frames; null = the page
    void apply_device_user_agent();
    void update_viewport_metrics();
    void sync_js_visual_viewport();
    void screen_to_doc(float sx, float sy, float& doc_x, float& doc_y) const;
    // Who asks for what the markup of a document names
    struct MarkupScope {
        Url own, base, client;
        DocumentCsp csp;
        ReferrerPolicy referrer_policy = {};
    };
    void preload_html_subresources(std::string_view html, MarkupScope scope);
    void preload_html_subresources(std::string_view html); // of the page
    void rebuild_scrollable_regions();
    struct IframeState;
    MediaEnv frame_env(const IframeState& st, uint32_t frame) const;
    // How far the user can scroll a frame; 0 if its page or element forbids it
    float user_scroll_range(const Node& frame, const IframeState& st) const;
    // Scrolls the innermost container or frame there that can still go that way
    bool scroll_at(float doc_x, float doc_y, float dx, float dy);
    bool scroll_from(Node* start, float dx, float dy, float least);
    void collect_resources(Node* node);
    bool sync_stylesheets();
    // A font file belongs to one document: another has to ask for it with its own origin and policy
    std::string font_document(uint32_t frame);
    void declare_web_fonts();
    FontFaceDecl font_decl(const FontFaceRule& rule, const Url& base, const DocumentCsp& csp, uint32_t frame);
    // Fonts as scripts see them (script_fonts.cc)
    struct CssFont { // an @font-face rule
        uint64_t number = 0; // given when a script asks
        FontFaceDecl decl;
        std::shared_ptr<const std::vector<Declaration>> descriptors;
    };
    struct ScriptFont { // new FontFace()
        uint32_t frame = 0;
        std::string document; // font_document()
        FontFaceDecl decl;
        bool used = false;   // in document.fonts
        bool wanted = false; // on its own
    };
    uint64_t script_font(Document& doc, JsEngine::FontQuery& q);
    bool svg_query(Node& n, int what, float at, std::vector<float>& out);
    const Node* hit_svg(const LayoutBox& box, float x, float y, std::vector<const Node*>* all, const std::function<const Node*(const Node*)>& foreign);

    // --- view_transition.cc ---
    using TransitionAsk = JsEngine::TransitionAsk;
    using TransitionAnswer = JsEngine::TransitionAnswer;
    struct TransitionView {
        const LayoutBox* layout = nullptr;
        const StyleMap* styles = nullptr;
        Rect area; // what of the page is seen
    };
    TransitionView transition_view(Document& doc);
    bool place_in_transition(const TransitionView& v, const Node& n, CapturedElement& out);
    bool named_in_transition(const TransitionView& v, Document& doc, std::vector<std::pair<std::string, Node*>>& out);
    bool capture_old_state(Document& doc);
    TransitionAnswer activate_transition(Document& doc);
    bool follow_transition(Document& doc, const TransitionView& v);
    TransitionAnswer step_transition(Document& doc);
    void clear_transition(Document& doc);
    TransitionAnswer ask_transition(TransitionAsk what, Document& doc);
    void hold_picture(TransitionState& t);
    void show_held_picture(const TransitionState& t, DisplayList& out) const;
    void release_picture(Document& doc);
    std::function<bool(Node*, std::string_view, std::string_view, std::string&)> _computed_text; // of a longhand and a pseudo-element

    // --- fullscreen.cc ---
    using FullscreenAsk = JsEngine::FullscreenAsk;
    struct FullscreenRequest { NodeRef node, root; uint32_t id; bool enter, prefixed; };
    struct FullscreenEvent { NodeRef node, root; bool prefixed, failed = false; };
    Node* ask_fullscreen(FullscreenAsk what, Node& n, uint32_t id, bool prefixed);
    bool may_fill_window(const Document& doc) const;
    bool can_fill_window(const Node& n) const;
    bool fullscreen_holds(const Document& doc) const;
    std::vector<Document*> documents_to_leave(Document& doc) const;
    void enter_fullscreen(Node& n, bool prefixed, std::vector<FullscreenEvent>& events);
    void leave_fullscreen(Document& doc, bool prefixed, std::vector<FullscreenEvent>& events);
    void leave_fullscreen(); // all of it, for the user
    void fill_window(bool on);
    void tick_fullscreen();
    std::vector<FullscreenRequest> _fullscreen_asks;
    bool _fills_window = false;       // the window shows nothing but the page
    int64_t _fullscreen_deadline = 0; // until then it waits for the new size of the window
    void declare_script_fonts(std::vector<FontFaceDecl>& decls);
    void step_script_fonts();
    // Loads the fonts that text needs, true if one of them is there now.
    struct FontLoad {
        std::string key;
        HttpRequest req;
        std::shared_ptr<const std::atomic<bool>> done = {}; // of a request under way
    };
    std::vector<FontLoad> _requested_fonts; // headless: under way, load_wanted_fonts() waits for them
    void take_wanted_fonts(std::vector<FontLoad>& loads);
    void request_wanted_fonts();
    bool load_wanted_fonts();
    void take_arrived_fonts();
    void load_fonts(std::vector<FontLoad>& loads);
    void load_iframes(bool allow_remote = true);
    int64_t load_tick_budget_ms() const;
    bool load_event_delayed() const;
    void end_parsing();
    void finish_document_load();
    void finish_frames();
    void render_dirty_iframes();
    size_t run_iframe_scripts(uint32_t iframe_nid, int64_t deadline_ms, bool allow_remote, bool blocking_only = false);
    void flush_iframe_layout_if_dirty(Node* target_node, bool styles_only = false);
    void keep_frame_bases(const Document& doc);
    void frame_url_changed(Node& frame, const Url& url);
    void run_frame_scripts(int64_t deadline_ms);
    bool adopt_blank_frame(Node* frame);
    void show_blank_frame(Node& frame);
    struct PendingFrame;
    struct FrameHost;
    void collect_frames(FrameHost& host, int64_t deadline, bool allow_remote);
    bool start_frame(PendingFrame& item, int64_t deadline, bool allow_remote);
    bool read_frame(PendingFrame& item);
    bool start_script_frame(PendingFrame& item, int64_t deadline, bool allow_remote);
    void become_interactive(uint32_t frame, const Document* doc);
    void dispatch_content_loaded(uint32_t frame, const Document* doc);
    void finish_frame(const FrameHost& host);
    Node* shown_frame(uint32_t id, const Document* doc) const;
    bool shown_around(uint32_t frame, const Url& url) const;
    std::vector<std::string> frame_ancestors(const Node& frame) const;
    bool new_frames_possible() const;
    // A document that shows images and has fonts: the page, or that of a frame
    struct ResourceScope {
        Document* doc = nullptr;
        StyleMap* styles = nullptr;
        ImageCache* images = nullptr;
        std::unordered_set<std::string>* attempted = nullptr;
        uint32_t frame = 0;  // the <iframe>, 0 for the page
        uint32_t client = 0; // the document that asks
        Url base;
        MediaEnv env;
    };
    ResourceScope resource_scope(uint32_t frame);
    ResourceScope resource_scope(const Node* node);
    bool may_frame(const Node& frame, const Url& client, const Url& url);
    std::shared_ptr<const BlobFile> take_frame_blob(Node& frame, const Url& url);
    std::vector<ResourceScope> resource_scopes();
    // Adds the sheets of `keys` to `out`, each behind those that it imports; `own` holds them, null is the cache of the page.
    // False = some are not there yet, because `fetch` was not allowed
    using SheetMap = std::unordered_map<std::string, Stylesheet>;
    bool add_with_imports(const std::vector<std::string>& keys, const ResourceScope& scope, const MediaEnv& env, SheetMap* own, bool fetch, std::vector<Stylesheet>& out);
    bool sync_shadow_sheets(const ResourceScope& scope, const MediaEnv& env, bool fetch); // false = some are not there yet
    size_t fire_sheet_events(Document& doc, size_t& seen); // load and error of <link> and <style>; `seen` is the state of the sheets at the last call
    bool scoped_request(const ResourceScope& scope, Url url, RequestDestination dest, RequestMode mode, HttpRequest& req);
    bool image_request(const ResourceScope& scope, std::string_view raw, const Node* img, bool mask, HttpRequest& req);
    void attach_images(const ResourceScope& scope);
    void collect_svg_files(const ResourceScope& scope);
    struct SrcsetPick {
        std::string url;
        float density = 1.0f;
    };
    static SrcsetPick select_source(Node* node, const MediaEnv& menv);
    void collect_images(const ResourceScope& scope);
    void start_loose_images();
    void collect_visible_images();
    bool wants_update() const;
    void trim_images();
    void finish_initial_load();
    bool fire_image_events(std::optional<uint32_t> only = {}); // the frame, 0 = the page
    bool drain_async_fetches();
    bool take_arrived_fetches();
    struct PendingScript;
    bool script_request(const Node& script, bool is_module, const Url& url, uint32_t frame, HttpRequest& req);
    void start_script_fetches();
    bool start_script_fetch(const Document::InsertedScript& script, Document& doc, uint32_t frame);
    bool run_arrived_scripts();
    bool run_arrived_script(const PendingScript& script);
    void await_fetches(int64_t budget_ms, bool scripts = true);
    void run_scripts(Node* node, bool blocking_only = false); // those that the parser waits for, or all
    void open_document(std::unique_ptr<Document> doc, Encoding encoding);
    void show_preview(std::string_view html, Encoding encoding);
    void read_meta(const Node& meta);
    std::shared_ptr<DocumentParser> parser_of(const Document& doc);
    void note_markup(Document& doc, DocumentParser& parser);
    void run_markup(bool more);
    void run_frame_markup(uint32_t frame_id, int64_t deadline_ms, bool allow_remote);
    void read_written(Document& doc, const std::shared_ptr<DocumentParser>& parser);
    bool write_markup(Document& doc, std::string_view text);
    bool open_markup(Document& doc);
    void close_markup(Document& doc);
    bool run_opened_document(uint32_t frame_id, int64_t deadline_ms);
    void run_page_scripts(int64_t budget_ms);
    bool script_allowed(const Node& script, std::string_view url, std::string_view text); // by the policies of its document
    bool run_inline_script(Node* script);
    bool script_error_readable(const Node* script, const std::string& url, const Url& client) const;
    void script_failed(const std::string& label, const std::string& error, bool muted, const Node* iframe = nullptr);
    int64_t initial_load_elapsed_ms() const;
    int64_t initial_load_remaining_ms() const;
    void update_page(bool load_page_iframes);
    void note_first_paint();
    void recompute_styles();
    // The styles and boxes of one document: of the page, or of a frame
    struct StyleScope {
        Document* doc = nullptr;
        StyleMap* styles = nullptr; // nullptr for a document that is not shown
        const std::vector<Stylesheet>* sheets = nullptr;
        StyleRuleCache* rules = nullptr;
        const LayoutBox* layout = nullptr;
        MediaEnv env;
        uint32_t frame = 0; // the <iframe>, 0 for the page
    };
    StyleScope style_scope(const Document* doc);
    void restyle_frame(Document& doc, IframeState& st, const MediaEnv& env, bool fresh = false);
    using OldStyles = std::unordered_map<const Node*, ComputedStyle>;
    using Recolored = std::unordered_map<const Node*, std::pair<CssColor, CssColor>>; // from, to
    // After a restyle: starts and ends animations and transitions; true if children got other values from them
    bool settle_animations(const StyleScope& at, const OldStyles& before, OldStyles& shown_before, std::vector<Restyled>& roots, bool all, Recolored& recolored);
    // Lays out; what is in query containers gets the styles for their new sizes (CSS Containment 3)
    std::unique_ptr<LayoutBox> make_layout(Document& doc, const StyleMap& styles, const ImageCache& images, float w, float h, std::unique_ptr<LayoutBox> last = nullptr);
    void layout_page();
    void layout_frame(Document& doc, IframeState& st, const MediaEnv& env);
    bool _fresh_containers = false; // their content has no transitions from the styles before
    // Some are neither in `images` nor tried. `old_style` is null for a new element
    static bool wants_images(const Node* n, const ComputedStyle* old_style, const ComputedStyle& st, const ImageCache& images, const std::unordered_set<std::string>& tried);
    bool can_keep_layout(const Node* n, const ComputedStyle& old_style, const ComputedStyle& new_style,
                         std::vector<const Node*>& repaint) const;
    bool repaint_in_place(const std::vector<const Node*>& nodes);
    void set_animated_color(const Node* n, const CssColor& color, Recolored& changed, StyleMap& styles);
    bool recolor_boxes(const Recolored& changed);
    bool show_insets(const Node* n, const ComputedStyle& st, std::vector<BoxMove>& moves) const;
    void note_difference(const LayoutBox& whole, const LayoutBox& kept);
    static bool show_effects(LayoutBox* box, const ComputedStyle& old, const ComputedStyle& st, std::vector<BoxMove>& moves);
    void move_animated_boxes(const std::vector<BoxMove>& moves);
    ComputedStyle _old_effects; // kept for its memory
    bool show_animated_style(const Node* n, const ComputedStyle& old_style, std::vector<const Node*>& repaint, std::vector<BoxMove>& moves);
    void paint_chrome(std::vector<DrawCmd>& dst);
    const Stylesheet* sheet_cache_get(const std::string& key);
    void sheet_cache_put(const std::string& key, Stylesheet sheet);
    void sheet_cache_trim(size_t keep);
    void sheet_cache_clear();
    // By the origin of the document, too: whether scripts may read a picture depends on that
    std::shared_ptr<Image> cross_nav_img_get(const ResourceScope& scope, const std::string& key);
    void cross_nav_img_put(const ResourceScope& scope, const std::string& key, const std::shared_ptr<Image>& img);
    void cross_nav_img_clear();
    void paint_overlays(std::vector<DrawCmd>& dst) const;
    void paint_select_popup(std::vector<DrawCmd>& dst) const;
    void paint_datalist_popup(std::vector<DrawCmd>& dst) const;
    void paint_picker_popup(std::vector<DrawCmd>& dst) const;
    void paint_validation_message(std::vector<DrawCmd>& dst) const;
    void paint_modern_input_widgets(std::vector<DrawCmd>& dst) const;
    void paint_context_menu(std::vector<DrawCmd>& dst) const;
    void paint_devtools_drawer(std::vector<DrawCmd>& dst) const;
    void paint_status_banner(std::vector<DrawCmd>& dst) const;
    void paint_autocomplete_popup(std::vector<DrawCmd>& dst) const;
    // Differs from the page's address in the fragment at most
    bool same_document(const Url& u) const;
    void go_to_fragment(const Url& u, bool replace, Node* source = nullptr, bool by_user = false);
    void follow_link(NodeRef link, bool by_script, ClickActivation::Tab tab);
    struct ScriptAddress {
        bool in_frame = false;
        NodeRef frame;
        std::string code, origin; // `origin`: of the document that asks
        uint32_t client = 0;      // that document if it is in this page, else ~0
    };
    std::vector<ScriptAddress> _script_addresses; // javascript: addresses that are to run
    bool _in_script_address = false;
    void document_url_changed(std::string_view url, bool replace, bool fragment, std::string state);
    void traverse_history(int delta, bool from_page, bool asked = false);
    bool in_history(int64_t index) const { return index >= 0 && index < static_cast<int64_t>(_history.size()); }
    bool leaves_document(int64_t index) const; // the entry belongs to another one
    void scroll_to_fragment();
    // Where url_hash of the document points to: an element, or the top if there is none; false if there is no such place
    static bool find_fragment(const Document& doc, const LayoutBox& layout, const Node*& target);
    void apply_autofocus(); // gives the focus to the first element that asks for it
    bool _autofocus_done = false;
    void scroll_view_to(float y);
    bool _scroll_to_fragment = false; // at the next layout
    bool _regions_dirty = false;       // a frame or listener changed since the last layout
    uint64_t _regions_listeners = 0;   // JsEngine::scroll_listeners_version() of the regions
    std::shared_ptr<const BlockingRegions> _wheel_blocking, _touch_blocking;
    // Scrolling by scripts; see JsEngine::ScrollHandlers
    bool scroll_metrics(Node& n, JsEngine::ScrollMetrics& out);
    // For scripts that observe elements; see JsEngine::ObserverHandlers
    bool box_sizes(Node& n, JsEngine::BoxSizes& out);
    bool intersection(Node& target, Node* root, const JsEngine::RootMargin (&margins)[4], JsEngine::Intersection& out);
    bool offset_from(Node& n, Node* parent, float& x, float& y);
    bool point_in(Node& n, float& x, float& y);
    void scroll_to(Node& n, float x, float y, JsEngine::ScrollBehavior how);
    void scroll_into_view(Node& n, JsEngine::ScrollAlign block, JsEngine::ScrollAlign inline_, JsEngine::ScrollBehavior how);
    Node* scroll_target(Node& n); // the root node of the document when n stands for its viewport
    const ComputedStyle* style_of(const Node& n) const;
    const LayoutBox* flushed_layout(Node& n, IframeState** frame = nullptr); // of the document of n
    void set_scroll_position(Node& n, IframeState* frame, float x, float y, bool ended);
    void note_scrolled(Node* target, bool ended);
    bool step_smooth_scrolls();
    void stop_smooth_scroll(const Node* target);
    struct SmoothScroll { NodeRef target; float x, y; };
    std::vector<SmoothScroll> _smooth_scrolls; // of elements and frames; the page has _target_scroll_x and _y
    std::vector<NodeRef> _scrolling;           // without a scrollend event yet
    float _scroll_quiet_sec = 0.0f;            // until that comes
    float _told_scroll_x = 0.0f, _told_scroll_y = 0.0f; // what the page knows
    bool _scroll_request_smooth = false;
    bool _instant_scroll = false; // the page moves by a script, not by the user
    uint64_t _scroll_requests = 0;
    void update_find_matches(bool scroll_to_first);
    void update_autocomplete();
    void log_console(std::string msg);
    void sync_js_console();
    bool save_downloaded_bytes(std::string_view url, std::string_view suggested_name, std::string_view data);
    bool save_downloaded_bytes(std::string_view url, std::string_view suggested_name, const std::vector<uint8_t>& data) {
        return save_downloaded_bytes(url, suggested_name, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
    }
    // browser/animations.cc
    struct RunningAnimation {
        std::string name;
        size_t index = 0;    // in the lists of the style
        double time = 0.0;   // when it started, or what had passed when it was paused
        bool   paused = false;
        bool   own_state = false; // a script played or paused it
        bool   fresh = true;      // no frame has seen it since it began, was paused or went on
        uint64_t script = 0; // number of the one from animate() that it belongs to
        uint64_t number = 0; // for scripts that asked for it
        std::optional<JsEngine::AnimationClock> clock; // once a script steers it
        std::shared_ptr<const JsEngine::EffectChange> change;
        std::shared_ptr<const AnimationStyle> own_times; // those of the style with the changes, for this one alone
        KeyframeEffect effect;
        AnimationMoment shown;
        AnimationMoment::Phase told = AnimationMoment::Phase::Before; // of the last events
        float  told_iteration = 0.0f;
        // animation-timeline: how far its scroller is along the range. Waiting: for a layout; Missing: no such timeline;
        // Still: nothing to scroll there
        struct Line {
            enum class State : uint8_t { Time, Waiting, Missing, Still, Moves } state = State::Time;
            double progress = 0.0;
            bool at_end = false;      // with the scroller, where the end still counts
            NodeRef owner{};          // of the name, found through timeline-scope
            uint32_t looked = 0;      // Document::layout_round of that search
        } line{};
    };
    struct AnimatedPart {
        ComputedStyle base; // without animations
        FieldSet fields; // that differ from it
        std::vector<RunningAnimation> running;
        Document::CustomValues own; // custom properties before an animation gave them another value
    };
    struct AnimatedElement {
        int depth = 0;
        std::unique_ptr<AnimatedPart> parts[kStyleParts];
    };
    struct AnimationEvent {
        NodeRef node;
        std::string type, name; // of the keyframes or the property
        double elapsed = 0.0;
        double due = 0.0; // on the clock of the animations
        std::string pseudo;
    };
    struct ScriptAnimation : JsEngine::ScriptAnimation {
        NodeRef node;
        bool told = false; // that it came to its end

        double current(double now_ms) const { return std::isnan(hold) ? (now_ms - start) * rate : hold; }
        bool runs() const { return std::isnan(hold) && !told; }
    };
    uint64_t set_script_animation(uint64_t id, JsEngine::ScriptAnimation&& a);
    void drop_script_animation(uint64_t id);
    void forget_script_animations(const Node* n);
    struct TimesOf { const AnimationStyle& style; size_t index; };
    TimesOf times_of(const AnimatedPart& part, const RunningAnimation& r) const;
    static std::shared_ptr<const AnimationStyle> changed_times(const AnimationStyle& style, size_t index, const TimingFunction& easing, const JsEngine::EffectChange& change);
    using KeyframesOfTrees = std::unordered_map<const Node*, std::unordered_map<std::string_view, const KeyframesRule*>>; // by host
    const KeyframesRule* find_keyframes(const Node* n, const std::string& name, uint32_t tree, KeyframesOfTrees& trees, const StyleScope& at) const;
    bool is_animated(const Node* n, const ComputedStyle* st) const;
    ComputedStyle unanimated_style(const Node* n, const ComputedStyle& shown) const;
    AnimationMoment moment_of(const AnimatedPart& part, const RunningAnimation& r) const;
    void follow_scroller(const Node* n, const AnimatedPart& part, RunningAnimation& r, const StyleScope& at);
    void sample_animations(AnimatedPart& part, ComputedStyle& st, float root_font, const MediaEnv& env) const;
    static float root_font_size(const StyleScope& at);
    void stop_animations(const Node* n);
    void note_animation_event(const Node* n, size_t part, const RunningAnimation& r, const char* type, double elapsed, double due);
    void note_placed(EffectWatch& watch, const Node* n, const ComputedStyle& old, const ComputedStyle& st);
    void note_animation_progress(const Node* n, size_t part_index, const AnimatedPart& part, RunningAnimation& r);
    bool update_animations_of(const Node* n, ComputedStyle& st, KeyframesOfTrees& keyframes, Recolored& recolored, const StyleScope& at);
    // `again`: elements that need another style themselves, since a custom property has another value
    std::vector<Node*> update_animations(const std::vector<Restyled>& roots, Recolored& recolored, const StyleScope& at, std::vector<Node*>& again);
    bool note_custom_values(const Node* n, size_t part_index, AnimatedPart& part, const StyleScope& at, float root_font);
    // What a step of the time changes in one document
    struct AnimationTick {
        StyleScope at;
        float root_font = 16.0f;
        bool  changed = false, svg_changed = false, restyled = false;
        bool  in_place = false; // the boxes are up to date, so they can show what changes without a layout
        bool  lines = false;    // lines at a text, which all elements inside show
        std::vector<const Node*> moved; // these need a layout
        std::vector<const Node*> repaint;
        std::vector<BoxMove> moves;
        Recolored recolored;
    };
    AnimationTick& tick_of(std::vector<AnimationTick>& ticks, const Document* doc);
    void show_animated(AnimationTick& tick, const Node* n, const ComputedStyle& old, ComputedStyle& st);
    void show_animated_part(AnimationTick& t, const Node* n, size_t part, ComputedStyle& st, std::shared_ptr<ComputedStyle> next);
    static bool show_part(LayoutBox* box, const ComputedStyle& old, const ComputedStyle& st, std::vector<BoxMove>& moves);
    void show_animated_effects(AnimationTick& tick, const Node* n, const ComputedStyle& st);
    void show_animated_svg(AnimationTick& tick, const Node* n, const ComputedStyle& old, const ComputedStyle& st);
    bool finish_ticks(std::vector<AnimationTick>& ticks);
    static void mark_moved(const AnimationTick& t);
    bool is_near_view(const Node* n) const;
    void restyle_children(const Node* n);
    bool tick_css_animations(float dt_sec, double at_ms);
    // What moves to a new value, by field of the style
    struct RunningTransition {
        std::shared_ptr<const ComputedStyle> from, to;
        double start = 0.0; // on the clock of the animations, with the delay
        double duration = 0.0, delay = 0.0;
        double skipped = 0.0;   // by a negative delay
        TimingFunction timing;
        double shortened = 1.0; // how much of the way a reversed one has to go (CSS Transitions 1, 3.1)
        bool   told_run = false, told = false, told_end = false; // that it is there, and that it started: a frame tells what the last one did not see
        uint64_t number = 0;
        std::optional<JsEngine::AnimationClock> clock;
        std::shared_ptr<const AnimationStyle> styled; // as the style gave it, once a script changed it
        std::shared_ptr<const JsEngine::EffectChange> change;
        std::shared_ptr<const AnimationStyle> own_times;
    };
    using PartTransitions = std::map<size_t, RunningTransition>;
    AnimationMoment moment_of(const RunningTransition& t) const;
    double passed_of(const RunningTransition& t) const { return t.clock ? (t.clock->current(_timeline_ms) - t.delay * 1000.0) * 0.001 : _anim_time_sec - t.start; }
    void list_style_animations(Node& root, bool subtree, std::vector<JsEngine::StyleAnimation>& out);
    void steer_style_animation(uint64_t number, const JsEngine::AnimationClock& clock, bool state);
    bool change_style_animation(uint64_t number, JsEngine::EffectChange&& change);
    struct FoundTransition { const Node* node; size_t part; PartTransitions* running; size_t field; };
    FoundTransition find_transition(uint64_t number);
    void show_changed(const FoundTransition& f);
    void note_style_animation_end(const Node* n, uint64_t number, bool canceled);
    void tell_animation_ends();
    void stop_transitions(const Node* n);
    void stop_removed();
    struct ElementTransitions {
        PartTransitions parts[kStyleParts];
        bool empty() const { return std::all_of(std::begin(parts), std::end(parts), [](const PartTransitions& p) { return p.empty(); }); }
    };
    void turn_transitions(const Node* n, size_t part, const ComputedStyle& before, const std::shared_ptr<const ComputedStyle>& after, PartTransitions& running, const StyleScope& at);
    static void take_starting_styles(StartingStyles& starting, OldStyles& before, const StyleMap& styles);
    void cancel_transition(const Node* n, size_t part, size_t field, const RunningTransition& t);
    void follow_parts(const Node* n, ComputedStyle& st, const StyleScope& at, bool animated);
    void update_transitions_of(const Node* n, const ComputedStyle& before, OldStyles& shown_before, Recolored& recolored,
                               std::vector<const Node*>& inheriting, const StyleScope& at);
    void note_transition_event(const Node* n, size_t part, size_t field, const char* type, double elapsed, double due);
    bool is_in_transition(const Node* n, size_t part, std::string_view property) const;
    void show_transitions(ComputedStyle& st, const PartTransitions& running, float root_font, const MediaEnv& env) const;
    void send_animation_events();
    void end_unseen_frame();
    // Elements inside an <svg> have no box: the picture around them is drawn again
    static bool is_svg_part(const Node* n, const StyleMap& styles);
    void note_svg_values(const Node* n, const StyleMap& styles);
    bool mark_svg(const Node* n);
    bool draw_marked_svgs();
    void pass_load_time(double ms, int64_t budget_ms = 0);
    bool tick_css_transitions();
    bool tick_media_players(float dt_sec);
    bool tick_animated_images(float dt_sec);
    bool update_range_from_pointer(NodeRef n, float doc_x, float doc_y, bool fire_change);
    // Nodes that get events of the browser later: they stay although no script refers to them
    void busy_nodes(std::vector<uint32_t>& ids) const;
    std::vector<uint32_t> _loading_nodes; // whose load events come from a list of a function that runs
    struct LoadingNodes {
        Page& page;
        const size_t size;
        explicit LoadingNodes(Page& b) : page(b), size(b._loading_nodes.size()) {}
        ~LoadingNodes() { page._loading_nodes.resize(size); }
        LoadingNodes(const LoadingNodes&) = delete;
        LoadingNodes& operator=(const LoadingNodes&) = delete;
    };
    MediaElementPlayer* ensure_media_player(Node* node);
    void run_timers(double advance_ms, int64_t budget_ms, bool run_frames = true);
    // Media elements, see media_elements.cc
    struct PendingMediaFetch {
        uint32_t node_id = 0;
        std::string url;
    };
    struct MediaTask {
        NodeRef node;
        enum class Kind : uint8_t { Tell, Settle, Select, Load, Seek } kind = Kind::Tell;
        const char* type = nullptr;  // of the event
        const char* error = "";      // what the promises of play() get, up to the one with the number `plays`
        uint64_t plays = 0;
    };
    std::deque<MediaTask> _media_tasks;
    bool _in_media_task = false;
    uint64_t _plays = 0; // calls of play()
    MediaElementPlayer* player_of(const Node* n) const;
    void tell_media(const NodeRef& n, const char* type);
    void settle_plays(const NodeRef& n, const char* type, const char* error = "");
    void drop_media_tasks(const Node& n, MediaTask::Kind kind);
    void run_media_tasks();
    void take_media_sources();
    void reset_media(const NodeRef& n, bool asked = false);
    void choose_source(const NodeRef& n, MediaElementPlayer& mp);
    void select_source(const NodeRef& n, MediaElementPlayer& mp);
    void consider_media(const NodeRef& n);
    void note_media(const NodeRef& n);
    bool play_media(const NodeRef& n);
    void pause_media(const NodeRef& n);
    void toggle_playback(const NodeRef& n);
    static int told_ready(const MediaElementPlayer& mp);
    void seek_media(const NodeRef& n, double seconds);
    std::string media_source(const Node& node, const MediaElementPlayer& player, const Url& base, std::string& mime_hint) const;
    void load_media_element(const NodeRef& node, bool allow_async);
    bool take_media_answer(const PendingMediaFetch& asked, const uint8_t* data, size_t size, bool origin_clean);
    void pause_removed_media();
    void load_inserted_media();
    void collect_media_elements(bool load = true);
    void start_stream(const NodeRef& n, MediaElementPlayer& mp, const std::string& stream);
    bool draw_stream(const NodeRef& n, const std::string& stream, MediaElementPlayer* mp);
    void send_video_frames();
    void send_cues();
    std::string media_operation(Node* node, std::string_view op, std::string_view arg);
    void clamp_scroll(bool allow_overscroll = false);
    void focus_node(NodeRef target);
    Node* focus_delegate(Node& root, bool dialog);
    bool can_focus(const Node* n); // HTML 6.6.2: also asks if it is shown
    void clear_active_state();
    void set_active_state(Node* node);
    DomPointerEvent make_pointer_event(const Node* target, float sx, float sy, float dx, float dy, int button,
                                       uint32_t buttons, int64_t pid, const char* ptype,
                                       bool ctrl, bool shift, bool alt, bool meta,
                                       int detail, Node* related) const;
    DomKeyboardEvent make_keyboard_event(const InputEvent& ev) const;
    void flush_layout();
    bool show_near_content();               // content-visibility: auto; true if there is more to lay out now
    void show_content_of(const Node& n);    // a script asks for its place
    void view_moved();
    bool snap(const LayoutBox& scroller, const ScrollStyle& how, Rect port, const Rect& range, float& x, float& y) const;
    bool snap_after_layout();
    bool snap_to_rest(Node& n); // after the user scrolled; true if it moves on
    float _last_near_check_y = 0.0f;
    void report_truncated_layout(const LayoutBox* root);
    bool layout_has_dead_nodes() const { return _layout_node_died && _doc && _doc->dirty_layout; }
    // The layout tree holds raw node pointers: look nodes up through this, not through _layout.
    Node* hit_node(float doc_x, float doc_y);
    // The same, continued into the document of a frame. Coordinates are always the page's.
    Node* hit_test_page(float doc_x, float doc_y);
    // Frame that shows the document of n, null for nodes of the page; x and y move into the frame
    const IframeState* frame_of(const Node* n, Node** element = nullptr, float* x = nullptr, float* y = nullptr) const;
    // Box of a node of the page or a frame; x and y move into its document
    const LayoutBox* box_of(const Node* n, float& x, float& y) const;
    // A document never sees the nodes of another one: its frame element or nothing instead
    Node* related_for(const Node* target, Node* related) const;
    // n and all its ancestors, from a frame on to the page
    std::vector<NodeRef> hover_path(Node* n) const;
    void update_hover(int mx, int my, const InputEvent* src_ev = nullptr);
    void handle_mouse_down(const InputEvent& ev);
    void handle_mouse_up(const InputEvent& ev);
    void handle_click(int mx, int my, bool from_touch = false);
    void activate_element(NodeRef hit, const InputEvent& ev, float dx, float dy);
    ClickActivation begin_activation(Node* hit, bool bubbles, bool composed);
    void end_activation(ClickActivation& act, bool prevented, bool by_script);
    void open_control(NodeRef cur, float dx, float dy);
    void handle_key_event(const InputEvent& ev, bool is_down);
    void handle_text_input(const InputEvent& ev);
    void cycle_focus(bool backwards);
    void submit_form(NodeRef form, NodeRef submitter, bool fire_event, bool defer = false, ClickActivation::Tab tab = ClickActivation::Tab::Same);
    void reset_form(NodeRef form);
    void choose_option(NodeRef select, int index);
    void commit_change(NodeRef control);
    void show_validation_message(NodeRef control, const std::string& message); // none if it is empty
    size_t field_position(Node* field, float x, float y); // what is at this place of the page
    void select_in_field(NodeRef field, size_t anchor, size_t caret);
    void reveal_caret(Node& field);
    std::pair<size_t, size_t> field_unit_at(Node* field, float x, float y);
    void drag_in_field(float x, float y);
    bool edit_field(NodeRef field, size_t from, size_t to, std::string_view text, const char* input_type);
    void handle_field_key(NodeRef field, const InputEvent& ev);
    bool select_popup_rect(Rect& out_rect, std::vector<Node*>& out_opts) const;

    struct DomPoint {
        NodeRef node;
        size_t  offset = 0; // UTF-8 byte offset in Text node, or child index in Element node
    };
    // Goes with the changes of the DOM, as the ranges of scripts do
    struct SelectionEnd : LivePoint {
        SelectionEnd() : LivePoint(Unit::Bytes) {}
        SelectionEnd& operator=(const DomPoint& p) {
            set(p.node.get(), p.offset);
            return *this;
        }
        operator DomPoint() const { return {node(), offset()}; }
    };
    struct PageSelection {
        SelectionEnd anchor;
        SelectionEnd focus;
        bool  active = false;
        bool  dragging = false;
    };
    struct DragDropState {
        NodeRef candidate;
        NodeRef source;
        NodeRef current_target;
        float   start_x = 0.0f;
        float   start_y = 0.0f;
        bool    pending = false;
        bool    active = false;
        bool    drop_accepted = false;
    };
    struct MappedTextRun {
        const InlineRun* run = nullptr;
        const LayoutBox* box = nullptr;
        Node*  text_node = nullptr;
        size_t run_byte_start = 0;
        size_t run_byte_end = 0;
        size_t text_byte_start = 0;
        size_t text_byte_end = 0;
        Rect   rect;
    };
    struct DatalistOption {
        std::string value;
        std::string label;
    };

    // With a scope only the text in it; `from` is a box that has all of that, else the whole page
    void collect_mapped_text_runs(std::vector<MappedTextRun>& out, const Node* scope = nullptr, const LayoutBox* from = nullptr) const;
    static size_t run_byte(const MappedTextRun& m, size_t at);
    void text_rects(const LayoutBox& layout, const Node& text, size_t from, size_t to, std::vector<Rect>& out) const;
    bool hit_test_text_point(float doc_x, float doc_y, DomPoint& out, const Node* scope = nullptr);
    void sync_selection_to_js(bool fire_selectionchange = true);
    void clear_page_selection(bool fire_selectionchange = true);
    void recompute_selection_visuals();
    bool compute_contenteditable_caret(Rect& out_rect, Color& out_color) const;
    void move_contenteditable_caret(Node* host, KeyCode key, bool extend_selection);
    bool delete_selection_in_host(Node* host);
    bool handle_contenteditable_text_input(NodeRef host, std::string_view text,
                                           std::string_view input_type = "insertText");
    bool handle_contenteditable_key(NodeRef host, const InputEvent& ev);
    bool datalist_popup_rect(Rect& out_rect, std::vector<DatalistOption>& out_opts) const;
    void refresh_datalist_popup(Node* input);
    bool picker_popup_rect(Rect& out_rect) const;
    bool handle_picker_click(float mx, float my);
    bool apply_modern_input_value(NodeRef input, std::string_view next_val, bool fire_change);
    bool handle_modern_input_key(NodeRef input, const InputEvent& ev);
    bool handle_modern_input_text(NodeRef input, std::string_view text);
    void handle_touch_down(const InputEvent& ev);
    void handle_touch_move(const InputEvent& ev);
    void handle_touch_up(const InputEvent& ev, bool cancelled);
    ActiveTouch* find_touch(int64_t id);
    bool send_touch(int64_t id, std::string_view type, std::string_view pointer_type, const InputEvent& ev, bool cancelable);
    void start_panning(int64_t id, const InputEvent& ev);

    // What it shares with the other pages, under the same names
    Browser& _browser;
    BrowserShared& _shared;
    decltype(BrowserShared::_w)& _w = _shared._w;
    decltype(BrowserShared::_h)& _h = _shared._h;
    decltype(BrowserShared::_headless)& _headless = _shared._headless;
    decltype(BrowserShared::_profile)& _profile = _shared._profile;
    decltype(BrowserShared::_dpr)& _dpr = _shared._dpr;
    PageHttp _http{_shared._http};
    decltype(BrowserShared::_fonts_holder)& _fonts_holder = _shared._fonts_holder;
    decltype(BrowserShared::_sw)& _sw = _shared._sw;
    decltype(BrowserShared::_tiles)& _tiles = _shared._tiles;
    decltype(BrowserShared::_on_gpu)& _on_gpu = _shared._on_gpu;
    decltype(BrowserShared::_dialogs)& _dialogs = _shared._dialogs;
    decltype(BrowserShared::_handlers)& _handlers = _shared._handlers;
    decltype(BrowserShared::_tabs)& _tabs = _shared._tabs;
    decltype(BrowserShared::_active_tab)& _active_tab = _shared._active_tab;
    decltype(BrowserShared::_autocomplete_items)& _autocomplete_items = _shared._autocomplete_items;
    decltype(BrowserShared::_autocomplete_idx)& _autocomplete_idx = _shared._autocomplete_idx;
    decltype(BrowserShared::_devtools_open)& _devtools_open = _shared._devtools_open;
    decltype(BrowserShared::_download_dir)& _download_dir = _shared._download_dir;
    decltype(BrowserShared::_downloads)& _downloads = _shared._downloads;
    decltype(BrowserShared::_banner_text)& _banner_text = _shared._banner_text;
    decltype(BrowserShared::_banner_timer_sec)& _banner_timer_sec = _shared._banner_timer_sec;
    decltype(BrowserShared::_chrome_cmds)& _chrome_cmds = _shared._chrome_cmds;
    decltype(BrowserShared::_dirty_chrome)& _dirty_chrome = _shared._dirty_chrome;
    decltype(BrowserShared::_dirty_present)& _dirty_present = _shared._dirty_present;
    decltype(BrowserShared::_url_focused)& _url_focused = _shared._url_focused;
    decltype(BrowserShared::_address)& _address = _shared._address;
    decltype(BrowserShared::_on_progress)& _on_progress = _shared._on_progress;
    decltype(BrowserShared::_on_begin_navigation)& _on_begin_navigation = _shared._on_begin_navigation;
    uint64_t& _dl_gen = _shared._dl_gen;
    FontEngine& _fonts = _shared._fonts;
    decltype(BrowserShared::_is_cancelled)& _is_cancelled = _shared._is_cancelled;
    decltype(BrowserShared::_page_is_left)& _page_is_left = _shared._page_is_left;
    decltype(BrowserShared::_bg_downloads)& _bg_downloads = _shared._bg_downloads;
    bool  _destroying = false;
    bool _in_layout_query = false;
    bool _truncated_layout_reported = false;
    bool _retry_truncated_layout = false;
    bool _layout_node_died = false;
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

    FetchQueue _js_fetches{[this](const HttpRequest& req, CancelToken cancel, const HttpBodySink* sink) {
        if (req.policy.destination == RequestDestination::Script) return HttpResponse(*_http.fetch_shared(req, 20, cancel)); // it may be on its way already
        return _http.fetch_for_page(req, 20, cancel, sink);
    }, 256, 6, [this](const Url& url) { return _http.all().has_h2_session(url); }};
    const uint32_t _id = _fonts.new_page(); // of this page, in what it shares with the others
    mutable PageGlyphs _glyphs{_fonts};
    JsEngine   _js{_shared._world};
    std::unordered_map<uint32_t, std::unique_ptr<MediaElementPlayer>> _media_players;
    BrowserMediaSession _media_session;
    std::unordered_map<uint32_t, std::string> _attached_streams;
    struct IframeState {
        std::string loaded_key;
        uint32_t loaded_nav_gen = 0;
        Url url;
        Url base_url;
        Url around_base; // without the <base> of the document
        int width = 0; // the last one, if it is hidden
        int height = 0;
        std::vector<Stylesheet> sheets;
        std::vector<std::string> loaded_sheet_keys;
        bool sheets_synced = false;
        bool sheets_came = false; // since the last restyle
        size_t sheet_events_seen = 0;
        bool load_event = false; // a blank document with an address fires it once
        bool load_waits = false; // its document was read, load follows its images and frames
        bool retry_truncated_layout = false; // see _retry_truncated_layout
        bool scroll_to_fragment = false;     // at the next layout
        float scroll_y = 0.0f;
        float window_scroll_y = 0.0f;        // what its script knows
        bool animated = false;               // only its animations went on since it was drawn
        float max_scroll_y() const;
        std::shared_ptr<Document> doc_keepalive;
        std::shared_ptr<DocumentParser> parser; // while its markup is read
        StyleMap styles;
        std::unique_ptr<LayoutBox> layout;
        StyleRuleCache rule_cache;
        ImageCache images;
        std::unordered_set<std::string> attempted_images;
        EffectWatch watch;
    };
    IframeState* frame_state(const Document& doc);
    // The policies in force for what a document loads and runs; 0 = the page
    struct DocumentPolicies {
        DocumentCsp all;
        std::deque<DocumentCsp> before; // without the <meta> policies from the first, second ... on
    };
    DocumentPolicies& policies_of(uint32_t document_id);
    DocumentCsp& csp_of(uint32_t document_id) { return policies_of(document_id).all; }
    DocumentCsp& csp_of(const Document& doc) { return csp_of(policy_document(doc)); }
    const DocumentCsp& csp_of(const Node& element); // a script or sheet does not meet those of a <meta> behind it
    uint32_t policy_document(const Document& doc) const { return &doc == _doc.get() || !doc.root ? 0u : static_cast<uint32_t>(doc.root->id); }
    DocumentCsp csp_of(const JsHttpRequest& req); // also that of a Worker
    // The one check of a request; then it holds for redirects, too. False = refused, and the console knows
    bool csp_admits(const DocumentCsp& csp, HttpRequest& req, std::string_view nonce = {}, bool parser_inserted = true);
    bool csp_admits(HttpRequest& req, const Node& element);
    bool sync_iframe_stylesheets(Node* iframe_node, IframeState& st, int64_t deadline_ms);
    void frame_size(const Node& frame, int& w, int& h) const;
    const LayoutBox* layout_around(const Node& n) const;
    bool fit_frame(Node& frame, IframeState& st); // true = has another size now
    void lay_out_frame(Node& frame, IframeState& st);
    void draw_frame(Node& frame, IframeState& st);
    OwnLayer own_layers(EffectWatch& watch); // for the next display list of that document

    // `client` is the URL of the document that causes the request, `document` its root node id (0 = the page)
    HttpRequest page_request(const Url& url, RequestDestination dest, RequestMode mode, const Url& client,
                             ReferrerPolicy referrer_policy, uint32_t document);
    HttpRequest page_request(const Url& url, RequestDestination dest, RequestMode mode = RequestMode::NoCors) {
        return page_request(url, dest, mode, client_url(0), _referrer_policy, 0u);
    }
    static RequestPolicy navigation_policy(const Url& client, ReferrerPolicy referrer_policy);
    // fetch() and XHR of a script; fetch_for_page() in between checks the policy
    bool prepare_page_fetch(const JsHttpRequest& req, const Url& u, HttpRequest& out);
    static bool convert_page_response(HttpResponse&& res, JsHttpResponse& out);
    uint32_t node_document_id(const Node& n) const;
    void set_pending_nav_client(uint32_t document_id);
    // A link or form that navigates a frame: replaces the src of the element until that is set again
    struct FrameNavigation {
        uint32_t nav_gen = 0;
        uint32_t client_document = 0;
        HttpRequest req;
        std::shared_ptr<const BlobFile> file; // of a blob: address
        std::string markup;                   // that a javascript: address gave, with the policies of its document
        std::optional<DocumentCsp> policies;
        ReferrerPolicy referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin;
    };
    std::unordered_map<uint32_t, FrameNavigation> _frame_navs; // by iframe id
    struct FrameBase {
        uint32_t nav_gen = 0;
        Url url;
    };
    std::unordered_map<uint32_t, FrameBase> _frame_bases; // by iframe id: of frames that were to load when the address around them changed
    Url base_around(const Node& frame) const;
    struct PendingNavigation;
    enum class Navigable { Page, Frame, NewTab, Blocked };
    struct Place {
        Navigable to = Navigable::Blocked;
        Page* page = nullptr;  // which page; not with NewTab
        Node* frame = nullptr; // in that
    };
    Node* containing_frame(const Document* doc) const;
    bool in_page(const Node& n) const;
    bool frame_allows(const Node* frame, std::string_view token) const; // its sandbox and those around it
    bool is_user_active(const Document* doc) const; // not null for that of a frame
    bool may_navigate_top(const Node* frame) const;
    bool script_may_navigate_frame(uint32_t document_id, const Node& frame) const;
    bool script_may_navigate_page() const; // the script that runs now
    Url document_base(const Node& n, bool own = true) const; // `own` = with its <base>
    Place choose_navigable(const Node& from, std::string_view target);
    Place find_window(const Node& from, std::string_view name);
    bool knows_window(const Node& from, Page& other, Node* frame);
    bool may_open_window(const Node& from);
    JsEngine::WindowHandlers window_handlers();
    uint32_t open_window(const Node& from, const JsEngine::WindowAsk& ask);
    Page& new_window(const Node& from, std::string_view target, bool keeps_opener, bool front = true, const Url& blank = Url::parse("about:blank"));
    void start_blank(Page& maker, const Node& from, bool keeps_opener, const Url& url);
    void ask_script_address(const Place& at, std::string_view url, uint32_t client, Page& source);
    void run_script_addresses();
    void run_script_address(const ScriptAddress& a);
    void go_to(const Place& at, PendingNavigation nav, Page& source, uint32_t client);
    void navigate_window(uint32_t page, Node* frame, std::string_view url, bool replace);
    void close_window(uint32_t number);
    void focus_window(uint32_t number);
    uint32_t _opened_by = 0; // id of the page
    enum class OpenerPolicy { UnsafeNone, SameOrigin, SameOriginAllowPopups, NoopenerAllowPopups };
    OpenerPolicy _opener_policy = OpenerPolicy::UnsafeNone;
    static OpenerPolicy parse_opener_policy(std::string_view header, const Url& url);
    void enter_opener_policy(OpenerPolicy next, const Url& url);
    std::string _window_kept; // JsEngine::take_window(), until the next document is there
    Sandbox _window_sandbox; // of whoever opened this window, for all its documents
    std::optional<DocumentMaker> _maker, _next_maker; // of the document if its address has no origin; for the next load_html()
    void start_navigation(PendingNavigation nav, const Node& from, std::string_view target, ClickActivation::Tab tab = ClickActivation::Tab::Same);
    void show_in_frame(Node& frame, const std::string& fragment); // a place in its document, at the next layout
    void navigate_frame(Node& frame, const PendingNavigation& nav, uint32_t client_document, Page* source = nullptr);
    Url client_base(uint32_t document_id) const;
    struct PageDialogs {
        int shown = 0;
        bool blocked = false;             // by the user
        std::vector<uint32_t> print_when_loaded; // documents
    } _page_dialogs;
    std::vector<ProtocolHandlers::Entry> _asked_handlers; // for the next tick
    void protocol_handler(std::string scheme, std::string url, bool add);
    void ask_for_handlers();
    Url openable(Url url, std::string_view written) const; // the page for an address of another kind, if the user allowed one
    bool _hidden = false;
    uint64_t _seen = 0;       // the higher, the later
    bool _typed = false;      // by the user, into this document
    bool may_be_given_up();
    std::unique_ptr<KeptPage> give_up();
    bool _closed = false;     // its tab is gone, a function of it may still run
    float _behind_sec = 0.0f; // since it was seen last
    struct WindowFit {
        int w = 0, h = 0;
        float dpr = 0.0f, bars = 0.0f;
        DeviceProfile profile = DeviceProfile::Desktop;
        bool operator==(const WindowFit&) const = default;
    } _fit; // that it was laid out for
    WindowFit window_fit() const { return {_w, _h, _dpr, chrome_height(), _profile}; }
    void fit_window();
    void fit_if_changed() { if (_fit != window_fit()) fit_window(); }
    void come_to_front();
    bool in_front() const;
    bool is_cancelled() const;
    void report_progress(float done, bool has_content);
    void tell_navigation(const std::string& url);
    void go_behind();
    void set_wakeup(const BrowserShared::AsyncWakeupCallback& cb);
    void tick_behind(float dt_sec);
    bool step_page(float dt, bool& left);
    bool is_audible() const;
    Url shown_url() const; // also of a document that is on its way
    int _unloading = 0; // beforeunload, pagehide or unload run: no dialogs
    JsEngine::DialogResult script_dialog(const JsEngine::DialogCall& call);
    DialogAnswer ask(Dialog d);
    Node* frame_of_document(uint32_t document_id) const; // null for the page and unknown ones
    void print(uint32_t document_id);
    void print_loaded(uint32_t document_id); // that waited for the load event
    using FetchedMap = std::unordered_map<std::string, std::shared_ptr<const HttpResponse>>; // by URL
    FetchedMap fetch_resources(const std::vector<HttpRequest>& reqs, int max_concurrent);
    std::unordered_map<uint32_t, IframeState> _iframes;

    Url _current_url;
    Url _base_url;
    DocumentPolicies _csp; // of the page, without the <meta> elements not taken in yet: see policies_of()
    ReferrerPolicy _referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin;
    std::string _referrer; // of the document that is loaded
    int64_t _last_modified = 0; // of it as well
    uint64_t _cookies_seen = 0; // number of changes that scripts know
    std::vector<SessionEntry> _history;
    int _history_idx = -1;
    uint64_t _last_document = 0;
    struct Arrival { // how the document came, for navigation.activation
        const char* kind = "push";
        std::optional<SessionEntry> entry, from;
    } _arrival, _next_arrival;
    uint64_t _focus_changes = 0;
    void name_entry(SessionEntry& e);
    SessionEntry& shown_entry(); // begins the history of a page that was not loaded from an address
    void leave_entry(const char* kind);
    void step_in_document();
    JsEngine::NavigationHandlers navigation_handlers();
    int navigation_entries(std::vector<JsEngine::NavigationEntry>& out);
    float _restore_scroll_y = -1.0f;  // at the next layout that is long enough
    float _restored_scroll_y = 0.0f;  // what it came to so far
    uint64_t _restore_requests = 0;   // _scroll_requests then
    void restore_scroll_to(float y);
    void restore_scroll();

    std::unique_ptr<Document> _doc;
    std::vector<Stylesheet> _author_sheets;
    std::vector<std::string> _loaded_sheet_keys;
    static constexpr size_t kMaxParsedSheetCache = 64;
    struct CachedSheetEntry {
        Stylesheet sheet;
        std::list<std::string>::iterator lru_it;
    };
    std::list<std::string> _sheet_cache_lru;
    std::unordered_map<std::string, CachedSheetEntry> _parsed_sheet_cache;
    bool _sheets_synced = false;
    bool _fonts_synced = false;
    bool _layout_notified = false;
    StyleMap _styles;
    StyleMap _hidden_styles; // below display: none, for scripts that ask; until styles change
    StyleMap _boxless_styles; // the same with the pseudo-elements that have no box
    StyleRuleCache _style_rule_cache;
    ImageCache _images;
    struct CachedImageEntry {
        std::shared_ptr<Image> image;
        size_t approx_bytes = 0;
        std::list<std::string>::iterator lru_it;
    };
    std::list<std::string> _cross_nav_img_lru;
    std::unordered_map<std::string, CachedImageEntry> _cross_nav_images;
    size_t _cross_nav_img_bytes = 0;
    bool _has_deferred_lazy_images = false;
    bool _image_events_due = false;
    float _last_lazy_check_scroll_y = 0.0f;
    std::unique_ptr<LayoutBox> _layout;
    LayoutStats _layout_stats;
    void make_next_layout(Document& doc, const StyleMap& styles, const ImageCache& images, float w, float h, std::unique_ptr<LayoutBox>& layout, uint64_t& fonts);
    uint64_t _layout_fonts = 0; // FontEngine::state() for _layout
    std::shared_ptr<DisplayList> _page_dl = std::make_shared<DisplayList>();
    std::shared_ptr<DisplayList> _paint_seen; // by note_first_paint()
    bool _first_paint = false, _first_content = false;
    std::shared_ptr<ResourceLog> _resources; // the requests of this page that ended
    std::shared_ptr<const DisplayList> _page_dl_snap;
    EffectWatch _effect_watch;
    std::shared_ptr<const std::vector<ScrollableRegion>> _scrollable_regions_snap;
    std::vector<const Node*> _animated_nodes; // outer ones first
    std::unordered_map<const Node*, AnimatedElement> _animations;
    std::map<uint64_t, ScriptAnimation> _script_animations; // later ones win
    std::unordered_map<const Node*, std::vector<uint64_t>> _script_animated;
    std::vector<uint64_t> _script_ends; // to be told to the page
    struct StyleAnimationEnd { NodeRef node; uint64_t number = 0; bool canceled = false; };
    std::vector<StyleAnimationEnd> _style_ends;
    uint64_t _script_animation_id = 0;
    std::vector<AnimationEvent> _animation_events;
    std::unordered_map<const Node*, ElementTransitions> _transitions;
    struct KeptSvgHits {
        NodeRef node;
        uint64_t svg_gen = 0, names_gen = 0, fonts_gen = 0;
        SvgView view;
        std::unique_ptr<SvgHits> hits;
    };
    std::unordered_map<uint32_t, KeptSvgHits> _svg_hits; // of those that the pointer was over
    const LayoutBox::InsideSvg _inside_svg = [this](const auto& box, float x, float y, auto* all, const auto& foreign) { return hit_svg(box, x, y, all, foreign); };
    std::unordered_set<const Node*> _svg_shown;   // those with Node::svg_shown
    std::unordered_set<const Node*> _marked_svgs; // whose picture is not up to date
    std::unique_ptr<SvgUsers> _svg_users;         // of the current layout

    struct PendingImageFetch {
        std::string raw_key;
        std::string resolved_url;
        uint32_t frame = 0;      // the <iframe> that shows it, 0 for the page
        uint32_t js_node_id = 0; // non-zero for async JS HTMLImageElement.src loads
        bool delays_load = true; // the load event of the document; not if loading=lazy
        int64_t since = 0;
    };
    // A script that no parser waits for. It runs once it is there; with in_order after those before it in its document
    struct PendingScript {
        NodeRef node;
        uint32_t frame = 0;    // the <iframe>, 0 for the page
        uint32_t document = 0; // id of its root
        bool is_module = false;
        bool in_order = false;
        std::string url;
        int64_t since = 0;
        uint64_t fetch = 0; // 0 when that has ended
        std::shared_ptr<const HttpResponse> response = {}; // null if it failed
    };

    std::unordered_set<std::string> _seen_module_urls;
    std::unordered_map<uint32_t, size_t> _fired_sheets; // by node id, with a hash of the source
    size_t _sheet_events_seen = 0;
    std::unordered_set<std::string> _failed_sheet_urls;
    std::unordered_set<std::string> _prefetched_modulepreload_urls;
    std::unordered_set<std::string> _attempted_image_keys;
    std::vector<CssFont> _css_fonts;
    std::unordered_map<std::string, uint64_t> _css_font_numbers; // the same rule keeps its number
    std::map<uint64_t, ScriptFont> _script_fonts;
    uint64_t _font_number = 0;
    std::map<uint32_t, uint64_t> _font_watch; // frames to be told of changes, and the last one told
    struct FontSource { uint32_t frame = 0; std::string url; };
    std::unordered_map<std::string, FontSource> _font_sources; // by what the font engine calls them
    uint64_t _page_number = 0; // of the one that is loaded
    std::unordered_set<std::string> _failed_image_urls;
    // URL of the document that causes a request: 0 = the page, else the root node id of a frame's document.
    // Invalid, which means an opaque origin, for sandboxed and unknown documents.
    const Url& client_url(uint32_t document_id) const;
    const Url& around() const { return _maker ? _maker->base : _current_url; } // what the addresses in the page are relative to without a <base>
    ReferrerPolicy client_referrer_policy(uint32_t document_id) const;
    std::unordered_map<uint32_t, ReferrerPolicy> _frame_referrer_policies; // of the documents in _frame_urls
    std::unordered_map<uint32_t, DocumentPolicies> _frame_csps;
    std::unordered_map<uint32_t, Url> _frame_urls; // kept while timers of replaced documents run
    std::unordered_map<uint64_t, PendingImageFetch> _pending_async_images;
    std::unordered_map<uint32_t, uint64_t> _image_loads; // <img> node of a script to its last fetch
    std::unordered_map<uint64_t, std::string> _pending_async_fonts; // URLs
    std::vector<PendingScript> _pending_scripts; // as they were inserted
    bool _runs_arrived_scripts = false;
    std::unordered_map<uint64_t, PendingMediaFetch> _pending_async_media;
    std::unordered_map<uint64_t, std::pair<std::string, std::string>> _pending_async_downloads;
    bool                            _initial_load_done = false;
    bool                            _images_left_out = false; // by the time limit of the load
    int64_t                         _load_start_ms = 0;
    int64_t                         _last_load_ms = 0;
    int64_t                         _iframe_load_ms = 0;
    size_t                          _total_ext_scripts = 0;

    // Multi-Tab UI state
    std::string                     _active_html_source;
    std::shared_ptr<SessionAreas>   _session; // of its tab

    // Find-in-Page state
    bool                            _find_open = false;
    bool                            _find_focused = false;
    std::string                     _find_query;
    std::vector<FindMatch>          _find_matches;
    int                             _find_active = -1;

    // Bookmarks, Persistent History & Autocomplete

    // Context Menu state
    bool                            _ctx_open = false;
    float                           _ctx_x = 0.0f;
    float                           _ctx_y = 0.0f;
    int                             _ctx_hover = -1;
    std::vector<ContextMenuItem>    _ctx_items;
    std::string                     _ctx_link_url;
    std::string                     _ctx_image_url;
    std::string                     _ctx_copy_text;

    // DevTools Drawer & Console state
    std::vector<std::string>        _console_logs;

    // Download Manager & Status Banner

    std::vector<DrawCmd>            _overlay_cmds;

    float _scroll_x = 0.0f, _target_scroll_x = 0.0f;
    float _scroll_y = 0.0f, _target_scroll_y = 0.0f;
    float _vel_x = 0.0f, _vel_y = 0.0f;
    float _overscroll_x = 0.0f, _overscroll_y = 0.0f;
    int   _scroll_dir = 1; // +1 down, -1 up (biases overscan pre-rendering)
    float _content_w = 0.0f;
    float _content_h = 0.0f;
    Node* _hovered_node = nullptr;
    Node* _active_node = nullptr;
    std::vector<NodeRef> _hover_path, _active_path; // where the states are set, also after the leaf is gone
    Node* _mousedown_node = nullptr;
    Node* _scrubbing_media = nullptr;
    Node* _dragging_range = nullptr;
    struct Resizing {
        NodeRef node;
        float x = 0.0f, y = 0.0f;                    // the pointer at the press, in the page
        float w = 0.0f, h = 0.0f;                    // the size of the style then, below 0 for an axis that stays
        bool left = false;                           // the grip is at the left
    } _resizing;                                     // by the grip of `resize`
    bool start_resizing(Node* hit, float x, float y);
    void resize_to(float x, float y);
    NodeRef _dragging_field;                         // whose text is being selected
    enum class SelectBy : uint8_t { Character, Word, Line };
    SelectBy _field_unit = SelectBy::Character;
    size_t _field_from = 0, _field_to = 0;           // the unit that was pressed
    float _caret_column = -1.0f;                     // where Up and Down go to; below 0: where the caret is
    Node* _open_select = nullptr;
    int   _open_select_hover = -1;
    Node* _open_datalist = nullptr;
    int   _open_datalist_hover = -1;
    Node* _open_picker = nullptr;
    NodeRef _invalid_control; // the message of a form that could not be sent, and its control
    std::string _invalid_message;
    float _invalid_shown_s = 0.0f;
    int   _picker_segment = 2; // date: 0=Y,1=M,2=D; time: 0=H,1=M
    int   _picker_view_year = 2026;
    int   _picker_view_month = 1;
    std::string _picker_type_buf;
    PageSelection _selection;
    std::vector<Rect> _selection_rects;
    Rect  _ce_caret_rect{};
    bool  _has_ce_caret = false;
    DragDropState _dnd;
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
    NodeRef  _pan_target;            // where the last touch began
    bool     _pan_in_container = false;
    bool     _pinch_active = false;
    float    _pinch_prev_dist = 0.0f;
    float    _pinch_prev_mid_x = 0.0f, _pinch_prev_mid_y = 0.0f;
    uint64_t _last_tap_ms = 0;
    float    _last_tap_x = 0.0f, _last_tap_y = 0.0f;
    uint64_t _synthetic_ms = 0;
    double   _anim_time_sec = 0.0;
    double   _timeline_ms = 0.0; // of document.timeline, performance.now() at the last frame
    double   _load_ms = 0.0; // what the CSS animations have to go on during pass_load_time()
    void     begin_frame(double at_ms);
    void     catch_up_timeline();
    bool     _has_active_animations = false;
    bool     _scroll_driven = false; // an animation goes by a scroller
    bool     _has_animated_images = false;
    bool     _pending_interactive_iframes = false;
    bool _frames_left = false; // load_iframes() had no time for all of them, or put them off until the page is there
    std::shared_ptr<DocumentParser> _parser; // while the page's markup is read
    Url _meta_refresh;
    bool _parsing = false;            // scripts of the markup without defer are still due
    bool _loaded = false;             // after its load event
    bool _load_event_pending = false; // the document is parsed, its load event is still due
    struct PendingNavigation {
        enum class Kind { None, Get, PostForm, Reload, Traverse, Markup }; // Markup: `body` in place of this document
        Kind kind = Kind::None;
        struct Step {
            int delta = 0;
            std::string key = {}; // of the entry to go to, in place of delta
            bool asked = false;   // the page agreed already
        };
        std::vector<Step> steps; // Traverse: one call of a script after the other
        Url url;
        std::string body;
        std::string content_type;
        bool push_history = true;
        bool fragment = false; // the address has a "#", even with nothing after it
        bool push_same = false; // another entry also for the address that is shown
        bool ask = false;       // the page's Navigation API, before it begins
        bool by_user = false;
        NodeRef source;         // the link, or the button or form
        std::vector<FormEntry> entries; // of a form with POST
        bool in_frame = false; // `client` is the URL of the frame document that navigates, maybe invalid
        Url client;
        std::optional<ReferrerPolicy> referrer_policy; // of that document or its link
        std::optional<DocumentMaker> maker{};   // for about:blank and blob:
        std::shared_ptr<const BlobFile> file{}; // of a blob: address
    };
    PendingNavigation _pending_nav;
    bool step_target(const PendingNavigation::Step& step, int64_t at, int64_t& to) const;
    bool agreed(const PendingNavigation& nav); // by the page's Navigation API
    int _pending_nav_depth = 0;
    const char* _nav_kind = "navigate"; // of the load that begins, as performance names it
    // A new document that was asked for
    struct Navigation {
        HttpRequest request;
        bool push = true;              // as a new entry of the history
        std::string entry;             // or to the one with this id
        std::string search;            // if there is no such server
        Url typed;                     // what the search is for, and why it did not load
        std::string error;
        const char* kind = "navigate";
        bool by_browser = false;
        float zoom = 0.0f;             // that the user had chosen
        bool discarded = false;        // the document was there before its page was given up
        std::optional<DocumentMaker> maker{};
        std::shared_ptr<const BlobFile> file{};
        uint64_t id = 0;
    };
    std::unique_ptr<Navigation> _document_request; // that runs
    bool request_document(Navigation nav);
    void stop_document_request();
    bool take_document();
    bool yields_to_user(bool by_user) const { return !by_user && _document_request && _document_request->by_browser; } // a script goes nowhere else then
    bool search_instead(Navigation& nav, const HttpResponse& res) const;
    bool show_response(const Navigation& nav, HttpResponse res);
};

// The tabs of a window and what they share. What is not about tabs goes to the page in front
class Browser {
public:
    static constexpr float kChromeHeight = Page::kChromeHeight, kTouchChromeHeight = Page::kTouchChromeHeight;
    static constexpr float kTabBarHeight = Page::kTabBarHeight, kFindBarHeight = Page::kFindBarHeight;
    using LayoutStats = Page::LayoutStats;
    using CancelCheck = BrowserShared::CancelCheck;
    using ProgressCallback = BrowserShared::ProgressCallback;
    using BeginNavigationCallback = BrowserShared::BeginNavigationCallback;
    using AsyncWakeupCallback = BrowserShared::AsyncWakeupCallback;

    Browser(int width = 1280, int height = 800, bool headless = false,
            DeviceProfile profile = DeviceProfile::Desktop,
            std::shared_ptr<FontEngine> shared_fonts = nullptr);
    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;

    Page& page() { return *_page; }
    uint32_t page_id() const { return _page->_id; } // no two pages have the same
    const Page& page() const { return *_page; }

    void set_progress_callback(ProgressCallback cb) { _shared._on_progress = std::move(cb); }
    void set_begin_navigation_callback(BeginNavigationCallback cb) { _shared._on_begin_navigation = std::move(cb); }
    void set_cancel_check(CancelCheck cb) { _shared._is_cancelled = std::move(cb); }
    // Ends a script that keeps the user from another tab; the load of the page goes on
    void set_leave_check(CancelCheck cb) { _shared._page_is_left = std::move(cb); }
    // The same for a page behind, which keeps the user from everything
    void set_wait_check(CancelCheck cb) { _shared._user_waits = std::move(cb); }
    void set_async_wakeup_callback(AsyncWakeupCallback cb);
    // Without one nobody can be asked: confirm() is false, prompt() null, and a page is left without a question
    void set_dialog_handler(DialogHandler cb) { _shared._dialogs = std::move(cb); }
    void set_on_gpu(bool on) { _shared._on_gpu = on; } // effects that change get a layer of their own, which the GPU draws

    // Multi-Tab UI
    size_t tab_count() const { return _shared._tabs.size(); }
    int active_tab_index() const { return _shared._active_tab; }
    const std::vector<TabState>& tabs() const { return _shared._tabs; }
    // Title of a tab, or where it is; the active tab follows its document
    std::string tab_label(size_t index) const;
    int new_tab(std::string_view url = kHomePage, bool switch_to = true, const RequestPolicy& policy = {});
    void close_tab(int index = -1);
    Page* page_of_window(uint32_t number) const; // null if there is none
    Page* page_by_id(uint32_t id) const;
    int tab_of(const Page* page) const; // -1 if it is in none
    std::vector<Page*> pages() const;
    Page& open_window(Page& maker, const Node& from, std::string name, bool keeps_opener, bool front, const Url& blank);
    void close_soon(uint32_t id) { _close_asked.push_back(id); } // from a script
    void show_soon(uint32_t id) { _front_asked = id; }
    void switch_tab(int index);
    void cycle_tab(bool backwards = false);

    // Bookmarks, Persistent History & URL Autocomplete
    void set_config_dir(std::string_view dir);
    bool is_bookmarked(std::string_view url) const;
    bool is_current_bookmarked() const;
    bool toggle_bookmark();
    const std::vector<BookmarkEntry>& bookmarks() const { return _shared._bookmarks; }
    const std::vector<HistoryEntry>& browsing_history() const { return _shared._browsing_history; }
    std::vector<AutocompleteItem> autocomplete_suggestions(std::string_view query, size_t limit = 6) const;

    void set_download_dir(std::string_view dir);
    const std::string& download_dir() const { return _shared._download_dir; }
    const std::vector<DownloadRecord>& downloads() const { return _shared._downloads; }
    const std::string& status_banner() const { return _shared._banner_text; }

    void set_device_profile(DeviceProfile profile) { _page->set_device_profile(profile); }
    DeviceProfile device_profile() const { return _page->device_profile(); }
    bool is_touch_device() const { return _page->is_touch_device(); }
    void set_dpr(float dpr) { _page->set_dpr(dpr); }
    float dpr() const { return _page->dpr(); }
    bool show_tab_bar() const { return _page->show_tab_bar(); }
    float tab_bar_height() const { return _page->tab_bar_height(); }
    float chrome_height() const { return _page->chrome_height(); }
    bool navigate(std::string_view url_str, bool push_history = true, const RequestPolicy& policy = {}, bool ask = true, std::string_view search = {}) { return _page->navigate(url_str, push_history, policy, ask, search); }
    bool open_typed(std::string_view text) { return _page->open_typed(text); }
    bool load_html(std::string_view html, const Url& base_url, std::string_view csp_header = {}, ReferrerPolicy referrer_policy = ReferrerPolicy::StrictOriginWhenCrossOrigin, Encoding encoding = Encoding::Utf8, std::string_view referrer = {}) { return _page->load_html(html, base_url, csp_header, referrer_policy, encoding, referrer); }
    const DocumentCsp& csp_policy() { return _page->csp_policy(); }
    void go_back() { _page->go_back(); }
    void go_forward() { _page->go_forward(); }
    void reload(bool from_page = false) { _page->reload(from_page); }
    void resize(int width, int height);
    bool handle_event(const InputEvent& ev) { return _page->handle_event(ev); }
    void update() { _page->update(); }
    bool tick_frame(bool allow_idle_prerender = true, float dt_sec = 1.0f / 60.0f);
    bool needs_redraw() const { return _page->needs_redraw(); }
    void set_scroll_x(float x) { _page->set_scroll_x(x); }
    void set_scroll_y(float y) { _page->set_scroll_y(y); }
    void scroll_by(float dy, bool smooth = true) { _page->scroll_by(dy, smooth); }
    void set_zoom(float scale, bool smooth = false) { _page->set_zoom(scale, smooth); }
    float scroll_x() const { return _page->scroll_x(); }
    float scroll_y() const { return _page->scroll_y(); }
    float target_scroll_x() const { return _page->target_scroll_x(); }
    float target_scroll_y() const { return _page->target_scroll_y(); }
    float zoom_scale() const { return _page->zoom_scale(); }
    float target_zoom_scale() const { return _page->target_zoom_scale(); }
    float layout_width() const { return _page->layout_width(); }
    float layout_height() const { return _page->layout_height(); }
    float overscroll_y() const { return _page->overscroll_y(); }
    ViewTransform view_transform() const { return _page->view_transform(); }
    void render_software() { _page->render_software(); }
    void render_gl(GlRenderer& gl) { _page->render_gl(gl); }
    void set_hidden(bool hidden) { _page->set_hidden(hidden); }
    bool close_page(); // with the window: false if the user wants to stay
    bool has_pending_navigation() const { return _page->has_pending_navigation(); }
    bool has_any_pending_navigation() const { return _page->has_any_pending_navigation(); }
    bool flush_pending_navigation() { return _page->flush_pending_navigation(); }
    bool can_go_back() const { return _page->can_go_back(); }
    bool can_go_forward() const { return _page->can_go_forward(); }
    float content_width() const { return _page->content_width(); }
    float content_height() const { return _page->content_height(); }
    float base_zoom() const { return _page->base_zoom(); }
    float zoom_min() const { return _page->zoom_min(); }
    float zoom_max() const { return _page->zoom_max(); }
    bool user_scalable() const { return _page->user_scalable(); }
    void sync_scroll_from_compositor(float sx, float sy, float zoom) { _page->sync_scroll_from_compositor(sx, sy, zoom); }
    void copy_page_display_list(DisplayList& out) const { _page->copy_page_display_list(out); }
    void copy_overlay_cmds(std::vector<DrawCmd>& out) const { _page->copy_overlay_cmds(out); }
    bool has_interactive_overlay() const { return _page->has_interactive_overlay(); }
    std::shared_ptr<const DisplayList> page_display_list_snapshot() const { return _page->page_display_list_snapshot(); }
    std::shared_ptr<const std::vector<ScrollableRegion>> scrollable_regions_snapshot() const { return _page->scrollable_regions_snapshot(); }
    void sync_scroll_regions() { _page->sync_scroll_regions(); }
    std::shared_ptr<const BlockingRegions> wheel_blocking_regions() const { return _page->wheel_blocking_regions(); }
    std::shared_ptr<const BlockingRegions> touch_blocking_regions() const { return _page->touch_blocking_regions(); }
    bool send_wheel(const InputEvent& ev, bool cancelable) { return _page->send_wheel(ev, cancelable); }
    bool scroll_wheel_container(const InputEvent& ev) { return _page->scroll_wheel_container(ev); }
    bool track_touch(const InputEvent& ev, bool cancelable, bool panning) { return _page->track_touch(ev, cancelable, panning); }
    bool pan_container(float dx, float dy) { return _page->pan_container(dx, dy); }
    void tap(float x, float y) { _page->tap(x, y); }
    void open_find() { _page->open_find(); }
    void close_find() { _page->close_find(); }
    bool find_open() const { return _page->find_open(); }
    void set_find_query(std::string_view query) { _page->set_find_query(query); }
    const std::string& find_query() const { return _page->find_query(); }
    void find_next(bool backwards = false) { _page->find_next(backwards); }
    size_t find_match_count() const { return _page->find_match_count(); }
    int find_active_index() const { return _page->find_active_index(); }
    const std::vector<FindMatch>& find_matches() const { return _page->find_matches(); }
    bool context_menu_open() const { return _page->context_menu_open(); }
    const std::vector<ContextMenuItem>& context_menu_items() const { return _page->context_menu_items(); }
    bool execute_context_action(ContextAction action) { return _page->execute_context_action(action); }
    void toggle_devtools() { _page->toggle_devtools(); }
    void set_devtools_open(bool open) { _page->set_devtools_open(open); }
    bool devtools_open() const { return _page->devtools_open(); }
    size_t dom_node_count() const { return _page->dom_node_count(); }
    size_t layout_box_count() const { return _page->layout_box_count(); }
    const std::vector<std::string>& console_messages() const { return _page->console_messages(); }
    size_t active_transition_count() const { return _page->active_transition_count(); }
    bool has_animated_images() const { return _page->has_animated_images(); }
    bool has_active_work() const;
    double next_js_wakeup_ms() const;
    void set_cancel_token(CancelToken token); // for the page in front
    void set_navigate_async(bool on) { _shared._navigate_async = on; } // navigate() and the like return before the answer has come
    bool waits_for_document() const { return _page->_document_request != nullptr; }
    void stop_load() { _page->stop_document_request(); }
    Url shown_url() const { return _page->shown_url(); }
    void set_memory_check(std::function<MemoryState()> check) { _memory_check = std::move(check); }
    void set_quit_token(CancelToken token) { _shared._quit = token; } // for those behind
    const DisplayList& display_list() const { return _page->display_list(); }
    const SoftwareRenderer& software_renderer() const { return _page->software_renderer(); }
    const TileCache& tile_cache() const { return _page->tile_cache(); }
    const Document* document() const { return _page->document(); }
    const LayoutBox* layout_root() const { return _page->layout_root(); }
    const LayoutStats& layout_stats() const { return _page->layout_stats(); }
    static bool& compares_layouts() { return Page::compares_layouts(); }
    const LayoutBox* frame_layout(const Node& frame) const { return _page->frame_layout(frame); }
    Node* focused_node() const { return _page->focused_node(); }
    Node* open_select_node() const { return _page->open_select_node(); }
    Node* open_datalist_node() const { return _page->open_datalist_node(); }
    Node* open_picker_node() const { return _page->open_picker_node(); }
    std::string selected_text() const { return _page->selected_text(); }
    const std::vector<Rect>& selection_highlight_rects() const { return _page->selection_highlight_rects(); }
    bool contenteditable_caret_rect(Rect& out) const { return _page->contenteditable_caret_rect(out); }
    const Url& current_url() const { return _page->current_url(); }
    uint64_t scroll_requests() const { return _page->scroll_requests(); }
    bool scroll_request_smooth() const { return _page->scroll_request_smooth(); }
    const Url& base_url() const { return _page->base_url(); }
    JsEngine& js_engine() { return _page->js_engine(); }
    void click_at(int mx, int my) { _page->click_at(mx, my); }
    std::string window_title() const { return _page->window_title(); }
    std::string cursor() const { return _page->cursor(); }
    bool fills_window() const { return _page->fills_window(); }
    void leave_fullscreen() { _page->leave_fullscreen(); }

private:
    friend class Page;
    void load_persistent_data();
    void save_bookmarks() const;
    void save_history() const;
    void record_history(const Url& url, std::string_view title);
    void show_banner(std::string msg, float seconds = 4.0f);
    void save_handlers() const;

    BrowserShared _shared;
    Page* _page = nullptr; // in front
    std::vector<std::unique_ptr<Page>> _closed_pages; // until none of their functions can run
    std::vector<uint32_t> _close_asked; // pages, by scripts
    uint32_t _front_asked = 0;
    void run_window_requests();
    std::function<MemoryState()> _memory_check = memory_state;
    float _memory_sec = 0.0f; // since the last one
    void save_memory(float dt_sec);
    Page& add_page(TabState& tab);
    void show(int index);
    void show(const Page& page);
};

} // namespace brwsr
