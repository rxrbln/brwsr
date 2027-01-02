// Embedded rivr ES6+ SSA JIT JavaScript engine with live DOM bindings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/animation.h"
#include "core/defaults.h"
#include "gfx/display_list.h"
#include "core/url.h"
#include "html/dom.h"
#include "html/form_values.h"
#include "html/parser.h"
#include "net/cookie.h"
#include "net/fetch_part.h"
#include "net/resource_log.h"

#include <cmath>
#include <functional>
#include <optional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

class FontEngine;
class SessionAreas; // js/web_storage.h
struct WindowWorld;
class AudioOutput;

// The Worker that sends a request; client_document is the document that made it
struct JsWorkerClient {
    std::string url;            // http(s) address of its script, else empty: the referrer
    bool opaque_origin = false; // made from a data: address
    bool own_policy = false;    // the headers of its script count, not those of the document
    std::string csp, referrer_policy;
};

struct JsHttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string mode = "cors";               // "no-cors", "same-origin"
    std::string credentials = "same-origin"; // "omit", "include"
    std::string redirect = "follow";         // "error", "manual"
    // "script", "worker" (the script of a Worker), "importscripts": loaded by the engine itself, not visible to scripts
    std::string destination;
    std::string initiator = "fetch";         // for the performance timeline; "xmlhttprequest"
    std::string nonce;                       // of the script element, for CSP
    uint32_t client_document = 0; // root node id of the frame document whose address and origin count, 0 = the page
    uint32_t document = 0;        // of the one that asks itself, maybe a blank one of it: its policies hold
    uint32_t meta_policies = UINT32_MAX; // Node::meta_policies of a <script>
    bool keepalive = false;       // the server gets it even if the page goes away
    bool in_parts = false;        // the answer comes as it arrives, see FetchPart
    bool event_stream = false;    // of an EventSource
    const JsWorkerClient* worker = nullptr; // during the call
};

struct JsHttpResponse {
    int status = 200;
    std::string status_text = "OK";
    std::string final_url;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string type = "basic"; // "cors", "opaque", "opaqueredirect"
    bool redirected = false;
};

// What a module is made of
struct JsModuleText {
    std::string code;
    std::string url;                 // after redirects, empty if it is the one that was asked for
    std::optional<std::string> type; // as the server said it, if there is one to ask
};

struct JsHttpCompletion {
    uint64_t handle = 0;
    bool ok = false; // false = network error
    JsHttpResponse response;
    std::vector<uint8_t> data; // only of Data and End
    FetchPart part = FetchPart::Whole;
    std::shared_ptr<const ResourceTiming> timing; // with Whole and End
};

// Requests that do not block the page. All functions are called on the engine thread. One transport serves any number
// of runtimes: `runtime` is an id that no other runtime of the process ever has, handles are unique among all of them.
struct JsHttpTransport {
    std::function<uint64_t(uint64_t runtime, const JsHttpRequest& req)> start; // returns a handle, 0 = refused
    // No completion follows; let_finish: the server still gets the request
    std::function<void(uint64_t handle, bool let_finish)> cancel;
    std::function<void(uint64_t handle, FetchWant what)> want; // may be empty, then all answers come whole
    // Appends what has arrived for this runtime, waits up to wait_ms for the first one.
    // False: stop waiting, the host has other plans.
    std::function<bool(uint64_t runtime, std::vector<JsHttpCompletion>& out, int wait_ms)> poll;
};

struct DomPointerEvent {
    float client_x = 0.0f, client_y = 0.0f;
    float page_x = 0.0f, page_y = 0.0f;
    int button = 0;
    uint32_t buttons = 0;
    int64_t pointer_id = 1;
    std::string pointer_type = "mouse";
    bool is_primary = true;
    bool ctrl = false, shift = false, alt = false, meta = false;
    int detail = 0;
    NodeRef related_target;
};

struct ClickActivation {
    enum class Tab : uint8_t { Same, Behind, Front }; // where a link opens: with Ctrl or Shift in another tab
    static Tab tab_of(bool ctrl, bool shift) { return shift ? Tab::Front : ctrl ? Tab::Behind : Tab::Same; }
    Tab tab = Tab::Same;
    NodeRef target; // the element that the click activates
    NodeRef other;  // the control of a label, or the radio button that was on
    bool was_on = false, was_indeterminate = false; // of a checkbox or radio button, before the click
};

struct DomWheelEvent : DomPointerEvent {
    float delta_x = 0.0f, delta_y = 0.0f; // CSS pixels
    bool cancelable = true;
};

struct DomTouch {
    int64_t id = 0;
    float client_x = 0.0f, client_y = 0.0f; // in the document of the target
    float page_x = 0.0f, page_y = 0.0f;
    NodeRef target;                         // where it came down
};

struct DomTouchEvent {
    std::vector<DomTouch> touches; // on the screen, with a target in the same document
    DomTouch changed;
    bool cancelable = true;
    bool ctrl = false, shift = false, alt = false, meta = false;
};

struct DomKeyboardEvent {
    std::string key;
    std::string code;
    int key_code = 0;
    bool ctrl = false, shift = false, alt = false, meta = false;
    bool repeat = false;
};

struct DomInputEvent {
    std::string data;
    std::string input_type;
};

class JsEngine {
public:
    using ModuleFetcher = std::function<bool(std::string_view url, JsModuleText& out)>;
    using ModuleBatchPrefetcher = std::function<void(const std::vector<std::string>&)>;
    using HttpFetcher = std::function<bool(const JsHttpRequest& req, JsHttpResponse& out_res)>;
    // A script selected from one point to another (bytes in a text, children of an element), or nothing
    using SelectionHandler = std::function<void(Node* anchor, size_t anchor_offset, Node* focus, size_t focus_offset)>;
    using FocusHandler = std::function<void(Node* target, bool dialog)>; // dialog: it opens, and what is inside comes first
    using InvalidHandler = std::function<void(Node* control, const std::string& message)>;
    using LeaveHandler = std::function<void(Node& frame)>;
    using SubmitHandler = std::function<void(Node* form, Node* submitter)>;
    using NavigateHandler = std::function<void(std::string_view url, bool replace, bool reload, bool push_same)>; // push_same: another entry also for the same address
    // The page changed its address without a load; `fragment`: it went to a place in the page
    // Returns whether the browser accepts it; nothing changes otherwise
    using UrlHandler = std::function<bool(std::string_view url, bool replace, bool fragment, std::string state)>;
    // A script gives the document in a frame another address: its own one, or one of another origin that sees the window
    using FrameNavigateHandler = std::function<void(Node& frame, std::string_view url, bool replace, bool reload)>;
    using FrameUrlHandler = std::function<void(Node& frame, std::string_view url)>; // history.pushState(), location.hash
    // window.open() in the document `from`
    struct WindowAsk {
        std::string url, name; // no url: the window stays at what it shows
        bool noopener = false, noreferrer = false;
        bool own = false;      // the name is that of its own window
        bool goes_itself = false; // its script navigates if that is the window, with the event of the Navigation API
    };
    // Pages by the number of their window
    struct WindowHandlers {
        std::function<uint32_t(const Node& from, const WindowAsk& ask)> open; // also of a frame; 0: none
        std::function<void(uint32_t page, Node* frame, std::string_view url, bool replace)> navigate; // another page, or a frame in it
        std::function<void(uint32_t page)> close, focus;
    };
    // What a click by a script does besides its event. `begin` finds the element and changes a checkbox or radio
    // before the event, `end` runs its behavior, or takes the change back
    struct ActivationHandlers {
        std::function<ClickActivation(Node* hit, bool bubbles, bool composed)> begin;
        std::function<void(ClickActivation& act, bool prevented)> end;
    };
    using EvalPolicy = std::function<bool(const JsHttpRequest& client, bool wasm)>; // whether its document or Worker may make code from strings, or from bytes
    using FrameFragmentHandler = std::function<void(Node& frame, const std::string& fragment)>; // a script moved it inside of its document
    // alert(), confirm() and prompt(): returns once the user has answered, or when nobody can be asked
    struct DialogCall {
        uint32_t document = 0; // 0 the page, else the root node of the document
        std::string_view kind; // "alert", "confirm", "prompt"
        std::string message, text;
    };
    struct DialogResult {
        bool accepted = false;
        std::string text;
    };
    struct DialogHandlers {
        std::function<DialogResult(const DialogCall& call)> ask;
        std::function<void(uint32_t document)> print;
        std::function<void(std::string scheme, std::string url, bool add)> protocol; // a page for the addresses of a scheme
    };
    struct HistoryHandlers {
        std::function<void(int delta)> go; // later, not in the call
        std::function<int()> length;
        std::function<std::string()> state;          // of the entry that is shown, serialized; empty = null
        std::function<bool(const bool* set)> manual; // the page restores the scroll position of this entry itself
    };
    struct NavigationEntry {
        std::string key, id, url;
        bool hidden = false; // its address is not for other documents
        bool same_document = false;
    };
    struct Arrival { // how the page came to be shown
        const char* kind = "push";
        NavigationEntry entry;
        std::optional<NavigationEntry> from; // of the same origin
    };
    struct NavigationHandlers {
        std::function<int(std::vector<NavigationEntry>&)> entries; // those of the same origin around the one that is shown, whose place it returns; -1: none for this document
        std::function<std::string*(std::string_view id)> state;    // serialized; null: no such entry
        std::function<Arrival()> arrival;
        std::function<void(std::string key, bool asked)> travel; // later, not in the call
        std::function<void(bool restore)> scroll;                // to the position of the entry, or the place in the address
        std::function<uint64_t(bool reset)> focus;               // sets it back to the start; counts the changes
        std::function<bool(bool consume)> activation;            // history_activation() of the page
        std::function<bool()> unloading;
        std::function<bool()> loading; // the page is not "completely loaded" yet
        std::function<void(Node* frame)> stop; // what was to be loaded next in the page or frame
    };
    enum class Travel { Stop, Go, Taken };
    struct NavigationAsk {
        std::string_view url;
        bool replace = false;
        Node* source = nullptr;
        bool user = false;
        const std::string* download = nullptr;
        const std::vector<FormEntry>* form = nullptr;
    };
    using MediaOpHandler = std::function<std::string(Node* media_node, std::string_view op, std::string_view arg)>;
    using MediaAppendHandler = std::function<bool(Node* media_node, const uint8_t* data, size_t len, std::string_view mime_type)>;
    using AudioDecodeHandler = std::function<bool(const uint8_t* data, size_t len, uint32_t& rate, uint32_t& channels, std::vector<float>& pcm)>;
    using AudioOutputSource = std::function<AudioOutput*()>; // null: no sound
    // What is drawn there in the document of root, from the top; only the first one without `all`
    using HitQuery = std::function<void(Node* root, float x, float y, bool all, std::vector<Node*>& out)>;
    using LayoutRectQuery = std::function<bool(Node* n, float& x, float& y, float& w, float& h, bool on_screen, std::vector<Rect>* lines)>;
    // The geometry of an element in an <svg>: `ask` is an SvgAsk
    using SvgQuery = std::function<bool(Node& n, int ask, float at, std::vector<float>& out)>;
    // The lines of a part of a text node, in bytes, as rectangles in the view
    using TextRectsQuery = std::function<bool(Node* text, size_t from, size_t to, std::vector<Rect>& out)>;
    struct ScrollMetrics {
        float x = 0.0f, y = 0.0f;               // where it is scrolled to
        float width = 0.0f, height = 0.0f;      // with all that can be scrolled to
        float left = 0.0f, top = 0.0f;          // width of the borders
        float view_w = 0.0f, view_h = 0.0f;     // inside of the borders
    };
    enum class ScrollBehavior : uint8_t { Auto, Instant, Smooth };
    enum class ScrollAlign : uint8_t { Start, Center, End, Nearest, Needed, Unneeded }; // Needed: to the center if it is not in view
    // The root node of a document stands for its viewport; an x or y that is NaN stays as it is
    struct ScrollHandlers {
        std::function<bool(Node& n, ScrollMetrics& out)> metrics;
        std::function<bool(Node& n, Node* parent, float& x, float& y)> offset; // from the padding edge of the parent; null = from the page
        std::function<void(Node& n, float x, float y, ScrollBehavior how)> scroll_to;
        std::function<void(Node& n, ScrollAlign block, ScrollAlign inline_, ScrollBehavior how)> into_view;
        std::function<bool(Node& n, float& x, float& y)> to_local; // a point of the window as seen from the padding edge
    };
    // What animate() makes (Web Animations 1); times are in ms on the clock of the animations
    struct ScriptAnimation {
        Node* target = nullptr;
        std::string pseudo;
        std::shared_ptr<const KeyframesRule> keyframes; // null = as before
        std::shared_ptr<const AnimationStyle> timing;
        double start = 0.0, hold = 0.0, rate = 1.0, end = 0.0, first_iteration = 0.0; // one of start and hold is NaN
    };
    // What a script changed in the effect of an animation that a style started
    struct EffectChange {
        enum Option : uint32_t { Duration = 1, Delay = 2, Iterations = 4, Direction = 8, Fill = 16, IterationStart = 32, Easing = 64 };
        enum class Place : uint8_t { Own, Elsewhere, Nowhere }; // another effect shows it, or none
        uint32_t options = 0;                     // those that the style gives no longer
        std::shared_ptr<const AnimationStyle> timing;
        double first_iteration = 0.0;
        std::shared_ptr<const KeyframesRule> keyframes; // null = those of the style
        Place place = Place::Own;
    };
    // Times of a script, in ms: one of start and hold is NaN, both if the animation is canceled
    struct AnimationClock {
        double start = 0.0, hold = 0.0, rate = 1.0;
        bool canceled() const { return std::isnan(start) && std::isnan(hold); }
        double current(double now) const { return std::isnan(hold) ? (now - start) * rate : hold; }
    };
    // An animation or transition that a style started
    struct StyleAnimation {
        struct Frame { double offset = 0.0; std::string easing, composite; std::vector<std::pair<std::string, std::string>> values; };
        uint64_t number = 0;
        Node* target = nullptr;
        std::string pseudo, name, easing; // the name of the keyframes, or the property
        bool transition = false, paused = false, pending = false; // pending: no frame has seen it yet
        double duration = 0.0, delay = 0.0, iterations = 1.0, current = 0.0; // ms
        AnimationDirection direction = AnimationDirection::Normal;
        AnimationFill fill = AnimationFill::None;
        std::vector<Frame> frames;
    };
    struct AnimationHandlers {
        std::function<double()> clock; // of document.timeline, on the page clock
        std::function<uint64_t(uint64_t id, ScriptAnimation&& a)> set; // 0 = a new one; returns its number
        std::function<void(uint64_t id)> drop;
        std::function<void(Node& root, bool subtree, std::vector<StyleAnimation>& out)> list;
        std::function<void(uint64_t number, const AnimationClock& clock, bool state)> steer; // `state`: no longer that of the style
        std::function<bool(uint64_t number, EffectChange&& change)> change; // false if there is none any more
        std::function<void(double at_ms)> frame{}; // one begins within tick_timers()
        std::function<double()> origin{}; // of the page clock, set by the engine
    };
    // What a script wants to know of the fonts of its document, or to do with them
    struct FontQuery {
        enum class Op : uint8_t { Make, Use, Unuse, Load, State, Rules, For, Watch } op = Op::State;
        uint64_t number = 0;
        std::vector<Declaration> descriptors;       // Make
        std::optional<std::vector<uint8_t>> bytes;  // Make
        std::string font, text;                     // For
        struct Rule {
            uint64_t number = 0, state = 0; // as FontLoad
            std::shared_ptr<const std::vector<Declaration>> descriptors;
        };
        std::vector<Rule> rules;
        std::vector<uint64_t> numbers;              // For
    };
    using FontHandler = std::function<uint64_t(Document& doc, FontQuery& q)>;
    struct BoxSizes {
        float left = 0.0f, top = 0.0f;              // padding
        float width = 0.0f, height = 0.0f;          // of the content
        float border_w = 0.0f, border_h = 0.0f;     // with padding and borders
        bool vertical = false;
    };
    struct RootMargin { float value = 0.0f; bool percent = false; };
    struct Intersection {
        Rect target, part; // in the viewport of the document of the target
        Rect root;         // with the margins
        bool meets = false;
        bool root_known = true; // a page must not learn the size of one of another origin
    };
    struct ObserverHandlers {
        std::function<bool(Node& n, BoxSizes& out)> sizes; // false without a box
        // root: an element, the root node of a document or null for the viewport; margins: top, right, bottom, left.
        // False without a box, or if the root does not contain it
        std::function<bool(Node& target, Node* root, const RootMargin (&margins)[4], Intersection& out)> intersection;
    };
    using ComputedStyleQuery = std::function<bool(Node* n, std::string_view prop, std::string_view pseudo, std::string& out_value)>;
    // The text of an element, or with `end` from one point to another (bytes in a text, children of an element); false if it is not rendered
    using RenderedTextQuery = std::function<bool(Node* n, size_t from, Node* end, size_t to, std::string& out)>;
    using EnumerateDevicesHandler = std::function<std::string()>;
    using CaptureOpenHandler = std::function<bool(std::string_view stream_id, bool want_video, bool want_audio, bool is_screen)>;
    using AttachStreamHandler = std::function<void(Node* media_node, std::string_view stream_id)>;
    using RecorderChunkHandler = std::function<bool(std::string_view stream_id, std::string_view mime_type, std::vector<uint8_t>& out_bytes)>;
    using RtcOfferHandler = std::function<std::string(bool has_audio, bool has_video, bool has_datachannel)>;
    using RtcAnswerHandler = std::function<std::string(std::string_view remote_sdp)>;
    using ImageLoaderHandler = std::function<bool(Node* img_node, std::string_view url, int& out_w, int& out_h)>;
    using ClipboardReadHandler = std::function<bool(std::string& out_text)>;
    using ClipboardWriteHandler = std::function<bool(std::string_view text)>;
    // The steps of CSS View Transitions that need the page; see js/view_transition.js.h
    enum class TransitionAsk : uint8_t { Capture, Activate, Step, Clear };
    enum class TransitionAnswer : uint8_t { Failed, Goes, Done };
    using TransitionHandler = std::function<TransitionAnswer(TransitionAsk what, Document& doc)>;
    enum class FullscreenAsk : uint8_t { Allowed, Element, Enter, Leave };
    // Of an element, or of a document by its root. Null for no; later comes answer_fullscreen() with `id`
    using FullscreenHandler = std::function<Node*(FullscreenAsk what, Node& node, uint32_t id, bool prefixed)>;
    using CookieGetterHandler = std::function<std::string(const std::string& url)>;
    using CookieListHandler = std::function<std::vector<ScriptCookie>(const std::string& url)>;
    using CookieSetterHandler = std::function<void(const std::string& url, const std::string& cookie)>;

    // Pages with the same world have windows, channels and ports in common; one thread runs them
    static std::shared_ptr<WindowWorld> new_world();
    explicit JsEngine(std::shared_ptr<WindowWorld> world = nullptr);
    ~JsEngine();

    JsEngine(const JsEngine&) = delete;
    JsEngine& operator=(const JsEngine&) = delete;

    void set_module_fetcher(ModuleFetcher fn);
    void set_module_batch_prefetcher(ModuleBatchPrefetcher fn);
    void set_bootstrap_gc_mode(bool on);
    // Blocking requests; also resets the transport, without which every request blocks
    void set_http_fetcher(HttpFetcher fn);
    void set_http_transport(JsHttpTransport t);
    void set_user_agent(std::string ua); // navigator.userAgent of documents attached afterwards
    void set_headless(bool headless);    // headless documents always use virtual screen geometry
    // sessionStorage of a tab; that of documents attached afterwards. Without one, all documents of the engine share it.
    // The window of the page, which outlives its documents (HTML 7.3.2)
    uint32_t window_number() const;
    uint32_t window_number(const Document& doc) const; // that shows it, 0: none
    uint32_t window_number(Node& iframe) const;
    std::string window_name(Node* iframe) const;       // null: the page
    void set_auxiliary(const JsEngine& maker, std::string name, uint32_t opener); // opened from there; 0: with no way back
    bool is_auxiliary() const;                         // and by a script
    bool reaches(const JsEngine& other) const;         // in one browsing context group
    bool has_relatives() const;                        // other pages of the group
    void leave_group();                                // before a document that must not be reached from the others
    void set_closing(bool on);
    // What other pages have put into the window while it was blank, for its next document of the same origin
    std::string take_window();
    void give_window(std::string_view kept);
    void set_origin_url(std::string url); // of documents like about:blank, which have that of their maker; "null" for none, "" for that of the address
    static std::shared_ptr<SessionAreas> new_session();
    static std::shared_ptr<SessionAreas> copy_session(const SessionAreas& of); // for a window that a script opens (HTML 7.3.1.3)
    void set_session(std::shared_ptr<SessionAreas> session);
    void set_focus_handler(FocusHandler fn);
    void set_selection_handler(SelectionHandler fn);
    void set_submit_handler(SubmitHandler fn);
    void set_leave_handler(LeaveHandler fn); // a script removes a frame: its documents are told first
    void set_invalid_handler(InvalidHandler fn); // the first control that is not valid gets the focus and its message
    void set_navigate_handler(NavigateHandler fn);
    void set_url_handler(UrlHandler fn);
    void set_frame_handlers(FrameNavigateHandler navigate, FrameUrlHandler url);
    void set_window_handlers(WindowHandlers handlers);
    void set_dialog_handlers(DialogHandlers fns);
    bool before_unload(Node* frame); // fires beforeunload in the page or frame; true if it wants the user to be asked
    void set_history_handlers(HistoryHandlers fns);
    void set_navigation_handlers(NavigationHandlers fns);
    void set_activation_handlers(ActivationHandlers handlers);
    void set_eval_policy(EvalPolicy fn);
    void set_frame_fragment_handler(FrameFragmentHandler fn);
    // The address became that of another entry of this document. Sends popstate and hashchange
    void traverse_history(std::string_view url);
    bool go_to_place(std::string_view url, bool replace, Node* source, bool user); // in the page; false: no scripts
    // The page's Navigation API, if a script uses it: false if it stops or takes over
    bool ask_navigation(const NavigationAsk& ask);
    Travel ask_traversal(std::string_view key, std::string_view url, bool same_document, bool user);
    void traversal_failed(std::string_view key, const char* error);
    // Asks for the ids of nodes that the browser still works for: they stay although no script refers to them
    using BusyNodesHandler = std::function<void(std::vector<uint32_t>& ids)>;
    using TaskHandler = std::function<void()>; // before each timer of a page or frame
    void set_busy_nodes_handler(BusyNodesHandler fn);
    void set_task_handler(TaskHandler fn);
    void set_media_op_handler(MediaOpHandler fn);
    void set_media_append_handler(MediaAppendHandler fn);
    void set_audio_decode_handler(AudioDecodeHandler fn);
    void set_audio_output(AudioOutputSource fn);
    void set_layout_rect_query(LayoutRectQuery fn);
    void set_svg_query(SvgQuery fn);
    void set_hit_query(HitQuery fn);
    void set_text_rects_query(TextRectsQuery fn);
    void set_scroll_handlers(ScrollHandlers handlers);
    void set_animation_handlers(AnimationHandlers handlers);
    void set_font_handler(FontHandler fn);
    void set_observer_handlers(ObserverHandlers handlers);
    void set_computed_style_query(ComputedStyleQuery fn);
    void set_rendered_text_query(RenderedTextQuery fn);
    void set_enumerate_devices_handler(EnumerateDevicesHandler fn);
    void set_capture_open_handler(CaptureOpenHandler fn);
    void set_attach_stream_handler(AttachStreamHandler fn);
    void set_recorder_chunk_handler(RecorderChunkHandler fn);
    void set_rtc_offer_handler(RtcOfferHandler fn);
    void set_rtc_answer_handler(RtcAnswerHandler fn);
    void set_image_loader_handler(ImageLoaderHandler fn);
    // Whether the page listens for `type` on the node, or on the way to it
    bool awaits_event(const Node* node, std::string_view type) const;
    void notify_image_loaded(uint32_t node_id, std::shared_ptr<Image> img, bool ok);
    void load_image(Node* img, std::string_view url); // as its src property does
    void drop_image_waits(Node* img);                 // decode() of the sources before this one
    void set_clipboard_read_handler(ClipboardReadHandler fn);
    void set_clipboard_write_handler(ClipboardWriteHandler fn);
    void set_transition_handler(TransitionHandler fn);
    void set_fullscreen_handler(FullscreenHandler fn);
    // URL of the document with this active_document_id(); "null" = opaque origin, empty = not loaded by the browser
    using DocumentUrlHandler = std::function<std::string(uint32_t document_id)>;
    void set_document_url_handler(DocumentUrlHandler h);
    // Base URL of the document that a node is in, with its <base> or without
    using DocumentBaseHandler = std::function<Url(const Node& n, bool own)>;
    void set_document_base_handler(DocumentBaseHandler h);
    void set_cookie_handlers(CookieGetterHandler getter, CookieSetterHandler setter, CookieListHandler lister = {});
    void cookies_changed(); // also those that a response set
    void attach(Document* doc, const std::string& url, int viewport_w, int viewport_h,
                float dpr = 1.0f, bool coarse_pointer = false,
                std::shared_ptr<FontEngine> shared_fonts = nullptr);
    // Ends the current page's runtime; must precede destroying its document.
    void detach();
    void drain_console_logs(std::vector<std::string>& out);
    void sync_visual_viewport(float offset_x, float offset_y, float page_x, float page_y,
                              float width, float height, float scale);
    void layout_changed(); // or something was scrolled
    void run_observers();  // ResizeObserver and IntersectionObserver, if something changed since the last time
    bool eval(std::string_view code, std::string* out_result = nullptr, std::string* out_error = nullptr,
              std::string_view script_url = {});
    // out_text: the value of the page's script, if that is a string
    bool eval_text(std::string_view code, std::string_view script_url, std::string* out_error, std::optional<std::string>& out_text);
    // came_from: the address after redirects, if it is another one
    bool eval_module(std::string_view code, std::string_view module_url,
                     std::string* out_result = nullptr, std::string* out_error = nullptr, std::string_view came_from = {});
    // Root node id of the frame document that runs now, also in its timers and promise jobs; 0 = the page
    uint32_t active_document_id() const;
    uint32_t running_document_id() const; // that document itself, also if it has its origin from another one
    uint32_t responsible_document_id(const Document& doc) const;
    // HTML 6.4: before an event by which the user acts in the document; and when that was used up, as by a new tab
    void note_user_activation(const Document& doc);
    bool was_activated(const Document& doc) const; // ever: HTML "sticky activation"
    bool is_user_active(const Document& doc) const; // in the last seconds
    void consume_user_activation();
    bool history_activation(const Document& doc, bool consume);
    // Document whose origin about:blank and srcdoc have in this frame
    uint32_t blank_frame_owner(const Node& iframe) const;
    // The iframe element whose document this is, nullptr if a script never saw it
    Node* frame_element(const Document& doc) const;
    // The browser has put a document into the frame. Its first script comes after this.
    void frame_loaded(Node* iframe, std::string_view url, int viewport_w, int viewport_h);
    void frame_address_changed(const Node& iframe, std::string_view url);
    void start_frame(Node* iframe); // its runtime, if what is parsed so far has scripts
    void frame_resized(Node& iframe, int viewport_w, int viewport_h); // its scripts hear of it with the next tick
    void page_resized(int viewport_w, int viewport_h); // before the resize event
    // For tests, slow: nothing that a runtime can reach belongs to another one
    bool runtimes_are_separate();
    // For tests: what is alive in the runtimes of the page and its frames
    struct Census {
        size_t runtimes = 0, documents = 0, windows = 0, ports = 0, storage_areas = 0, idb_areas = 0;
        bool operator==(const Census&) const = default;
    };
    Census census() const;
    void set_ready_state(Node* iframe, std::string_view state); // iframe is null for the page
    bool eval_in_iframe(Node* iframe, std::string_view code, std::string_view base_url,
                        std::string* out_error = nullptr, bool is_module = false, std::optional<std::string>* out_text = nullptr, // its value, if that is a string
                        std::string_view script_url = {}); // of a script file, `base_url` is that of the document
    // The URLs are those of a hashchange; new_url becomes the location of the frame's window
    bool dispatch_iframe_window_event(Node* iframe, std::string_view event_type,
                                      std::string_view old_url = {}, std::string_view new_url = {});
    void set_frame_scroll(Node* iframe, float y); // what its window says, without an event
    // An element or the root node of a document was scrolled: tells its page with the next frame
    void scrolled(Node* target, bool ended);
    void scroll_ended(Node* target);
    void run_scroll_steps();
    bool script_running() const;
    bool resolve_blob_url(std::string_view url, std::string& out_data);
    std::shared_ptr<const BlobFile> read_blob(uint32_t document, const std::string& url); // for a document; null if its origin has no such address
    void set_current_script(Node* script_node);
    Node* current_script() const;
    void note_external_script(const Document* doc, bool runs);
    void note_start(const Node* script); // of the text that is evaluated next
    // While it lives this script runs: one with an address, or a module, does not open its document with write()
    class RunningScript {
    public:
        RunningScript(JsEngine& js, Node* script, bool module) : _js(js), _around(js.current_script()), _external(script && (module || script->has_attr("src"))) {
            _js.set_current_script(module ? nullptr : script);
            _js.note_start(script);
            if (_external) _js.note_external_script(script->owner_doc, true);
        }
        ~RunningScript() {
            _js.set_current_script(_around);
            if (_external) _js.note_external_script(nullptr, false);
        }
        RunningScript(const RunningScript&) = delete;
        RunningScript& operator=(const RunningScript&) = delete;
    private:
        JsEngine& _js;
        NodeRef _around;
        bool _external;
    };
    // The error that the last evaluation of a <script> ended with, as an event of the window; muted: without its content
    void report_script_error(bool muted, const Node* iframe = nullptr);
    // Runs an inline script that another script inserted, at once; false if its document is not shown
    void set_inline_style(Node* n, const std::string& prop, const std::string& value); // as a script does
    void set_inline_script_runner(std::function<bool(Node*)> run);
    // document.open(), write() and close(). open: false if the document is not shown or its own markup is still read;
    // write: false if the parser of the document takes no text now
    struct MarkupHandlers {
        std::function<bool(Document&)> open;
        std::function<bool(Document&, std::string_view)> write;
        std::function<void(Document&)> close;
    };
    void set_markup_handlers(MarkupHandlers handlers);
    void empty_document(Document& doc); // without its nodes and all listeners, for document.open()
    void markup_added(Document& doc, const ParsedNodes& parsed); // tells observers, lists and custom elements
    // Whether the policies of its document let a script run: one with an address, or one with this text
    void set_script_policy(std::function<bool(const Node& script, std::string_view url, std::string_view text)> allows);
    void settle_play(Node* media, std::string_view error, uint64_t up_to); // the promises of play(); without a name of an error they resolve
    bool attach_media_source(Node& media, std::string_view url); // false: there is no MediaSource of that address
    void detach_media_source(Node& media);
    void track_changed(Node& n); // a <track> that came or has another address, or a media element that one has left
    void time_marches(Node& media, double now); // for the cues of its text tracks
    void send_video_frame(Node& media, double shown, uint64_t frames, uint32_t width, uint32_t height); // `shown`: its time in the video
    std::string element_nonce(const Node& element) const; // its [[CryptographicNonce]]
    void notify_node_destroyed(const Node* n);
    bool dispatch_event(Node* target, std::string_view event_type, bool* out_default_prevented = nullptr);
    void script_animation_ended(Node* target, uint64_t id, bool canceled = false);
    void fonts_changed(Node* root); // of the document
    bool dispatch_animation_event(Node* target, std::string_view event_type, std::string_view name, double elapsed, std::string_view pseudo);
    bool dispatch_mouse_event(Node* target, std::string_view event_type, const DomPointerEvent& info);
    // Returns false if a script stopped the scroll
    bool dispatch_wheel_event(Node* target, const DomWheelEvent& info);
    // Changes when a listener is added or removed that can stop scrolling: not passive, for wheel or touch
    uint64_t scroll_listeners_version() const;
    // The nodes with such listeners, a document stands for its window too; true: window or document of the page has one
    bool blocking_listeners(std::string_view type, std::vector<Node*>& nodes);
    bool dispatch_pointer_event(Node* target, std::string_view event_type, const DomPointerEvent& info);
    // Pointer Events 4.1: a pointer is active from here to pointer_up(); that of a touch is captured by its target
    void pointer_down(const NodeRef& target, const DomPointerEvent& info);
    // Where the next event of the pointer goes: the element that captured it, else `hit`. Sends got- and lostpointercapture.
    NodeRef pointer_target(const NodeRef& hit, const DomPointerEvent& info);
    void pointer_up(const DomPointerEvent& info);
    bool dispatch_keyboard_event(Node* target, std::string_view event_type, const DomKeyboardEvent& info);
    bool dispatch_focus_event(Node* target, std::string_view event_type, Node* related_target = nullptr);
    bool dispatch_input_event(Node* target, std::string_view event_type, const DomInputEvent& info);
    // What a form sends, after its "formdata" event; false if it is sent by a script of that event already
    bool form_entries(Node* form, Node* submitter, std::string_view charset, std::vector<FormEntry>& out);
    void close_dialog_of(Node* form, Node* submitter);
    void answer_fullscreen(Node* at, uint32_t id, bool ok);
    void fullscreen_changed(Node* target, bool failed, bool prefixed); // sends the event
    void field_selected(Node* field, bool some); // queues "selectionchange", and "select" if some text is selected
    bool validate_form(Node* form); // and tells the user what is wrong
    bool dispatch_submit_event(Node* form, Node* submitter = nullptr);
    // To the target of info.changed; false if a script stopped the default action
    bool dispatch_touch_event(std::string_view event_type, const DomTouchEvent& info);
    // Selection & HTML Drag-and-Drop host bridge helpers
    void set_selection(Node* anchor_node, size_t anchor_offset, Node* focus_node, size_t focus_offset,
                       bool fire_selectionchange = true);
    void clear_selection(bool fire_selectionchange = true);
    void begin_drag_session(const Node* source, std::string_view default_text = {}, std::string_view default_uri = {});
    bool dispatch_drag_event(Node* target, std::string_view event_type, const DomPointerEvent& info);
    void end_drag_session();
    // Same, for a target an earlier handler may have destroyed: nothing is dispatched once it is gone.
    bool dispatch_drag_event(const NodeRef& t, std::string_view type, const DomPointerEvent& info) {
        return !t || dispatch_drag_event(t.get(), type, info);
    }
    bool dispatch_event(const NodeRef& t, std::string_view type, bool* out_default_prevented = nullptr) {
        if (out_default_prevented) *out_default_prevented = false;
        return t && dispatch_event(t.get(), type, out_default_prevented);
    }
    bool dispatch_mouse_event(const NodeRef& t, std::string_view type, const DomPointerEvent& info) {
        return !t || dispatch_mouse_event(t.get(), type, info);
    }
    bool dispatch_pointer_event(const NodeRef& t, std::string_view type, const DomPointerEvent& info) {
        return !t || dispatch_pointer_event(t.get(), type, info);
    }
    bool dispatch_focus_event(const NodeRef& t, std::string_view type, Node* related_target = nullptr) {
        return !t || dispatch_focus_event(t.get(), type, related_target);
    }
    bool dispatch_input_event(const NodeRef& t, std::string_view type, const DomInputEvent& info) {
        return !t || dispatch_input_event(t.get(), type, info);
    }
    bool dispatch_window_event(std::string_view event_type);
    // For performance.timing of the page or a frame: a step of the load now, or before them "reload" or "back_forward"
    void page_step(std::string_view step, Node* iframe = nullptr);
    void choice_changed(Node* select); // the user took another option
    void form_was_reset(Node* form); // tells its custom elements
    void change_attribute(Node* n, std::string_view name, const std::string_view* value); // as by a script; null removes it
    // Call after the host itself inserted or removed nodes: updates the live collections scripts hold
    void tree_changed_by_host();
    // Virtual time (default, headless): a tick moves the page clock by advance_ms without waiting. Timers and
    // animation frames run at their own times on it. Real time: advance_ms is ignored, only due timers fire.
    void set_virtual_time(bool on);
    double page_time_ms() const; // performance.now() of the page
    // Runs in each new window before its own scripts, to look into pages
    void set_start_script(std::string code);
    // Ends a task that runs longer, see kScriptTaskMs
    void set_task_limit(double ms);
    // Asked again and again once a task has run for after_ms: true ends it, because the user closes or leaves the page
    using CancelCheck = std::function<bool()>;
    void set_cancel_check(CancelCheck fn, double after_ms = kScriptPatienceMs);
    void set_resource_log(std::shared_ptr<ResourceLog> log); // of the page that is attached
    // How long virtual time may still stand idle for requests, all of them together; no limit by default
    void set_fetch_patience(double ms);
    void set_discarded(bool discarded); // document.wasDiscarded of the documents that follow
    void set_audible(bool audible);    // then its timers run on time though it is hidden
    void set_font_page(uint32_t page); // the number of this page in the font engine
    // Nobody sees the page: document.hidden, and no animation frames. page_step("hidden" or "visible") tells each document
    void set_hidden(bool hidden);
    // run_frames: also run animation frames which become due; callers of run_animation_frame() pass false.
    void tick_timers(double advance_ms = 0.0, int64_t budget_ms = 0, bool run_frames = true);
    // requestAnimationFrame callbacks, once per rendered frame before style and layout
    void run_animation_frame();
    // Milliseconds until the next timer or animation frame, negative if there is none
    double next_wakeup_ms() const;
    bool has_pending_work() const;
    bool available() const;

private:
    bool set_document_state(Node* iframe, std::string_view name, std::string_view value);
    // scroll_y below 0: no change
    bool send_iframe_window(Node* iframe, std::string_view event_type, std::string_view old_url, std::string_view new_url, float scroll_y);
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
