// Embedded rivr ES6+ SSA JIT JavaScript engine + live DOM bindings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/js_engine.h"
#include "core/color.h"
#include "core/memory_profile.h"
#include "core/str.h"
#include "core/thread_pool.h"
#include "core/url.h"
#include "css/css.h"
#include "gfx/canvas.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "gfx/webgl.h"
#include "html/parser.h"
#ifndef RIVR_JS_WASM
#include "js/wasm.h"
#endif
#include "net/webcrypto.h"
#include "net/websocket.h"
#include "abi/endian.h"
#include "common/decompress.h"

#include <cstdio>
#include <cstdlib>
#include <deque>
#ifndef BRWSR_KRNL
#include <mutex>
#endif
#include <sys/stat.h>

#ifdef BRWSR_HAS_RIVR_JS

#include "common/image_png.h"

// Embed rivr's ES6+ SSA JIT directly without duplicating its 45KLOC source.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#if __cplusplus >= 202002L
#pragma GCC diagnostic ignored "-Wvolatile"
#endif
#endif

#define RIVR_JS_EMBED
#include "examples/vm/jsjit.cc"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace brwsr {

namespace {

constexpr uint32_t kDocNodeId = 0;
constexpr uint32_t kWinNodeId = UINT32_MAX;
constexpr int kMaxDispatchDepth = 16;
constexpr int kMaxLoadedModules = 1024;
constexpr int kMaxHttpFetches = 1024;
constexpr int kMaxHttpFetchAttempts = 2048;

struct EventListener {
    uint32_t    node_id = 0;
    std::string type;
    JSVal       fn = JS_UNDEF;
    bool        once = false;
    bool        capture = false;
};

struct DomBridge {
    Document*   doc = nullptr;
    std::string url;
    std::string current_module_url;
    int         vw = 1280, vh = 800;
    float       dpr = 1.0f;
    bool        coarse_pointer = false;
    bool        detached = false;
    bool        reporting_error = false;
    int         dispatch_depth = 0;
    int         module_load_count = 0;
    int         http_fetch_count = 0;
    int         http_fetch_attempts = 0;
    struct FetchFailState {
        int    count = 0;
        double last_ms = 0.0;
    };
    std::unordered_map<std::string, FetchFailState> fetch_failures;
    JSRuntime*  rt = nullptr;
    JSObject*   elem_proto = nullptr;
    JSObject*   text_proto = nullptr;
    JSObject*   comment_proto = nullptr;
    JSObject*   fragment_proto = nullptr;
    JSObject*   shadow_root_proto = nullptr;
    JSObject*   svg_elem_proto = nullptr;
    JSObject*   dom_token_list_proto = nullptr;
    JSObject*   style_proto = nullptr;
    JSObject*   style_handler = nullptr;
    JSObject*   dataset_proto = nullptr;
    JSObject*   dataset_handler = nullptr;
    JSObject*   classlist_handler = nullptr;
    JSObject*   mouse_event_proto = nullptr;
    JSObject*   pointer_event_proto = nullptr;
    JSObject*   keyboard_event_proto = nullptr;
    JSObject*   focus_event_proto = nullptr;
    JSObject*   input_event_proto = nullptr;
    JSObject*   touch_event_proto = nullptr;
    JSObject*   html_collection_proto = nullptr;
    JSObject*   node_list_proto = nullptr;
    JSObject*   doc_obj = nullptr;
    JSObject*   module_cache = nullptr;
    JSVal       current_iframe_win = JS_UNDEF;
    JSVal       current_iframe_el = JS_UNDEF;
    uint32_t    current_iframe_id = 0;
    u32         pid_nid = UINT32_MAX;
    u32         pid_style = UINT32_MAX;
    u32         pid_classList = UINT32_MAX;
    u32         pid_dataset = UINT32_MAX;
    // Cached event property IDs (initialized once in init_dom_bindings)
    u32         pid_ev_type = UINT32_MAX;
    u32         pid_ev_bubbles = UINT32_MAX;
    u32         pid_ev_cancelable = UINT32_MAX;
    u32         pid_ev_composed = UINT32_MAX;
    u32         pid_ev_defaultPrevented = UINT32_MAX;
    u32         pid_ev_target = UINT32_MAX;
    u32         pid_ev_currentTarget = UINT32_MAX;
    u32         pid_ev_eventPhase = UINT32_MAX;
    u32         pid_ev_view = UINT32_MAX;
    u32         pid_ev_detail = UINT32_MAX;
    u32         pid_ev_clientX = UINT32_MAX;
    u32         pid_ev_clientY = UINT32_MAX;
    u32         pid_ev_pageX = UINT32_MAX;
    u32         pid_ev_pageY = UINT32_MAX;
    u32         pid_ev_screenX = UINT32_MAX;
    u32         pid_ev_screenY = UINT32_MAX;
    u32         pid_ev_button = UINT32_MAX;
    u32         pid_ev_buttons = UINT32_MAX;
    u32         pid_ev_ctrlKey = UINT32_MAX;
    u32         pid_ev_shiftKey = UINT32_MAX;
    u32         pid_ev_altKey = UINT32_MAX;
    u32         pid_ev_metaKey = UINT32_MAX;
    u32         pid_ev_relatedTarget = UINT32_MAX;
    u32         pid_ev_timeStamp = UINT32_MAX;
    u32         pid_ev_stopProp = UINT32_MAX;
    u32         pid_ev_stopImm = UINT32_MAX;
    u32         pid_ev_composedPath = UINT32_MAX;
    u32         pid_ev_pointerId = UINT32_MAX;
    u32         pid_ev_pointerType = UINT32_MAX;
    u32         pid_ev_isPrimary = UINT32_MAX;
    u32         pid_ev_width = UINT32_MAX;
    u32         pid_ev_height = UINT32_MAX;
    u32         pid_ev_pressure = UINT32_MAX;
    u32         pid_ev_key = UINT32_MAX;
    u32         pid_ev_code = UINT32_MAX;
    u32         pid_ev_keyCode = UINT32_MAX;
    u32         pid_ev_which = UINT32_MAX;
    u32         pid_ev_repeat = UINT32_MAX;
    u32         pid_ev_data = UINT32_MAX;
    u32         pid_ev_inputType = UINT32_MAX;
    u32         pid_ev_submitter = UINT32_MAX;
    u32         pid_on_mousemove = UINT32_MAX;
    u32         pid_on_pointermove = UINT32_MAX;
    u32         pid_on_mousedown = UINT32_MAX;
    u32         pid_on_mouseup = UINT32_MAX;
    u32         pid_on_pointerdown = UINT32_MAX;
    u32         pid_on_pointerup = UINT32_MAX;
    u32         pid_on_click = UINT32_MAX;
    u32         pid_on_mouseover = UINT32_MAX;
    u32         pid_on_mouseout = UINT32_MAX;
    u32         pid_on_pointerover = UINT32_MAX;
    u32         pid_on_pointerout = UINT32_MAX;
    u32         gid_proxy = UINT32_MAX;
    u32         gid_raf_clock = UINT32_MAX;
    u32         gid_ws_dispatch = UINT32_MAX;
    u32         gid_on_mutation = UINT32_MAX;
    uint32_t    wrapping_node_id = 0;
    uint32_t    loaded_lazy_mask = 0;
    std::unordered_map<std::string, JSObject*> tag_protos;
    JsEngine::ModuleFetcher* module_fetcher = nullptr;
    JsEngine::ModuleBatchPrefetcher* module_batch_prefetcher = nullptr;
    JsEngine::HttpFetcher*   http_fetcher = nullptr;
    JsEngine::FocusHandler*  focus_handler = nullptr;
    JsEngine::SubmitHandler* submit_handler = nullptr;
    JsEngine::NavigateHandler* navigate_handler = nullptr;
    JsEngine::MediaOpHandler* media_op_handler = nullptr;
    JsEngine::MediaAppendHandler* media_append_handler = nullptr;
    JsEngine::AudioDecodeHandler* audio_decode_handler = nullptr;
    JsEngine::AudioPushHandler* audio_push_handler = nullptr;
    JsEngine::LayoutRectQuery*  layout_rect_query = nullptr;
    JsEngine::ComputedStyleQuery* computed_style_query = nullptr;
    JsEngine::EnumerateDevicesHandler* enumerate_devices_handler = nullptr;
    JsEngine::CaptureOpenHandler*      capture_open_handler = nullptr;
    JsEngine::AttachStreamHandler*     attach_stream_handler = nullptr;
    JsEngine::RecorderChunkHandler*    recorder_chunk_handler = nullptr;
    JsEngine::RtcOfferHandler*         rtc_offer_handler = nullptr;
    JsEngine::RtcAnswerHandler*        rtc_answer_handler = nullptr;
    JsEngine::ImageLoaderHandler*      image_loader = nullptr;
    JsEngine::ClipboardReadHandler*    clipboard_read_handler = nullptr;
    JsEngine::ClipboardWriteHandler*   clipboard_write_handler = nullptr;
    JsEngine::FullscreenHandler*       fullscreen_handler = nullptr;
    std::string                        clipboard_fallback;
    bool                        has_top_layer_open = false;
    bool                        has_mutation_observers = false;
    bool                        mo_watch_attrs = false;
    bool                        mo_watch_childlist = false;
    bool                        mo_watch_chardata = false;
    std::unordered_set<uint32_t> mo_direct_targets;
    std::unordered_set<uint32_t> mo_subtree_targets;
    bool                        has_custom_elements = false;
    JSVal                       ce_upgrade_fn = JS_UNDEF;
    JSVal                       ce_disconnect_fn = JS_UNDEF;
    JSVal                       ce_attr_changed_fn = JS_UNDEF;
    JSVal                       slot_change_fn = JS_UNDEF;
    std::unordered_map<uint32_t, JSObject*> node_wrappers;
    std::unordered_map<uint32_t, JSObject*> iframe_doc_wrappers;
    std::unordered_map<uint32_t, Node*>     iframe_root_to_el;
    std::unordered_map<uint32_t, Node*>     node_ptrs;
    std::unordered_map<uint32_t, std::vector<EventListener>> listeners_by_node;
    std::unordered_map<std::string, uint32_t> listener_type_counts;
    std::unordered_map<uint32_t, std::unique_ptr<Node>> detached_nodes;
    std::unordered_map<uint32_t, std::string> crypto_nonces;
    std::unordered_map<uint32_t, std::unique_ptr<Canvas2D>> canvases;
    std::unordered_map<uint32_t, std::unique_ptr<WebGLContext>> webgl_contexts;
    std::unordered_set<uint32_t> dirty_webgl_nodes;
    std::shared_ptr<FontEngine> canvas_fonts;
    static constexpr size_t kMaxConsoleRing = 256;
    std::deque<std::string> console_ring;
    std::unordered_map<uint32_t, std::unique_ptr<WebSocketClient>> websockets;
    uint32_t next_ws_id = 1;
    struct WorkerState {
        std::unique_ptr<JSRuntime> rt;
        std::vector<std::string> outbox;
        bool terminated = false;
    };
    std::unordered_map<uint32_t, std::unique_ptr<WorkerState>> workers;
    uint32_t next_worker_id = 1;
#ifndef RIVR_JS_WASM
    std::unordered_map<uint32_t, std::shared_ptr<WasmModule>> wasm_modules;
    std::unordered_map<uint32_t, std::shared_ptr<WasmInstance>> wasm_instances;
    std::unordered_map<uint32_t, std::shared_ptr<WasmMemory>> wasm_memories;
    uint32_t next_wasm_id = 1;
#endif
    struct ImportMap {
        std::unordered_map<std::string, std::string> imports;
        struct Scope {
            std::string prefix;
            std::unordered_map<std::string, std::string> imports;
        };
        std::vector<Scope> scopes;
        std::unordered_set<uint32_t> parsed_script_ids;
    };
    ImportMap import_map;
};

static std::unordered_map<JSRuntime*, DomBridge::WorkerState*>& worker_rt_map() {
    static std::unordered_map<JSRuntime*, DomBridge::WorkerState*> m;
    return m;
}

static bool ta_valid_bytes(const JSTypedArray* ta, uint8_t*& ptr, size_t& byte_len) {
    ptr = nullptr;
    byte_len = 0;
    if (!ta || !ta->data) return false;
    const size_t esz = taElemSize(ta->kind);
    size_t n = static_cast<size_t>(ta->len) * esz;
    if (ta->bufferObj) {
        auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(ta->bufferObj);
        if (!ab || ab->detached || !ab->data || ta->byteOffset > ab->byteLen) return false;
        size_t avail = ab->byteLen - ta->byteOffset;
        if (n > avail) n = avail;
    }
    ptr = static_cast<uint8_t*>(ta->data);
    byte_len = n;
    return true;
}

static bool extract_bytes_val(JSRuntime* r, JSVal v, std::vector<uint8_t>& out) {
    out.clear();
    if (isTag(v, TAG_TYPED)) {
        uint8_t* p = nullptr; size_t n = 0;
        if (!ta_valid_bytes(asPtr<JSTypedArray>(v), p, n)) return false;
        if (n) out.assign(p, p + n);
        return true;
    }
    if (isTag(v, TAG_OBJ)) {
        JSObject* o = asPtr<JSObject>(v);
        if (auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(o)) {
            if (ab->detached) return false;
            if (ab->data && ab->byteLen) out.assign(ab->data, ab->data + ab->byteLen);
            return true;
        }
    }
    if (isTag(v, TAG_ARR)) {
        JSArray* arr = asPtr<JSArray>(v);
        out.resize(arr->len);
        for (u32 i = 0; i < arr->len; ++i)
            out[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(toNumber(arr->data[i])), 0, 255));
        return true;
    }
    if (isTag(v, TAG_STR)) {
        std::string s = r->toString(v);
        out.assign(s.begin(), s.end());
        return true;
    }
    return false;
}

static JSVal make_array_buffer(JSRuntime* r, const uint8_t* data, size_t len) {
    JSObject* ab = r->newArrayBuffer(static_cast<u32>(len));
    if (auto* nat = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(ab); nat && nat->data && data && len > 0) {
        std::memcpy(nat->data, data, len);
    }
    return fromPtr(TAG_OBJ, ab);
}

static void sync_webgl_node(DomBridge* br, Node* n) {
    if (!br || !n) return;
    auto it = br->webgl_contexts.find(n->id);
    if (it != br->webgl_contexts.end() && it->second) {
        n->media_image = it->second->image();
        br->dirty_webgl_nodes.erase(n->id);
    }
}

static void sync_dirty_webgl(DomBridge* br) {
    if (!br || br->dirty_webgl_nodes.empty()) return;
    for (uint32_t nid : br->dirty_webgl_nodes) {
        auto it = br->webgl_contexts.find(nid);
        if (it == br->webgl_contexts.end() || !it->second) continue;
        const auto& img = it->second->image();
        auto nit = br->node_ptrs.find(nid);
        if (nit != br->node_ptrs.end() && nit->second) {
            nit->second->media_image = img;
        } else {
            auto dit = br->detached_nodes.find(nid);
            if (dit != br->detached_nodes.end() && dit->second) {
                dit->second->media_image = img;
            }
        }
    }
    br->dirty_webgl_nodes.clear();
}

static std::string webgl_encode_png_data_url(const Image* img) {
    if (!img || !img->valid()) return "data:image/png;base64,";
    std::vector<uint8_t> png;
    if (!usr::encode_png_rgba(img->width, img->height, img->rgba.data(), png))
        return "data:image/png;base64,";
    static const char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out = "data:image/png;base64,";
    out.reserve(out.size() + ((png.size() + 2) / 3) * 4);
    for (size_t i = 0; i < png.size(); i += 3) {
        uint32_t v = static_cast<uint32_t>(png[i]) << 16;
        if (i + 1 < png.size()) v |= static_cast<uint32_t>(png[i + 1]) << 8;
        if (i + 2 < png.size()) v |= static_cast<uint32_t>(png[i + 2]);
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        out.push_back((i + 1 < png.size()) ? kTab[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < png.size()) ? kTab[v & 63] : '=');
    }
    return out;
}

static std::string storage_file_for_origin(const std::string& url, const char* kind) {
    const char* dir = std::getenv("BRWSR_STORAGE_DIR");
    if (!dir || !*dir) return {};
    ::mkdir(dir, 0755);
    Url u = Url::parse(url);
    std::string origin = u.valid ? (u.scheme + "://" + u.host + ":" + std::to_string(u.effective_port())) : "null";
    std::vector<uint8_t> h;
    webcrypto_digest("SHA-256", reinterpret_cast<const uint8_t*>(origin.data()), origin.size(), h);
    char hex[17]{};
    for (int i = 0; i < 8 && i < static_cast<int>(h.size()); ++i)
        std::snprintf(hex + i * 2, 3, "%02x", h[i]);
    return std::string(dir) + "/" + kind + "_" + hex + ".dat";
}

void untrack_children(DomBridge* b, Node* n) {
    if (!b || !n) return;
    for (const auto& ch : n->children) {
        untrack_children(b, ch.get());
        b->node_ptrs.erase(ch->id);
        b->node_wrappers.erase(ch->id);
    }
}

struct DispatchDepthGuard {
    int& depth;
    explicit DispatchDepthGuard(int& d) : depth(d) { ++depth; }
    ~DispatchDepthGuard() { --depth; }
};

// Fast O(1) JSRuntime* -> DomBridge* lookup via hostMarkData (zero global hash lookup)
inline DomBridge* get_bridge(JSRuntime* rt) {
    return rt ? static_cast<DomBridge*>(rt->hostMarkData) : nullptr;
}

bool is_fragment(const Node* n) {
    return n && n->type == NodeType::Element && n->tag == "#document-fragment";
}

bool is_real_element(const Node* n) {
    return n && n->type == NodeType::Element && n->tag != "#document-fragment";
}

std::string camel_to_kebab(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back('-');
            out.push_back(static_cast<char>(c + ('a' - 'A')));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string kebab_to_camel(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool upper_next = false;
    for (char c : s) {
        if (c == '-') {
            upper_next = true;
        } else if (upper_next && c >= 'a' && c <= 'z') {
            out.push_back(static_cast<char>(c - ('a' - 'A')));
            upper_next = false;
        } else {
            if (upper_next) out.push_back('-');
            out.push_back(c);
            upper_next = false;
        }
    }
    if (upper_next) out.push_back('-');
    return out;
}

Node* find_in_subtree(Node* n, uint32_t nid) {
    if (!n) return nullptr;
    if (n->id == nid) return n;
    if (n->shadow_root) {
        if (Node* hit = find_in_subtree(n->shadow_root.get(), nid)) return hit;
    }
    if (n->template_content) {
        if (Node* hit = find_in_subtree(n->template_content.get(), nid)) return hit;
    }
    if (n->iframe_doc && n->iframe_doc->root) {
        if (Node* hit = find_in_subtree(n->iframe_doc->root.get(), nid)) return hit;
    }
    for (const auto& ch : n->children) {
        if (Node* hit = find_in_subtree(ch.get(), nid)) return hit;
    }
    return nullptr;
}

Node* find_node(DomBridge* b, uint32_t nid) {
    if (!b || !b->doc || nid == 0) return nullptr;
    if (Node* n = b->doc->find_by_node_id(nid)) return n;
    auto dit = b->detached_nodes.find(nid);
    if (dit != b->detached_nodes.end()) return dit->second.get();
    auto pit = b->node_ptrs.find(nid);
    if (pit != b->node_ptrs.end() && pit->second) return pit->second;
    for (const auto& kv : b->detached_nodes) {
        if (Node* hit = find_in_subtree(kv.second.get(), nid)) {
            b->node_ptrs[nid] = hit;
            return hit;
        }
    }
    return nullptr;
}

Node* unwrap_node(JSRuntime* rt, JSVal v) {
    DomBridge* b = get_bridge(rt);
    if (!b || !b->doc || !isTag(v, TAG_OBJ)) return nullptr;
    if (asPtr<JSObject>(v) == b->doc_obj) return b->doc->root.get();
    u32 nid_pid = (b->pid_nid != UINT32_MAX) ? b->pid_nid : rt->internProp("__brwsr_nid");
    JSVal idv = rt->getProp(v, nid_pid);
    if (!isNum(idv)) return nullptr;
    return find_node(b, static_cast<uint32_t>(asNum(idv)));
}

bool is_ancestor(const Node* anc, const Node* node) {
    for (const Node* cur = node; cur; cur = cur->parent) {
        if (cur == anc) return true;
    }
    return false;
}

// DOM Living Standard §4.4: a node is connected if its shadow-including root is a Document.
bool is_connected_node(const Node* doc_root, const Node* node) {
    if (!doc_root || !node) return false;
    if (node->owner_doc && node->owner_doc->root.get() == doc_root) return node->connected;
    for (const Node* cur = node; cur; ) {
        if (cur == doc_root) return true;
        if (cur->parent) cur = cur->parent;
        else if (cur->shadow_host) cur = cur->shadow_host;
        else return false;
    }
    return false;
}

// Native C++ MutationObserver interest & ancestor containment pre-filter.
// kind: 1 = attributes, 2 = childList, 4 = characterData.
// Returns true only if at least one active observer watches `kind` on `target` or an ancestor with subtree:true.
bool mo_matches_mutation(const DomBridge* br, const Node* target, uint8_t kind) {
    if (!br || !br->has_mutation_observers || !target) return false;
    if (kind == 1 && !br->mo_watch_attrs) return false;
    if (kind == 2 && !br->mo_watch_childlist) return false;
    if (kind == 4 && !br->mo_watch_chardata) return false;
    if (!br->mo_direct_targets.empty() && br->mo_direct_targets.count(target->id)) return true;
    if (!br->mo_subtree_targets.empty()) {
        for (const Node* cur = target; cur; cur = cur->parent) {
            if (br->mo_subtree_targets.count(cur->id)) return true;
        }
    }
    return false;
}

inline JSVal get_mo_callback(JSRuntime* r, const DomBridge* br) {
    if (!r || !br || br->gid_on_mutation == UINT32_MAX || br->gid_on_mutation >= r->globals.size())
        return JS_UNDEF;
    return r->globals[br->gid_on_mutation];
}

bool subtree_has_custom_tag(const Node* n, const Document* doc = nullptr) {
    if (!n) return false;
    if (doc && doc->defined_custom_elements.empty()) return false;
    auto matches = [&](const Node* node) -> bool {
        if (!is_real_element(node) || node->tag.find('-') == std::string::npos) return false;
        return !doc || doc->defined_custom_elements.count(node->tag) != 0;
    };
    if (matches(n)) return true;
    if (!n->shadow_root && n->children.empty()) return false;
    std::vector<const Node*> stack;
    if (n->shadow_root) stack.push_back(n->shadow_root.get());
    for (const auto& ch : n->children) {
        const Node* c = ch.get();
        if (c && (c->type == NodeType::Element || !c->children.empty() || c->shadow_root)) {
            stack.push_back(c);
        }
    }
    while (!stack.empty()) {
        const Node* cur = stack.back();
        stack.pop_back();
        if (matches(cur)) return true;
        if (cur->shadow_root) stack.push_back(cur->shadow_root.get());
        for (const auto& ch : cur->children) {
            const Node* c = ch.get();
            if (c && (c->type == NodeType::Element || !c->children.empty() || c->shadow_root)) {
                stack.push_back(c);
            }
        }
    }
    return false;
}

[[gnu::noinline]] void call_ce_hook_safe(JSRuntime& rt, JSVal fn, JSVal* args, u32 argc) {
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        rt.call(fn, rt.globalThisVal, args, argc);
        rt.errTop = ef.prev;
    } else {
        rt.errTop = ef.prev;
    }
}

void notify_ce_upgrade(DomBridge* br, JSRuntime* r, JSVal node_val, bool call_connected) {
    if (!br || !r || !br->has_custom_elements || !isTag(br->ce_upgrade_fn, TAG_FUNC)) return;
    JSVal args[2] = { node_val, call_connected ? JS_TRUE : JS_FALSE };
    GcFrame gf{r->gcTop, args, 2};
    r->gcTop = &gf;
    call_ce_hook_safe(*r, br->ce_upgrade_fn, args, 2);
    r->gcTop = gf.prev;
}

void notify_ce_disconnect(DomBridge* br, JSRuntime* r, JSVal node_val) {
    if (!br || !r || !br->has_custom_elements || !isTag(br->ce_disconnect_fn, TAG_FUNC)) return;
    JSVal args[1] = { node_val };
    GcFrame gf{r->gcTop, args, 1};
    r->gcTop = &gf;
    call_ce_hook_safe(*r, br->ce_disconnect_fn, args, 1);
    r->gcTop = gf.prev;
}

void notify_ce_attr_changed(DomBridge* br, JSRuntime* r, JSVal el_val, const Node* n,
                            std::string_view key, bool had, std::string_view old_v,
                            bool has_new, std::string_view new_v) {
    if (!br || !r || !br->has_custom_elements || !isTag(br->ce_attr_changed_fn, TAG_FUNC)) return;
    if (!n || !is_real_element(n) || n->tag.find('-') == std::string::npos) return;
    if (had == has_new && (!had || old_v == new_v)) return;
    std::string key_low = ascii_lower(key);
    JSVal args[4] = { el_val, JS_NULL, JS_NULL, JS_NULL };
    GcFrame gf{r->gcTop, args, 4};
    r->gcTop = &gf;
    args[1] = fromPtr(TAG_STR, r->newString(key_low));
    if (had) args[2] = fromPtr(TAG_STR, r->newString(old_v));
    if (has_new) args[3] = fromPtr(TAG_STR, r->newString(new_v));
    call_ce_hook_safe(*r, br->ce_attr_changed_fn, args, 4);
    r->gcTop = gf.prev;
}

void detach_and_collect_ce_children(DomBridge* br, Node* n, std::vector<Node*>& out) {
    if (!br || !br->doc || !n || !br->has_custom_elements) return;
    if (!is_connected_node(br->doc->root.get(), n)) return;
    for (auto it = n->children.begin(); it != n->children.end(); ) {
        if (subtree_has_custom_tag(it->get(), br->doc)) {
            auto owned = std::move(*it);
            it = n->children.erase(it);
            owned->parent = nullptr;
            owned->set_connected_recursive(false);
            Node* raw = owned.get();
            uint32_t cid = owned->id;
            br->detached_nodes[cid] = std::move(owned);
            out.push_back(raw);
        } else {
            ++it;
        }
    }
    n->relink_children();
}

JSVal wrap_node(DomBridge* b, Node* n);

void notify_ce_upgrade_list(DomBridge* br, JSRuntime* r, const std::vector<Node*>& nodes, bool call_connected) {
    if (!br || !r || nodes.empty() || !br->has_custom_elements || !isTag(br->ce_upgrade_fn, TAG_FUNC)) return;
    std::vector<JSVal> vals;
    vals.reserve(nodes.size());
    for (Node* nd : nodes) vals.push_back(wrap_node(br, nd));
    GcFrame gf{r->gcTop, vals.data(), vals.size()};
    r->gcTop = &gf;
    for (size_t i = 0; i < vals.size(); ++i) {
        notify_ce_upgrade(br, r, vals[i], call_connected);
    }
    r->gcTop = gf.prev;
}

void notify_ce_disconnect_list(DomBridge* br, JSRuntime* r, const std::vector<Node*>& nodes) {
    if (!br || !r || nodes.empty() || !br->has_custom_elements || !isTag(br->ce_disconnect_fn, TAG_FUNC)) return;
    std::vector<JSVal> vals;
    vals.reserve(nodes.size());
    for (Node* nd : nodes) vals.push_back(wrap_node(br, nd));
    GcFrame gf{r->gcTop, vals.data(), vals.size()};
    r->gcTop = &gf;
    for (size_t i = 0; i < vals.size(); ++i) {
        notify_ce_disconnect(br, r, vals[i]);
    }
    r->gcTop = gf.prev;
}

Node* find_enclosing_shadow_root(Node* n) {
    for (Node* cur = n; cur; cur = cur->parent) {
        if (cur->shadow_host) return cur;
    }
    return nullptr;
}

bool subtree_has_slot(const Node* n) {
    if (!n) return false;
    if (is_real_element(n) && n->tag == "slot") return true;
    for (const auto& ch : n->children) {
        if (subtree_has_slot(ch.get())) return true;
    }
    return false;
}

void notify_slot_change(DomBridge* br, JSRuntime* r, Node* sr) {
    if (!br || !r || !sr || !sr->shadow_host || !isTag(br->slot_change_fn, TAG_FUNC)) return;
    JSVal arg = wrap_node(br, sr);
    GcFrame gf{r->gcTop, &arg, 1};
    r->gcTop = &gf;
    call_ce_hook_safe(*r, br->slot_change_fn, &arg, 1);
    r->gcTop = gf.prev;
}

void notify_attr_slot_change(DomBridge* br, JSRuntime* r, Node* n, std::string_view key, bool changed) {
    if (!br || !r || !n || !changed) return;
    if (ascii_ieq(key, "slot") && n->parent && n->parent->shadow_root) {
        notify_slot_change(br, r, n->parent->shadow_root.get());
    } else if (is_real_element(n) && n->tag == "slot" && ascii_ieq(key, "name")) {
        if (Node* sr = find_enclosing_shadow_root(n)) notify_slot_change(br, r, sr);
    }
}

std::unique_ptr<Node> detach_node(DomBridge* b, Node* child) {
    if (!b || !child) return nullptr;
    auto dit = b->detached_nodes.find(child->id);
    if (dit != b->detached_nodes.end()) {
        auto owned = std::move(dit->second);
        b->detached_nodes.erase(dit);
        return owned;
    }
    if (child->parent) {
        return child->parent->remove_child(child);
    }
    return nullptr;
}

bool insert_node_before(DomBridge* b, Node* parent, Node* child, Node* ref) {
    if (!b || !parent || !child || is_ancestor(child, parent)) return false;

    if (is_fragment(child)) {
        size_t pos = parent->children.size();
        if (ref) {
            bool found = false;
            for (size_t i = 0; i < parent->children.size(); ++i) {
                if (parent->children[i].get() == ref) {
                    pos = i;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        std::vector<std::unique_ptr<Node>> moved;
        moved.swap(child->children);
        parent->insert_children_before(pos, std::move(moved));
        mark_dom_mutated(b->doc, parent, true, true);
        return true;
    }

    if (child == ref) return true;
    auto owned = detach_node(b, child);
    if (!owned) return false;

    if (!ref) {
        parent->append_child(std::move(owned));
        mark_dom_mutated(b->doc, parent, true, true);
        return true;
    }

    for (size_t i = 0; i < parent->children.size(); ++i) {
        if (parent->children[i].get() == ref) {
            parent->insert_child_before(std::move(owned), i);
            mark_dom_mutated(b->doc, parent, true, true);
            return true;
        }
    }

    // ref not found in parent: restore detached node
    uint32_t cid = owned->id;
    b->detached_nodes[cid] = std::move(owned);
    return false;
}

std::unique_ptr<Node> clone_node_rec(DomBridge* br, Document* doc, const Node* src, bool deep) {
    if (!doc || !src) return nullptr;
    auto copy = std::make_unique<Node>();
    copy->id = doc->next_id++;
    copy->type = src->type;
    copy->tag = src->tag;
    copy->text = src->text;
    copy->attrs = src->attrs;
    if (br) {
        auto nit = br->crypto_nonces.find(src->id);
        if (nit != br->crypto_nonces.end()) {
            br->crypto_nonces[copy->id] = nit->second;
        }
    }
    if (copy->is_element() && doc->defined_custom_elements.count(copy->tag))
        copy->custom_defined = true;
    if (deep) {
        if (src->is_element() && src->tag == "template" && src->template_content) {
            copy->template_content = clone_node_rec(br, doc, src->template_content.get(), true);
        }
        for (const auto& ch : src->children) {
            auto ch_copy = clone_node_rec(br, doc, ch.get(), true);
            if (ch_copy) copy->append_child(std::move(ch_copy));
        }
    }
    return copy;
}

bool nodes_equal_rec(const Node* a, const Node* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->type != b->type) return false;
    const bool a_frag = is_fragment(a);
    const bool b_frag = is_fragment(b);
    if (a_frag != b_frag) return false;
    if (!a_frag) {
        switch (a->type) {
        case NodeType::Element:
            if (a->tag != b->tag) return false;
            if (a->attrs.size() != b->attrs.size()) return false;
            for (const auto& kv : a->attrs) {
                if (!b->has_attr(kv.first) || b->attr(kv.first) != kv.second)
                    return false;
            }
            break;
        case NodeType::Text:
        case NodeType::Comment:
            if (a->text != b->text) return false;
            break;
        case NodeType::Document:
            break;
        }
    }
    if (a->children.size() != b->children.size()) return false;
    for (size_t i = 0; i < a->children.size(); ++i) {
        if (!nodes_equal_rec(a->children[i].get(), b->children[i].get()))
            return false;
    }
    return true;
}

bool nodes_equal_js(JSRuntime* r, JSVal a, JSVal b, int depth) {
    if (a == b) return true;
    if (depth > 128 || !isTag(a, TAG_OBJ) || !isTag(b, TAG_OBJ)) return false;
    if (Node* na = unwrap_node(r, a)) {
        if (Node* nb = unwrap_node(r, b)) return nodes_equal_rec(na, nb);
    }
    JSVal ab_roots[2] = {a, b};
    GcFrame gf_ab{r->gcTop, ab_roots, 2};
    r->gcTop = &gf_ab;
    auto finish = [&](bool res) {
        r->gcTop = gf_ab.prev;
        return res;
    };
    JSVal nt_a_v = r->getProp(ab_roots[0], r->internProp("nodeType"));
    JSVal nt_b_v = r->getProp(ab_roots[1], r->internProp("nodeType"));
    if (!isNum(nt_a_v) || !isNum(nt_b_v)) return finish(false);
    int nt = static_cast<int>(toNumber(nt_a_v));
    if (nt != static_cast<int>(toNumber(nt_b_v)) || nt < 1 || nt > 11) return finish(false);
    auto str_prop = [&](JSVal obj, const char* name) -> std::string {
        JSVal v = r->getProp(obj, r->internProp(name));
        return (v == JS_NULL || v == JS_UNDEF) ? std::string() : r->toString(v);
    };
    if (nt == 10) { // DocumentType
        if (str_prop(ab_roots[0], "name") != str_prop(ab_roots[1], "name") ||
            str_prop(ab_roots[0], "publicId") != str_prop(ab_roots[1], "publicId") ||
            str_prop(ab_roots[0], "systemId") != str_prop(ab_roots[1], "systemId"))
            return finish(false);
    } else if (nt == 3 || nt == 4 || nt == 8) { // Text, CDATASection, Comment
        if (str_prop(ab_roots[0], "nodeValue") != str_prop(ab_roots[1], "nodeValue")) return finish(false);
    } else if (nt == 7) { // ProcessingInstruction
        if (str_prop(ab_roots[0], "target") != str_prop(ab_roots[1], "target") ||
            str_prop(ab_roots[0], "data") != str_prop(ab_roots[1], "data"))
            return finish(false);
    } else if (nt == 1) { // Element
        std::string la = str_prop(ab_roots[0], "localName");
        std::string lb = str_prop(ab_roots[1], "localName");
        if (la.empty()) la = ascii_lower(str_prop(ab_roots[0], "tagName"));
        if (lb.empty()) lb = ascii_lower(str_prop(ab_roots[1], "tagName"));
        if (la != lb) return finish(false);
        JSVal attr_roots[2] = {
            r->getProp(ab_roots[0], r->internProp("attributes")),
            r->getProp(ab_roots[1], r->internProp("attributes"))
        };
        GcFrame gf_attr{r->gcTop, attr_roots, 2};
        r->gcTop = &gf_attr;
        auto attr_len = [&](JSVal v) -> u32 {
            if (isTag(v, TAG_ARR)) return asPtr<JSArray>(v)->len;
            if (isTag(v, TAG_OBJ)) {
                JSVal lv = r->getProp(v, r->internProp("length"));
                if (isNum(lv) && asNum(lv) >= 0.0) return static_cast<u32>(asNum(lv));
            }
            return 0;
        };
        auto attr_at = [&](JSVal v, u32 idx) -> JSVal {
            if (isTag(v, TAG_ARR)) return r->arrGetAt(asPtr<JSArray>(v), idx);
            if (isTag(v, TAG_OBJ)) return r->getProp(v, r->internProp(std::to_string(idx)));
            return JS_UNDEF;
        };
        u32 alen = attr_len(attr_roots[0]);
        u32 blen = attr_len(attr_roots[1]);
        bool attrs_ok = (alen == blen);
        for (u32 i = 0; attrs_ok && i < alen; ++i) {
            JSVal item_a = attr_at(attr_roots[0], i);
            std::string an = str_prop(item_a, "name");
            std::string av = str_prop(item_a, "value");
            bool matched = false;
            for (u32 j = 0; j < blen; ++j) {
                JSVal item_b = attr_at(attr_roots[1], j);
                if (str_prop(item_b, "name") == an && str_prop(item_b, "value") == av) {
                    matched = true;
                    break;
                }
            }
            if (!matched) attrs_ok = false;
        }
        r->gcTop = gf_attr.prev;
        if (!attrs_ok) return finish(false);
    }
    JSVal roots[2] = {
        r->getProp(ab_roots[0], r->internProp("childNodes")),
        r->getProp(ab_roots[1], r->internProp("childNodes"))
    };
    GcFrame gf{r->gcTop, roots, 2};
    r->gcTop = &gf;
    u32 clen_a = isTag(roots[0], TAG_ARR) ? asPtr<JSArray>(roots[0])->len : 0;
    u32 clen_b = isTag(roots[1], TAG_ARR) ? asPtr<JSArray>(roots[1])->len : 0;
    bool ok = (clen_a == clen_b);
    for (u32 i = 0; ok && i < clen_a; ++i) {
        if (!nodes_equal_js(r, r->arrGetAt(asPtr<JSArray>(roots[0]), i), r->arrGetAt(asPtr<JSArray>(roots[1]), i), depth + 1)) {
            ok = false;
            break;
        }
    }
    r->gcTop = gf.prev;
    return finish(ok);
}

bool is_void_tag(std::string_view tag) {
    return tag == "area" || tag == "base" || tag == "br" || tag == "col" ||
           tag == "embed" || tag == "hr" || tag == "img" || tag == "input" ||
           tag == "link" || tag == "meta" || tag == "param" || tag == "source" ||
           tag == "track" || tag == "wbr";
}

void append_escaped_text(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        default: out.push_back(c); break;
        }
    }
}

void append_escaped_attr(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        default: out.push_back(c); break;
        }
    }
}

void serialize_html_node(const Node* n, std::string& out, bool raw_text = false) {
    if (!n) return;
    if (n->type == NodeType::Text) {
        if (raw_text) out += n->text;
        else append_escaped_text(out, n->text);
        return;
    }
    if (n->type == NodeType::Comment) {
        out += "<!--";
        out += n->text;
        out += "-->";
        return;
    }
    if (n->type == NodeType::Document || is_fragment(n)) {
        for (const auto& ch : n->children) serialize_html_node(ch.get(), out, false);
        return;
    }
    out.push_back('<');
    out += n->tag;
    for (const auto& kv : n->attrs) {
        out.push_back(' ');
        out += kv.first;
        out += "=\"";
        append_escaped_attr(out, kv.second);
        out.push_back('"');
    }
    out.push_back('>');
    if (is_void_tag(n->tag)) return;
    bool child_raw = (n->tag == "script" || n->tag == "style");
    for (const auto& ch : n->children) serialize_html_node(ch.get(), out, child_raw);
    out += "</";
    out += n->tag;
    out.push_back('>');
}

std::string serialize_inner_html(const Node* n) {
    if (!n) return {};
    std::string out;
    bool raw = is_real_element(n) && (n->tag == "script" || n->tag == "style");
    for (const auto& ch : n->children) serialize_html_node(ch.get(), out, raw);
    return out;
}

void find_tag_subtree(Node* n, std::string_view tag_low, std::vector<Node*>& out, bool include_self) {
    if (!n) return;
    if (include_self && is_real_element(n) && (tag_low == "*" || n->tag == tag_low))
        out.push_back(n);
    for (const auto& ch : n->children) find_tag_subtree(ch.get(), tag_low, out, true);
}

void find_class_subtree(Node* n, const std::vector<std::string_view>& classes, std::vector<Node*>& out, bool include_self) {
    if (!n || classes.empty()) return;
    if (include_self && is_real_element(n)) {
        bool all = true;
        for (auto c : classes) {
            if (!n->has_class(c)) { all = false; break; }
        }
        if (all) out.push_back(n);
    }
    for (const auto& ch : n->children) find_class_subtree(ch.get(), classes, out, true);
}

JSVal wrap_node(DomBridge* b, Node* n);

bool is_js_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}
bool is_js_ident_part(char c) {
    return is_js_ident_start(c) || (c >= '0' && c <= '9');
}

std::vector<std::string> extract_top_level_decls(std::string_view code, bool var_and_fn_only = false) {
    static const std::unordered_set<std::string_view> kSkip = {
        "window", "self", "globalThis", "document", "location", "parent", "top",
        "frameElement", "history", "performance", "requestAnimationFrame", "cancelAnimationFrame",
        "addEventListener", "removeEventListener",
        "dispatchEvent", "postMessage", "if", "else", "for", "while", "do", "switch",
        "case", "break", "continue", "default", "return", "throw", "try", "catch",
        "finally", "new", "delete", "typeof", "void", "in", "instanceof", "this",
        "super", "true", "false", "null", "undefined", "var", "let", "const",
        "function", "class", "async", "await", "yield", "import", "export", "from", "of"
    };
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    int depth = 0;
    size_t i = 0, n = code.size();
    while (i < n) {
        char c = code[i];
        if (c == '/' && i + 1 < n && code[i + 1] == '/') {
            i += 2;
            while (i < n && code[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && code[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(code[i] == '*' && code[i + 1] == '/')) ++i;
            i = std::min(n, i + 2);
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            char q = c;
            ++i;
            while (i < n && code[i] != q) {
                if (code[i] == '\\' && i + 1 < n) ++i;
                ++i;
            }
            if (i < n) ++i;
            continue;
        }
        if (c == '{' || c == '(' || c == '[') { ++depth; ++i; continue; }
        if (c == '}' || c == ')' || c == ']') { if (depth > 0) --depth; ++i; continue; }
        if (depth == 0 && is_js_ident_start(c)) {
            size_t st = i;
            while (i < n && is_js_ident_part(code[i])) ++i;
            std::string_view kw = code.substr(st, i - st);
            bool match = (kw == "function" || kw == "var") ||
                         (!var_and_fn_only && (kw == "class" || kw == "let" || kw == "const"));
            if (match) {
                size_t j = i;
                while (j < n && (code[j] == ' ' || code[j] == '\t' || code[j] == '\r' || code[j] == '\n' || code[j] == '*')) ++j;
                if (j < n && is_js_ident_start(code[j])) {
                    size_t id_st = j;
                    while (j < n && is_js_ident_part(code[j])) ++j;
                    std::string_view id = code.substr(id_st, j - id_st);
                    if (!kSkip.count(id)) {
                        std::string s(id);
                        if (seen.insert(s).second) out.push_back(std::move(s));
                    }
                    i = j;
                }
            }
            continue;
        }
        ++i;
    }
    return out;
}

JSVal make_native_fn(JSRuntime* rt, JSNativeFn fn, const char* name, bool pin = false) {
    JSClosure* cl = rt->newClosure(nullptr, fn);
    cl->nativeName = name;
    if (pin) {
        cl->flags |= GC_PIN;
        ClosureSlabPool::markSlow(cl);
    }
    return fromPtr(TAG_FUNC, cl);
}

bool is_paint_only_style_prop(std::string_view prop, std::string_view val) {
    if (prop.size() >= 2 && prop[0] == '-' && prop[1] == '-') return false;
    if (val.find("var(") != std::string_view::npos || val.find("VAR(") != std::string_view::npos)
        return false;
    if (prop == "visibility") return !ascii_ieq(val, "collapse");
    return prop == "color" ||
           prop == "background-color" ||
           prop == "opacity" ||
           prop == "border-color" ||
           prop == "border-top-color" ||
           prop == "border-right-color" ||
           prop == "border-bottom-color" ||
           prop == "border-left-color" ||
           prop == "outline-color" ||
           prop == "text-decoration-color" ||
           prop == "caret-color" ||
           prop == "accent-color" ||
           prop == "fill" ||
           prop == "stroke";
}

void mark_inline_style_dirty(DomBridge* b, Node* n, std::string_view prop,
                             std::string_view new_val, std::string_view old_val) {
    if (!b || !b->doc) return;
    if (n && !n->connected) return;
    if (is_paint_only_style_prop(prop, new_val) &&
        (old_val.empty() || is_paint_only_style_prop(prop, old_val))) {
        mark_dom_mutated(b->doc, n, true, false);
    } else if (n && n->is_element()) {
        mark_dom_mutated(b->doc, n, true, true);
    } else {
        mark_dom_mutated(b->doc, nullptr, true, true);
    }
}

bool inline_prop_matches(std::string_view raw_prop, std::string_view norm_prop, bool is_custom) {
    return is_custom ? (raw_prop == norm_prop) : ascii_ieq(raw_prop, norm_prop);
}

std::string_view strip_important_view(std::string_view val) {
    val = trim_view(val);
    if (val.size() >= 10 && ascii_ieq(val.substr(val.size() - 10), "!important")) {
        val = trim_view(val.substr(0, val.size() - 10));
    }
    return val;
}

// Single-pass zero-allocation inline style property lookup
std::string get_inline_style_prop(const Node* n, std::string_view prop_in) {
    if (!n || prop_in.empty()) return {};
    std::string_view style = n->attr("style");
    if (style.empty()) return {};
    const bool is_custom = (prop_in.size() >= 2 && prop_in[0] == '-' && prop_in[1] == '-');
    std::string norm_prop = is_custom ? std::string(prop_in) : ascii_lower(prop_in);
    std::string_view found;
    size_t i = 0, len = style.size();
    while (i < len) {
        size_t semi = i;
        int paren = 0;
        char quote = 0;
        while (semi < len) {
            char c = style[semi];
            if (quote) {
                if (c == '\\' && semi + 1 < len) ++semi;
                else if (c == quote) quote = 0;
            } else {
                if (c == '\\' && semi + 1 < len) ++semi;
                else if (c == '"' || c == '\'') quote = c;
                else if (c == '(') ++paren;
                else if (c == ')' && paren > 0) --paren;
                else if (c == ';' && paren == 0) break;
            }
            ++semi;
        }
        std::string_view item = trim_view(style.substr(i, semi - i));
        i = (semi < len) ? (semi + 1) : len;
        size_t colon = item.find(':');
        if (colon == std::string_view::npos) continue;
        std::string_view p = trim_view(item.substr(0, colon));
        if (inline_prop_matches(p, norm_prop, is_custom)) {
            std::string_view v = strip_important_view(item.substr(colon + 1));
            if (!v.empty()) found = v;
        }
    }
    return std::string(found);
}

void set_inline_style_prop(DomBridge* b, Node* n, const std::string& prop_in, const std::string& val_in) {
    if (!n || prop_in.empty()) return;
    const bool is_custom = (prop_in.size() >= 2 && prop_in[0] == '-' && prop_in[1] == '-');
    std::string prop = is_custom ? prop_in : ascii_lower(prop_in);
    std::string_view val = trim_view(val_in);
    std::string_view style = n->attr("style");

    if (style.empty()) {
        if (val.empty()) return;
        std::string rebuilt;
        rebuilt.reserve(prop.size() + val.size() + 2);
        rebuilt += prop;
        rebuilt.push_back(':');
        rebuilt += val;
        rebuilt.push_back(';');
        n->set_attr("style", rebuilt);
        mark_inline_style_dirty(b, n, prop, val, {});
        return;
    }

    // Fast single-pass scan without allocating a std::vector<Declaration>
    size_t match_count = 0;
    size_t match_start = 0, match_end = 0;
    std::string_view match_val;
    size_t i = 0, len = style.size();
    while (i < len) {
        size_t decl_start = i;
        size_t semi = i;
        int paren = 0;
        char quote = 0;
        while (semi < len) {
            char c = style[semi];
            if (quote) {
                if (c == '\\' && semi + 1 < len) ++semi;
                else if (c == quote) quote = 0;
            } else {
                if (c == '\\' && semi + 1 < len) ++semi;
                else if (c == '"' || c == '\'') quote = c;
                else if (c == '(') ++paren;
                else if (c == ')' && paren > 0) --paren;
                else if (c == ';' && paren == 0) break;
            }
            ++semi;
        }
        size_t decl_end = (semi < len) ? (semi + 1) : len;
        std::string_view item = trim_view(style.substr(decl_start, semi - decl_start));
        i = decl_end;
        size_t colon = item.find(':');
        if (colon == std::string_view::npos) continue;
        std::string_view p = trim_view(item.substr(0, colon));
        if (inline_prop_matches(p, prop, is_custom)) {
            ++match_count;
            match_start = decl_start;
            match_end = decl_end;
            match_val = strip_important_view(item.substr(colon + 1));
        }
    }

    if (match_count == 1) {
        // Exact same value: skip DOM write and dirty flags completely!
        if (match_val == val) return;
        std::string old_val(match_val);
        std::string rebuilt;
        if (val.empty()) {
            rebuilt.reserve(style.size() - (match_end - match_start));
            rebuilt.append(style.substr(0, match_start));
            rebuilt.append(style.substr(match_end));
        } else {
            rebuilt.reserve(style.size() + prop.size() + val.size() + 4);
            rebuilt.append(style.substr(0, match_start));
            rebuilt += prop;
            rebuilt.push_back(':');
            rebuilt += val;
            rebuilt.push_back(';');
            rebuilt.append(style.substr(match_end));
        }
        n->set_attr("style", rebuilt);
        mark_inline_style_dirty(b, n, prop, val, old_val);
        return;
    }

    if (match_count == 0) {
        if (val.empty()) return;
        std::string rebuilt;
        rebuilt.reserve(style.size() + prop.size() + val.size() + 4);
        rebuilt.append(style);
        if (!rebuilt.empty() && rebuilt.back() != ';') rebuilt.push_back(';');
        rebuilt += prop;
        rebuilt.push_back(':');
        rebuilt += val;
        rebuilt.push_back(';');
        n->set_attr("style", rebuilt);
        mark_inline_style_dirty(b, n, prop, val, {});
        return;
    }

    // Fallback for duplicate declarations of the same property in raw style attribute
    std::string old_val(match_val);
    auto decls = parse_inline_style(style);
    std::string rebuilt;
    rebuilt.reserve(style.size() + prop.size() + val.size() + 4);
    bool emitted = false;
    for (const auto& d : decls) {
        if (d.property == prop) {
            if (!emitted && !val.empty()) {
                rebuilt += prop;
                rebuilt.push_back(':');
                rebuilt += val;
                rebuilt.push_back(';');
                emitted = true;
            }
            continue;
        }
        if (d.value.empty()) continue;
        rebuilt += d.property;
        rebuilt.push_back(':');
        rebuilt += d.value;
        rebuilt.push_back(';');
    }
    if (!emitted && !val.empty()) {
        rebuilt += prop;
        rebuilt.push_back(':');
        rebuilt += val;
        rebuilt.push_back(';');
    }
    n->set_attr("style", rebuilt);
    mark_inline_style_dirty(b, n, prop, val, old_val);
}

JSVal nat_style_set(JSRuntime* rt, JSVal, const JSVal* a, u32 argc) {
    if (argc < 3 || isSym(a[1])) return JS_TRUE;
    DomBridge* b = get_bridge(rt);
    if (!b || !b->doc || !isTag(a[0], TAG_OBJ)) return JS_TRUE;
    JSVal nid_v = rt->getObjProp(asPtr<JSObject>(a[0]), b->pid_nid);
    if (!isNum(nid_v)) return JS_TRUE;
    Node* n = find_node(b, static_cast<uint32_t>(asNum(nid_v)));
    if (!n) return JS_TRUE;

    std::string key = rt->toString(a[1]);
    std::string val = (a[2] == JS_NULL || a[2] == JS_UNDEF) ? std::string{} : rt->toString(a[2]);
    if (key == "cssText") {
        if (n->attr("style") == val) return JS_TRUE;
        n->set_attr("style", val);
        mark_dom_mutated(b->doc, n, true, true);
        return JS_TRUE;
    }
    std::string prop = (key.rfind("--", 0) == 0) ? key : camel_to_kebab(key);
    set_inline_style_prop(b, n, prop, val);
    return JS_TRUE;
}

JSVal nat_style_get(JSRuntime* rt, JSVal, const JSVal* a, u32 argc) {
    if (argc < 2) return fromPtr(TAG_STR, rt->emptyStr);
    if (isSym(a[1])) {
        if (isTag(a[0], TAG_OBJ))
            return rt->getObjProp(asPtr<JSObject>(a[0]), rt->propKeyId(a[1]), nullptr, argc > 2 ? a[2] : a[0]);
        return JS_UNDEF;
    }
    DomBridge* b = get_bridge(rt);
    if (!b || !b->doc) return fromPtr(TAG_STR, rt->emptyStr);

    std::string key = rt->toString(a[1]);
    // Return methods from target / shared CSSStyleDeclaration.prototype (setProperty, getPropertyValue, removeProperty, item, etc.)
    if (isTag(a[0], TAG_OBJ)) {
        JSVal own = rt->getObjProp(asPtr<JSObject>(a[0]), rt->internProp(key));
        if (own != JS_UNDEF) return own;
    }

    JSVal nid_v = isTag(a[0], TAG_OBJ) ? rt->getObjProp(asPtr<JSObject>(a[0]), b->pid_nid) : JS_UNDEF;
    if (!isNum(nid_v)) return fromPtr(TAG_STR, rt->emptyStr);
    Node* n = find_node(b, static_cast<uint32_t>(asNum(nid_v)));
    if (!n) return fromPtr(TAG_STR, rt->emptyStr);

    if (key == "cssText") return fromPtr(TAG_STR, rt->newString(n->attr("style")));
    if (key == "length") return fromNum(static_cast<double>(parse_inline_style(n->attr("style")).size()));

    std::string prop = (key.rfind("--", 0) == 0) ? key : camel_to_kebab(key);
    return fromPtr(TAG_STR, rt->newString(get_inline_style_prop(n, prop)));
}

JSVal make_style_proxy(DomBridge* b, uint32_t nid) {
    JSRuntime* rt = b->rt;
    JSObject* target = rt->newObject(0, b->style_proto ? b->style_proto : rt->objProto);
    JSVal roots[2] = {fromPtr(TAG_OBJ, target), fromPtr(TAG_OBJ, b->style_handler)};
    GcFrame gf{rt->gcTop, roots, 2};
    rt->gcTop = &gf;
    rt->setObjProp(target, b->pid_nid, fromNum(static_cast<double>(nid)));
    JSVal res = rt->construct(rt->globals[b->gid_proxy], roots, 2);
    rt->gcTop = gf.prev;
    return res;
}

JSVal make_dataset_proxy(DomBridge* b, uint32_t nid) {
    JSRuntime* rt = b->rt;
    JSObject* target = rt->newObject(0, b->dataset_proto ? b->dataset_proto : rt->objProto);
    JSVal roots[2] = {fromPtr(TAG_OBJ, target), fromPtr(TAG_OBJ, b->dataset_handler)};
    GcFrame gf{rt->gcTop, roots, 2};
    rt->gcTop = &gf;
    rt->setObjProp(target, b->pid_nid, fromNum(static_cast<double>(nid)));
    JSVal res = rt->construct(rt->globals[b->gid_proxy], roots, 2);
    rt->gcTop = gf.prev;
    return res;
}

bool parse_nonneg_index(std::string_view s, size_t& out) {
    if (s.empty() || (s.size() > 1 && s[0] == '0')) return false;
    size_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        if (v > 1000000u) return false;
        v = v * 10u + static_cast<size_t>(c - '0');
    }
    out = v;
    return true;
}

JSVal make_classlist_obj(DomBridge* b, uint32_t nid) {
    JSRuntime* rt = b->rt;
    JSObject* cl = rt->newObject(0, b->dom_token_list_proto ? b->dom_token_list_proto : rt->objProto);
    JSVal roots[2] = {fromPtr(TAG_OBJ, cl), fromPtr(TAG_OBJ, b->classlist_handler)};
    GcFrame gf{rt->gcTop, roots, 2};
    rt->gcTop = &gf;
    rt->setObjProp(cl, b->pid_nid, fromNum(static_cast<double>(nid)));
    JSVal res = rt->construct(rt->globals[b->gid_proxy], roots, 2);
    rt->gcTop = gf.prev;
    return res;
}

void init_shared_dom_proxy_handlers(DomBridge* b) {
    JSRuntime* rt = b->rt;

    // 1. Shared CSSStyleDeclaration prototype + style Proxy handler (zero per-element closures)
    if (!b->style_proto) b->style_proto = rt->newObject(0, rt->objProto);
    rt->setObjProp(b->style_proto, rt->internProp("setProperty"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2 || !isTag(th, TAG_OBJ)) return JS_UNDEF;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (n) {
            std::string val = (a[1] == JS_NULL || a[1] == JS_UNDEF) ? std::string{} : r->toString(a[1]);
            set_inline_style_prop(br, n, r->toString(a[0]), val);
        }
        return JS_UNDEF;
    }, "setProperty"));
    rt->setObjProp(b->style_proto, rt->internProp("getPropertyValue"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1 || !isTag(th, TAG_OBJ)) return fromPtr(TAG_STR, r->emptyStr);
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_STR, r->emptyStr);
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        return fromPtr(TAG_STR, r->newString(get_inline_style_prop(n, r->toString(a[0]))));
    }, "getPropertyValue"));
    rt->setObjProp(b->style_proto, rt->internProp("removeProperty"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1 || !isTag(th, TAG_OBJ)) return fromPtr(TAG_STR, r->emptyStr);
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_STR, r->emptyStr);
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        std::string prop = r->toString(a[0]);
        std::string old = get_inline_style_prop(n, prop);
        set_inline_style_prop(br, n, prop, "");
        return fromPtr(TAG_STR, r->newString(old));
    }, "removeProperty"));
    rt->setObjProp(b->style_proto, rt->internProp("item"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1 || !isTag(th, TAG_OBJ)) return fromPtr(TAG_STR, r->emptyStr);
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_STR, r->emptyStr);
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!n) return fromPtr(TAG_STR, r->emptyStr);
        auto decls = parse_inline_style(n->attr("style"));
        int64_t idx = static_cast<int64_t>(toNumber(a[0]));
        if (idx < 0 || static_cast<size_t>(idx) >= decls.size()) return fromPtr(TAG_STR, r->emptyStr);
        return fromPtr(TAG_STR, r->newString(decls[static_cast<size_t>(idx)].property));
    }, "item"));

    b->style_handler = rt->newObject(0, rt->objProto);
    rt->setObjProp(b->style_handler, rt->internProp("get"), make_native_fn(rt, nat_style_get, "get"));
    rt->setObjProp(b->style_handler, rt->internProp("set"), make_native_fn(rt, nat_style_set, "set"));
    rt->setObjProp(b->style_handler, rt->internProp("deleteProperty"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || isSym(a[1]) || !isTag(a[0], TAG_OBJ)) return JS_TRUE;
        auto* br = get_bridge(r);
        if (!br) return JS_TRUE;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_TRUE;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (n) {
            std::string key = r->toString(a[1]);
            std::string prop = (key.rfind("--", 0) == 0) ? key : camel_to_kebab(key);
            set_inline_style_prop(br, n, prop, "");
        }
        return JS_TRUE;
    }, "deleteProperty"));
    rt->setObjProp(b->style_handler, rt->internProp("has"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || !isTag(a[0], TAG_OBJ)) return JS_FALSE;
        if (isSym(a[1])) return r->evalBin(B_IN, a[1], a[0]);
        auto* br = get_bridge(r);
        if (!br) return JS_FALSE;
        std::string key = r->toString(a[1]);
        if (key == "cssText" || key == "length") return JS_TRUE;
        if (r->evalBin(B_IN, a[1], a[0]) == JS_TRUE) return JS_TRUE;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_FALSE;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        std::string prop = (key.rfind("--", 0) == 0) ? key : camel_to_kebab(key);
        return (n && !get_inline_style_prop(n, prop).empty()) ? JS_TRUE : JS_FALSE;
    }, "has"));
    rt->setObjProp(b->style_handler, rt->internProp("ownKeys"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSArray* arr = r->newArray(0);
        if (argc < 1 || !isTag(a[0], TAG_OBJ)) return fromPtr(TAG_ARR, arr);
        auto* br = get_bridge(r);
        if (!br) return fromPtr(TAG_ARR, arr);
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_ARR, arr);
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!n) return fromPtr(TAG_ARR, arr);
        auto decls = parse_inline_style(n->attr("style"));
        r->arrEnsure(arr, static_cast<u32>(decls.size()));
        for (const auto& d : decls) {
            r->arrAppend(arr, fromPtr(TAG_STR, r->newString(d.property)));
        }
        return fromPtr(TAG_ARR, arr);
    }, "ownKeys"));
    rt->setObjProp(b->style_handler, rt->internProp("getOwnPropertyDescriptor"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || isSym(a[1]) || !isTag(a[0], TAG_OBJ)) return JS_UNDEF;
        auto* br = get_bridge(r);
        if (!br) return JS_UNDEF;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!n) return JS_UNDEF;
        std::string key = r->toString(a[1]);
        std::string prop = (key.rfind("--", 0) == 0) ? key : camel_to_kebab(key);
        std::string val = get_inline_style_prop(n, prop);
        if (val.empty()) return JS_UNDEF;
        JSObject* desc = r->newObject(0, r->objProto);
        r->setObjProp(desc, r->internProp("value"), fromPtr(TAG_STR, r->newString(val)));
        r->setObjProp(desc, r->internProp("writable"), JS_TRUE);
        r->setObjProp(desc, r->internProp("enumerable"), JS_TRUE);
        r->setObjProp(desc, r->internProp("configurable"), JS_TRUE);
        return fromPtr(TAG_OBJ, desc);
    }, "getOwnPropertyDescriptor"));

    // 2. Shared DOMStringMap dataset Proxy handler
    b->dataset_handler = rt->newObject(0, rt->objProto);
    rt->setObjProp(b->dataset_handler, rt->internProp("get"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2) return JS_UNDEF;
        if (isSym(a[1])) {
            return r->getObjProp(r->objProto, r->propKeyId(a[1]), nullptr, argc > 2 ? a[2] : a[0]);
        }
        auto* br = get_bridge(r);
        if (!br || !isTag(a[0], TAG_OBJ)) return JS_UNDEF;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!n) return JS_UNDEF;
        std::string key = r->toString(a[1]);
        std::string attr = "data-" + camel_to_kebab(key);
        if (!n->has_attr(attr)) {
            return r->getObjProp(r->objProto, r->internProp(key), nullptr, argc > 2 ? a[2] : a[0]);
        }
        return fromPtr(TAG_STR, r->newString(n->attr(attr)));
    }, "get"));
    rt->setObjProp(b->dataset_handler, rt->internProp("set"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 3 || isSym(a[1]) || !isTag(a[0], TAG_OBJ)) return JS_TRUE;
        auto* br = get_bridge(r);
        if (!br) return JS_TRUE;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_TRUE;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (n) {
            std::string attr = "data-" + camel_to_kebab(r->toString(a[1]));
            std::string val = r->toString(a[2]);
            if (!n->has_attr(attr) || n->attr(attr) != val) {
                n->set_attr(attr, val);
                mark_dom_mutated(br->doc, n, true, true);
            }
        }
        return JS_TRUE;
    }, "set"));
    rt->setObjProp(b->dataset_handler, rt->internProp("deleteProperty"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || isSym(a[1]) || !isTag(a[0], TAG_OBJ)) return JS_TRUE;
        auto* br = get_bridge(r);
        if (!br) return JS_TRUE;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_TRUE;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (n) {
            std::string attr = "data-" + camel_to_kebab(r->toString(a[1]));
            if (n->has_attr(attr)) {
                n->remove_attr(attr);
                mark_dom_mutated(br->doc, n, true, true);
            }
        }
        return JS_TRUE;
    }, "deleteProperty"));
    rt->setObjProp(b->dataset_handler, rt->internProp("has"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || isSym(a[1]) || !isTag(a[0], TAG_OBJ)) return JS_FALSE;
        auto* br = get_bridge(r);
        if (!br) return JS_FALSE;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_FALSE;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        return (n && n->has_attr("data-" + camel_to_kebab(r->toString(a[1])))) ? JS_TRUE : JS_FALSE;
    }, "has"));
    rt->setObjProp(b->dataset_handler, rt->internProp("ownKeys"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSArray* arr = r->newArray(0);
        if (argc < 1 || !isTag(a[0], TAG_OBJ)) return fromPtr(TAG_ARR, arr);
        auto* br = get_bridge(r);
        if (!br) return fromPtr(TAG_ARR, arr);
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_ARR, arr);
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!n) return fromPtr(TAG_ARR, arr);
        for (const auto& kv : n->attrs) {
            if (kv.first.rfind("data-", 0) == 0) {
                r->arrAppend(arr, fromPtr(TAG_STR, r->newString(kebab_to_camel(std::string_view(kv.first).substr(5)))));
            }
        }
        return fromPtr(TAG_ARR, arr);
    }, "ownKeys"));
    rt->setObjProp(b->dataset_handler, rt->internProp("getOwnPropertyDescriptor"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || isSym(a[1]) || !isTag(a[0], TAG_OBJ)) return JS_UNDEF;
        auto* br = get_bridge(r);
        if (!br) return JS_UNDEF;
        JSVal nid_v = r->getObjProp(asPtr<JSObject>(a[0]), br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* n = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!n) return JS_UNDEF;
        std::string attr = "data-" + camel_to_kebab(r->toString(a[1]));
        if (!n->has_attr(attr)) return JS_UNDEF;
        JSObject* desc = r->newObject(0, r->objProto);
        r->setObjProp(desc, r->internProp("value"), fromPtr(TAG_STR, r->newString(n->attr(attr))));
        r->setObjProp(desc, r->internProp("writable"), JS_TRUE);
        r->setObjProp(desc, r->internProp("enumerable"), JS_TRUE);
        r->setObjProp(desc, r->internProp("configurable"), JS_TRUE);
        return fromPtr(TAG_OBJ, desc);
    }, "getOwnPropertyDescriptor"));

    // 3. Shared DOMTokenList prototype + classList Proxy handler
    if (!b->dom_token_list_proto) b->dom_token_list_proto = rt->newObject(0, rt->objProto);
    JSObject* clp = b->dom_token_list_proto;
    rt->defineAccessor(clp, rt->internProp("length"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ)) return fromNum(0.0);
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return fromNum(0.0);
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        return fromNum(nd ? static_cast<double>(split_ws(nd->attr("class")).size()) : 0.0);
    }, "length"), false);
    rt->defineAccessor(clp, rt->internProp("value"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ)) return fromPtr(TAG_STR, r->emptyStr);
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_STR, r->emptyStr);
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        return fromPtr(TAG_STR, nd ? r->newString(nd->attr("class")) : r->emptyStr);
    }, "value"), false);
    rt->defineAccessor(clp, rt->internProp("value"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ) || argc == 0) return JS_UNDEF;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (nd) {
            std::string val = r->toString(a[0]);
            if (nd->attr("class") != val) {
                nd->set_attr("class", val);
                mark_dom_mutated(br->doc, nd, true, true);
            }
        }
        return JS_UNDEF;
    }, "value"), true);
    rt->setObjProp(clp, rt->internProp("add"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ)) return JS_UNDEF;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (nd) {
            for (u32 i = 0; i < n; ++i) nd->add_class(r->toString(a[i]));
            mark_dom_mutated(br->doc, nd, true, true);
        }
        return JS_UNDEF;
    }, "add"));
    rt->setObjProp(clp, rt->internProp("remove"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ)) return JS_UNDEF;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (nd) {
            for (u32 i = 0; i < n; ++i) nd->remove_class(r->toString(a[i]));
            mark_dom_mutated(br->doc, nd, true, true);
        }
        return JS_UNDEF;
    }, "remove"));
    rt->setObjProp(clp, rt->internProp("toggle"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ) || n == 0) return JS_FALSE;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_FALSE;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!nd) return JS_FALSE;
        std::string cls = r->toString(a[0]);
        bool on = false;
        if (n >= 2 && a[1] != JS_UNDEF) {
            on = isTruthy(a[1]);
            if (on) nd->add_class(cls);
            else nd->remove_class(cls);
        } else {
            on = nd->toggle_class(cls);
        }
        mark_dom_mutated(br->doc, nd, true, true);
        return on ? JS_TRUE : JS_FALSE;
    }, "toggle"));
    rt->setObjProp(clp, rt->internProp("contains"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ) || n == 0) return JS_FALSE;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_FALSE;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        return (nd && nd->has_class(r->toString(a[0]))) ? JS_TRUE : JS_FALSE;
    }, "contains"));
    rt->setObjProp(clp, rt->internProp("replace"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ) || n < 2) return JS_FALSE;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_FALSE;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!nd) return JS_FALSE;
        std::string old_c = r->toString(a[0]);
        if (!nd->has_class(old_c)) return JS_FALSE;
        nd->remove_class(old_c);
        nd->add_class(r->toString(a[1]));
        mark_dom_mutated(br->doc, nd, true, true);
        return JS_TRUE;
    }, "replace"));
    rt->setObjProp(clp, rt->internProp("supports"), make_native_fn(rt, [](JSRuntime*, JSVal, const JSVal*, u32) -> JSVal {
        return JS_FALSE;
    }, "supports"));
    rt->setObjProp(clp, rt->internProp("item"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ) || n == 0) return JS_NULL;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_NULL;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!nd) return JS_NULL;
        auto toks = split_ws(nd->attr("class"));
        int64_t idx = static_cast<int64_t>(toNumber(a[0]));
        if (idx < 0 || static_cast<size_t>(idx) >= toks.size()) return JS_NULL;
        return fromPtr(TAG_STR, r->newString(toks[static_cast<size_t>(idx)]));
    }, "item"));
    rt->setObjProp(clp, rt->internProp("toString"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ)) return fromPtr(TAG_STR, r->emptyStr);
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return fromPtr(TAG_STR, r->emptyStr);
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        return fromPtr(TAG_STR, nd ? r->newString(nd->attr("class")) : r->emptyStr);
    }, "toString"));
    rt->setObjProp(clp, rt->internProp("forEach"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !isTag(th, TAG_OBJ) || n == 0 || !isTag(a[0], TAG_FUNC)) return JS_UNDEF;
        JSVal nid_v = r->getProp(th, br->pid_nid);
        if (!isNum(nid_v)) return JS_UNDEF;
        Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
        if (!nd) return JS_UNDEF;
        auto toks = split_ws(nd->attr("class"));
        JSVal this_arg = (n >= 2) ? a[1] : JS_UNDEF;
        for (size_t i = 0; i < toks.size(); ++i) {
            JSVal cb_args[3] = {fromPtr(TAG_STR, r->newString(toks[i])), fromNum(static_cast<double>(i)), th};
            r->call(a[0], this_arg, cb_args, 3);
        }
        return JS_UNDEF;
    }, "forEach"));
    JSVal values_fn = make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        DomBridge* br = get_bridge(r);
        JSArray* arr = r->newArray(0);
        if (br && isTag(th, TAG_OBJ)) {
            JSVal nid_v = r->getProp(th, br->pid_nid);
            Node* nd = isNum(nid_v) ? find_node(br, static_cast<uint32_t>(asNum(nid_v))) : nullptr;
            if (nd) {
                auto toks = split_ws(nd->attr("class"));
                r->arrEnsure(arr, static_cast<u32>(toks.size()));
                for (size_t i = 0; i < toks.size(); ++i)
                    r->arrAppend(arr, fromPtr(TAG_STR, r->newString(toks[i])));
            }
        }
        JSVal av = fromPtr(TAG_ARR, arr);
        JSVal it_fn = r->getProp(av, r->propSymIterator);
        return isTag(it_fn, TAG_FUNC) ? r->call(it_fn, av, nullptr, 0) : av;
    }, "values");
    rt->setObjProp(clp, rt->internProp("values"), values_fn);
    rt->setObjProp(clp, rt->propSymIterator, values_fn);
    rt->setObjProp(clp, rt->internProp("keys"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        DomBridge* br = get_bridge(r);
        JSArray* arr = r->newArray(0);
        if (br && isTag(th, TAG_OBJ)) {
            JSVal nid_v = r->getProp(th, br->pid_nid);
            Node* nd = isNum(nid_v) ? find_node(br, static_cast<uint32_t>(asNum(nid_v))) : nullptr;
            if (nd) {
                auto toks = split_ws(nd->attr("class"));
                r->arrEnsure(arr, static_cast<u32>(toks.size()));
                for (size_t i = 0; i < toks.size(); ++i)
                    arr->data[arr->len++] = fromNum(static_cast<double>(i));
            }
        }
        JSVal av = fromPtr(TAG_ARR, arr);
        JSVal it_fn = r->getProp(av, r->propSymIterator);
        return isTag(it_fn, TAG_FUNC) ? r->call(it_fn, av, nullptr, 0) : av;
    }, "keys"));
    rt->setObjProp(clp, rt->internProp("entries"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        DomBridge* br = get_bridge(r);
        JSArray* arr = r->newArray(0);
        if (br && isTag(th, TAG_OBJ)) {
            JSVal nid_v = r->getProp(th, br->pid_nid);
            Node* nd = isNum(nid_v) ? find_node(br, static_cast<uint32_t>(asNum(nid_v))) : nullptr;
            if (nd) {
                auto toks = split_ws(nd->attr("class"));
                r->arrEnsure(arr, static_cast<u32>(toks.size()));
                for (size_t i = 0; i < toks.size(); ++i) {
                    JSArray* pair = r->newArray(2);
                    pair->data[0] = fromNum(static_cast<double>(i));
                    pair->data[1] = fromPtr(TAG_STR, r->newString(toks[i]));
                    r->arrAppend(arr, fromPtr(TAG_ARR, pair));
                }
            }
        }
        JSVal av = fromPtr(TAG_ARR, arr);
        JSVal it_fn = r->getProp(av, r->propSymIterator);
        return isTag(it_fn, TAG_FUNC) ? r->call(it_fn, av, nullptr, 0) : av;
    }, "entries"));

    b->classlist_handler = rt->newObject(0, rt->objProto);
    rt->setObjProp(b->classlist_handler, rt->internProp("get"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || !isTag(a[0], TAG_OBJ)) return JS_UNDEF;
        JSObject* tObj = asPtr<JSObject>(a[0]);
        if (isSym(a[1])) return r->getObjProp(tObj, r->propKeyId(a[1]), nullptr, argc > 2 ? a[2] : a[0]);
        std::string key = r->toString(a[1]);
        size_t idx = 0;
        if (parse_nonneg_index(key, idx)) {
            DomBridge* br = get_bridge(r);
            if (!br) return JS_UNDEF;
            JSVal nid_v = r->getObjProp(tObj, br->pid_nid);
            if (!isNum(nid_v)) return JS_UNDEF;
            Node* nd = find_node(br, static_cast<uint32_t>(asNum(nid_v)));
            if (!nd) return JS_UNDEF;
            auto toks = split_ws(nd->attr("class"));
            if (idx < toks.size()) return fromPtr(TAG_STR, r->newString(toks[idx]));
            return JS_UNDEF;
        }
        return r->getObjProp(tObj, r->internProp(key), nullptr, argc > 2 ? a[2] : a[0]);
    }, "get"));
    rt->setObjProp(b->classlist_handler, rt->internProp("set"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 3 || !isTag(a[0], TAG_OBJ)) return JS_FALSE;
        JSObject* tObj = asPtr<JSObject>(a[0]);
        return r->setObjPropBool(tObj, r->propKeyId(a[1]), a[2], nullptr, argc > 3 ? a[3] : a[0]) ? JS_TRUE : JS_FALSE;
    }, "set"));
    rt->setObjProp(b->classlist_handler, rt->internProp("has"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || !isTag(a[0], TAG_OBJ)) return JS_FALSE;
        JSObject* tObj = asPtr<JSObject>(a[0]);
        if (!isSym(a[1])) {
            size_t idx = 0;
            if (parse_nonneg_index(r->toString(a[1]), idx)) {
                DomBridge* br = get_bridge(r);
                JSVal nid_v = br ? r->getObjProp(tObj, br->pid_nid) : JS_UNDEF;
                Node* nd = (br && isNum(nid_v)) ? find_node(br, static_cast<uint32_t>(asNum(nid_v))) : nullptr;
                return (nd && idx < split_ws(nd->attr("class")).size()) ? JS_TRUE : JS_FALSE;
            }
        }
        return r->evalBin(B_IN, a[1], a[0]);
    }, "has"));
    rt->setObjProp(b->classlist_handler, rt->internProp("ownKeys"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSArray* arr = r->newArray(0);
        if (argc < 1 || !isTag(a[0], TAG_OBJ)) return fromPtr(TAG_ARR, arr);
        JSObject* tObj = asPtr<JSObject>(a[0]);
        DomBridge* br = get_bridge(r);
        JSVal nid_v = br ? r->getObjProp(tObj, br->pid_nid) : JS_UNDEF;
        Node* nd = (br && isNum(nid_v)) ? find_node(br, static_cast<uint32_t>(asNum(nid_v))) : nullptr;
        if (nd) {
            auto toks = split_ws(nd->attr("class"));
            r->arrEnsure(arr, static_cast<u32>(toks.size()));
            for (size_t i = 0; i < toks.size(); ++i)
                r->arrAppend(arr, fromPtr(TAG_STR, r->newString(std::to_string(i))));
        }
        return fromPtr(TAG_ARR, arr);
    }, "ownKeys"));
    rt->setObjProp(b->classlist_handler, rt->internProp("getOwnPropertyDescriptor"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2 || !isTag(a[0], TAG_OBJ)) return JS_UNDEF;
        JSObject* tObj = asPtr<JSObject>(a[0]);
        if (!isSym(a[1])) {
            size_t idx = 0;
            if (parse_nonneg_index(r->toString(a[1]), idx)) {
                DomBridge* br = get_bridge(r);
                JSVal nid_v = br ? r->getObjProp(tObj, br->pid_nid) : JS_UNDEF;
                Node* nd = (br && isNum(nid_v)) ? find_node(br, static_cast<uint32_t>(asNum(nid_v))) : nullptr;
                if (!nd) return JS_UNDEF;
                auto toks = split_ws(nd->attr("class"));
                if (idx >= toks.size()) return JS_UNDEF;
                JSObject* desc = r->newObject(0, r->objProto);
                r->setObjProp(desc, r->internProp("value"), fromPtr(TAG_STR, r->newString(toks[idx])));
                r->setObjProp(desc, r->internProp("writable"), JS_FALSE);
                r->setObjProp(desc, r->internProp("enumerable"), JS_TRUE);
                r->setObjProp(desc, r->internProp("configurable"), JS_TRUE);
                return fromPtr(TAG_OBJ, desc);
            }
        }
        JSVal na[2] = {a[0], a[1]};
        return natObjectGetOwnPropDesc(r, JS_UNDEF, na, 2);
    }, "getOwnPropertyDescriptor"));
}

JSVal wrap_node_array(DomBridge* b, const std::vector<Node*>& nodes) {
    JSArray* arr = b->rt->newArray(static_cast<u32>(nodes.size()));
    for (size_t i = 0; i < nodes.size(); ++i)
        arr->data[i] = wrap_node(b, nodes[i]);
    return fromPtr(TAG_ARR, arr);
}

JSVal wrap_node_list(DomBridge* b, const std::vector<Node*>& nodes) {
    JSRuntime* rt = b->rt;
    JSArray* arr = rt->newArray(static_cast<u32>(nodes.size()));
    JSVal arr_val = fromPtr(TAG_ARR, arr);
    GcFrame gf{rt->gcTop, &arr_val, 1};
    rt->gcTop = &gf;
    if (b->node_list_proto) {
        arr->flags |= ARR_CUSTOM_PROTO;
        ArraySlabPool::markDirty(arr);
        rt->exoticProtos[arr] = fromPtr(TAG_OBJ, b->node_list_proto);
    }
    for (size_t i = 0; i < nodes.size(); ++i)
        arr->data[i] = wrap_node(b, nodes[i]);
    rt->gcTop = gf.prev;
    return arr_val;
}

JSVal wrap_html_collection(DomBridge* b, const std::vector<Node*>& nodes) {
    JSRuntime* rt = b->rt;
    JSArray* arr = rt->newArray(static_cast<u32>(nodes.size()));
    JSVal arr_val = fromPtr(TAG_ARR, arr);
    GcFrame gf{rt->gcTop, &arr_val, 1};
    rt->gcTop = &gf;
    if (b->html_collection_proto) {
        arr->flags |= ARR_CUSTOM_PROTO;
        ArraySlabPool::markDirty(arr);
        rt->exoticProtos[arr] = fromPtr(TAG_OBJ, b->html_collection_proto);
    }
    for (size_t i = 0; i < nodes.size(); ++i)
        arr->data[i] = wrap_node(b, nodes[i]);
    auto define_named = [&](const std::string& key, JSVal elem_val) {
        if (key.empty()) return;
        bool all_digits = true;
        for (char c : key) { if (c < '0' || c > '9') { all_digits = false; break; } }
        if (all_digits) return;
        u32 pid = rt->internProp(key);
        if (pid == rt->propLength) return;
        for (JSObject* p = b->html_collection_proto; p; p = p->proto) {
            if (rt->objHasOwn(p, pid)) return;
        }
        if ((arr->flags & ARR_HAS_PROPS) && arr->propsObj && rt->objHasOwn(arr->propsObj, pid)) return;
        rt->setProp(arr_val, pid, elem_val);
    };
    for (size_t i = 0; i < nodes.size(); ++i) {
        Node* n = nodes[i];
        if (!n || !is_real_element(n)) continue;
        std::string_view id_v = n->attr("id");
        if (!id_v.empty()) define_named(std::string(id_v), arr->data[i]);
        std::string_view nm_v = n->attr("name");
        if (!nm_v.empty() && nm_v != id_v) define_named(std::string(nm_v), arr->data[i]);
    }
    rt->gcTop = gf.prev;
    return arr_val;
}

JSVal wrap_node(DomBridge* b, Node* n) {
    if (!b || !n) return JS_NULL;
    if (b->doc && n == b->doc->root.get() && b->doc_obj)
        return fromPtr(TAG_OBJ, b->doc_obj);
    if (n->id == 0 && b->doc) n->id = b->doc->next_id++;
    if (n->id != 0 && b->doc && !n->owner_doc) b->doc->register_node(n);
    b->node_ptrs[n->id] = n;
    if (n->type == NodeType::Document) {
        auto dit = b->iframe_doc_wrappers.find(n->id);
        if (dit != b->iframe_doc_wrappers.end() && dit->second)
            return fromPtr(TAG_OBJ, dit->second);
    }

    auto it = b->node_wrappers.find(n->id);
    if (it != b->node_wrappers.end()) return fromPtr(TAG_OBJ, it->second);

    JSRuntime* rt = b->rt;
    JSObject* proto = b->elem_proto;
    if (n->type == NodeType::Text && b->text_proto) {
        proto = b->text_proto;
    } else if (n->type == NodeType::Comment && b->comment_proto) {
        proto = b->comment_proto;
    } else if (is_fragment(n)) {
        bool is_shadow = (n->shadow_host != nullptr) || (n->parent && n->parent->shadow_root.get() == n);
        if (is_shadow && b->shadow_root_proto) proto = b->shadow_root_proto;
        else if (b->fragment_proto) proto = b->fragment_proto;
    } else if (n->type == NodeType::Element) {
        auto pit = b->tag_protos.find(n->tag);
        if (pit != b->tag_protos.end() && pit->second) {
            proto = pit->second;
        } else if (b->svg_elem_proto) {
            for (const Node* p = n->parent; p; p = p->parent) {
                if (p->is_element() && p->tag == "svg") { proto = b->svg_elem_proto; break; }
            }
        }
    }
    uint32_t prev_wrapping = b->wrapping_node_id;
    b->wrapping_node_id = n->id;
    JSObject* o = rt->newObject(0, proto);
    u32 pid_nid = (b->pid_nid != UINT32_MAX) ? b->pid_nid : rt->internProp("__brwsr_nid");
    rt->setObjProp(o, pid_nid, fromNum(static_cast<double>(n->id)));
    b->node_wrappers[n->id] = o;
    b->wrapping_node_id = prev_wrapping;
    return fromPtr(TAG_OBJ, o);
}

void add_listener(DomBridge* br, JSRuntime* r, uint32_t nid, const JSVal* a, u32 argc) {
    if (!br || argc < 2) return;
    if (!isTag(a[1], TAG_FUNC) && !isTag(a[1], TAG_OBJ)) return;
    std::string type = r->toString(a[0]);
    bool once = false;
    bool capture = false;
    if (argc >= 3) {
        if (isTag(a[2], TAG_OBJ) || isTag(a[2], TAG_FUNC)) {
            once = isTruthy(r->getProp(a[2], r->internProp("once")));
            capture = isTruthy(r->getProp(a[2], r->internProp("capture")));
        } else {
            capture = isTruthy(a[2]);
        }
    }
    auto& vec = br->listeners_by_node[nid];
    for (const auto& l : vec) {
        if (l.type == type && l.fn == a[1] && l.capture == capture) return;
    }
    br->listener_type_counts[type] += 1;
    vec.push_back({nid, std::move(type), a[1], once, capture});
}

void remove_listener(DomBridge* br, JSRuntime* r, uint32_t nid, const JSVal* a, u32 argc) {
    if (!br || argc < 2) return;
    std::string type = r->toString(a[0]);
    bool capture = false;
    if (argc >= 3) {
        if (isTag(a[2], TAG_OBJ) || isTag(a[2], TAG_FUNC)) capture = isTruthy(r->getProp(a[2], r->internProp("capture")));
        else capture = isTruthy(a[2]);
    }
    auto mit = br->listeners_by_node.find(nid);
    if (mit == br->listeners_by_node.end()) return;
    auto& vec = mit->second;
    for (auto it = vec.begin(); it != vec.end(); ++it) {
        if (it->type == type && it->fn == a[1] && it->capture == capture) {
            auto cit = br->listener_type_counts.find(it->type);
            if (cit != br->listener_type_counts.end() && cit->second > 0) --cit->second;
            vec.erase(it);
            if (vec.empty()) br->listeners_by_node.erase(mit);
            return;
        }
    }
}

bool dispatch_event_internal(DomBridge* b, uint32_t start_nid, JSVal ev_val, bool bubbles);

struct BoolFlagGuard {
    bool& flag;
    explicit BoolFlagGuard(bool& f) : flag(f) { flag = true; }
    ~BoolFlagGuard() { flag = false; }
};

void report_uncaught_error(JSRuntime& rt, JSVal err_val) {
    DomBridge* br = get_bridge(&rt);
    if (!br || br->detached || br->reporting_error) return;
    BoolFlagGuard guard(br->reporting_error);

    JSVal roots[3] = { err_val, JS_UNDEF, JS_UNDEF }; // err, msg, ev
    GcFrame gf{rt.gcTop, roots, 3};
    rt.gcTop = &gf;

    std::string msg_str = "Uncaught error";
    {
        ErrFrame ef;
        rt.pushErrFrame(ef);
        if (setjmp(ef.env) == 0) {
            if (isTag(roots[0], TAG_OBJ)) {
                JSVal mv = rt.getObjProp(asPtr<JSObject>(roots[0]), rt.internProp("message"));
                if (mv != JS_UNDEF && mv != JS_NULL) msg_str = rt.toString(mv);
                else msg_str = rt.toString(roots[0]);
            } else {
                msg_str = rt.toString(roots[0]);
            }
            rt.errTop = ef.prev;
        } else {
            rt.errTop = ef.prev;
        }
    }
    roots[1] = fromPtr(TAG_STR, rt.newString(msg_str));

    JSObject* err_proto = rt.eventProto ? rt.eventProto : rt.objProto;
    JSVal ee_ctor = rt.globals[rt.internGlobal("ErrorEvent")];
    if (isTag(ee_ctor, TAG_FUNC)) {
        JSVal ep = rt.getProp(ee_ctor, rt.internProp("prototype"));
        if (isTag(ep, TAG_OBJ)) err_proto = asPtr<JSObject>(ep);
    }
    JSObject* ev = rt.newObject(0, err_proto);
    roots[2] = fromPtr(TAG_OBJ, ev);
    rt.setObjProp(ev, rt.internProp("type"), fromPtr(TAG_STR, rt.newString("error")));
    rt.setObjProp(ev, rt.internProp("bubbles"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("cancelable"), JS_TRUE);
    rt.setObjProp(ev, rt.internProp("composed"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("defaultPrevented"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("target"), rt.globalThisVal);
    rt.setObjProp(ev, rt.internProp("currentTarget"), JS_NULL);
    rt.setObjProp(ev, rt.internProp("message"), roots[1]);
    rt.setObjProp(ev, rt.internProp("filename"), fromPtr(TAG_STR, rt.newString(br->url)));
    rt.setObjProp(ev, rt.internProp("lineno"), fromNum(0.0));
    rt.setObjProp(ev, rt.internProp("colno"), fromNum(0.0));
    rt.setObjProp(ev, rt.internProp("error"), roots[0]);
    rt.setObjProp(ev, rt.internProp("timeStamp"), fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, rt.internProp("__stopProp"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("__stopImm"), JS_FALSE);

    // Invoke window.onerror(message, source, lineno, colno, error) if set
    JSVal onerr = isTag(rt.globalThisVal, TAG_OBJ)
        ? rt.getObjProp(asPtr<JSObject>(rt.globalThisVal), rt.internProp("onerror"))
        : JS_UNDEF;
    if (isTag(onerr, TAG_FUNC)) {
        ErrFrame ef;
        rt.pushErrFrame(ef);
        if (setjmp(ef.env) == 0) {
            JSVal args[5] = { roots[1], fromPtr(TAG_STR, rt.newString(br->url)), fromNum(0.0), fromNum(0.0), roots[0] };
            GcFrame gf2{rt.gcTop, args, 5};
            rt.gcTop = &gf2;
            rt.call(onerr, rt.globalThisVal, args, 5);
            rt.gcTop = gf2.prev;
            rt.errTop = ef.prev;
        } else {
            rt.errTop = ef.prev;
        }
    }

    // Dispatch 'error' event to window addEventListener('error', ...) listeners
    if (!br->detached) {
        std::vector<JSVal> fns;
        if (auto mit = br->listeners_by_node.find(kWinNodeId); mit != br->listeners_by_node.end()) {
            for (const auto& l : mit->second) {
                if (l.type == "error") fns.push_back(l.fn);
            }
        }
        if (!fns.empty()) {
            GcFrame gf_fns{rt.gcTop, fns.data(), fns.size()};
            rt.gcTop = &gf_fns;
            for (JSVal fn : fns) {
                if (br->detached || isTruthy(rt.getObjProp(ev, rt.internProp("__stopImm")))) break;
                ErrFrame ef;
                rt.pushErrFrame(ef);
                if (setjmp(ef.env) == 0) {
                    if (isTag(fn, TAG_FUNC)) rt.call(fn, rt.globalThisVal, &roots[2], 1);
                    rt.errTop = ef.prev;
                } else {
                    rt.errTop = ef.prev;
                }
            }
            rt.gcTop = gf_fns.prev;
        }
    }

    // Record uncaught async/timer errors and report to stderr if not canceled by error listeners
    if (!br->detached && !isTruthy(rt.getObjProp(ev, rt.internProp("defaultPrevented")))) {
        std::string stack_str;
        if (isTag(roots[0], TAG_OBJ)) {
            ErrFrame ef;
            rt.pushErrFrame(ef);
            if (setjmp(ef.env) == 0) {
                JSVal sv = rt.getObjProp(asPtr<JSObject>(roots[0]), rt.internProp("stack"));
                if (sv != JS_UNDEF && sv != JS_NULL) stack_str = rt.toString(sv);
                rt.errTop = ef.prev;
            } else {
                rt.errTop = ef.prev;
            }
        }
        if (!stack_str.empty())
            std::fprintf(stderr, "[js-uncaught] %s | %s\n", msg_str.c_str(), stack_str.c_str());
        else
            std::fprintf(stderr, "[js-uncaught] %s\n", msg_str.c_str());
    }

    rt.gcTop = gf.prev;
}

void report_unhandled_rejection(JSRuntime* rt, JSObject* pObj, JSVal reason, void* userdata) {
    auto* br = static_cast<DomBridge*>(userdata);
    if (!rt || !br || br->detached || br->reporting_error) return;
    BoolFlagGuard guard(br->reporting_error);

    JSVal roots[3] = { pObj ? fromPtr(TAG_OBJ, pObj) : JS_NULL, reason, JS_UNDEF };
    GcFrame gf{rt->gcTop, roots, 3};
    rt->gcTop = &gf;

    JSObject* pre_proto = rt->eventProto ? rt->eventProto : rt->objProto;
    JSVal pre_ctor = rt->globals[rt->internGlobal("PromiseRejectionEvent")];
    if (isTag(pre_ctor, TAG_FUNC)) {
        JSVal pp = rt->getProp(pre_ctor, rt->internProp("prototype"));
        if (isTag(pp, TAG_OBJ)) pre_proto = asPtr<JSObject>(pp);
    }
    JSObject* ev = rt->newObject(0, pre_proto);
    roots[2] = fromPtr(TAG_OBJ, ev);
    rt->setObjProp(ev, rt->internProp("type"), fromPtr(TAG_STR, rt->newString("unhandledrejection")));
    rt->setObjProp(ev, rt->internProp("bubbles"), JS_FALSE);
    rt->setObjProp(ev, rt->internProp("cancelable"), JS_TRUE);
    rt->setObjProp(ev, rt->internProp("composed"), JS_FALSE);
    rt->setObjProp(ev, rt->internProp("defaultPrevented"), JS_FALSE);
    rt->setObjProp(ev, rt->internProp("target"), rt->globalThisVal);
    rt->setObjProp(ev, rt->internProp("currentTarget"), JS_NULL);
    rt->setObjProp(ev, rt->internProp("promise"), roots[0]);
    rt->setObjProp(ev, rt->internProp("reason"), roots[1]);
    rt->setObjProp(ev, rt->internProp("timeStamp"), fromNum(vmNowMs() - rt->startTimeMs));
    rt->setObjProp(ev, rt->internProp("__stopProp"), JS_FALSE);
    rt->setObjProp(ev, rt->internProp("__stopImm"), JS_FALSE);

    dispatch_event_internal(br, kWinNodeId, roots[2], false);
    rt->gcTop = gf.prev;
}

void invoke_listener_safe(JSRuntime* rt, JSVal listener, JSVal this_val, JSVal ev_arg, bool& handled) {
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        if (isTag(listener, TAG_FUNC)) {
            rt->call(listener, this_val, &ev_arg, 1);
            handled = true;
        } else if (isTag(listener, TAG_OBJ)) {
            JSVal he = rt->getProp(listener, rt->internProp("handleEvent"));
            if (isTag(he, TAG_FUNC)) {
                rt->call(he, listener, &ev_arg, 1);
                handled = true;
            }
        }
        DomBridge* br = get_bridge(rt);
        // HTML Standard §8.1.4.2: perform a microtask checkpoint only when the JS execution
        // context stack is empty (never re-entrantly during synchronous el.dispatchEvent()).
        if (rt->callDepth == 0 && (!br || !br->detached)) rt->drainMicrotasks();
        rt->errTop = ef.prev;
    } else {
        rt->errTop = ef.prev;
        report_uncaught_error(*rt, rt->thrownVal);
    }
}

bool dispatch_event_internal_impl(DomBridge* b, uint32_t start_nid, JSVal ev_val, bool bubbles);

bool dispatch_event_internal(DomBridge* b, uint32_t start_nid, JSVal ev_val, bool bubbles) {
    if (!b || !b->rt || b->detached || !isTag(ev_val, TAG_OBJ)) return false;
    JSRuntime* rt = b->rt;
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        bool res = dispatch_event_internal_impl(b, start_nid, ev_val, bubbles);
        rt->errTop = ef.prev;
        return res;
    } else {
        rt->errTop = ef.prev;
        return false;
    }
}

bool dispatch_event_internal_impl(DomBridge* b, uint32_t start_nid, JSVal ev_val, bool bubbles) {
    if (!b || !b->rt || b->detached || !isTag(ev_val, TAG_OBJ)) return false;
    if (b->dispatch_depth >= kMaxDispatchDepth) return false;
    DispatchDepthGuard guard(b->dispatch_depth);

    JSRuntime* rt = b->rt;
    const u32 gid_event = rt->internGlobal("event");
    JSVal roots[3] = { ev_val, JS_NULL, rt->globals[gid_event] };
    GcFrame gf_ev{rt->gcTop, roots, 3};
    rt->gcTop = &gf_ev;
    rt->globals[gid_event] = ev_val;
    auto pop_gf = [&]() {
        rt->globals[gid_event] = roots[2];
        rt->gcTop = gf_ev.prev;
    };

    JSObject* ev = asPtr<JSObject>(roots[0]);
    std::string ev_type = rt->toString(rt->getObjProp(ev, b->pid_ev_type));
    if (ev_type.empty()) { pop_gf(); return false; }

    JSVal& target_val = roots[1];
    if (start_nid == kWinNodeId) {
        target_val = rt->globalThisVal;
    } else if (start_nid == kDocNodeId) {
        target_val = fromPtr(TAG_OBJ, b->doc_obj);
    } else {
        Node* n = find_node(b, start_nid);
        target_val = (b->doc && n == b->doc->root.get()) ? fromPtr(TAG_OBJ, b->doc_obj) : wrap_node(b, n);
    }
    JSVal cur_target = rt->getObjProp(ev, b->pid_ev_target);
    if (cur_target == JS_NULL || cur_target == JS_UNDEF) {
        rt->setObjProp(ev, b->pid_ev_target, target_val);
    }

    // Build full ancestor propagation path: [target, parent, ..., document, window]
    // WHATWG DOM Standard §4.5: Document's "get the parent" algorithm returns null when
    // event.type is "load", so subresource/document "load" events must NOT propagate to Window.
    // Shadow trees: composed events cross shadow_host into light DOM; non-composed events
    // (such as slotchange) stop at the enclosing ShadowRoot.
    const bool include_win = (ev_type != "load");
    const bool composed = isTruthy(rt->getObjProp(ev, b->pid_ev_composed));
    std::vector<uint32_t> path;
    if (start_nid == kWinNodeId) {
        path.push_back(kWinNodeId);
    } else if (start_nid == kDocNodeId) {
        path.push_back(kDocNodeId);
        if (include_win) path.push_back(kWinNodeId);
    } else {
        Node* start_node = find_node(b, start_nid);
        if (b->doc && start_node == b->doc->root.get()) {
            path.push_back(kDocNodeId);
            if (include_win) path.push_back(kWinNodeId);
        } else {
            bool stopped_at_shadow = false;
            for (Node* cur = start_node; cur; ) {
                if (b->doc && cur == b->doc->root.get()) break;
                path.push_back(cur->id);
                if (cur->parent) {
                    cur = cur->parent;
                } else if (cur->shadow_host) {
                    if (composed) {
                        cur = cur->shadow_host;
                    } else {
                        stopped_at_shadow = true;
                        break;
                    }
                } else {
                    break;
                }
            }
            if (!stopped_at_shadow) {
                path.push_back(kDocNodeId);
                if (include_win) path.push_back(kWinNodeId);
            }
        }
    }

    bool handled = false;
    u32 pid_curr = b->pid_ev_currentTarget;
    u32 pid_phase = b->pid_ev_eventPhase;
    u32 pid_stop_prop = b->pid_ev_stopProp;
    u32 pid_stop_imm = b->pid_ev_stopImm;
    u32 pid_cpath = b->pid_ev_composedPath;
    std::string on_attr_name = "on" + ev_type;
    u32 pid_idl = rt->internProp(on_attr_name);

    // Fast path: if zero addEventListener handlers exist for ev_type AND no node on the
    // path has an inline on<type> attribute or IDL handler, skip composedPath & traversal.
    bool has_any_listener = false;
    if (auto cit = b->listener_type_counts.find(ev_type); cit != b->listener_type_counts.end() && cit->second > 0) {
        has_any_listener = true;
    } else {
        for (uint32_t pnid : path) {
            if (pnid == kWinNodeId) {
                if (isTag(rt->getProp(rt->globalThisVal, pid_idl), TAG_FUNC)) {
                    has_any_listener = true; break;
                }
                if (b->doc) {
                    if (Node* bd = b->doc->body(); bd && bd->is_element() && bd->has_attr(on_attr_name)) {
                        has_any_listener = true; break;
                    }
                }
            } else if (pnid == kDocNodeId) {
                if (b->doc_obj && isTag(rt->getProp(fromPtr(TAG_OBJ, b->doc_obj), pid_idl), TAG_FUNC)) {
                    has_any_listener = true; break;
                }
            } else {
                if (auto wit = b->node_wrappers.find(pnid); wit != b->node_wrappers.end() && wit->second &&
                    isTag(rt->getProp(fromPtr(TAG_OBJ, wit->second), pid_idl), TAG_FUNC)) {
                    has_any_listener = true; break;
                }
                if (Node* nd = find_node(b, pnid); nd && nd->is_element() && nd->has_attr(on_attr_name)) {
                    has_any_listener = true; break;
                }
            }
        }
    }
    auto run_default_actions = [&]() {
        if (b->detached || isTruthy(rt->getObjProp(ev, rt->internProp("defaultPrevented")))) return;
        if (ev_type == "click") {
            bool need = b->has_top_layer_open;
            if (!need && start_nid != kWinNodeId && start_nid != kDocNodeId) {
                for (Node* cur = find_node(b, start_nid); cur; cur = cur->parent) {
                    if (cur->is_element() && (cur->has_attr("popovertarget") || cur->tag == "button" || cur->tag == "input")) {
                        if (cur->has_attr("popovertarget")) { need = true; break; }
                    }
                }
            }
            if (need) {
                JSVal fn = rt->globals[rt->internGlobal("__brwsr_on_click_default")];
                if (isTag(fn, TAG_FUNC)) {
                    JSVal arg = target_val;
                    call_ce_hook_safe(*rt, fn, &arg, 1);
                }
            }
        } else if (ev_type == "keydown" && b->has_top_layer_open) {
            JSVal kv = rt->getObjProp(ev, rt->internProp("key"));
            if (isTag(kv, TAG_STR) && rt->toString(kv) == "Escape") {
                JSVal fn = rt->globals[rt->internGlobal("__brwsr_on_escape_default")];
                if (isTag(fn, TAG_FUNC)) {
                    call_ce_hook_safe(*rt, fn, nullptr, 0);
                }
            }
        }
    };

    if (!has_any_listener) {
        run_default_actions();
        pop_gf();
        return false;
    }

    // Build Event.prototype.composedPath() snapshot for the duration of dispatch (DOM §2.2)
    JSArray* cpath_arr = rt->newArray(static_cast<u32>(path.size()));
    JSVal cpath_val = fromPtr(TAG_ARR, cpath_arr);
    GcFrame gf_cpath{rt->gcTop, &cpath_val, 1};
    rt->gcTop = &gf_cpath;
    for (size_t i = 0; i < path.size(); ++i) {
        uint32_t pnid = path[i];
        JSVal pv = JS_NULL;
        if (pnid == kWinNodeId) pv = rt->globalThisVal;
        else if (pnid == kDocNodeId) pv = fromPtr(TAG_OBJ, b->doc_obj);
        else pv = wrap_node(b, find_node(b, pnid));
        cpath_arr->data[i] = pv;
        cpath_arr->flags |= ARR_HAS_HEAP;
    }
    cpath_arr->len = static_cast<u32>(path.size());
    rt->setObjProp(ev, pid_cpath, cpath_val);
    rt->gcTop = gf_cpath.prev;

    auto invoke_at = [&](uint32_t nid, int phase) -> bool {
        // phase: 1=capture, 2=target, 3=bubble
        std::vector<JSVal> fns;
        if (auto mit = b->listeners_by_node.find(nid); mit != b->listeners_by_node.end()) {
            auto& vec = mit->second;
            for (size_t i = 0; i < vec.size();) {
                const auto& l = vec[i];
                bool match_phase = (phase == 2) || (phase == 1 && l.capture) || (phase == 3 && !l.capture);
                if (l.type == ev_type && match_phase) {
                    fns.push_back(l.fn);
                    if (l.once) {
                        auto cit = b->listener_type_counts.find(l.type);
                        if (cit != b->listener_type_counts.end() && cit->second > 0) --cit->second;
                        vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                        continue;
                    }
                }
                ++i;
            }
            if (vec.empty()) b->listeners_by_node.erase(mit);
        }

        JSVal local_roots[3] = { JS_NULL, JS_UNDEF, JS_UNDEF }; // this_val, idl_fn, attr_hfn
        GcFrame gf_loc{rt->gcTop, local_roots, 3};
        rt->gcTop = &gf_loc;
        GcFrame gf_fns{rt->gcTop, fns.data(), static_cast<u32>(fns.size())};
        if (!fns.empty()) rt->gcTop = &gf_fns;
        auto pop_local = [&]() { rt->gcTop = gf_loc.prev; };

        JSVal& this_val = local_roots[0];
        if (nid == kWinNodeId) this_val = rt->globalThisVal;
        else if (nid == kDocNodeId) this_val = fromPtr(TAG_OBJ, b->doc_obj);
        else this_val = wrap_node(b, find_node(b, nid));

        JSVal& idl_fn = local_roots[1];
        std::string attr_code;
        if (phase != 1) {
            if (isTag(this_val, TAG_OBJ)) {
                JSVal v = rt->getProp(this_val, pid_idl);
                if (isTag(v, TAG_FUNC)) idl_fn = v;
            }
            if (!isTag(idl_fn, TAG_FUNC)) {
                Node* attr_node = nullptr;
                if (nid == kWinNodeId && b->doc) {
                    attr_node = b->doc->body();
                } else if (nid != kDocNodeId) {
                    attr_node = find_node(b, nid);
                }
                if (attr_node && attr_node->is_element()) {
                    std::string aname = "on" + ev_type;
                    if (attr_node->has_attr(aname)) attr_code = std::string(attr_node->attr(aname));
                }
            }
        }

        if (fns.empty() && !isTag(idl_fn, TAG_FUNC) && attr_code.empty()) {
            pop_local();
            return true;
        }

        rt->setObjProp(ev, pid_phase, fromNum(static_cast<double>(phase)));
        rt->setObjProp(ev, pid_curr, this_val);

        if (isTag(idl_fn, TAG_FUNC)) {
            invoke_listener_safe(rt, idl_fn, this_val, roots[0], handled);
        } else if (!attr_code.empty()) {
            ErrFrame ef;
            rt->pushErrFrame(ef);
            if (setjmp(ef.env) == 0) {
                std::string wrapped = "(function(event){\n" + attr_code + "\n})";
                Parser parser(wrapped, rt);
                Ast* prog = parser.parseProgram();
                for (size_t pi = 0, pn = parser.pool.size(); pi < pn; ++pi) {
                    Ast& nd = parser.pool[pi];
                    if (nd.kind == AstKind::DynImport) {
                        Ast* callee = parser.mk(AstKind::Ident);
                        callee->str = "__rv_dyn_import";
                        Ast* spec = nd.a;
                        nd.kind = AstKind::Call;
                        nd.a = callee;
                        nd.b = nullptr;
                        nd.flag = false;
                        nd.flag2 = false;
                        nd.list.clear();
                        if (spec) nd.list.push_back(spec);
                    }
                }
                Compiler comp(*rt);
                JSProto* p = comp.compileProgram(prog, true);
                JSClosure* cl = rt->newClosure(p);
                local_roots[2] = rt->runFunc(cl, rt->globalThisVal, nullptr, 0);
                if (isTag(local_roots[2], TAG_FUNC)) {
                    JSVal ret = rt->call(local_roots[2], this_val, &roots[0], 1);
                    if (ret == JS_FALSE) {
                        if (isTruthy(rt->getObjProp(ev, rt->internProp("cancelable"))))
                            rt->setObjProp(ev, rt->internProp("defaultPrevented"), JS_TRUE);
                    }
                    handled = true;
                }
                if (rt->callDepth == 0 && !b->detached) rt->drainMicrotasks();
                rt->errTop = ef.prev;
            } else {
                rt->errTop = ef.prev;
            }
        }

        for (JSVal fn : fns) {
            if (b->detached || isTruthy(rt->getObjProp(ev, pid_stop_imm))) break;
            invoke_listener_safe(rt, fn, this_val, roots[0], handled);
        }

        bool cont_prop = !b->detached && !(isTruthy(rt->getObjProp(ev, pid_stop_prop)) || isTruthy(rt->getObjProp(ev, pid_stop_imm)));
        pop_local();
        return cont_prop;
    };

    // Phase 1: Capture (window -> document -> ancestors down to target's parent)
    bool cont = true;
    for (size_t i = path.size(); i-- > 1;) {
        if (b->detached) break;
        cont = invoke_at(path[i], 1);
        if (!cont) break;
    }
    // Phase 2: Target
    if (cont && !b->detached && !path.empty()) {
        cont = invoke_at(path[0], 2);
    }
    // Phase 3: Bubble (parent -> ... -> document -> window)
    if (cont && !b->detached && bubbles) {
        for (size_t i = 1; i < path.size(); ++i) {
            if (b->detached || !invoke_at(path[i], 3)) break;
        }
    }

    rt->setObjProp(ev, pid_phase, fromNum(0.0));
    rt->setObjProp(ev, pid_curr, JS_NULL);
    rt->setObjProp(ev, pid_cpath, JS_NULL);
    run_default_actions();
    pop_gf();
    if (b->dispatch_depth == 1) sync_dirty_webgl(b);
    return handled;
}

JSVal dispatch_js_event(JSRuntime* r, uint32_t nid, const JSVal* a, u32 argc) {
    auto* br = get_bridge(r);
    if (!br || argc == 0 || !isTag(a[0], TAG_OBJ)) return JS_FALSE;
    JSObject* ev = asPtr<JSObject>(a[0]);
    bool bubbles = isTruthy(r->getObjProp(ev, r->internProp("bubbles")));
    dispatch_event_internal(br, nid, a[0], bubbles);
    return isTruthy(r->getObjProp(ev, r->internProp("defaultPrevented"))) ? JS_FALSE : JS_TRUE;
}

// Compact Web Platform API prelude executed in attach() on top of the native DOM bridge
constexpr const char* kWebApiPrelude = R"JS(
(function(G) {
  'use strict';

  const _urlStr = typeof G.__brwsr_url === 'string' ? G.__brwsr_url : 'about:blank';
  const _vw = typeof G.__brwsr_vw === 'number' ? G.__brwsr_vw : 1280;
  const _vh = typeof G.__brwsr_vh === 'number' ? G.__brwsr_vh : 800;
  const _matchMediaNative = G.__brwsr_match_media;
  const _markDefinedNative = G.__brwsr_mark_defined;
  const _markNodeDefinedNative = G.__brwsr_mark_node_defined;
  const _registerCeHooksNative = G.__brwsr_register_ce_hooks;
  const _collectCeNodesNative = G.__brwsr_collect_ce_nodes;
  const _registerSlotHookNative = G.__brwsr_register_slot_hook;
  const _rawCreateElement = (G.document && typeof G.document.createElement === 'function') ? G.document.createElement : null;
  const _rawCreateElementNS = (G.document && typeof G.document.createElementNS === 'function') ? G.document.createElementNS : null;
  delete G.__brwsr_url;
  delete G.__brwsr_vw;
  delete G.__brwsr_vh;
  delete G.__brwsr_match_media;
  delete G.__brwsr_mark_defined;
  delete G.__brwsr_mark_node_defined;
  delete G.__brwsr_register_ce_hooks;
  delete G.__brwsr_register_slot_hook;
  // Remove Node-only setImmediate/clearImmediate from browser Window so React 18+
  // Scheduler uses standard MessageChannel (browsers do not define setImmediate).
  try { delete G.setImmediate; delete G.clearImmediate; } catch (_) {}
  Object.defineProperty(G, 'closed', {
    get() { return false; },
    enumerable: true,
    configurable: true
  });

  // --- Event enhancements & subclasses ---
  if (G.Event && G.Event.prototype) {
    const ep = G.Event.prototype;
    G.Event.NONE = ep.NONE = 0;
    G.Event.CAPTURING_PHASE = ep.CAPTURING_PHASE = 1;
    G.Event.AT_TARGET = ep.AT_TARGET = 2;
    G.Event.BUBBLING_PHASE = ep.BUBBLING_PHASE = 3;
    ep.preventDefault = function() { if (this.cancelable !== false) this.defaultPrevented = true; };
    ep.stopPropagation = function() { this.__stopProp = true; };
    ep.stopImmediatePropagation = function() { this.__stopProp = true; this.__stopImm = true; };
    ep.composedPath = function() {
      return Array.isArray(this.__composedPath) ? this.__composedPath.slice() : [];
    };
    if (!ep.initEvent) {
      ep.initEvent = function(type, bubbles, cancelable) {
        this.type = String(type || '');
        this.bubbles = !!bubbles;
        this.cancelable = !!cancelable;
      };
    }
  }
  class UIEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      this.view = (init && init.view) || G;
      this.detail = (init && init.detail) || 0;
    }
  }
  class MouseEvent extends UIEvent {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.clientX = o.clientX || 0; this.clientY = o.clientY || 0;
      this.pageX = o.pageX || 0; this.pageY = o.pageY || 0;
      this.screenX = o.screenX || 0; this.screenY = o.screenY || 0;
      this.button = o.button || 0; this.buttons = o.buttons || 0;
      this.ctrlKey = !!o.ctrlKey; this.shiftKey = !!o.shiftKey;
      this.altKey = !!o.altKey; this.metaKey = !!o.metaKey;
      this.relatedTarget = o.relatedTarget || null;
    }
  }
  class PointerEvent extends MouseEvent {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.pointerId = o.pointerId || 0;
      this.pointerType = o.pointerType || 'mouse';
      this.isPrimary = o.isPrimary !== undefined ? !!o.isPrimary : true;
    }
  }
  class KeyboardEvent extends UIEvent {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.key = o.key || ''; this.code = o.code || '';
      this.keyCode = o.keyCode || 0; this.which = o.which || 0;
      this.ctrlKey = !!o.ctrlKey; this.shiftKey = !!o.shiftKey;
      this.altKey = !!o.altKey; this.metaKey = !!o.metaKey;
      this.repeat = !!o.repeat;
    }
  }
  class FocusEvent extends UIEvent {
    constructor(type, init) { super(type, init); this.relatedTarget = (init && init.relatedTarget) || null; }
  }
  class InputEvent extends UIEvent {
    constructor(type, init) {
      super(type, init);
      this.data = (init && init.data !== undefined) ? init.data : null;
      this.inputType = (init && init.inputType) || '';
    }
  }
  class HashChangeEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      this.oldURL = (init && init.oldURL) || '';
      this.newURL = (init && init.newURL) || '';
    }
  }
  class PopStateEvent extends G.Event {
    constructor(type, init) { super(type, init); this.state = (init && init.state) || null; }
  }
  class PageTransitionEvent extends G.Event {
    constructor(type, init) { super(type, init); this.persisted = !!(init && init.persisted); }
  }
  class ErrorEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.message = o.message || ''; this.filename = o.filename || '';
      this.lineno = o.lineno || 0; this.colno = o.colno || 0; this.error = o.error || null;
    }
  }
  class PromiseRejectionEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      this.promise = (init && init.promise) || null;
      this.reason = (init && init.reason);
    }
  }
  class MessageEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.data = o.data !== undefined ? o.data : null;
      this.origin = o.origin || ''; this.source = o.source || null; this.ports = o.ports || [];
    }
  }
  class StorageEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.key = o.key || null; this.oldValue = o.oldValue || null;
      this.newValue = o.newValue || null; this.url = o.url || '';
      this.storageArea = o.storageArea || null;
    }
  }
  class AnimationEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.animationName = o.animationName || ''; this.elapsedTime = +o.elapsedTime || 0; this.pseudoElement = o.pseudoElement || '';
    }
  }
  class TransitionEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.propertyName = o.propertyName || ''; this.elapsedTime = +o.elapsedTime || 0; this.pseudoElement = o.pseudoElement || '';
    }
  }
  class WheelEvent extends MouseEvent {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.deltaX = +o.deltaX || 0; this.deltaY = +o.deltaY || 0; this.deltaZ = +o.deltaZ || 0; this.deltaMode = o.deltaMode | 0;
    }
  }
  class DragEvent extends MouseEvent {
    constructor(type, init) { super(type, init); this.dataTransfer = (init && init.dataTransfer !== undefined) ? init.dataTransfer : null; }
  }
  class ClipboardEvent extends G.Event {
    constructor(type, init) { super(type, init); this.clipboardData = (init && init.clipboardData) || null; }
  }
  class ToggleEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.oldState = o.oldState !== undefined ? String(o.oldState) : '';
      this.newState = o.newState !== undefined ? String(o.newState) : '';
    }
  }
  class PictureInPictureWindow extends G.EventTarget {
    constructor(w, h) {
      super();
      this.width = (w | 0) > 0 ? (w | 0) : 320;
      this.height = (h | 0) > 0 ? (h | 0) : 180;
      this.onresize = null;
    }
  }
  class PictureInPictureEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      this.pictureInPictureWindow = (init && init.pictureInPictureWindow) || null;
    }
  }
  class DataTransferItem {
    constructor(kind, type, value) {
      this.kind = kind;
      this.type = String(type || '').toLowerCase();
      this._value = value;
    }
    getAsString(cb) {
      if (this.kind === 'string' && typeof cb === 'function') cb(String(this._value || ''));
    }
    getAsFile() {
      return this.kind === 'file' ? this._value : null;
    }
  }
  class DataTransferItemList {
    constructor(owner) {
      this._owner = owner;
      this._items = [];
    }
    get length() { return this._items.length; }
    _reindex() {
      for (let i = 0; i < this._items.length; i++) this[i] = this._items[i];
      for (let i = this._items.length; i in this; i++) delete this[i];
    }
    add(data, type) {
      if (typeof G.File === 'function' && data instanceof G.File) {
        const item = new DataTransferItem('file', data.type || '', data);
        this._items.push(item);
        this._reindex();
        if (this._owner) this._owner._syncFromItems();
        return item;
      }
      const normType = String(type || '').toLowerCase();
      if (!normType) return null;
      for (let i = 0; i < this._items.length; i++) {
        if (this._items[i].kind === 'string' && this._items[i].type === normType) {
          throw new G.DOMException('An item of type "' + normType + '" already exists.', 'NotSupportedError');
        }
      }
      const item = new DataTransferItem('string', normType, String(data));
      this._items.push(item);
      this._reindex();
      if (this._owner) this._owner._syncFromItems();
      return item;
    }
    remove(index) {
      const idx = index | 0;
      if (idx < 0 || idx >= this._items.length) return;
      this._items.splice(idx, 1);
      this._reindex();
      if (this._owner) this._owner._syncFromItems();
    }
    clear() {
      this._items.length = 0;
      this._reindex();
      if (this._owner) this._owner._syncFromItems();
    }
    [Symbol.iterator]() { return this._items[Symbol.iterator](); }
  }
  class DataTransfer {
    constructor() {
      this._dropEffect = 'none';
      this._effectAllowed = 'uninitialized';
      this._dataMap = new Map();
      this._files = [];
      this._items = new DataTransferItemList(this);
      this._dragImage = null;
    }
    static _normFormat(fmt) {
      const f = String(fmt || '').toLowerCase();
      if (f === 'text') return 'text/plain';
      if (f === 'url') return 'text/uri-list';
      return f;
    }
    _syncFromItems() {
      this._dataMap.clear();
      this._files = [];
      for (const it of this._items._items) {
        if (it.kind === 'string') this._dataMap.set(it.type, String(it._value || ''));
        else if (it.kind === 'file' && it._value) this._files.push(it._value);
      }
    }
    get dropEffect() { return this._dropEffect; }
    set dropEffect(v) {
      const s = String(v);
      if (s === 'none' || s === 'copy' || s === 'link' || s === 'move') this._dropEffect = s;
    }
    get effectAllowed() { return this._effectAllowed; }
    set effectAllowed(v) {
      const s = String(v);
      if (s === 'none' || s === 'copy' || s === 'copyLink' || s === 'copyMove' ||
          s === 'link' || s === 'linkMove' || s === 'move' || s === 'all' || s === 'uninitialized') {
        this._effectAllowed = s;
      }
    }
    get items() { return this._items; }
    get files() { return typeof G.FileList === 'function' ? new G.FileList(this._files) : this._files.slice(); }
    get types() {
      const t = Array.from(this._dataMap.keys());
      if (this._files.length > 0 && t.indexOf('Files') < 0) t.push('Files');
      return t;
    }
    setData(format, data) {
      const k = DataTransfer._normFormat(format);
      const val = String(data);
      this._dataMap.set(k, val);
      const idx = this._items._items.findIndex(it => it.kind === 'string' && it.type === k);
      if (idx >= 0) this._items._items[idx]._value = val;
      else {
        this._items._items.push(new DataTransferItem('string', k, val));
        this._items._reindex();
      }
    }
    getData(format) {
      const raw = String(format || '').toLowerCase();
      const k = DataTransfer._normFormat(raw);
      if (!this._dataMap.has(k)) return '';
      const v = this._dataMap.get(k);
      if (raw === 'url') {
        const lines = v.split(/\r?\n/);
        for (const line of lines) {
          const t = line.trim();
          if (t && !t.startsWith('#')) return t;
        }
        return '';
      }
      return v;
    }
    clearData(format) {
      if (format === undefined) {
        this._dataMap.clear();
        this._items._items = this._items._items.filter(it => it.kind !== 'string');
        this._items._reindex();
        return;
      }
      const k = DataTransfer._normFormat(format);
      this._dataMap.delete(k);
      this._items._items = this._items._items.filter(it => !(it.kind === 'string' && it.type === k));
      this._items._reindex();
    }
    setDragImage(image, x, y) { this._dragImage = { image, x: x | 0, y: y | 0 }; }
  }
  class CompositionEvent extends UIEvent {
    constructor(type, init) { super(type, init); this.data = (init && init.data) || ''; }
  }
  class ProgressEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.lengthComputable = !!o.lengthComputable; this.loaded = +o.loaded || 0; this.total = +o.total || 0;
    }
  }
  class CloseEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.code = o.code | 0; this.reason = o.reason || ''; this.wasClean = !!o.wasClean;
    }
  }
  class BeforeUnloadEvent extends G.Event {
    constructor(type, init) { super(type || 'beforeunload', init); this.returnValue = ''; }
  }
  class SubmitEvent extends G.Event {
    constructor(type, init) { super(type, init); this.submitter = (init && init.submitter) || null; }
  }
  class MediaQueryListEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.media = o.media || ''; this.matches = !!o.matches;
    }
  }
  class SecurityPolicyViolationEvent extends G.Event {}
  class TrackEvent extends G.Event {
    constructor(type, init) { super(type, init); this.track = (init && init.track) || null; }
  }
  class BlobEvent extends G.Event {
    constructor(type, init) { super(type, init); this.data = (init && init.data) || null; this.timecode = +(init && init.timecode) || 0; }
  }
  class RTCTrackEvent extends G.Event {}
  class RTCPeerConnectionIceEvent extends G.Event {}
  class RTCDataChannelEvent extends G.Event {}
  G.UIEvent = UIEvent; G.MouseEvent = MouseEvent; G.PointerEvent = PointerEvent;
  G.KeyboardEvent = KeyboardEvent; G.FocusEvent = FocusEvent; G.InputEvent = InputEvent;
  G.HashChangeEvent = HashChangeEvent; G.PopStateEvent = PopStateEvent;
  G.PageTransitionEvent = PageTransitionEvent; G.ErrorEvent = ErrorEvent;
  G.PromiseRejectionEvent = PromiseRejectionEvent; G.MessageEvent = MessageEvent;
  G.StorageEvent = StorageEvent;
  G.AnimationEvent = AnimationEvent; G.TransitionEvent = TransitionEvent;
  G.WheelEvent = WheelEvent; G.DragEvent = DragEvent; G.ClipboardEvent = ClipboardEvent;
  G.CompositionEvent = CompositionEvent; G.ProgressEvent = ProgressEvent;
  G.CloseEvent = CloseEvent; G.BeforeUnloadEvent = BeforeUnloadEvent;
  G.SubmitEvent = SubmitEvent; G.MediaQueryListEvent = MediaQueryListEvent;
  G.SecurityPolicyViolationEvent = SecurityPolicyViolationEvent;
  G.TrackEvent = TrackEvent; G.BlobEvent = BlobEvent;
  G.ToggleEvent = ToggleEvent; G.PictureInPictureWindow = PictureInPictureWindow;
  G.PictureInPictureEvent = PictureInPictureEvent;
  G.DataTransfer = DataTransfer; G.DataTransferItem = DataTransferItem; G.DataTransferItemList = DataTransferItemList;
  G.RTCTrackEvent = RTCTrackEvent; G.RTCPeerConnectionIceEvent = RTCPeerConnectionIceEvent;
  G.RTCDataChannelEvent = RTCDataChannelEvent;

  // --- DOM Class Hierarchy ---
  class Node extends G.EventTarget {}
  const nodeConsts = {
    ELEMENT_NODE: 1, ATTRIBUTE_NODE: 2, TEXT_NODE: 3, CDATA_SECTION_NODE: 4,
    PROCESSING_INSTRUCTION_NODE: 7, COMMENT_NODE: 8, DOCUMENT_NODE: 9,
    DOCUMENT_TYPE_NODE: 10, DOCUMENT_FRAGMENT_NODE: 11,
    DOCUMENT_POSITION_DISCONNECTED: 1, DOCUMENT_POSITION_PRECEDING: 2,
    DOCUMENT_POSITION_FOLLOWING: 4, DOCUMENT_POSITION_CONTAINS: 8,
    DOCUMENT_POSITION_CONTAINED_BY: 16, DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC: 32
  };
  for (const k of Object.keys(nodeConsts)) {
    Node[k] = nodeConsts[k];
    Node.prototype[k] = nodeConsts[k];
  }
  Node.prototype.compareDocumentPosition = function(other) {
    if (this === other) return 0;
    if (!other || typeof other !== 'object') return 33; // DISCONNECTED | IMPLEMENTATION_SPECIFIC
    const aPath = [];
    for (let n = this; n; n = n.parentNode) aPath.push(n);
    const bPath = [];
    for (let n = other; n; n = n.parentNode) bPath.push(n);
    aPath.reverse();
    bPath.reverse();
    if (aPath[0] !== bPath[0]) {
      return 33 | (((this.__brwsr_nid || 0) < (other.__brwsr_nid || 0)) ? 4 : 2);
    }
    let i = 0;
    const minLen = Math.min(aPath.length, bPath.length);
    while (i < minLen && aPath[i] === bPath[i]) i++;
    if (i === aPath.length) return 20; // CONTAINED_BY | FOLLOWING
    if (i === bPath.length) return 10; // CONTAINS | PRECEDING
    const parent = aPath[i - 1];
    const ch = parent && parent.childNodes;
    if (ch) {
      for (let j = 0; j < ch.length; j++) {
        if (ch[j] === aPath[i]) return 4; // FOLLOWING
        if (ch[j] === bPath[i]) return 2; // PRECEDING
      }
    }
    return 33;
  };
  Node.prototype.hasChildNodes = function() {
    return !!(this.firstChild || (this.childNodes && this.childNodes.length > 0));
  };

  const _ceDefs = new Map();
  const _ceCtorToTag = new Map();
  const _ceObservedLists = new Map();
  const _ceObservedSets = new Map();
  const _ceWaiters = new Map();
  let _ceUpgradeTarget = null;
  class Element extends Node {}
  class HTMLElement extends Element {
    constructor() {
      super();
      if (_ceUpgradeTarget) {
        const el = _ceUpgradeTarget;
        _ceUpgradeTarget = null;
        if (new.target && new.target.prototype && typeof new.target.prototype === 'object') {
          Object.setPrototypeOf(el, new.target.prototype);
        }
        return el;
      }
      const ctor = new.target || this.constructor;
      const tag = ctor ? _ceCtorToTag.get(ctor) : undefined;
      if (tag && _rawCreateElement && G.document) {
        const el = _rawCreateElement.call(G.document, tag);
        if (el) {
          if (ctor.prototype && typeof ctor.prototype === 'object') {
            try { Object.setPrototypeOf(el, ctor.prototype); } catch (_) {}
          }
          el.__brwsr_ce_upgraded = true;
          if (_markNodeDefinedNative) _markNodeDefinedNative(el);
          return el;
        }
      }
    }
  }
  class HTMLScriptElement extends HTMLElement {
    get text() { return this.textContent || ''; }
    set text(v) { this.textContent = (v === null || v === undefined) ? '' : String(v); }
    get noModule() { return this.hasAttribute('nomodule'); }
    set noModule(v) { if (v) this.setAttribute('nomodule', ''); else this.removeAttribute('nomodule'); }
    get crossOrigin() { return this.getAttribute('crossorigin'); }
    set crossOrigin(v) { if (v === null || v === undefined) this.removeAttribute('crossorigin'); else this.setAttribute('crossorigin', String(v)); }
    get integrity() { return this.getAttribute('integrity') || ''; }
    set integrity(v) { this.setAttribute('integrity', String(v || '')); }
    get referrerPolicy() { return this.getAttribute('referrerpolicy') || ''; }
    set referrerPolicy(v) { this.setAttribute('referrerpolicy', String(v || '')); }
  }
  HTMLScriptElement.supports = function(type) {
    const t = String(type || '').toLowerCase();
    return t === 'classic' || t === 'module' || t === 'importmap';
  };
  class HTMLDivElement extends HTMLElement {}
  class HTMLSpanElement extends HTMLElement {}
  class HTMLAnchorElement extends HTMLElement {
    _urlObj() {
      const h = this.href;
      if (!h) return null;
      try { return new G.URL(h, (G.document && G.document.baseURI) || G.location.href); } catch (_) { return null; }
    }
    get origin() { const u = this._urlObj(); return u ? u.origin : ''; }
    get protocol() { const u = this._urlObj(); return u ? u.protocol : ':'; }
    set protocol(v) { const u = this._urlObj(); if (u) { u.protocol = String(v); this.href = u.href; } }
    get host() { const u = this._urlObj(); return u ? u.host : ''; }
    set host(v) { const u = this._urlObj(); if (u) { u.host = String(v); this.href = u.href; } }
    get hostname() { const u = this._urlObj(); return u ? u.hostname : ''; }
    set hostname(v) { const u = this._urlObj(); if (u) { u.hostname = String(v); this.href = u.href; } }
    get port() { const u = this._urlObj(); return u ? u.port : ''; }
    set port(v) { const u = this._urlObj(); if (u) { u.port = String(v); this.href = u.href; } }
    get pathname() { const u = this._urlObj(); return u ? u.pathname : ''; }
    set pathname(v) { const u = this._urlObj(); if (u) { u.pathname = String(v); this.href = u.href; } }
    get search() { const u = this._urlObj(); return u ? u.search : ''; }
    set search(v) { const u = this._urlObj(); if (u) { u.search = String(v); this.href = u.href; } }
    get hash() { const u = this._urlObj(); return u ? u.hash : ''; }
    set hash(v) { const u = this._urlObj(); if (u) { u.hash = String(v); this.href = u.href; } }
    get username() { const u = this._urlObj(); return u ? (u.username || '') : ''; }
    get password() { const u = this._urlObj(); return u ? (u.password || '') : ''; }
    get download() { return this.getAttribute('download') || ''; }
    set download(v) { this.setAttribute('download', String(v || '')); }
    get ping() { return this.getAttribute('ping') || ''; }
    set ping(v) { this.setAttribute('ping', String(v || '')); }
    toString() { return this.href || ''; }
  }
  class HTMLBaseElement extends HTMLElement {
    get target() { return this.getAttribute('target') || ''; }
    set target(v) { this.setAttribute('target', String(v || '')); }
  }
  class ValidityState {
    constructor(el) { this._el = el || null; }
    get badInput() { return false; }
    get customError() { return !!(this._el && this._el._customValidity); }
    get patternMismatch() { return false; }
    get rangeOverflow() { return false; }
    get rangeUnderflow() { return false; }
    get stepMismatch() { return false; }
    get tooLong() { return false; }
    get tooShort() { return false; }
    get typeMismatch() { return false; }
    get valueMissing() {
      return !!(this._el && this._el.required && !String(this._el.value || ''));
    }
    get valid() {
      return !(this.badInput || this.customError || this.patternMismatch ||
               this.rangeOverflow || this.rangeUnderflow || this.stepMismatch ||
               this.tooLong || this.tooShort || this.typeMismatch || this.valueMissing);
    }
  }
  G.ValidityState = ValidityState;
  function _getPopoverTargetEl(invoker) {
    if (invoker._popoverTargetEl !== undefined) return invoker._popoverTargetEl;
    const id = invoker.getAttribute('popovertarget');
    if (!id || !G.document) return null;
    return G.document.getElementById(id) || null;
  }
  function _setPopoverTargetEl(invoker, v) {
    if (v === null || v === undefined) {
      invoker._popoverTargetEl = null;
      invoker.removeAttribute('popovertarget');
    } else if (typeof v === 'object' && v.nodeType === 1) {
      invoker._popoverTargetEl = v;
      if (v.id) invoker.setAttribute('popovertarget', v.id);
    }
  }
  function _getPopoverTargetAction(invoker) {
    const raw = String(invoker.getAttribute('popovertargetaction') || '').toLowerCase();
    if (raw === 'show' || raw === 'hide') return raw;
    return 'toggle';
  }
  function _setPopoverTargetAction(invoker, v) {
    invoker.setAttribute('popovertargetaction', String(v));
  }
  class HTMLInputElement extends HTMLElement {
    get files() {
      if (!this._files) this._files = new G.FileList();
      return this._files;
    }
    set files(v) {
      if (v instanceof G.FileList) this._files = v;
    }
    get formAction() {
      const a = this.getAttribute('formaction');
      if (!a) return (G.location && G.location.href) || '';
      try { return new G.URL(a, (G.document && G.document.baseURI) || G.location.href).href; } catch (_) { return a; }
    }
    set formAction(v) { this.setAttribute('formaction', String(v || '')); }
    get validity() {
      if (!this._validity) this._validity = new ValidityState(this);
      return this._validity;
    }
    get validationMessage() { return this._customValidity || ''; }
    setCustomValidity(msg) { this._customValidity = String(msg || ''); }
    checkValidity() { return this.validity.valid; }
    reportValidity() { return this.validity.valid; }
    get popoverTargetElement() { return _getPopoverTargetEl(this); }
    set popoverTargetElement(v) { _setPopoverTargetEl(this, v); }
    get popoverTargetAction() { return _getPopoverTargetAction(this); }
    set popoverTargetAction(v) { _setPopoverTargetAction(this, v); }
  }
  class HTMLButtonElement extends HTMLElement {
    get formAction() {
      const a = this.getAttribute('formaction');
      if (!a) return (G.location && G.location.href) || '';
      try { return new G.URL(a, (G.document && G.document.baseURI) || G.location.href).href; } catch (_) { return a; }
    }
    set formAction(v) { this.setAttribute('formaction', String(v || '')); }
    get validity() {
      if (!this._validity) this._validity = new ValidityState(this);
      return this._validity;
    }
    get validationMessage() { return this._customValidity || ''; }
    setCustomValidity(msg) { this._customValidity = String(msg || ''); }
    checkValidity() { return this.validity.valid; }
    reportValidity() { return this.validity.valid; }
    get popoverTargetElement() { return _getPopoverTargetEl(this); }
    set popoverTargetElement(v) { _setPopoverTargetEl(this, v); }
    get popoverTargetAction() { return _getPopoverTargetAction(this); }
    set popoverTargetAction(v) { _setPopoverTargetAction(this, v); }
  }
  const _modalDialogs = [];
  const _openPopovers = [];
  let _fullscreenEl = null;
  let _pipEl = null;
  let _pipWin = null;
  function _syncTopLayerFlag() {
    if (typeof G.__brwsr_set_top_layer_open === 'function') {
      G.__brwsr_set_top_layer_open(_modalDialogs.length > 0 || _openPopovers.length > 0);
    }
  }
  function _applyTopLayerStyle(el, zIndex) {
    if (!el._brwsr_saved_tl) {
      el._brwsr_saved_tl = {
        position: el.style ? el.style.position : '',
        zIndex: el.style ? el.style.zIndex : '',
        display: el.style ? el.style.display : ''
      };
    }
    if (el.style) {
      if (!el.style.position) el.style.position = 'fixed';
      if (!el.style.zIndex) el.style.zIndex = String(zIndex);
      if (el.style.display === 'none') el.style.display = 'block';
    }
  }
  function _restoreTopLayerStyle(el) {
    const sv = el._brwsr_saved_tl;
    if (!sv) return;
    el._brwsr_saved_tl = null;
    if (el.style) {
      el.style.position = sv.position || '';
      el.style.zIndex = sv.zIndex || '';
      if (sv.display === 'none') el.style.display = 'none';
    }
  }
  class HTMLDialogElement extends HTMLElement {
    get open() { return this.hasAttribute('open'); }
    set open(v) {
      if (v) {
        this.setAttribute('open', '');
      } else {
        this.removeAttribute('open');
        if (this._isModal) {
          this._isModal = false;
          const idx = _modalDialogs.indexOf(this);
          if (idx >= 0) _modalDialogs.splice(idx, 1);
          _restoreTopLayerStyle(this);
          _syncTopLayerFlag();
        }
      }
    }
    get returnValue() { return this._returnValue !== undefined ? this._returnValue : ''; }
    set returnValue(v) { this._returnValue = String(v); }
    show() {
      if (this.hasAttribute('open')) return;
      this._isModal = false;
      this.setAttribute('open', '');
    }
    showModal() {
      if (this.hasAttribute('open')) {
        throw new G.DOMException("Failed to execute 'showModal' on 'HTMLDialogElement': The element already has an 'open' attribute, and therefore cannot be opened modally.", 'InvalidStateError');
      }
      if (!this.isConnected) {
        throw new G.DOMException("Failed to execute 'showModal' on 'HTMLDialogElement': The element is not in a Document.", 'InvalidStateError');
      }
      this.setAttribute('open', '');
      this._isModal = true;
      const idx = _modalDialogs.indexOf(this);
      if (idx >= 0) _modalDialogs.splice(idx, 1);
      _modalDialogs.push(this);
      _applyTopLayerStyle(this, 2147483647);
      _syncTopLayerFlag();
      const autoEl = this.querySelector ? this.querySelector('[autofocus]') : null;
      if (autoEl && typeof autoEl.focus === 'function') autoEl.focus();
      else if (typeof this.focus === 'function') this.focus();
    }
    close(returnValue) {
      if (!this.hasAttribute('open')) return;
      if (returnValue !== undefined) this._returnValue = String(returnValue);
      this.removeAttribute('open');
      if (this._isModal) {
        this._isModal = false;
        const idx = _modalDialogs.indexOf(this);
        if (idx >= 0) _modalDialogs.splice(idx, 1);
        _restoreTopLayerStyle(this);
        _syncTopLayerFlag();
      }
      this.dispatchEvent(new G.Event('close', { bubbles: false, cancelable: false }));
    }
    requestClose(returnValue) {
      if (!this.hasAttribute('open')) return;
      const ev = new G.Event('cancel', { bubbles: false, cancelable: true });
      this.dispatchEvent(ev);
      if (!ev.defaultPrevented) this.close(returnValue);
    }
  }
  class HTMLImageElement extends HTMLElement {
    get src() {
      const raw = this.getAttribute('src');
      if (!raw) return '';
      try { return new G.URL(raw, (G.document && G.document.baseURI) || G.location.href).href; } catch (_) { return raw; }
    }
    set src(v) {
      const s = (v === null || v === undefined) ? '' : String(v);
      this.setAttribute('src', s);
      const gen = (this.__brwsr_img_gen = (this.__brwsr_img_gen || 0) + 1);
      if (!s) {
        this.__brwsr_img_complete = false;
        this.__brwsr_img_w = 0;
        this.__brwsr_img_h = 0;
        return;
      }
      let ok = false;
      let w = 0, h = 0;
      if (typeof G.__brwsr_load_img === 'function') {
        const res = G.__brwsr_load_img(this, s);
        if (Array.isArray(res)) {
          ok = !!res[0];
          w = (res[1] | 0) || 0;
          h = (res[2] | 0) || 0;
        }
      }
      this.__brwsr_img_complete = true;
      this.__brwsr_img_w = ok ? w : 0;
      this.__brwsr_img_h = ok ? h : 0;
      const self = this;
      Promise.resolve().then(() => {
        if (self.__brwsr_img_gen !== gen) return;
        try { self.dispatchEvent(new G.Event(ok ? 'load' : 'error')); } catch (_) {}
      });
    }
    get complete() {
      if (this.__brwsr_img_complete) return true;
      if (typeof G.__brwsr_img_dims === 'function' && G.__brwsr_img_dims(this)) return true;
      return !this.hasAttribute('src') || this.getAttribute('src') === '';
    }
    get naturalWidth() {
      if (this.__brwsr_img_w) return this.__brwsr_img_w;
      if (typeof G.__brwsr_img_dims === 'function') {
        const d = G.__brwsr_img_dims(this);
        if (d) return d[0] | 0;
      }
      return 0;
    }
    get naturalHeight() {
      if (this.__brwsr_img_h) return this.__brwsr_img_h;
      if (typeof G.__brwsr_img_dims === 'function') {
        const d = G.__brwsr_img_dims(this);
        if (d) return d[1] | 0;
      }
      return 0;
    }
    get width() {
      const a = this.getAttribute('width');
      if (a !== null && a !== '') { const n = Number(a); return isFinite(n) && n >= 0 ? (n | 0) : 0; }
      return this.naturalWidth;
    }
    set width(v) { this.setAttribute('width', String(Math.max(0, v | 0))); }
    get height() {
      const a = this.getAttribute('height');
      if (a !== null && a !== '') { const n = Number(a); return isFinite(n) && n >= 0 ? (n | 0) : 0; }
      return this.naturalHeight;
    }
    set height(v) { this.setAttribute('height', String(Math.max(0, v | 0))); }
    get currentSrc() { return this.src; }
    get srcset() { return this.getAttribute('srcset') || ''; }
    set srcset(v) { this.setAttribute('srcset', String(v || '')); }
    get sizes() { return this.getAttribute('sizes') || ''; }
    set sizes(v) { this.setAttribute('sizes', String(v || '')); }
    get crossOrigin() { return this.getAttribute('crossorigin'); }
    set crossOrigin(v) { if (v === null || v === undefined) this.removeAttribute('crossorigin'); else this.setAttribute('crossorigin', String(v)); }
    get decoding() { return this.getAttribute('decoding') || 'auto'; }
    set decoding(v) { this.setAttribute('decoding', String(v || 'auto')); }
    decode() { return Promise.resolve(); }
  }
  class HTMLFormElement extends HTMLElement {
    get elements() {
      const list = this.querySelectorAll('button,fieldset,input,object,output,select,textarea');
      const col = new HTMLFormControlsCollection();
      for (let i = 0; i < list.length; i++) {
        const el = list[i];
        if (el && el.localName === 'input' && String(el.getAttribute('type') || '').toLowerCase() === 'image') continue;
        col.push(el);
      }
      return _populateCollectionNames(col);
    }
    get length() { return this.elements.length; }
    submit() {
      if (String(this.getAttribute('method') || '').toLowerCase() === 'dialog') {
        const dlg = this.closest ? this.closest('dialog[open]') : null;
        if (dlg && typeof dlg.close === 'function') { dlg.close(); return; }
      }
      if (typeof G.__brwsr_submit === 'function') G.__brwsr_submit(this, null, false);
    }
    requestSubmit(submitter) {
      if (String(this.getAttribute('method') || '').toLowerCase() === 'dialog') {
        const dlg = this.closest ? this.closest('dialog[open]') : null;
        if (dlg && typeof dlg.close === 'function') {
          const rv = (submitter && submitter.value !== undefined) ? submitter.value : undefined;
          dlg.close(rv);
          return;
        }
      }
      if (typeof G.__brwsr_submit === 'function') G.__brwsr_submit(this, submitter || null, true);
    }
    reset() { if (typeof G.__brwsr_reset_form === 'function') G.__brwsr_reset_form(this); }
  }
  class HTMLTemplateElement extends HTMLElement {}
  class HTMLStyleElement extends HTMLElement {}
  class HTMLLinkElement extends HTMLElement {}
  class HTMLIFrameElement extends HTMLElement {
    get srcdoc() { return this.getAttribute('srcdoc') || ''; }
    set srcdoc(v) { this.setAttribute('srcdoc', String(v || '')); }
    get credentialless() { return this.hasAttribute('credentialless'); }
    set credentialless(v) { if (v) this.setAttribute('credentialless', ''); else this.removeAttribute('credentialless'); }
    get allow() { return this.getAttribute('allow') || ''; }
    set allow(v) { this.setAttribute('allow', String(v || '')); }
    get contentDocument() { return (typeof G.__brwsr_iframe_doc === 'function') ? G.__brwsr_iframe_doc(this) : null; }
    get contentWindow() {
      if (typeof G.__brwsr_iframe_window === 'function') return G.__brwsr_iframe_window(this);
      const d = this.contentDocument;
      if (!d) return null;
      const w = { document: d, parent: G, top: G, postMessage: function() {} };
      w.self = w;
      return w;
    }
  }
  class HTMLCanvasElement extends HTMLElement {}
  class HTMLMetaElement extends HTMLElement {}
  class HTMLHeadElement extends HTMLElement {}
  class HTMLBodyElement extends HTMLElement {}
  class HTMLHtmlElement extends HTMLElement {}
  class HTMLSelectElement extends HTMLElement {
    get options() { return this.querySelectorAll('option'); }
    get length() { return this.options.length; }
    get selectedIndex() {
      const opts = this.options;
      for (let i = 0; i < opts.length; i++) if (opts[i].selected) return i;
      return opts.length > 0 ? 0 : -1;
    }
    set selectedIndex(v) {
      const opts = this.options;
      const idx = Number(v) | 0;
      for (let i = 0; i < opts.length; i++) opts[i].selected = (i === idx);
    }
    get selectedOptions() { return this.options.filter(o => o.selected); }
  }
  class HTMLOptionElement extends HTMLElement {
    get selected() { return this.hasAttribute('selected'); }
    set selected(v) { if (v) this.setAttribute('selected', ''); else this.removeAttribute('selected'); }
    get defaultSelected() { return this.hasAttribute('selected'); }
    set defaultSelected(v) { if (v) this.setAttribute('selected', ''); else this.removeAttribute('selected'); }
    get text() { return this.textContent || ''; }
    set text(v) { this.textContent = String(v); }
  }
  class HTMLTextAreaElement extends HTMLElement {}
  class HTMLMediaElement extends HTMLElement {
    _mop(op, arg) {
      return typeof G.__brwsr_media_op === 'function' ? G.__brwsr_media_op(this, op, arg === undefined ? '' : String(arg)) : '';
    }
    load() { this._mop('load'); }
    play() {
      const ok = this._mop('play');
      if (ok === '1') {
        this.dispatchEvent(new G.Event('play'));
        this.dispatchEvent(new G.Event('playing'));
      }
      return Promise.resolve();
    }
    pause() {
      this._mop('pause');
      this.dispatchEvent(new G.Event('pause'));
    }
    canPlayType(mime) {
      const m = String(mime || '').toLowerCase();
      if (!m) return '';
      if (m.includes('audio/wav') || m.includes('audio/wave') || m.includes('audio/x-wav') ||
          m.includes('audio/flac') || m.includes('audio/x-flac')) return 'probably';
      const hasCodec = m.includes('codecs=');
      if (m.includes('video/mp4') || m.includes('audio/mp4') || m.includes('video/webm') ||
          m.includes('audio/webm') || m.includes('audio/ogg') || m.includes('video/ogg') ||
          m.includes('video/x-mjpeg') || m.includes('multipart/x-mixed-replace')) {
        if (hasCodec && (m.includes('avc1') || m.includes('h264') || m.includes('vp8') ||
                         m.includes('vp9') || m.includes('vp09') || m.includes('av01') ||
                         m.includes('mp4a') || m.includes('aac') || m.includes('opus') || m.includes('flac')))
          return 'probably';
        return 'maybe';
      }
      return '';
    }
    get src() { return this.getAttribute('src') || ''; }
    set src(v) {
      const s = String(v || '');
      this.setAttribute('src', s);
      if (G.__brwsr_media_sources && G.__brwsr_media_sources.has(s)) {
        const ms = G.__brwsr_media_sources.get(s);
        ms._attach(this);
      } else {
        this._mop('load', s);
      }
    }
    get srcObject() { return this._srcObject || null; }
    set srcObject(v) {
      this._srcObject = v || null;
      if (v && typeof G.__brwsr_attach_stream === 'function') {
        G.__brwsr_attach_stream(this, v.id || '');
      }
    }
    get currentSrc() { return this._mop('currentSrc') || this.src; }
    get currentTime() { return parseFloat(this._mop('getCurrentTime')) || 0; }
    set currentTime(v) { this._mop('setCurrentTime', +v || 0); }
    get duration() { const d = parseFloat(this._mop('getDuration')); return isFinite(d) && d > 0 ? d : NaN; }
    get paused() { return this._mop('getPaused') !== '0'; }
    get ended() { return this._mop('getEnded') === '1'; }
    get seeking() { return false; }
    get muted() { return this._mop('getMuted') === '1'; }
    set muted(v) { this._mop('setMuted', v ? '1' : '0'); this.dispatchEvent(new G.Event('volumechange')); }
    get defaultMuted() { return this.hasAttribute('muted'); }
    set defaultMuted(v) { if (v) this.setAttribute('muted', ''); else this.removeAttribute('muted'); }
    get volume() { const v = parseFloat(this._mop('getVolume')); return isFinite(v) ? v : 1; }
    set volume(v) { this._mop('setVolume', Math.max(0, Math.min(1, +v))); this.dispatchEvent(new G.Event('volumechange')); }
    get playbackRate() { const v = parseFloat(this._mop('getPlaybackRate')); return isFinite(v) ? v : 1; }
    set playbackRate(v) { this._mop('setPlaybackRate', +v || 1); }
    get defaultPlaybackRate() { return this._defPlaybackRate !== undefined ? this._defPlaybackRate : 1; }
    set defaultPlaybackRate(v) { this._defPlaybackRate = +v || 1; }
    get preload() { return this.getAttribute('preload') || 'auto'; }
    set preload(v) { this.setAttribute('preload', String(v || '')); }
    get crossOrigin() { return this.getAttribute('crossorigin'); }
    set crossOrigin(v) { if (v === null || v === undefined) this.removeAttribute('crossorigin'); else this.setAttribute('crossorigin', String(v)); }
    get loop() { return this.hasAttribute('loop'); }
    set loop(v) { if (v) this.setAttribute('loop', ''); else this.removeAttribute('loop'); this._mop('setLoop', v ? '1' : '0'); }
    get autoplay() { return this.hasAttribute('autoplay'); }
    set autoplay(v) { if (v) this.setAttribute('autoplay', ''); else this.removeAttribute('autoplay'); }
    get controls() { return this.hasAttribute('controls'); }
    set controls(v) { if (v) this.setAttribute('controls', ''); else this.removeAttribute('controls'); }
    get readyState() { return parseInt(this._mop('getReadyState'), 10) || 0; }
    get networkState() { return parseInt(this._mop('getNetworkState'), 10) || 0; }
    get error() { return null; }
    get buffered() {
      const d = this.duration;
      const has = isFinite(d) && d > 0;
      return { length: has ? 1 : 0, start: () => 0, end: () => (has ? d : 0) };
    }
    get seekable() { return this.buffered; }
    get played() {
      const t = this.currentTime;
      const has = isFinite(t) && t > 0;
      return { length: has ? 1 : 0, start: () => 0, end: () => (has ? t : 0) };
    }
    get textTracks() {
      if (!this._textTracks) {
        const list = new G.EventTarget();
        list.length = 0;
        list[Symbol.iterator] = function*() {};
        this._textTracks = list;
      }
      return this._textTracks;
    }
    addTextTrack(kind, label, language) {
      const tr = new G.EventTarget();
      tr.kind = String(kind || 'subtitles');
      tr.label = String(label || '');
      tr.language = String(language || '');
      tr.mode = 'hidden';
      tr.cues = [];
      tr.activeCues = [];
      tr.addCue = function(c) { this.cues.push(c); };
      tr.removeCue = function(c) { const i = this.cues.indexOf(c); if (i >= 0) this.cues.splice(i, 1); };
      const tt = this.textTracks;
      tt[tt.length++] = tr;
      return tr;
    }
    setMediaKeys() { return Promise.resolve(); }
  }
  class MediaError {
    constructor(code, message) {
      this.code = code | 0;
      this.message = message ? String(message) : '';
    }
  }
  MediaError.MEDIA_ERR_ABORTED = MediaError.prototype.MEDIA_ERR_ABORTED = 1;
  MediaError.MEDIA_ERR_NETWORK = MediaError.prototype.MEDIA_ERR_NETWORK = 2;
  MediaError.MEDIA_ERR_DECODE = MediaError.prototype.MEDIA_ERR_DECODE = 3;
  MediaError.MEDIA_ERR_SRC_NOT_SUPPORTED = MediaError.prototype.MEDIA_ERR_SRC_NOT_SUPPORTED = 4;
  G.MediaError = MediaError;

  HTMLMediaElement.HAVE_NOTHING = 0; HTMLMediaElement.HAVE_METADATA = 1;
  HTMLMediaElement.HAVE_CURRENT_DATA = 2; HTMLMediaElement.HAVE_FUTURE_DATA = 3; HTMLMediaElement.HAVE_ENOUGH_DATA = 4;
  HTMLMediaElement.NETWORK_EMPTY = 0; HTMLMediaElement.NETWORK_IDLE = 1;
  HTMLMediaElement.NETWORK_LOADING = 2; HTMLMediaElement.NETWORK_NO_SOURCE = 3;
  class HTMLVideoElement extends HTMLMediaElement {
    get videoWidth() { return parseInt(this._mop('getVideoWidth'), 10) || 0; }
    get videoHeight() { return parseInt(this._mop('getVideoHeight'), 10) || 0; }
    get playsInline() { return this.hasAttribute('playsinline'); }
    set playsInline(v) { if (v) this.setAttribute('playsinline', ''); else this.removeAttribute('playsinline'); }
    get disablePictureInPicture() { return this.hasAttribute('disablepictureinpicture'); }
    set disablePictureInPicture(v) { if (v) this.setAttribute('disablepictureinpicture', ''); else this.removeAttribute('disablepictureinpicture'); }
    requestPictureInPicture() {
      if (this.disablePictureInPicture) {
        return Promise.reject(new G.DOMException('Picture-in-Picture is disabled for this video element.', 'InvalidStateError'));
      }
      if (_pipEl && _pipEl !== this) {
        const prev = _pipEl, prevWin = _pipWin;
        _pipEl = null; _pipWin = null;
        try { prev.dispatchEvent(new PictureInPictureEvent('leavepictureinpicture', { bubbles: true, pictureInPictureWindow: prevWin })); } catch (_) {}
      }
      const win = new PictureInPictureWindow(this.videoWidth || 320, this.videoHeight || 180);
      _pipEl = this;
      _pipWin = win;
      this.dispatchEvent(new PictureInPictureEvent('enterpictureinpicture', { bubbles: true, pictureInPictureWindow: win }));
      return Promise.resolve(win);
    }
    getVideoPlaybackQuality() {
      return {
        creationTime: (G.performance && G.performance.now) ? G.performance.now() : 0,
        totalVideoFrames: 0, droppedVideoFrames: 0, corruptedVideoFrames: 0
      };
    }
  }
  class HTMLAudioElement extends HTMLMediaElement {}
  class SVGElement extends Element {
    getBBox() {
      const f = (k) => { const v = parseFloat(this.getAttribute(k)); return isFinite(v) ? v : 0; };
      if (this.localName === 'circle') {
        const cx = f('cx'), cy = f('cy'), r = f('r');
        return { x: cx - r, y: cy - r, width: r * 2, height: r * 2 };
      }
      if (this.localName === 'ellipse') {
        const cx = f('cx'), cy = f('cy'), rx = f('rx'), ry = f('ry');
        return { x: cx - rx, y: cy - ry, width: rx * 2, height: ry * 2 };
      }
      const vb = this.getAttribute('viewBox');
      if (vb) {
        const p = vb.trim().split(/[\s,]+/).map(Number);
        if (p.length >= 4 && p.every(isFinite)) return { x: p[0], y: p[1], width: p[2], height: p[3] };
      }
      return { x: f('x'), y: f('y'), width: f('width'), height: f('height') };
    }
  }
  class SVGSVGElement extends SVGElement {}
  class CharacterData extends Node {}
  class Attr extends Node {
    get nodeType() { return 2; }
    get name() { return this._name || ''; }
    get localName() { return (this._name || '').toLowerCase(); }
    get nodeName() { return this._name || ''; }
    get namespaceURI() { return this._ns !== undefined ? this._ns : null; }
    get prefix() { return null; }
    get specified() { return true; }
    get ownerElement() { return this._detached ? null : (this._el || null); }
    get value() {
      if (this._detached || !this._el) return this._cachedVal || '';
      const v = this._el.getAttribute(this._name);
      return v === null ? '' : v;
    }
    set value(v) {
      const s = String(v);
      if (this._detached || !this._el) { this._cachedVal = s; return; }
      this._el.setAttribute(this._name, s);
    }
    get nodeValue() { return this.value; }
    set nodeValue(v) { this.value = v; }
    get textContent() { return this.value; }
    set textContent(v) { this.value = v; }
    __brwsr_detach(v) {
      this._cachedVal = String(v === null || v === undefined ? '' : v);
      this._detached = true;
    }
  }
  class Text extends CharacterData {}
  class CDATASection extends Text {}
  class ProcessingInstruction extends CharacterData {}
  class Comment extends CharacterData {}
  class DocumentType extends Node {}
  class DocumentFragment extends Node {}
  class ShadowRoot extends DocumentFragment {}
  class Document extends Node {}
  class HTMLDocument extends Document {}
  class XMLDocument extends Document {}
  class Window extends G.EventTarget {}
  class History {}
  class Location {}
  class Navigator {}
  class Screen {}
  class NodeList extends Array {
    item(index) {
      const i = Number(index) >>> 0;
      return (i < this.length && this[i] !== undefined) ? this[i] : null;
    }
  }
  class RadioNodeList extends NodeList {
    get value() {
      for (let i = 0; i < this.length; i++) {
        const el = this[i];
        if (el && el.localName === 'input' && String(el.getAttribute('type') || '').toLowerCase() === 'radio' && el.checked) {
          return el.hasAttribute('value') ? el.getAttribute('value') : 'on';
        }
      }
      return '';
    }
    set value(v) {
      const s = String(v);
      let matched = null;
      for (let i = 0; i < this.length; i++) {
        const el = this[i];
        if (el && el.localName === 'input' && String(el.getAttribute('type') || '').toLowerCase() === 'radio') {
          const ev = el.hasAttribute('value') ? el.getAttribute('value') : 'on';
          if (!matched && ev === s) matched = el;
        }
      }
      if (matched) {
        for (let i = 0; i < this.length; i++) {
          const el = this[i];
          if (el && el.localName === 'input' && String(el.getAttribute('type') || '').toLowerCase() === 'radio') {
            el.checked = (el === matched);
          }
        }
      }
    }
  }
  class HTMLCollection extends Array {
    item(index) {
      const i = Number(index) >>> 0;
      return (i < this.length && this[i] !== undefined) ? this[i] : null;
    }
    namedItem(name) {
      const key = String(name);
      if (!key) return null;
      for (let i = 0; i < this.length; i++) {
        const el = this[i];
        if (el && typeof el.getAttribute === 'function') {
          if (el.getAttribute('id') === key || el.getAttribute('name') === key) return el;
        }
      }
      return null;
    }
  }
  Object.defineProperty(HTMLCollection.prototype, 'length', {
    get() {
      const d = Object.getOwnPropertyDescriptor(this, 'length');
      return d ? d.value : 0;
    },
    enumerable: true,
    configurable: true
  });
  Object.defineProperty(NodeList.prototype, 'length', {
    get() {
      const d = Object.getOwnPropertyDescriptor(this, 'length');
      return d ? d.value : 0;
    },
    enumerable: true,
    configurable: true
  });
  class HTMLFormControlsCollection extends HTMLCollection {
    namedItem(name) {
      const key = String(name);
      if (!key) return null;
      const matches = [];
      for (let i = 0; i < this.length; i++) {
        const el = this[i];
        if (el && typeof el.getAttribute === 'function') {
          if (el.getAttribute('id') === key || el.getAttribute('name') === key) matches.push(el);
        }
      }
      if (matches.length === 0) return null;
      if (matches.length === 1) return matches[0];
      const rnl = new RadioNodeList();
      for (let i = 0; i < matches.length; i++) rnl.push(matches[i]);
      return rnl;
    }
  }
  function _populateCollectionNames(col) {
    for (let i = 0; i < col.length; i++) {
      const el = col[i];
      if (!el || typeof el.getAttribute !== 'function') continue;
      const id = el.getAttribute('id');
      if (id && !/^\d+$/.test(id) && !(id in col)) {
        Object.defineProperty(col, id, { value: col.namedItem(id), enumerable: false, configurable: true, writable: true });
      }
      const nm = el.getAttribute('name');
      if (nm && nm !== id && !/^\d+$/.test(nm) && !(nm in col)) {
        Object.defineProperty(col, nm, { value: col.namedItem(nm), enumerable: false, configurable: true, writable: true });
      }
    }
    return col;
  }
  class DOMTokenList {}
  Object.defineProperty(DOMTokenList, Symbol.hasInstance, {
    value(x) {
      if (!x || typeof x !== 'object') return false;
      for (let p = Object.getPrototypeOf(x); p; p = Object.getPrototypeOf(p)) {
        if (p === DOMTokenList.prototype) return true;
      }
      return false;
    },
    writable: true,
    configurable: true
  });
  class DOMStringMap {}
  Object.defineProperty(DOMStringMap, Symbol.hasInstance, {
    value(x) {
      if (!x || typeof x !== 'object') return false;
      for (let p = Object.getPrototypeOf(x); p; p = Object.getPrototypeOf(p)) {
        if (p === DOMStringMap.prototype) return true;
      }
      return false;
    },
    writable: true,
    configurable: true
  });
  class NamedNodeMap {}
  class StyleSheetList {}
  class CSSStyleDeclaration {}
  class DOMRectReadOnly {
    constructor(x, y, w, h) {
      this.x = x || 0; this.y = y || 0; this.width = w || 0; this.height = h || 0;
      this.top = this.y; this.left = this.x;
      this.right = this.x + this.width; this.bottom = this.y + this.height;
    }
    toJSON() {
      return { x: this.x, y: this.y, width: this.width, height: this.height,
               top: this.top, left: this.left, right: this.right, bottom: this.bottom };
    }
  }
  class DOMRect extends DOMRectReadOnly {}

  // Constructable Stylesheets (W3C CSSOM)
  function _makeCssRule(ruleText, parentSheet, onMutate) {
    const raw = String(ruleText || '');
    const t = raw.trim();
    const gm = t.match(/^@(media|supports|layer|container|scope)\b([^{]*)\{([\s\S]*)\}$/i);
    if (gm) {
      const kind = gm[1].toLowerCase();
      const cond = gm[2].trim();
      const inner = gm[3].trim();
      const subRules = [];
      if (inner) subRules.push(_makeCssRule(inner, parentSheet, onMutate));
      const mediaObj = {
        get mediaText() { return cond; },
        set mediaText(_) {},
        appendMedium() {},
        deleteMedium() {},
        toString() { return cond; }
      };
      const gr = {
        type: kind === 'media' ? 4 : (kind === 'supports' ? 12 : 0),
        conditionText: cond,
        media: mediaObj,
        parentStyleSheet: parentSheet || null,
        cssRules: subRules,
        rules: subRules,
        get cssText() {
          const parts = [];
          for (let i = 0; i < subRules.length; i++) {
            if (subRules[i] && subRules[i].cssText) parts.push(String(subRules[i].cssText));
          }
          return '@' + kind + (cond ? ' ' + cond : '') + ' { ' + parts.join(' ') + ' }';
        },
        insertRule(sub, idx) {
          const i = (idx === undefined) ? 0 : Math.max(0, Math.min(idx | 0, subRules.length));
          const child = _makeCssRule(sub, parentSheet, onMutate);
          child.parentRule = gr;
          subRules.splice(i, 0, child);
          if (onMutate) onMutate();
          return i;
        },
        deleteRule(idx) {
          const i = idx | 0;
          if (i >= 0 && i < subRules.length) {
            subRules.splice(i, 1);
            if (onMutate) onMutate();
          }
        }
      };
      return gr;
    }
    return {
      type: 1,
      cssText: raw,
      parentStyleSheet: parentSheet || null,
      style: Object.create(null)
    };
  }
  class CSSStyleSheet {
    constructor(init) {
      const o = init || {};
      this.cssRules = [];
      this.rules = this.cssRules;
      this._disabled = !!o.disabled;
      this.media = {
        mediaText: o.media ? String(o.media) : '',
        appendMedium() {},
        deleteMedium() {},
        toString() { return this.mediaText; }
      };
      this.ownerNode = null;
      this.href = null;
      this.title = null;
      this.type = 'text/css';
      this._cssText = '';
      this._owners = new Set();
    }
    get disabled() { return this._disabled; }
    set disabled(v) {
      this._disabled = !!v;
      this._notifyOwners();
    }
    _getCssText() {
      if (this._disabled) return '';
      if (this.cssRules.length > 0) {
        const parts = [];
        for (let i = 0; i < this.cssRules.length; i++) {
          const r = this.cssRules[i];
          if (r && r.cssText) parts.push(String(r.cssText));
        }
        return parts.join('\n');
      }
      return this._cssText || '';
    }
    _notifyOwners() {
      for (const fn of this._owners) {
        try { fn(); } catch (_) {}
      }
    }
    replaceSync(css) {
      this._cssText = String(css === undefined ? '' : css);
      this.cssRules.length = 0;
      const sync = () => { this._cssText = this._getCssText(); this._notifyOwners(); };
      if (this._cssText) this.cssRules.push(_makeCssRule(this._cssText, this, sync));
      this._notifyOwners();
    }
    replace(css) {
      this.replaceSync(css);
      return Promise.resolve(this);
    }
    insertRule(rule, index) {
      const i = (index === undefined) ? 0 : Math.max(0, Math.min(index | 0, this.cssRules.length));
      const sync = () => { this._cssText = this._getCssText(); this._notifyOwners(); };
      this.cssRules.splice(i, 0, _makeCssRule(rule, this, sync));
      this._cssText = this._getCssText();
      this._notifyOwners();
      return i;
    }
    deleteRule(index) {
      const i = index | 0;
      if (i >= 0 && i < this.cssRules.length) {
        this.cssRules.splice(i, 1);
        this._cssText = this._getCssText();
        this._notifyOwners();
      }
    }
  }
  G.CSSStyleSheet = CSSStyleSheet;

  if (G.document) Object.setPrototypeOf(G.document, HTMLDocument.prototype);

  function toNode(x) {
    if (x && typeof x === 'object' && typeof x.__brwsr_nid === 'number') return x;
    return G.document.createTextNode(String(x));
  }

  Element.prototype.before = function() {
    if (!this.parentNode) return;
    for (let i = 0; i < arguments.length; i++) this.parentNode.insertBefore(toNode(arguments[i]), this);
  };
  Element.prototype.after = function() {
    if (!this.parentNode) return;
    const ref = this.nextSibling;
    for (let i = 0; i < arguments.length; i++) this.parentNode.insertBefore(toNode(arguments[i]), ref);
  };
  Element.prototype.replaceWith = function() {
    if (!this.parentNode) return;
    for (let i = 0; i < arguments.length; i++) this.parentNode.insertBefore(toNode(arguments[i]), this);
    this.remove();
  };
  Element.prototype.append = function() {
    for (let i = 0; i < arguments.length; i++) this.appendChild(toNode(arguments[i]));
  };
  Element.prototype.prepend = function() {
    const ref = this.firstChild;
    for (let i = 0; i < arguments.length; i++) this.insertBefore(toNode(arguments[i]), ref);
  };
  Element.prototype.replaceChildren = function() {
    while (this.firstChild) this.removeChild(this.firstChild);
    for (let i = 0; i < arguments.length; i++) this.appendChild(toNode(arguments[i]));
  };
  // W3C DOM ChildNode mixin on CharacterData (Text, Comment)
  CharacterData.prototype.before = Element.prototype.before;
  CharacterData.prototype.after = Element.prototype.after;
  CharacterData.prototype.replaceWith = Element.prototype.replaceWith;
  CharacterData.prototype.remove = function() {
    if (this.parentNode) this.parentNode.removeChild(this);
  };
  // W3C DOM ParentNode mixin on DocumentFragment & ShadowRoot
  DocumentFragment.prototype.append = Element.prototype.append;
  DocumentFragment.prototype.prepend = Element.prototype.prepend;
  DocumentFragment.prototype.replaceChildren = Element.prototype.replaceChildren;
  DocumentFragment.prototype.getElementById = function(id) {
    return this.querySelector('[id="' + String(id).replace(/"/g, '\\"') + '"]');
  };
  Element.prototype.insertAdjacentElement = function(pos, el) {
    const p = String(pos || '').toLowerCase();
    if (p === 'beforebegin') { if (this.parentNode) this.parentNode.insertBefore(el, this); }
    else if (p === 'afterbegin') { this.insertBefore(el, this.firstChild); }
    else if (p === 'beforeend') { this.appendChild(el); }
    else if (p === 'afterend') { if (this.parentNode) this.parentNode.insertBefore(el, this.nextSibling); }
    return el;
  };
  Element.prototype.insertAdjacentText = function(pos, text) {
    this.insertAdjacentElement(pos, G.document.createTextNode(String(text)));
  };
  Element.prototype.insertAdjacentHTML = function(pos, html) {
    const tmp = G.document.createElement('div');
    tmp.innerHTML = String(html);
    const frag = G.document.createDocumentFragment();
    while (tmp.firstChild) frag.appendChild(tmp.firstChild);
    this.insertAdjacentElement(pos, frag);
  };
  Element.prototype.webkitMatchesSelector = function(sel) { return this.matches(sel); };
  Element.prototype.msMatchesSelector = function(sel) { return this.matches(sel); };
  Element.prototype.getBoundingClientRect = function() {
    if (typeof G.__brwsr_layout_rect === 'function') {
      const r = G.__brwsr_layout_rect(this);
      if (r) return new DOMRect(r[0], r[1], r[2], r[3]);
    }
    return new DOMRect(0, 0, this.offsetWidth || 0, this.offsetHeight || 0);
  };
  Element.prototype.getClientRects = function() { return [this.getBoundingClientRect()]; };
  Element.prototype.scroll = function() {};
  Element.prototype.scrollTo = function() {};
  Element.prototype.scrollBy = function() {};
  Element.prototype.scrollIntoView = function() {};
  Element.prototype.setAttributeNS = function(_ns, name, value) {
    const k = String(name || '');
    const ci = k.indexOf(':');
    this.setAttribute(ci >= 0 ? k.slice(ci + 1) : k, value !== undefined ? String(value) : '');
  };
  Element.prototype.getAttributeNS = function(_ns, localName) {
    const k = String(localName || '');
    return this.getAttribute(k);
  };
  Element.prototype.removeAttributeNS = function(_ns, localName) {
    this.removeAttribute(String(localName || ''));
  };
  Element.prototype.hasAttributeNS = function(_ns, localName) {
    return this.hasAttribute(String(localName || ''));
  };
  function _makeAttrNode(el, name) {
    const k = String(name || '');
    const attr = Object.create(Attr.prototype);
    attr._el = el;
    attr._name = k;
    attr._ns = null;
    attr._detached = false;
    attr._cachedVal = '';
    return attr;
  }
  Element.prototype.getAttributeNode = function(name) {
    const k = String(name || '');
    if (!this.hasAttribute(k)) return null;
    return _makeAttrNode(this, k);
  };
  Element.prototype.getAttributeNodeNS = function(_ns, localName) {
    return this.getAttributeNode(localName);
  };
  Element.prototype.setAttributeNode = function(attr) {
    if (!attr || typeof attr !== 'object' || !attr.name) return null;
    const old = this.getAttributeNode(attr.name);
    this.setAttribute(attr.name, attr.value !== undefined ? String(attr.value) : '');
    return old;
  };
  Element.prototype.setAttributeNodeNS = function(attr) {
    return this.setAttributeNode(attr);
  };
  Element.prototype.removeAttributeNode = function(attr) {
    if (!attr || typeof attr !== 'object' || !attr.name || !this.hasAttribute(attr.name)) {
      throw new G.DOMException('The node to be removed is not an attribute of this element.', 'NotFoundError');
    }
    const oldVal = this.getAttribute(attr.name);
    this.removeAttribute(attr.name);
    if (typeof attr.__brwsr_detach === 'function') attr.__brwsr_detach(oldVal);
    return attr;
  };
  function _createLiveNamedNodeMap(el) {
    const target = Object.create(NamedNodeMap.prototype);
    const getNames = () => (typeof el.__brwsr_raw_attrs === 'function') ? el.__brwsr_raw_attrs() : [];
    target.item = function(index) {
      const names = getNames();
      const idx = index >>> 0;
      return idx < names.length ? _makeAttrNode(el, names[idx]) : null;
    };
    target.getNamedItem = function(name) { return el.getAttributeNode(name); };
    target.getNamedItemNS = function(ns, name) { return el.getAttributeNodeNS(ns, name); };
    target.setNamedItem = function(attr) { return el.setAttributeNode(attr); };
    target.setNamedItemNS = function(attr) { return el.setAttributeNodeNS(attr); };
    target.removeNamedItem = function(name) {
      const a = el.getAttributeNode(name);
      if (!a) throw new G.DOMException('The named item was not found.', 'NotFoundError');
      return el.removeAttributeNode(a);
    };
    target.removeNamedItemNS = function(ns, name) { return target.removeNamedItem(name); };
    target[Symbol.iterator] = function() {
      const names = getNames();
      let i = 0;
      return {
        next() {
          if (i < names.length) return { value: _makeAttrNode(el, names[i++]), done: false };
          return { value: undefined, done: true };
        }
      };
    };
    return new Proxy(target, {
      get(t, prop) {
        if (prop === 'length') return getNames().length;
        if (prop in t) return t[prop];
        if (typeof prop === 'string') {
          if (/^(0|[1-9]\d*)$/.test(prop)) {
            const names = getNames();
            const idx = Number(prop);
            return idx < names.length ? _makeAttrNode(el, names[idx]) : undefined;
          }
          if (el.hasAttribute(prop)) return _makeAttrNode(el, prop);
        }
        return undefined;
      },
      has(t, prop) {
        if (prop === 'length' || (prop in t)) return true;
        if (typeof prop === 'string') {
          if (/^(0|[1-9]\d*)$/.test(prop)) return Number(prop) < getNames().length;
          return el.hasAttribute(prop);
        }
        return false;
      },
      ownKeys() {
        const names = getNames();
        const keys = [];
        for (let i = 0; i < names.length; i++) keys.push(String(i));
        return keys;
      },
      getOwnPropertyDescriptor(t, prop) {
        if (typeof prop === 'string' && /^(0|[1-9]\d*)$/.test(prop)) {
          const names = getNames();
          const idx = Number(prop);
          if (idx < names.length) {
            return { value: _makeAttrNode(el, names[idx]), writable: false, enumerable: true, configurable: true };
          }
        }
        return undefined;
      }
    });
  }
  Object.defineProperty(Element.prototype, 'attributes', {
    get() {
      if (!this.__brwsr_named_node_map) {
        Object.defineProperty(this, '__brwsr_named_node_map', {
          value: _createLiveNamedNodeMap(this),
          writable: false, enumerable: false, configurable: true
        });
      }
      return this.__brwsr_named_node_map;
    },
    configurable: true
  });

  // --- Shadow DOM v1 ---
  // --- Shadow DOM v1 <slot> API (WHATWG DOM §4.2.2.3 & HTML §4.12.4) ---
  function _getShadowRoot(node) {
    let cur = node;
    while (cur && cur.parentNode) cur = cur.parentNode;
    return (cur && cur.host) ? cur : null;
  }
  const _slotPrevAssigned = new WeakMap();
  const _srPrevSlots = new WeakMap();
  const _signalSlots = new Set();
  let _slotChangeScheduled = false;
  function _sameNodeList(a, b) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
    return true;
  }
  function _flushSlotChanges() {
    _slotChangeScheduled = false;
    while (_signalSlots.size > 0) {
      const batch = Array.from(_signalSlots);
      _signalSlots.clear();
      for (let i = 0; i < batch.length; i++) {
        try {
          batch[i].dispatchEvent(new G.Event('slotchange', { bubbles: true, composed: false }));
        } catch (_) {}
      }
    }
  }
  function _enqueueSlotSignal(slot) {
    if (!slot) return;
    _signalSlots.add(slot);
    if (!_slotChangeScheduled) {
      _slotChangeScheduled = true;
      const qm = typeof G.queueMicrotask === 'function' ? G.queueMicrotask : (cb => Promise.resolve().then(cb));
      qm(_flushSlotChanges);
    }
  }
  function _scheduleSlotChange(sr) {
    if (!sr || !sr.host) return;
    const slots = sr.querySelectorAll('slot');
    const currSet = new Set();
    for (let i = 0; i < slots.length; i++) currSet.add(slots[i]);
    const prevSlots = _srPrevSlots.get(sr);
    if (prevSlots) {
      for (const oldSlot of prevSlots) {
        if (!currSet.has(oldSlot)) {
          const prev = _slotPrevAssigned.get(oldSlot);
          if (prev && prev.length > 0) {
            _slotPrevAssigned.set(oldSlot, []);
            _enqueueSlotSignal(oldSlot);
          }
        }
      }
    }
    _srPrevSlots.set(sr, currSet);
    const seenNames = new Set();
    for (let i = 0; i < slots.length; i++) {
      const slot = slots[i];
      const sname = slot.getAttribute('name') || '';
      const isFirst = !seenNames.has(sname);
      seenNames.add(sname);
      const curr = isFirst ? _slotAssignedNodes(slot, null) : [];
      const prev = _slotPrevAssigned.get(slot) || [];
      if (!_sameNodeList(prev, curr)) {
        _slotPrevAssigned.set(slot, curr);
        _enqueueSlotSignal(slot);
        // Propagate to nested shadow trees if this slot is itself slotted into an inner host
        const sp = slot.parentNode;
        if (sp && sp.__brwsr_shadowRoot && sp.__brwsr_shadowRoot !== sr) {
          _scheduleSlotChange(sp.__brwsr_shadowRoot);
        }
      }
    }
  }
  if (typeof _registerSlotHookNative === 'function') {
    _registerSlotHookNative(_scheduleSlotChange);
  }
  function _slotAssignedNodes(slotEl, opts) {
    if (!slotEl || slotEl.localName !== 'slot') return [];
    const sr = _getShadowRoot(slotEl);
    const host = sr && sr.host;
    if (!host) return [];
    const sname = slotEl.getAttribute('name') || '';
    const flatten = !!(opts && opts.flatten);
    // WHATWG DOM §4.2.2.3: only the first <slot> in tree order with a given name receives light-DOM slottables
    const allSlots = sr.querySelectorAll('slot');
    let firstForName = null;
    for (let i = 0; i < allSlots.length; i++) {
      if ((allSlots[i].getAttribute('name') || '') === sname) { firstForName = allSlots[i]; break; }
    }
    const out = [];
    if (firstForName === slotEl) {
      const ch = host.childNodes;
      for (let i = 0; i < ch.length; i++) {
        const c = ch[i];
        if (!c) continue;
        if (c.nodeType === 1) {
          if ((c.getAttribute('slot') || '') === sname) {
            if (flatten && c.localName === 'slot') {
              const sub = c.assignedNodes(opts);
              for (let j = 0; j < sub.length; j++) out.push(sub[j]);
            } else {
              out.push(c);
            }
          }
        } else if (c.nodeType === 3 && sname === '') {
          out.push(c);
        }
      }
    }
    if (out.length === 0 && flatten) {
      const fb = slotEl.childNodes;
      for (let i = 0; i < fb.length; i++) out.push(fb[i]);
    }
    return out;
  }
  function _slotAssignedElements(slotEl, opts) {
    const nodes = _slotAssignedNodes(slotEl, opts);
    const out = [];
    for (let i = 0; i < nodes.length; i++) {
      if (nodes[i] && nodes[i].nodeType === 1) out.push(nodes[i]);
    }
    return out;
  }
  Element.prototype.assignedNodes = function(opts) { return _slotAssignedNodes(this, opts); };
  Element.prototype.assignedElements = function(opts) { return _slotAssignedElements(this, opts); };
  Object.defineProperty(Element.prototype, 'slot', {
    get() { return this.getAttribute('slot') || ''; },
    set(v) { this.setAttribute('slot', String(v)); },
    configurable: true
  });
  function _findAssignedSlot(node) {
    const p = node && node.parentNode;
    const sr = p && p.__brwsr_shadowRoot;
    if (!sr || sr.mode !== 'open') return null;
    const sname = (node.nodeType === 1) ? (node.getAttribute('slot') || '') : '';
    const slots = sr.querySelectorAll('slot');
    for (let i = 0; i < slots.length; i++) {
      if ((slots[i].getAttribute('name') || '') === sname) return slots[i];
    }
    return null;
  }
  Object.defineProperty(Element.prototype, 'assignedSlot', {
    get() { return _findAssignedSlot(this); },
    configurable: true
  });
  Object.defineProperty(Text.prototype, 'assignedSlot', {
    get() { return _findAssignedSlot(this); },
    configurable: true
  });
  class HTMLSlotElement extends HTMLElement {
    get name() { return this.getAttribute('name') || ''; }
    set name(v) { this.setAttribute('name', String(v)); }
    assignedNodes(opts) { return _slotAssignedNodes(this, opts); }
    assignedElements(opts) { return _slotAssignedElements(this, opts); }
  }
  G.HTMLSlotElement = HTMLSlotElement;

  Object.defineProperty(Element.prototype, 'shadowRoot', {
    get() {
      const sr = this.__brwsr_shadowRoot;
      return (sr && sr.mode === 'open') ? sr : null;
    },
    configurable: true
  });
  Element.prototype.attachShadow = function(init) {
    if (this.__brwsr_shadowRoot) return this.__brwsr_shadowRoot;
    const sr = (typeof G.__brwsr_attach_shadow === 'function')
      ? G.__brwsr_attach_shadow(this)
      : G.document.createDocumentFragment();
    if (!sr.host) sr.host = this;
    sr.mode = (init && init.mode === 'closed') ? 'closed' : 'open';
    sr.delegatesFocus = !!(init && init.delegatesFocus);
    let _adopted = [];
    const _syncShadowCss = () => {
      if (typeof G.__brwsr_set_shadow_css !== 'function') return;
      const texts = [];
      for (let i = 0; i < _adopted.length; i++) {
        const s = _adopted[i];
        const t = s ? (typeof s._getCssText === 'function' ? s._getCssText() : (s.disabled ? '' : (s._cssText || ''))) : '';
        if (t) texts.push(String(t));
      }
      G.__brwsr_set_shadow_css(sr, texts);
    };
    const _wrapAdopted = (arr) => {
      for (const m of ['push', 'pop', 'shift', 'unshift', 'splice']) {
        const orig = Array.prototype[m];
        Object.defineProperty(arr, m, {
          value: function() {
            const old = arr.slice();
            const r = orig.apply(this, arguments);
            for (const s of old) { if (s && s._owners) s._owners.delete(_syncShadowCss); }
            for (const s of arr) { if (s && s._owners) s._owners.add(_syncShadowCss); }
            _syncShadowCss();
            return r;
          },
          writable: true,
          configurable: true
        });
      }
      return arr;
    };
    _adopted = _wrapAdopted(_adopted);
    Object.defineProperty(sr, 'adoptedStyleSheets', {
      get() { return _adopted; },
      set(v) {
        for (const s of _adopted) { if (s && s._owners) s._owners.delete(_syncShadowCss); }
        _adopted = _wrapAdopted(Array.isArray(v) ? v.slice() : []);
        for (const s of _adopted) { if (s && s._owners) s._owners.add(_syncShadowCss); }
        _syncShadowCss();
      },
      configurable: true
    });
    sr.activeElement = null;
    sr.getElementById = function(id) {
      return sr.querySelector('[id="' + String(id).replace(/"/g, '\\"') + '"]');
    };
    this.__brwsr_shadowRoot = sr;
    return sr;
  };

  // --- CSSOM <link> / <style> sheet getter ---
  Object.defineProperty(Element.prototype, 'sheet', {
    get() {
      const tag = this.localName;
      const isStyle = tag === 'style';
      const isStylesheetLink = tag === 'link' &&
        String(this.rel || '').toLowerCase().split(/\s+/).indexOf('stylesheet') !== -1;
      if (!isStyle && !isStylesheetLink) return null;
      if (this.__brwsr_sheet) return this.__brwsr_sheet;
      const el = this;
      const rules = [];
      if (isStyle) {
        const initTxt = el.textContent || '';
        if (initTxt.trim()) rules.push({ cssText: initTxt });
      }
      const syncStyleNode = () => {
        if (!isStyle) return;
        const parts = [];
        for (let j = 0; j < rules.length; j++) {
          if (rules[j] && rules[j].cssText) parts.push(String(rules[j].cssText));
        }
        el.textContent = parts.join('\n');
      };
      const mediaObj = {
        get mediaText() { return el.media || ''; },
        set mediaText(v) { el.media = String(v || ''); },
        appendMedium() {},
        deleteMedium() {},
        toString() { return el.media || ''; }
      };
      const sheetObj = {
        cssRules: rules,
        rules: rules,
        get disabled() { return el.hasAttribute('disabled'); },
        set disabled(v) {
          if (v) el.setAttribute('disabled', '');
          else el.removeAttribute('disabled');
        },
        ownerNode: el,
        type: 'text/css',
        get href() { return isStylesheetLink ? (el.href || null) : null; },
        get title() { return el.getAttribute('title') || null; },
        media: mediaObj,
        insertRule(rule, index) {
          const i = (index === undefined) ? 0 : Math.max(0, Math.min(index | 0, rules.length));
          rules.splice(i, 0, _makeCssRule(rule, sheetObj, syncStyleNode));
          syncStyleNode();
          return i;
        },
        deleteRule(index) {
          const i = index | 0;
          if (i >= 0 && i < rules.length) {
            rules.splice(i, 1);
            syncStyleNode();
          }
        }
      };
      this.__brwsr_sheet = sheetObj;
      return sheetObj;
    },
    configurable: true
  });

  // --- Layout geometry getters ---
  function _elemWidth(el) {
    if (el && typeof G.__brwsr_layout_rect === 'function') {
      const r = G.__brwsr_layout_rect(el);
      if (r && r[2] > 0) return Math.round(r[2]);
    }
    const t = el && el.localName;
    if (t === 'html' || t === 'body') return G.innerWidth || _vw;
    if (t === 'canvas') {
      const a = el.getAttribute('width');
      if (a !== null && a !== '') { const n = Number(a); return isFinite(n) && n >= 0 ? (n | 0) : 300; }
      return 300;
    }
    return 0;
  }
  function _elemHeight(el) {
    if (el && typeof G.__brwsr_layout_rect === 'function') {
      const r = G.__brwsr_layout_rect(el);
      if (r && r[3] > 0) return Math.round(r[3]);
    }
    const t = el && el.localName;
    if (t === 'html' || t === 'body') return G.innerHeight || _vh;
    if (t === 'canvas') {
      const a = el.getAttribute('height');
      if (a !== null && a !== '') { const n = Number(a); return isFinite(n) && n >= 0 ? (n | 0) : 150; }
      return 150;
    }
    return 0;
  }
  for (const wProp of ['clientWidth', 'offsetWidth', 'scrollWidth']) {
    Object.defineProperty(Element.prototype, wProp, {
      get() { return _elemWidth(this); },
      configurable: true
    });
  }
  for (const hProp of ['clientHeight', 'offsetHeight', 'scrollHeight']) {
    Object.defineProperty(Element.prototype, hProp, {
      get() { return _elemHeight(this); },
      configurable: true
    });
  }
  for (const m of ['offsetTop', 'offsetLeft', 'clientTop', 'clientLeft', 'scrollTop', 'scrollLeft']) {
    Object.defineProperty(Element.prototype, m, { value: 0, writable: true, configurable: true });
  }
  Object.defineProperty(HTMLElement.prototype, 'offsetParent', { value: null, writable: true, configurable: true });

  // Canvas2D & OffscreenCanvas lazy-loaded on first access via kLazyCanvas2D
  HTMLElement.prototype.transferControlToOffscreen = function() {
    if (this.localName !== 'canvas') throw new G.DOMException('Not a canvas', 'InvalidStateError');
    if (this.__brwsr_transferred) throw new G.DOMException('Already transferred', 'InvalidStateError');
    this.__brwsr_transferred = true;
    const w = parseInt(this.getAttribute('width') || '300', 10) || 300;
    const h = parseInt(this.getAttribute('height') || '150', 10) || 150;
    const oc = Object.create(G.OffscreenCanvas.prototype);
    oc.__brwsr_node = this;
    oc._w = w;
    oc._h = h;
    return oc;
  };

  // --- W3C Web Animations API Level 1 ---
  class KeyframeEffect {
    constructor(target, keyframes, options) {
      this.target = target || null;
      this._keyframes = keyframes || null;
      this._timing = (typeof options === 'number') ? { duration: options } : (options || {});
    }
    getKeyframes() { return Array.isArray(this._keyframes) ? this._keyframes : []; }
    getTiming() { return Object.assign({ duration: 0, delay: 0, iterations: 1, fill: 'auto', easing: 'linear' }, this._timing); }
    getComputedTiming() { return Object.assign(this.getTiming(), { progress: 1, currentIteration: 0 }); }
  }
  class Animation extends G.EventTarget {
    constructor(effect, timeline) {
      super();
      this.effect = effect || null;
      this.timeline = timeline || null;
      this.id = '';
      this.playState = 'finished';
      this.playbackRate = 1;
      this.startTime = 0;
      this.currentTime = 0;
      this.onfinish = null;
      this.oncancel = null;
      this.finished = Promise.resolve(this);
      this.ready = Promise.resolve(this);
    }
    play() { this.playState = 'running'; }
    pause() { this.playState = 'paused'; }
    finish() {
      this.playState = 'finished';
      const ev = new G.Event('finish');
      if (typeof this.onfinish === 'function') this.onfinish(ev);
      this.dispatchEvent(ev);
    }
    cancel() {
      this.playState = 'idle';
      const ev = new G.Event('cancel');
      if (typeof this.oncancel === 'function') this.oncancel(ev);
      this.dispatchEvent(ev);
    }
    reverse() { this.playbackRate = -this.playbackRate; }
    commitStyles() {}
    persist() {}
  }
  G.KeyframeEffect = KeyframeEffect;
  G.Animation = Animation;
  Element.prototype.animate = function(keyframes, options) {
    const anim = new Animation(new KeyframeEffect(this, keyframes, options), null);
    Promise.resolve().then(() => anim.finish());
    return anim;
  };
  Element.prototype.getAnimations = function() { return []; };
  Document.prototype.getAnimations = function() { return []; };

  // WebGL 1.0 & 2.0 lazy-loaded on first access via kLazyWebGL
  HTMLElement.prototype.getContext = function(type, attrs) {
    if (this.localName !== 'canvas') return null;
    const t = String(type || '').toLowerCase();
    if (t === '2d') {
      if (this.__brwsr_ctx_type && this.__brwsr_ctx_type !== '2d') return null;
      if (!this.__brwsr_ctx2d) {
        this.__brwsr_ctx2d = new G.CanvasRenderingContext2D(this);
        this.__brwsr_ctx_type = '2d';
      }
      return this.__brwsr_ctx2d;
    }
    if (t === 'webgl2') {
      if (this.__brwsr_ctx_type && this.__brwsr_ctx_type !== 'webgl2') return null;
      if (this.__brwsr_ctxgl) return this.__brwsr_ctxgl;
      if (typeof G.__brwsr_webgl_op !== 'function' || !G.__brwsr_webgl_op(this, 'init', true)) return null;
      this.__brwsr_ctxgl = new G.WebGL2RenderingContext(this, attrs, this);
      this.__brwsr_ctx_type = 'webgl2';
      return this.__brwsr_ctxgl;
    }
    if (t === 'webgl' || t === 'experimental-webgl') {
      if (this.__brwsr_ctx_type && this.__brwsr_ctx_type !== 'webgl') return null;
      if (this.__brwsr_ctxgl) return this.__brwsr_ctxgl;
      if (typeof G.__brwsr_webgl_op !== 'function' || !G.__brwsr_webgl_op(this, 'init', false)) return null;
      this.__brwsr_ctxgl = new G.WebGLRenderingContext(this, attrs, this);
      this.__brwsr_ctx_type = 'webgl';
      return this.__brwsr_ctxgl;
    }
    return null;
  };
  HTMLElement.prototype.toDataURL = function() {
    if (this.localName === 'canvas' && typeof G.__brwsr_canvas_op === 'function') {
      const u = G.__brwsr_canvas_op(this, 'toDataURL');
      if (typeof u === 'string') return u;
    }
    return 'data:image/png;base64,';
  };
  Object.defineProperty(HTMLElement.prototype, 'width', {
    get() {
      const a = this.getAttribute('width');
      if (a !== null && a !== '') { const n = Number(a); return isFinite(n) && n >= 0 ? (n | 0) : 0; }
      if (this.localName === 'img') return this.naturalWidth || 0;
      return this.localName === 'canvas' ? 300 : 0;
    },
    set(v) { this.setAttribute('width', String(Math.max(0, v | 0))); },
    configurable: true
  });
  Object.defineProperty(HTMLElement.prototype, 'height', {
    get() {
      const a = this.getAttribute('height');
      if (a !== null && a !== '') { const n = Number(a); return isFinite(n) && n >= 0 ? (n | 0) : 0; }
      if (this.localName === 'img') return this.naturalHeight || 0;
      return this.localName === 'canvas' ? 150 : 0;
    },
    set(v) { this.setAttribute('height', String(Math.max(0, v | 0))); },
    configurable: true
  });

  HTMLElement.prototype.focus = function() {
    if (typeof G.__brwsr_focus === 'function') G.__brwsr_focus(this);
  };
  HTMLElement.prototype.blur = function() {
    if (typeof G.__brwsr_blur === 'function') G.__brwsr_blur(this);
  };
  HTMLElement.prototype.click = function() {
    this.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true }));
  };

  // --- HTML Popover API (WHATWG HTML §6.12) ---
  function _isAncestorPopover(candidate, el, invoker) {
    for (let cur = el ? el.parentNode : null; cur; cur = cur.parentNode) {
      if (cur === candidate) return true;
    }
    for (let cur = invoker || null; cur; cur = cur.parentNode) {
      if (cur === candidate) return true;
    }
    return false;
  }
  function _hideAutoPopoversExcept(keepEl, invoker) {
    for (let i = _openPopovers.length - 1; i >= 0; i--) {
      const pop = _openPopovers[i];
      if (!pop || pop === keepEl) continue;
      if (pop.popover !== 'auto') continue;
      if (keepEl && _isAncestorPopover(pop, keepEl, invoker)) continue;
      pop.hidePopover();
    }
  }
  Object.defineProperty(HTMLElement.prototype, 'popover', {
    get() {
      if (!this.hasAttribute('popover')) return null;
      const v = String(this.getAttribute('popover') || '').toLowerCase();
      if (v === '' || v === 'auto') return 'auto';
      return 'manual';
    },
    set(v) {
      if (v === null) {
        if (this.__brwsr_popover_open) this.hidePopover();
        this.removeAttribute('popover');
      } else {
        this.setAttribute('popover', String(v));
      }
    },
    configurable: true
  });
  HTMLElement.prototype.showPopover = function(opts) {
    const mode = this.popover;
    if (mode === null) {
      throw new G.DOMException("Failed to execute 'showPopover' on 'HTMLElement': Not supported on elements that are not popovers.", 'NotSupportedError');
    }
    if (!this.isConnected) {
      throw new G.DOMException("Failed to execute 'showPopover' on 'HTMLElement': Cannot show a disconnected popover.", 'InvalidStateError');
    }
    if (this.__brwsr_popover_open) return;
    const invoker = (opts && typeof opts === 'object' && opts.source) ? opts.source : null;
    const bt = new ToggleEvent('beforetoggle', { bubbles: false, cancelable: true, oldState: 'closed', newState: 'open' });
    this.dispatchEvent(bt);
    if (bt.defaultPrevented) return;
    if (mode === 'auto') _hideAutoPopoversExcept(this, invoker);
    this.__brwsr_popover_open = true;
    this.__brwsr_popover_invoker = invoker;
    const idx = _openPopovers.indexOf(this);
    if (idx >= 0) _openPopovers.splice(idx, 1);
    _openPopovers.push(this);
    _applyTopLayerStyle(this, 2147483646);
    _syncTopLayerFlag();
    this.dispatchEvent(new ToggleEvent('toggle', { bubbles: false, cancelable: false, oldState: 'closed', newState: 'open' }));
  };
  HTMLElement.prototype.hidePopover = function() {
    if (this.popover === null) {
      throw new G.DOMException("Failed to execute 'hidePopover' on 'HTMLElement': Not supported on elements that are not popovers.", 'NotSupportedError');
    }
    if (!this.__brwsr_popover_open) return;
    const bt = new ToggleEvent('beforetoggle', { bubbles: false, cancelable: false, oldState: 'open', newState: 'closed' });
    this.dispatchEvent(bt);
    this.__brwsr_popover_open = false;
    this.__brwsr_popover_invoker = null;
    const idx = _openPopovers.indexOf(this);
    if (idx >= 0) _openPopovers.splice(idx, 1);
    _restoreTopLayerStyle(this);
    _syncTopLayerFlag();
    this.dispatchEvent(new ToggleEvent('toggle', { bubbles: false, cancelable: false, oldState: 'open', newState: 'closed' }));
  };
  HTMLElement.prototype.togglePopover = function(force) {
    if (this.popover === null) {
      throw new G.DOMException("Failed to execute 'togglePopover' on 'HTMLElement': Not supported on elements that are not popovers.", 'NotSupportedError');
    }
    let forceVal = force;
    let source = null;
    if (force && typeof force === 'object') {
      forceVal = force.force;
      source = force.source || null;
    }
    const wantOpen = (forceVal === undefined) ? !this.__brwsr_popover_open : Boolean(forceVal);
    if (wantOpen) {
      if (!this.__brwsr_popover_open) this.showPopover(source ? { source } : undefined);
    } else {
      if (this.__brwsr_popover_open) this.hidePopover();
    }
    return !!this.__brwsr_popover_open;
  };
  G.__brwsr_on_click_default = function(target) {
    if (!target || target.nodeType !== 1) return;
    // Check popovertarget invoker walking up from click target
    let invoker = null;
    for (let cur = target; cur && cur.nodeType === 1; cur = cur.parentNode) {
      if ((cur.localName === 'button' || cur.localName === 'input') &&
          !cur.disabled && (cur.hasAttribute('popovertarget') || cur._popoverTargetEl)) {
        invoker = cur;
        break;
      }
    }
    if (invoker) {
      const pop = invoker.popoverTargetElement;
      if (pop && pop.popover !== null) {
        const action = invoker.popoverTargetAction;
        if (action === 'show') pop.showPopover({ source: invoker });
        else if (action === 'hide') pop.hidePopover();
        else pop.togglePopover({ source: invoker });
        return;
      }
    }
    // Light-dismiss open auto popovers if click is outside them
    if (_openPopovers.length > 0) {
      for (let i = _openPopovers.length - 1; i >= 0; i--) {
        const pop = _openPopovers[i];
        if (!pop || pop.popover !== 'auto') continue;
        let inside = false;
        for (let cur = target; cur; cur = cur.parentNode) {
          if (cur === pop) { inside = true; break; }
        }
        if (!inside) pop.hidePopover();
      }
    }
  };
  G.__brwsr_on_escape_default = function() {
    for (let i = _openPopovers.length - 1; i >= 0; i--) {
      const pop = _openPopovers[i];
      if (pop && pop.popover === 'auto') {
        pop.hidePopover();
        return;
      }
    }
    if (_modalDialogs.length > 0) {
      const topDlg = _modalDialogs[_modalDialogs.length - 1];
      if (topDlg && topDlg.open) topDlg.requestClose();
    }
  };

  // --- contentEditable, isContentEditable & draggable (HTML §6.6, §6.11) ---
  Object.defineProperty(HTMLElement.prototype, 'contentEditable', {
    get() {
      if (!this.hasAttribute('contenteditable')) return 'inherit';
      const v = String(this.getAttribute('contenteditable') || '').toLowerCase();
      if (v === '' || v === 'true') return 'true';
      if (v === 'false') return 'false';
      if (v === 'plaintext-only') return 'plaintext-only';
      return 'inherit';
    },
    set(v) {
      const s = String(v).toLowerCase();
      if (s === '' || s === 'true') this.setAttribute('contenteditable', 'true');
      else if (s === 'false') this.setAttribute('contenteditable', 'false');
      else if (s === 'plaintext-only') this.setAttribute('contenteditable', 'plaintext-only');
      else if (s === 'inherit') this.removeAttribute('contenteditable');
      else throw new G.DOMException("The value provided ('" + v + "') is not one of 'true', 'false', 'plaintext-only', or 'inherit'.", 'SyntaxError');
    },
    configurable: true
  });
  Object.defineProperty(HTMLElement.prototype, 'isContentEditable', {
    get() {
      if (G.document && G.document.designMode === 'on') return true;
      for (let cur = this; cur && cur.nodeType === 1; cur = cur.parentNode) {
        const ce = cur.contentEditable;
        if (ce === 'true' || ce === 'plaintext-only') return true;
        if (ce === 'false') return false;
      }
      return false;
    },
    configurable: true
  });
  Object.defineProperty(HTMLElement.prototype, 'draggable', {
    get() {
      if (this.hasAttribute('draggable')) {
        const v = String(this.getAttribute('draggable') || '').toLowerCase();
        if (v === 'true') return true;
        if (v === 'false') return false;
      }
      return (this.localName === 'img') || (this.localName === 'a' && this.hasAttribute('href'));
    },
    set(v) { this.setAttribute('draggable', v ? 'true' : 'false'); },
    configurable: true
  });

  // --- Fullscreen API (W3C Fullscreen Living Standard) ---
  Element.prototype.requestFullscreen = function() {
    if (!this.isConnected) {
      return Promise.reject(new TypeError('Fullscreen request failed: element is not connected.'));
    }
    if (_fullscreenEl === this) return Promise.resolve();
    const ok = (typeof G.__brwsr_fullscreen === 'function') ? !!G.__brwsr_fullscreen(this, true) : true;
    if (!ok) {
      this.dispatchEvent(new G.Event('fullscreenerror', { bubbles: true, cancelable: false }));
      return Promise.reject(new TypeError('Fullscreen request denied.'));
    }
    _fullscreenEl = this;
    this.dispatchEvent(new G.Event('fullscreenchange', { bubbles: true, cancelable: false }));
    return Promise.resolve();
  };
  Element.prototype.webkitRequestFullscreen = Element.prototype.requestFullscreen;
  HTMLElement.prototype.insertRow = function(index) {
    const tr = G.document ? G.document.createElement('tr') : null;
    if (!tr) return null;
    const parent = (this.localName === 'table') ? (this.querySelector('tbody') || this) : this;
    const rows = Array.from(parent.children || []).filter(c => c.localName === 'tr');
    const idx = (index === undefined || index === -1 || index >= rows.length) ? rows.length : Math.max(0, index | 0);
    if (idx < rows.length) parent.insertBefore(tr, rows[idx]);
    else parent.appendChild(tr);
    return tr;
  };
  HTMLElement.prototype.insertCell = function(index) {
    const td = G.document ? G.document.createElement('td') : null;
    if (!td) return null;
    const cells = Array.from(this.children || []).filter(c => c.localName === 'td' || c.localName === 'th');
    const idx = (index === undefined || index === -1 || index >= cells.length) ? cells.length : Math.max(0, index | 0);
    if (idx < cells.length) this.insertBefore(td, cells[idx]);
    else this.appendChild(td);
    return td;
  };

  G.Node = Node; G.Element = Element; G.HTMLElement = HTMLElement;
  G.HTMLScriptElement = HTMLScriptElement; G.HTMLDivElement = HTMLDivElement;
  G.HTMLSpanElement = HTMLSpanElement; G.HTMLAnchorElement = HTMLAnchorElement;
  G.HTMLBaseElement = HTMLBaseElement;
  G.HTMLInputElement = HTMLInputElement; G.HTMLButtonElement = HTMLButtonElement;
  G.HTMLDialogElement = HTMLDialogElement;
  G.HTMLImageElement = HTMLImageElement; G.HTMLFormElement = HTMLFormElement;
  G.HTMLTemplateElement = HTMLTemplateElement; G.HTMLStyleElement = HTMLStyleElement;
  G.HTMLLinkElement = HTMLLinkElement; G.HTMLIFrameElement = HTMLIFrameElement;
  G.HTMLCanvasElement = HTMLCanvasElement; G.HTMLMetaElement = HTMLMetaElement;
  G.HTMLHeadElement = HTMLHeadElement; G.HTMLBodyElement = HTMLBodyElement;
  G.HTMLHtmlElement = HTMLHtmlElement; G.HTMLSelectElement = HTMLSelectElement;
  G.HTMLOptionElement = HTMLOptionElement; G.HTMLTextAreaElement = HTMLTextAreaElement;
  G.HTMLMediaElement = HTMLMediaElement; G.HTMLVideoElement = HTMLVideoElement;
  G.HTMLAudioElement = HTMLAudioElement; G.SVGElement = SVGElement;
  G.SVGSVGElement = SVGSVGElement; G.CharacterData = CharacterData; G.Attr = Attr;
  G.Text = Text; G.CDATASection = CDATASection; G.ProcessingInstruction = ProcessingInstruction;
  G.Comment = Comment; G.DocumentType = DocumentType; G.DocumentFragment = DocumentFragment;
  G.ShadowRoot = ShadowRoot;
  G.Document = Document; G.HTMLDocument = HTMLDocument; G.XMLDocument = XMLDocument; G.Window = Window;
  G.History = History; G.Location = Location; G.Navigator = Navigator;
  G.Screen = Screen;
  G.NodeList = NodeList; G.HTMLCollection = HTMLCollection;
  G.HTMLFormControlsCollection = HTMLFormControlsCollection; G.RadioNodeList = RadioNodeList;
  G.DOMTokenList = DOMTokenList; G.DOMStringMap = DOMStringMap; G.NamedNodeMap = NamedNodeMap; G.StyleSheetList = StyleSheetList;
  G.CSSStyleDeclaration = CSSStyleDeclaration;
  G.DOMRectReadOnly = DOMRectReadOnly; G.DOMRect = DOMRect;

  // --- W3C Geometry Interfaces Level 1 (DOMPoint, DOMMatrix, DOMQuad) & CSSOM Rules ---
  class DOMPointReadOnly {
    constructor(x, y, z, w) {
      this.x = x !== undefined ? +x : 0; this.y = y !== undefined ? +y : 0;
      this.z = z !== undefined ? +z : 0; this.w = w !== undefined ? +w : 1;
    }
    static fromPoint(o) { return new this(o && o.x, o && o.y, o && o.z, o && o.w); }
    toJSON() { return { x: this.x, y: this.y, z: this.z, w: this.w }; }
  }
  class DOMPoint extends DOMPointReadOnly {}
  class DOMMatrixReadOnly {
    constructor(init) {
      this.a = this.m11 = 1; this.b = this.m12 = 0; this.m13 = 0; this.m14 = 0;
      this.c = this.m21 = 0; this.d = this.m22 = 1; this.m23 = 0; this.m24 = 0;
      this.m31 = 0; this.m32 = 0; this.m33 = 1; this.m34 = 0;
      this.e = this.m41 = 0; this.f = this.m42 = 0; this.m43 = 0; this.m44 = 1;
      this.is2D = true;
      if (Array.isArray(init) && init.length >= 6) {
        this.a = this.m11 = +init[0]; this.b = this.m12 = +init[1];
        this.c = this.m21 = +init[2]; this.d = this.m22 = +init[3];
        this.e = this.m41 = +init[4]; this.f = this.m42 = +init[5];
      }
    }
    get isIdentity() { return this.a === 1 && this.b === 0 && this.c === 0 && this.d === 1 && this.e === 0 && this.f === 0; }
    translate(tx, ty) {
      const x = +tx || 0, y = +ty || 0;
      return new DOMMatrix([this.a, this.b, this.c, this.d, this.a * x + this.c * y + this.e, this.b * x + this.d * y + this.f]);
    }
    scale(sx, sy) {
      const s1 = sx !== undefined ? +sx : 1, s2 = sy !== undefined ? +sy : s1;
      return new DOMMatrix([this.a * s1, this.b * s1, this.c * s2, this.d * s2, this.e, this.f]);
    }
    rotate(deg) {
      const rad = (+deg || 0) * Math.PI / 180;
      const cs = Math.cos(rad), sn = Math.sin(rad);
      return this.multiply({ a: cs, b: sn, c: -sn, d: cs, e: 0, f: 0 });
    }
    multiply(other) {
      const o = other || {};
      const oa = o.a !== undefined ? +o.a : 1, ob = +o.b || 0;
      const oc = +o.c || 0, od = o.d !== undefined ? +o.d : 1;
      const oe = +o.e || 0, of_ = +o.f || 0;
      return new DOMMatrix([
        this.a * oa + this.c * ob, this.b * oa + this.d * ob,
        this.a * oc + this.c * od, this.b * oc + this.d * od,
        this.a * oe + this.c * of_ + this.e, this.b * oe + this.d * of_ + this.f
      ]);
    }
    inverse() {
      const det = this.a * this.d - this.b * this.c;
      if (!det || !isFinite(det)) return new DOMMatrix([NaN, NaN, NaN, NaN, NaN, NaN]);
      return new DOMMatrix([
        this.d / det, -this.b / det, -this.c / det, this.a / det,
        (this.c * this.f - this.d * this.e) / det, (this.b * this.e - this.a * this.f) / det
      ]);
    }
    transformPoint(pt) { const p = pt || {}; const x = +p.x||0, y = +p.y||0; return new DOMPoint(this.a*x + this.c*y + this.e, this.b*x + this.d*y + this.f, +p.z||0, p.w !== undefined ? +p.w : 1); }
    toFloat32Array() { return new Float32Array([this.m11,this.m12,this.m13,this.m14,this.m21,this.m22,this.m23,this.m24,this.m31,this.m32,this.m33,this.m34,this.m41,this.m42,this.m43,this.m44]); }
    toFloat64Array() { return new Float64Array([this.m11,this.m12,this.m13,this.m14,this.m21,this.m22,this.m23,this.m24,this.m31,this.m32,this.m33,this.m34,this.m41,this.m42,this.m43,this.m44]); }
  }
  class DOMMatrix extends DOMMatrixReadOnly {}
  class DOMQuad {
    constructor(p1, p2, p3, p4) {
      this.p1 = DOMPoint.fromPoint(p1); this.p2 = DOMPoint.fromPoint(p2);
      this.p3 = DOMPoint.fromPoint(p3); this.p4 = DOMPoint.fromPoint(p4);
    }
    getBounds() { return new DOMRect(this.p1.x, this.p1.y, Math.abs(this.p2.x - this.p1.x), Math.abs(this.p4.y - this.p1.y)); }
  }
  G.DOMPointReadOnly = DOMPointReadOnly; G.DOMPoint = DOMPoint;
  G.DOMMatrixReadOnly = DOMMatrixReadOnly; G.DOMMatrix = DOMMatrix; G.WebKitCSSMatrix = DOMMatrix;
  G.DOMQuad = DOMQuad;

  class CSSRule { constructor() { this.cssText = ''; this.parentRule = null; this.parentStyleSheet = null; this.type = 0; } }
  CSSRule.STYLE_RULE = 1; CSSRule.IMPORT_RULE = 3; CSSRule.MEDIA_RULE = 4; CSSRule.FONT_FACE_RULE = 5;
  CSSRule.KEYFRAMES_RULE = 7; CSSRule.KEYFRAME_RULE = 8; CSSRule.SUPPORTS_RULE = 12;
  class CSSStyleRule extends CSSRule { constructor() { super(); this.type = 1; this.selectorText = ''; this.style = new CSSStyleDeclaration(); } }
  class CSSGroupingRule extends CSSRule { constructor() { super(); this.cssRules = []; } insertRule(r, i) { this.cssRules.splice(i|0, 0, r); return i|0; } deleteRule(i) { this.cssRules.splice(i|0, 1); } }
  class CSSConditionRule extends CSSGroupingRule { constructor() { super(); this.conditionText = ''; } }
  class CSSMediaRule extends CSSConditionRule { constructor() { super(); this.type = 4; this.media = []; } }
  class CSSSupportsRule extends CSSConditionRule { constructor() { super(); this.type = 12; } }
  class CSSKeyframesRule extends CSSRule { constructor() { super(); this.type = 7; this.name = ''; this.cssRules = []; } }
  class CSSKeyframeRule extends CSSRule { constructor() { super(); this.type = 8; this.keyText = ''; this.style = new CSSStyleDeclaration(); } }
  G.CSSRule = CSSRule; G.CSSStyleRule = CSSStyleRule; G.CSSGroupingRule = CSSGroupingRule;
  G.CSSConditionRule = CSSConditionRule; G.CSSMediaRule = CSSMediaRule; G.CSSSupportsRule = CSSSupportsRule;
  G.CSSKeyframesRule = CSSKeyframesRule; G.CSSKeyframeRule = CSSKeyframeRule;

  // Standard HTML/SVG element interface subclasses
  for (const nm of ['HTMLUnknownElement','HTMLSlotElement','HTMLUListElement','HTMLOListElement',
    'HTMLLIElement','HTMLParagraphElement','HTMLHeadingElement','HTMLTableElement','HTMLTableRowElement',
    'HTMLTableCellElement','HTMLTableSectionElement','HTMLPreElement','HTMLBRElement','HTMLHRElement',
    'HTMLLabelElement','HTMLFieldSetElement','HTMLDetailsElement','HTMLSourceElement',
    'HTMLTrackElement','HTMLPictureElement','HTMLAreaElement','HTMLMapElement','HTMLProgressElement',
    'HTMLMeterElement','HTMLOutputElement','HTMLDListElement','HTMLModElement','HTMLQuoteElement',
    'HTMLTimeElement','HTMLDataElement','HTMLDataListElement','HTMLOptGroupElement','HTMLTitleElement',
    'HTMLBaseElement','HTMLObjectElement','HTMLEmbedElement','HTMLMenuElement']) {
    if (!G[nm]) G[nm] = class extends HTMLElement {};
  }
  for (const nm of ['SVGPathElement','SVGGElement','SVGRectElement','SVGCircleElement','SVGLineElement',
    'SVGPolygonElement','SVGPolylineElement','SVGTextElement','SVGUseElement','SVGDefsElement',
    'SVGClipPathElement','SVGLinearGradientElement','SVGRadialGradientElement','SVGStopElement',
    'SVGImageElement','SVGSymbolElement','SVGMaskElement','SVGFilterElement','SVGForeignObjectElement']) {
    if (!G[nm]) G[nm] = class extends SVGElement {};
  }
  // Service Workers & Cache Storage lazy-loaded on first access via kLazyServiceWorker

  // --- W3C DOM Range, StaticRange & Selection ---
  function _nodeLength(n) {
    if (!n) return 0;
    if (n.nodeType === 3 || n.nodeType === 8 || n.nodeType === 7) return (n.nodeValue || '').length;
    return (n.childNodes && n.childNodes.length) || 0;
  }
  function _nodeIndex(n) {
    if (!n || !n.parentNode) return -1;
    return Array.prototype.indexOf.call(n.parentNode.childNodes || [], n);
  }
  function _ancestors(n) {
    const out = [];
    for (let cur = n; cur; cur = cur.parentNode) out.push(cur);
    return out;
  }
  function _comparePoints(cA, oA, cB, oB) {
    if (cA === cB) return oA < oB ? -1 : (oA > oB ? 1 : 0);
    if (!cA || !cB) return 0;
    const ancA = _ancestors(cA), ancB = _ancestors(cB);
    const idxAinB = ancB.indexOf(cA);
    if (idxAinB > 0) {
      const child = ancB[idxAinB - 1];
      const ci = _nodeIndex(child);
      return oA <= ci ? -1 : 1;
    }
    const idxBinA = ancA.indexOf(cB);
    if (idxBinA > 0) {
      const child = ancA[idxBinA - 1];
      const ci = _nodeIndex(child);
      return ci < oB ? -1 : 1;
    }
    let i = ancA.length - 1, j = ancB.length - 1;
    while (i >= 0 && j >= 0 && ancA[i] === ancB[j]) { i--; j--; }
    if (i < 0 || j < 0) return 0;
    return _nodeIndex(ancA[i]) < _nodeIndex(ancB[j]) ? -1 : 1;
  }
  function _nextTreeNode(node, root) {
    if (!node) return null;
    if (node.firstChild) return node.firstChild;
    let cur = node;
    while (cur && cur !== root) {
      if (cur.nextSibling) return cur.nextSibling;
      cur = cur.parentNode;
    }
    return null;
  }
  class AbstractRange {
    constructor(sc, so, ec, eo) {
      this.startContainer = sc || G.document || null;
      this.startOffset = so | 0;
      this.endContainer = ec || this.startContainer;
      this.endOffset = eo | 0;
    }
    get collapsed() { return this.startContainer === this.endContainer && this.startOffset === this.endOffset; }
  }
  class StaticRange extends AbstractRange {
    constructor(init) {
      const o = init || {};
      super(o.startContainer, o.startOffset, o.endContainer, o.endOffset);
    }
  }
  class Range extends AbstractRange {
    constructor() { super(G.document || null, 0, G.document || null, 0); }
    get commonAncestorContainer() {
      const a = this.startContainer, b = this.endContainer;
      if (!a) return b || G.document || null;
      if (!b || a === b) return a;
      const ancA = new Set(_ancestors(a));
      for (let cur = b; cur; cur = cur.parentNode) {
        if (ancA.has(cur)) return cur;
      }
      return a;
    }
    setStart(node, offset) {
      this.startContainer = node;
      this.startOffset = Math.max(0, Math.min(offset | 0, _nodeLength(node)));
      if (!this.endContainer || _comparePoints(this.startContainer, this.startOffset, this.endContainer, this.endOffset) > 0) {
        this.endContainer = this.startContainer;
        this.endOffset = this.startOffset;
      }
    }
    setEnd(node, offset) {
      this.endContainer = node;
      this.endOffset = Math.max(0, Math.min(offset | 0, _nodeLength(node)));
      if (!this.startContainer || _comparePoints(this.startContainer, this.startOffset, this.endContainer, this.endOffset) > 0) {
        this.startContainer = this.endContainer;
        this.startOffset = this.endOffset;
      }
    }
    setStartBefore(node) {
      if (!node || !node.parentNode) return;
      this.setStart(node.parentNode, Math.max(0, _nodeIndex(node)));
    }
    setStartAfter(node) {
      if (!node || !node.parentNode) return;
      this.setStart(node.parentNode, Math.max(0, _nodeIndex(node) + 1));
    }
    setEndBefore(node) {
      if (!node || !node.parentNode) return;
      this.setEnd(node.parentNode, Math.max(0, _nodeIndex(node)));
    }
    setEndAfter(node) {
      if (!node || !node.parentNode) return;
      this.setEnd(node.parentNode, Math.max(0, _nodeIndex(node) + 1));
    }
    collapse(toStart) {
      if (toStart) { this.endContainer = this.startContainer; this.endOffset = this.startOffset; }
      else { this.startContainer = this.endContainer; this.startOffset = this.endOffset; }
    }
    selectNode(node) {
      if (!node || !node.parentNode) return;
      const idx = Math.max(0, _nodeIndex(node));
      this.startContainer = node.parentNode; this.startOffset = idx;
      this.endContainer = node.parentNode; this.endOffset = idx + 1;
    }
    selectNodeContents(node) {
      if (!node) return;
      this.startContainer = node; this.startOffset = 0;
      this.endContainer = node; this.endOffset = _nodeLength(node);
    }
    compareBoundaryPoints(how, sourceRange) {
      if (!sourceRange) return 0;
      if (how === Range.START_TO_START) return _comparePoints(this.startContainer, this.startOffset, sourceRange.startContainer, sourceRange.startOffset);
      if (how === Range.START_TO_END) return _comparePoints(this.endContainer, this.endOffset, sourceRange.startContainer, sourceRange.startOffset);
      if (how === Range.END_TO_END) return _comparePoints(this.endContainer, this.endOffset, sourceRange.endContainer, sourceRange.endOffset);
      if (how === Range.END_TO_START) return _comparePoints(this.startContainer, this.startOffset, sourceRange.endContainer, sourceRange.endOffset);
      return 0;
    }
    isPointInRange(node, offset) {
      return _comparePoints(node, offset | 0, this.startContainer, this.startOffset) >= 0 &&
             _comparePoints(node, offset | 0, this.endContainer, this.endOffset) <= 0;
    }
    comparePoint(node, offset) {
      if (_comparePoints(node, offset | 0, this.startContainer, this.startOffset) < 0) return -1;
      if (_comparePoints(node, offset | 0, this.endContainer, this.endOffset) > 0) return 1;
      return 0;
    }
    intersectsNode(node) {
      if (!node || !node.parentNode) return false;
      const idx = _nodeIndex(node);
      return _comparePoints(node.parentNode, idx, this.endContainer, this.endOffset) < 0 &&
             _comparePoints(node.parentNode, idx + 1, this.startContainer, this.startOffset) > 0;
    }
    _isContained(node) {
      if (!node || !node.parentNode) return false;
      const idx = _nodeIndex(node);
      return _comparePoints(node.parentNode, idx, this.startContainer, this.startOffset) >= 0 &&
             _comparePoints(node.parentNode, idx + 1, this.endContainer, this.endOffset) <= 0;
    }
    _extractOrClone(doExtract, doDelete) {
      const frag = doDelete ? null : (G.document ? G.document.createDocumentFragment() : null);
      const sc = this.startContainer, so = this.startOffset;
      const ec = this.endContainer, eo = this.endOffset;
      if (!sc || !ec || this.collapsed) return frag;
      // Same node fast-paths
      if (sc === ec) {
        if (sc.nodeType === 3 || sc.nodeType === 8) {
          const txt = sc.nodeValue || '';
          const sub = txt.slice(so, eo);
          if (frag && G.document) frag.appendChild(sc.nodeType === 3 ? G.document.createTextNode(sub) : G.document.createComment(sub));
          if (doExtract || doDelete) {
            sc.nodeValue = txt.slice(0, so) + txt.slice(eo);
            this.collapse(true);
          }
          return frag;
        }
        const kids = Array.prototype.slice.call(sc.childNodes || [], so, eo);
        for (const ch of kids) {
          if (doDelete) { if (sc.removeChild) sc.removeChild(ch); }
          else if (doExtract) { if (frag) frag.appendChild(ch); }
          else { if (frag && ch.cloneNode) frag.appendChild(ch.cloneNode(true)); }
        }
        if (doExtract || doDelete) this.collapse(true);
        return frag;
      }
      // Cross-container: walk common ancestor's children
      const ca = this.commonAncestorContainer;
      if (!ca) return frag;
      const ancS = _ancestors(sc), ancE = _ancestors(ec);
      const isAncS = (n) => ancS.indexOf(n) >= 0;
      const isAncE = (n) => ancE.indexOf(n) >= 0;
      const firstPartial = (sc !== ca) ? ancS[ancS.indexOf(ca) - 1] : null;
      const lastPartial = (ec !== ca) ? ancE[ancE.indexOf(ca) - 1] : null;
      let newSc = ca, newSo = 0;
      if (firstPartial) {
        newSc = ca; newSo = _nodeIndex(firstPartial) + 1;
      } else {
        newSc = sc; newSo = so;
      }
      const processPartialStart = (node, targetParent) => {
        if (node === sc) {
          if (sc.nodeType === 3 || sc.nodeType === 8) {
            const txt = sc.nodeValue || '';
            const sub = txt.slice(so);
            if (targetParent && G.document) targetParent.appendChild(sc.nodeType === 3 ? G.document.createTextNode(sub) : G.document.createComment(sub));
            if (doExtract || doDelete) sc.nodeValue = txt.slice(0, so);
            return;
          }
          const kids = Array.prototype.slice.call(sc.childNodes || [], so);
          for (const ch of kids) {
            if (doDelete) { if (sc.removeChild) sc.removeChild(ch); }
            else if (doExtract) { if (targetParent) targetParent.appendChild(ch); }
            else if (targetParent && ch.cloneNode) targetParent.appendChild(ch.cloneNode(true));
          }
          return;
        }
        const clone = targetParent && node.cloneNode ? node.cloneNode(false) : null;
        if (clone && targetParent) targetParent.appendChild(clone);
        const kids = Array.prototype.slice.call(node.childNodes || []);
        let seenStart = false;
        for (const ch of kids) {
          if (isAncS(ch)) {
            seenStart = true;
            processPartialStart(ch, clone);
          } else if (seenStart) {
            if (doDelete) { if (node.removeChild) node.removeChild(ch); }
            else if (doExtract) { if (clone) clone.appendChild(ch); }
            else if (clone && ch.cloneNode) clone.appendChild(ch.cloneNode(true));
          }
        }
      };
      const processPartialEnd = (node, targetParent) => {
        if (node === ec) {
          if (ec.nodeType === 3 || ec.nodeType === 8) {
            const txt = ec.nodeValue || '';
            const sub = txt.slice(0, eo);
            if (targetParent && G.document) targetParent.appendChild(ec.nodeType === 3 ? G.document.createTextNode(sub) : G.document.createComment(sub));
            if (doExtract || doDelete) ec.nodeValue = txt.slice(eo);
            return;
          }
          const kids = Array.prototype.slice.call(ec.childNodes || [], 0, eo);
          for (const ch of kids) {
            if (doDelete) { if (ec.removeChild) ec.removeChild(ch); }
            else if (doExtract) { if (targetParent) targetParent.appendChild(ch); }
            else if (targetParent && ch.cloneNode) targetParent.appendChild(ch.cloneNode(true));
          }
          return;
        }
        const clone = targetParent && node.cloneNode ? node.cloneNode(false) : null;
        if (clone && targetParent) targetParent.appendChild(clone);
        const kids = Array.prototype.slice.call(node.childNodes || []);
        for (const ch of kids) {
          if (isAncE(ch)) {
            processPartialEnd(ch, clone);
            break;
          } else {
            if (doDelete) { if (node.removeChild) node.removeChild(ch); }
            else if (doExtract) { if (clone) clone.appendChild(ch); }
            else if (clone && ch.cloneNode) clone.appendChild(ch.cloneNode(true));
          }
        }
      };
      const caKids = Array.prototype.slice.call(ca.childNodes || []);
      const middle = [];
      for (const ch of caKids) {
        if (ch !== firstPartial && ch !== lastPartial && this._isContained(ch)) middle.push(ch);
      }
      if (firstPartial) processPartialStart(firstPartial, frag);
      for (const ch of middle) {
        if (doDelete) { if (ca.removeChild) ca.removeChild(ch); }
        else if (doExtract) { if (frag) frag.appendChild(ch); }
        else if (frag && ch.cloneNode) frag.appendChild(ch.cloneNode(true));
      }
      if (lastPartial) processPartialEnd(lastPartial, frag);
      if (doExtract || doDelete) {
        this.startContainer = newSc;
        this.startOffset = Math.min(newSo, _nodeLength(newSc));
        this.endContainer = this.startContainer;
        this.endOffset = this.startOffset;
      }
      return frag;
    }
    deleteContents() { this._extractOrClone(false, true); }
    extractContents() { return this._extractOrClone(true, false); }
    cloneContents() { return this._extractOrClone(false, false); }
    insertNode(node) {
      if (!node || !this.startContainer) return;
      const sc = this.startContainer, so = this.startOffset;
      if (sc.nodeType === 3) {
        const p = sc.parentNode;
        if (!p || !p.insertBefore) return;
        const txt = sc.nodeValue || '';
        const head = txt.slice(0, so), tail = txt.slice(so);
        sc.nodeValue = head;
        const tailNode = G.document ? G.document.createTextNode(tail) : null;
        const after = sc.nextSibling || null;
        if (tailNode && tail.length > 0) p.insertBefore(tailNode, after);
        p.insertBefore(node, (tailNode && tail.length > 0) ? tailNode : after);
        return;
      }
      const ref = (sc.childNodes && so < sc.childNodes.length) ? sc.childNodes[so] : null;
      if (sc.insertBefore) sc.insertBefore(node, ref);
      else if (sc.appendChild) sc.appendChild(node);
    }
    surroundContents(newParent) {
      if (!newParent) return;
      const frag = this.extractContents();
      while (newParent.firstChild) newParent.removeChild(newParent.firstChild);
      this.insertNode(newParent);
      if (frag) newParent.appendChild(frag);
      this.selectNode(newParent);
    }
    cloneRange() {
      const r = new Range();
      r.startContainer = this.startContainer; r.startOffset = this.startOffset;
      r.endContainer = this.endContainer; r.endOffset = this.endOffset;
      return r;
    }
    detach() {}
    createContextualFragment(html) {
      const frag = G.document ? G.document.createDocumentFragment() : null;
      if (!frag || !G.document) return frag;
      const tmp = G.document.createElement('div');
      tmp.innerHTML = String(html || '');
      while (tmp.firstChild) frag.appendChild(tmp.firstChild);
      return frag;
    }
    getClientRects() {
      const rects = [];
      const seen = new Set();
      const addNodeRect = (n) => {
        const el = (n && n.nodeType === 1) ? n : (n && n.parentNode && n.parentNode.nodeType === 1 ? n.parentNode : null);
        if (el && !seen.has(el) && typeof el.getBoundingClientRect === 'function') {
          seen.add(el);
          rects.push(el.getBoundingClientRect());
        }
      };
      if (this.startContainer === this.endContainer) {
        if (this.startContainer && this.startContainer.nodeType === 1 && !this.collapsed) {
          const kids = this.startContainer.childNodes || [];
          for (let i = this.startOffset; i < this.endOffset && i < kids.length; i++) addNodeRect(kids[i]);
        }
        if (rects.length === 0) addNodeRect(this.startContainer);
      } else {
        const ca = this.commonAncestorContainer;
        let cur = this.startContainer;
        let guard = 0;
        while (cur && guard++ < 256) {
          if (cur === this.startContainer || cur === this.endContainer ||
              (cur.nodeType === 1 && this.intersectsNode(cur))) {
            addNodeRect(cur);
          }
          if (cur === this.endContainer) break;
          cur = _nextTreeNode(cur, ca);
        }
        if (rects.length === 0) addNodeRect(this.startContainer);
      }
      return rects.length ? rects : [new DOMRect(0, 0, 0, 0)];
    }
    getBoundingClientRect() {
      const rects = this.getClientRects();
      if (!rects || rects.length === 0) return new DOMRect(0, 0, 0, 0);
      if (rects.length === 1) return rects[0];
      let l = Infinity, t = Infinity, r = -Infinity, b = -Infinity;
      for (const rc of rects) {
        if (rc.left < l) l = rc.left;
        if (rc.top < t) t = rc.top;
        if (rc.right > r) r = rc.right;
        if (rc.bottom > b) b = rc.bottom;
      }
      if (!isFinite(l)) return new DOMRect(0, 0, 0, 0);
      return new DOMRect(l, t, Math.max(0, r - l), Math.max(0, b - t));
    }
    toString() {
      if (!this.startContainer || !this.endContainer || this.collapsed) return '';
      if (this.startContainer === this.endContainer && this.startContainer.nodeType === 3) {
        return (this.startContainer.nodeValue || '').slice(this.startOffset, this.endOffset);
      }
      const frag = this.cloneContents();
      return frag ? (frag.textContent || '') : '';
    }
  }
  Range.START_TO_START = 0; Range.START_TO_END = 1; Range.END_TO_END = 2; Range.END_TO_START = 3;
  class Selection {
    constructor() { this._ranges = []; }
    get rangeCount() { return this._ranges.length; }
    get isCollapsed() { return this._ranges.length === 0 || this._ranges[0].collapsed; }
    get anchorNode() { return this._ranges.length ? this._ranges[0].startContainer : null; }
    get anchorOffset() { return this._ranges.length ? this._ranges[0].startOffset : 0; }
    get focusNode() { return this._ranges.length ? this._ranges[0].endContainer : null; }
    get focusOffset() { return this._ranges.length ? this._ranges[0].endOffset : 0; }
    get type() { return this._ranges.length ? (this.isCollapsed ? 'Caret' : 'Range') : 'None'; }
    getRangeAt(i) {
      const idx = i | 0;
      if (idx < 0 || idx >= this._ranges.length) throw new RangeError('IndexSizeError: Invalid range index');
      return this._ranges[idx];
    }
    addRange(r) { if (r) this._ranges.push(r); }
    removeRange(r) { const i = this._ranges.indexOf(r); if (i >= 0) this._ranges.splice(i, 1); }
    removeAllRanges() { this._ranges.length = 0; }
    empty() { this.removeAllRanges(); }
    collapse(node, offset) {
      if (!node) { this.removeAllRanges(); return; }
      const r = new Range();
      r.setStart(node, offset | 0);
      r.collapse(true);
      this._ranges = [r];
    }
    collapseToStart() { if (this._ranges.length) this._ranges[0].collapse(true); }
    collapseToEnd() { if (this._ranges.length) this._ranges[0].collapse(false); }
    setPosition(node, offset) { this.collapse(node, offset); }
    extend(node, offset) {
      if (!this._ranges.length) { this.collapse(node, offset); return; }
      this._ranges[0].setEnd(node, offset | 0);
    }
    setBaseAndExtent(an, ao, fn, fo) {
      const r = new Range();
      if (_comparePoints(an, ao | 0, fn, fo | 0) <= 0) {
        r.setStart(an, ao | 0); r.setEnd(fn, fo | 0);
      } else {
        r.setStart(fn, fo | 0); r.setEnd(an, ao | 0);
      }
      this._ranges = [r];
    }
    selectAllChildren(node) { const r = new Range(); r.selectNodeContents(node); this._ranges = [r]; }
    deleteFromDocument() { if (this._ranges.length) this._ranges[0].deleteContents(); }
    containsNode(node, partial) {
      return this._ranges.some(r => partial ? r.intersectsNode(node) : (r._isContained(node) || r.startContainer === node || r.endContainer === node));
    }
    toString() { return this._ranges.map(r => r.toString()).join(''); }
  }
  const _windowSelection = new Selection();
  G.AbstractRange = AbstractRange; G.StaticRange = StaticRange; G.Range = Range; G.Selection = Selection;
  G.getSelection = function() { return _windowSelection; };
  Document.prototype.createRange = function() { return new Range(); };
  Document.prototype.getSelection = function() { return _windowSelection; };
  if (G.document) {
    G.document.createRange = Document.prototype.createRange;
    G.document.getSelection = Document.prototype.getSelection;
  }

  // --- NodeFilter & TreeWalker ---
  const NodeFilter = {
    SHOW_ALL: 0xFFFFFFFF,
    SHOW_ELEMENT: 1,
    SHOW_ATTRIBUTE: 2,
    SHOW_TEXT: 4,
    SHOW_CDATA_SECTION: 8,
    SHOW_ENTITY_REFERENCE: 16,
    SHOW_ENTITY: 32,
    SHOW_PROCESSING_INSTRUCTION: 64,
    SHOW_COMMENT: 128,
    SHOW_DOCUMENT: 256,
    SHOW_DOCUMENT_TYPE: 512,
    SHOW_DOCUMENT_FRAGMENT: 1024,
    SHOW_NOTATION: 2048,
    FILTER_ACCEPT: 1,
    FILTER_REJECT: 2,
    FILTER_SKIP: 3
  };
  G.NodeFilter = NodeFilter;

  class TreeWalker {
    constructor(root, whatToShow, filter) {
      if (!root || typeof root !== 'object') throw new TypeError('TreeWalker root must be a Node');
      this.root = root;
      this.whatToShow = (whatToShow === undefined) ? 0xFFFFFFFF : (whatToShow >>> 0);
      this.filter = filter || null;
      this.currentNode = root;
    }
    _accept(node) {
      const bit = 1 << ((node.nodeType || 1) - 1);
      if ((this.whatToShow & bit) === 0) return NodeFilter.FILTER_SKIP;
      if (!this.filter) return NodeFilter.FILTER_ACCEPT;
      if (typeof this.filter === 'function') return this.filter(node);
      if (typeof this.filter.acceptNode === 'function') return this.filter.acceptNode(node);
      return NodeFilter.FILTER_ACCEPT;
    }
    parentNode() {
      let node = this.currentNode;
      while (node && node !== this.root) {
        node = node.parentNode;
        if (node && this._accept(node) === NodeFilter.FILTER_ACCEPT) {
          this.currentNode = node;
          return node;
        }
      }
      return null;
    }
    _traverseChildren(first) {
      let node = first ? this.currentNode.firstChild : this.currentNode.lastChild;
      while (node) {
        const res = this._accept(node);
        if (res === NodeFilter.FILTER_ACCEPT) {
          this.currentNode = node;
          return node;
        }
        if (res === NodeFilter.FILTER_SKIP) {
          const child = first ? node.firstChild : node.lastChild;
          if (child) { node = child; continue; }
        }
        while (node) {
          const sib = first ? node.nextSibling : node.previousSibling;
          if (sib) { node = sib; break; }
          const parent = node.parentNode;
          if (!parent || parent === this.root || parent === this.currentNode) return null;
          node = parent;
        }
      }
      return null;
    }
    firstChild() { return this._traverseChildren(true); }
    lastChild() { return this._traverseChildren(false); }
    _traverseSiblings(next) {
      let node = this.currentNode;
      if (node === this.root) return null;
      while (true) {
        let sib = next ? node.nextSibling : node.previousSibling;
        while (sib) {
          node = sib;
          const res = this._accept(node);
          if (res === NodeFilter.FILTER_ACCEPT) {
            this.currentNode = node;
            return node;
          }
          sib = next ? node.firstChild : node.lastChild;
          if (res === NodeFilter.FILTER_REJECT || !sib) {
            sib = next ? node.nextSibling : node.previousSibling;
          }
        }
        node = node.parentNode;
        if (!node || node === this.root) return null;
        if (this._accept(node) === NodeFilter.FILTER_ACCEPT) return null;
      }
    }
    nextSibling() { return this._traverseSiblings(true); }
    previousSibling() { return this._traverseSiblings(false); }
    nextNode() {
      let node = this.currentNode;
      let res = NodeFilter.FILTER_ACCEPT;
      while (true) {
        while (res !== NodeFilter.FILTER_REJECT && node.firstChild) {
          node = node.firstChild;
          res = this._accept(node);
          if (res === NodeFilter.FILTER_ACCEPT) {
            this.currentNode = node;
            return node;
          }
        }
        let tmp = node, next = null;
        while (tmp) {
          if (tmp === this.root) return null;
          if (tmp.nextSibling) { next = tmp.nextSibling; break; }
          tmp = tmp.parentNode;
        }
        if (!next) return null;
        node = next;
        res = this._accept(node);
        if (res === NodeFilter.FILTER_ACCEPT) {
          this.currentNode = node;
          return node;
        }
      }
    }
    previousNode() {
      let node = this.currentNode;
      while (node !== this.root) {
        let sib = node.previousSibling;
        while (sib) {
          node = sib;
          let res = this._accept(node);
          while (res !== NodeFilter.FILTER_REJECT && node.lastChild) {
            node = node.lastChild;
            res = this._accept(node);
          }
          if (res === NodeFilter.FILTER_ACCEPT) {
            this.currentNode = node;
            return node;
          }
          sib = node.previousSibling;
        }
        if (node === this.root || !node.parentNode) return null;
        node = node.parentNode;
        if (this._accept(node) === NodeFilter.FILTER_ACCEPT) {
          this.currentNode = node;
          return node;
        }
      }
      return null;
    }
  }
  G.TreeWalker = TreeWalker;

  class NodeIterator {
    constructor(root, whatToShow, filter) {
      if (!root || typeof root !== 'object') throw new TypeError('NodeIterator root must be a Node');
      this.root = root;
      this.whatToShow = (whatToShow === undefined) ? 0xFFFFFFFF : (whatToShow >>> 0);
      this.filter = filter || null;
      this.referenceNode = root;
      this.pointerBeforeReferenceNode = true;
    }
    _accept(node) {
      const bit = 1 << ((node.nodeType || 1) - 1);
      if ((this.whatToShow & bit) === 0) return NodeFilter.FILTER_SKIP;
      if (!this.filter) return NodeFilter.FILTER_ACCEPT;
      if (typeof this.filter === 'function') return this.filter(node);
      if (typeof this.filter.acceptNode === 'function') return this.filter.acceptNode(node);
      return NodeFilter.FILTER_ACCEPT;
    }
    _nextInTree(node) {
      if (!node) return null;
      if (node.firstChild) return node.firstChild;
      let cur = node;
      while (cur && cur !== this.root) {
        if (cur.nextSibling) return cur.nextSibling;
        cur = cur.parentNode;
      }
      return null;
    }
    _prevInTree(node) {
      if (!node || node === this.root) return null;
      if (node.previousSibling) {
        let cur = node.previousSibling;
        while (cur.lastChild) cur = cur.lastChild;
        return cur;
      }
      return node.parentNode;
    }
    nextNode() {
      let node = this.referenceNode;
      let before = this.pointerBeforeReferenceNode;
      while (true) {
        if (!before) node = this._nextInTree(node);
        else before = false;
        if (!node) return null;
        this.referenceNode = node;
        this.pointerBeforeReferenceNode = false;
        if (this._accept(node) === NodeFilter.FILTER_ACCEPT) return node;
      }
    }
    previousNode() {
      let node = this.referenceNode;
      let before = this.pointerBeforeReferenceNode;
      while (true) {
        if (before) node = this._prevInTree(node);
        else before = true;
        if (!node) return null;
        this.referenceNode = node;
        this.pointerBeforeReferenceNode = true;
        if (this._accept(node) === NodeFilter.FILTER_ACCEPT) return node;
      }
    }
    detach() {}
  }
  G.NodeIterator = NodeIterator;

  // --- customElements (HTML5 §4.13) ---
  function _upgradeCustomElement(el, ctor) {
    if (!el || !ctor || el.__brwsr_ce_upgraded || el.__brwsr_ce_upgrading) return;
    el.__brwsr_ce_upgrading = true;
    if (ctor.prototype && typeof ctor.prototype === 'object') {
      try { Object.setPrototypeOf(el, ctor.prototype); } catch (_) {}
    }
    const prevTarget = _ceUpgradeTarget;
    _ceUpgradeTarget = el;
    try {
      new ctor();
    } catch (_) {
      if (ctor.prototype && typeof ctor.prototype === 'object') {
        try { Object.setPrototypeOf(el, ctor.prototype); } catch (_2) {}
      }
    } finally {
      _ceUpgradeTarget = prevTarget;
      el.__brwsr_ce_upgrading = false;
      el.__brwsr_ce_upgraded = true;
    }
    if (_markNodeDefinedNative) _markNodeDefinedNative(el);
    const tag = el.localName;
    const obs = (tag && _ceObservedLists.get(tag)) || (Array.isArray(ctor.observedAttributes) ? ctor.observedAttributes : null);
    if (obs && typeof el.attributeChangedCallback === 'function') {
      for (let i = 0; i < obs.length; i++) {
        const an = String(obs[i]);
        if (el.hasAttribute(an)) {
          try { el.attributeChangedCallback(an, null, el.getAttribute(an)); } catch (_) {}
        }
      }
    }
  }
  function _reportCeError(e) {
    try {
      if (typeof G.ErrorEvent === 'function' && typeof G.dispatchEvent === 'function') {
        G.dispatchEvent(new G.ErrorEvent('error', {
          message: (e && e.message) ? String(e.message) : String(e),
          error: e
        }));
      }
    } catch (_) {}
  }
  // HTML5 §8.1.7.3.6 reportError(e)
  G.__brwsr_reported_errors = [];
  G.reportError = function(e) {
    if (G.__brwsr_reported_errors.length < 32) {
      G.__brwsr_reported_errors.push(
        ((e && e.message) ? String(e.message) : String(e)) +
        ((e && e.stack) ? (' | ' + String(e.stack).slice(0, 320)) : '')
      );
    }
    _reportCeError(e);
  };
  function _upgradeSubtree(node, callConnected, onlyTag) {
    if (!node || typeof node !== 'object') return;
    if (_ceDefs.size === 0) return;
    const fixedCtor = onlyTag ? _ceDefs.get(onlyTag) : null;
    if (onlyTag && !fixedCtor) return;
    if (typeof _collectCeNodesNative === 'function') {
      const nodes = _collectCeNodesNative(node, onlyTag || '');
      if (Array.isArray(nodes)) {
        for (let i = 0; i < nodes.length; i++) {
          const el = nodes[i];
          if (!el) continue;
          const ctor = fixedCtor || _ceDefs.get(el.localName);
          if (!ctor) continue;
          if (!el.__brwsr_ce_upgraded) {
            _upgradeCustomElement(el, ctor);
          }
          if (callConnected && el.isConnected && !el.__brwsr_ce_connected) {
            el.__brwsr_ce_connected = true;
            if (typeof el.connectedCallback === 'function') {
              try { el.connectedCallback(); } catch (e) { _reportCeError(e); }
            }
          }
        }
        return;
      }
    }
    if (node.nodeType === 1) {
      const tag = node.localName;
      if (tag && tag.indexOf('-') >= 0 && (!onlyTag || tag === onlyTag)) {
        const ctor = _ceDefs.get(tag);
        if (ctor) {
          if (!node.__brwsr_ce_upgraded) {
            _upgradeCustomElement(node, ctor);
          }
          if (callConnected && node.isConnected && !node.__brwsr_ce_connected) {
            node.__brwsr_ce_connected = true;
            if (typeof node.connectedCallback === 'function') {
              try { node.connectedCallback(); } catch (e) { _reportCeError(e); }
            }
          }
        }
      }
      if (node.__brwsr_shadowRoot) {
        _upgradeSubtree(node.__brwsr_shadowRoot, callConnected, onlyTag);
      }
    }
    const els = [];
    if (node.nodeType === 9) {
      if (node.documentElement) els.push(node.documentElement);
    } else {
      for (let c = node.firstElementChild; c; c = c.nextElementSibling) els.push(c);
    }
    for (let i = 0; i < els.length; i++) {
      _upgradeSubtree(els[i], callConnected, onlyTag);
    }
  }
  function _disconnectSubtree(node) {
    if (!node || typeof node !== 'object') return;
    if (_ceDefs.size === 0) return;
    if (typeof _collectCeNodesNative === 'function') {
      const nodes = _collectCeNodesNative(node, '');
      if (Array.isArray(nodes)) {
        for (let i = 0; i < nodes.length; i++) {
          const el = nodes[i];
          if (el && el.__brwsr_ce_connected) {
            el.__brwsr_ce_connected = false;
            if (typeof el.disconnectedCallback === 'function') {
              try { el.disconnectedCallback(); } catch (_) {}
            }
          }
        }
        return;
      }
    }
    if (node.nodeType === 1) {
      if (node.__brwsr_ce_connected) {
        node.__brwsr_ce_connected = false;
        if (typeof node.disconnectedCallback === 'function') {
          try { node.disconnectedCallback(); } catch (_) {}
        }
      }
      if (node.__brwsr_shadowRoot) {
        _disconnectSubtree(node.__brwsr_shadowRoot);
      }
    }
    const els = [];
    if (node.nodeType === 9) {
      if (node.documentElement) els.push(node.documentElement);
    } else {
      for (let c = node.firstElementChild; c; c = c.nextElementSibling) els.push(c);
    }
    for (let i = 0; i < els.length; i++) {
      _disconnectSubtree(els[i]);
    }
  }
  function _notifyAttrChanged(el, name, oldVal, newVal) {
    if (!el || !el.__brwsr_ce_upgraded || typeof el.attributeChangedCallback !== 'function') return;
    const tag = el.localName;
    const obsSet = tag ? _ceObservedSets.get(tag) : null;
    let observed = false;
    if (obsSet) {
      observed = obsSet.has(name);
    } else {
      const ctor = el.constructor;
      const obs = ctor && ctor.observedAttributes;
      if (Array.isArray(obs)) {
        for (let i = 0; i < obs.length; i++) {
          if (String(obs[i]) === name) { observed = true; break; }
        }
      }
    }
    if (observed) {
      try { el.attributeChangedCallback(name, oldVal, newVal); } catch (_) {}
    }
  }
  if (typeof _registerCeHooksNative === 'function') {
    _registerCeHooksNative(_upgradeSubtree, _disconnectSubtree, _notifyAttrChanged);
  }
  class CustomElementRegistry {
    define(name, ctor) {
      const k = String(name).toLowerCase();
      _ceDefs.set(k, ctor);
      _ceCtorToTag.set(ctor, k);
      const obsRaw = ctor && ctor.observedAttributes;
      if (obsRaw && typeof obsRaw[Symbol.iterator] === 'function') {
        const list = [];
        const set = new Set();
        for (const a of obsRaw) {
          const an = String(a);
          if (!set.has(an)) { set.add(an); list.push(an); }
        }
        _ceObservedLists.set(k, list);
        _ceObservedSets.set(k, set);
      } else {
        _ceObservedLists.delete(k);
        _ceObservedSets.delete(k);
      }
      if (_markDefinedNative) _markDefinedNative(k);
      if (G.document) {
        _upgradeSubtree(G.document, true, k);
      }
      const ws = _ceWaiters.get(k);
      if (ws) {
        _ceWaiters.delete(k);
        for (const res of ws) res(ctor);
      }
    }
    get(name) { return _ceDefs.get(String(name).toLowerCase()); }
    getName(ctor) { return _ceCtorToTag.get(ctor) || null; }
    upgrade(root) {
      if (!root || typeof root !== 'object') return;
      _upgradeSubtree(root, !!root.isConnected);
    }
    whenDefined(name) {
      const k = String(name).toLowerCase();
      if (_ceDefs.has(k)) return Promise.resolve(_ceDefs.get(k));
      return new Promise(res => {
        if (!_ceWaiters.has(k)) _ceWaiters.set(k, []);
        _ceWaiters.get(k).push(res);
      });
    }
  }
  G.CustomElementRegistry = CustomElementRegistry;
  G.customElements = new CustomElementRegistry();

  // --- Storage (persistent localStorage / sessionStorage) ---
  class Storage {}
  function createStorage(persistent) {
    const store = new Map();
    if (persistent && typeof G.__brwsr_storage_load === 'function') {
      const pairs = G.__brwsr_storage_load();
      if (Array.isArray(pairs)) {
        for (const p of pairs) if (Array.isArray(p) && p.length >= 2) store.set(String(p[0]), String(p[1]));
      }
    }
    function persist() {
      if (!persistent || typeof G.__brwsr_storage_save !== 'function') return;
      const arr = [];
      for (const [k, v] of store.entries()) arr.push([k, v]);
      G.__brwsr_storage_save(arr);
    }
    const api = Object.create(Storage.prototype);
    api.getItem = function(k) { const s = String(k); return store.has(s) ? store.get(s) : null; };
    api.setItem = function(k, v) { store.set(String(k), String(v)); persist(); };
    api.removeItem = function(k) { store.delete(String(k)); persist(); };
    api.clear = function() { store.clear(); persist(); };
    api.key = function(i) {
      const idx = i | 0;
      if (idx < 0 || idx >= store.size) return null;
      let n = 0;
      for (const k of store.keys()) { if (n++ === idx) return k; }
      return null;
    };
    Object.defineProperty(api, 'length', { get() { return store.size; }, enumerable: true, configurable: true });
    const builtins = new Set(['getItem','setItem','removeItem','clear','key','length']);
    return new Proxy(api, {
      get(t, p) {
        if (typeof p === 'symbol' || builtins.has(p) || p in Object.prototype) return t[p];
        const s = String(p);
        return store.has(s) ? store.get(s) : undefined;
      },
      set(t, p, v) {
        if (typeof p === 'symbol' || builtins.has(p)) { t[p] = v; return true; }
        store.set(String(p), String(v));
        persist();
        return true;
      },
      defineProperty(t, p, desc) {
        if (typeof p === 'symbol' || builtins.has(p)) {
          Object.defineProperty(t, p, desc);
          return true;
        }
        if (desc && 'value' in desc) {
          store.set(String(p), String(desc.value));
          persist();
        }
        return true;
      },
      deleteProperty(t, p) {
        if (typeof p !== 'symbol' && !builtins.has(p)) { store.delete(String(p)); persist(); }
        return true;
      },
      has(t, p) {
        if (typeof p === 'symbol') return p in t;
        return builtins.has(p) || store.has(String(p));
      },
      ownKeys() { return Array.from(store.keys()); },
      getOwnPropertyDescriptor(t, p) {
        if (typeof p !== 'symbol' && store.has(String(p))) {
          return { value: store.get(String(p)), writable: true, enumerable: true, configurable: true };
        }
        return Object.getOwnPropertyDescriptor(t, p);
      }
    });
  }
  G.Storage = Storage;
  G.localStorage = createStorage(true);
  G.sessionStorage = createStorage(false);

  // IndexedDB 2.0 lazy-loaded on first access via kLazyIndexedDB

  // --- W3C Web Cryptography API (crypto.getRandomValues / randomUUID / crypto.subtle) ---
  class CryptoKey {
    constructor(type, extractable, algorithm, usages, rawBytes) {
      this.type = type;
      this.extractable = !!extractable;
      this.algorithm = algorithm;
      this.usages = Array.isArray(usages) ? usages.slice() : [];
      this._raw = rawBytes;
    }
  }
  function _algName(alg) { return (typeof alg === 'string') ? alg : String((alg && alg.name) || ''); }
  const _subtle = {
    digest(alg, data) {
      const res = G.__brwsr_crypto_digest(_algName(alg), data);
      return res ? Promise.resolve(res) : Promise.reject(new Error('Unsupported digest algorithm'));
    },
    generateKey(alg, extractable, usages) {
      const name = _algName(alg).toUpperCase();
      let byteLen = 32;
      if (name === 'AES-GCM' || name === 'AES-CTR') {
        byteLen = ((alg && alg.length) === 128) ? 16 : 32;
      } else if (name === 'HMAC') {
        const h = _algName(alg && alg.hash).toUpperCase();
        byteLen = (alg && alg.length) ? ((alg.length + 7) >> 3) : (h === 'SHA-512' ? 64 : 32);
      }
      const raw = new Uint8Array(byteLen);
      G.__brwsr_crypto_random(raw);
      return Promise.resolve(new CryptoKey('secret', extractable, typeof alg === 'string' ? { name: alg } : Object.assign({}, alg), usages, raw));
    },
    importKey(fmt, keyData, alg, extractable, usages) {
      if (fmt !== 'raw') return Promise.reject(new Error('Unsupported key format: ' + fmt));
      const raw = (keyData instanceof Uint8Array) ? new Uint8Array(keyData) : new Uint8Array(keyData);
      const aobj = (typeof alg === 'string') ? { name: alg } : Object.assign({}, alg);
      return Promise.resolve(new CryptoKey('secret', extractable, aobj, usages, raw));
    },
    exportKey(fmt, key) {
      if (fmt !== 'raw' || !(key instanceof CryptoKey) || !key.extractable)
        return Promise.reject(new Error('Key not extractable'));
      const out = G.__brwsr_crypto_copy_ab(key._raw);
      return Promise.resolve(out);
    },
    encrypt(alg, key, data) {
      if (!(key instanceof CryptoKey)) return Promise.reject(new Error('Invalid CryptoKey'));
      const name = _algName(alg).toUpperCase();
      if (name === 'AES-GCM') {
        const res = G.__brwsr_crypto_aes_gcm(true, key._raw, alg.iv, alg.additionalData || null, data);
        return res ? Promise.resolve(res) : Promise.reject(new Error('AES-GCM encrypt failed'));
      }
      if (name === 'AES-CTR') {
        const res = G.__brwsr_crypto_aes_ctr(key._raw, alg.counter, alg.length || 64, data);
        return res ? Promise.resolve(res) : Promise.reject(new Error('AES-CTR encrypt failed'));
      }
      return Promise.reject(new Error('Unsupported encrypt algorithm: ' + name));
    },
    decrypt(alg, key, data) {
      if (!(key instanceof CryptoKey)) return Promise.reject(new Error('Invalid CryptoKey'));
      const name = _algName(alg).toUpperCase();
      if (name === 'AES-GCM') {
        const res = G.__brwsr_crypto_aes_gcm(false, key._raw, alg.iv, alg.additionalData || null, data);
        return res ? Promise.resolve(res) : Promise.reject(new Error('AES-GCM decrypt/auth failed'));
      }
      if (name === 'AES-CTR') {
        const res = G.__brwsr_crypto_aes_ctr(key._raw, alg.counter, alg.length || 64, data);
        return res ? Promise.resolve(res) : Promise.reject(new Error('AES-CTR decrypt failed'));
      }
      return Promise.reject(new Error('Unsupported decrypt algorithm: ' + name));
    },
    sign(alg, key, data) {
      if (!(key instanceof CryptoKey)) return Promise.reject(new Error('Invalid CryptoKey'));
      const hash = _algName((key.algorithm && key.algorithm.hash) || (alg && alg.hash) || 'SHA-256');
      const res = G.__brwsr_crypto_hmac_sign(hash, key._raw, data);
      return res ? Promise.resolve(res) : Promise.reject(new Error('HMAC sign failed'));
    },
    verify(alg, key, sig, data) {
      if (!(key instanceof CryptoKey)) return Promise.reject(new Error('Invalid CryptoKey'));
      const hash = _algName((key.algorithm && key.algorithm.hash) || (alg && alg.hash) || 'SHA-256');
      return Promise.resolve(!!G.__brwsr_crypto_hmac_verify(hash, key._raw, sig, data));
    },
    deriveBits(alg, baseKey, lengthBits) {
      if (!(baseKey instanceof CryptoKey)) return Promise.reject(new Error('Invalid CryptoKey'));
      const hash = _algName((alg && alg.hash) || 'SHA-256');
      const res = G.__brwsr_crypto_pbkdf2(hash, baseKey._raw, alg.salt, alg.iterations || 1000, (lengthBits | 0) >> 3);
      return res ? Promise.resolve(res) : Promise.reject(new Error('PBKDF2 failed'));
    }
  };
  G.CryptoKey = CryptoKey;
  G.crypto = {
    getRandomValues(arr) { G.__brwsr_crypto_random(arr); return arr; },
    randomUUID() { return G.__brwsr_crypto_uuid(); },
    subtle: _subtle
  };

  // --- Dedicated Web Worker (isolated child JSRuntime) ---
  G.__brwsr_blob_urls = new Map();
  G.__brwsr_blob_objs = new Map();
  class Worker extends G.EventTarget {
    constructor(url) {
      super();
      this.onmessage = null;
      this.onerror = null;
      this._id = 0;
      const u = String(url || '');
      let src = '';
      if (G.__brwsr_blob_urls.has(u)) {
        src = G.__brwsr_blob_urls.get(u);
      } else if (typeof G.__brwsr_fetch === 'function') {
        let resolved = u;
        try { resolved = new URL(u, G.location.href).href; } catch (_) {}
        const r = G.__brwsr_fetch('GET', resolved, [], '');
        if (r && r.status >= 200 && r.status < 300) src = r.body || '';
      }
      if (src && typeof G.__brwsr_worker_create === 'function') {
        const res = G.__brwsr_worker_create(src);
        if (res && res.id > 0) {
          this._id = res.id;
          if (Array.isArray(res.messages) && res.messages.length > 0) {
            const msgs = res.messages;
            G.queueMicrotask(() => this._deliver(msgs));
          }
          return;
        }
      }
      G.queueMicrotask(() => {
        const ev = new G.Event('error');
        this.dispatchEvent(ev);
        if (typeof this.onerror === 'function') this.onerror(ev);
      });
    }
    _deliver(msgs) {
      for (const raw of msgs) {
        if (!this._id) break;
        let data = raw;
        try { data = JSON.parse(raw); } catch (_) {}
        const ev = new G.Event('message');
        ev.data = data;
        this.dispatchEvent(ev);
        if (typeof this.onmessage === 'function') this.onmessage(ev);
      }
    }
    postMessage(msg) {
      if (!this._id || typeof G.__brwsr_worker_post !== 'function') return;
      let payload = 'null';
      try { payload = JSON.stringify(msg === undefined ? null : msg); } catch (_) {}
      const out = G.__brwsr_worker_post(this._id, payload);
      if (Array.isArray(out) && out.length > 0) {
        G.queueMicrotask(() => this._deliver(out));
      }
    }
    terminate() {
      if (this._id && typeof G.__brwsr_worker_terminate === 'function') {
        G.__brwsr_worker_terminate(this._id);
      }
      this._id = 0;
    }
  }
  G.Worker = Worker;
)JS"
#ifndef RIVR_JS_WASM
R"JS(
  // --- WebAssembly API (fallback interpreter shim when RIVR_JS_WASM is disabled) ---
  if (typeof G.WebAssembly === 'undefined') {
  class WasmMemoryObj {
    constructor(descOrId, isInternal) {
      if (isInternal) {
        this._id = descOrId;
      } else {
        const init = (descOrId && descOrId.initial) | 0;
        const max = (descOrId && descOrId.maximum !== undefined) ? (descOrId.maximum | 0) : 256;
        this._id = G.__brwsr_wasm_mem_new(init, max);
      }
    }
    get buffer() { return G.__brwsr_wasm_mem_buffer(this._id); }
    grow(delta) { return G.__brwsr_wasm_mem_grow(this._id, delta | 0); }
  }
  class WasmTableObj {
    constructor(desc) {
      this._elems = new Array((desc && desc.initial) | 0).fill(null);
      this.length = this._elems.length;
    }
    get(i) { return this._elems[i | 0] || null; }
    set(i, v) { this._elems[i | 0] = v; }
    grow(d) { const old = this._elems.length; for (let i = 0; i < (d | 0); i++) this._elems.push(null); this.length = this._elems.length; return old; }
  }
  class WasmModuleObj {
    constructor(bytes) {
      const info = G.__brwsr_wasm_compile(bytes);
      if (!info || !info.id) throw new Error('WebAssembly.CompileError');
      this._id = info.id;
      this._exports = info.exports || [];
    }
  }
  class WasmInstanceObj {
    constructor(mod, imports) {
      if (!(mod instanceof WasmModuleObj)) throw new Error('Expected WebAssembly.Module');
      const info = G.__brwsr_wasm_instantiate(mod._id, imports || null);
      if (!info || !info.id) throw new Error('WebAssembly.LinkError');
      this._id = info.id;
      const exp = {};
      for (const e of (info.exports || [])) {
        if (e.kind === 0) {
          const fname = e.name;
          const iid = this._id;
          exp[fname] = function() {
            const args = [];
            for (let i = 0; i < arguments.length; i++) args.push(arguments[i]);
            return G.__brwsr_wasm_call(iid, fname, args);
          };
        } else if (e.kind === 2 && info.memId) {
          exp[e.name] = new WasmMemoryObj(info.memId, true);
        } else if (e.kind === 3) {
          exp[e.name] = { value: e.value };
        }
      }
      this.exports = exp;
    }
  }
  G.WebAssembly = {
    Module: WasmModuleObj,
    Instance: WasmInstanceObj,
    Memory: WasmMemoryObj,
    Table: WasmTableObj,
    CompileError: Error,
    LinkError: Error,
    RuntimeError: Error,
    validate(bytes) { return !!G.__brwsr_wasm_validate(bytes); },
    compile(bytes) {
      try { return Promise.resolve(new WasmModuleObj(bytes)); }
      catch (e) { return Promise.reject(e); }
    },
    instantiate(src, imports) {
      try {
        if (src instanceof WasmModuleObj) {
          return Promise.resolve(new WasmInstanceObj(src, imports));
        }
        const m = new WasmModuleObj(src);
        const inst = new WasmInstanceObj(m, imports);
        return Promise.resolve({ module: m, instance: inst });
      } catch (e) {
        return Promise.reject(e);
      }
    },
    compileStreaming(source) {
      return Promise.resolve(source).then(r => {
        if (!r || typeof r.arrayBuffer !== 'function') throw new TypeError('Invalid Response');
        return r.arrayBuffer();
      }).then(b => this.compile(b));
    },
    instantiateStreaming(source, imports) {
      return Promise.resolve(source).then(r => {
        if (!r || typeof r.arrayBuffer !== 'function') throw new TypeError('Invalid Response');
        return r.arrayBuffer();
      }).then(b => this.instantiate(b, imports));
    }
  };
  }
)JS"
#endif
R"JS(
  G.__brwsr_media_sources = new Map();
  // MSE, MediaCapture, WebRTC & Web Audio lazy-loaded via kLazyMedia

  // --- URL helpers ---
  if (G.URL) {
    G.URL.createObjectURL = function(obj) {
      const orig = (G.location && G.location.origin && G.location.origin !== 'null') ? G.location.origin : 'null';
      const u = 'blob:' + orig + '/' + Math.random().toString(36).slice(2) + '-' + Date.now().toString(36);
      if (obj && obj.__brwsr_is_media_source) G.__brwsr_media_sources.set(u, obj);
      else if (obj instanceof Blob) {
        G.__brwsr_blob_objs.set(u, obj);
        G.__brwsr_blob_urls.set(u, obj._text || '');
      } else if (obj && typeof obj._text === 'string') {
        G.__brwsr_blob_urls.set(u, obj._text);
      }
      return u;
    };
    G.URL.revokeObjectURL = function(u) {
      const s = String(u || '');
      G.__brwsr_media_sources.delete(s);
      G.__brwsr_blob_urls.delete(s);
      G.__brwsr_blob_objs.delete(s);
    };
  }

  // --- location & history ---
  function parseUrlParts(raw, base) {
    try {
      const u = base ? new G.URL(raw, base) : new G.URL(raw);
      return {
        href: u.href, protocol: u.protocol, host: u.host, hostname: u.hostname,
        port: u.port, pathname: u.pathname, search: u.search, hash: u.hash, origin: u.origin
      };
    } catch (_) {
      return {
        href: raw || 'about:blank', protocol: 'about:', host: '', hostname: '',
        port: '', pathname: 'blank', search: '', hash: '', origin: 'null'
      };
    }
  }
  let _loc = parseUrlParts(_urlStr || 'about:blank');
  function _navTo(target, replace) {
    const prev = _loc;
    const next = parseUrlParts(String(target), prev.href);
    _loc = next;
    const sameDoc = prev.origin === next.origin && prev.pathname === next.pathname && prev.search === next.search;
    if (sameDoc) {
      if (typeof G.__brwsr_set_url_hash === 'function') G.__brwsr_set_url_hash(_loc.hash);
      if (prev.href !== next.href) {
        const ev = new G.HashChangeEvent('hashchange');
        ev.oldURL = prev.href; ev.newURL = next.href;
        if (typeof G.onhashchange === 'function') { try { G.onhashchange(ev); } catch (_) {} }
        if (typeof G.dispatchEvent === 'function') G.dispatchEvent(ev);
      }
      return;
    }
    if (/^javascript:/i.test(String(target || '').trim())) return;
    if (typeof G.__brwsr_navigate === 'function') G.__brwsr_navigate(next.href, !!replace, false);
  }
  const locationObj = {
    get href() { return _loc.href; },
    set href(v) { _navTo(v, false); },
    get protocol() { return _loc.protocol; },
    get host() { return _loc.host; },
    get hostname() { return _loc.hostname; },
    get port() { return _loc.port; },
    get pathname() { return _loc.pathname; },
    set pathname(v) {
      try { const u = new G.URL(_loc.href); u.pathname = String(v); _navTo(u.href, false); } catch (_) {}
    },
    get search() { return _loc.search; },
    set search(v) {
      try { const u = new G.URL(_loc.href); u.search = String(v); _navTo(u.href, false); } catch (_) {}
    },
    get hash() { return _loc.hash; },
    set hash(v) {
      const prev = _loc.href;
      try { const u = new G.URL(_loc.href); u.hash = String(v); _loc = parseUrlParts(u.href); } catch (_) {}
      if (typeof G.__brwsr_set_url_hash === 'function') G.__brwsr_set_url_hash(_loc.hash);
      if (prev !== _loc.href) {
        const ev = new G.HashChangeEvent('hashchange');
        ev.oldURL = prev; ev.newURL = _loc.href;
        if (typeof G.onhashchange === 'function') { try { G.onhashchange(ev); } catch (_) {} }
        if (typeof G.dispatchEvent === 'function') G.dispatchEvent(ev);
      }
    },
    get origin() { return _loc.origin; },
    ancestorOrigins: [],
    assign(u) { _navTo(u, false); },
    replace(u) { _navTo(u, true); },
    reload() { if (typeof G.__brwsr_navigate === 'function') G.__brwsr_navigate(_loc.href, true, true); },
    toString() { return _loc.href; }
  };
  G.location = locationObj;
  G.origin = locationObj.origin;

  G.postMessage = function(message, targetOrigin, transfer) {
    let originArg = '*';
    let ports = [];
    if (targetOrigin && typeof targetOrigin === 'object') {
      originArg = targetOrigin.targetOrigin !== undefined ? String(targetOrigin.targetOrigin) : '/';
      if (Array.isArray(targetOrigin.transfer)) ports = targetOrigin.transfer.slice();
    } else {
      if (targetOrigin !== undefined) originArg = String(targetOrigin);
      if (Array.isArray(transfer)) ports = transfer.slice();
    }
    if (originArg !== '*' && originArg !== '/' && originArg !== _loc.origin) return;
    let cloned = message;
    try { if (typeof G.structuredClone === 'function') cloned = G.structuredClone(message); } catch (_) {}
    const targetWin = (this && typeof this.dispatchEvent === 'function') ? this : G;
    G.setTimeout(() => {
      try {
        const ev = new G.MessageEvent('message', { data: cloned, origin: _loc.origin, source: G, ports });
        targetWin.dispatchEvent(ev);
      } catch (_) {}
    }, 0);
  };
  if (G.Window && G.Window.prototype) {
    G.Window.prototype.postMessage = G.postMessage;
  }

  let _histLen = 1;
  let _histState = null;
  function _makeHistory(getLen, getState, doPush, doReplace) {
    const h = Object.create(History.prototype);
    Object.defineProperty(h, 'length', { get: getLen, enumerable: true, configurable: true });
    Object.defineProperty(h, 'state', { get: getState, enumerable: true, configurable: true });
    Object.defineProperty(h, 'scrollRestoration', { value: 'auto', writable: true, enumerable: true, configurable: true });
    Object.defineProperty(h, 'pushState', { value: doPush, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(h, 'replaceState', { value: doReplace, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(h, 'back', { value: function() {}, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(h, 'forward', { value: function() {}, writable: true, enumerable: true, configurable: true });
    Object.defineProperty(h, 'go', { value: function() {}, writable: true, enumerable: true, configurable: true });
    return h;
  }
  History.prototype.pushState = function(state, _unused, url) {
    if (this === G.history) {
      _histState = state === undefined ? null : state;
      _histLen++;
      if (url !== undefined && url !== null && url !== '') {
        _loc = parseUrlParts(String(url), _loc.href);
        if (typeof G.__brwsr_set_url_hash === 'function') G.__brwsr_set_url_hash(_loc.hash);
      }
    }
  };
  History.prototype.replaceState = function(state, _unused, url) {
    if (this === G.history) {
      _histState = state === undefined ? null : state;
      if (url !== undefined && url !== null && url !== '') {
        _loc = parseUrlParts(String(url), _loc.href);
        if (typeof G.__brwsr_set_url_hash === 'function') G.__brwsr_set_url_hash(_loc.hash);
      }
    }
  };
  History.prototype.back = function() {};
  History.prototype.forward = function() {};
  History.prototype.go = function() {};
  G.history = _makeHistory(
    () => _histLen,
    () => _histState,
    function pushState(state, _unused, url) {
      _histState = state === undefined ? null : state;
      _histLen++;
      if (url !== undefined && url !== null && url !== '') {
        _loc = parseUrlParts(String(url), _loc.href);
        if (typeof G.__brwsr_set_url_hash === 'function') G.__brwsr_set_url_hash(_loc.hash);
      }
    },
    function replaceState(state, _unused, url) {
      _histState = state === undefined ? null : state;
      if (url !== undefined && url !== null && url !== '') {
        _loc = parseUrlParts(String(url), _loc.href);
        if (typeof G.__brwsr_set_url_hash === 'function') G.__brwsr_set_url_hash(_loc.hash);
      }
    }
  );

  // --- navigator ---
  const _dpr = (typeof G.__brwsr_dpr === 'number' && G.__brwsr_dpr > 0) ? G.__brwsr_dpr : 1;
  const _coarse = !!G.__brwsr_coarse;
  const _ua = _coarse
    ? 'Mozilla/5.0 (Linux; Android 14; Mobile) AppleWebKit/537.36 (KHTML, like Gecko) brwsr/0.1 Mobile Safari/537.36'
    : 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36 brwsr/1.0';
  class ClipboardItem {
    constructor(items, options) {
      this._items = new Map();
      if (items && typeof items === 'object') {
        for (const k of Object.keys(items)) this._items.set(String(k), items[k]);
      }
      this.presentationStyle = (options && options.presentationStyle) || 'unspecified';
    }
    get types() { return Array.from(this._items.keys()); }
    getType(type) {
      const k = String(type);
      if (!this._items.has(k)) return Promise.reject(new G.DOMException('Type not found: ' + k, 'NotFoundError'));
      return Promise.resolve(this._items.get(k)).then(v => {
        if (typeof G.Blob === 'function' && v instanceof G.Blob) return v;
        return new G.Blob([String(v)], { type: k });
      });
    }
  }
  G.ClipboardItem = ClipboardItem;
  const _clipboardObj = {
    writeText(text) {
      const s = (text === undefined || text === null) ? '' : String(text);
      if (typeof G.__brwsr_clipboard_write === 'function') G.__brwsr_clipboard_write(s);
      return Promise.resolve();
    },
    readText() {
      const s = (typeof G.__brwsr_clipboard_read === 'function') ? String(G.__brwsr_clipboard_read() || '') : '';
      return Promise.resolve(s);
    },
    write(items) {
      const arr = Array.from(items || []);
      if (arr.length > 0 && arr[0] && typeof arr[0].getType === 'function' && arr[0].types && arr[0].types.indexOf('text/plain') >= 0) {
        return arr[0].getType('text/plain').then(b => b.text()).then(t => _clipboardObj.writeText(t));
      }
      return Promise.resolve();
    },
    read() {
      return _clipboardObj.readText().then(t => [new ClipboardItem({ 'text/plain': new G.Blob([t], { type: 'text/plain' }) })]);
    }
  };
  const _navLanguages = Object.freeze(['en-US', 'en']);
  const _navPlugins = [];
  const _navMimeTypes = [];
  const _navPermissions = { query() { return Promise.resolve({ state: 'granted', addEventListener() {}, removeEventListener() {} }); } };
  const _navUaData = { brands: [], mobile: _coarse, platform: _coarse ? 'Android' : 'Linux', getHighEntropyValues() { return Promise.resolve({}); } };
  Object.defineProperties(Navigator.prototype, {
    userAgent: { get() { return _ua; }, enumerable: true, configurable: true },
    appName: { get() { return 'Netscape'; }, enumerable: true, configurable: true },
    appVersion: { get() { return _coarse ? '5.0 (Linux; Android 14; Mobile)' : '5.0 (X11; Linux x86_64)'; }, enumerable: true, configurable: true },
    vendor: { get() { return ''; }, enumerable: true, configurable: true },
    language: { get() { return 'en-US'; }, enumerable: true, configurable: true },
    languages: { get() { return _navLanguages; }, enumerable: true, configurable: true },
    platform: { get() { return _coarse ? 'Linux armv8l' : 'Linux x86_64'; }, enumerable: true, configurable: true },
    onLine: { get() { return true; }, enumerable: true, configurable: true },
    cookieEnabled: { get() { return true; }, enumerable: true, configurable: true },
    doNotTrack: { get() { return null; }, enumerable: true, configurable: true },
    maxTouchPoints: { get() { return _coarse ? 5 : 0; }, enumerable: true, configurable: true },
    webdriver: { get() { return false; }, enumerable: true, configurable: true },
    hardwareConcurrency: { get() { return 4; }, enumerable: true, configurable: true },
    deviceMemory: { get() { return 8; }, enumerable: true, configurable: true },
    plugins: { get() { return _navPlugins; }, enumerable: true, configurable: true },
    mimeTypes: { get() { return _navMimeTypes; }, enumerable: true, configurable: true },
    clipboard: { get() { return _clipboardObj; }, enumerable: true, configurable: true },
    permissions: { get() { return _navPermissions; }, enumerable: true, configurable: true },
    userAgentData: { get() { return _navUaData; }, enumerable: true, configurable: true },
    serviceWorker: {
      get() {
        if (!this._sw) this._sw = new G.ServiceWorkerContainer();
        return this._sw;
      },
      enumerable: true, configurable: true
    },
    mediaDevices: {
      get() {
        if (!this._md) this._md = new G.MediaDevices();
        return this._md;
      },
      enumerable: true, configurable: true
    }
  });
  Navigator.prototype.sendBeacon = function(url, _data) {
    if (url === undefined || url === null) return false;
    const s = String(url).trim();
    if (!s) return false;
    try {
      const base = (G.document && G.document.baseURI) || _loc.href || 'http://localhost/';
      const parsed = new G.URL(s, base);
      return parsed.protocol === 'http:' || parsed.protocol === 'https:';
    } catch (_) {
      return false;
    }
  };
  G.navigator = Object.create(Navigator.prototype);

  // --- Per-iframe Window Proxy factory (for live scripted <iframe>s) ---
  G.__brwsr_iframe_window = function(iframe, urlOverride) {
    if (!iframe) return null;
    const d = iframe.contentDocument;
    if (!d) return null;
    if (iframe._brwsr_cw && iframe._brwsr_cw_doc === d) {
      if (urlOverride && iframe._brwsr_cw_loc) {
        iframe._brwsr_cw_loc.href = String(urlOverride);
      }
      return iframe._brwsr_cw;
    }
    const locUrl = String(urlOverride || iframe.getAttribute('src') || _loc.href || 'about:blank');
    let iloc = parseUrlParts(locUrl, _loc.href);
    const ilocObj = {
      get href() { return iloc.href; },
      set href(v) { iloc = parseUrlParts(String(v), iloc.href); },
      get protocol() { return iloc.protocol; },
      get host() { return iloc.host; },
      get hostname() { return iloc.hostname; },
      get port() { return iloc.port; },
      get pathname() { return iloc.pathname; },
      set pathname(v) { try { const u = new G.URL(iloc.href); u.pathname = String(v); iloc = parseUrlParts(u.href); } catch (_) {} },
      get search() { return iloc.search; },
      set search(v) { try { const u = new G.URL(iloc.href); u.search = String(v); iloc = parseUrlParts(u.href); } catch (_) {} },
      get hash() { return iloc.hash; },
      set hash(v) {
        const prev = iloc.href;
        try { const u = new G.URL(iloc.href); u.hash = String(v); iloc = parseUrlParts(u.href); } catch (_) {}
        if (prev !== iloc.href) {
          const ev = new G.Event('hashchange');
          ev.oldURL = prev; ev.newURL = iloc.href;
          iwinProxy.dispatchEvent(ev);
        }
      },
      get origin() { return iloc.origin; },
      ancestorOrigins: [_loc.origin],
      assign(u) { iloc = parseUrlParts(String(u), iloc.href); },
      replace(u) { iloc = parseUrlParts(String(u), iloc.href); },
      reload() {},
      toString() { return iloc.href; }
    };
    let iHistLen = 1, iHistState = null;
    const iHist = _makeHistory(
      () => iHistLen,
      () => iHistState,
      function pushState(st, _u, url) { iHistState = st === undefined ? null : st; iHistLen++; if (url) iloc = parseUrlParts(String(url), iloc.href); },
      function replaceState(st, _u, url) { iHistState = st === undefined ? null : st; if (url) iloc = parseUrlParts(String(url), iloc.href); }
    );
    const iListeners = new Map();
    const _iPerfNowBase = () => Math.max((G.performance && G.performance.now) ? G.performance.now() : 0, Number(G.__brwsr_raf_clock) || 0);
    const _iOrigin = _iPerfNowBase();
    const _iPerf = {
      get timeOrigin() { return ((G.performance && G.performance.timeOrigin) || Date.now()) + _iOrigin; },
      now() { return Math.max(0, _iPerfNowBase() - _iOrigin); },
      mark(n, o) { return G.performance ? G.performance.mark(n, o) : undefined; },
      measure(n, s, e) { return G.performance ? G.performance.measure(n, s, e) : undefined; },
      getEntries() { return G.performance ? G.performance.getEntries() : []; },
      getEntriesByName(n, t) { return G.performance ? G.performance.getEntriesByName(n, t) : []; },
      getEntriesByType(t) { return G.performance ? G.performance.getEntriesByType(t) : []; },
      clearMarks(n) { if (G.performance) G.performance.clearMarks(n); },
      clearMeasures(n) { if (G.performance) G.performance.clearMeasures(n); },
      get timing() { return G.performance ? G.performance.timing : {}; },
      get navigation() { return G.performance ? G.performance.navigation : {}; }
    };
    const own = {
      document: d,
      location: ilocObj,
      history: iHist,
      performance: _iPerf,
      requestAnimationFrame(cb) {
        if (typeof cb !== 'function') return 0;
        return G.requestAnimationFrame(() => cb(_iPerf.now()));
      },
      cancelAnimationFrame(id) { return G.cancelAnimationFrame(id); },
      parent: G,
      top: G,
      frameElement: iframe,
      frames: null,
      name: iframe.getAttribute('name') || '',
      innerWidth: parseInt(iframe.getAttribute('width'), 10) || 800,
      innerHeight: parseInt(iframe.getAttribute('height'), 10) || 600,
      outerWidth: parseInt(iframe.getAttribute('width'), 10) || 800,
      outerHeight: parseInt(iframe.getAttribute('height'), 10) || 600,
      devicePixelRatio: _dpr,
      scrollX: 0, scrollY: 0, pageXOffset: 0, pageYOffset: 0,
      scrollTo(x, y) {
        if (x && typeof x === 'object') { own.scrollX = own.pageXOffset = +x.left || 0; own.scrollY = own.pageYOffset = +x.top || 0; }
        else { own.scrollX = own.pageXOffset = +x || 0; own.scrollY = own.pageYOffset = +y || 0; }
      },
      scrollBy(dx, dy) { own.scrollTo(own.scrollX + (+dx || 0), own.scrollY + (+dy || 0)); },
      scroll(x, y) { own.scrollTo(x, y); },
      focus() {}, blur() {}, close() {},
      addEventListener(type, fn, opts) {
        if (typeof fn !== 'function' && !(fn && typeof fn.handleEvent === 'function')) return;
        const k = String(type || '');
        if (!iListeners.has(k)) iListeners.set(k, []);
        const arr = iListeners.get(k);
        if (!arr.some(e => e.fn === fn)) arr.push({ fn, once: !!(opts && opts.once) });
      },
      removeEventListener(type, fn) {
        const k = String(type || '');
        const arr = iListeners.get(k);
        if (!arr) return;
        const idx = arr.findIndex(e => e.fn === fn);
        if (idx >= 0) arr.splice(idx, 1);
      },
      dispatchEvent(ev) {
        if (!ev) return true;
        const k = String(ev.type || '');
        ev.target = ev.target || iwinProxy;
        ev.currentTarget = iwinProxy;
        const onProp = own['on' + k];
        if (typeof onProp === 'function') {
          try { onProp.call(iwinProxy, ev); } catch (_) {}
        }
        const arr = iListeners.get(k);
        if (arr) {
          const snap = arr.slice();
          for (let i = 0; i < snap.length; i++) {
            const entry = snap[i];
            if (entry.once) own.removeEventListener(k, entry.fn);
            try {
              if (typeof entry.fn === 'function') entry.fn.call(iwinProxy, ev);
              else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
            } catch (_) {}
          }
        }
        return !ev.defaultPrevented;
      },
      postMessage(data, targetOrigin, transfer) {
        let originArg = '*';
        let ports = [];
        if (targetOrigin && typeof targetOrigin === 'object') {
          originArg = targetOrigin.targetOrigin !== undefined ? String(targetOrigin.targetOrigin) : '/';
          if (Array.isArray(targetOrigin.transfer)) ports = targetOrigin.transfer.slice();
        } else {
          if (targetOrigin !== undefined) originArg = String(targetOrigin);
          if (Array.isArray(transfer)) ports = transfer.slice();
        }
        if (originArg !== '*' && originArg !== '/' && iloc.origin && iloc.origin !== 'null' && originArg !== iloc.origin) return;
        let cloned = data;
        try { if (typeof G.structuredClone === 'function') cloned = G.structuredClone(data); } catch (_) {}
        G.setTimeout(() => {
          const ev = new G.MessageEvent('message', { data: cloned, origin: _loc.origin, source: G, ports });
          iwinProxy.dispatchEvent(ev);
        }, 0);
      }
    };
    own._brwsr_own = own;
    const iwinProxy = new Proxy(own, {
      get(target, prop) {
        if (prop in target) return target[prop];
        const v = G[prop];
        if (typeof v === 'function' && !(v.prototype && Object.keys(v.prototype).length >= 0 && /^[A-Z]/.test(String(prop)))) {
          if (prop === 'setTimeout' || prop === 'clearTimeout' || prop === 'setInterval' || prop === 'clearInterval' ||
              prop === 'requestAnimationFrame' || prop === 'cancelAnimationFrame' || prop === 'queueMicrotask' ||
              prop === 'getComputedStyle' || prop === 'matchMedia' || prop === 'fetch' || prop === 'atob' || prop === 'btoa') {
            return v.bind(G);
          }
        }
        return v;
      },
      set(target, prop, value) {
        target[prop] = value;
        return true;
      },
      has(target, prop) {
        return (prop in target) || (prop in G);
      }
    });
    own.window = iwinProxy;
    own.self = iwinProxy;
    own.globalThis = iwinProxy;
    own.frames = iwinProxy;
    try {
      d.defaultView = iwinProxy;
      d.location = ilocObj;
      d.URL = ilocObj.href;
      d.documentURI = ilocObj.href;
      if (!d.readyState) d.readyState = 'interactive';
      if (!d.compatMode) d.compatMode = 'CSS1Compat';
      if (!d.visibilityState) d.visibilityState = 'visible';
      if (d.hidden === undefined) d.hidden = false;
      if (d.cookie === undefined) d.cookie = '';
      if (!d.styleSheets) d.styleSheets = [];
      if (!d.implementation) d.implementation = G.document ? G.document.implementation : {};
      if (!d.createEvent) d.createEvent = G.document ? G.document.createEvent.bind(d) : function(t) { return new G.Event(t || ''); };
      if (!d.createRange) d.createRange = function() { return new G.Range(); };
      if (!d.getSelection) d.getSelection = function() { return G.document ? G.document.getSelection() : null; };
      if (!d.hasFocus) d.hasFocus = function() { return true; };
      if (!d.open) d.open = function() { if (d.body) d.body.innerHTML = ''; return d; };
      if (!d.close) d.close = function() {};
      if (!d.write) d.write = function(s) {
        if (typeof G.__brwsr_iframe_write === 'function') G.__brwsr_iframe_write(d, String(s || ''));
        else if (d.body) d.body.insertAdjacentHTML('beforeend', String(s || ''));
      };
      if (!d.writeln) d.writeln = function(s) { d.write(String(s || '') + '\n'); };
      if (G.HTMLDocument && G.HTMLDocument.prototype) Object.setPrototypeOf(d, G.HTMLDocument.prototype);
    } catch (_) {}
    iframe._brwsr_cw = iwinProxy;
    iframe._brwsr_cw_own = own;
    iframe._brwsr_cw_doc = d;
    iframe._brwsr_cw_loc = ilocObj;
    return iwinProxy;
  };
  if (_coarse) {
    G.ontouchstart = null;
    G.ontouchmove = null;
    G.ontouchend = null;
    G.ontouchcancel = null;
  }

  // --- screen, viewport, visualViewport & matchMedia ---
  G.screen = {
    width: _vw, height: _vh,
    availWidth: _vw, availHeight: _vh,
    availLeft: 0, availTop: 0,
    colorDepth: 24, pixelDepth: 24,
    orientation: { type: _vw >= _vh ? 'landscape-primary' : 'portrait-primary', angle: 0, addEventListener() {}, removeEventListener() {} }
  };
  G.devicePixelRatio = _dpr;
  class VisualViewport extends G.EventTarget {
    constructor(w, h) {
      super();
      this.offsetLeft = 0; this.offsetTop = 0;
      this.pageLeft = 0; this.pageTop = 0;
      this.width = w; this.height = h;
      this.scale = 1;
      this.onresize = null; this.onscroll = null;
    }
  }
  G.VisualViewport = VisualViewport;
  G.visualViewport = new VisualViewport(_vw, _vh);
  class Touch {
    constructor(init) {
      const o = init || {};
      this.identifier = o.identifier || 0;
      this.target = o.target || null;
      this.clientX = o.clientX || 0; this.clientY = o.clientY || 0;
      this.pageX = o.pageX !== undefined ? o.pageX : this.clientX;
      this.pageY = o.pageY !== undefined ? o.pageY : this.clientY;
      this.screenX = o.screenX !== undefined ? o.screenX : this.clientX;
      this.screenY = o.screenY !== undefined ? o.screenY : this.clientY;
      this.radiusX = o.radiusX || 12; this.radiusY = o.radiusY || 12;
      this.rotationAngle = o.rotationAngle || 0; this.force = o.force || 1;
    }
  }
  class TouchEvent extends UIEvent {
    constructor(type, init) {
      super(type, init);
      const o = init || {};
      this.touches = Array.isArray(o.touches) ? o.touches : [];
      this.targetTouches = Array.isArray(o.targetTouches) ? o.targetTouches : [];
      this.changedTouches = Array.isArray(o.changedTouches) ? o.changedTouches : [];
      this.altKey = !!o.altKey; this.metaKey = !!o.metaKey;
      this.ctrlKey = !!o.ctrlKey; this.shiftKey = !!o.shiftKey;
    }
  }
  G.Touch = Touch;
  G.TouchEvent = TouchEvent;
  G.scrollX = 0; G.scrollY = 0; G.pageXOffset = 0; G.pageYOffset = 0;
  G.screenX = 0; G.screenY = 0; G.screenLeft = 0; G.screenTop = 0;
  G.top = G; G.parent = G; G.frames = G; G.frameElement = null; G.opener = null; G.name = '';
  G.isSecureContext = locationObj.protocol === 'https:';
  G.scroll = function() {}; G.scrollTo = function() {}; G.scrollBy = function() {};
  G.open = function() { return null; }; G.close = function() {};
  G.focus = function() {}; G.blur = function() {};
  G.alert = function() {}; G.confirm = function() { return false; };
  G.prompt = function() { return null; }; G.print = function() {};
  const _cssInitialDefaults = {
    'padding': '0px', 'padding-top': '0px', 'padding-right': '0px', 'padding-bottom': '0px', 'padding-left': '0px',
    'margin': '0px', 'margin-top': '0px', 'margin-right': '0px', 'margin-bottom': '0px', 'margin-left': '0px',
    'border-top-width': '0px', 'border-right-width': '0px', 'border-bottom-width': '0px', 'border-left-width': '0px',
    'top': 'auto', 'right': 'auto', 'bottom': 'auto', 'left': 'auto',
    'display': 'block', 'position': 'static', 'visibility': 'visible', 'opacity': '1',
    'background-color': 'rgba(0, 0, 0, 0)', 'color': 'rgb(0, 0, 0)',
    'font-size': '16px', 'line-height': 'normal', 'transform': 'none', 'z-index': 'auto',
    'overflow': 'visible', 'overflow-x': 'visible', 'overflow-y': 'visible', 'box-sizing': 'content-box'
  };
  function _camelToKebab(k) {
    return String(k).replace(/[A-Z]/g, m => '-' + m.toLowerCase());
  }
  function _readComputedStyleProp(el, ps, rawName) {
    const name = String(rawName || '');
    let k = name.startsWith('--') ? name : _camelToKebab(name);
    if (k === 'css-float') k = 'float';
    if (el && typeof G.__brwsr_computed_style === 'function') {
      const cv = G.__brwsr_computed_style(el, k, ps);
      if (cv !== undefined && cv !== null && cv !== '') return String(cv);
    }
    if (!ps && el && el.style) {
      const st = el.style;
      const v = st.getPropertyValue ? st.getPropertyValue(k) : st[rawName];
      if (v !== undefined && v !== null && v !== '') return String(v);
    }
    if (!ps && (k === 'width' || k === 'height') && el && typeof G.__brwsr_layout_rect === 'function') {
      const r = G.__brwsr_layout_rect(el);
      if (r) return Math.round(k === 'width' ? r[2] : r[3]) + 'px';
    }
    if (k in _cssInitialDefaults) return _cssInitialDefaults[k];
    return '';
  }
  const _ComputedStyleProto = Object.create(CSSStyleDeclaration.prototype);
  _ComputedStyleProto.getPropertyValue = function(name) { return _readComputedStyleProp(this._el, this._ps, name); };
  _ComputedStyleProto.setProperty = function() {};
  _ComputedStyleProto.removeProperty = function() { return ''; };
  _ComputedStyleProto.item = function() { return ''; };
  const _computedStyleHandler = {
    get(target, prop) {
      if (prop in target) return target[prop];
      if (typeof prop === 'symbol') return undefined;
      return _readComputedStyleProp(target._el, target._ps, prop);
    }
  };
  G.getComputedStyle = function(el, pseudo) {
    const base = Object.create(_ComputedStyleProto);
    base._el = el || null;
    base._ps = (pseudo !== undefined && pseudo !== null) ? String(pseudo) : '';
    return new Proxy(base, _computedStyleHandler);
  };
  class MediaQueryList extends G.EventTarget {
    constructor(media, matches) {
      super();
      this._media = String(media || '');
      this._matches = !!matches;
      this.onchange = null;
    }
    get media() { return this._media; }
    get matches() { return this._matches; }
    addListener(fn) {
      if (typeof fn === 'function') this.addEventListener('change', fn);
    }
    removeListener(fn) {
      if (typeof fn === 'function') this.removeEventListener('change', fn);
    }
  }
  G.MediaQueryList = MediaQueryList;
  G.matchMedia = function(q) {
    const qs = String(q || '');
    const m = _matchMediaNative ? !!_matchMediaNative(qs) : false;
    return new MediaQueryList(qs, m);
  };

  // --- performance & PerformanceObserver ---
  const _perf = G.performance || { now() { return Date.now(); } };
  const _timeOrigin = Date.now() - _perf.now();
  const _perfEntries = [];
  _perf.timeOrigin = _timeOrigin;
  _perf.mark = function(name, opts) {
    const e = { name: String(name), entryType: 'mark', startTime: _perf.now(), duration: 0, detail: (opts && opts.detail !== undefined) ? opts.detail : null };
    _perfEntries.push(e);
    return e;
  };
  _perf.measure = function(name, startOrOpts, endMark) {
    let start = 0, end = _perf.now();
    if (typeof startOrOpts === 'string') {
      for (let i = _perfEntries.length - 1; i >= 0; i--) {
        if (_perfEntries[i].name === startOrOpts) { start = _perfEntries[i].startTime; break; }
      }
    } else if (startOrOpts && typeof startOrOpts === 'object') {
      if (typeof startOrOpts.start === 'number') start = startOrOpts.start;
      if (typeof startOrOpts.end === 'number') end = startOrOpts.end;
    }
    if (typeof endMark === 'string') {
      for (let i = _perfEntries.length - 1; i >= 0; i--) {
        if (_perfEntries[i].name === endMark) { end = _perfEntries[i].startTime; break; }
      }
    }
    const e = { name: String(name), entryType: 'measure', startTime: start, duration: Math.max(0, end - start), detail: null };
    _perfEntries.push(e);
    return e;
  };
  _perf.clearMarks = function(name) {
    for (let i = _perfEntries.length - 1; i >= 0; i--)
      if (_perfEntries[i].entryType === 'mark' && (name === undefined || _perfEntries[i].name === name)) _perfEntries.splice(i, 1);
  };
  _perf.clearMeasures = function(name) {
    for (let i = _perfEntries.length - 1; i >= 0; i--)
      if (_perfEntries[i].entryType === 'measure' && (name === undefined || _perfEntries[i].name === name)) _perfEntries.splice(i, 1);
  };
  _perf.getEntries = function() { return _perfEntries.slice(); };
  _perf.getEntriesByType = function(t) { return _perfEntries.filter(e => e.entryType === t); };
  _perf.getEntriesByName = function(n, t) { return _perfEntries.filter(e => e.name === n && (t === undefined || e.entryType === t)); };
  const _navStart = Math.floor(_timeOrigin);
  _perf.timing = {
    navigationStart: _navStart, fetchStart: _navStart, domainLookupStart: _navStart, domainLookupEnd: _navStart,
    connectStart: _navStart, connectEnd: _navStart, requestStart: _navStart, responseStart: _navStart,
    responseEnd: _navStart, domLoading: _navStart, domInteractive: _navStart,
    domContentLoadedEventStart: _navStart, domContentLoadedEventEnd: _navStart, domComplete: _navStart,
    loadEventStart: _navStart, loadEventEnd: _navStart
  };
  _perf.navigation = { type: 0, redirectCount: 0 };
  class PerformanceEntry {
    constructor(name, entryType, startTime, duration) {
      this.name = String(name || '');
      this.entryType = String(entryType || '');
      this.startTime = Number(startTime) || 0;
      this.duration = Number(duration) || 0;
    }
    toJSON() {
      return { name: this.name, entryType: this.entryType, startTime: this.startTime, duration: this.duration };
    }
  }
  class PerformanceMark extends PerformanceEntry {}
  class PerformanceMeasure extends PerformanceEntry {}
  class PerformanceResourceTiming extends PerformanceEntry {}
  class PerformanceNavigationTiming extends PerformanceResourceTiming {}
  class PerformanceObserverEntryList {
    constructor(entries) { this._entries = Array.isArray(entries) ? entries.slice() : []; }
    getEntries() { return this._entries.slice(); }
    getEntriesByType(t) { return this._entries.filter(e => e && e.entryType === t); }
    getEntriesByName(n, t) { return this._entries.filter(e => e && e.name === n && (t === undefined || e.entryType === t)); }
  }
  G.PerformanceEntry = PerformanceEntry;
  G.PerformanceMark = PerformanceMark;
  G.PerformanceMeasure = PerformanceMeasure;
  G.PerformanceResourceTiming = PerformanceResourceTiming;
  G.PerformanceNavigationTiming = PerformanceNavigationTiming;
  G.PerformanceObserverEntryList = PerformanceObserverEntryList;

  class Performance extends G.EventTarget {
    getEntries() { return _perfEntries.slice(); }
    getEntriesByType(t) { return _perfEntries.filter(e => e.entryType === t); }
    getEntriesByName(n, t) { return _perfEntries.filter(e => e.name === n && (t === undefined || e.entryType === t)); }
    setResourceTimingBufferSize() {}
    clearResourceTimings() {}
  }
  G.Performance = Performance;
  Object.setPrototypeOf(_perf, Performance.prototype);
  G.performance = _perf;

  class PerformanceObserver {
    constructor(cb) { this._cb = cb; }
    observe() {}
    disconnect() {}
    takeRecords() { return []; }
  }
  PerformanceObserver.supportedEntryTypes = ['mark', 'measure', 'resource', 'navigation'];
  G.PerformanceObserver = PerformanceObserver;

  // Materialize & bind Web platform globals onto window/globalThis
  try {
    if (typeof TextEncoder === 'function' && !G.TextEncoder) G.TextEncoder = TextEncoder;
    if (typeof DOMException === 'function' && !G.DOMException) G.DOMException = DOMException;
  } catch (_) {}

  // WHATWG Encoding Standard TextDecoder supporting utf-8, utf-16le, utf-16be, and windows-1252
  (function() {
    let _NativeTD = null;
    try { if (typeof TextDecoder === 'function') _NativeTD = TextDecoder; } catch (_) {}
    const _w1252 = [
      0x20AC,0x0081,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,
      0x02C6,0x2030,0x0160,0x2039,0x0152,0x008D,0x017D,0x008F,
      0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,
      0x02DC,0x2122,0x0161,0x203A,0x0153,0x009D,0x017E,0x0178
    ];
    function _normEncLabel(label) {
      const s = (label === undefined ? 'utf-8' : String(label)).trim().toLowerCase();
      if (s === 'utf-8' || s === 'utf8' || s === 'unicode-1-1-utf-8' || s === 'unicode11utf8' ||
          s === 'unicode20utf8' || s === 'x-unicode20utf8') return 'utf-8';
      if (s === 'utf-16le' || s === 'utf-16' || s === 'ucs-2' || s === 'unicode' ||
          s === 'unicodefeff' || s === 'csunicode' || s === 'iso-10646-ucs-2') return 'utf-16le';
      if (s === 'utf-16be' || s === 'unicodefffe') return 'utf-16be';
      if (s === 'windows-1252' || s === 'cp1252' || s === 'x-cp1252' || s === 'latin1' ||
          s === 'iso-8859-1' || s === 'iso8859-1' || s === 'iso88591' || s === 'iso_8859-1' ||
          s === 'iso_8859-1:1987' || s === 'l1' || s === 'ascii' || s === 'us-ascii' ||
          s === 'ansi_x3.4-1968' || s === 'ibm819' || s === 'cp819' || s === 'csisolatin1') return 'windows-1252';
      throw new RangeError('Unsupported TextDecoder encoding: ' + s);
    }
    function _toU8(input) {
      if (input === undefined) return new Uint8Array(0);
      if (input instanceof ArrayBuffer || (typeof G.SharedArrayBuffer === 'function' && input instanceof G.SharedArrayBuffer)) {
        return new Uint8Array(input);
      }
      if (ArrayBuffer.isView(input)) {
        return new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
      }
      throw new TypeError('TextDecoder.decode requires a BufferSource');
    }
    class TextDecoder {
      constructor(label, options) {
        this._encoding = _normEncLabel(label);
        const o = options || {};
        this._fatal = !!o.fatal;
        this._ignoreBOM = !!o.ignoreBOM;
        this._bomSeen = false;
        this._pending = null;
        this._leadSurrogate = 0;
        this._native = (this._encoding === 'utf-8' && _NativeTD)
          ? new _NativeTD('utf-8', { fatal: this._fatal, ignoreBOM: this._ignoreBOM })
          : null;
      }
      get encoding() { return this._encoding; }
      get fatal() { return this._fatal; }
      get ignoreBOM() { return this._ignoreBOM; }
      decode(input, options) {
        const stream = !!(options && options.stream);
        let u8 = _toU8(input);
        const enc = this._encoding;
        if (enc === 'utf-8' && !stream && !this._pending && this._native) {
          if (this._bomSeen && !this._ignoreBOM) {
            const tmp = new _NativeTD('utf-8', { fatal: this._fatal, ignoreBOM: true });
            return tmp.decode(u8);
          }
          return this._native.decode(u8);
        }
        if (this._pending && this._pending.length > 0) {
          const merged = new Uint8Array(this._pending.length + u8.length);
          merged.set(this._pending, 0);
          merged.set(u8, this._pending.length);
          u8 = merged;
          this._pending = null;
        }
        let res = '';
        if (enc === 'windows-1252') {
          const chunks = [];
          for (let i = 0; i < u8.length; i++) {
            const b = u8[i];
            chunks.push(String.fromCharCode((b >= 0x80 && b <= 0x9F) ? _w1252[b - 0x80] : b));
          }
          res = chunks.join('');
        } else if (enc === 'utf-16le' || enc === 'utf-16be') {
          const le = (enc === 'utf-16le');
          let len = u8.length;
          if ((len & 1) !== 0) {
            if (stream) {
              this._pending = u8.slice(len - 1);
              len -= 1;
            } else {
              len -= 1;
              if (this._fatal) {
                this._bomSeen = false; this._leadSurrogate = 0;
                throw new TypeError('The encoded data was not valid for encoding ' + enc);
              }
            }
          }
          let i = 0;
          if (!this._bomSeen && !this._ignoreBOM && len >= 2) {
            const u0 = le ? (u8[0] | (u8[1] << 8)) : ((u8[0] << 8) | u8[1]);
            if (u0 === 0xFEFF) i = 2;
            this._bomSeen = true;
          } else if (len >= 2) {
            this._bomSeen = true;
          }
          const out = [];
          let lead = this._leadSurrogate;
          this._leadSurrogate = 0;
          for (; i < len; i += 2) {
            const cu = le ? (u8[i] | (u8[i + 1] << 8)) : ((u8[i] << 8) | u8[i + 1]);
            if (lead) {
              if (cu >= 0xDC00 && cu <= 0xDFFF) {
                out.push(String.fromCharCode(lead, cu));
                lead = 0;
                continue;
              }
              if (this._fatal) {
                this._bomSeen = false;
                throw new TypeError('The encoded data was not valid for encoding ' + enc);
              }
              out.push('\uFFFD');
              lead = 0;
            }
            if (cu >= 0xD800 && cu <= 0xDBFF) {
              lead = cu;
            } else if (cu >= 0xDC00 && cu <= 0xDFFF) {
              if (this._fatal) {
                this._bomSeen = false;
                throw new TypeError('The encoded data was not valid for encoding ' + enc);
              }
              out.push('\uFFFD');
            } else {
              out.push(String.fromCharCode(cu));
            }
          }
          if (lead) {
            if (stream) {
              this._leadSurrogate = lead;
            } else if (this._fatal) {
              this._bomSeen = false;
              throw new TypeError('The encoded data was not valid for encoding ' + enc);
            } else {
              out.push('\uFFFD');
            }
          }
          if (!stream && (u8.length & 1) !== 0) out.push('\uFFFD');
          res = out.join('');
        } else {
          // utf-8 streaming / fallback path
          let cut = u8.length;
          if (stream && cut > 0) {
            // Walk back up to 3 bytes to detect an incomplete multi-byte UTF-8 sequence
            let back = 0;
            while (back < 3 && back < cut && (u8[cut - 1 - back] & 0xC0) === 0x80) back++;
            if (back < cut) {
              const b0 = u8[cut - 1 - back];
              let need = 1;
              if ((b0 & 0xE0) === 0xC0) need = 2;
              else if ((b0 & 0xF0) === 0xE0) need = 3;
              else if ((b0 & 0xF8) === 0xF0) need = 4;
              if (need > 1 && (back + 1) < need) {
                cut -= (back + 1);
                this._pending = u8.slice(cut);
              }
            }
          }
          const slice = (cut < u8.length) ? u8.subarray(0, cut) : u8;
          if (this._native) {
            const dec = (this._bomSeen && !this._ignoreBOM)
              ? new _NativeTD('utf-8', { fatal: this._fatal, ignoreBOM: true })
              : this._native;
            res = dec.decode(slice);
            if (slice.length > 0) this._bomSeen = true;
          } else {
            res = _bytesToUtf8(slice);
          }
        }
        if (!stream) {
          this._bomSeen = false;
          this._pending = null;
          this._leadSurrogate = 0;
        }
        return res;
      }
    }
    G.TextDecoder = TextDecoder;
  })();
  if (typeof G.DOMException !== 'function') {
    class DOMException extends Error {
      constructor(message, name) {
        super(message !== undefined ? String(message) : '');
        this.name = name !== undefined ? String(name) : 'Error';
      }
    }
    G.DOMException = DOMException;
  }

  // --- Full structuredClone(value) with circular reference support ---
  (function() {
    let nativeSC = null;
    try { if (typeof structuredClone === 'function') nativeSC = structuredClone; } catch (_) {}
    function _jsStructuredClone(val, seen) {
      if (val === null || val === undefined || typeof val !== 'object') {
        if (typeof val === 'function' || typeof val === 'symbol')
          throw new G.DOMException('Value could not be cloned', 'DataCloneError');
        return val;
      }
      if (seen.has(val)) return seen.get(val);
      if (val instanceof Date) { const d = new Date(val.getTime()); seen.set(val, d); return d; }
      if (val instanceof RegExp) { const r = new RegExp(val.source, val.flags); r.lastIndex = val.lastIndex; seen.set(val, r); return r; }
      if (val instanceof ArrayBuffer) { const ab = val.slice(0); seen.set(val, ab); return ab; }
      if (ArrayBuffer.isView(val)) {
        const ab = _jsStructuredClone(val.buffer, seen);
        const Ctor = val.constructor;
        const view = (val instanceof DataView)
          ? new DataView(ab, val.byteOffset, val.byteLength)
          : new Ctor(ab, val.byteOffset, val.length);
        seen.set(val, view);
        return view;
      }
      if (val instanceof Map) {
        const m = new Map();
        seen.set(val, m);
        for (const [k, v] of val.entries()) m.set(_jsStructuredClone(k, seen), _jsStructuredClone(v, seen));
        return m;
      }
      if (val instanceof Set) {
        const s = new Set();
        seen.set(val, s);
        for (const v of val.values()) s.add(_jsStructuredClone(v, seen));
        return s;
      }
      if (Array.isArray(val)) {
        const a = new Array(val.length);
        seen.set(val, a);
        for (let i = 0; i < val.length; i++) if (i in val) a[i] = _jsStructuredClone(val[i], seen);
        return a;
      }
      if (val instanceof Error) {
        const e = new (val.constructor || Error)(val.message);
        e.name = val.name;
        if (val.stack) e.stack = val.stack;
        seen.set(val, e);
        return e;
      }
      const out = {};
      seen.set(val, out);
      for (const k of Object.keys(val)) out[k] = _jsStructuredClone(val[k], seen);
      return out;
    }
    G.structuredClone = nativeSC || function structuredClone(value) {
      return _jsStructuredClone(value, new Map());
    };
  })();

  // --- Full AbortController & AbortSignal ---
  try {
    if (typeof AbortController === 'function') G.AbortController = AbortController;
    if (typeof AbortSignal === 'function') G.AbortSignal = AbortSignal;
  } catch (_) {}
  if (typeof G.AbortSignal !== 'function' || typeof G.AbortController !== 'function') {
    class AbortSignal extends G.EventTarget {
      constructor() {
        super();
        this.aborted = false;
        this.reason = undefined;
        this._onabort = null;
        this._deps = [];
      }
      get onabort() { return this._onabort; }
      set onabort(fn) { this._onabort = typeof fn === 'function' ? fn : null; }
      throwIfAborted() { if (this.aborted) throw this.reason; }
      _abort(reason) {
        if (this.aborted) return;
        this.aborted = true;
        this.reason = reason !== undefined ? reason : new G.DOMException('This operation was aborted', 'AbortError');
        const ev = new G.Event('abort');
        ev.target = this; ev.currentTarget = this;
        if (typeof this._onabort === 'function') this._onabort(ev);
        this.dispatchEvent(ev);
        const deps = this._deps.splice(0);
        for (const d of deps) d._abort(this.reason);
      }
      static abort(reason) {
        const s = new AbortSignal();
        s.aborted = true;
        s.reason = reason !== undefined ? reason : new G.DOMException('This operation was aborted', 'AbortError');
        return s;
      }
      static timeout(ms) {
        const n = Number(ms);
        if (!isFinite(n) || n < 0) throw new TypeError('AbortSignal.timeout requires a non-negative finite number');
        const s = new AbortSignal();
        G.setTimeout(() => s._abort(new G.DOMException('The operation was aborted due to timeout', 'TimeoutError')), n);
        return s;
      }
      static any(signals) {
        const out = new AbortSignal();
        for (const sig of signals || []) {
          if (!sig) continue;
          if (sig.aborted) { out.aborted = true; out.reason = sig.reason; return out; }
          if (Array.isArray(sig._deps)) sig._deps.push(out);
          else if (typeof sig.addEventListener === 'function') sig.addEventListener('abort', () => out._abort(sig.reason), { once: true });
        }
        return out;
      }
    }
    class AbortController {
      constructor() { this.signal = new AbortSignal(); }
      abort(reason) { this.signal._abort(reason); }
    }
    G.AbortSignal = AbortSignal;
    G.AbortController = AbortController;
  }

  // --- Real Async MessageChannel / MessagePort & BroadcastChannel ---
  function _safeCloneMsg(msg) {
    if (msg === null || msg === undefined || typeof msg !== 'object') return msg;
    try { return G.structuredClone(msg); } catch (_) { return msg; }
  }
  class MessagePort extends G.EventTarget {
    constructor() {
      super();
      this._peer = null;
      this._queue = [];
      this._started = false;
      this._closed = false;
      this._scheduled = false;
      this._onmessage = null;
      this._onmessageerror = null;
    }
    get onmessage() { return this._onmessage; }
    set onmessage(fn) {
      if (this._onmessage) this.removeEventListener('message', this._onmessage);
      this._onmessage = typeof fn === 'function' ? fn : null;
      if (this._onmessage) {
        this.addEventListener('message', this._onmessage);
        this.start();
      }
    }
    get onmessageerror() { return this._onmessageerror; }
    set onmessageerror(fn) {
      if (this._onmessageerror) this.removeEventListener('messageerror', this._onmessageerror);
      this._onmessageerror = typeof fn === 'function' ? fn : null;
      if (this._onmessageerror) this.addEventListener('messageerror', this._onmessageerror);
    }
    start() {
      if (this._closed) return;
      this._started = true;
      if (this._queue.length > 0) this._schedule();
    }
    _schedule() {
      if (this._scheduled || this._closed || !this._started || this._queue.length === 0) return;
      this._scheduled = true;
      G.setTimeout(() => {
        this._scheduled = false;
        if (this._closed || !this._started || this._queue.length === 0) return;
        // HTML5 §9.3.2: deliver one queued port message per task so microtasks
        // drain between messages and re-entrant postMessage() schedules a new task.
        const item = this._queue.shift();
        try {
          const ev = new MessageEvent('message', { data: item.data, origin: '', source: null, ports: item.ports });
          this.dispatchEvent(ev);
        } finally {
          if (!this._closed && this._started && this._queue.length > 0) this._schedule();
        }
      }, 0);
    }
    postMessage(msg, transfer) {
      if (this._closed || !this._peer || this._peer._closed) return;
      const cloned = _safeCloneMsg(msg);
      const ports = Array.isArray(transfer) ? transfer.filter(x => x instanceof MessagePort) : [];
      this._peer._queue.push({ data: cloned, ports });
      if (this._peer._started) this._peer._schedule();
    }
    close() {
      this._closed = true;
      this._queue.length = 0;
    }
    ref() { return this; }
    unref() { return this; }
  }
  class MessageChannel {
    constructor() {
      this.port1 = new MessagePort();
      this.port2 = new MessagePort();
      this.port1._peer = this.port2;
      this.port2._peer = this.port1;
    }
  }
  const _bcRegistry = new Map();
  class BroadcastChannel extends G.EventTarget {
    constructor(name) {
      super();
      this.name = String(name);
      this._closed = false;
      this._onmessage = null;
      this._onmessageerror = null;
      let set = _bcRegistry.get(this.name);
      if (!set) { set = new Set(); _bcRegistry.set(this.name, set); }
      set.add(this);
    }
    get onmessage() { return this._onmessage; }
    set onmessage(fn) {
      if (this._onmessage) this.removeEventListener('message', this._onmessage);
      this._onmessage = typeof fn === 'function' ? fn : null;
      if (this._onmessage) this.addEventListener('message', this._onmessage);
    }
    get onmessageerror() { return this._onmessageerror; }
    set onmessageerror(fn) {
      if (this._onmessageerror) this.removeEventListener('messageerror', this._onmessageerror);
      this._onmessageerror = typeof fn === 'function' ? fn : null;
      if (this._onmessageerror) this.addEventListener('messageerror', this._onmessageerror);
    }
    postMessage(msg) {
      if (this._closed) throw new G.DOMException('Channel is closed', 'InvalidStateError');
      const set = _bcRegistry.get(this.name);
      if (!set) return;
      const targets = [];
      for (const ch of set) if (ch !== this && !ch._closed) targets.push(ch);
      const origin = (G.location && G.location.origin) ? G.location.origin : '';
      for (const dst of targets) {
        const cloned = _safeCloneMsg(msg);
        G.setTimeout(() => {
          if (dst._closed) return;
          const ev = new MessageEvent('message', { data: cloned, origin, source: null, ports: [] });
          dst.dispatchEvent(ev);
        }, 0);
      }
    }
    close() {
      if (this._closed) return;
      this._closed = true;
      const set = _bcRegistry.get(this.name);
      if (set) { set.delete(this); if (set.size === 0) _bcRegistry.delete(this.name); }
    }
    ref() { return this; }
    unref() { return this; }
  }
  G.MessagePort = MessagePort;
  G.MessageChannel = MessageChannel;
  G.BroadcastChannel = BroadcastChannel;

  // --- RFC 6455 WebSocket & WHATWG Server-Sent Events (EventSource) ---
  const _wsRegistry = new Map();
  G.__brwsr_ws_dispatch = function(id, kind, data, code, reason) {
    const ws = _wsRegistry.get(id);
    if (!ws) return;
    if (kind === 'message') {
      const ev = new G.Event('message');
      ev.data = data;
      ev.origin = ws.url;
      ws.dispatchEvent(ev);
      if (typeof ws.onmessage === 'function') ws.onmessage(ev);
    } else if (kind === 'close') {
      ws.readyState = 3;
      _wsRegistry.delete(id);
      const ev = new G.Event('close');
      ev.code = code || 1000;
      ev.reason = reason || '';
      ev.wasClean = (ev.code === 1000);
      ws.dispatchEvent(ev);
      if (typeof ws.onclose === 'function') ws.onclose(ev);
    } else if (kind === 'error') {
      const ev = new G.Event('error');
      ws.dispatchEvent(ev);
      if (typeof ws.onerror === 'function') ws.onerror(ev);
    }
  };

  class WebSocket extends G.EventTarget {
    constructor(url, protocols) {
      super();
      this.url = String(url || '');
      this.readyState = 0; // CONNECTING
      this.bufferedAmount = 0;
      this.extensions = '';
      this.protocol = '';
      this.binaryType = 'arraybuffer';
      this.onopen = null; this.onmessage = null; this.onerror = null; this.onclose = null;
      this._id = 0;
      const prot = Array.isArray(protocols) ? protocols.join(', ') : (protocols ? String(protocols) : '');
      const origin = (G.location && G.location.origin) ? G.location.origin : '';
      if (typeof G.__brwsr_ws_open === 'function') {
        const res = G.__brwsr_ws_open(this.url, origin, prot);
        if (res && res.id > 0) {
          this._id = res.id;
          this.protocol = res.protocol || '';
          _wsRegistry.set(this._id, this);
          G.queueMicrotask(() => {
            if (this.readyState === 0) {
              this.readyState = 1; // OPEN
              const ev = new G.Event('open');
              this.dispatchEvent(ev);
              if (typeof this.onopen === 'function') this.onopen(ev);
            }
          });
          return;
        }
      }
      G.queueMicrotask(() => {
        this.readyState = 3; // CLOSED
        const e1 = new G.Event('error');
        this.dispatchEvent(e1);
        if (typeof this.onerror === 'function') this.onerror(e1);
        const e2 = new G.Event('close');
        e2.code = 1006; e2.reason = ''; e2.wasClean = false;
        this.dispatchEvent(e2);
        if (typeof this.onclose === 'function') this.onclose(e2);
      });
    }
    send(data) {
      if (this.readyState !== 1 || !this._id) throw new Error('WebSocket is not open');
      if (typeof G.__brwsr_ws_send === 'function') G.__brwsr_ws_send(this._id, data);
    }
    close(code, reason) {
      if (this.readyState === 3) return;
      this.readyState = 2;
      if (this._id && typeof G.__brwsr_ws_close === 'function') {
        G.__brwsr_ws_close(this._id, code !== undefined ? (code | 0) : 1000, reason ? String(reason) : '');
      }
      _wsRegistry.delete(this._id);
      this.readyState = 3;
      const ev = new G.Event('close');
      ev.code = code !== undefined ? (code | 0) : 1000;
      ev.reason = reason ? String(reason) : '';
      ev.wasClean = true;
      this.dispatchEvent(ev);
      if (typeof this.onclose === 'function') this.onclose(ev);
    }
  }
  WebSocket.CONNECTING = 0; WebSocket.OPEN = 1; WebSocket.CLOSING = 2; WebSocket.CLOSED = 3;
  WebSocket.prototype.CONNECTING = 0; WebSocket.prototype.OPEN = 1; WebSocket.prototype.CLOSING = 2; WebSocket.prototype.CLOSED = 3;
  G.WebSocket = WebSocket;

  class EventSource extends G.EventTarget {
    constructor(url, init) {
      super();
      let resolved = String(url || '');
      try { resolved = new URL(resolved, G.location.href).href; } catch (_) {}
      this.url = resolved;
      this.withCredentials = !!(init && init.withCredentials);
      this.readyState = 0; // CONNECTING
      this.onopen = null; this.onmessage = null; this.onerror = null;
      this._closed = false;
      G.queueMicrotask(() => {
        if (this._closed) return;
        if (typeof G.__brwsr_fetch === 'function' && typeof G.__brwsr_parse_sse === 'function') {
          const r = G.__brwsr_fetch('GET', this.url, [['Accept', 'text/event-stream']], '');
          if (this._closed) return;
          if (r && r.status >= 200 && r.status < 300) {
            this.readyState = 1; // OPEN
            const oev = new G.Event('open');
            this.dispatchEvent(oev);
            if (typeof this.onopen === 'function') this.onopen(oev);
            const events = G.__brwsr_parse_sse(r.body || '');
            if (Array.isArray(events)) {
              for (const item of events) {
                if (this._closed) break;
                const ev = new G.Event(item.type || 'message');
                ev.data = item.data || '';
                ev.lastEventId = item.lastEventId || '';
                ev.origin = this.url;
                this.dispatchEvent(ev);
                if (ev.type === 'message' && typeof this.onmessage === 'function') this.onmessage(ev);
              }
            }
            return;
          }
        }
        this.readyState = 2; // CLOSED
        const eev = new G.Event('error');
        this.dispatchEvent(eev);
        if (typeof this.onerror === 'function') this.onerror(eev);
      });
    }
    close() {
      this._closed = true;
      this.readyState = 2;
    }
  }
  EventSource.CONNECTING = 0; EventSource.OPEN = 1; EventSource.CLOSED = 2;
  EventSource.prototype.CONNECTING = 0; EventSource.prototype.OPEN = 1; EventSource.prototype.CLOSED = 2;
  G.EventSource = EventSource;

  // --- Scheduling: rAF, rIC, queueMicrotask ---
  let _nextAnimId = 1;
  const _animHandles = new Map();
  G.__brwsr_raf_clock = 0;
  G.requestAnimationFrame = function(cb) {
    if (typeof cb !== 'function') return 0;
    const id = _nextAnimId++;
    const h = G.setTimeout(() => {
      _animHandles.delete(id);
      const ts = Math.max(_perf.now(), Number(G.__brwsr_raf_clock) || 0);
      cb(ts);
    }, 16);
    _animHandles.set(id, h);
    return id;
  };
  G.cancelAnimationFrame = function(id) {
    const h = _animHandles.get(id);
    if (h !== undefined) { _animHandles.delete(id); G.clearTimeout(h); }
  };
  G.requestIdleCallback = function(cb, _opts) {
    if (typeof cb !== 'function') return 0;
    const id = _nextAnimId++;
    const h = G.setTimeout(() => {
      _animHandles.delete(id);
      const start = _perf.now();
      cb({ didTimeout: false, timeRemaining() { return Math.max(0, 50 - (_perf.now() - start)); } });
    }, 1);
    _animHandles.set(id, h);
    return id;
  };
  G.cancelIdleCallback = function(id) {
    const h = _animHandles.get(id);
    if (h !== undefined) { _animHandles.delete(id); G.clearTimeout(h); }
  };
  if (typeof G.queueMicrotask !== 'function') {
    G.queueMicrotask = function(cb) { Promise.resolve().then(cb); };
  }

  // --- Observers (W3C MutationObserver, ResizeObserver, IntersectionObserver) ---
  const _mutationObservers = new Set();
  const _resizeObservers = new Set();
  const _intersectionObservers = new Set();
  let _moFlushScheduled = false;

  function _flushMutationObservers() {
    _moFlushScheduled = false;
    for (const obs of _mutationObservers) {
      if (obs._records.length > 0) {
        const batch = obs._records.splice(0, obs._records.length);
        try { obs._cb(batch, obs); } catch (_e) {}
      }
    }
  }

  function _nodeContains(ancestor, node) {
    let cur = node;
    while (cur) {
      if (cur === ancestor) return true;
      cur = cur.parentNode;
    }
    return false;
  }

  G.__brwsr_on_mutation = function(type, target, attrName, oldValue, addedNode, removedNode) {
    if (_mutationObservers.size === 0 || !target) return;
    let queued = false;
    for (const obs of _mutationObservers) {
      let matched = null;
      for (const reg of obs._targets) {
        if (reg.target === target || (reg.subtree && _nodeContains(reg.target, target))) {
          if (type === 'attributes' && reg.attributes) {
            if (!reg.attributeFilter || reg.attributeFilter.indexOf(attrName) >= 0) { matched = reg; break; }
          } else if (type === 'childList' && reg.childList) {
            matched = reg; break;
          } else if (type === 'characterData' && reg.characterData) {
            matched = reg; break;
          }
        }
      }
      if (!matched) continue;
      obs._records.push({
        type: type,
        target: target,
        addedNodes: Array.isArray(addedNode) ? addedNode : (addedNode ? [addedNode] : []),
        removedNodes: Array.isArray(removedNode) ? removedNode : (removedNode ? [removedNode] : []),
        previousSibling: null,
        nextSibling: null,
        attributeName: type === 'attributes' ? attrName : null,
        attributeNamespace: null,
        oldValue: (type === 'attributes' && matched.attributeOldValue) ? oldValue
                : (type === 'characterData' && matched.characterDataOldValue) ? oldValue : null
      });
      queued = true;
    }
    if (queued && !_moFlushScheduled) {
      _moFlushScheduled = true;
      G.queueMicrotask(_flushMutationObservers);
    }
  };

  function _parseRootMargin(str, rw, rh) {
    const parts = String(str || '0px').trim().split(/\s+/).filter(Boolean);
    if (parts.length === 0) return [0, 0, 0, 0];
    const raw = parts.length === 1 ? [parts[0], parts[0], parts[0], parts[0]]
              : parts.length === 2 ? [parts[0], parts[1], parts[0], parts[1]]
              : parts.length === 3 ? [parts[0], parts[1], parts[2], parts[1]]
              : [parts[0], parts[1], parts[2], parts[3]];
    const toPx = (s, ref) => {
      if (s.endsWith('%')) {
        const v = parseFloat(s);
        return isFinite(v) ? (ref * v * 0.01) : 0;
      }
      const v = parseFloat(s);
      return isFinite(v) ? v : 0;
    };
    return [toPx(raw[0], rh), toPx(raw[1], rw), toPx(raw[2], rh), toPx(raw[3], rw)];
  }

  function _composedContains(ancestor, node) {
    let cur = node;
    while (cur) {
      if (cur === ancestor) return true;
      cur = cur.parentNode || cur.host || null;
    }
    return false;
  }

  function _evalIntersection(obs, vw, vh, fromLayout) {
    if (typeof G.__brwsr_layout_rect !== 'function') return;
    let baseRect;
    const hasElemRoot = !!(obs.root && obs.root !== G.document);
    if (hasElemRoot) {
      const rawRoot = G.__brwsr_layout_rect(obs.root);
      if (!rawRoot) return;
      baseRect = new DOMRect(rawRoot[0], rawRoot[1], rawRoot[2], rawRoot[3]);
    } else {
      baseRect = new DOMRect(0, 0, vw, vh);
    }
    const m = _parseRootMargin(obs.rootMargin, baseRect.width, baseRect.height);
    const rl = baseRect.left - m[3];
    const rt = baseRect.top - m[0];
    const rr = baseRect.right + m[1];
    const rb = baseRect.bottom + m[2];
    const rootRect = new DOMRect(rl, rt, Math.max(0, rr - rl), Math.max(0, rb - rt));
    const rootValid = (rr >= rl && rb >= rt);
    const entries = [];
    for (const [target, state] of Array.from(obs._targets.entries())) {
      const raw = G.__brwsr_layout_rect(target);
      if (!raw) {
        if (!fromLayout) continue;
        if (!state.had || state.isIntersecting) {
          state.had = true;
          state.isIntersecting = false;
          state.ratio = 0;
          state.thresholdIndex = 0;
          entries.push({
            target: target,
            isIntersecting: false,
            intersectionRatio: 0,
            boundingClientRect: new DOMRect(0, 0, 0, 0),
            rootBounds: rootRect,
            intersectionRect: new DOMRect(0, 0, 0, 0),
            time: G.performance ? G.performance.now() : 0
          });
        }
        continue;
      }
      const br = new DOMRect(raw[0], raw[1], raw[2], raw[3]);
      const inRoot = !hasElemRoot || _composedContains(obs.root, target);
      const ix0 = Math.max(br.left, rl);
      const iy0 = Math.max(br.top, rt);
      const ix1 = Math.min(br.right, rr);
      const iy1 = Math.min(br.bottom, rb);
      const iw = Math.max(0, ix1 - ix0);
      const ih = Math.max(0, iy1 - iy0);
      const isInt = inRoot && rootValid && (ix1 >= ix0 && iy1 >= iy0) &&
        (iw > 0 || ih > 0 || (br.width === 0 && br.height === 0 && br.left >= rl && br.left <= rr && br.top >= rt && br.top <= rb));
      const area = br.width * br.height;
      const ratio = !isInt ? 0 : (area > 0 ? Math.min(1, Math.max(0, (iw * ih) / area)) : 1);
      let tIdx = 0;
      if (isInt) {
        const ths = obs.thresholds || [0];
        for (let i = 0; i < ths.length; i++) {
          if (ths[i] === 0 ? true : ratio >= ths[i]) tIdx = i + 1;
        }
      }
      const prevTIdx = (state.thresholdIndex !== undefined) ? state.thresholdIndex : -1;
      if (!state.had || state.isIntersecting !== isInt || prevTIdx !== tIdx || Math.abs(state.ratio - ratio) >= 0.01) {
        state.had = true;
        state.isIntersecting = isInt;
        state.ratio = ratio;
        state.thresholdIndex = tIdx;
        entries.push({
          target: target,
          isIntersecting: isInt,
          intersectionRatio: ratio,
          boundingClientRect: br,
          rootBounds: rootRect,
          intersectionRect: isInt ? new DOMRect(ix0, iy0, iw, ih) : new DOMRect(0, 0, 0, 0),
          time: G.performance ? G.performance.now() : 0
        });
      }
    }
    if (entries.length > 0) {
      try { obs._cb(entries, obs); } catch (_e) {}
    }
  }

  function _evalResize(obs) {
    const entries = [];
    for (const [target, state] of Array.from(obs._targets.entries())) {
      if (typeof G.__brwsr_layout_rect !== 'function') continue;
      const raw = G.__brwsr_layout_rect(target);
      if (!raw) continue;
      const w = raw[2], h = raw[3];
      if (!state.had || state.w !== w || state.h !== h) {
        state.had = true;
        state.w = w;
        state.h = h;
        const rect = new DOMRect(0, 0, w, h);
        entries.push({
          target: target,
          contentRect: rect,
          borderBoxSize: [{ inlineSize: w, blockSize: h }],
          contentBoxSize: [{ inlineSize: w, blockSize: h }],
          devicePixelContentBoxSize: [{ inlineSize: Math.round(w * _dpr), blockSize: Math.round(h * _dpr) }]
        });
      }
    }
    if (entries.length > 0) {
      try { obs._cb(entries, obs); } catch (_e) {}
    }
  }

  G.__brwsr_check_observers = function(_sx, _sy, vw, vh) {
    for (const obs of Array.from(_resizeObservers)) _evalResize(obs);
    for (const obs of Array.from(_intersectionObservers)) _evalIntersection(obs, vw || G.innerWidth || 0, vh || G.innerHeight || 0, true);
  };

  class IntersectionObserver {
    constructor(cb, opts) {
      this._cb = cb;
      this._targets = new Map();
      this.root = (opts && opts.root) || null;
      this.rootMargin = (opts && opts.rootMargin) ? String(opts.rootMargin) : '0px 0px 0px 0px';
      const rawTh = (opts && opts.threshold !== undefined)
        ? (Array.isArray(opts.threshold) ? opts.threshold.slice() : [opts.threshold])
        : [0];
      rawTh.sort((a, b) => a - b);
      this.thresholds = rawTh.length > 0 ? rawTh : [0];
    }
    observe(target) {
      if (!target) return;
      this._targets.set(target, { had: false, isIntersecting: false, ratio: -1, thresholdIndex: -1 });
      _intersectionObservers.add(this);
      G.queueMicrotask(() => _evalIntersection(this, G.innerWidth || 0, G.innerHeight || 0, false));
    }
    unobserve(target) {
      this._targets.delete(target);
      if (this._targets.size === 0) _intersectionObservers.delete(this);
    }
    disconnect() {
      this._targets.clear();
      _intersectionObservers.delete(this);
    }
    takeRecords() { return []; }
  }
  function _syncMoFilter() {
    if (typeof G.__brwsr_sync_mo === 'function') {
      let flags = 0;
      const directTargets = [];
      const subtreeTargets = [];
      for (const obs of _mutationObservers) {
        for (const reg of obs._targets) {
          if (reg.attributes) flags |= 1;
          if (reg.childList) flags |= 2;
          if (reg.characterData) flags |= 4;
          if (reg.subtree) subtreeTargets.push(reg.target);
          else directTargets.push(reg.target);
        }
      }
      G.__brwsr_sync_mo(flags, directTargets, subtreeTargets);
    } else if (typeof G.__brwsr_set_mo_active === 'function') {
      G.__brwsr_set_mo_active(_mutationObservers.size > 0);
    }
  }
  class MutationObserver {
    constructor(cb) {
      this._cb = cb;
      this._targets = [];
      this._records = [];
    }
    observe(target, opts) {
      if (!target) return;
      const o = opts || {};
      const attr = !!o.attributes || !!o.attributeOldValue || !!o.attributeFilter;
      const ch = !!o.childList;
      const cd = !!o.characterData || !!o.characterDataOldValue;
      this._targets.push({
        target: target,
        attributes: attr,
        childList: ch,
        characterData: cd,
        characterDataOldValue: !!o.characterDataOldValue,
        subtree: !!o.subtree,
        attributeOldValue: !!o.attributeOldValue,
        attributeFilter: Array.isArray(o.attributeFilter) ? o.attributeFilter : null
      });
      _mutationObservers.add(this);
      _syncMoFilter();
    }
    disconnect() {
      this._targets.length = 0;
      this._records.length = 0;
      _mutationObservers.delete(this);
      _syncMoFilter();
    }
    takeRecords() { return this._records.splice(0, this._records.length); }
  }
  class ResizeObserver {
    constructor(cb) {
      this._cb = cb;
      this._targets = new Map();
    }
    observe(target) {
      if (!target) return;
      this._targets.set(target, { had: false, w: -1, h: -1 });
      _resizeObservers.add(this);
      G.queueMicrotask(() => _evalResize(this));
    }
    unobserve(target) {
      this._targets.delete(target);
      if (this._targets.size === 0) _resizeObservers.delete(this);
    }
    disconnect() {
      this._targets.clear();
      _resizeObservers.delete(this);
    }
  }
  class ReportingObserver {
    constructor(cb) { this._cb = cb; }
    observe() {}
    disconnect() {}
    takeRecords() { return []; }
  }
  G.IntersectionObserver = IntersectionObserver;
  G.MutationObserver = MutationObserver;
  G.ResizeObserver = ResizeObserver;
  G.ReportingObserver = ReportingObserver;

  // --- Fetch / Headers / Request / Response / XHR / Blob / FormData / CSS ---
  class Headers {
    constructor(init) {
      this._m = new Map();
      if (init instanceof Headers) {
        init.forEach((v, k) => this.append(k, v));
      } else if (Array.isArray(init)) {
        for (const pair of init) if (pair && pair.length >= 2) this.append(pair[0], pair[1]);
      } else if (init && typeof init === 'object') {
        for (const k of Object.keys(init)) this.set(k, init[k]);
      }
    }
    get(k) { const s = String(k).toLowerCase(); return this._m.has(s) ? this._m.get(s) : null; }
    set(k, v) { this._m.set(String(k).toLowerCase(), String(v)); }
    has(k) { return this._m.has(String(k).toLowerCase()); }
    delete(k) { this._m.delete(String(k).toLowerCase()); }
    append(k, v) {
      const s = String(k).toLowerCase();
      this._m.set(s, this._m.has(s) ? (this._m.get(s) + ', ' + String(v)) : String(v));
    }
    forEach(cb, thisArg) { for (const [k, v] of this._m.entries()) cb.call(thisArg, v, k, this); }
    entries() { return this._m.entries(); }
    keys() { return this._m.keys(); }
    values() { return this._m.values(); }
    [Symbol.iterator]() { return this._m.entries(); }
  }
  function _bytesToUtf8(u8) {
    if (!u8 || u8.length === 0) return '';
    try { return new G.TextDecoder().decode(u8); } catch (_) {}
    let s = '';
    for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]);
    return s;
  }
  function _utf8ToBytes(str) {
    try { return new G.TextEncoder().encode(String(str)); } catch (_) {}
    const s = String(str);
    const u8 = new Uint8Array(s.length);
    for (let i = 0; i < s.length; i++) u8[i] = s.charCodeAt(i) & 0xFF;
    return u8;
  }
  G.__brwsr_bytes_to_utf8 = _bytesToUtf8;
  G.__brwsr_utf8_to_bytes = _utf8ToBytes;
  class Blob {
    constructor(parts, opts) {
      const chunks = [];
      let total = 0;
      if (Array.isArray(parts)) {
        for (let i = 0; i < parts.length; i++) {
          const p = parts[i];
          let u8 = null;
          if (p instanceof Blob) u8 = p._u8 || _utf8ToBytes(p._text || '');
          else if (p instanceof Uint8Array) u8 = p;
          else if (ArrayBuffer.isView(p)) u8 = new Uint8Array(p.buffer, p.byteOffset, p.byteLength);
          else if (p instanceof ArrayBuffer || (typeof G.SharedArrayBuffer === 'function' && p instanceof G.SharedArrayBuffer)) u8 = new Uint8Array(p);
          else u8 = _utf8ToBytes(String(p));
          chunks.push(u8);
          total += u8.length;
        }
      }
      const out = new Uint8Array(total);
      let off = 0;
      for (let i = 0; i < chunks.length; i++) { out.set(chunks[i], off); off += chunks[i].length; }
      this._u8 = out;
      this._ab = out.buffer;
      this._text = (total <= 4 * 1024 * 1024) ? _bytesToUtf8(out) : '';
      this.size = total;
      this.type = (opts && opts.type) ? String(opts.type) : '';
    }
    text() { return Promise.resolve(_bytesToUtf8(this._u8)); }
    arrayBuffer() { return Promise.resolve(G.__brwsr_crypto_copy_ab(this._u8)); }
    bytes() { return Promise.resolve(new Uint8Array(G.__brwsr_crypto_copy_ab(this._u8))); }
    stream() { return new G.ReadableStream(this._u8); }
    slice(start, end, type) {
      const s = start !== undefined ? Math.max(0, start < 0 ? this.size + start : start) : 0;
      const e = end !== undefined ? Math.min(this.size, end < 0 ? this.size + end : end) : this.size;
      return new Blob([this._u8.slice(s, Math.max(s, e))], { type: type || this.type });
    }
  }
  function _u8ToBase64(u8) {
    const tab = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
    let out = '';
    for (let i = 0; i < u8.length; i += 3) {
      const b0 = u8[i];
      const has1 = (i + 1) < u8.length;
      const has2 = (i + 2) < u8.length;
      const b1 = has1 ? u8[i + 1] : 0;
      const b2 = has2 ? u8[i + 2] : 0;
      const v = (b0 << 16) | (b1 << 8) | b2;
      out += tab[(v >> 18) & 63] + tab[(v >> 12) & 63] + (has1 ? tab[(v >> 6) & 63] : '=') + (has2 ? tab[v & 63] : '=');
    }
    return out;
  }
  class File extends Blob {
    constructor(parts, name, opts) {
      super(parts, opts);
      this.name = String(name !== undefined ? name : '');
      this.lastModified = (opts && opts.lastModified !== undefined) ? Number(opts.lastModified) : Date.now();
      this.webkitRelativePath = '';
    }
    get lastModifiedDate() { return new Date(this.lastModified); }
  }
  class FileReader extends G.EventTarget {
    constructor() {
      super();
      this.readyState = 0;
      this.result = null;
      this.error = null;
      this.onloadstart = null;
      this.onprogress = null;
      this.onload = null;
      this.onabort = null;
      this.onerror = null;
      this.onloadend = null;
      this._aborted = false;
    }
    _fire(type, loaded, total) {
      const ev = new ProgressEvent(type, { lengthComputable: total >= 0, loaded: loaded || 0, total: total || 0 });
      this.dispatchEvent(ev);
      const h = this['on' + type];
      if (typeof h === 'function') h.call(this, ev);
    }
    _startRead(blob, mode, encoding) {
      if (this.readyState === 1) {
        throw new G.DOMException("Failed to execute read on 'FileReader': The object is already busy reading Blobs.", 'InvalidStateError');
      }
      if (!(blob instanceof Blob)) {
        throw new TypeError("Failed to execute read on 'FileReader': parameter 1 is not of type 'Blob'.");
      }
      this.readyState = 1;
      this.result = null;
      this.error = null;
      this._aborted = false;
      const u8 = blob._u8 || _utf8ToBytes(blob._text || '');
      const total = u8.length;
      Promise.resolve().then(() => {
        if (this._aborted) return;
        this._fire('loadstart', 0, total);
        if (this._aborted) return;
        try {
          let res;
          if (mode === 'text') {
            const enc = encoding ? String(encoding) : 'utf-8';
            try { res = new G.TextDecoder(enc).decode(u8); } catch (_) { res = _bytesToUtf8(u8); }
          } else if (mode === 'dataURL') {
            const mime = blob.type || 'application/octet-stream';
            res = 'data:' + mime + ';base64,' + _u8ToBase64(u8);
          } else if (mode === 'arrayBuffer') {
            res = (typeof G.__brwsr_crypto_copy_ab === 'function')
              ? G.__brwsr_crypto_copy_ab(u8)
              : u8.slice().buffer;
          } else {
            let s = '';
            for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]);
            res = s;
          }
          if (this._aborted) return;
          this.result = res;
          this.readyState = 2;
          this._fire('progress', total, total);
          this._fire('load', total, total);
          this._fire('loadend', total, total);
        } catch (err) {
          this.error = err;
          this.readyState = 2;
          this._fire('error', 0, total);
          this._fire('loadend', 0, total);
        }
      });
    }
    readAsText(blob, encoding) { this._startRead(blob, 'text', encoding); }
    readAsDataURL(blob) { this._startRead(blob, 'dataURL'); }
    readAsArrayBuffer(blob) { this._startRead(blob, 'arrayBuffer'); }
    readAsBinaryString(blob) { this._startRead(blob, 'binaryString'); }
    abort() {
      if (this.readyState !== 1) { this.result = null; return; }
      this._aborted = true;
      this.readyState = 2;
      this.result = null;
      this._fire('abort', 0, 0);
      this._fire('loadend', 0, 0);
    }
  }
  FileReader.EMPTY = FileReader.prototype.EMPTY = 0;
  FileReader.LOADING = FileReader.prototype.LOADING = 1;
  FileReader.DONE = FileReader.prototype.DONE = 2;
  class FileList {
    constructor(items) {
      let n = 0;
      if (items && typeof items[Symbol.iterator] === 'function') {
        for (const f of items) this[n++] = f;
      } else if (items && typeof items.length === 'number') {
        const len = items.length >>> 0;
        for (let i = 0; i < len; i++) this[n++] = items[i];
      }
      Object.defineProperty(this, '_length', { value: n, writable: false, enumerable: false, configurable: true });
    }
    get length() { return this._length || 0; }
    item(index) {
      const i = Number(index) >>> 0;
      return (i < this.length && this[i] !== undefined) ? this[i] : null;
    }
    [Symbol.iterator]() {
      let i = 0;
      const self = this;
      const it = {
        next() {
          return i < self.length ? { value: self[i++], done: false } : { value: undefined, done: true };
        }
      };
      it[Symbol.iterator] = function() { return it; };
      return it;
    }
  }
  if (typeof Symbol !== 'undefined' && Symbol.toStringTag) {
    Object.defineProperty(FileList.prototype, Symbol.toStringTag, {
      value: 'FileList', writable: false, enumerable: false, configurable: true
    });
  }
  class FormData {
    constructor(form) {
      this._e = [];
      if (form && form.nodeType === 1 && form.querySelectorAll) {
        const els = form.querySelectorAll('input, textarea, select');
        for (let i = 0; i < els.length; i++) {
          const el = els[i];
          if (!el || el.disabled) continue;
          const nm = el.getAttribute('name');
          if (!nm) continue;
          if (el.localName === 'input') {
            const t = String(el.getAttribute('type') || 'text').toLowerCase();
            if (t === 'submit' || t === 'button' || t === 'reset' || t === 'image') continue;
            if ((t === 'checkbox' || t === 'radio') && !el.checked) continue;
            if (t === 'file') {
              const fl = el.files;
              if (fl && fl.length > 0) {
                for (let j = 0; j < fl.length; j++) this.append(nm, fl[j]);
              } else {
                this.append(nm, new File([], '', { type: 'application/octet-stream' }));
              }
              continue;
            }
          }
          this.append(nm, el.value !== undefined ? el.value : '');
        }
      }
    }
    _normVal(v, filename) {
      if (v instanceof Blob) {
        if (v instanceof File && filename === undefined) return v;
        const fname = filename !== undefined ? String(filename) : (v instanceof File ? v.name : 'blob');
        return new File([v], fname, { type: v.type, lastModified: v instanceof File ? v.lastModified : Date.now() });
      }
      return String(v);
    }
    append(k, v, filename) { this._e.push([String(k), this._normVal(v, filename)]); }
    set(k, v, filename) {
      const s = String(k);
      const val = this._normVal(v, filename);
      let replaced = false;
      const next = [];
      for (let i = 0; i < this._e.length; i++) {
        if (this._e[i][0] === s) {
          if (!replaced) { next.push([s, val]); replaced = true; }
        } else {
          next.push(this._e[i]);
        }
      }
      if (!replaced) next.push([s, val]);
      this._e = next;
    }
    delete(k) { const s = String(k); this._e = this._e.filter(p => p[0] !== s); }
    get(k) { const s = String(k); const f = this._e.find(p => p[0] === s); return f ? f[1] : null; }
    getAll(k) { const s = String(k); return this._e.filter(p => p[0] === s).map(p => p[1]); }
    has(k) { const s = String(k); return this._e.some(p => p[0] === s); }
    forEach(cb, thisArg) { for (const [k, v] of this._e) cb.call(thisArg, v, k, this); }
    keys() { return this._e.map(p => p[0])[Symbol.iterator](); }
    values() { return this._e.map(p => p[1])[Symbol.iterator](); }
    entries() { return this._e[Symbol.iterator](); }
    [Symbol.iterator]() { return this._e[Symbol.iterator](); }
  }
  class Request {
    constructor(input, init) {
      const o = init || {};
      this._url = (input instanceof Request) ? input.url : String(input || '');
      this._method = String(o.method || (input instanceof Request ? input.method : 'GET')).toUpperCase();
      this._headers = new Headers(o.headers || (input instanceof Request ? input.headers : undefined));
      this._body = o.body !== undefined ? o.body : null;
      this._mode = o.mode || 'cors';
      this._credentials = o.credentials || 'same-origin';
      this._cache = o.cache || 'default';
      this._redirect = o.redirect || 'follow';
      this._referrer = o.referrer || 'about:client';
      this._signal = o.signal || null;
    }
    get url() { return this._url; }
    get method() { return this._method; }
    get headers() { return this._headers; }
    get body() { return this._body; }
    get mode() { return this._mode; }
    get credentials() { return this._credentials; }
    get cache() { return this._cache; }
    get redirect() { return this._redirect; }
    get referrer() { return this._referrer; }
    get signal() { return this._signal; }
    clone() { return new Request(this.url, this); }
  }
  // WHATWG Streams lazy-loaded on first access via kLazyStreams

  class Response {
    constructor(body, init) {
      const o = init || {};
      if (o._ab) {
        this._ab = o._ab;
        this._body = body !== undefined && body !== null ? String(body) : _bytesToUtf8(new Uint8Array(this._ab));
      } else if (body && typeof body._drainSyncBytes === 'function') {
        const u8 = body._drainSyncBytes();
        this._ab = G.__brwsr_crypto_copy_ab(u8);
        this._body = _bytesToUtf8(u8);
      } else if (body instanceof Blob) {
        this._ab = G.__brwsr_crypto_copy_ab(body._u8);
        this._body = body._text || _bytesToUtf8(body._u8);
      } else if (body instanceof Uint8Array) {
        this._ab = G.__brwsr_crypto_copy_ab(body);
        this._body = _bytesToUtf8(body);
      } else if (body instanceof ArrayBuffer || (typeof G.SharedArrayBuffer === 'function' && body instanceof G.SharedArrayBuffer)) {
        const u8 = new Uint8Array(body);
        this._ab = G.__brwsr_crypto_copy_ab(u8);
        this._body = _bytesToUtf8(u8);
      } else {
        this._body = body !== undefined && body !== null ? String(body) : '';
        this._ab = G.__brwsr_crypto_copy_ab(this._body);
      }
      this.status = o.status !== undefined ? o.status : 200;
      this.statusText = o.statusText !== undefined ? String(o.statusText) : 'OK';
      this.ok = this.status >= 200 && this.status < 300;
      this.headers = new Headers(o.headers);
      this.url = o.url || '';
      this.redirected = false;
      this.type = 'basic';
      this.bodyUsed = false;
      this._bodyStream = undefined;
    }
    get body() {
      if (this._bodyStream === undefined) this._bodyStream = new G.ReadableStream(this._ab ? new Uint8Array(this._ab) : new Uint8Array(0));
      return this._bodyStream;
    }
    set body(v) { this._bodyStream = v; }
    text() { this.bodyUsed = true; return Promise.resolve(this._body); }
    json() {
      this.bodyUsed = true;
      try { return Promise.resolve(this._body ? JSON.parse(this._body) : {}); }
      catch (_) { return Promise.resolve({}); }
    }
    arrayBuffer() {
      this.bodyUsed = true;
      return Promise.resolve(this._ab ? G.__brwsr_crypto_copy_ab(this._ab) : new ArrayBuffer(0));
    }
    bytes() {
      this.bodyUsed = true;
      return Promise.resolve(this._ab ? new Uint8Array(G.__brwsr_crypto_copy_ab(this._ab)) : new Uint8Array(0));
    }
    blob() {
      this.bodyUsed = true;
      const u8 = this._ab ? new Uint8Array(G.__brwsr_crypto_copy_ab(this._ab)) : _utf8ToBytes(this._body);
      return Promise.resolve(new Blob([u8], { type: this.headers.get('content-type') || '' }));
    }
    clone() {
      return new Response(this._body, { status: this.status, statusText: this.statusText, headers: this.headers, url: this.url, _ab: this._ab });
    }
  }
  Response.json = function(data, init) {
    const o = Object.assign({}, init);
    return new Response(JSON.stringify(data), o);
  };
  Response.error = function() { const r = new Response('', { status: 0, statusText: '' }); r.type = 'error'; r.ok = false; return r; };
  Response.redirect = function(url, status) { return new Response('', { status: status || 302, headers: { location: String(url) } }); };

  G.Headers = Headers;
  G.Request = Request;
  G.Response = Response;
  G.Blob = Blob;
  G.File = File;
  G.FileList = FileList;
  G.FileReader = FileReader;
  G.FormData = FormData;
  function _escapeMultipartName(s) {
    return String(s).replace(/\r/g, '%0D').replace(/\n/g, '%0A').replace(/"/g, '%22');
  }
  function _serializeBody(body, hdrs) {
    if (body === null || body === undefined) return '';
    if (body instanceof FormData) {
      const boundary = '----brwsrFormBoundary7MA4YWxkTrZu0gW';
      let out = '';
      for (const [k, v] of body._e) {
        out += '--' + boundary + '\r\nContent-Disposition: form-data; name="' + _escapeMultipartName(k) + '"';
        if (v instanceof Blob) {
          const fname = (v instanceof File && v.name !== undefined) ? v.name : 'blob';
          const ctype = v.type || 'application/octet-stream';
          const content = (v._text !== undefined && v._text.length > 0) ? v._text : _bytesToUtf8(v._u8 || new Uint8Array(0));
          out += '; filename="' + _escapeMultipartName(fname) + '"\r\nContent-Type: ' + ctype + '\r\n\r\n' + content + '\r\n';
        } else {
          out += '\r\n\r\n' + String(v) + '\r\n';
        }
      }
      out += '--' + boundary + '--\r\n';
      if (!hdrs.some(p => String(p[0]).toLowerCase() === 'content-type'))
        hdrs.push(['Content-Type', 'multipart/form-data; boundary=' + boundary]);
      return out;
    }
    if (typeof URLSearchParams === 'function' && body instanceof URLSearchParams) {
      if (!hdrs.some(p => String(p[0]).toLowerCase() === 'content-type'))
        hdrs.push(['Content-Type', 'application/x-www-form-urlencoded;charset=UTF-8']);
      return body.toString();
    }
    if (body instanceof Blob) return body._text || _bytesToUtf8(body._u8 || new Uint8Array(0));
    if (body instanceof ArrayBuffer || (typeof G.SharedArrayBuffer === 'function' && body instanceof G.SharedArrayBuffer)) return _bytesToUtf8(new Uint8Array(body));
    if (ArrayBuffer.isView(body)) return _bytesToUtf8(new Uint8Array(body.buffer, body.byteOffset, body.byteLength));
    return String(body);
  }

  function _decodeDataUrl(url) {
    const comma = url.indexOf(',');
    if (comma < 5) return null;
    const meta = url.slice(5, comma);
    const dataPart = url.slice(comma + 1);
    const isB64 = /;base64$/i.test(meta);
    const mime = (isB64 ? meta.slice(0, -7) : meta).trim() || 'text/plain;charset=US-ASCII';
    let u8;
    if (isB64) {
      try {
        const bin = G.atob(dataPart.replace(/\s+/g, ''));
        u8 = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i) & 0xFF;
      } catch (_) {
        return null;
      }
    } else {
      let decoded = dataPart;
      try { decoded = decodeURIComponent(dataPart); } catch (_) {}
      u8 = _utf8ToBytes(decoded);
    }
    const ab = (typeof G.__brwsr_crypto_copy_ab === 'function') ? G.__brwsr_crypto_copy_ab(u8) : u8.buffer;
    return {
      status: 200,
      statusText: 'OK',
      url: url,
      headers: [['content-type', mime]],
      body: _bytesToUtf8(u8),
      bodyBuffer: ab
    };
  }

  G.fetch = function(input, init) {
    const req = (input instanceof Request) ? (init ? new Request(input, init) : input) : new Request(input, init);
    if (req.signal && req.signal.aborted) {
      return Promise.reject(req.signal.reason || new G.DOMException('The operation was aborted.', 'AbortError'));
    }
    let url = req.url;
    if (G.__brwsr_blob_objs && G.__brwsr_blob_objs.has(url)) {
      const b = G.__brwsr_blob_objs.get(url);
      return Promise.resolve(new Response(b, { status: 200, statusText: 'OK', headers: { 'content-type': b.type || 'application/octet-stream' }, url }));
    }
    if (G.__brwsr_blob_urls && G.__brwsr_blob_urls.has(url)) {
      return Promise.resolve(new Response(G.__brwsr_blob_urls.get(url), { status: 200, statusText: 'OK', url }));
    }
    if (/^data:/i.test(url)) {
      const d = _decodeDataUrl(url);
      if (d) {
        return Promise.resolve(new Response(d.body, {
          status: 200, statusText: 'OK', headers: d.headers, url: d.url, _ab: d.bodyBuffer
        }));
      }
      return Promise.reject(new TypeError('Failed to fetch'));
    }
    const baseHref = (G.document && G.document.baseURI) || G.location.href;
    try { url = new URL(url, baseHref).href; } catch (_) {}
    if (typeof G.__brwsr_fetch === 'function') {
      const hdrs = [];
      req.headers.forEach((v, k) => hdrs.push([k, v]));
      const bodyStr = _serializeBody(req.body, hdrs);
      const r = G.__brwsr_fetch(req.method, url, hdrs, bodyStr);
      if (r) {
        return Promise.resolve(new Response(r.body, {
          status: r.status,
          statusText: r.statusText,
          headers: r.headers,
          url: r.url || url,
          _ab: r.bodyBuffer || null
        }));
      }
      return Promise.reject(new TypeError('Failed to fetch'));
    }
    return Promise.resolve(new Response('', { status: 200, statusText: 'OK', url }));
  };

  class XMLHttpRequestEventTarget extends G.EventTarget {}
  class XMLHttpRequestUpload extends XMLHttpRequestEventTarget {}
  G.XMLHttpRequestEventTarget = XMLHttpRequestEventTarget;
  G.XMLHttpRequestUpload = XMLHttpRequestUpload;
  class XMLHttpRequest extends XMLHttpRequestEventTarget {
    constructor() {
      super();
      this._readyState = 0; this._status = 0; this._statusText = '';
      this._responseText = ''; this._response = ''; this._responseType = '';
      this._responseURL = '';
      this._withCredentials = false; this._timeout = 0;
      this._upload = new XMLHttpRequestUpload();
      this.onreadystatechange = null; this.onload = null; this.onloadend = null;
      this.onloadstart = null; this.onprogress = null; this.onerror = null;
      this.onabort = null; this.ontimeout = null;
      this._method = 'GET'; this._url = ''; this._async = true; this._aborted = false;
      this._reqHeaders = []; this._respHeaders = new Headers();
      this._overrideMimeType = '';
    }
    get readyState() { return this._readyState; }
    set readyState(v) { this._readyState = v; }
    get status() { return this._status; }
    set status(v) { this._status = v; }
    get statusText() { return this._statusText; }
    set statusText(v) { this._statusText = v; }
    get response() { return this._response; }
    set response(v) { this._response = v; }
    get responseText() { return this._responseText; }
    set responseText(v) { this._responseText = v; }
    get responseType() { return this._responseType; }
    set responseType(v) { this._responseType = String(v || ''); }
    get responseURL() { return this._responseURL; }
    set responseURL(v) { this._responseURL = v; }
    get withCredentials() { return this._withCredentials; }
    set withCredentials(v) { this._withCredentials = !!v; }
    get timeout() { return this._timeout; }
    set timeout(v) { this._timeout = Number(v) || 0; }
    get upload() { return this._upload; }
    _fire(type, isProgress, loaded, total) {
      const ev = isProgress
        ? new ProgressEvent(type, { lengthComputable: total > 0, loaded: loaded || 0, total: total || 0 })
        : new G.Event(type);
      this.dispatchEvent(ev);
      const h = this['on' + type];
      if (typeof h === 'function') h.call(this, ev);
    }
    open(method, url, asyncFlag) {
      this._method = String(method || 'GET').toUpperCase();
      this._url = String(url || '');
      this._async = (asyncFlag === undefined) ? true : Boolean(asyncFlag);
      this._aborted = false;
      this._reqHeaders = [];
      this._respHeaders = new Headers();
      this.status = 0; this.statusText = '';
      this.responseText = ''; this.response = ''; this.responseURL = '';
      this.readyState = 1;
      this._fire('readystatechange', false, 0, 0);
    }
    setRequestHeader(k, v) { this._reqHeaders.push([String(k), String(v)]); }
    send(body) {
      let url = this._url;
      const baseHref = (G.document && G.document.baseURI) || G.location.href;
      if (!/^(?:blob|data):/i.test(url)) {
        try { url = new URL(url, baseHref).href; } catch (_) {}
      }
      const hdrs = this._reqHeaders.slice();
      const bodyStr = _serializeBody(body, hdrs);
      const exec = () => {
        if (this._aborted) return;
        let r = null;
        if (G.__brwsr_blob_objs && G.__brwsr_blob_objs.has(url)) {
          const b = G.__brwsr_blob_objs.get(url);
          const ab = (typeof G.__brwsr_crypto_copy_ab === 'function') ? G.__brwsr_crypto_copy_ab(b._u8) : b._ab;
          r = { status: 200, statusText: 'OK', url, headers: [['content-type', b.type || 'application/octet-stream']], body: b._text || _bytesToUtf8(b._u8), bodyBuffer: ab };
        } else if (G.__brwsr_blob_urls && G.__brwsr_blob_urls.has(url)) {
          const txt = G.__brwsr_blob_urls.get(url);
          r = { status: 200, statusText: 'OK', url, headers: [], body: txt, bodyBuffer: (typeof G.__brwsr_crypto_copy_ab === 'function') ? G.__brwsr_crypto_copy_ab(txt) : null };
        } else if (/^data:/i.test(url)) {
          r = _decodeDataUrl(url);
        } else if (typeof G.__brwsr_fetch === 'function') {
          r = G.__brwsr_fetch(this._method, url, hdrs, bodyStr);
        } else {
          return;
        }
        if (this._aborted) return;
        if (!r || r.status === 0) {
          this.readyState = 4;
          this.status = 0;
          this._fire('readystatechange', false, 0, 0);
          this._fire('error', true, 0, 0);
          this._fire('loadend', true, 0, 0);
          return;
        }
        this.status = r.status;
        this.statusText = r.statusText || '';
        this.responseURL = r.url || url;
        this._respHeaders = new Headers(r.headers);
        this.readyState = 2;
        this._fire('readystatechange', false, 0, 0);
        if (this._aborted) return;
        const effectiveMime = this._overrideMimeType || (this._respHeaders ? (this._respHeaders.get('content-type') || '') : '');
        const csMatch = /;\s*charset\s*=\s*(?:"([^"]*)"|'([^']*)'|([^;\s]*))/i.exec(effectiveMime);
        const charset = csMatch ? (csMatch[1] || csMatch[2] || csMatch[3] || '').trim().toLowerCase() : '';
        let decodedText = r.body || '';
        if (r.bodyBuffer && (this.responseType === '' || this.responseType === 'text' || this.responseType === 'document') &&
            (charset === 'x-user-defined' || charset === 'iso-8859-1' || charset === 'latin1' || charset === 'windows-1252' || charset === 'iso_8859-1' || charset === 'l1') &&
            typeof G.__brwsr_decode_bytes === 'function') {
          const dec = G.__brwsr_decode_bytes(r.bodyBuffer, charset);
          if (typeof dec === 'string') decodedText = dec;
        }
        this.responseText = decodedText;
        const byteLen = (r.bodyBuffer && r.bodyBuffer.byteLength) ? r.bodyBuffer.byteLength : this.responseText.length;
        if (this.responseType === 'json') {
          try { this.response = JSON.parse(this.responseText); } catch (_) { this.response = null; }
        } else if (this.responseType === 'arraybuffer') {
          this.response = r.bodyBuffer || new ArrayBuffer(0);
        } else if (this.responseType === 'blob') {
          const ctype = effectiveMime;
          const b = r.bodyBuffer
            ? new Blob([new Uint8Array(r.bodyBuffer)], { type: ctype })
            : new Blob([this.responseText], { type: ctype });
          if (r.bodyBuffer) b._ab = r.bodyBuffer;
          this.response = b;
        } else if (this.responseType === 'document') {
          this.response = new G.DOMParser().parseFromString(this.responseText, effectiveMime || 'text/html');
        } else {
          this.response = this.responseText;
        }
        this.readyState = 3;
        this._fire('readystatechange', false, byteLen, byteLen);
        if (this._aborted) return;
        this.readyState = 4;
        this._fire('readystatechange', false, byteLen, byteLen);
        this._fire('load', true, byteLen, byteLen);
        this._fire('loadend', true, byteLen, byteLen);
      };
      if (this._async) Promise.resolve().then(exec);
      else exec();
    }
    abort() { this._aborted = true; this.readyState = 0; }
    getResponseHeader(k) { return this._respHeaders.get(k); }
    getAllResponseHeaders() {
      let out = '';
      this._respHeaders.forEach((v, k) => { out += k + ': ' + v + '\r\n'; });
      return out;
    }
    overrideMimeType(mime) {
      if (this.readyState === 3 || this.readyState === 4) {
        throw new G.DOMException('Cannot call overrideMimeType() in LOADING or DONE state', 'InvalidStateError');
      }
      this._overrideMimeType = String(mime || '');
    }
  }
  XMLHttpRequest.UNSENT = XMLHttpRequest.prototype.UNSENT = 0;
  XMLHttpRequest.OPENED = XMLHttpRequest.prototype.OPENED = 1;
  XMLHttpRequest.HEADERS_RECEIVED = XMLHttpRequest.prototype.HEADERS_RECEIVED = 2;
  XMLHttpRequest.LOADING = XMLHttpRequest.prototype.LOADING = 3;
  XMLHttpRequest.DONE = XMLHttpRequest.prototype.DONE = 4;
  G.XMLHttpRequest = XMLHttpRequest;

  function _makeSubDocument(title, isXml) {
    const html = G.document.createElement('html');
    const head = G.document.createElement('head');
    const body = G.document.createElement('body');
    if (title !== undefined && title !== null) {
      const t = G.document.createElement('title');
      t.textContent = String(title);
      head.appendChild(t);
    }
    html.appendChild(head);
    html.appendChild(body);
    const d = Object.create(isXml ? XMLDocument.prototype : HTMLDocument.prototype);
    Object.defineProperty(d, 'nodeType', { value: 9, enumerable: true, configurable: true });
    Object.defineProperty(d, 'nodeName', { value: '#document', enumerable: true, configurable: true });
    d._documentElement = html;
    d._head = head;
    d._body = body;
    d._title = title ? String(title) : '';
    d._readyState = 'complete';
    d._defaultView = null;
    d._currentScript = null;
    d._doctype = null;
    d._implementation = G.document ? G.document.implementation : null;
    d._xmlVersion = isXml ? '1.0' : null;
    d.createElement = t => G.document.createElement(t);
    d.createElementNS = (ns, t) => G.document.createElementNS(ns, t);
    d.createTextNode = s => G.document.createTextNode(s);
    d.createComment = s => G.document.createComment(s);
    d.createDocumentFragment = () => G.document.createDocumentFragment();
    d.querySelector = s => d.documentElement ? d.documentElement.querySelector(s) : null;
    d.querySelectorAll = s => d.documentElement ? d.documentElement.querySelectorAll(s) : new NodeList();
    d.getElementsByTagName = t => d.documentElement ? d.documentElement.getElementsByTagName(t) : new HTMLCollection();
    d.getElementsByClassName = c => d.documentElement ? d.documentElement.getElementsByClassName(c) : new HTMLCollection();
    d.getElementById = id => d.documentElement ? d.documentElement.querySelector('[id="' + String(id).replace(/"/g, '\\"') + '"]') : null;
    return d;
  }
  class DOMImplementation {
    createHTMLDocument(title) { return _makeSubDocument(title, false); }
    createDocument(ns, qn, doctype) {
      const d = _makeSubDocument('', true);
      if (qn) d._documentElement = G.document.createElementNS(ns, qn);
      if (doctype) d._doctype = doctype;
      return d;
    }
    createDocumentType(name, pub, sys) {
      const dt = Object.create(DocumentType.prototype);
      Object.defineProperty(dt, 'nodeType', { value: 10, enumerable: true, configurable: true });
      Object.defineProperty(dt, 'nodeName', { value: String(name || ''), enumerable: true, configurable: true });
      dt.name = String(name || '');
      dt.publicId = String(pub || '');
      dt.systemId = String(sys || '');
      return dt;
    }
    hasFeature() { return true; }
  }
  G.DOMImplementation = DOMImplementation;
  if (G.document && !G.document._implementation) {
    G.document._implementation = new DOMImplementation();
  }

  G.DOMParser = class DOMParser {
    parseFromString(str, type) {
      const isXml = typeof type === 'string' && /xml/i.test(type) && !/html/i.test(type);
      const d = _makeSubDocument('', isXml);
      d.body.innerHTML = String(str || '');
      return d;
    }
  };
  class XMLSerializer {
    serializeToString(node) {
      if (!node || typeof node !== 'object') return '';
      if (node.nodeType === 9) {
        return node.documentElement ? (node.documentElement.outerHTML || '') : '';
      }
      if (node.nodeType === 1) return node.outerHTML || '';
      if (node.nodeType === 3) {
        return String(node.nodeValue || '').replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
      }
      if (node.nodeType === 8) return '<!--' + String(node.nodeValue || '') + '-->';
      if (node.nodeType === 11) {
        let out = '';
        const ch = node.childNodes || [];
        for (let i = 0; i < ch.length; i++) out += this.serializeToString(ch[i]);
        return out;
      }
      return '';
    }
  }
  G.XMLSerializer = XMLSerializer;
  G.Image = function(w, h) {
    const img = G.document.createElement('img');
    if (w !== undefined) img.setAttribute('width', String(w));
    if (h !== undefined) img.setAttribute('height', String(h));
    return img;
  };
  G.Audio = function(src) {
    const a = G.document.createElement('audio');
    if (src !== undefined) a.setAttribute('src', String(src));
    return a;
  };
  G.Option = function(text, value) {
    const o = G.document.createElement('option');
    if (text !== undefined) o.textContent = String(text);
    if (value !== undefined) o.setAttribute('value', String(value));
    return o;
  };
  const _cssSupportedProps = new Set([
    'align-content','align-items','align-self','all','animation','aspect-ratio',
    'background','background-color','background-image','background-position','background-position-x',
    'background-position-y','background-repeat','background-size','block-size',
    'border','border-block','border-block-end','border-block-start','border-bottom','border-bottom-color',
    'border-bottom-left-radius','border-bottom-right-radius','border-bottom-style','border-bottom-width',
    'border-collapse','border-color','border-inline','border-inline-end','border-inline-start',
    'border-left','border-left-color','border-left-style','border-left-width','border-radius',
    'border-right','border-right-color','border-right-style','border-right-width','border-spacing',
    'border-style','border-top','border-top-color','border-top-left-radius','border-top-right-radius',
    'border-top-style','border-top-width','border-width','bottom','box-shadow','box-sizing',
    'clear','clip','clip-path','color','column-gap','content','cursor','display','fill','filter',
    'flex','flex-basis','flex-direction','flex-flow','flex-grow','flex-shrink','flex-wrap','float',
    'font','font-family','font-size','font-style','font-variant','font-weight','gap',
    'grid','grid-area','grid-auto-columns','grid-auto-flow','grid-auto-rows','grid-column',
    'grid-column-end','grid-column-gap','grid-column-start','grid-gap','grid-row','grid-row-end',
    'grid-row-gap','grid-row-start','grid-template','grid-template-areas','grid-template-columns',
    'grid-template-rows','height','inline-size','inset','inset-block','inset-block-end','inset-block-start',
    'inset-inline','inset-inline-end','inset-inline-start','justify-content','justify-items','justify-self',
    'left','letter-spacing','line-height','list-style','list-style-position','list-style-type',
    'margin','margin-block','margin-block-end','margin-block-start','margin-bottom','margin-inline',
    'margin-inline-end','margin-inline-start','margin-left','margin-right','margin-top',
    'max-block-size','max-height','max-inline-size','max-width','min-block-size','min-height',
    'min-inline-size','min-width','object-fit','object-position','opacity','order','outline',
    'outline-color','outline-offset','outline-style','outline-width','overflow','overflow-wrap',
    'overflow-x','overflow-y','padding','padding-block','padding-block-end','padding-block-start',
    'padding-bottom','padding-inline','padding-inline-end','padding-inline-start','padding-left',
    'padding-right','padding-top','place-content','place-items','place-self','pointer-events','position',
    'right','row-gap','stroke','stroke-width','table-layout','text-align','text-decoration',
    'text-decoration-color','text-decoration-line','text-decoration-style','text-indent','text-overflow',
    'text-shadow','text-transform','top','transform','transform-origin','transition','user-select',
    'vertical-align','visibility','white-space','width','word-break','word-spacing','word-wrap','z-index'
  ]);
  const _cssDisplayVals = new Set([
    'block','inline','inline-block','flex','inline-flex','grid','inline-grid',
    'table','inline-table','table-row','table-cell','table-row-group','table-header-group',
    'table-footer-group','table-column','table-column-group','table-caption','list-item',
    'flow-root','contents','none','inherit','initial','unset','revert'
  ]);
  const _cssPosVals = new Set(['static','relative','absolute','fixed','sticky','inherit','initial','unset','revert']);
  function _cssSupportsPair(prop, val) {
    const p = String(prop || '').trim().toLowerCase();
    const v = String(val || '').trim();
    if (!p || !v) return false;
    if (p.startsWith('--')) return true;
    if (!_cssSupportedProps.has(p)) return false;
    const vl = v.toLowerCase();
    if (p === 'display') return _cssDisplayVals.has(vl);
    if (p === 'position') return _cssPosVals.has(vl);
    return true;
  }
  function _cssSupportsCond(cond) {
    let s = String(cond || '').trim();
    while (s.startsWith('(') && s.endsWith(')')) {
      let d = 0, wraps = true;
      for (let i = 0; i < s.length - 1; i++) {
        if (s[i] === '(') d++;
        else if (s[i] === ')') { d--; if (d === 0) { wraps = false; break; } }
      }
      if (!wraps) break;
      s = s.slice(1, -1).trim();
    }
    if (/^not\s+/i.test(s)) return !_cssSupportsCond(s.slice(4));
    let d = 0;
    for (let i = 0; i < s.length; i++) {
      if (s[i] === '(') d++;
      else if (s[i] === ')') d--;
      else if (d === 0) {
        if (/^\s+or\s+/i.test(s.slice(i))) {
          const m = s.slice(i).match(/^\s+or\s+/i);
          return _cssSupportsCond(s.slice(0, i)) || _cssSupportsCond(s.slice(i + m[0].length));
        }
        if (/^\s+and\s+/i.test(s.slice(i))) {
          const m = s.slice(i).match(/^\s+and\s+/i);
          return _cssSupportsCond(s.slice(0, i)) && _cssSupportsCond(s.slice(i + m[0].length));
        }
      }
    }
    const colon = s.indexOf(':');
    if (colon <= 0) return false;
    return _cssSupportsPair(s.slice(0, colon), s.slice(colon + 1));
  }
  G.CSS = {
    supports(a, b) {
      if (arguments.length >= 2) return _cssSupportsPair(a, b);
      return _cssSupportsCond(a);
    },
    escape(value) {
      const s = String(value);
      let out = '';
      for (let i = 0; i < s.length; i++) {
        const c = s.charCodeAt(i);
        if (c === 0) { out += '\uFFFD'; continue; }
        if ((c >= 1 && c <= 0x1F) || c === 0x7F || (i === 0 && c >= 0x30 && c <= 0x39) ||
            (i === 1 && c >= 0x30 && c <= 0x39 && s.charCodeAt(0) === 0x2D)) {
          out += '\\' + c.toString(16) + ' ';
        } else if (i === 0 && s.length === 1 && c === 0x2D) {
          out += '\\-';
        } else if (c >= 0x80 || c === 0x2D || c === 0x5F || (c >= 0x30 && c <= 0x39) ||
                   (c >= 0x41 && c <= 0x5A) || (c >= 0x61 && c <= 0x7A)) {
          out += s[i];
        } else {
          out += '\\' + s[i];
        }
      }
      return out;
    }
  };

  // --- Document properties & methods ---
  const doc = G.document;
  if (doc) {
    const _cookies = new Map();
    doc.nodeType = 9;
    doc.nodeName = '#document';
    doc.parentNode = null;
    doc.ownerDocument = null;
    doc.textContent = null;
    let _docAdopted = [];
    const _syncDocAdopted = () => {
      if (typeof G.__brwsr_set_doc_css !== 'function') return;
      const texts = [];
      for (let i = 0; i < _docAdopted.length; i++) {
        const s = _docAdopted[i];
        const t = s ? (typeof s._getCssText === 'function' ? s._getCssText() : (s.disabled ? '' : (s._cssText || ''))) : '';
        if (t) texts.push(String(t));
      }
      G.__brwsr_set_doc_css(texts);
    };
    const _wrapDocAdopted = (arr) => {
      for (const m of ['push', 'pop', 'shift', 'unshift', 'splice']) {
        const orig = Array.prototype[m];
        Object.defineProperty(arr, m, {
          value: function() {
            const old = arr.slice();
            const r = orig.apply(this, arguments);
            for (const s of old) { if (s && s._owners) s._owners.delete(_syncDocAdopted); }
            for (const s of arr) { if (s && s._owners) s._owners.add(_syncDocAdopted); }
            _syncDocAdopted();
            return r;
          },
          writable: true,
          configurable: true
        });
      }
      return arr;
    };
    _docAdopted = _wrapDocAdopted(_docAdopted);
    Object.defineProperty(doc, 'adoptedStyleSheets', {
      get() { return _docAdopted; },
      set(v) {
        for (const s of _docAdopted) { if (s && s._owners) s._owners.delete(_syncDocAdopted); }
        _docAdopted = _wrapDocAdopted(Array.isArray(v) ? v.slice() : []);
        for (const s of _docAdopted) { if (s && s._owners) s._owners.add(_syncDocAdopted); }
        _syncDocAdopted();
      },
      configurable: true
    });
    doc._readyState = 'interactive';
    doc.visibilityState = 'visible';
    doc.hidden = false;
    doc.referrer = '';
    doc.compatMode = 'CSS1Compat';
    doc.characterSet = 'UTF-8';
    doc.charset = 'UTF-8';
    doc.inputEncoding = 'UTF-8';
    doc.contentType = 'text/html';
    doc._defaultView = G;
    doc._currentScript = null;
    doc._doctype = doc._implementation ? doc._implementation.createDocumentType('html', '', '') : null;
    doc._xmlVersion = null;
    Object.defineProperties(Document.prototype, {
      readyState: {
        get() { return this._readyState !== undefined ? this._readyState : 'complete'; },
        set(v) { this._readyState = String(v); },
        enumerable: true, configurable: true
      },
      defaultView: {
        get() { return this._defaultView !== undefined ? this._defaultView : null; },
        set(v) { this._defaultView = v; },
        enumerable: true, configurable: true
      },
      currentScript: {
        get() { return this._currentScript !== undefined ? this._currentScript : null; },
        set(v) { this._currentScript = v; },
        enumerable: true, configurable: true
      },
      doctype: {
        get() { return this._doctype !== undefined ? this._doctype : null; },
        enumerable: true, configurable: true
      },
      implementation: {
        get() {
          if (!this._implementation) this._implementation = new DOMImplementation();
          return this._implementation;
        },
        set(v) { this._implementation = v; },
        enumerable: true, configurable: true
      },
      xmlVersion: {
        get() { return this._xmlVersion !== undefined ? this._xmlVersion : null; },
        set(v) { this._xmlVersion = v === null ? null : String(v); },
        enumerable: true, configurable: true
      },
      cookie: {
        get() {
          if (this !== doc) return this._cookie !== undefined ? this._cookie : '';
          const parts = [];
          for (const [k, v] of _cookies.entries()) parts.push(k + '=' + v);
          return parts.join('; ');
        },
        set(v) {
          if (this !== doc) { this._cookie = String(v || ''); return; }
          const s = String(v || '');
          const semi = s.indexOf(';');
          const pair = (semi >= 0 ? s.slice(0, semi) : s).trim();
          const eq = pair.indexOf('=');
          if (eq > 0) _cookies.set(pair.slice(0, eq).trim(), pair.slice(eq + 1).trim());
        },
        enumerable: true, configurable: true
      },
      URL: { get() { return (this === doc) ? locationObj.href : (this._url || 'about:blank'); }, enumerable: true, configurable: true },
      documentURI: { get() { return (this === doc) ? locationObj.href : (this._url || 'about:blank'); }, enumerable: true, configurable: true },
      baseURI: {
        get() {
          try {
            const baseEl = this.querySelector && this.querySelector('base[href]');
            const bh = baseEl && baseEl.getAttribute('href');
            if (bh) return new G.URL(bh, (this === doc) ? locationObj.href : (this._url || locationObj.href)).href;
          } catch (_) {}
          return (this === doc) ? locationObj.href : (this._url || 'about:blank');
        },
        enumerable: true, configurable: true
      },
      domain: { get() { return locationObj.hostname; }, set() {}, enumerable: true, configurable: true },
      activeElement: {
        get() {
          const ae = (this === doc && typeof G.__brwsr_active_element === 'function') ? G.__brwsr_active_element() : null;
          return ae || this.body || this.documentElement || null;
        },
        enumerable: true, configurable: true
      },
      scripts: { get() { return this.getElementsByTagName('script'); }, enumerable: true, configurable: true },
      links: { get() { return this.querySelectorAll('a[href]'); }, enumerable: true, configurable: true },
      images: { get() { return this.getElementsByTagName('img'); }, enumerable: true, configurable: true },
      forms: { get() { return this.getElementsByTagName('form'); }, enumerable: true, configurable: true }
    });
    Object.defineProperty(doc, 'firstChild', { get() { return doc.documentElement || null; }, configurable: true });
    Object.defineProperty(doc, 'lastChild', { get() { return doc.documentElement || null; }, configurable: true });
    Object.defineProperty(doc, 'childNodes', { get() { return doc.documentElement ? [doc.documentElement] : []; }, configurable: true });
    Object.defineProperty(doc, 'children', {
      get() {
        const col = new HTMLCollection();
        if (doc.documentElement) col.push(doc.documentElement);
        return _populateCollectionNames(col);
      },
      configurable: true
    });
    const _collectStyleSheets = () => {
      const out = [];
      const nodes = doc.querySelectorAll('style, link');
      for (let i = 0; i < nodes.length; i++) {
        const s = nodes[i].sheet;
        if (s) out.push(s);
      }
      return out;
    };
    const _styleSheetListTarget = Object.create(StyleSheetList.prototype);
    _styleSheetListTarget.item = function(index) {
      const list = _collectStyleSheets();
      const idx = index >>> 0;
      return idx < list.length ? list[idx] : null;
    };
    _styleSheetListTarget[Symbol.iterator] = function() {
      const list = _collectStyleSheets();
      let i = 0;
      return {
        next() {
          if (i < list.length) return { value: list[i++], done: false };
          return { value: undefined, done: true };
        }
      };
    };
    const _liveStyleSheets = new Proxy(_styleSheetListTarget, {
      get(t, prop) {
        if (prop === 'length') return _collectStyleSheets().length;
        if (prop in t) return t[prop];
        if (typeof prop === 'string' && /^(0|[1-9]\d*)$/.test(prop)) {
          const list = _collectStyleSheets();
          const idx = Number(prop);
          return idx < list.length ? list[idx] : undefined;
        }
        return undefined;
      },
      has(t, prop) {
        if (prop === 'length' || (prop in t)) return true;
        if (typeof prop === 'string' && /^(0|[1-9]\d*)$/.test(prop)) {
          return Number(prop) < _collectStyleSheets().length;
        }
        return false;
      },
      ownKeys() {
        const list = _collectStyleSheets();
        const keys = [];
        for (let i = 0; i < list.length; i++) keys.push(String(i));
        return keys;
      },
      getOwnPropertyDescriptor(t, prop) {
        if (typeof prop === 'string' && /^(0|[1-9]\d*)$/.test(prop)) {
          const list = _collectStyleSheets();
          const idx = Number(prop);
          if (idx < list.length) {
            return { value: list[idx], writable: false, enumerable: true, configurable: true };
          }
        }
        return undefined;
      }
    });
    Object.defineProperty(doc, 'styleSheets', {
      get() { return _liveStyleSheets; },
      configurable: true
    });
    class FontFace {
      constructor(family, source, descriptors) {
        const d = descriptors || {};
        this.family = String(family || '');
        this._source = source;
        this.style = d.style || 'normal';
        this.weight = d.weight || 'normal';
        this.stretch = d.stretch || 'normal';
        this.unicodeRange = d.unicodeRange || 'U+0-10FFFF';
        this.variant = d.variant || 'normal';
        this.featureSettings = d.featureSettings || 'normal';
        this.display = d.display || 'auto';
        this.status = 'unloaded';
        this.loaded = Promise.resolve(this);
      }
      load() {
        this.status = 'loaded';
        return Promise.resolve(this);
      }
    }
    G.FontFace = FontFace;
    class FontFaceSet extends G.EventTarget {
      constructor() {
        super();
        this._set = new Set();
        this.status = 'loaded';
        this.onloading = null;
        this.onloadingdone = null;
        this.onloadingerror = null;
        this.ready = Promise.resolve(this);
      }
      get size() { return this._set.size; }
      add(f) { this._set.add(f); return this; }
      delete(f) { return this._set.delete(f); }
      clear() { this._set.clear(); }
      has(f) { return this._set.has(f); }
      forEach(cb, thisArg) { this._set.forEach((v, k) => cb.call(thisArg, v, k, this)); }
      entries() { return this._set.entries(); }
      keys() { return this._set.keys(); }
      values() { return this._set.values(); }
      [Symbol.iterator]() { return this._set[Symbol.iterator](); }
      load() { return Promise.resolve(Array.from(this._set)); }
      check() { return true; }
    }
    G.FontFaceSet = FontFaceSet;
    doc.fonts = new FontFaceSet();
    doc.location = locationObj;
    Object.defineProperty(Node.prototype, 'baseURI', {
      get() { return (doc && doc.baseURI) || locationObj.href; },
      configurable: true
    });
    Document.prototype.adoptNode = function(n) { return n; };
    Document.prototype.importNode = function(n, deep) { return (n && typeof n.cloneNode === 'function') ? n.cloneNode(!!deep) : n; };
    Document.prototype.hasFocus = function() { return true; };
    Document.prototype.write = function() {};
    Document.prototype.writeln = function() {};
    Document.prototype.open = function() { return this; };
    Document.prototype.close = function() {};

    // --- Fullscreen API on Document ---
    Object.defineProperty(doc, 'fullscreenEnabled', { get() { return true; }, configurable: true });
    Object.defineProperty(doc, 'webkitFullscreenEnabled', { get() { return true; }, configurable: true });
    Object.defineProperty(doc, 'fullscreenElement', { get() { return _fullscreenEl; }, configurable: true });
    Object.defineProperty(doc, 'webkitFullscreenElement', { get() { return _fullscreenEl; }, configurable: true });
    Object.defineProperty(doc, 'fullscreen', { get() { return _fullscreenEl !== null; }, configurable: true });
    doc.onfullscreenchange = null;
    doc.onfullscreenerror = null;
    doc.exitFullscreen = function() {
      if (!_fullscreenEl) {
        return Promise.reject(new TypeError('Document not active in fullscreen.'));
      }
      const prev = _fullscreenEl;
      _fullscreenEl = null;
      if (typeof G.__brwsr_fullscreen === 'function') G.__brwsr_fullscreen(prev, false);
      const target = (prev && prev.isConnected) ? prev : doc;
      target.dispatchEvent(new G.Event('fullscreenchange', { bubbles: true, cancelable: false }));
      return Promise.resolve();
    };
    doc.webkitExitFullscreen = doc.exitFullscreen;

    // --- Picture-in-Picture API on Document ---
    Object.defineProperty(doc, 'pictureInPictureEnabled', { get() { return true; }, configurable: true });
    Object.defineProperty(doc, 'pictureInPictureElement', { get() { return _pipEl; }, configurable: true });
    doc.exitPictureInPicture = function() {
      if (!_pipEl) {
        return Promise.reject(new G.DOMException('There is no Picture-in-Picture element in this document.', 'InvalidStateError'));
      }
      const prev = _pipEl, prevWin = _pipWin;
      _pipEl = null;
      _pipWin = null;
      prev.dispatchEvent(new PictureInPictureEvent('leavepictureinpicture', { bubbles: true, pictureInPictureWindow: prevWin }));
      return Promise.resolve();
    };

    // --- contenteditable & document.execCommand ---
    let _designMode = 'off';
    Object.defineProperty(doc, 'designMode', {
      get() { return _designMode; },
      set(v) {
        const s = String(v || '').toLowerCase();
        if (s === 'on' || s === 'off') _designMode = s;
      },
      configurable: true
    });
    function _findEditableHost(node) {
      let cur = (node && node.nodeType === 1) ? node : (node ? node.parentNode : null);
      let host = null;
      while (cur && cur.nodeType === 1) {
        if (cur.isContentEditable) host = cur;
        else if (host) break;
        cur = cur.parentNode;
      }
      return host;
    }
    function _ensureEditableRange() {
      const sel = G.getSelection();
      if (sel && sel.rangeCount > 0) {
        const r = sel.getRangeAt(0);
        const host = _findEditableHost(r.startContainer);
        if (host) return { sel, r, host };
      }
      const ae = doc.activeElement;
      if (ae && ae.isContentEditable) {
        const r = doc.createRange();
        r.selectNodeContents(ae);
        r.collapse(false);
        if (sel) { sel.removeAllRanges(); sel.addRange(r); }
        return { sel, r, host: _findEditableHost(ae) || ae };
      }
      return null;
    }
    doc.queryCommandSupported = function(cmd) {
      const c = String(cmd || '').toLowerCase();
      return c === 'inserttext' || c === 'delete' || c === 'forwarddelete' ||
             c === 'copy' || c === 'cut' || c === 'selectall' ||
             c === 'bold' || c === 'italic' || c === 'underline';
    };
    doc.queryCommandEnabled = function(cmd) {
      return doc.queryCommandSupported(cmd);
    };
    doc.execCommand = function(commandId, _showUI, value) {
      const cmd = String(commandId || '').toLowerCase();
      const ae = doc.activeElement;
      const isFormText = ae && (ae.localName === 'input' || ae.localName === 'textarea');
      if (cmd === 'selectall') {
        if (isFormText) {
          const len = (ae.value || '').length;
          if (typeof ae.setSelectionRange === 'function') ae.setSelectionRange(0, len);
          return true;
        }
        const host = (ae && ae.isContentEditable) ? (_findEditableHost(ae) || ae) : doc.body;
        if (!host) return false;
        const sel = G.getSelection();
        const r = doc.createRange();
        r.selectNodeContents(host);
        sel.removeAllRanges();
        sel.addRange(r);
        return true;
      }
      if (cmd === 'copy' || cmd === 'cut') {
        let selected = '';
        if (isFormText) {
          const v = String(ae.value || '');
          const s0 = Math.min(ae.selectionStart || 0, ae.selectionEnd || 0);
          const s1 = Math.max(ae.selectionStart || 0, ae.selectionEnd || 0);
          selected = s1 > s0 ? v.slice(s0, s1) : v;
        } else {
          selected = G.getSelection().toString();
        }
        const dt = new DataTransfer();
        dt.setData('text/plain', selected);
        const ev = new ClipboardEvent(cmd, { bubbles: true, cancelable: true, clipboardData: dt });
        (ae || doc.body || doc).dispatchEvent(ev);
        if (!ev.defaultPrevented) {
          const textToWrite = dt.getData('text/plain');
          if (typeof G.__brwsr_clipboard_write === 'function') G.__brwsr_clipboard_write(textToWrite);
          if (cmd === 'cut') {
            if (isFormText) {
              const v = String(ae.value || '');
              const s0 = Math.min(ae.selectionStart || 0, ae.selectionEnd || 0);
              const s1 = Math.max(ae.selectionStart || 0, ae.selectionEnd || 0);
              if (s1 > s0) {
                ae.value = v.slice(0, s0) + v.slice(s1);
                ae.setSelectionRange(s0, s0);
              }
            } else {
              const ctx = _ensureEditableRange();
              if (ctx && !ctx.r.collapsed) ctx.r.deleteContents();
            }
          }
        }
        return true;
      }
      if (cmd === 'inserttext') {
        const text = (value !== undefined && value !== null) ? String(value) : '';
        if (isFormText) {
          const v = String(ae.value || '');
          const pos = Math.min(v.length, ae.selectionStart || 0);
          ae.value = v.slice(0, pos) + text + v.slice(pos);
          if (typeof ae.setSelectionRange === 'function') ae.setSelectionRange(pos + text.length, pos + text.length);
          ae.dispatchEvent(new InputEvent('input', { bubbles: true, data: text, inputType: 'insertText' }));
          return true;
        }
        const ctx = _ensureEditableRange();
        if (!ctx) return false;
        const { r, host } = ctx;
        if (!r.collapsed) r.deleteContents();
        if (r.startContainer.nodeType === 3) {
          const cur = r.startContainer.nodeValue || '';
          const off = r.startOffset;
          r.startContainer.nodeValue = cur.slice(0, off) + text + cur.slice(off);
          r.setStart(r.startContainer, off + text.length);
          r.collapse(true);
        } else {
          const tn = doc.createTextNode(text);
          r.insertNode(tn);
          r.setStart(tn, text.length);
          r.collapse(true);
        }
        host.dispatchEvent(new InputEvent('input', { bubbles: true, data: text, inputType: 'insertText' }));
        return true;
      }
      if (cmd === 'delete' || cmd === 'forwarddelete') {
        if (isFormText) {
          const v = String(ae.value || '');
          const pos = Math.min(v.length, ae.selectionStart || 0);
          if (cmd === 'delete' && pos > 0) {
            ae.value = v.slice(0, pos - 1) + v.slice(pos);
            ae.setSelectionRange(pos - 1, pos - 1);
          } else if (cmd === 'forwarddelete' && pos < v.length) {
            ae.value = v.slice(0, pos) + v.slice(pos + 1);
            ae.setSelectionRange(pos, pos);
          }
          ae.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: cmd === 'delete' ? 'deleteContentBackward' : 'deleteContentForward' }));
          return true;
        }
        const ctx = _ensureEditableRange();
        if (!ctx) return false;
        const { r, host } = ctx;
        if (!r.collapsed) {
          r.deleteContents();
        } else if (r.startContainer.nodeType === 3) {
          const cur = r.startContainer.nodeValue || '';
          const off = r.startOffset;
          if (cmd === 'delete' && off > 0) {
            r.startContainer.nodeValue = cur.slice(0, off - 1) + cur.slice(off);
            r.setStart(r.startContainer, off - 1);
            r.collapse(true);
          } else if (cmd === 'forwarddelete' && off < cur.length) {
            r.startContainer.nodeValue = cur.slice(0, off) + cur.slice(off + 1);
            r.setStart(r.startContainer, off);
            r.collapse(true);
          }
        } else if (r.startContainer.nodeType === 1 && cmd === 'delete' && r.startOffset > 0) {
          const prev = r.startContainer.childNodes && r.startContainer.childNodes[r.startOffset - 1];
          if (prev && prev.nodeType === 3 && (prev.nodeValue || '').length > 0) {
            const s = prev.nodeValue;
            prev.nodeValue = s.slice(0, -1);
            r.setStart(prev, prev.nodeValue.length);
            r.collapse(true);
          } else if (prev && r.startContainer.removeChild) {
            r.startContainer.removeChild(prev);
            r.setStart(r.startContainer, r.startOffset - 1);
            r.collapse(true);
          }
        }
        host.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: cmd === 'delete' ? 'deleteContentBackward' : 'deleteContentForward' }));
        return true;
      }
      if (cmd === 'bold' || cmd === 'italic' || cmd === 'underline') {
        const ctx = _ensureEditableRange();
        if (!ctx || ctx.r.collapsed) return false;
        const tag = cmd === 'bold' ? 'b' : (cmd === 'italic' ? 'i' : 'u');
        const wrap = doc.createElement(tag);
        const frag = ctx.r.extractContents();
        if (frag) wrap.appendChild(frag);
        ctx.r.insertNode(wrap);
        ctx.r.selectNodeContents(wrap);
        return true;
      }
      return false;
    };

    // --- Rich Intl enhancements (formatToParts & formatRange for NumberFormat & DateTimeFormat) ---
    if (G.Intl && G.Intl.NumberFormat && G.Intl.NumberFormat.prototype) {
      if (typeof G.Intl.NumberFormat.prototype.formatToParts !== 'function') {
        G.Intl.NumberFormat.prototype.formatToParts = function(value) {
          const str = this.format(value);
          const opts = this.resolvedOptions ? this.resolvedOptions() : {};
          if (str === 'NaN') return [{ type: 'nan', value: 'NaN' }];
          const parts = [];
          let s = str;
          if (s.startsWith('-')) { parts.push({ type: 'minusSign', value: '-' }); s = s.slice(1); }
          else if (s.startsWith('+')) { parts.push({ type: 'plusSign', value: '+' }); s = s.slice(1); }
          if (s === '\u221e') { parts.push({ type: 'infinity', value: '\u221e' }); return parts; }
          const lang = String(opts.locale || 'en').split('-')[0].toLowerCase();
          const euroSep = ['de','es','it','pt','nl','da'].indexOf(lang) >= 0;
          const spaceSep = ['fr','ru','fi','sv','pl'].indexOf(lang) >= 0;
          const grpSep = euroSep ? '.' : (spaceSep ? ' ' : ',');
          const decSep = (euroSep || spaceSep) ? ',' : '.';
          let suffixParts = [];
          if (opts.style === 'currency') {
            if (euroSep || spaceSep) {
              const spIdx = s.lastIndexOf(' ');
              if (spIdx >= 0) {
                suffixParts.push({ type: 'literal', value: ' ' }, { type: 'currency', value: s.slice(spIdx + 1) });
                s = s.slice(0, spIdx);
              }
            } else {
              const m = /^([^0-9]+?)(\s*)(?=[0-9])/.exec(s);
              if (m) {
                parts.push({ type: 'currency', value: m[1] });
                if (m[2]) parts.push({ type: 'literal', value: m[2] });
                s = s.slice(m[0].length);
              }
            }
          } else if (opts.style === 'percent' && s.endsWith('%')) {
            suffixParts.push({ type: 'percentSign', value: '%' });
            s = s.slice(0, -1);
          }
          if (opts.notation === 'compact') {
            const cm = /( trillion| billion| million| thousand|[KMBT])$/.exec(s);
            if (cm) {
              const raw = cm[1];
              if (raw.startsWith(' ')) {
                suffixParts.unshift({ type: 'literal', value: ' ' }, { type: 'compact', value: raw.slice(1) });
              } else {
                suffixParts.unshift({ type: 'compact', value: raw });
              }
              s = s.slice(0, s.length - raw.length);
            }
          }
          const dIdx = s.indexOf(decSep);
          const intStr = dIdx >= 0 ? s.slice(0, dIdx) : s;
          const fracStr = dIdx >= 0 ? s.slice(dIdx + 1) : '';
          if (intStr.length > 0) {
            if (opts.useGrouping !== false && intStr.indexOf(grpSep) >= 0) {
              const chunks = intStr.split(grpSep);
              for (let i = 0; i < chunks.length; i++) {
                if (i > 0) parts.push({ type: 'group', value: grpSep });
                parts.push({ type: 'integer', value: chunks[i] });
              }
            } else {
              parts.push({ type: 'integer', value: intStr });
            }
          }
          if (dIdx >= 0) {
            parts.push({ type: 'decimal', value: decSep });
            if (fracStr.length > 0) parts.push({ type: 'fraction', value: fracStr });
          }
          for (const sp of suffixParts) parts.push(sp);
          return parts;
        };
      }
      if (typeof G.Intl.NumberFormat.prototype.formatRange !== 'function') {
        G.Intl.NumberFormat.prototype.formatRange = function(start, end) {
          const a = this.format(start), b = this.format(end);
          return a === b ? ('~' + a) : (a + ' \u2013 ' + b);
        };
      }
      if (typeof G.Intl.NumberFormat.prototype.formatRangeToParts !== 'function') {
        G.Intl.NumberFormat.prototype.formatRangeToParts = function(start, end) {
          const pa = this.formatToParts(start).map(p => ({ type: p.type, value: p.value, source: 'startRange' }));
          const pb = this.formatToParts(end).map(p => ({ type: p.type, value: p.value, source: 'endRange' }));
          return pa.concat([{ type: 'literal', value: ' \u2013 ', source: 'shared' }], pb);
        };
      }
    }
    if (G.Intl && G.Intl.DateTimeFormat && G.Intl.DateTimeFormat.prototype) {
      if (typeof G.Intl.DateTimeFormat.prototype.formatToParts !== 'function') {
        G.Intl.DateTimeFormat.prototype.formatToParts = function(date) {
          const str = this.format(date);
          const opts = this.resolvedOptions ? this.resolvedOptions() : {};
          const lang = String(opts.locale || 'en').split('-')[0].toLowerCase();
          const wkRe = /^(Sunday|Monday|Tuesday|Wednesday|Thursday|Friday|Saturday|Sun|Mon|Tue|Wed|Thu|Fri|Sat)\b/;
          const monRe = /^(January|February|March|April|May|June|July|August|September|October|November|December|Jan|Feb|Mar|Apr|Jun|Jul|Aug|Sep|Oct|Nov|Dec)\b/;
          const parts = [];
          let i = 0;
          let seenTextMonth = false;
          let numDateIdx = 0;
          let inTime = false;
          let timeIdx = 0;
          const dateOrder = (lang === 'ja' || lang === 'zh' || lang === 'sv')
            ? ['year', 'month', 'day']
            : ((lang === 'de' || lang === 'fr' || lang === 'es' || lang === 'it') ? ['day', 'month', 'year'] : ['month', 'day', 'year']);
          while (i < str.length) {
            const rest = str.slice(i);
            let m;
            if ((m = wkRe.exec(rest))) {
              parts.push({ type: 'weekday', value: m[1] });
              i += m[1].length;
            } else if ((m = monRe.exec(rest))) {
              parts.push({ type: 'month', value: m[1] });
              seenTextMonth = true;
              i += m[1].length;
            } else if (/^(AM|PM)\b/.test(rest)) {
              parts.push({ type: 'dayPeriod', value: rest.slice(0, 2) });
              i += 2;
            } else if (/^(UTC|GMT)\b/.test(rest)) {
              parts.push({ type: 'timeZoneName', value: rest.slice(0, 3) });
              i += 3;
            } else if ((m = /^\d+/.exec(rest))) {
              const num = m[0];
              const nextCh = str[i + num.length];
              if (nextCh === ':' || inTime) {
                inTime = true;
                const tk = timeIdx === 0 ? 'hour' : (timeIdx === 1 ? 'minute' : 'second');
                parts.push({ type: tk, value: num });
                timeIdx++;
              } else if (seenTextMonth) {
                const tk = num.length === 4 ? 'year' : (parts.some(p => p.type === 'day') ? 'year' : 'day');
                parts.push({ type: tk, value: num });
              } else {
                const tk = dateOrder[Math.min(numDateIdx, 2)];
                parts.push({ type: tk, value: num });
                numDateIdx++;
              }
              i += num.length;
            } else {
              let j = i + 1;
              while (j < str.length && !/^[A-Za-z0-9]/.test(str.slice(j))) j++;
              const lit = str.slice(i, j);
              if (lit.indexOf(':') >= 0) inTime = true;
              parts.push({ type: 'literal', value: lit });
              i = j;
            }
          }
          return parts;
        };
      }
      if (typeof G.Intl.DateTimeFormat.prototype.formatRange !== 'function') {
        G.Intl.DateTimeFormat.prototype.formatRange = function(start, end) {
          const a = this.format(start), b = this.format(end);
          return a === b ? a : (a + ' \u2013 ' + b);
        };
      }
    }
    if (G.Event && G.Event.prototype && !G.Event.prototype.initEvent) {
      G.Event.prototype.initEvent = function(type, bubbles, cancelable) {
        this.type = String(type || '');
        this.bubbles = !!bubbles;
        this.cancelable = !!cancelable;
      };
    }
    if (G.CustomEvent && G.CustomEvent.prototype && !G.CustomEvent.prototype.initCustomEvent) {
      G.CustomEvent.prototype.initCustomEvent = function(type, bubbles, cancelable, detail) {
        this.type = String(type || '');
        this.bubbles = !!bubbles;
        this.cancelable = !!cancelable;
        this.detail = detail !== undefined ? detail : null;
      };
    }
    Document.prototype.createEvent = function(iface) {
      const k = String(iface || '').toLowerCase();
      if (k === 'customevent' && typeof G.CustomEvent === 'function') return new G.CustomEvent('');
      if ((k === 'mouseevent' || k === 'mouseevents') && typeof G.MouseEvent === 'function') return new G.MouseEvent('');
      if ((k === 'uievent' || k === 'uievents') && typeof G.UIEvent === 'function') return new G.UIEvent('');
      if ((k === 'keyboardevent' || k === 'keyevents') && typeof G.KeyboardEvent === 'function') return new G.KeyboardEvent('');
      const ev = new G.Event('');
      ev.initCustomEvent = function(t, b, c, d) { this.type = String(t || ''); this.bubbles = !!b; this.cancelable = !!c; this.detail = d !== undefined ? d : null; };
      return ev;
    };
    Document.prototype.createTreeWalker = function(root, whatToShow, filter) {
      return new TreeWalker(root, whatToShow, filter);
    };
    Document.prototype.createNodeIterator = function(root, whatToShow, filter) {
      return new NodeIterator(root, whatToShow, filter);
    };
    Document.prototype.getElementsByName = function(name) { return this.querySelectorAll('[name="' + String(name).replace(/"/g, '\\"') + '"]'); };
    Document.prototype.execCommand = doc.execCommand;

    // HTML §8.1.7.2 GlobalEventHandlers & WindowEventHandlers IDL attributes
    const _globalEventNames = [
      'abort','animationcancel','animationend','animationiteration','animationstart',
      'auxclick','beforeinput','blur','cancel','canplay','canplaythrough','change',
      'click','close','contextmenu','copy','cut','dblclick','drag','dragend',
      'dragenter','dragleave','dragover','dragstart','drop','durationchange',
      'emptied','ended','error','focus','focusin','focusout','formdata',
      'gotpointercapture','input','invalid','keydown','keypress','keyup','load',
      'loadeddata','loadedmetadata','loadstart','lostpointercapture','mousedown',
      'mouseenter','mouseleave','mousemove','mouseout','mouseover','mouseup',
      'paste','pause','play','playing','pointercancel','pointerdown','pointerenter',
      'pointerleave','pointermove','pointerout','pointerover','pointerup','progress',
      'ratechange','reset','resize','scroll','scrollend','securitypolicyviolation',
      'seeked','seeking','select','selectionchange','selectstart','slotchange',
      'stalled','submit','suspend','timeupdate','toggle','transitioncancel',
      'transitionend','transitionrun','transitionstart','volumechange','waiting','wheel'
    ];
    const _windowExtraEventNames = [
      'beforeunload','hashchange','message','messageerror','offline','online',
      'pagehide','pageshow','popstate','rejectionhandled','storage',
      'unhandledrejection','unload'
    ];
    const _docExtraEventNames = ['readystatechange','visibilitychange'];
    const _defEvProp = (proto, ev, compileAttr) => {
      const prop = 'on' + ev;
      if (Object.prototype.hasOwnProperty.call(proto, prop)) return;
      const slot = '__on_' + ev;
      Object.defineProperty(proto, prop, {
        get() {
          if (Object.prototype.hasOwnProperty.call(this, slot)) return this[slot];
          if (compileAttr && typeof this.getAttribute === 'function') {
            const code = this.getAttribute(prop);
            if (code !== null) {
              try { return new Function('event', code); } catch (_) { return null; }
            }
          }
          return null;
        },
        set(v) {
          this[slot] = (typeof v === 'function') ? v : null;
        },
        enumerable: true,
        configurable: true
      });
    };
    for (let i = 0; i < _globalEventNames.length; i++) {
      const ev = _globalEventNames[i];
      _defEvProp(HTMLElement.prototype, ev, true);
      _defEvProp(SVGElement.prototype, ev, true);
      _defEvProp(Document.prototype, ev, false);
      _defEvProp(Window.prototype, ev, false);
    }
    for (let i = 0; i < _windowExtraEventNames.length; i++) {
      _defEvProp(Window.prototype, _windowExtraEventNames[i], false);
    }
    for (let i = 0; i < _docExtraEventNames.length; i++) {
      _defEvProp(Document.prototype, _docExtraEventNames[i], false);
    }
    // Bind common WindowEventHandlers onto globalThis so bare identifiers like `onload`
    // evaluate to `null` (HTML §8.1.7.2) instead of throwing ReferenceError.
    for (const ev of ['load','error','resize','scroll','hashchange','popstate','message',
                      'messageerror','unload','beforeunload','pageshow','pagehide',
                      'focus','blur','online','offline','storage','unhandledrejection',
                      'rejectionhandled','click','keydown','keyup','input','change']) {
      const prop = 'on' + ev;
      if (!Object.prototype.hasOwnProperty.call(G, prop)) G[prop] = null;
    }

    if (typeof _rawCreateElement === 'function') {
      doc.createElement = function(tag) {
        const el = _rawCreateElement.call(this, tag);
        if (el) {
          const k = String(tag || '').toLowerCase();
          const ctor = _ceDefs.get(k);
          if (ctor) _upgradeCustomElement(el, ctor);
        }
        return el;
      };
    }
    if (typeof _rawCreateElementNS === 'function') {
      doc.createElementNS = function(ns, tag) {
        const el = _rawCreateElementNS.call(this, ns, tag);
        if (el) {
          if (ns) el.__brwsr_ns = String(ns);
          if (ns === 'http://www.w3.org/2000/svg' && !(el instanceof SVGElement)) {
            try { Object.setPrototypeOf(el, SVGElement.prototype); } catch (_) {}
          }
          if (!ns || ns === 'http://www.w3.org/1999/xhtml') {
            const raw = String(tag || '');
            const ci = raw.indexOf(':');
            const k = (ci >= 0 ? raw.slice(ci + 1) : raw).toLowerCase();
            const ctor = _ceDefs.get(k);
            if (ctor) _upgradeCustomElement(el, ctor);
          }
        }
        return el;
      };
    }
  }

  // --- Lazy-loaded heavy Web API subsystem getters on Window.prototype ---
  if (typeof Window === 'function' && Window.prototype) {
    const wp = Window.prototype;
    const regLazy = (chunkId, names) => {
      const hasOwn = Object.prototype.hasOwnProperty;
      const materialize = () => {
        for (let j = 0; j < names.length; j++) {
          const k = names[j];
          if (hasOwn.call(wp, k)) delete wp[k];
          if (hasOwn.call(G, k)) Object.defineProperty(G, k, { value: undefined, writable: true, enumerable: true, configurable: true });
        }
        if (typeof G.__brwsr_load_lazy === 'function') G.__brwsr_load_lazy(chunkId);
      };
      for (let i = 0; i < names.length; i++) {
        const nm = names[i];
        const target = hasOwn.call(G, nm) ? G : wp;
        Object.defineProperty(target, nm, {
          configurable: true,
          enumerable: true,
          get() {
            materialize();
            return G[nm];
          },
          set(v) {
            if (this === G) {
              if (hasOwn.call(wp, nm)) delete wp[nm];
              Object.defineProperty(G, nm, { value: v, writable: true, enumerable: true, configurable: true });
            } else {
              Object.defineProperty(this, nm, { value: v, writable: true, enumerable: true, configurable: true });
            }
          }
        });
      }
    };
    regLazy(0, ['CanvasGradient', 'CanvasRenderingContext2D', 'Path2D', 'ImageBitmap', 'createImageBitmap', 'ImageData', 'OffscreenCanvas', 'OffscreenCanvasRenderingContext2D']);
    regLazy(1, ['WebGLRenderingContext', 'WebGL2RenderingContext', 'WebGLBuffer', 'WebGLShader', 'WebGLProgram', 'WebGLTexture', 'WebGLFramebuffer', 'WebGLRenderbuffer', 'WebGLVertexArrayObject', 'WebGLSampler', 'WebGLSync', 'WebGLQuery', 'WebGLUniformLocation', 'WebGLActiveInfo', 'WebGLShaderPrecisionFormat', 'WebGLContextEvent']);
    regLazy(2, ['Cache', 'CacheStorage', 'ServiceWorker', 'ServiceWorkerRegistration', 'ServiceWorkerContainer', 'caches']);
    regLazy(3, ['IDBKeyRange', 'IDBRequest', 'IDBOpenDBRequest', 'IDBObjectStore', 'IDBIndex', 'IDBCursor', 'IDBCursorWithValue', 'IDBTransaction', 'IDBDatabase', 'IDBFactory', 'indexedDB']);
    regLazy(4, ['MediaSource', 'SourceBuffer', 'MediaStreamTrack', 'MediaStream', 'MediaDeviceInfo', 'MediaDevices', 'MediaRecorder', 'RTCSessionDescription', 'RTCIceCandidate', 'RTCDataChannel', 'RTCRtpSender', 'RTCRtpReceiver', 'RTCRtpTransceiver', 'RTCPeerConnection', 'webkitRTCPeerConnection', 'AudioBuffer', 'AudioNode', 'GainNode', 'OscillatorNode', 'AudioBufferSourceNode', 'AudioContext', 'webkitAudioContext', 'OfflineAudioContext', 'webkitOfflineAudioContext']);
    regLazy(5, ['ReadableStream', 'WritableStream', 'TransformStream', 'TextEncoderStream', 'TextDecoderStream', 'DecompressionStream', 'CompressionStream', 'ByteLengthQueuingStrategy', 'CountQueuingStrategy']);
  }
})(globalThis);
)JS";

constexpr const char* kLazyCanvas2D = R"JS(
(function(G) {
  const DOMMatrix = G.DOMMatrix;
  // --- HTMLCanvasElement & CanvasRenderingContext2D (real pixel-backed native 2D canvas) ---
  class CanvasGradient {
    constructor(type, x0, y0, r0, x1, y1, r1) {
      this.__grad = type; this.x0 = +x0 || 0; this.y0 = +y0 || 0; this.r0 = +r0 || 0;
      this.x1 = +x1 || 0; this.y1 = +y1 || 0; this.r1 = +r1 || 0;
      this.stops = [];
    }
    addColorStop(offset, color) { this.stops.push([+offset || 0, String(color || '#000')]); }
  }
  class CanvasRenderingContext2D {
    constructor(canvas) {
      this.canvas = canvas;
      this._fillStyle = '#000000';
      this._strokeStyle = '#000000';
      this._globalAlpha = 1;
      this._lineWidth = 1;
      this._font = '10px sans-serif';
      this._textAlign = 'start';
      this._textBaseline = 'alphabetic';
      this.globalCompositeOperation = 'source-over';
      this.lineCap = 'butt';
      this.lineJoin = 'miter';
      this.miterLimit = 10;
      this.lineDashOffset = 0;
      this._lineDash = [];
      this.shadowBlur = 0;
      this.shadowColor = 'rgba(0, 0, 0, 0)';
      this.shadowOffsetX = 0;
      this.shadowOffsetY = 0;
      this.imageSmoothingEnabled = true;
      this._op('init');
    }
    _op(name, a, b, c, d, e, f, g, h, i) {
      return typeof G.__brwsr_canvas_op === 'function' ? G.__brwsr_canvas_op(this.canvas, name, a, b, c, d, e, f, g, h, i) : undefined;
    }
    get fillStyle() { return this._fillStyle; }
    set fillStyle(v) { this._fillStyle = v; this._op('fillStyle', v); }
    get strokeStyle() { return this._strokeStyle; }
    set strokeStyle(v) { this._strokeStyle = v; this._op('strokeStyle', v); }
    get globalAlpha() { return this._globalAlpha; }
    set globalAlpha(v) { this._globalAlpha = +v; this._op('globalAlpha', +v); }
    get lineWidth() { return this._lineWidth; }
    set lineWidth(v) { this._lineWidth = +v; this._op('lineWidth', +v); }
    get font() { return this._font; }
    set font(v) { this._font = String(v); this._op('font', this._font); }
    get textAlign() { return this._textAlign; }
    set textAlign(v) { this._textAlign = String(v); this._op('textAlign', this._textAlign); }
    get textBaseline() { return this._textBaseline; }
    set textBaseline(v) { this._textBaseline = String(v); this._op('textBaseline', this._textBaseline); }
    fillRect(x, y, w, h) { this._op('fillRect', +x || 0, +y || 0, +w || 0, +h || 0); }
    clearRect(x, y, w, h) { this._op('clearRect', +x || 0, +y || 0, +w || 0, +h || 0); }
    strokeRect(x, y, w, h) { this._op('strokeRect', +x || 0, +y || 0, +w || 0, +h || 0); }
    beginPath() { this._op('beginPath'); }
    moveTo(x, y) { this._op('moveTo', +x || 0, +y || 0); }
    lineTo(x, y) { this._op('lineTo', +x || 0, +y || 0); }
    closePath() { this._op('closePath'); }
    arc(x, y, r, sa, ea, ccw) { this._op('arc', +x || 0, +y || 0, +r || 0, +sa || 0, +ea || 0, !!ccw); }
    arcTo(x1, y1, x2, y2) { this._op('lineTo', +x1 || 0, +y1 || 0); this._op('lineTo', +x2 || 0, +y2 || 0); }
    bezierCurveTo(cp1x, cp1y, cp2x, cp2y, x, y) { this._op('bezierCurveTo', +cp1x || 0, +cp1y || 0, +cp2x || 0, +cp2y || 0, +x || 0, +y || 0); }
    quadraticCurveTo(cpx, cpy, x, y) { this._op('quadraticCurveTo', +cpx || 0, +cpy || 0, +x || 0, +y || 0); }
    ellipse(x, y, rx, ry, rot, sa, ea, ccw) { this._op('ellipse', +x || 0, +y || 0, +rx || 0, +ry || 0, +rot || 0, +sa || 0, +ea || 0, !!ccw); }
    rect(x, y, w, h) { this._op('rect', +x || 0, +y || 0, +w || 0, +h || 0); }
    roundRect(x, y, w, h, r) { const rv = Array.isArray(r) ? (+r[0] || 0) : (+r || 0); this._op('roundRect', +x || 0, +y || 0, +w || 0, +h || 0, rv); }
    _replayPath(p) {
      if (!p || !Array.isArray(p._ops)) return;
      this.beginPath();
      for (let i = 0; i < p._ops.length; i++) {
        const op = p._ops[i];
        const fn = op && this[op[0]];
        if (typeof fn === 'function') fn.apply(this, op.slice(1));
      }
    }
    fill(a, b) {
      if (a instanceof Path2D) {
        this._replayPath(a);
        this._op('fill', b === 'evenodd');
      } else {
        this._op('fill', a === 'evenodd');
      }
    }
    stroke(p) {
      if (p instanceof Path2D) this._replayPath(p);
      this._op('stroke');
    }
    save() { this._op('save'); }
    restore() { this._op('restore'); }
    translate(x, y) { this._op('translate', +x || 0, +y || 0); }
    scale(x, y) { this._op('scale', +x || 0, +y || 0); }
    rotate(a) { this._op('rotate', +a || 0); }
    transform(a, b, c, d, e, f) { this._op('transform', +a || 0, +b || 0, +c || 0, +d || 0, +e || 0, +f || 0); }
    setTransform(a, b, c, d, e, f) {
      if (a && typeof a === 'object') {
        const ma = a.a !== undefined ? +a.a : (a.m11 !== undefined ? +a.m11 : 1);
        const mb = a.b !== undefined ? +a.b : (a.m12 !== undefined ? +a.m12 : 0);
        const mc = a.c !== undefined ? +a.c : (a.m21 !== undefined ? +a.m21 : 0);
        const md = a.d !== undefined ? +a.d : (a.m22 !== undefined ? +a.m22 : 1);
        const me = a.e !== undefined ? +a.e : (a.m41 !== undefined ? +a.m41 : 0);
        const mf = a.f !== undefined ? +a.f : (a.m42 !== undefined ? +a.m42 : 0);
        this._op('setTransform', ma, mb, mc, md, me, mf);
      } else {
        this._op('setTransform', +a || 0, +b || 0, +c || 0, +d || 0, +e || 0, +f || 0);
      }
    }
    resetTransform() { this._op('resetTransform'); }
    getTransform() {
      const m = this._op('getTransform') || { a: 1, b: 0, c: 0, d: 1, e: 0, f: 0 };
      return new DOMMatrix([m.a, m.b, m.c, m.d, m.e, m.f]);
    }
    getContextAttributes() { return { alpha: true, colorSpace: 'srgb', desynchronized: false, willReadFrequently: false }; }
    clip() {}
    setLineDash(segs) {
      if (!segs || typeof segs[Symbol.iterator] !== 'function') return;
      const out = [];
      for (const v of segs) {
        const n = Number(v);
        if (!isFinite(n) || n < 0) return;
        out.push(n);
      }
      this._lineDash = (out.length % 2 === 1) ? out.concat(out) : out;
    }
    getLineDash() { return this._lineDash ? this._lineDash.slice() : []; }
    isPointInPath() { return false; }
    measureText(s) {
      const str = String(s === undefined ? '' : s);
      const w = this._op('measureText', str);
      const width = typeof w === 'number' ? w : str.length * 8;
      return {
        width,
        actualBoundingBoxLeft: 0,
        actualBoundingBoxRight: width,
        actualBoundingBoxAscent: 8,
        actualBoundingBoxDescent: 2,
        fontBoundingBoxAscent: 10,
        fontBoundingBoxDescent: 3,
        emHeightAscent: 10,
        emHeightDescent: 3
      };
    }
    fillText(s, x, y) { this._op('fillText', String(s === undefined ? '' : s), +x || 0, +y || 0); }
    strokeText(s, x, y) { this._op('fillText', String(s === undefined ? '' : s), +x || 0, +y || 0); }
    drawImage(src, a, b, c, d, e, f, g, h) {
      if (!src) return;
      const target = (src && src.__brwsr_node) ? src.__brwsr_node : src;
      if (arguments.length === 3) this._op('drawImage', target, undefined, undefined, undefined, undefined, +a || 0, +b || 0, undefined, undefined);
      else if (arguments.length === 5) this._op('drawImage', target, undefined, undefined, undefined, undefined, +a || 0, +b || 0, +c || 0, +d || 0);
      else if (arguments.length >= 9) this._op('drawImage', target, +a || 0, +b || 0, +c || 0, +d || 0, +e || 0, +f || 0, +g || 0, +h || 0);
    }
    createImageData(w, h) {
      let iw, ih;
      if (w && typeof w === 'object' && typeof w.width === 'number') {
        iw = w.width | 0; ih = w.height | 0;
      } else {
        iw = Math.max(0, w | 0); ih = Math.max(0, h | 0);
      }
      return (iw > 0 && ih > 0) ? new ImageData(iw, ih) : { width: iw, height: ih, data: new Uint8ClampedArray(0), colorSpace: 'srgb' };
    }
    getImageData(x, y, w, h) {
      const iw = Math.max(0, w | 0), ih = Math.max(0, h | 0);
      const raw = this._op('getImageData', x | 0, y | 0, iw, ih);
      let data;
      if (raw instanceof Uint8ClampedArray && raw.length === iw * ih * 4) {
        data = raw;
      } else {
        data = new Uint8ClampedArray(iw * ih * 4);
        if (raw && raw.length) { for (let i = 0; i < data.length && i < raw.length; i++) data[i] = raw[i]; }
      }
      return (iw > 0 && ih > 0) ? new ImageData(data, iw, ih) : { width: iw, height: ih, data, colorSpace: 'srgb' };
    }
    putImageData(imgData, dx, dy) {
      if (!imgData || !imgData.data) return;
      this._op('putImageData', imgData.data, imgData.width | 0, imgData.height | 0, dx | 0, dy | 0);
    }
    createLinearGradient(x0, y0, x1, y1) { return new CanvasGradient('linear', x0, y0, 0, x1, y1, 0); }
    createRadialGradient(x0, y0, r0, x1, y1, r1) { return new CanvasGradient('radial', x0, y0, r0, x1, y1, r1); }
    createPattern() { return {}; }
  }
  class Path2D {
    constructor(src) {
      this._ops = [];
      if (src instanceof Path2D) this._ops = src._ops.slice();
      else if (typeof src === 'string') this._d = src;
    }
    addPath(p) { if (p && Array.isArray(p._ops)) this._ops.push(...p._ops); }
    closePath() { this._ops.push(['closePath']); }
    moveTo(x, y) { this._ops.push(['moveTo', +x || 0, +y || 0]); }
    lineTo(x, y) { this._ops.push(['lineTo', +x || 0, +y || 0]); }
    bezierCurveTo(a, b, c, d, e, f) { this._ops.push(['bezierCurveTo', +a||0, +b||0, +c||0, +d||0, +e||0, +f||0]); }
    quadraticCurveTo(a, b, c, d) { this._ops.push(['quadraticCurveTo', +a||0, +b||0, +c||0, +d||0]); }
    arc(x, y, r, s, e, ccw) { this._ops.push(['arc', +x||0, +y||0, +r||0, +s||0, +e||0, !!ccw]); }
    arcTo(x1, y1, x2, y2, r) { this._ops.push(['arcTo', +x1||0, +y1||0, +x2||0, +y2||0, +r||0]); }
    ellipse(x, y, rx, ry, rot, s, e, ccw) { this._ops.push(['ellipse', +x||0, +y||0, +rx||0, +ry||0, +rot||0, +s||0, +e||0, !!ccw]); }
    rect(x, y, w, h) { this._ops.push(['rect', +x||0, +y||0, +w||0, +h||0]); }
    roundRect(x, y, w, h, radii) {
      const r = Array.isArray(radii) ? (+radii[0] || 0) : (+radii || 0);
      this._ops.push(['roundRect', +x||0, +y||0, +w||0, +h||0, r]);
    }
  }
  G.Path2D = Path2D;
  G.CanvasGradient = CanvasGradient;
  G.CanvasRenderingContext2D = CanvasRenderingContext2D;
  CanvasRenderingContext2D.prototype.roundRect = function(x, y, w, h, radii) {
    const rx = +x || 0, ry = +y || 0, rw = +w || 0, rh = +h || 0;
    const rad = Math.min(Math.abs(rw) / 2, Math.abs(rh) / 2, Math.max(0, Array.isArray(radii) ? (+radii[0] || 0) : (+radii || 0)));
    this.moveTo(rx + rad, ry);
    this.lineTo(rx + rw - rad, ry);
    this.quadraticCurveTo(rx + rw, ry, rx + rw, ry + rad);
    this.lineTo(rx + rw, ry + rh - rad);
    this.quadraticCurveTo(rx + rw, ry + rh, rx + rw - rad, ry + rh);
    this.lineTo(rx + rad, ry + rh);
    this.quadraticCurveTo(rx, ry + rh, rx, ry + rh - rad);
    this.lineTo(rx, ry + rad);
    this.quadraticCurveTo(rx, ry, rx + rad, ry);
    this.closePath();
  };
  class ImageBitmap {
    constructor(node, w, h) {
      this.__brwsr_node = node || null;
      this.width = Math.max(0, w | 0);
      this.height = Math.max(0, h | 0);
    }
    close() {
      this.__brwsr_node = null;
      this.width = 0;
      this.height = 0;
    }
  }
  G.ImageBitmap = ImageBitmap;
  G.createImageBitmap = function(source, sx, sy, sw, sh) {
    if (!source) return Promise.reject(new G.DOMException('Invalid image source', 'InvalidStateError'));
    const hasCrop = arguments.length >= 5;
    let payload = source;
    if (source instanceof ImageBitmap) payload = source.__brwsr_node;
    else if (source instanceof OffscreenCanvas) payload = source.__brwsr_node;
    else if (typeof G.Blob === 'function' && source instanceof G.Blob) payload = source._u8;
    if (!payload || typeof G.__brwsr_create_image_bitmap !== 'function') {
      return Promise.reject(new G.DOMException('Unable to create ImageBitmap', 'InvalidStateError'));
    }
    const res = hasCrop
      ? G.__brwsr_create_image_bitmap(payload, true, sx | 0, sy | 0, sw | 0, sh | 0)
      : G.__brwsr_create_image_bitmap(payload, false, 0, 0, 0, 0);
    if (!Array.isArray(res) || !res[0]) {
      return Promise.reject(new G.DOMException('Unable to decode ImageBitmap', 'InvalidStateError'));
    }
    return Promise.resolve(new ImageBitmap(res[0], res[1] | 0, res[2] | 0));
  };
  class ImageData {
    constructor(a, b, c) {
      let data, w, h;
      if (a && typeof a === 'object' && typeof a.length === 'number') {
        data = (a instanceof Uint8ClampedArray) ? a : new Uint8ClampedArray(a);
        w = b | 0;
        if (w <= 0) throw new RangeError('Invalid ImageData width');
        h = (c !== undefined && typeof c === 'number') ? (c | 0) : ((data.length / (w * 4)) | 0);
        if (h <= 0 || data.length !== w * h * 4) throw new RangeError('Invalid ImageData dimensions');
      } else {
        w = a | 0;
        h = b | 0;
        if (w <= 0 || h <= 0) throw new RangeError('Invalid ImageData dimensions');
        data = new Uint8ClampedArray(w * h * 4);
      }
      this.width = w;
      this.height = h;
      this.data = data;
      this.colorSpace = 'srgb';
    }
  }
  G.ImageData = ImageData;

  class OffscreenCanvasRenderingContext2D extends CanvasRenderingContext2D {}
  class OffscreenCanvas extends G.EventTarget {
    constructor(w, h) {
      super();
      const cw = Math.max(0, w | 0), ch = Math.max(0, h | 0);
      this.__brwsr_node = (G.document && typeof G.document.createElement === 'function')
        ? G.document.createElement('canvas') : null;
      if (this.__brwsr_node) {
        this.__brwsr_node.setAttribute('width', String(cw));
        this.__brwsr_node.setAttribute('height', String(ch));
      }
      this._w = cw;
      this._h = ch;
    }
    get width() { return this._w; }
    set width(v) {
      this._w = Math.max(0, v | 0);
      if (this.__brwsr_node) this.__brwsr_node.setAttribute('width', String(this._w));
    }
    get height() { return this._h; }
    set height(v) {
      this._h = Math.max(0, v | 0);
      if (this.__brwsr_node) this.__brwsr_node.setAttribute('height', String(this._h));
    }
    getContext(type, attrs) {
      const target = this.__brwsr_node || this;
      const t = String(type || '').toLowerCase();
      if (t === '2d') {
        if (this.__brwsr_ctx_type && this.__brwsr_ctx_type !== '2d') return null;
        if (!this.__brwsr_ctx2d) {
          this.__brwsr_ctx2d = new OffscreenCanvasRenderingContext2D(target);
          this.__brwsr_ctx_type = '2d';
        }
        return this.__brwsr_ctx2d;
      }
      if (t === 'webgl2') {
        if (this.__brwsr_ctx_type && this.__brwsr_ctx_type !== 'webgl2') return null;
        if (this.__brwsr_ctxgl) return this.__brwsr_ctxgl;
        if (typeof G.__brwsr_webgl_op !== 'function' || !G.__brwsr_webgl_op(target, 'init', true)) return null;
        this.__brwsr_ctxgl = new G.WebGL2RenderingContext(this, attrs, target);
        this.__brwsr_ctx_type = 'webgl2';
        return this.__brwsr_ctxgl;
      }
      if (t === 'webgl' || t === 'experimental-webgl') {
        if (this.__brwsr_ctx_type && this.__brwsr_ctx_type !== 'webgl') return null;
        if (this.__brwsr_ctxgl) return this.__brwsr_ctxgl;
        if (typeof G.__brwsr_webgl_op !== 'function' || !G.__brwsr_webgl_op(target, 'init', false)) return null;
        this.__brwsr_ctxgl = new G.WebGLRenderingContext(this, attrs, target);
        this.__brwsr_ctx_type = 'webgl';
        return this.__brwsr_ctxgl;
      }
      return null;
    }
    convertToBlob() { return Promise.resolve(new G.Blob([], { type: 'image/png' })); }
    transferToImageBitmap() {
      if (this.__brwsr_node && typeof G.__brwsr_create_image_bitmap === 'function') {
        const res = G.__brwsr_create_image_bitmap(this.__brwsr_node, false, 0, 0, 0, 0);
        if (Array.isArray(res) && res[0]) return new ImageBitmap(res[0], res[1] | 0, res[2] | 0);
      }
      return new ImageBitmap(this.__brwsr_node, this.width, this.height);
    }
  }
  G.OffscreenCanvas = OffscreenCanvas;
  G.OffscreenCanvasRenderingContext2D = OffscreenCanvasRenderingContext2D;
})(globalThis);
)JS";

constexpr const char* kLazyWebGL = R"JS(
(function(G) {
  // --- WebGL 1.0 & WebGL 2.0 Rendering Contexts ---
  class WebGLBuffer { constructor(id) { this._id = id | 0; } }
  class WebGLShader { constructor(id) { this._id = id | 0; } }
  class WebGLProgram { constructor(id) { this._id = id | 0; } }
  class WebGLTexture { constructor(id) { this._id = id | 0; } }
  class WebGLFramebuffer { constructor(id) { this._id = id | 0; } }
  class WebGLRenderbuffer { constructor(id) { this._id = id | 0; } }
  class WebGLVertexArrayObject { constructor(id) { this._id = id | 0; } }
  class WebGLSampler { constructor(id) { this._id = id | 0; } }
  class WebGLSync { constructor(id) { this._id = id | 0; } }
  class WebGLQuery { constructor(id) { this._id = id | 0; } }
  class WebGLUniformLocation { constructor(loc, prog) { this._loc = loc | 0; this._prog = prog | 0; } }
  class WebGLActiveInfo {
    constructor(name, size, type) {
      this.name = String(name || '');
      this.size = size | 0;
      this.type = type >>> 0;
    }
  }
  class WebGLShaderPrecisionFormat {
    constructor(rmin, rmax, prec) {
      this.rangeMin = rmin | 0;
      this.rangeMax = rmax | 0;
      this.precision = prec | 0;
    }
  }
  class WebGLContextEvent extends G.Event {
    constructor(type, init) {
      super(type, init);
      this.statusMessage = (init && init.statusMessage !== undefined) ? String(init.statusMessage) : '';
    }
  }

  class WebGLRenderingContext {
    constructor(canvas, attrs, backingNode) {
      this.canvas = canvas;
      this._node = backingNode || canvas;
      const a = attrs || {};
      this._attrs = {
        alpha: a.alpha !== undefined ? !!a.alpha : true,
        antialias: a.antialias !== undefined ? !!a.antialias : true,
        depth: a.depth !== undefined ? !!a.depth : true,
        stencil: a.stencil !== undefined ? !!a.stencil : false,
        premultipliedAlpha: a.premultipliedAlpha !== undefined ? !!a.premultipliedAlpha : true,
        preserveDrawingBuffer: a.preserveDrawingBuffer !== undefined ? !!a.preserveDrawingBuffer : false,
        failIfMajorPerformanceCaveat: false,
        powerPreference: (typeof a.powerPreference === 'string') ? a.powerPreference : 'default',
        desynchronized: false
      };
      this._buffers = new Map();
      this._shaders = new Map();
      this._shaderSrc = new Map();
      this._programs = new Map();
      this._progShaders = new Map();
      this._textures = new Map();
      this._framebuffers = new Map();
      this._renderbuffers = new Map();
      this._vaos = new Map();
      this._samplers = new Map();
      this._queries = new Map();
      this._syncs = new Map();
      this._extensions = Object.create(null);
      this._activeUnit = 0;
      this._boundTex2D = new Map();
      this._boundTexCube = new Map();
      this._boundTex3D = new Map();
      this._boundTex2DArray = new Map();
      this._boundRbo = null;
      this._boundSamplers = new Map();
      this._boundBufs = new Map();
      this._supportedExtCache = null;
    }
    get drawingBufferWidth() {
      const w = this._op('drawingBufferWidth');
      return (typeof w === 'number' && w > 0) ? (w | 0) : (parseInt(this.canvas.getAttribute('width') || '300', 10) || 300);
    }
    get drawingBufferHeight() {
      const h = this._op('drawingBufferHeight');
      return (typeof h === 'number' && h > 0) ? (h | 0) : (parseInt(this.canvas.getAttribute('height') || '150', 10) || 150);
    }
    getContextAttributes() { return Object.assign({}, this._attrs); }
    isContextLost() { return false; }
    _op(op, a, b, c, d, e, f, g, h, i, j, k, l) {
      return (typeof G.__brwsr_webgl_op === 'function')
        ? G.__brwsr_webgl_op(this._node, op, a, b, c, d, e, f, g, h, i, j, k, l)
        : undefined;
    }

    // Viewport, scissor, clear & state
    viewport(x, y, w, h) { this._op('viewport', x | 0, y | 0, w | 0, h | 0); }
    scissor(x, y, w, h) { this._op('scissor', x | 0, y | 0, w | 0, h | 0); }
    clearColor(r, g, b, a) { this._op('clearColor', +r, +g, +b, +a); }
    clearDepth(d) { this._op('clearDepth', +d); }
    clearStencil(s) { this._op('clearStencil', s | 0); }
    clear(mask) { this._op('clear', mask >>> 0); }
    enable(cap) { this._op('enable', cap >>> 0); }
    disable(cap) { this._op('disable', cap >>> 0); }
    isEnabled(cap) { return !!this._op('isEnabled', cap >>> 0); }
    blendFunc(s, d) { this._op('blendFunc', s >>> 0, d >>> 0); }
    blendFuncSeparate(sr, dr, sa, da) { this._op('blendFuncSeparate', sr >>> 0, dr >>> 0, sa >>> 0, da >>> 0); }
    blendEquation(mode) { this._op('blendEquation', mode >>> 0); }
    blendEquationSeparate(mr, ma) { this._op('blendEquationSeparate', mr >>> 0, ma >>> 0); }
    blendColor(r, g, b, a) { this._op('blendColor', +r, +g, +b, +a); }
    depthFunc(f) { this._op('depthFunc', f >>> 0); }
    depthMask(flag) { this._op('depthMask', !!flag); }
    depthRange(znear, zfar) { this._op('depthRange', +znear, +zfar); }
    colorMask(r, g, b, a) { this._op('colorMask', !!r, !!g, !!b, !!a); }
    cullFace(mode) { this._op('cullFace', mode >>> 0); }
    frontFace(mode) { this._op('frontFace', mode >>> 0); }
    lineWidth(w) { this._op('lineWidth', +w); }
    polygonOffset(factor, units) { this._op('polygonOffset', +factor, +units); }
    stencilFunc(func, ref, mask) { this._op('stencilFunc', func >>> 0, ref | 0, mask >>> 0); }
    stencilFuncSeparate(face, func, ref, mask) { this._op('stencilFuncSeparate', face >>> 0, func >>> 0, ref | 0, mask >>> 0); }
    stencilOp(fail, zfail, zpass) { this._op('stencilOp', fail >>> 0, zfail >>> 0, zpass >>> 0); }
    stencilOpSeparate(face, fail, zfail, zpass) { this._op('stencilOpSeparate', face >>> 0, fail >>> 0, zfail >>> 0, zpass >>> 0); }
    stencilMask(mask) { this._op('stencilMask', mask >>> 0); }
    stencilMaskSeparate(face, mask) { this._op('stencilMaskSeparate', face >>> 0, mask >>> 0); }
    sampleCoverage(value, invert) { this._op('sampleCoverage', +value, !!invert); }
    hint(target, mode) { this._op('hint', target >>> 0, mode >>> 0); }
    flush() { this._op('flush'); }
    finish() { this._op('finish'); }
    getError() { return (this._op('getError') >>> 0); }

    // Buffers
    createBuffer() {
      const id = this._op('createBuffer') >>> 0;
      if (!id) return null;
      const obj = new WebGLBuffer(id);
      this._buffers.set(id, obj);
      return obj;
    }
    deleteBuffer(b) {
      if (b && b._id) {
        this._buffers.delete(b._id);
        this._op('deleteBuffer', b._id);
      }
    }
    isBuffer(b) { return !!(b instanceof WebGLBuffer && this._buffers.has(b._id)); }
    bindBuffer(target, b) {
      const t = target >>> 0;
      this._boundBufs.set(t, b || null);
      this._op('bindBuffer', t, b ? b._id : 0);
    }
    bufferData(target, dataOrSize, usage, srcOffset, length) {
      this._op('bufferData', target >>> 0, dataOrSize, usage >>> 0, srcOffset !== undefined ? (srcOffset >>> 0) : 0, length !== undefined ? (length >>> 0) : 0);
    }
    bufferSubData(target, dstByteOffset, srcData, srcOffset, length) {
      this._op('bufferSubData', target >>> 0, +dstByteOffset || 0, srcData, srcOffset !== undefined ? (srcOffset >>> 0) : 0, length !== undefined ? (length >>> 0) : 0);
    }
    getBufferParameter(_target, _pname) { return 0; }

    // Shaders & Programs
    createShader(type) {
      const id = this._op('createShader', type >>> 0) >>> 0;
      if (!id) return null;
      const obj = new WebGLShader(id);
      this._shaders.set(id, obj);
      return obj;
    }
    deleteShader(s) {
      if (s && s._id) {
        this._shaders.delete(s._id);
        this._shaderSrc.delete(s._id);
        this._op('deleteShader', s._id);
      }
    }
    isShader(s) { return !!(s instanceof WebGLShader && this._shaders.has(s._id)); }
    shaderSource(s, src) {
      if (s && s._id) {
        const str = String(src || '');
        this._shaderSrc.set(s._id, str);
        this._op('shaderSource', s._id, str);
      }
    }
    getShaderSource(s) { return (s && s._id && this._shaderSrc.has(s._id)) ? this._shaderSrc.get(s._id) : null; }
    compileShader(s) { if (s && s._id) this._op('compileShader', s._id); }
    getShaderParameter(s, pname) {
      if (!s || !s._id) return null;
      const p = pname >>> 0;
      const v = this._op('getShaderParameter', s._id, p);
      if (p === 0x8B80 || p === 0x8B81) return !!v;
      return v | 0;
    }
    getShaderInfoLog(s) {
      if (!s || !s._id) return null;
      const log = this._op('getShaderInfoLog', s._id);
      return typeof log === 'string' ? log : '';
    }
    getShaderPrecisionFormat(shaderType, precisionType) {
      const res = this._op('getShaderPrecisionFormat', shaderType >>> 0, precisionType >>> 0);
      if (Array.isArray(res) && res.length >= 3) return new WebGLShaderPrecisionFormat(res[0], res[1], res[2]);
      return new WebGLShaderPrecisionFormat(127, 127, 23);
    }

    createProgram() {
      const id = this._op('createProgram') >>> 0;
      if (!id) return null;
      const obj = new WebGLProgram(id);
      this._programs.set(id, obj);
      this._progShaders.set(id, new Set());
      return obj;
    }
    deleteProgram(p) {
      if (p && p._id) {
        this._programs.delete(p._id);
        this._progShaders.delete(p._id);
        this._op('deleteProgram', p._id);
      }
    }
    isProgram(p) { return !!(p instanceof WebGLProgram && this._programs.has(p._id)); }
    attachShader(p, s) {
      if (p && p._id && s && s._id) {
        const set = this._progShaders.get(p._id);
        if (set) set.add(s);
        this._op('attachShader', p._id, s._id);
      }
    }
    detachShader(p, s) {
      if (p && p._id && s && s._id) {
        const set = this._progShaders.get(p._id);
        if (set) set.delete(s);
        this._op('detachShader', p._id, s._id);
      }
    }
    getAttachedShaders(p) {
      if (!p || !p._id) return null;
      const set = this._progShaders.get(p._id);
      return set ? Array.from(set) : [];
    }
    linkProgram(p) { if (p && p._id) this._op('linkProgram', p._id); }
    validateProgram(p) { if (p && p._id) this._op('validateProgram', p._id); }
    useProgram(p) { this._op('useProgram', p ? p._id : 0); }
    getProgramParameter(p, pname) {
      if (!p || !p._id) return null;
      const k = pname >>> 0;
      const v = this._op('getProgramParameter', p._id, k);
      if (k === 0x8B80 || k === 0x8B82 || k === 0x8B83) return !!v;
      return v | 0;
    }
    getProgramInfoLog(p) {
      if (!p || !p._id) return null;
      const log = this._op('getProgramInfoLog', p._id);
      return typeof log === 'string' ? log : '';
    }
    bindAttribLocation(p, index, name) {
      if (p && p._id) this._op('bindAttribLocation', p._id, index >>> 0, String(name));
    }
    getAttribLocation(p, name) {
      return (p && p._id) ? (this._op('getAttribLocation', p._id, String(name)) | 0) : -1;
    }
    getUniformLocation(p, name) {
      if (!p || !p._id) return null;
      const loc = this._op('getUniformLocation', p._id, String(name));
      return (typeof loc === 'number' && loc >= 0) ? new WebGLUniformLocation(loc, p._id) : null;
    }
    getActiveAttrib(p, index) {
      if (!p || !p._id) return null;
      const res = this._op('getActiveAttrib', p._id, index >>> 0);
      return (Array.isArray(res) && res.length >= 3) ? new WebGLActiveInfo(res[0], res[1], res[2]) : null;
    }
    getActiveUniform(p, index) {
      if (!p || !p._id) return null;
      const res = this._op('getActiveUniform', p._id, index >>> 0);
      return (Array.isArray(res) && res.length >= 3) ? new WebGLActiveInfo(res[0], res[1], res[2]) : null;
    }
    getUniform(_p, _loc) { return 0; }

    // Vertex attributes
    enableVertexAttribArray(loc) { this._op('enableVertexAttribArray', loc | 0); }
    disableVertexAttribArray(loc) { this._op('disableVertexAttribArray', loc | 0); }
    vertexAttribPointer(loc, sz, type, norm, stride, off) {
      this._op('vertexAttribPointer', loc | 0, sz | 0, type >>> 0, !!norm, stride | 0, off | 0);
    }
    vertexAttrib1f(loc, x) { this._op('vertexAttribF', loc | 0, 1, +x, 0, 0, 1); }
    vertexAttrib2f(loc, x, y) { this._op('vertexAttribF', loc | 0, 2, +x, +y, 0, 1); }
    vertexAttrib3f(loc, x, y, z) { this._op('vertexAttribF', loc | 0, 3, +x, +y, +z, 1); }
    vertexAttrib4f(loc, x, y, z, w) { this._op('vertexAttribF', loc | 0, 4, +x, +y, +z, +w); }
    vertexAttrib1fv(loc, v) { if (v && v.length >= 1) this._op('vertexAttribF', loc | 0, 1, +v[0], 0, 0, 1); }
    vertexAttrib2fv(loc, v) { if (v && v.length >= 2) this._op('vertexAttribF', loc | 0, 2, +v[0], +v[1], 0, 1); }
    vertexAttrib3fv(loc, v) { if (v && v.length >= 3) this._op('vertexAttribF', loc | 0, 3, +v[0], +v[1], +v[2], 1); }
    vertexAttrib4fv(loc, v) { if (v && v.length >= 4) this._op('vertexAttribF', loc | 0, 4, +v[0], +v[1], +v[2], +v[3]); }
    getVertexAttrib(_index, _pname) { return 0; }
    getVertexAttribOffset(_index, _pname) { return 0; }

    // Uniforms (WebGL 1.0 + WebGL 2.0 optional srcOffset/srcLength)
    uniform1f(u, x) { if (u) this._op('uniformF', u._loc, 1, +x, 0, 0, 1); }
    uniform2f(u, x, y) { if (u) this._op('uniformF', u._loc, 2, +x, +y, 0, 1); }
    uniform3f(u, x, y, z) { if (u) this._op('uniformF', u._loc, 3, +x, +y, +z, 1); }
    uniform4f(u, x, y, z, w) { if (u) this._op('uniformF', u._loc, 4, +x, +y, +z, +w); }
    uniform1i(u, x) { if (u) this._op('uniformI', u._loc, 1, x | 0, 0, 0, 0); }
    uniform2i(u, x, y) { if (u) this._op('uniformI', u._loc, 2, x | 0, y | 0, 0, 0); }
    uniform3i(u, x, y, z) { if (u) this._op('uniformI', u._loc, 3, x | 0, y | 0, z | 0, 0); }
    uniform4i(u, x, y, z, w) { if (u) this._op('uniformI', u._loc, 4, x | 0, y | 0, z | 0, w | 0); }
    uniform1fv(u, v, so, sl) { if (u) this._op('uniformFv', u._loc, 1, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform2fv(u, v, so, sl) { if (u) this._op('uniformFv', u._loc, 2, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform3fv(u, v, so, sl) { if (u) this._op('uniformFv', u._loc, 3, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform4fv(u, v, so, sl) { if (u) this._op('uniformFv', u._loc, 4, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform1iv(u, v, so, sl) { if (u) this._op('uniformIv', u._loc, 1, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform2iv(u, v, so, sl) { if (u) this._op('uniformIv', u._loc, 2, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform3iv(u, v, so, sl) { if (u) this._op('uniformIv', u._loc, 3, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform4iv(u, v, so, sl) { if (u) this._op('uniformIv', u._loc, 4, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix2fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 2, 2, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix3fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 3, 3, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix4fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 4, 4, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }

    // Textures & PixelStore
    createTexture() {
      const id = this._op('createTexture') >>> 0;
      if (!id) return null;
      const obj = new WebGLTexture(id);
      this._textures.set(id, obj);
      return obj;
    }
    deleteTexture(tex) {
      if (tex && tex._id) {
        this._textures.delete(tex._id);
        this._op('deleteTexture', tex._id);
      }
    }
    isTexture(tex) { return !!(tex instanceof WebGLTexture && this._textures.has(tex._id)); }
    activeTexture(unit) {
      const u = unit >>> 0;
      this._activeUnit = (u >= 0x84C0) ? (u - 0x84C0) : 0;
      this._op('activeTexture', u);
    }
    bindTexture(target, tex) {
      const t = target >>> 0;
      const obj = tex || null;
      if (t === 0x0DE1) this._boundTex2D.set(this._activeUnit, obj);
      else if (t === 0x8513) this._boundTexCube.set(this._activeUnit, obj);
      else if (t === 0x806F) this._boundTex3D.set(this._activeUnit, obj);
      else if (t === 0x8C1A) this._boundTex2DArray.set(this._activeUnit, obj);
      this._op('bindTexture', t, tex ? tex._id : 0);
    }
    pixelStorei(pname, param) {
      this._op('pixelStorei', pname >>> 0, (typeof param === 'boolean') ? (param ? 1 : 0) : (param | 0));
    }
    texImage2D(target, level, internalformat, a, b, c, d, e, f, g) {
      if (arguments.length === 6) {
        const src = (c && c.__brwsr_node) ? c.__brwsr_node : c;
        this._op('texImage2DDom', target >>> 0, level | 0, internalformat >>> 0, a >>> 0, b >>> 0, src);
      } else {
        const src = (f && f.__brwsr_node) ? f.__brwsr_node : f;
        this._op('texImage2D', target >>> 0, level | 0, internalformat >>> 0, a | 0, b | 0, c | 0, d >>> 0, e >>> 0, src, g !== undefined ? (g >>> 0) : 0);
      }
    }
    texSubImage2D(target, level, xoff, yoff, a, b, c, d, e, f) {
      if (arguments.length === 7) {
        const src = (c && c.__brwsr_node) ? c.__brwsr_node : c;
        this._op('texSubImage2DDom', target >>> 0, level | 0, xoff | 0, yoff | 0, a >>> 0, b >>> 0, src);
      } else {
        const src = (e && e.__brwsr_node) ? e.__brwsr_node : e;
        this._op('texSubImage2D', target >>> 0, level | 0, xoff | 0, yoff | 0, a | 0, b | 0, c >>> 0, d >>> 0, src, f !== undefined ? (f >>> 0) : 0);
      }
    }
    compressedTexImage2D(target, level, internalformat, w, h, border, data, srcOffset, srcLen) {
      this._op('compressedTexImage2D', target >>> 0, level | 0, internalformat >>> 0, w | 0, h | 0, border | 0, data, srcOffset !== undefined ? (srcOffset >>> 0) : 0, srcLen !== undefined ? (srcLen >>> 0) : 0);
    }
    compressedTexSubImage2D(_t, _l, _x, _y, _w, _h, _fmt, _data, _so, _sl) {}
    copyTexImage2D(target, level, internalformat, x, y, w, h, border) {
      this._op('copyTexImage2D', target >>> 0, level | 0, internalformat >>> 0, x | 0, y | 0, w | 0, h | 0, border | 0);
    }
    copyTexSubImage2D(target, level, xoff, yoff, x, y, w, h) {
      this._op('copyTexSubImage2D', target >>> 0, level | 0, xoff | 0, yoff | 0, x | 0, y | 0, w | 0, h | 0);
    }
    texParameteri(target, pname, param) { this._op('texParameteri', target >>> 0, pname >>> 0, param | 0); }
    texParameterf(target, pname, param) { this._op('texParameterf', target >>> 0, pname >>> 0, +param); }
    getTexParameter(_target, _pname) { return 0; }
    generateMipmap(target) { this._op('generateMipmap', target >>> 0); }

    // Framebuffers & Renderbuffers
    createFramebuffer() {
      const id = this._op('createFramebuffer') >>> 0;
      if (!id) return null;
      const obj = new WebGLFramebuffer(id);
      this._framebuffers.set(id, obj);
      return obj;
    }
    deleteFramebuffer(fb) {
      if (fb && fb._id) {
        this._framebuffers.delete(fb._id);
        this._op('deleteFramebuffer', fb._id);
      }
    }
    isFramebuffer(fb) { return !!(fb instanceof WebGLFramebuffer && this._framebuffers.has(fb._id)); }
    bindFramebuffer(target, fb) { this._op('bindFramebuffer', target >>> 0, fb ? fb._id : 0); }
    framebufferTexture2D(target, attachment, textarget, tex, level) {
      this._op('framebufferTexture2D', target >>> 0, attachment >>> 0, textarget >>> 0, tex ? tex._id : 0, level | 0);
    }
    framebufferRenderbuffer(target, attachment, rbtarget, rb) {
      this._op('framebufferRenderbuffer', target >>> 0, attachment >>> 0, rbtarget >>> 0, rb ? rb._id : 0);
    }
    checkFramebufferStatus(target) { return (this._op('checkFramebufferStatus', target >>> 0) >>> 0); }
    getFramebufferAttachmentParameter(_t, _a, _p) { return 0; }

    createRenderbuffer() {
      const id = this._op('createRenderbuffer') >>> 0;
      if (!id) return null;
      const obj = new WebGLRenderbuffer(id);
      this._renderbuffers.set(id, obj);
      return obj;
    }
    deleteRenderbuffer(rb) {
      if (rb && rb._id) {
        this._renderbuffers.delete(rb._id);
        this._op('deleteRenderbuffer', rb._id);
      }
    }
    isRenderbuffer(rb) { return !!(rb instanceof WebGLRenderbuffer && this._renderbuffers.has(rb._id)); }
    bindRenderbuffer(target, rb) {
      this._boundRbo = rb || null;
      this._op('bindRenderbuffer', target >>> 0, rb ? rb._id : 0);
    }
    renderbufferStorage(target, internalformat, w, h) {
      this._op('renderbufferStorage', target >>> 0, internalformat >>> 0, w | 0, h | 0);
    }
    getRenderbufferParameter(_target, _pname) { return 0; }

    // Drawing & Readback
    drawArrays(mode, first, count) { this._op('drawArrays', mode >>> 0, first | 0, count | 0); }
    drawElements(mode, count, type, offset) { this._op('drawElements', mode >>> 0, count | 0, type >>> 0, offset | 0); }
    readPixels(x, y, w, h, format, type, dstDataOrOffset, dstOffset) {
      this._op('readPixels', x | 0, y | 0, w | 0, h | 0, format >>> 0, type >>> 0, dstDataOrOffset, dstOffset !== undefined ? (dstOffset >>> 0) : 0);
    }

    // Internal helpers shared by WebGL 2.0 and WebGL 1.0 extensions
    _createVAO() {
      const id = this._op('createVertexArray') >>> 0;
      if (!id) return null;
      const obj = new WebGLVertexArrayObject(id);
      this._vaos.set(id, obj);
      return obj;
    }
    _deleteVAO(v) {
      if (v && v._id) {
        this._vaos.delete(v._id);
        this._op('deleteVertexArray', v._id);
      }
    }
    _isVAO(v) { return !!(v instanceof WebGLVertexArrayObject && this._vaos.has(v._id)); }
    _bindVAO(v) { this._op('bindVertexArray', v ? v._id : 0); }
    _drawBuffers(bufs) { this._op('drawBuffers', bufs); }

    // Extensions & Parameter Queries
    getSupportedExtensions() {
      const exts = this._op('getSupportedExtensions');
      return Array.isArray(exts) ? exts.slice() : [];
    }
    getExtension(name) {
      const key = String(name || '').toLowerCase();
      if (!key) return null;
      if (key in this._extensions) return this._extensions[key];
      if (!this._supportedExtCache) {
        this._supportedExtCache = new Set(this.getSupportedExtensions().map(s => String(s).toLowerCase()));
      }
      const normKey = (key === 'webkit_ext_texture_filter_anisotropic' || key === 'moz_ext_texture_filter_anisotropic')
        ? 'ext_texture_filter_anisotropic' : key;
      if (!this._supportedExtCache.has(normKey)) return null;
      let ext = null;
      if (normKey === 'oes_vertex_array_object') {
        ext = {
          VERTEX_ARRAY_BINDING_OES: 0x85B5,
          createVertexArrayOES: () => this._createVAO(),
          deleteVertexArrayOES: (v) => this._deleteVAO(v),
          isVertexArrayOES: (v) => this._isVAO(v),
          bindVertexArrayOES: (v) => this._bindVAO(v)
        };
      } else if (normKey === 'angle_instanced_arrays') {
        ext = {
          VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE: 0x88FE,
          drawArraysInstancedANGLE: (m, f, c, p) => this._op('drawArraysInstanced', m >>> 0, f | 0, c | 0, p | 0),
          drawElementsInstancedANGLE: (m, c, t, o, p) => this._op('drawElementsInstanced', m >>> 0, c | 0, t >>> 0, o | 0, p | 0),
          vertexAttribDivisorANGLE: (i, d) => this._op('vertexAttribDivisor', i | 0, d >>> 0)
        };
      } else if (normKey === 'webgl_draw_buffers') {
        ext = {
          MAX_COLOR_ATTACHMENTS_WEBGL: 0x8CDF,
          MAX_DRAW_BUFFERS_WEBGL: 0x8824,
          drawBuffersWEBGL: (bufs) => this._drawBuffers(bufs)
        };
        for (let i = 0; i < 16; ++i) {
          ext['COLOR_ATTACHMENT' + i + '_WEBGL'] = 0x8CE0 + i;
          ext['DRAW_BUFFER' + i + '_WEBGL'] = 0x8825 + i;
        }
      } else if (normKey === 'webgl_debug_renderer_info') {
        ext = { UNMASKED_VENDOR_WEBGL: 0x9245, UNMASKED_RENDERER_WEBGL: 0x9246 };
      } else if (normKey === 'ext_texture_filter_anisotropic') {
        ext = { TEXTURE_MAX_ANISOTROPY_EXT: 0x84FE, MAX_TEXTURE_MAX_ANISOTROPY_EXT: 0x84FF };
      } else if (normKey === 'oes_texture_half_float') {
        ext = { HALF_FLOAT_OES: 0x8D61 };
      } else if (normKey === 'ext_blend_minmax') {
        ext = { MIN_EXT: 0x8007, MAX_EXT: 0x8008 };
      } else if (normKey === 'webgl_depth_texture') {
        ext = { UNSIGNED_INT_24_8_WEBGL: 0x84FA };
      } else if (normKey === 'ext_color_buffer_half_float') {
        ext = { RGBA16F_EXT: 0x881A, RGB16F_EXT: 0x881B, FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT: 0x8211, UNSIGNED_NORMALIZED_EXT: 0x8C17 };
      } else if (normKey === 'webgl_color_buffer_float') {
        ext = { RGBA32F_EXT: 0x8814, RGB32F_EXT: 0x8815, FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT: 0x8211, UNSIGNED_NORMALIZED_EXT: 0x8C17 };
      } else if (normKey === 'webgl_lose_context') {
        ext = { loseContext: () => {}, restoreContext: () => {} };
      } else {
        ext = {};
      }
      this._extensions[key] = ext;
      return ext;
    }
    getParameter(pname) {
      const p = pname >>> 0;
      switch (p) {
        case 0x8B8D: { const id = this._op('getParameter', p) >>> 0; return this._programs.get(id) || null; }
        case 0x8CA6: { const id = this._op('getParameter', p) >>> 0; return this._framebuffers.get(id) || null; }
        case 0x8CAA: { const id = this._op('getParameter', p) >>> 0; return this._framebuffers.get(id) || null; }
        case 0x8CA7: return this._boundRbo;
        case 0x8894: { const id = this._op('getParameter', p) >>> 0; return this._buffers.get(id) || null; }
        case 0x8895: { const id = this._op('getParameter', p) >>> 0; return this._buffers.get(id) || null; }
        case 0x85B5: { const id = this._op('getParameter', p) >>> 0; return this._vaos.get(id) || null; }
        case 0x8069: return this._boundTex2D.get(this._activeUnit) || null;
        case 0x8514: return this._boundTexCube.get(this._activeUnit) || null;
        case 0x806A: return this._boundTex3D.get(this._activeUnit) || null;
        case 0x8C1D: return this._boundTex2DArray.get(this._activeUnit) || null;
        case 0x8919: return this._boundSamplers.get(this._activeUnit) || null;
        case 0x88ED: return this._boundBufs.get(0x88EB) || null;
        case 0x88EF: return this._boundBufs.get(0x88EC) || null;
        case 0x8A28: return this._boundBufs.get(0x8A11) || null;
        case 0x8F36: return this._boundBufs.get(0x8F36) || null;
        case 0x8F37: return this._boundBufs.get(0x8F37) || null;
        case 0x86A3: return new Uint32Array(0);
        default: return this._op('getParameter', p);
      }
    }
  }

  class WebGL2RenderingContext extends WebGLRenderingContext {
    constructor(canvas, attrs, backingNode) {
      super(canvas, attrs, backingNode);
    }
    // Buffers & VAOs
    copyBufferSubData(readTarget, writeTarget, readOffset, writeOffset, size) {
      this._op('copyBufferSubData', readTarget >>> 0, writeTarget >>> 0, +readOffset || 0, +writeOffset || 0, +size || 0);
    }
    bindBufferBase(target, index, buffer) {
      this._op('bindBufferBase', target >>> 0, index >>> 0, buffer ? buffer._id : 0);
    }
    bindBufferRange(target, index, buffer, offset, size) {
      this._op('bindBufferRange', target >>> 0, index >>> 0, buffer ? buffer._id : 0, +offset || 0, +size || 0);
    }
    createVertexArray() { return this._createVAO(); }
    deleteVertexArray(v) { this._deleteVAO(v); }
    isVertexArray(v) { return this._isVAO(v); }
    bindVertexArray(v) { this._bindVAO(v); }
    vertexAttribIPointer(loc, size, type, stride, offset) {
      this._op('vertexAttribIPointer', loc | 0, size | 0, type >>> 0, stride | 0, offset | 0);
    }
    vertexAttribDivisor(loc, divisor) {
      this._op('vertexAttribDivisor', loc | 0, divisor >>> 0);
    }
    vertexAttribI4i(_l, _x, _y, _z, _w) {}
    vertexAttribI4ui(_l, _x, _y, _z, _w) {}
    vertexAttribI4iv(_l, _v) {}
    vertexAttribI4uiv(_l, _v) {}

    // Uniforms & Uniform Buffers
    uniform1ui(u, x) { if (u) this._op('uniformUi', u._loc, 1, x >>> 0, 0, 0, 0); }
    uniform2ui(u, x, y) { if (u) this._op('uniformUi', u._loc, 2, x >>> 0, y >>> 0, 0, 0); }
    uniform3ui(u, x, y, z) { if (u) this._op('uniformUi', u._loc, 3, x >>> 0, y >>> 0, z >>> 0, 0); }
    uniform4ui(u, x, y, z, w) { if (u) this._op('uniformUi', u._loc, 4, x >>> 0, y >>> 0, z >>> 0, w >>> 0); }
    uniform1uiv(u, v, so, sl) { if (u) this._op('uniformUiv', u._loc, 1, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform2uiv(u, v, so, sl) { if (u) this._op('uniformUiv', u._loc, 2, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform3uiv(u, v, so, sl) { if (u) this._op('uniformUiv', u._loc, 3, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniform4uiv(u, v, so, sl) { if (u) this._op('uniformUiv', u._loc, 4, v, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix2x3fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 2, 3, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix3x2fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 3, 2, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix2x4fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 2, 4, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix4x2fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 4, 2, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix3x4fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 3, 4, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    uniformMatrix4x3fv(u, tr, m, so, sl) { if (u) this._op('uniformMat', u._loc, 4, 3, !!tr, m, so !== undefined ? (so >>> 0) : 0, sl !== undefined ? (sl >>> 0) : 0); }
    getUniformBlockIndex(p, name) {
      return (p && p._id) ? (this._op('getUniformBlockIndex', p._id, String(name)) >>> 0) : 0xFFFFFFFF;
    }
    uniformBlockBinding(p, blockIndex, bindingPoint) {
      if (p && p._id) this._op('uniformBlockBinding', p._id, blockIndex >>> 0, bindingPoint >>> 0);
    }
    getActiveUniformBlockParameter(p, blockIndex, pname) {
      if (!p || !p._id) return null;
      const k = pname >>> 0;
      if (k === 0x8A43) return new Uint32Array(0);
      const v = this._op('getActiveUniformBlockParameter', p._id, blockIndex >>> 0, k);
      if (k === 0x8A44 || k === 0x8A46) return !!v;
      return v | 0;
    }
    getActiveUniformBlockName(p, _blockIndex) { return (p && p._id) ? '' : null; }
    getUniformIndices(p, names) {
      if (!p || !p._id || !Array.isArray(names)) return null;
      return names.map(() => 0xFFFFFFFF);
    }
    getActiveUniforms(p, indices, _pname) {
      if (!p || !p._id || !indices) return null;
      return Array.from(indices, () => 0);
    }
    getFragDataLocation(_p, _name) { return -1; }

    // 3D & Immutable Textures, Samplers
    texStorage2D(target, levels, internalformat, w, h) {
      this._op('texStorage2D', target >>> 0, levels | 0, internalformat >>> 0, w | 0, h | 0);
    }
    texStorage3D(target, levels, internalformat, w, h, depth) {
      this._op('texStorage3D', target >>> 0, levels | 0, internalformat >>> 0, w | 0, h | 0, depth | 0);
    }
    texImage3D(target, level, internalformat, w, h, depth, border, format, type, src, srcOffset) {
      const s = (src && src.__brwsr_node) ? src.__brwsr_node : src;
      this._op('texImage3D', target >>> 0, level | 0, internalformat >>> 0, w | 0, h | 0, depth | 0, border | 0, format >>> 0, type >>> 0, s, srcOffset !== undefined ? (srcOffset >>> 0) : 0);
    }
    texSubImage3D(target, level, xoff, yoff, zoff, w, h, depth, format, type, src, srcOffset) {
      const s = (src && src.__brwsr_node) ? src.__brwsr_node : src;
      this._op('texSubImage3D', target >>> 0, level | 0, xoff | 0, yoff | 0, zoff | 0, w | 0, h | 0, depth | 0, format >>> 0, type >>> 0, s, srcOffset !== undefined ? (srcOffset >>> 0) : 0);
    }
    copyTexSubImage3D(_t, _l, _xo, _yo, _zo, _x, _y, _w, _h) {}
    compressedTexImage3D(_t, _l, _if, _w, _h, _d, _b, _data) {}
    compressedTexSubImage3D(_t, _l, _xo, _yo, _zo, _w, _h, _d, _f, _data) {}
    createSampler() {
      const id = this._op('createSampler') >>> 0;
      if (!id) return null;
      const obj = new WebGLSampler(id);
      this._samplers.set(id, obj);
      return obj;
    }
    deleteSampler(s) {
      if (s && s._id) {
        this._samplers.delete(s._id);
        this._op('deleteSampler', s._id);
      }
    }
    isSampler(s) { return !!(s instanceof WebGLSampler && this._samplers.has(s._id)); }
    bindSampler(unit, s) {
      const u = unit >>> 0;
      this._boundSamplers.set(u, s || null);
      this._op('bindSampler', u, s ? s._id : 0);
    }
    samplerParameteri(s, pname, param) { if (s && s._id) this._op('samplerParameteri', s._id, pname >>> 0, param | 0); }
    samplerParameterf(s, pname, param) { if (s && s._id) this._op('samplerParameterf', s._id, pname >>> 0, +param); }
    getSamplerParameter(_s, _pname) { return 0; }

    // Framebuffers, Renderbuffers & ClearBuffer
    framebufferTextureLayer(target, attachment, tex, level, layer) {
      this._op('framebufferTextureLayer', target >>> 0, attachment >>> 0, tex ? tex._id : 0, level | 0, layer | 0);
    }
    blitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter) {
      this._op('blitFramebuffer', sx0 | 0, sy0 | 0, sx1 | 0, sy1 | 0, dx0 | 0, dy0 | 0, dx1 | 0, dy1 | 0, mask >>> 0, filter >>> 0);
    }
    drawBuffers(bufs) { this._drawBuffers(bufs); }
    readBuffer(mode) { this._op('readBuffer', mode >>> 0); }
    invalidateFramebuffer(target, attachments) { this._op('invalidateFramebuffer', target >>> 0, attachments); }
    invalidateSubFramebuffer(target, attachments, _x, _y, _w, _h) { this._op('invalidateFramebuffer', target >>> 0, attachments); }
    renderbufferStorageMultisample(target, samples, internalformat, w, h) {
      this._op('renderbufferStorageMultisample', target >>> 0, samples | 0, internalformat >>> 0, w | 0, h | 0);
    }
    clearBufferfv(buffer, drawbuffer, values, srcOffset) {
      this._op('clearBufferfv', buffer >>> 0, drawbuffer | 0, values, srcOffset !== undefined ? (srcOffset >>> 0) : 0);
    }
    clearBufferiv(buffer, drawbuffer, values, srcOffset) {
      this._op('clearBufferiv', buffer >>> 0, drawbuffer | 0, values, srcOffset !== undefined ? (srcOffset >>> 0) : 0);
    }
    clearBufferuiv(buffer, drawbuffer, values, srcOffset) {
      this._op('clearBufferuiv', buffer >>> 0, drawbuffer | 0, values, srcOffset !== undefined ? (srcOffset >>> 0) : 0);
    }
    clearBufferfi(buffer, drawbuffer, depth, stencil) {
      this._op('clearBufferfi', buffer >>> 0, drawbuffer | 0, +depth, stencil | 0);
    }

    // Instanced & Range Drawing
    drawArraysInstanced(mode, first, count, instanceCount) {
      this._op('drawArraysInstanced', mode >>> 0, first | 0, count | 0, instanceCount | 0);
    }
    drawElementsInstanced(mode, count, type, offset, instanceCount) {
      this._op('drawElementsInstanced', mode >>> 0, count | 0, type >>> 0, offset | 0, instanceCount | 0);
    }
    drawRangeElements(mode, start, end, count, type, offset) {
      this._op('drawRangeElements', mode >>> 0, start >>> 0, end >>> 0, count | 0, type >>> 0, offset | 0);
    }

    // Queries & Fence Sync
    createQuery() {
      const id = this._op('createQuery') >>> 0;
      if (!id) return null;
      const obj = new WebGLQuery(id);
      this._queries.set(id, obj);
      return obj;
    }
    deleteQuery(q) {
      if (q && q._id) {
        this._queries.delete(q._id);
        this._op('deleteQuery', q._id);
      }
    }
    isQuery(q) { return !!(q instanceof WebGLQuery && this._queries.has(q._id)); }
    beginQuery(target, q) { if (q && q._id) this._op('beginQuery', target >>> 0, q._id); }
    endQuery(target) { this._op('endQuery', target >>> 0); }
    getQuery(_target, _pname) { return null; }
    getQueryParameter(q, pname) {
      if (!q || !q._id) return null;
      const p = pname >>> 0;
      const v = this._op('getQueryParameter', q._id, p);
      if (p === 0x8867) return !!v;
      return v >>> 0;
    }

    fenceSync(condition, flags) {
      const id = this._op('fenceSync', condition >>> 0, flags >>> 0) >>> 0;
      if (!id) return null;
      const obj = new WebGLSync(id);
      this._syncs.set(id, obj);
      return obj;
    }
    deleteSync(s) {
      if (s && s._id) {
        this._syncs.delete(s._id);
        this._op('deleteSync', s._id);
      }
    }
    isSync(s) { return !!(s instanceof WebGLSync && this._syncs.has(s._id)); }
    clientWaitSync(s, flags, timeout) {
      if (!s || !s._id) return 0x911D;
      return this._op('clientWaitSync', s._id, flags >>> 0, +timeout || 0) >>> 0;
    }
    waitSync(_s, _flags, _timeout) { this._op('flush'); }
    getSyncParameter(s, pname) {
      if (!s || !s._id) return null;
      return this._op('getSyncParameter', s._id, pname >>> 0) >>> 0;
    }

    // Misc WebGL 2.0 queries & TransformFeedback stubs
    getIndexedParameter(_target, _index) { return null; }
    getInternalformatParameter(_target, _ifmt, pname) {
      if ((pname >>> 0) === 0x80A9) return new Int32Array([4, 2, 1]);
      return null;
    }
    createTransformFeedback() { return { _id: 0 }; }
    deleteTransformFeedback(_tf) {}
    isTransformFeedback(_tf) { return false; }
    bindTransformFeedback(_t, _tf) {}
    beginTransformFeedback(_m) {}
    endTransformFeedback() {}
    pauseTransformFeedback() {}
    resumeTransformFeedback() {}
    transformFeedbackVaryings(_p, _v, _m) {}
    getTransformFeedbackVarying(_p, _i) { return null; }
  }

  const _glConsts = {
    // ClearBufferMask
    DEPTH_BUFFER_BIT: 0x0100, STENCIL_BUFFER_BIT: 0x0400, COLOR_BUFFER_BIT: 0x4000,
    // Primitive modes
    POINTS: 0x0000, LINES: 0x0001, LINE_LOOP: 0x0002, LINE_STRIP: 0x0003,
    TRIANGLES: 0x0004, TRIANGLE_STRIP: 0x0005, TRIANGLE_FAN: 0x0006,
    // Blend factors & equations
    ZERO: 0, ONE: 1,
    SRC_COLOR: 0x0300, ONE_MINUS_SRC_COLOR: 0x0301, SRC_ALPHA: 0x0302, ONE_MINUS_SRC_ALPHA: 0x0303,
    DST_ALPHA: 0x0304, ONE_MINUS_DST_ALPHA: 0x0305, DST_COLOR: 0x0306, ONE_MINUS_DST_COLOR: 0x0307,
    SRC_ALPHA_SATURATE: 0x0308,
    CONSTANT_COLOR: 0x8001, ONE_MINUS_CONSTANT_COLOR: 0x8002,
    CONSTANT_ALPHA: 0x8003, ONE_MINUS_CONSTANT_ALPHA: 0x8004,
    BLEND_COLOR: 0x8005, FUNC_ADD: 0x8006, MIN: 0x8007, MAX: 0x8008,
    BLEND_EQUATION: 0x8009, BLEND_EQUATION_RGB: 0x8009, FUNC_SUBTRACT: 0x800A, FUNC_REVERSE_SUBTRACT: 0x800B,
    BLEND_DST_RGB: 0x80C8, BLEND_SRC_RGB: 0x80C9, BLEND_DST_ALPHA: 0x80CA, BLEND_SRC_ALPHA: 0x80CB,
    BLEND_EQUATION_ALPHA: 0x883D,
    // Buffers & usage
    ARRAY_BUFFER: 0x8892, ELEMENT_ARRAY_BUFFER: 0x8893,
    ARRAY_BUFFER_BINDING: 0x8894, ELEMENT_ARRAY_BUFFER_BINDING: 0x8895,
    STREAM_DRAW: 0x88E0, STREAM_READ: 0x88E1, STREAM_COPY: 0x88E2,
    STATIC_DRAW: 0x88E4, STATIC_READ: 0x88E5, STATIC_COPY: 0x88E6,
    DYNAMIC_DRAW: 0x88E8, DYNAMIC_READ: 0x88E9, DYNAMIC_COPY: 0x88EA,
    PIXEL_PACK_BUFFER: 0x88EB, PIXEL_UNPACK_BUFFER: 0x88EC,
    PIXEL_PACK_BUFFER_BINDING: 0x88ED, PIXEL_UNPACK_BUFFER_BINDING: 0x88EF,
    UNIFORM_BUFFER: 0x8A11, UNIFORM_BUFFER_BINDING: 0x8A28,
    UNIFORM_BUFFER_START: 0x8A29, UNIFORM_BUFFER_SIZE: 0x8A2A,
    COPY_READ_BUFFER: 0x8F36, COPY_WRITE_BUFFER: 0x8F37,
    COPY_READ_BUFFER_BINDING: 0x8F36, COPY_WRITE_BUFFER_BINDING: 0x8F37,
    TRANSFORM_FEEDBACK_BUFFER: 0x8C8E, TRANSFORM_FEEDBACK_BUFFER_BINDING: 0x8C8F,
    BUFFER_SIZE: 0x8764, BUFFER_USAGE: 0x8765, CURRENT_VERTEX_ATTRIB: 0x8626,
    // Cull, front face, enable caps
    FRONT: 0x0404, BACK: 0x0405, FRONT_AND_BACK: 0x0408, CW: 0x0900, CCW: 0x0901,
    CULL_FACE: 0x0B44, CULL_FACE_MODE: 0x0B45, FRONT_FACE: 0x0B46,
    DEPTH_RANGE: 0x0B70, DEPTH_TEST: 0x0B71, DEPTH_WRITEMASK: 0x0B72, DEPTH_CLEAR_VALUE: 0x0B73, DEPTH_FUNC: 0x0B74,
    STENCIL_TEST: 0x0B90, STENCIL_CLEAR_VALUE: 0x0B91, STENCIL_FUNC: 0x0B92, STENCIL_VALUE_MASK: 0x0B93,
    STENCIL_FAIL: 0x0B94, STENCIL_PASS_DEPTH_FAIL: 0x0B95, STENCIL_PASS_DEPTH_PASS: 0x0B96,
    STENCIL_REF: 0x0B97, STENCIL_WRITEMASK: 0x0B98,
    STENCIL_BACK_FUNC: 0x8800, STENCIL_BACK_FAIL: 0x8801, STENCIL_BACK_PASS_DEPTH_FAIL: 0x8802,
    STENCIL_BACK_PASS_DEPTH_PASS: 0x8803, STENCIL_BACK_REF: 0x8CA3, STENCIL_BACK_VALUE_MASK: 0x8CA4,
    STENCIL_BACK_WRITEMASK: 0x8CA5,
    VIEWPORT: 0x0BA2, DITHER: 0x0BD0, BLEND: 0x0BE2, READ_BUFFER: 0x0C02,
    SCISSOR_BOX: 0x0C10, SCISSOR_TEST: 0x0C11, COLOR_CLEAR_VALUE: 0x0C22, COLOR_WRITEMASK: 0x0C23,
    POLYGON_OFFSET_UNITS: 0x2A00, POLYGON_OFFSET_FILL: 0x8037, POLYGON_OFFSET_FACTOR: 0x8038,
    SAMPLE_ALPHA_TO_COVERAGE: 0x809E, SAMPLE_COVERAGE: 0x80A0, SAMPLE_BUFFERS: 0x80A8, SAMPLES: 0x80A9,
    SAMPLE_COVERAGE_VALUE: 0x80AA, SAMPLE_COVERAGE_INVERT: 0x80AB, RASTERIZER_DISCARD: 0x8C89,
    LINE_WIDTH: 0x0B21, ALIASED_POINT_SIZE_RANGE: 0x846D, ALIASED_LINE_WIDTH_RANGE: 0x846E,
    // Depth/stencil funcs & ops
    NEVER: 0x0200, LESS: 0x0201, EQUAL: 0x0202, LEQUAL: 0x0203,
    GREATER: 0x0204, NOTEQUAL: 0x0205, GEQUAL: 0x0206, ALWAYS: 0x0207,
    KEEP: 0x1E00, REPLACE: 0x1E01, INCR: 0x1E02, DECR: 0x1E03, INVERT: 0x150A,
    INCR_WRAP: 0x8507, DECR_WRAP: 0x8508,
    // Errors & hints
    NO_ERROR: 0, INVALID_ENUM: 0x0500, INVALID_VALUE: 0x0501, INVALID_OPERATION: 0x0502,
    OUT_OF_MEMORY: 0x0505, INVALID_FRAMEBUFFER_OPERATION: 0x0506, CONTEXT_LOST_WEBGL: 0x9242,
    DONT_CARE: 0x1100, FASTEST: 0x1101, NICEST: 0x1102,
    GENERATE_MIPMAP_HINT: 0x8192, FRAGMENT_SHADER_DERIVATIVE_HINT: 0x8B8B,
    // Data types & pixel types
    BYTE: 0x1400, UNSIGNED_BYTE: 0x1401, SHORT: 0x1402, UNSIGNED_SHORT: 0x1403,
    INT: 0x1404, UNSIGNED_INT: 0x1405, FLOAT: 0x1406, HALF_FLOAT: 0x140B,
    UNSIGNED_SHORT_4_4_4_4: 0x8033, UNSIGNED_SHORT_5_5_5_1: 0x8034, UNSIGNED_SHORT_5_6_5: 0x8363,
    UNSIGNED_INT_2_10_10_10_REV: 0x8368, UNSIGNED_INT_24_8: 0x84FA,
    UNSIGNED_INT_10F_11F_11F_REV: 0x8C3B, UNSIGNED_INT_5_9_9_9_REV: 0x8C3E,
    FLOAT_32_UNSIGNED_INT_24_8_REV: 0x8DAD, INT_2_10_10_10_REV: 0x8D9F,
    // Pixel formats & internalformats
    COLOR: 0x1800, DEPTH: 0x1801, STENCIL: 0x1802,
    DEPTH_COMPONENT: 0x1902, RED: 0x1903, ALPHA: 0x1906, RGB: 0x1907, RGBA: 0x1908,
    LUMINANCE: 0x1909, LUMINANCE_ALPHA: 0x190A,
    RG: 0x8227, RG_INTEGER: 0x8228, R8: 0x8229, RG8: 0x822B,
    R16F: 0x822D, R32F: 0x822E, RG16F: 0x822F, RG32F: 0x8230,
    R8I: 0x8231, R8UI: 0x8232, R16I: 0x8233, R16UI: 0x8234, R32I: 0x8235, R32UI: 0x8236,
    RG8I: 0x8237, RG8UI: 0x8238, RG16I: 0x8239, RG16UI: 0x823A, RG32I: 0x823B, RG32UI: 0x823C,
    RGB8: 0x8051, RGBA4: 0x8056, RGB5_A1: 0x8057, RGBA8: 0x8058, RGB10_A2: 0x8059, RGB565: 0x8D62,
    DEPTH_COMPONENT16: 0x81A5, DEPTH_COMPONENT24: 0x81A6, DEPTH_COMPONENT32F: 0x8CAC,
    DEPTH_STENCIL: 0x84F9, DEPTH24_STENCIL8: 0x88F0, DEPTH32F_STENCIL8: 0x8CAD, STENCIL_INDEX8: 0x8D48,
    RGBA32F: 0x8814, RGB32F: 0x8815, RGBA16F: 0x881A, RGB16F: 0x881B,
    R11F_G11F_B10F: 0x8C3A, RGB9_E5: 0x8C3D, SRGB: 0x8C40, SRGB8: 0x8C41, SRGB8_ALPHA8: 0x8C43,
    RGBA32UI: 0x8D70, RGB32UI: 0x8D71, RGBA16UI: 0x8D76, RGB16UI: 0x8D77, RGBA8UI: 0x8D7C, RGB8UI: 0x8D7D,
    RGBA32I: 0x8D82, RGB32I: 0x8D83, RGBA16I: 0x8D88, RGB16I: 0x8D89, RGBA8I: 0x8D8E, RGB8I: 0x8D8F,
    RED_INTEGER: 0x8D94, RGB_INTEGER: 0x8D98, RGBA_INTEGER: 0x8D99, RGB10_A2UI: 0x906F,
    R8_SNORM: 0x8F94, RG8_SNORM: 0x8F95, RGB8_SNORM: 0x8F96, RGBA8_SNORM: 0x8F97,
    // Pixel store
    UNPACK_ROW_LENGTH: 0x0CF2, UNPACK_SKIP_ROWS: 0x0CF3, UNPACK_SKIP_PIXELS: 0x0CF4, UNPACK_ALIGNMENT: 0x0CF5,
    PACK_ROW_LENGTH: 0x0D02, PACK_SKIP_ROWS: 0x0D03, PACK_SKIP_PIXELS: 0x0D04, PACK_ALIGNMENT: 0x0D05,
    UNPACK_SKIP_IMAGES: 0x806D, UNPACK_IMAGE_HEIGHT: 0x806E,
    UNPACK_FLIP_Y_WEBGL: 0x9240, UNPACK_PREMULTIPLY_ALPHA_WEBGL: 0x9241,
    UNPACK_COLORSPACE_CONVERSION_WEBGL: 0x9243, BROWSER_DEFAULT_WEBGL: 0x9244,
    // Textures & samplers
    TEXTURE_2D: 0x0DE1, TEXTURE: 0x1702, TEXTURE_3D: 0x806F, TEXTURE_2D_ARRAY: 0x8C1A,
    TEXTURE_CUBE_MAP: 0x8513, TEXTURE_BINDING_2D: 0x8069, TEXTURE_BINDING_3D: 0x806A,
    TEXTURE_BINDING_CUBE_MAP: 0x8514, TEXTURE_BINDING_2D_ARRAY: 0x8C1D,
    TEXTURE_CUBE_MAP_POSITIVE_X: 0x8515, TEXTURE_CUBE_MAP_NEGATIVE_X: 0x8516,
    TEXTURE_CUBE_MAP_POSITIVE_Y: 0x8517, TEXTURE_CUBE_MAP_NEGATIVE_Y: 0x8518,
    TEXTURE_CUBE_MAP_POSITIVE_Z: 0x8519, TEXTURE_CUBE_MAP_NEGATIVE_Z: 0x851A,
    ACTIVE_TEXTURE: 0x84E0, SAMPLER_BINDING: 0x8919,
    NEAREST: 0x2600, LINEAR: 0x2601,
    NEAREST_MIPMAP_NEAREST: 0x2700, LINEAR_MIPMAP_NEAREST: 0x2701,
    NEAREST_MIPMAP_LINEAR: 0x2702, LINEAR_MIPMAP_LINEAR: 0x2703,
    TEXTURE_MAG_FILTER: 0x2800, TEXTURE_MIN_FILTER: 0x2801,
    TEXTURE_WRAP_S: 0x2802, TEXTURE_WRAP_T: 0x2803, TEXTURE_WRAP_R: 0x8072,
    REPEAT: 0x2901, CLAMP_TO_EDGE: 0x812F, MIRRORED_REPEAT: 0x8370,
    TEXTURE_MIN_LOD: 0x813A, TEXTURE_MAX_LOD: 0x813B, TEXTURE_BASE_LEVEL: 0x813C, TEXTURE_MAX_LEVEL: 0x813D,
    TEXTURE_COMPARE_MODE: 0x884C, TEXTURE_COMPARE_FUNC: 0x884D, COMPARE_REF_TO_TEXTURE: 0x884E,
    TEXTURE_IMMUTABLE_FORMAT: 0x912F, TEXTURE_IMMUTABLE_LEVELS: 0x82DF,
    COMPRESSED_TEXTURE_FORMATS: 0x86A3, NUM_COMPRESSED_TEXTURE_FORMATS: 0x86A2,
    // Shaders, programs & uniform types
    FRAGMENT_SHADER: 0x8B30, VERTEX_SHADER: 0x8B31, SHADER_TYPE: 0x8B4F,
    DELETE_STATUS: 0x8B80, COMPILE_STATUS: 0x8B81, LINK_STATUS: 0x8B82, VALIDATE_STATUS: 0x8B83,
    ATTACHED_SHADERS: 0x8B85, ACTIVE_UNIFORMS: 0x8B86, ACTIVE_ATTRIBUTES: 0x8B89,
    CURRENT_PROGRAM: 0x8B8D, SHADING_LANGUAGE_VERSION: 0x8B8C,
    LOW_FLOAT: 0x8DF0, MEDIUM_FLOAT: 0x8DF1, HIGH_FLOAT: 0x8DF2,
    LOW_INT: 0x8DF3, MEDIUM_INT: 0x8DF4, HIGH_INT: 0x8DF5,
    FLOAT_VEC2: 0x8B50, FLOAT_VEC3: 0x8B51, FLOAT_VEC4: 0x8B52,
    INT_VEC2: 0x8B53, INT_VEC3: 0x8B54, INT_VEC4: 0x8B55,
    BOOL: 0x8B56, BOOL_VEC2: 0x8B57, BOOL_VEC3: 0x8B58, BOOL_VEC4: 0x8B59,
    FLOAT_MAT2: 0x8B5A, FLOAT_MAT3: 0x8B5B, FLOAT_MAT4: 0x8B5C,
    SAMPLER_2D: 0x8B5E, SAMPLER_3D: 0x8B5F, SAMPLER_CUBE: 0x8B60, SAMPLER_2D_SHADOW: 0x8B62,
    FLOAT_MAT2x3: 0x8B65, FLOAT_MAT2x4: 0x8B66, FLOAT_MAT3x2: 0x8B67,
    FLOAT_MAT3x4: 0x8B68, FLOAT_MAT4x2: 0x8B69, FLOAT_MAT4x3: 0x8B6A,
    SAMPLER_2D_ARRAY: 0x8DC1, SAMPLER_2D_ARRAY_SHADOW: 0x8DC4, SAMPLER_CUBE_SHADOW: 0x8DC5,
    UNSIGNED_INT_VEC2: 0x8DC6, UNSIGNED_INT_VEC3: 0x8DC7, UNSIGNED_INT_VEC4: 0x8DC8,
    INT_SAMPLER_2D: 0x8DCA, INT_SAMPLER_3D: 0x8DCB, INT_SAMPLER_CUBE: 0x8DCC, INT_SAMPLER_2D_ARRAY: 0x8DCF,
    UNSIGNED_INT_SAMPLER_2D: 0x8DD2, UNSIGNED_INT_SAMPLER_3D: 0x8DD3,
    UNSIGNED_INT_SAMPLER_CUBE: 0x8DD4, UNSIGNED_INT_SAMPLER_2D_ARRAY: 0x8DD7,
    // Vertex arrays
    VERTEX_ARRAY_BINDING: 0x85B5,
    VERTEX_ATTRIB_ARRAY_ENABLED: 0x8622, VERTEX_ATTRIB_ARRAY_SIZE: 0x8623,
    VERTEX_ATTRIB_ARRAY_STRIDE: 0x8624, VERTEX_ATTRIB_ARRAY_TYPE: 0x8625,
    VERTEX_ATTRIB_ARRAY_POINTER: 0x8645, VERTEX_ATTRIB_ARRAY_NORMALIZED: 0x886A,
    VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: 0x889F, VERTEX_ATTRIB_ARRAY_INTEGER: 0x88FD,
    VERTEX_ATTRIB_ARRAY_DIVISOR: 0x88FE,
    // Framebuffers & renderbuffers
    NONE: 0, FRAMEBUFFER: 0x8D40, RENDERBUFFER: 0x8D41,
    READ_FRAMEBUFFER: 0x8CA8, DRAW_FRAMEBUFFER: 0x8CA9,
    FRAMEBUFFER_BINDING: 0x8CA6, DRAW_FRAMEBUFFER_BINDING: 0x8CA6,
    RENDERBUFFER_BINDING: 0x8CA7, READ_FRAMEBUFFER_BINDING: 0x8CAA,
    RENDERBUFFER_SAMPLES: 0x8CAB, RENDERBUFFER_WIDTH: 0x8D42, RENDERBUFFER_HEIGHT: 0x8D43,
    RENDERBUFFER_INTERNAL_FORMAT: 0x8D44,
    RENDERBUFFER_RED_SIZE: 0x8D50, RENDERBUFFER_GREEN_SIZE: 0x8D51, RENDERBUFFER_BLUE_SIZE: 0x8D52,
    RENDERBUFFER_ALPHA_SIZE: 0x8D53, RENDERBUFFER_DEPTH_SIZE: 0x8D54, RENDERBUFFER_STENCIL_SIZE: 0x8D55,
    FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE: 0x8CD0, FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: 0x8CD1,
    FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL: 0x8CD2, FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE: 0x8CD3,
    FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER: 0x8CD4,
    FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING: 0x8210, FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE: 0x8211,
    FRAMEBUFFER_ATTACHMENT_RED_SIZE: 0x8212, FRAMEBUFFER_ATTACHMENT_GREEN_SIZE: 0x8213,
    FRAMEBUFFER_ATTACHMENT_BLUE_SIZE: 0x8214, FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE: 0x8215,
    FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE: 0x8216, FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE: 0x8217,
    FRAMEBUFFER_DEFAULT: 0x8218, UNSIGNED_NORMALIZED: 0x8C17, SIGNED_NORMALIZED: 0x8F9C,
    DEPTH_ATTACHMENT: 0x8D00, STENCIL_ATTACHMENT: 0x8D20, DEPTH_STENCIL_ATTACHMENT: 0x821A,
    FRAMEBUFFER_COMPLETE: 0x8CD5, FRAMEBUFFER_INCOMPLETE_ATTACHMENT: 0x8CD6,
    FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT: 0x8CD7, FRAMEBUFFER_INCOMPLETE_DIMENSIONS: 0x8CD9,
    FRAMEBUFFER_UNSUPPORTED: 0x8CDD, FRAMEBUFFER_INCOMPLETE_MULTISAMPLE: 0x8D56,
    // Limits & info strings
    VENDOR: 0x1F00, RENDERER: 0x1F01, VERSION: 0x1F02,
    SUBPIXEL_BITS: 0x0D50, RED_BITS: 0x0D52, GREEN_BITS: 0x0D53, BLUE_BITS: 0x0D54,
    ALPHA_BITS: 0x0D55, DEPTH_BITS: 0x0D56, STENCIL_BITS: 0x0D57,
    MAX_TEXTURE_SIZE: 0x0D33, MAX_VIEWPORT_DIMS: 0x0D3A, MAX_3D_TEXTURE_SIZE: 0x8073,
    MAX_ELEMENTS_VERTICES: 0x80E8, MAX_ELEMENTS_INDICES: 0x80E9, MAX_RENDERBUFFER_SIZE: 0x84E8,
    MAX_TEXTURE_LOD_BIAS: 0x84FD, MAX_CUBE_MAP_TEXTURE_SIZE: 0x851C, MAX_DRAW_BUFFERS: 0x8824,
    MAX_VERTEX_ATTRIBS: 0x8869, MAX_TEXTURE_IMAGE_UNITS: 0x8872, MAX_ARRAY_TEXTURE_LAYERS: 0x88FF,
    MIN_PROGRAM_TEXEL_OFFSET: 0x8904, MAX_PROGRAM_TEXEL_OFFSET: 0x8905,
    MAX_VERTEX_UNIFORM_BLOCKS: 0x8A2B, MAX_FRAGMENT_UNIFORM_BLOCKS: 0x8A2D,
    MAX_COMBINED_UNIFORM_BLOCKS: 0x8A2E, MAX_UNIFORM_BUFFER_BINDINGS: 0x8A2F,
    MAX_UNIFORM_BLOCK_SIZE: 0x8A30, MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS: 0x8A31,
    MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS: 0x8A33, UNIFORM_BUFFER_OFFSET_ALIGNMENT: 0x8A34,
    MAX_FRAGMENT_UNIFORM_COMPONENTS: 0x8B49, MAX_VERTEX_UNIFORM_COMPONENTS: 0x8B4A,
    MAX_VARYING_COMPONENTS: 0x8B4B, MAX_VERTEX_TEXTURE_IMAGE_UNITS: 0x8B4C,
    MAX_COMBINED_TEXTURE_IMAGE_UNITS: 0x8B4D, MAX_COLOR_ATTACHMENTS: 0x8CDF,
    MAX_SAMPLES: 0x8D57, MAX_ELEMENT_INDEX: 0x8D6B,
    MAX_VERTEX_UNIFORM_VECTORS: 0x8DFB, MAX_VARYING_VECTORS: 0x8DFC, MAX_FRAGMENT_UNIFORM_VECTORS: 0x8DFD,
    MAX_VERTEX_OUTPUT_COMPONENTS: 0x9122, MAX_FRAGMENT_INPUT_COMPONENTS: 0x9125,
    MAX_SERVER_WAIT_TIMEOUT: 0x9111, MAX_CLIENT_WAIT_TIMEOUT_WEBGL: 0x9247,
    IMPLEMENTATION_COLOR_READ_TYPE: 0x8B9A, IMPLEMENTATION_COLOR_READ_FORMAT: 0x8B9B,
    // Uniform blocks
    ACTIVE_UNIFORM_BLOCKS: 0x8A36, UNIFORM_TYPE: 0x8A37, UNIFORM_SIZE: 0x8A38,
    UNIFORM_BLOCK_INDEX: 0x8A3A, UNIFORM_OFFSET: 0x8A3B, UNIFORM_ARRAY_STRIDE: 0x8A3C,
    UNIFORM_MATRIX_STRIDE: 0x8A3D, UNIFORM_IS_ROW_MAJOR: 0x8A3E, UNIFORM_BLOCK_BINDING: 0x8A3F,
    UNIFORM_BLOCK_DATA_SIZE: 0x8A40, UNIFORM_BLOCK_ACTIVE_UNIFORMS: 0x8A42,
    UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES: 0x8A43,
    UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER: 0x8A44,
    UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER: 0x8A46,
    INVALID_INDEX: 0xFFFFFFFF,
    // Transform feedback
    TRANSFORM_FEEDBACK_BUFFER_MODE: 0x8C7F, MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS: 0x8C80,
    TRANSFORM_FEEDBACK_VARYINGS: 0x8C83, TRANSFORM_FEEDBACK_BUFFER_START: 0x8C84,
    TRANSFORM_FEEDBACK_BUFFER_SIZE: 0x8C85, TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN: 0x8C88,
    MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS: 0x8C8A, MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS: 0x8C8B,
    INTERLEAVED_ATTRIBS: 0x8C8C, SEPARATE_ATTRIBS: 0x8C8D,
    // Sync & Queries
    OBJECT_TYPE: 0x9112, SYNC_CONDITION: 0x9113, SYNC_STATUS: 0x9114, SYNC_FLAGS: 0x9115,
    SYNC_FENCE: 0x9116, SYNC_GPU_COMMANDS_COMPLETE: 0x9117, UNSIGNALED: 0x9118, SIGNALED: 0x9119,
    ALREADY_SIGNALED: 0x911A, TIMEOUT_EXPIRED: 0x911B, CONDITION_SATISFIED: 0x911C, WAIT_FAILED: 0x911D,
    SYNC_FLUSH_COMMANDS_BIT: 0x00000001,
    CURRENT_QUERY: 0x8865, QUERY_RESULT: 0x8866, QUERY_RESULT_AVAILABLE: 0x8867,
    ANY_SAMPLES_PASSED: 0x8C2F, ANY_SAMPLES_PASSED_CONSERVATIVE: 0x8D6A
  };
  for (let i = 0; i < 32; ++i) _glConsts['TEXTURE' + i] = 0x84C0 + i;
  for (let i = 0; i < 16; ++i) {
    _glConsts['COLOR_ATTACHMENT' + i] = 0x8CE0 + i;
    _glConsts['DRAW_BUFFER' + i] = 0x8825 + i;
  }
  for (const k of Object.keys(_glConsts)) {
    const v = _glConsts[k];
    WebGLRenderingContext[k] = v;
    WebGLRenderingContext.prototype[k] = v;
    WebGL2RenderingContext[k] = v;
    WebGL2RenderingContext.prototype[k] = v;
  }
  G.WebGLRenderingContext = WebGLRenderingContext;
  G.WebGL2RenderingContext = WebGL2RenderingContext;
  G.WebGLBuffer = WebGLBuffer;
  G.WebGLShader = WebGLShader;
  G.WebGLProgram = WebGLProgram;
  G.WebGLTexture = WebGLTexture;
  G.WebGLFramebuffer = WebGLFramebuffer;
  G.WebGLRenderbuffer = WebGLRenderbuffer;
  G.WebGLVertexArrayObject = WebGLVertexArrayObject;
  G.WebGLSampler = WebGLSampler;
  G.WebGLSync = WebGLSync;
  G.WebGLQuery = WebGLQuery;
  G.WebGLUniformLocation = WebGLUniformLocation;
  G.WebGLActiveInfo = WebGLActiveInfo;
  G.WebGLShaderPrecisionFormat = WebGLShaderPrecisionFormat;
  G.WebGLContextEvent = WebGLContextEvent;

})(globalThis);
)JS";

constexpr const char* kLazyServiceWorker = R"JS(
(function(G) {
  const Request = G.Request, Response = G.Response;
  // --- Service Workers & Cache Storage API (W3C Service Workers) ---
  function _resolveCacheUrl(input) {
    const raw = (input && typeof input === 'object' && input.url !== undefined) ? String(input.url) : String(input || '');
    const baseHref = (G.document && G.document.baseURI) || (G.location && G.location.href) || 'about:blank';
    try { return new G.URL(raw, baseHref).href; } catch (_) { return raw; }
  }
  function _stripUrlSearch(u) {
    const q = u.indexOf('?');
    if (q < 0) return u;
    const h = u.indexOf('#', q);
    return h >= 0 ? u.slice(0, q) + u.slice(h) : u.slice(0, q);
  }
  function _cacheEntryMatches(entry, reqUrl, reqMethod, opts) {
    const o = opts || {};
    if (!o.ignoreMethod && reqMethod && entry.request.method !== reqMethod) return false;
    const a = o.ignoreSearch ? _stripUrlSearch(entry.url) : entry.url;
    const b = o.ignoreSearch ? _stripUrlSearch(reqUrl) : reqUrl;
    return a === b;
  }
  class Cache {
    constructor() { this._entries = []; }
    _toReq(input) {
      const url = _resolveCacheUrl(input);
      if (input && typeof G.Request === 'function' && input instanceof G.Request) {
        return new G.Request(url, { method: input.method, headers: input.headers });
      }
      return new G.Request(url);
    }
    put(request, response) {
      if (!response || (typeof G.Response === 'function' && !(response instanceof G.Response))) {
        return Promise.reject(new TypeError("Failed to execute 'put' on 'Cache': parameter 2 is not of type 'Response'."));
      }
      const req = this._toReq(request);
      if (req.method !== 'GET') {
        return Promise.reject(new TypeError("Failed to execute 'put' on 'Cache': Request method '" + req.method + "' is unsupported."));
      }
      const clonedRes = typeof response.clone === 'function' ? response.clone() : response;
      const clonedReq = typeof req.clone === 'function' ? req.clone() : req;
      const idx = this._entries.findIndex(e => e.url === req.url && e.request.method === req.method);
      const rec = { url: req.url, request: clonedReq, response: clonedRes };
      if (idx >= 0) this._entries[idx] = rec;
      else this._entries.push(rec);
      return Promise.resolve();
    }
    match(request, options) {
      const o = options || {};
      const reqUrl = _resolveCacheUrl(request);
      const reqMethod = (request && typeof request === 'object' && request.method) ? String(request.method).toUpperCase() : 'GET';
      if (!o.ignoreMethod && reqMethod !== 'GET') return Promise.resolve(undefined);
      for (const e of this._entries) {
        if (_cacheEntryMatches(e, reqUrl, reqMethod, o)) {
          return Promise.resolve(typeof e.response.clone === 'function' ? e.response.clone() : e.response);
        }
      }
      return Promise.resolve(undefined);
    }
    matchAll(request, options) {
      if (request === undefined) {
        return Promise.resolve(this._entries.map(e => (typeof e.response.clone === 'function' ? e.response.clone() : e.response)));
      }
      const o = options || {};
      const reqUrl = _resolveCacheUrl(request);
      const reqMethod = (request && typeof request === 'object' && request.method) ? String(request.method).toUpperCase() : 'GET';
      if (!o.ignoreMethod && reqMethod !== 'GET') return Promise.resolve([]);
      const out = [];
      for (const e of this._entries) {
        if (_cacheEntryMatches(e, reqUrl, reqMethod, o)) {
          out.push(typeof e.response.clone === 'function' ? e.response.clone() : e.response);
        }
      }
      return Promise.resolve(out);
    }
    add(request) {
      return this.addAll([request]);
    }
    addAll(requests) {
      const list = Array.from(requests || []);
      return Promise.all(list.map(r => G.fetch(r).then(res => {
        if (!res || !res.ok) throw new TypeError("Failed to execute 'addAll' on 'Cache': Request failed");
        return [r, res];
      }))).then(pairs => {
        const puts = pairs.map(([r, res]) => this.put(r, res));
        return Promise.all(puts).then(() => undefined);
      });
    }
    delete(request, options) {
      const o = options || {};
      const reqUrl = _resolveCacheUrl(request);
      const reqMethod = (request && typeof request === 'object' && request.method) ? String(request.method).toUpperCase() : 'GET';
      if (!o.ignoreMethod && reqMethod !== 'GET') return Promise.resolve(false);
      const before = this._entries.length;
      this._entries = this._entries.filter(e => !_cacheEntryMatches(e, reqUrl, reqMethod, o));
      return Promise.resolve(this._entries.length < before);
    }
    keys(request, options) {
      if (request === undefined) {
        return Promise.resolve(this._entries.map(e => (typeof e.request.clone === 'function' ? e.request.clone() : e.request)));
      }
      const o = options || {};
      const reqUrl = _resolveCacheUrl(request);
      const reqMethod = (request && typeof request === 'object' && request.method) ? String(request.method).toUpperCase() : 'GET';
      const out = [];
      for (const e of this._entries) {
        if (_cacheEntryMatches(e, reqUrl, reqMethod, o)) {
          out.push(typeof e.request.clone === 'function' ? e.request.clone() : e.request);
        }
      }
      return Promise.resolve(out);
    }
  }
  class CacheStorage {
    constructor() { this._c = new Map(); }
    open(n) { const k = String(n); if (!this._c.has(k)) this._c.set(k, new Cache()); return Promise.resolve(this._c.get(k)); }
    has(n) { return Promise.resolve(this._c.has(String(n))); }
    delete(n) { return Promise.resolve(this._c.delete(String(n))); }
    keys() { return Promise.resolve(Array.from(this._c.keys())); }
    match(req, options) {
      const o = options || {};
      if (o.cacheName !== undefined) {
        const c = this._c.get(String(o.cacheName));
        return c ? c.match(req, o) : Promise.resolve(undefined);
      }
      const cachesList = Array.from(this._c.values());
      const step = (i) => {
        if (i >= cachesList.length) return Promise.resolve(undefined);
        return cachesList[i].match(req, o).then(hit => hit !== undefined ? hit : step(i + 1));
      };
      return step(0);
    }
  }
  class ServiceWorker extends G.EventTarget {
    constructor(scriptURL, state) {
      super();
      this.scriptURL = String(scriptURL || '');
      this.state = state || 'parsed';
      this.onstatechange = null;
      this.onerror = null;
    }
    _setState(st) {
      if (this.state === st) return;
      this.state = st;
      const ev = new G.Event('statechange');
      this.dispatchEvent(ev);
      if (typeof this.onstatechange === 'function') this.onstatechange.call(this, ev);
    }
    postMessage(message) {
      const cloned = (typeof G.structuredClone === 'function') ? G.structuredClone(message) : message;
      Promise.resolve().then(() => {
        const ev = new G.MessageEvent('message', { data: cloned, origin: (G.location && G.location.origin) || '', source: this });
        this.dispatchEvent(ev);
      });
    }
  }
  class ServiceWorkerRegistration extends G.EventTarget {
    constructor(container, scope, scriptURL, sw) {
      super();
      this._container = container;
      this.scope = scope;
      this._scriptURL = scriptURL;
      this.installing = null;
      this.waiting = null;
      this.active = sw || null;
      this.updateViaCache = 'imports';
      this.navigationPreload = {
        enable() { return Promise.resolve(); },
        disable() { return Promise.resolve(); },
        setHeaderValue() { return Promise.resolve(); },
        getState() { return Promise.resolve({ enabled: false, headerValue: 'true' }); }
      };
      this.onupdatefound = null;
    }
    update() {
      if (typeof G.__brwsr_fetch === 'function' && this._scriptURL) {
        const r = G.__brwsr_fetch('GET', this._scriptURL, [], '');
        if (r && r.status >= 400) {
          return Promise.reject(new TypeError('Failed to update ServiceWorker: HTTP ' + r.status));
        }
        if (r && r.body !== undefined && r.body !== this._lastScriptBody) {
          this._lastScriptBody = r.body;
          const ev = new G.Event('updatefound');
          this.dispatchEvent(ev);
          if (typeof this.onupdatefound === 'function') this.onupdatefound.call(this, ev);
        }
      }
      return Promise.resolve(this);
    }
    unregister() {
      if (!this._container || !this._container._regs.has(this.scope)) return Promise.resolve(false);
      this._container._regs.delete(this.scope);
      if (this.active) this.active._setState('redundant');
      if (this._container.controller === this.active) {
        this._container.controller = null;
        const ev = new G.Event('controllerchange');
        this._container.dispatchEvent(ev);
        if (typeof this._container.oncontrollerchange === 'function') this._container.oncontrollerchange.call(this._container, ev);
      }
      this.active = null;
      return Promise.resolve(true);
    }
  }
  class ServiceWorkerContainer extends G.EventTarget {
    constructor() {
      super();
      this._regs = new Map();
      this.controller = null;
      this.oncontrollerchange = null;
      this.onmessage = null;
      this.onmessageerror = null;
      this._readyResolvers = [];
      this._readyPromise = null;
    }
    get ready() {
      const curUrl = (G.location && G.location.href) || '';
      const existing = this._matchScope(curUrl);
      if (existing && existing.active) return Promise.resolve(existing);
      if (!this._readyPromise) {
        this._readyPromise = new Promise(resolve => { this._readyResolvers.push(resolve); });
      }
      return this._readyPromise;
    }
    _matchScope(urlStr) {
      let best = null;
      for (const [scope, reg] of this._regs.entries()) {
        if (urlStr.startsWith(scope)) {
          if (!best || scope.length > best.scope.length) best = reg;
        }
      }
      return best;
    }
    register(scriptURL, options) {
      if (!scriptURL) return Promise.reject(new TypeError('Failed to register a ServiceWorker: scriptURL is required.'));
      const baseHref = (G.document && G.document.baseURI) || (G.location && G.location.href) || 'https://localhost/';
      let resolvedScript = '';
      try { resolvedScript = new G.URL(String(scriptURL), baseHref).href; } catch (_) { resolvedScript = String(scriptURL); }
      let scope = '';
      if (options && options.scope !== undefined) {
        try { scope = new G.URL(String(options.scope), baseHref).href; } catch (_) { scope = String(options.scope); }
      } else {
        const lastSlash = resolvedScript.lastIndexOf('/');
        scope = lastSlash >= 0 ? resolvedScript.slice(0, lastSlash + 1) : baseHref;
      }
      let scriptBody = '';
      if (typeof G.__brwsr_fetch === 'function') {
        const r = G.__brwsr_fetch('GET', resolvedScript, [], '');
        if (r && r.status >= 400) {
          return Promise.reject(new TypeError('Failed to register a ServiceWorker for scope "' + scope + '": HTTP ' + r.status));
        }
        if (r && typeof r.body === 'string') scriptBody = r.body;
      }
      const sw = new ServiceWorker(resolvedScript, 'installing');
      let reg = this._regs.get(scope);
      if (!reg) {
        reg = new ServiceWorkerRegistration(this, scope, resolvedScript, null);
        this._regs.set(scope, reg);
      } else {
        reg._scriptURL = resolvedScript;
      }
      reg._lastScriptBody = scriptBody;
      reg.installing = sw;
      sw._setState('installed');
      reg.installing = null;
      reg.waiting = sw;
      sw._setState('activating');
      reg.waiting = null;
      reg.active = sw;
      sw._setState('activated');
      const pageUrl = (G.location && G.location.href) || '';
      if (pageUrl.startsWith(scope)) {
        const changed = this.controller !== sw;
        this.controller = sw;
        if (changed) {
          const ev = new G.Event('controllerchange');
          this.dispatchEvent(ev);
          if (typeof this.oncontrollerchange === 'function') this.oncontrollerchange.call(this, ev);
        }
        if (this._readyResolvers.length > 0) {
          const list = this._readyResolvers.splice(0);
          this._readyPromise = null;
          for (const res of list) res(reg);
        }
      }
      return Promise.resolve(reg);
    }
    getRegistration(clientURL) {
      const baseHref = (G.location && G.location.href) || '';
      let target = baseHref;
      if (clientURL !== undefined) {
        try { target = new G.URL(String(clientURL), baseHref).href; } catch (_) { target = String(clientURL); }
      }
      return Promise.resolve(this._matchScope(target) || undefined);
    }
    getRegistrations() {
      return Promise.resolve(Array.from(this._regs.values()));
    }
    startMessages() {}
  }
  G.Cache = Cache; G.CacheStorage = CacheStorage;
  G.ServiceWorker = ServiceWorker; G.ServiceWorkerRegistration = ServiceWorkerRegistration;
  G.ServiceWorkerContainer = ServiceWorkerContainer;
  if (!G.caches) G.caches = new CacheStorage();

})(globalThis);
)JS";

constexpr const char* kLazyIndexedDB = R"JS(
(function(G) {
  class IDBKeyRange {
    constructor(l, u, lo, uo) { this.lower = l; this.upper = u; this.lowerOpen = !!lo; this.upperOpen = !!uo; }
    static only(v) { return new IDBKeyRange(v, v, false, false); }
    static lowerBound(l, o) { return new IDBKeyRange(l, undefined, !!o, true); }
    static upperBound(u, o) { return new IDBKeyRange(undefined, u, true, !!o); }
    static bound(l, u, lo, uo) { return new IDBKeyRange(l, u, !!lo, !!uo); }
    includes(v) {
      if (this.lower !== undefined && (this.lowerOpen ? v <= this.lower : v < this.lower)) return false;
      if (this.upper !== undefined && (this.upperOpen ? v >= this.upper : v > this.upper)) return false;
      return true;
    }
  }
  G.IDBKeyRange = IDBKeyRange;
  // --- IndexedDB (W3C IndexedDB 2.0) ---
  const _idbDbs = new Map();
  if (typeof G.__brwsr_idb_load === 'function') {
    const raw = G.__brwsr_idb_load();
    if (raw) {
      try {
        const parsed = JSON.parse(raw);
        for (const [name, db] of Object.entries(parsed)) _idbDbs.set(name, db);
      } catch (_) {}
    }
  }
  function _idbPersist() {
    if (typeof G.__brwsr_idb_save !== 'function') return;
    const obj = {};
    for (const [k, v] of _idbDbs.entries()) obj[k] = v;
    try { G.__brwsr_idb_save(JSON.stringify(obj)); } catch (_) {}
  }
  function _idbClone(v) {
    if (v === null || v === undefined || typeof v !== 'object') return v;
    try { return G.structuredClone ? G.structuredClone(v) : JSON.parse(JSON.stringify(v)); }
    catch (_) { return v; }
  }
  function _idbTypeRank(k) {
    if (typeof k === 'number') return 1;
    if (k instanceof Date) return 2;
    if (typeof k === 'string') return 3;
    if (ArrayBuffer.isView(k) || k instanceof ArrayBuffer) return 4;
    if (Array.isArray(k)) return 5;
    return 6;
  }
  function _idbCmp(a, b) {
    const ra = _idbTypeRank(a), rb = _idbTypeRank(b);
    if (ra !== rb) return ra < rb ? -1 : 1;
    if (ra === 1) return a < b ? -1 : (a > b ? 1 : 0);
    if (ra === 2) { const ta = a.getTime(), tb = b.getTime(); return ta < tb ? -1 : (ta > tb ? 1 : 0); }
    if (ra === 3) return a < b ? -1 : (a > b ? 1 : 0);
    if (ra === 5) {
      const n = Math.min(a.length, b.length);
      for (let i = 0; i < n; i++) { const c = _idbCmp(a[i], b[i]); if (c !== 0) return c; }
      return a.length < b.length ? -1 : (a.length > b.length ? 1 : 0);
    }
    const sa = String(a), sb = String(b);
    return sa < sb ? -1 : (sa > sb ? 1 : 0);
  }
  function _idbKeyMatch(query, key) {
    if (query === undefined || query === null) return true;
    if (query instanceof IDBKeyRange) {
      if (query.lower !== undefined) {
        const c = _idbCmp(key, query.lower);
        if (query.lowerOpen ? c <= 0 : c < 0) return false;
      }
      if (query.upper !== undefined) {
        const c = _idbCmp(key, query.upper);
        if (query.upperOpen ? c >= 0 : c > 0) return false;
      }
      return true;
    }
    return _idbCmp(key, query) === 0;
  }
  function _idbEvalKeyPath(val, keyPath) {
    if (!keyPath || val === null || val === undefined || typeof val !== 'object') return undefined;
    if (Array.isArray(keyPath)) return keyPath.map(kp => _idbEvalKeyPath(val, kp));
    const parts = String(keyPath).split('.');
    let cur = val;
    for (const p of parts) {
      if (cur === null || cur === undefined || typeof cur !== 'object' || !(p in cur)) return undefined;
      cur = cur[p];
    }
    return cur;
  }
  function _idbSetKeyPath(val, keyPath, key) {
    if (!keyPath || typeof keyPath !== 'string' || !val || typeof val !== 'object') return;
    const parts = keyPath.split('.');
    let cur = val;
    for (let i = 0; i < parts.length - 1; i++) {
      if (!cur[parts[i]] || typeof cur[parts[i]] !== 'object') cur[parts[i]] = {};
      cur = cur[parts[i]];
    }
    cur[parts[parts.length - 1]] = key;
  }
  class IDBRequest extends G.EventTarget {
    constructor(tx) {
      super();
      this.result = undefined; this.error = null;
      this.source = null;
      this.transaction = tx || null;
      this.readyState = 'pending';
      this.onsuccess = null; this.onerror = null;
      if (this.transaction) this.transaction._pending++;
    }
    _resolve(val) {
      this.result = val; this.readyState = 'done';
      const ev = new G.Event('success');
      ev.target = this; ev.currentTarget = this;
      this.dispatchEvent(ev);
      if (typeof this.onsuccess === 'function') this.onsuccess(ev);
      if (this.transaction) this.transaction._doneOne();
    }
    _reject(err) {
      this.error = err; this.readyState = 'done';
      const ev = new G.Event('error');
      ev.target = this; ev.currentTarget = this;
      this.dispatchEvent(ev);
      if (typeof this.onerror === 'function') this.onerror(ev);
      if (this.transaction) this.transaction._doneOne();
    }
  }
  class IDBOpenDBRequest extends IDBRequest {
    constructor() { super(null); this.onupgradeneeded = null; this.onblocked = null; }
  }
  class IDBCursor {
    constructor(source, direction, entries, withValue, store, req) {
      this.source = source;
      this.direction = direction || 'next';
      this._entries = entries;
      this._idx = 0;
      this._withValue = !!withValue;
      this._store = store;
      this._req = req;
      this.key = undefined;
      this.primaryKey = undefined;
      if (this._withValue) this.value = undefined;
    }
    _sync() {
      const cur = this._entries[this._idx];
      this.key = cur.indexKey !== undefined ? cur.indexKey : cur.key;
      this.primaryKey = cur.key;
      if (this._withValue) this.value = _idbClone(cur.value);
    }
    continue(key) {
      if (key !== undefined) {
        const rev = this.direction === 'prev' || this.direction === 'prevunique';
        this._idx++;
        while (this._idx < this._entries.length) {
          const k = this._entries[this._idx].indexKey !== undefined ? this._entries[this._idx].indexKey : this._entries[this._idx].key;
          if (rev ? _idbCmp(k, key) <= 0 : _idbCmp(k, key) >= 0) break;
          this._idx++;
        }
      } else {
        this._idx++;
      }
      this._req.readyState = 'pending';
      if (this._req.transaction) this._req.transaction._pending++;
      G.queueMicrotask(() => {
        if (this._idx >= this._entries.length) { this._req._resolve(null); return; }
        this._sync();
        this._req._resolve(this);
      });
    }
    advance(count) {
      const n = Math.max(1, count | 0);
      this._idx += n;
      this._req.readyState = 'pending';
      if (this._req.transaction) this._req.transaction._pending++;
      G.queueMicrotask(() => {
        if (this._idx >= this._entries.length) { this._req._resolve(null); return; }
        this._sync();
        this._req._resolve(this);
      });
    }
    update(value) { return this._store.put(value, this._store.keyPath ? undefined : this.primaryKey); }
    delete() { return this._store.delete(this.primaryKey); }
  }
  class IDBCursorWithValue extends IDBCursor {
    constructor(source, direction, entries, store, req) {
      super(source, direction, entries, true, store, req);
    }
  }
  class IDBIndex {
    constructor(store, def) {
      this.objectStore = store;
      this.name = def.name;
      this.keyPath = def.keyPath;
      this.unique = !!def.unique;
      this.multiEntry = !!def.multiEntry;
    }
    _entries(query, direction) {
      const out = [];
      for (const e of Object.values(this.objectStore._rec.items)) {
        const ik = _idbEvalKeyPath(e.value, this.keyPath);
        if (ik === undefined) continue;
        const keys = (this.multiEntry && Array.isArray(ik)) ? ik : [ik];
        for (const k of keys) {
          if (_idbKeyMatch(query, k)) out.push({ indexKey: k, key: e.key, value: e.value });
        }
      }
      out.sort((a, b) => _idbCmp(a.indexKey, b.indexKey) || _idbCmp(a.key, b.key));
      if (direction === 'prev' || direction === 'prevunique') out.reverse();
      if (direction === 'nextunique' || direction === 'prevunique') {
        const uniq = [];
        for (const e of out) {
          if (uniq.length === 0 || _idbCmp(uniq[uniq.length - 1].indexKey, e.indexKey) !== 0) uniq.push(e);
        }
        return uniq;
      }
      return out;
    }
    get(query) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      const es = this._entries(query, 'next');
      G.queueMicrotask(() => req._resolve(es.length ? _idbClone(es[0].value) : undefined));
      return req;
    }
    getKey(query) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      const es = this._entries(query, 'next');
      G.queueMicrotask(() => req._resolve(es.length ? es[0].key : undefined));
      return req;
    }
    getAll(query, count) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      let es = this._entries(query, 'next');
      if (count !== undefined && count >= 0) es = es.slice(0, count | 0);
      G.queueMicrotask(() => req._resolve(es.map(e => _idbClone(e.value))));
      return req;
    }
    getAllKeys(query, count) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      let es = this._entries(query, 'next');
      if (count !== undefined && count >= 0) es = es.slice(0, count | 0);
      G.queueMicrotask(() => req._resolve(es.map(e => e.key)));
      return req;
    }
    count(query) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      const n = this._entries(query, 'next').length;
      G.queueMicrotask(() => req._resolve(n));
      return req;
    }
    openCursor(query, direction) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      const es = this._entries(query, direction || 'next');
      G.queueMicrotask(() => {
        if (!es.length) { req._resolve(null); return; }
        const cur = new IDBCursorWithValue(this, direction || 'next', es, this.objectStore, req);
        cur._sync();
        req._resolve(cur);
      });
      return req;
    }
    openKeyCursor(query, direction) {
      const req = new IDBRequest(this.objectStore.transaction); req.source = this;
      const es = this._entries(query, direction || 'next');
      G.queueMicrotask(() => {
        if (!es.length) { req._resolve(null); return; }
        const cur = new IDBCursor(this, direction || 'next', es, false, this.objectStore, req);
        cur._sync();
        req._resolve(cur);
      });
      return req;
    }
  }
  class IDBObjectStore {
    constructor(name, rec, tx) {
      this.name = name;
      this._rec = rec;
      if (!this._rec.indexes) this._rec.indexes = {};
      this.transaction = tx || null;
      this.keyPath = rec.keyPath || null;
      this.autoIncrement = !!rec.autoIncrement;
    }
    get indexNames() {
      const names = Object.keys(this._rec.indexes || {});
      names.contains = (n) => names.indexOf(String(n)) >= 0;
      return names;
    }
    createIndex(name, keyPath, opts) {
      const s = String(name);
      const def = { name: s, keyPath: keyPath, unique: !!(opts && opts.unique), multiEntry: !!(opts && opts.multiEntry) };
      this._rec.indexes[s] = def;
      _idbPersist();
      return new IDBIndex(this, def);
    }
    deleteIndex(name) { delete this._rec.indexes[String(name)]; _idbPersist(); }
    index(name) {
      const def = this._rec.indexes[String(name)];
      if (!def) throw new Error('NotFoundError: Index not found: ' + name);
      return new IDBIndex(this, def);
    }
    _extractKey(val, explicitKey) {
      if (explicitKey !== undefined) return explicitKey;
      if (this.keyPath) {
        const k = _idbEvalKeyPath(val, this.keyPath);
        if (k !== undefined) return k;
      }
      if (this.autoIncrement) {
        const k = this._rec.nextKey++;
        if (this.keyPath) _idbSetKeyPath(val, this.keyPath, k);
        return k;
      }
      return this._rec.nextKey++;
    }
    _sortedEntries(query, direction) {
      const out = [];
      for (const e of Object.values(this._rec.items)) {
        if (_idbKeyMatch(query, e.key)) out.push(e);
      }
      out.sort((a, b) => _idbCmp(a.key, b.key));
      if (direction === 'prev' || direction === 'prevunique') out.reverse();
      return out;
    }
    put(val, key) {
      const req = new IDBRequest(this.transaction); req.source = this;
      const stored = _idbClone(val);
      const k = this._extractKey(stored, key);
      const ks = JSON.stringify(k);
      this._rec.items[ks] = { key: k, value: stored };
      _idbPersist();
      G.queueMicrotask(() => req._resolve(k));
      return req;
    }
    add(val, key) {
      const req = new IDBRequest(this.transaction); req.source = this;
      const stored = _idbClone(val);
      const k = this._extractKey(stored, key);
      const ks = JSON.stringify(k);
      if (ks in this._rec.items) {
        G.queueMicrotask(() => req._reject(new Error('ConstraintError: Key already exists')));
      } else {
        this._rec.items[ks] = { key: k, value: stored };
        _idbPersist();
        G.queueMicrotask(() => req._resolve(k));
      }
      return req;
    }
    get(query) {
      const req = new IDBRequest(this.transaction); req.source = this;
      let val = undefined;
      if (query instanceof IDBKeyRange) {
        const es = this._sortedEntries(query, 'next');
        if (es.length) val = _idbClone(es[0].value);
      } else {
        const entry = this._rec.items[JSON.stringify(query)];
        if (entry) val = _idbClone(entry.value);
      }
      G.queueMicrotask(() => req._resolve(val));
      return req;
    }
    getKey(query) {
      const req = new IDBRequest(this.transaction); req.source = this;
      const es = this._sortedEntries(query, 'next');
      G.queueMicrotask(() => req._resolve(es.length ? es[0].key : undefined));
      return req;
    }
    getAll(query, count) {
      const req = new IDBRequest(this.transaction); req.source = this;
      let es = this._sortedEntries(query, 'next');
      if (count !== undefined && count >= 0) es = es.slice(0, count | 0);
      G.queueMicrotask(() => req._resolve(es.map(e => _idbClone(e.value))));
      return req;
    }
    getAllKeys(query, count) {
      const req = new IDBRequest(this.transaction); req.source = this;
      let es = this._sortedEntries(query, 'next');
      if (count !== undefined && count >= 0) es = es.slice(0, count | 0);
      G.queueMicrotask(() => req._resolve(es.map(e => e.key)));
      return req;
    }
    delete(query) {
      const req = new IDBRequest(this.transaction); req.source = this;
      if (query instanceof IDBKeyRange) {
        for (const ks of Object.keys(this._rec.items)) {
          if (_idbKeyMatch(query, this._rec.items[ks].key)) delete this._rec.items[ks];
        }
      } else {
        delete this._rec.items[JSON.stringify(query)];
      }
      _idbPersist();
      G.queueMicrotask(() => req._resolve(undefined));
      return req;
    }
    clear() {
      const req = new IDBRequest(this.transaction); req.source = this;
      this._rec.items = {};
      _idbPersist();
      G.queueMicrotask(() => req._resolve(undefined));
      return req;
    }
    count(query) {
      const req = new IDBRequest(this.transaction); req.source = this;
      const n = (query === undefined || query === null)
        ? Object.keys(this._rec.items).length
        : this._sortedEntries(query, 'next').length;
      G.queueMicrotask(() => req._resolve(n));
      return req;
    }
    openCursor(query, direction) {
      const req = new IDBRequest(this.transaction); req.source = this;
      const es = this._sortedEntries(query, direction || 'next');
      G.queueMicrotask(() => {
        if (!es.length) { req._resolve(null); return; }
        const cur = new IDBCursorWithValue(this, direction || 'next', es, this, req);
        cur._sync();
        req._resolve(cur);
      });
      return req;
    }
    openKeyCursor(query, direction) {
      const req = new IDBRequest(this.transaction); req.source = this;
      const es = this._sortedEntries(query, direction || 'next');
      G.queueMicrotask(() => {
        if (!es.length) { req._resolve(null); return; }
        const cur = new IDBCursor(this, direction || 'next', es, false, this, req);
        cur._sync();
        req._resolve(cur);
      });
      return req;
    }
  }
  class IDBTransaction extends G.EventTarget {
    constructor(db, stores, mode) {
      super();
      this.db = db;
      this.mode = mode || 'readonly';
      const arr = Array.isArray(stores) ? stores.map(String) : [String(stores)];
      arr.contains = (n) => arr.indexOf(String(n)) >= 0;
      this.objectStoreNames = arr;
      this.error = null;
      this.oncomplete = null; this.onerror = null; this.onabort = null;
      this._pending = 0;
      this._finished = false;
      this._scheduled = false;
      this._maybeFinish();
    }
    _doneOne() {
      if (this._pending > 0) this._pending--;
      this._maybeFinish();
    }
    _maybeFinish() {
      if (this._finished || this._scheduled) return;
      this._scheduled = true;
      G.queueMicrotask(() => {
        this._scheduled = false;
        if (this._finished || this._pending > 0) return;
        this._finished = true;
        const ev = new G.Event('complete');
        ev.target = this; ev.currentTarget = this;
        this.dispatchEvent(ev);
        if (typeof this.oncomplete === 'function') this.oncomplete(ev);
      });
    }
    objectStore(name) {
      const rec = this.db._meta.stores[String(name)];
      if (!rec) throw new Error('NotFoundError: Object store not found: ' + name);
      return new IDBObjectStore(String(name), rec, this);
    }
    commit() {}
    abort() {
      if (this._finished) return;
      this._finished = true;
      const ev = new G.Event('abort');
      ev.target = this; ev.currentTarget = this;
      this.dispatchEvent(ev);
      if (typeof this.onabort === 'function') this.onabort(ev);
    }
  }
  class IDBDatabase extends G.EventTarget {
    constructor(name, meta) {
      super();
      this.name = name;
      this._meta = meta;
      this.version = meta.version;
      this.onabort = null; this.onclose = null; this.onerror = null; this.onversionchange = null;
      this._upgradeTx = null;
    }
    get objectStoreNames() {
      const names = Object.keys(this._meta.stores);
      names.contains = (n) => names.indexOf(String(n)) >= 0;
      return names;
    }
    createObjectStore(name, opts) {
      const s = String(name);
      const rec = { keyPath: (opts && opts.keyPath) || null, autoIncrement: !!(opts && opts.autoIncrement), nextKey: 1, items: {}, indexes: {} };
      this._meta.stores[s] = rec;
      _idbPersist();
      return new IDBObjectStore(s, rec, this._upgradeTx);
    }
    deleteObjectStore(name) { delete this._meta.stores[String(name)]; _idbPersist(); }
    transaction(stores, mode) { return new IDBTransaction(this, stores, mode); }
    close() {}
  }
  G.IDBRequest = IDBRequest;
  G.IDBOpenDBRequest = IDBOpenDBRequest;
  G.IDBObjectStore = IDBObjectStore;
  G.IDBIndex = IDBIndex;
  G.IDBCursor = IDBCursor;
  G.IDBCursorWithValue = IDBCursorWithValue;
  G.IDBTransaction = IDBTransaction;
  G.IDBDatabase = IDBDatabase;
  class IDBFactory {
    open(name, version) {
      const req = new IDBOpenDBRequest();
      const dbName = String(name || 'default');
      const targetVer = (version !== undefined) ? Math.max(1, Number(version) | 0) : 1;
      G.queueMicrotask(() => {
        let meta = _idbDbs.get(dbName);
        const oldVer = meta ? meta.version : 0;
        const needUpgrade = !meta || targetVer > oldVer;
        if (!meta) {
          meta = { version: targetVer, stores: {} };
          _idbDbs.set(dbName, meta);
        } else if (targetVer > oldVer) {
          meta.version = targetVer;
        }
        const db = new IDBDatabase(dbName, meta);
        req.result = db;
        if (needUpgrade) {
          const tx = new IDBTransaction(db, Object.keys(meta.stores), 'versionchange');
          db._upgradeTx = tx;
          req.transaction = tx;
          const uev = new G.Event('upgradeneeded');
          uev.oldVersion = oldVer; uev.newVersion = targetVer; uev.target = req; uev.currentTarget = req;
          req.dispatchEvent(uev);
          if (typeof req.onupgradeneeded === 'function') req.onupgradeneeded(uev);
          db._upgradeTx = null;
          _idbPersist();
        }
        req.transaction = null;
        req._resolve(db);
      });
      return req;
    }
    deleteDatabase(name) {
      const req = new IDBOpenDBRequest();
      _idbDbs.delete(String(name || 'default'));
      _idbPersist();
      G.queueMicrotask(() => req._resolve(undefined));
      return req;
    }
    databases() {
      const list = [];
      for (const [name, meta] of _idbDbs.entries()) list.push({ name, version: meta.version });
      return Promise.resolve(list);
    }
    cmp(a, b) { return _idbCmp(a, b); }
  }
  G.IDBFactory = IDBFactory;
  G.indexedDB = new IDBFactory();

})(globalThis);
)JS";

constexpr const char* kLazyMedia = R"JS(
(function(G) {
  // --- MediaSource Extensions (MSE) & Web Audio API (AudioContext) ---
  class SourceBuffer extends G.EventTarget {
    constructor(ms, mime) {
      super();
      this._ms = ms;
      this.mimeType = String(mime || '');
      this.updating = false;
      this.mode = 'segments';
      this.timestampOffset = 0;
      this.appendWindowStart = 0;
      this.appendWindowEnd = Infinity;
      this._pending = [];
      this._appendedBytes = 0;
    }
    get buffered() {
      const el = this._ms && this._ms._mediaEl;
      if (el && this._appendedBytes > 0) return el.buffered;
      return { length: 0, start: () => 0, end: () => 0 };
    }
    appendBuffer(data) {
      if (!data) return;
      this.updating = true;
      this._appendedBytes += (data.byteLength || data.length || 0);
      this.dispatchEvent(new G.Event('updatestart'));
      if (this._ms._mediaEl && typeof G.__brwsr_media_append === 'function') {
        G.__brwsr_media_append(this._ms._mediaEl, data, this.mimeType);
      } else {
        this._pending.push(data);
      }
      this.updating = false;
      this.dispatchEvent(new G.Event('update'));
      this.dispatchEvent(new G.Event('updateend'));
    }
    changeType(mime) { this.mimeType = String(mime || ''); }
    abort() {}
    remove() {}
  }
  class MediaSource extends G.EventTarget {
    constructor() {
      super();
      this.readyState = 'closed';
      this.duration = NaN;
      this.sourceBuffers = [];
      this.activeSourceBuffers = [];
      this._mediaEl = null;
      this.__brwsr_is_media_source = true;
    }
    _attach(el) {
      this._mediaEl = el;
      this.readyState = 'open';
      for (const sb of this.sourceBuffers) {
        for (const chunk of sb._pending) {
          if (typeof G.__brwsr_media_append === 'function') G.__brwsr_media_append(el, chunk, sb.mimeType);
        }
        sb._pending.length = 0;
      }
      Promise.resolve().then(() => this.dispatchEvent(new G.Event('sourceopen')));
    }
    addSourceBuffer(mime) {
      const sb = new SourceBuffer(this, mime);
      this.sourceBuffers.push(sb);
      this.activeSourceBuffers.push(sb);
      return sb;
    }
    removeSourceBuffer(sb) {
      const i = this.sourceBuffers.indexOf(sb);
      if (i >= 0) this.sourceBuffers.splice(i, 1);
    }
    endOfStream() {
      this.readyState = 'ended';
      this.dispatchEvent(new G.Event('sourceended'));
    }
  }
  MediaSource.isTypeSupported = function(mime) {
    const m = String(mime || '').toLowerCase();
    return m.includes('mp4') || m.includes('webm') || m.includes('wav') || m.includes('flac') ||
           m.includes('ogg') || m.includes('mjpeg') || m.includes('avc1') || m.includes('h264') ||
           m.includes('vp8') || m.includes('vp9') || m.includes('vp09') || m.includes('av01') ||
           m.includes('mp4a') || m.includes('aac') || m.includes('opus');
  };
  G.MediaSource = MediaSource;
  G.SourceBuffer = SourceBuffer;

  // --- W3C Media Capture & Streams, MediaRecorder & WebRTC (Zoom, Meet, Discord, Live) ---
  let _nextTrackId = 1, _nextStreamId = 1;
  class MediaStreamTrack extends G.EventTarget {
    constructor(kind, label, deviceId, settings) {
      super();
      this.id = 'track-' + (_nextTrackId++);
      this.kind = String(kind || 'video');
      this.label = String(label || (this.kind === 'video' ? 'Camera' : 'Microphone'));
      this.enabled = true;
      this.muted = false;
      this.readyState = 'live';
      this.contentHint = '';
      this.onended = null; this.onmute = null; this.onunmute = null;
      this._deviceId = String(deviceId || '');
      this._settings = Object.assign(
        this.kind === 'video'
          ? { width: 640, height: 480, frameRate: 30, deviceId: this._deviceId, facingMode: 'user' }
          : { sampleRate: 48000, channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true, deviceId: this._deviceId },
        settings || {}
      );
      this._constraints = {};
    }
    getSettings() { return Object.assign({}, this._settings); }
    getCapabilities() {
      return this.kind === 'video'
        ? { width: { min: 160, max: 1920 }, height: { min: 120, max: 1080 }, frameRate: { min: 1, max: 60 }, deviceId: this._deviceId }
        : { sampleRate: { min: 8000, max: 48000 }, channelCount: { min: 1, max: 2 }, deviceId: this._deviceId };
    }
    getConstraints() { return Object.assign({}, this._constraints); }
    applyConstraints(c) { this._constraints = Object.assign({}, c || {}); return Promise.resolve(); }
    clone() { return new MediaStreamTrack(this.kind, this.label, this._deviceId, this._settings); }
    stop() {
      if (this.readyState === 'ended') return;
      this.readyState = 'ended';
      const ev = new G.Event('ended');
      if (typeof this.onended === 'function') this.onended(ev);
      this.dispatchEvent(ev);
    }
  }
  class MediaStream extends G.EventTarget {
    constructor(tracks) {
      super();
      this.id = 'stream-' + (_nextStreamId++);
      this._tracks = [];
      if (tracks instanceof MediaStream) this._tracks = tracks.getTracks().slice();
      else if (Array.isArray(tracks)) this._tracks = tracks.slice();
    }
    get active() { return this._tracks.some(t => t && t.readyState === 'live'); }
    getTracks() { return this._tracks.slice(); }
    getAudioTracks() { return this._tracks.filter(t => t && t.kind === 'audio'); }
    getVideoTracks() { return this._tracks.filter(t => t && t.kind === 'video'); }
    getTrackById(id) { return this._tracks.find(t => t && t.id === id) || null; }
    addTrack(t) { if (t && !this._tracks.includes(t)) { this._tracks.push(t); this.dispatchEvent(new G.Event('addtrack')); } }
    removeTrack(t) { const i = this._tracks.indexOf(t); if (i >= 0) { this._tracks.splice(i, 1); this.dispatchEvent(new G.Event('removetrack')); } }
    clone() { return new MediaStream(this._tracks.map(t => t.clone())); }
  }
  class MediaDeviceInfo {
    constructor(d) {
      this.deviceId = String((d && d.deviceId) || '');
      this.groupId = String((d && d.groupId) || 'default');
      this.kind = String((d && d.kind) || 'videoinput');
      this.label = String((d && d.label) || '');
    }
    toJSON() { return { deviceId: this.deviceId, groupId: this.groupId, kind: this.kind, label: this.label }; }
  }
  class MediaDevices extends G.EventTarget {
    enumerateDevices() {
      let raw = null;
      if (typeof G.__brwsr_enumerate_devices === 'function') {
        try { raw = JSON.parse(G.__brwsr_enumerate_devices()); } catch (_) {}
      }
      if (!Array.isArray(raw) || raw.length === 0) {
        raw = [
          { deviceId: 'synthetic:video0', groupId: 'brwsr-default', kind: 'videoinput', label: 'brwsr Virtual Camera' },
          { deviceId: 'synthetic:audio0', groupId: 'brwsr-default', kind: 'audioinput', label: 'brwsr Virtual Microphone' },
          { deviceId: 'default', groupId: 'brwsr-default', kind: 'audiooutput', label: 'Default Audio Output' }
        ];
      }
      return Promise.resolve(raw.map(d => new MediaDeviceInfo(d)));
    }
    getSupportedConstraints() {
      return { width: true, height: true, frameRate: true, facingMode: true, deviceId: true,
               sampleRate: true, channelCount: true, echoCancellation: true, noiseSuppression: true, autoGainControl: true };
    }
    getUserMedia(constraints) {
      const c = constraints || { audio: true, video: true };
      const tracks = [];
      if (c.video) {
        const vc = typeof c.video === 'object' ? c.video : {};
        const w = (vc.width && (vc.width.ideal || vc.width.exact || vc.width)) || 640;
        const h = (vc.height && (vc.height.ideal || vc.height.exact || vc.height)) || 480;
        const fps = (vc.frameRate && (vc.frameRate.ideal || vc.frameRate.exact || vc.frameRate)) || 30;
        const dev = (vc.deviceId && (vc.deviceId.ideal || vc.deviceId.exact || vc.deviceId)) || '';
        tracks.push(new MediaStreamTrack('video', 'Camera', dev, { width: +w || 640, height: +h || 480, frameRate: +fps || 30 }));
      }
      if (c.audio) {
        const ac = typeof c.audio === 'object' ? c.audio : {};
        const sr = (ac.sampleRate && (ac.sampleRate.ideal || ac.sampleRate)) || 48000;
        const ch = (ac.channelCount && (ac.channelCount.ideal || ac.channelCount)) || 1;
        const dev = (ac.deviceId && (ac.deviceId.ideal || ac.deviceId.exact || ac.deviceId)) || '';
        tracks.push(new MediaStreamTrack('audio', 'Microphone', dev, { sampleRate: +sr || 48000, channelCount: +ch || 1 }));
      }
      const stream = new MediaStream(tracks);
      if (typeof G.__brwsr_capture_open === 'function') {
        try { G.__brwsr_capture_open(stream.id, !!c.video, !!c.audio); } catch (_) {}
      }
      return Promise.resolve(stream);
    }
    getDisplayMedia(constraints) {
      const c = constraints || { video: true };
      const tracks = [new MediaStreamTrack('video', 'Screen Capture', 'screen:0', { width: G.innerWidth || 1280, height: G.innerHeight || 800, frameRate: 30, displaySurface: 'browser' })];
      if (c.audio) tracks.push(new MediaStreamTrack('audio', 'System Audio', 'synthetic:audio0', { sampleRate: 48000, channelCount: 2 }));
      const stream = new MediaStream(tracks);
      if (typeof G.__brwsr_capture_open === 'function') {
        try { G.__brwsr_capture_open(stream.id, true, !!c.audio, true); } catch (_) {}
      }
      return Promise.resolve(stream);
    }
  }
  class MediaRecorder extends G.EventTarget {
    constructor(stream, opts) {
      super();
      this.stream = stream;
      this.mimeType = (opts && opts.mimeType) || 'video/webm;codecs=vp9,opus';
      this.state = 'inactive';
      this.videoBitsPerSecond = (opts && opts.videoBitsPerSecond) || 2500000;
      this.audioBitsPerSecond = (opts && opts.audioBitsPerSecond) || 128000;
      this.ondataavailable = null; this.onstart = null; this.onstop = null; this.onerror = null;
    }
    static isTypeSupported(mime) {
      const m = String(mime || '').toLowerCase();
      return m.includes('webm') || m.includes('mp4') || m.includes('h264') || m.includes('avc1') || m.includes('opus') || m.includes('aac');
    }
    start() {
      this.state = 'recording';
      const ev = new G.Event('start');
      if (typeof this.onstart === 'function') this.onstart(ev);
      this.dispatchEvent(ev);
    }
    requestData() {
      let bytes = new Uint8Array(0);
      if (typeof G.__brwsr_recorder_chunk === 'function') {
        try {
          const ab = G.__brwsr_recorder_chunk(this.stream ? this.stream.id : '', this.mimeType);
          if (ab && ab.byteLength) bytes = new Uint8Array(ab);
        } catch (_) {}
      }
      const ev = new G.Event('dataavailable');
      ev.data = new G.Blob([bytes], { type: this.mimeType });
      ev.timecode = (G.performance && G.performance.now) ? G.performance.now() : 0;
      if (typeof this.ondataavailable === 'function') this.ondataavailable(ev);
      this.dispatchEvent(ev);
    }
    stop() {
      if (this.state === 'inactive') return;
      this.requestData();
      this.state = 'inactive';
      const ev = new G.Event('stop');
      if (typeof this.onstop === 'function') this.onstop(ev);
      this.dispatchEvent(ev);
    }
    pause() { if (this.state === 'recording') this.state = 'paused'; }
    resume() { if (this.state === 'paused') this.state = 'recording'; }
  }
  class RTCSessionDescription {
    constructor(init) {
      this.type = String((init && init.type) || 'offer');
      this.sdp = String((init && init.sdp) || '');
    }
    toJSON() { return { type: this.type, sdp: this.sdp }; }
  }
  class RTCIceCandidate {
    constructor(init) {
      const o = init || {};
      this.candidate = String(o.candidate || '');
      this.sdpMid = o.sdpMid !== undefined ? o.sdpMid : '0';
      this.sdpMLineIndex = o.sdpMLineIndex !== undefined ? o.sdpMLineIndex : 0;
      this.usernameFragment = o.usernameFragment || null;
    }
    toJSON() { return { candidate: this.candidate, sdpMid: this.sdpMid, sdpMLineIndex: this.sdpMLineIndex, usernameFragment: this.usernameFragment }; }
  }
  class RTCDataChannel extends G.EventTarget {
    constructor(label, opts) {
      super();
      this.label = String(label || '');
      this.ordered = (opts && opts.ordered !== undefined) ? !!opts.ordered : true;
      this.id = (opts && opts.id !== undefined) ? opts.id : 0;
      this.readyState = 'open';
      this.bufferedAmount = 0;
      this.binaryType = 'arraybuffer';
      this.onopen = null; this.onmessage = null; this.onclose = null; this.onerror = null;
      this._sent = [];
    }
    send(data) { this._sent.push(data); }
    close() {
      this.readyState = 'closed';
      const ev = new G.Event('close');
      if (typeof this.onclose === 'function') this.onclose(ev);
      this.dispatchEvent(ev);
    }
  }
  class RTCRtpSender {
    constructor(track, streams) {
      this.track = track || null;
      this._streams = streams || [];
      this._params = { encodings: [{}], codecs: [], headerExtensions: [] };
    }
    getParameters() { return this._params; }
    setParameters(p) { this._params = Object.assign(this._params, p || {}); return Promise.resolve(); }
    replaceTrack(t) { this.track = t || null; return Promise.resolve(); }
    getStats() { return Promise.resolve(new Map()); }
  }
  class RTCRtpReceiver {
    constructor(track) { this.track = track || null; }
    getParameters() { return { codecs: [], headerExtensions: [] }; }
    getStats() { return Promise.resolve(new Map()); }
  }
  class RTCRtpTransceiver {
    constructor(kind, sender, receiver, dir) {
      this.mid = null;
      this.sender = sender;
      this.receiver = receiver;
      this.direction = dir || 'sendrecv';
      this.currentDirection = null;
      this.stopped = false;
      this._kind = kind;
    }
    stop() { this.stopped = true; this.direction = 'stopped'; }
    setCodecPreferences() {}
  }
  class RTCPeerConnection extends G.EventTarget {
    constructor(cfg) {
      super();
      this._config = cfg || {};
      this.signalingState = 'stable';
      this.iceGatheringState = 'new';
      this.iceConnectionState = 'new';
      this.connectionState = 'new';
      this.localDescription = null;
      this.remoteDescription = null;
      this.currentLocalDescription = null;
      this.currentRemoteDescription = null;
      this._senders = [];
      this._receivers = [];
      this._transceivers = [];
      this._channels = [];
      this._iceCandidates = [];
      this.onicecandidate = null; this.ontrack = null; this.ondatachannel = null;
      this.onconnectionstatechange = null; this.oniceconnectionstatechange = null;
      this.onsignalingstatechange = null; this.onnegotiationneeded = null;
    }
    static generateCertificate() { return Promise.resolve({ expires: Date.now() + 86400000, getFingerprints: () => [] }); }
    getConfiguration() { return Object.assign({}, this._config); }
    setConfiguration(c) { this._config = Object.assign({}, c || {}); }
    getSenders() { return this._senders.slice(); }
    getReceivers() { return this._receivers.slice(); }
    getTransceivers() { return this._transceivers.slice(); }
    addTrack(track, ...streams) {
      const sender = new RTCRtpSender(track, streams);
      this._senders.push(sender);
      const recv = new RTCRtpReceiver(new MediaStreamTrack(track ? track.kind : 'video', 'remote'));
      this._receivers.push(recv);
      this._transceivers.push(new RTCRtpTransceiver(track ? track.kind : 'video', sender, recv, 'sendrecv'));
      Promise.resolve().then(() => {
        const ev = new G.Event('negotiationneeded');
        if (typeof this.onnegotiationneeded === 'function') this.onnegotiationneeded(ev);
        this.dispatchEvent(ev);
      });
      return sender;
    }
    removeTrack(sender) {
      const i = this._senders.indexOf(sender);
      if (i >= 0) { this._senders[i].track = null; }
    }
    addTransceiver(trackOrKind, init) {
      const kind = typeof trackOrKind === 'string' ? trackOrKind : (trackOrKind ? trackOrKind.kind : 'video');
      const track = typeof trackOrKind === 'string' ? null : trackOrKind;
      const sender = new RTCRtpSender(track, (init && init.streams) || []);
      const recv = new RTCRtpReceiver(new MediaStreamTrack(kind, 'remote'));
      const tr = new RTCRtpTransceiver(kind, sender, recv, (init && init.direction) || 'sendrecv');
      this._senders.push(sender); this._receivers.push(recv); this._transceivers.push(tr);
      return tr;
    }
    createDataChannel(label, opts) {
      const dc = new RTCDataChannel(label, opts);
      this._channels.push(dc);
      return dc;
    }
    createOffer(opts) {
      const hasA = this._senders.some(s => s.track && s.track.kind === 'audio') || !!(opts && opts.offerToReceiveAudio) || this._senders.length === 0;
      const hasV = this._senders.some(s => s.track && s.track.kind === 'video') || !!(opts && opts.offerToReceiveVideo);
      const hasD = this._channels.length > 0;
      let sdp = '';
      if (typeof G.__brwsr_rtc_create_offer === 'function') {
        sdp = String(G.__brwsr_rtc_create_offer(hasA, hasV, hasD) || '');
      }
      if (!sdp) {
        sdp = 'v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\nc=IN IP4 0.0.0.0\r\na=rtpmap:111 opus/48000/2\r\na=mid:0\r\na=sendrecv\r\n';
      }
      return Promise.resolve(new RTCSessionDescription({ type: 'offer', sdp }));
    }
    createAnswer() {
      const remoteSdp = this.remoteDescription ? this.remoteDescription.sdp : '';
      let sdp = '';
      if (typeof G.__brwsr_rtc_create_answer === 'function') {
        sdp = String(G.__brwsr_rtc_create_answer(remoteSdp) || '');
      }
      if (!sdp) sdp = remoteSdp || 'v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n';
      return Promise.resolve(new RTCSessionDescription({ type: 'answer', sdp }));
    }
    setLocalDescription(desc) {
      this.localDescription = desc ? new RTCSessionDescription(desc) : null;
      this.currentLocalDescription = this.localDescription;
      this.signalingState = (desc && desc.type === 'offer') ? 'have-local-offer' : 'stable';
      this.iceGatheringState = 'complete';
      Promise.resolve().then(() => {
        const ev = new G.Event('icecandidate');
        ev.candidate = null;
        if (typeof this.onicecandidate === 'function') this.onicecandidate(ev);
        this.dispatchEvent(ev);
      });
      return Promise.resolve();
    }
    setRemoteDescription(desc) {
      this.remoteDescription = desc ? new RTCSessionDescription(desc) : null;
      this.currentRemoteDescription = this.remoteDescription;
      this.signalingState = (desc && desc.type === 'offer') ? 'have-remote-offer' : 'stable';
      if (this.signalingState === 'stable') {
        this.iceConnectionState = 'connected';
        this.connectionState = 'connected';
      }
      return Promise.resolve();
    }
    addIceCandidate(cand) {
      if (cand) this._iceCandidates.push(new RTCIceCandidate(cand));
      return Promise.resolve();
    }
    getStats() { return Promise.resolve(new Map()); }
    close() {
      this.signalingState = 'closed';
      this.iceConnectionState = 'closed';
      this.connectionState = 'closed';
      for (const dc of this._channels) dc.close();
    }
  }
  G.MediaStreamTrack = MediaStreamTrack; G.MediaStream = MediaStream;
  G.MediaDeviceInfo = MediaDeviceInfo; G.MediaDevices = MediaDevices;
  G.MediaRecorder = MediaRecorder;
  G.RTCSessionDescription = RTCSessionDescription; G.RTCIceCandidate = RTCIceCandidate;
  G.RTCDataChannel = RTCDataChannel; G.RTCRtpSender = RTCRtpSender;
  G.RTCRtpReceiver = RTCRtpReceiver; G.RTCRtpTransceiver = RTCRtpTransceiver;
  G.RTCPeerConnection = RTCPeerConnection; G.webkitRTCPeerConnection = RTCPeerConnection;

  class AudioBuffer {
    constructor(opts) {
      this.numberOfChannels = Math.max(1, (opts && opts.numberOfChannels) | 0);
      this.length = Math.max(0, (opts && opts.length) | 0);
      this.sampleRate = (opts && opts.sampleRate) || 48000;
      this.duration = this.length / this.sampleRate;
      this._ch = [];
      for (let c = 0; c < this.numberOfChannels; c++) this._ch.push(new Float32Array(this.length));
    }
    getChannelData(c) { return this._ch[c] || new Float32Array(0); }
    copyFromChannel(dst, c, start) {
      const src = this.getChannelData(c), off = start | 0;
      for (let i = 0; i < dst.length && off + i < src.length; i++) dst[i] = src[off + i];
    }
    copyToChannel(src, c, start) {
      const dst = this.getChannelData(c), off = start | 0;
      for (let i = 0; i < src.length && off + i < dst.length; i++) dst[off + i] = src[i];
    }
  }
  class AudioParam {
    constructor(v) { this.value = v; this.defaultValue = v; }
    setValueAtTime(v) { this.value = v; return this; }
    linearRampToValueAtTime(v) { this.value = v; return this; }
    exponentialRampToValueAtTime(v) { this.value = v; return this; }
  }
  class AudioNode extends G.EventTarget {
    constructor(ctx) { super(); this.context = ctx; this._dests = []; }
    connect(dest) { if (dest) this._dests.push(dest); return dest; }
    disconnect() { this._dests.length = 0; }
    _effectiveGain() {
      let g = 1;
      for (const d of this._dests) if (d && d.gain && typeof d.gain.value === 'number') g *= d.gain.value;
      return g;
    }
  }
  class GainNode extends AudioNode {
    constructor(ctx) { super(ctx); this.gain = new AudioParam(1); }
  }
  class OscillatorNode extends AudioNode {
    constructor(ctx) { super(ctx); this.type = 'sine'; this.frequency = new AudioParam(440); this.detune = new AudioParam(0); }
    start(_when) {
      const sr = this.context.sampleRate || 48000;
      const frames = Math.min(sr, 4800); // 100ms synth burst
      const buf = new Float32Array(frames * 2);
      const freq = this.frequency.value || 440;
      const gain = this._effectiveGain() * 0.25;
      for (let i = 0; i < frames; i++) {
        const ph = (i * freq / sr) % 1;
        let s = 0;
        if (this.type === 'square') s = ph < 0.5 ? 1 : -1;
        else if (this.type === 'sawtooth') s = 2 * ph - 1;
        else if (this.type === 'triangle') s = 1 - 4 * Math.abs(ph - 0.5);
        else s = Math.sin(2 * Math.PI * ph);
        buf[i * 2] = buf[i * 2 + 1] = s * gain;
      }
      if (typeof G.__brwsr_audio_push === 'function') G.__brwsr_audio_push(buf, sr, 2);
    }
    stop() { this.dispatchEvent(new G.Event('ended')); }
  }
  class AudioBufferSourceNode extends AudioNode {
    constructor(ctx) { super(ctx); this.buffer = null; this.loop = false; this.playbackRate = new AudioParam(1); }
    start() {
      if (!this.buffer || typeof G.__brwsr_audio_push !== 'function') return;
      const n = this.buffer.length, ch = this.buffer.numberOfChannels, gain = this._effectiveGain();
      const out = new Float32Array(n * 2);
      const c0 = this.buffer.getChannelData(0);
      const c1 = ch > 1 ? this.buffer.getChannelData(1) : c0;
      for (let i = 0; i < n; i++) { out[i * 2] = c0[i] * gain; out[i * 2 + 1] = c1[i] * gain; }
      G.__brwsr_audio_push(out, this.buffer.sampleRate, 2);
    }
    stop() { this.dispatchEvent(new G.Event('ended')); }
  }
  class AudioContext extends G.EventTarget {
    constructor() {
      super();
      this.sampleRate = 48000;
      this.state = 'running';
      this.destination = new AudioNode(this);
      this._t0 = Date.now();
    }
    get currentTime() { return (Date.now() - this._t0) * 0.001; }
    createGain() { return new GainNode(this); }
    createOscillator() { return new OscillatorNode(this); }
    createBuffer(ch, len, sr) { return new AudioBuffer({ numberOfChannels: ch, length: len, sampleRate: sr || this.sampleRate }); }
    createBufferSource() { return new AudioBufferSourceNode(this); }
    decodeAudioData(buf, onOk, onErr) {
      if (typeof G.__brwsr_audio_decode === 'function') {
        const res = G.__brwsr_audio_decode(buf);
        if (res && res.samples) {
          const ch = res.channels || 2, len = (res.samples.length / ch) | 0;
          const ab = new AudioBuffer({ numberOfChannels: ch, length: len, sampleRate: res.sampleRate || 48000 });
          for (let c = 0; c < ch; c++) {
            const dst = ab.getChannelData(c);
            for (let i = 0; i < len; i++) dst[i] = res.samples[i * ch + c];
          }
          if (typeof onOk === 'function') onOk(ab);
          return Promise.resolve(ab);
        }
      }
      const err = new Error('Unable to decode audio data');
      if (typeof onErr === 'function') onErr(err);
      return Promise.reject(err);
    }
    resume() { this.state = 'running'; return Promise.resolve(); }
    suspend() { this.state = 'suspended'; return Promise.resolve(); }
    close() { this.state = 'closed'; return Promise.resolve(); }
  }
  G.AudioBuffer = AudioBuffer;
  G.AudioNode = AudioNode;
  G.GainNode = GainNode;
  G.OscillatorNode = OscillatorNode;
  G.AudioBufferSourceNode = AudioBufferSourceNode;
  G.AudioContext = AudioContext;
  G.webkitAudioContext = AudioContext;
  G.OfflineAudioContext = AudioContext;
  G.webkitOfflineAudioContext = AudioContext;

})(globalThis);
)JS";

constexpr const char* kLazyStreams = R"JS(
(function(G) {
  const _bytesToUtf8 = G.__brwsr_bytes_to_utf8;
  const _utf8ToBytes = G.__brwsr_utf8_to_bytes;
  // --- Full WHATWG Streams (ReadableStream, WritableStream, TransformStream, TextEncoder/DecoderStream) ---
  class ByteLengthQueuingStrategy {
    constructor(init) { this.highWaterMark = init && init.highWaterMark !== undefined ? Number(init.highWaterMark) : 0; }
    size(chunk) { return chunk && chunk.byteLength !== undefined ? chunk.byteLength : 0; }
  }
  class CountQueuingStrategy {
    constructor(init) { this.highWaterMark = init && init.highWaterMark !== undefined ? Number(init.highWaterMark) : 1; }
    size() { return 1; }
  }
  class ReadableStream {
    constructor(underlyingSource, strategy) {
      this._queue = [];
      this._queueTotalSize = 0;
      this._hwm = (strategy && typeof strategy.highWaterMark === 'number') ? strategy.highWaterMark : 1;
      this._sizeFn = (strategy && typeof strategy.size === 'function') ? strategy.size : null;
      this._state = 'readable'; // 'readable' | 'closed' | 'errored'
      this._storedError = undefined;
      this._locked = false;
      this._waiters = [];
      this._closedResolvers = [];
      this._pulling = false;
      this._pullAgain = false;
      this._started = false;
      this._u8 = null;

      if (underlyingSource instanceof Uint8Array || underlyingSource instanceof ArrayBuffer) {
        const u8 = underlyingSource instanceof Uint8Array ? underlyingSource : new Uint8Array(underlyingSource);
        this._u8 = u8;
        this._source = {};
        if (u8.length > 0) this._queue.push({ value: u8, size: 1 });
        this._state = 'closed';
        this._started = true;
        return;
      }

      this._source = (underlyingSource && typeof underlyingSource === 'object') ? underlyingSource : {};
      const self = this;
      const ctrl = {
        get desiredSize() {
          if (self._state === 'errored') return null;
          if (self._state === 'closed') return 0;
          return self._hwm - self._queueTotalSize;
        },
        enqueue(chunk) {
          if (self._state !== 'readable') return;
          if (self._waiters.length > 0) {
            self._waiters.shift().resolve({ value: chunk, done: false });
          } else {
            let sz = 1;
            if (self._sizeFn) {
              try { sz = Number(self._sizeFn(chunk)) || 0; } catch (e) { ctrl.error(e); return; }
            }
            self._queue.push({ value: chunk, size: sz });
            self._queueTotalSize += sz;
          }
        },
        close() {
          if (self._state !== 'readable') return;
          self._state = 'closed';
          while (self._waiters.length > 0) self._waiters.shift().resolve({ value: undefined, done: true });
          if (self._queue.length === 0) self._settleClosed(false);
        },
        error(e) {
          if (self._state !== 'readable') return;
          self._state = 'errored';
          self._storedError = e;
          self._queue.length = 0;
          self._queueTotalSize = 0;
          while (self._waiters.length > 0) self._waiters.shift().reject(e);
          self._settleClosed(true, e);
        }
      };
      this._ctrl = ctrl;
      if (typeof this._source.start === 'function') {
        try {
          const r = this._source.start(ctrl);
          if (r && typeof r.then === 'function') {
            r.then(() => { self._started = true; self._maybePull(); }, (e) => ctrl.error(e));
          } else {
            this._started = true;
          }
        } catch (e) {
          ctrl.error(e);
          this._started = true;
        }
      } else {
        this._started = true;
      }
    }
    get locked() { return this._locked; }
    _settleClosed(isErr, err) {
      const list = this._closedResolvers.splice(0);
      for (const r of list) {
        if (isErr) r.reject(err); else r.resolve(undefined);
      }
    }
    _maybePull() {
      if (!this._started || this._state !== 'readable' || typeof this._source.pull !== 'function') return;
      if (this._waiters.length === 0 && this._queueTotalSize >= this._hwm) return;
      if (this._pulling) { this._pullAgain = true; return; }
      this._pulling = true;
      const done = () => {
        this._pulling = false;
        if (this._pullAgain) { this._pullAgain = false; this._maybePull(); }
      };
      try {
        const pr = this._source.pull(this._ctrl);
        if (pr && typeof pr.then === 'function') {
          pr.then(done, (e) => { this._pulling = false; this._ctrl.error(e); });
        } else {
          done();
        }
      } catch (e) {
        this._pulling = false;
        this._ctrl.error(e);
      }
    }
    _readNext() {
      if (this._queue.length > 0) {
        const item = this._queue.shift();
        this._queueTotalSize = Math.max(0, this._queueTotalSize - item.size);
        if (this._state === 'closed' && this._queue.length === 0) this._settleClosed(false);
        return Promise.resolve({ value: item.value, done: false });
      }
      if (this._state === 'errored') return Promise.reject(this._storedError);
      if (this._state === 'closed') {
        this._settleClosed(false);
        return Promise.resolve({ value: undefined, done: true });
      }
      const p = new Promise((resolve, reject) => { this._waiters.push({ resolve, reject }); });
      this._maybePull();
      return p;
    }
    _drainSyncBytes() {
      if (this._u8) return this._u8;
      if (this._queue.length === 0) return new Uint8Array(0);
      const parts = [];
      let total = 0;
      for (const item of this._queue) {
        const c = item.value;
        const u = (c instanceof Uint8Array) ? c
          : (c instanceof ArrayBuffer ? new Uint8Array(c)
          : (ArrayBuffer.isView(c) ? new Uint8Array(c.buffer, c.byteOffset, c.byteLength) : _utf8ToBytes(c)));
        parts.push(u); total += u.length;
      }
      const out = new Uint8Array(total);
      let off = 0;
      for (const p of parts) { out.set(p, off); off += p.length; }
      return out;
    }
    getReader() {
      if (this._locked) throw new TypeError('ReadableStream is locked');
      this._locked = true;
      const self = this;
      let released = false;
      const closedPromise = new Promise((resolve, reject) => {
        if (self._state === 'errored') reject(self._storedError);
        else if (self._state === 'closed' && self._queue.length === 0) resolve(undefined);
        else self._closedResolvers.push({ resolve, reject });
      });
      return {
        get closed() { return closedPromise; },
        read() {
          if (released) return Promise.reject(new TypeError('Reader lock has been released'));
          return self._readNext();
        },
        releaseLock() {
          if (released) return;
          released = true;
          self._locked = false;
        },
        cancel(reason) {
          if (released) return Promise.reject(new TypeError('Reader lock has been released'));
          return self._cancelInternal(reason);
        }
      };
    }
    _cancelInternal(reason) {
      if (this._state === 'closed') return Promise.resolve();
      if (this._state === 'errored') return Promise.reject(this._storedError);
      this._state = 'closed';
      this._queue.length = 0;
      this._queueTotalSize = 0;
      while (this._waiters.length > 0) this._waiters.shift().resolve({ value: undefined, done: true });
      this._settleClosed(false);
      if (typeof this._source.cancel === 'function') {
        try { return Promise.resolve(this._source.cancel(reason)).then(() => undefined); }
        catch (e) { return Promise.reject(e); }
      }
      return Promise.resolve();
    }
    cancel(reason) {
      if (this._locked) return Promise.reject(new TypeError('ReadableStream is locked'));
      return this._cancelInternal(reason);
    }
    tee() {
      const reader = this.getReader();
      let reading = false, canceled1 = false, canceled2 = false, reason1, reason2;
      let c1, c2;
      let cancelResolve, cancelReject;
      const cancelPromise = new Promise((res, rej) => { cancelResolve = res; cancelReject = rej; });
      const pull = () => {
        if (reading) return Promise.resolve();
        reading = true;
        return reader.read().then((res) => {
          reading = false;
          if (res.done) {
            if (!canceled1) c1.close();
            if (!canceled2) c2.close();
            return;
          }
          if (!canceled1) c1.enqueue(res.value);
          if (!canceled2) c2.enqueue(res.value);
        }, (err) => {
          reading = false;
          if (!canceled1) c1.error(err);
          if (!canceled2) c2.error(err);
        });
      };
      const b1 = new ReadableStream({
        start(c) { c1 = c; },
        pull() { return pull(); },
        cancel(r) {
          canceled1 = true; reason1 = r;
          if (canceled2) reader.cancel([reason1, reason2]).then(cancelResolve, cancelReject);
          return cancelPromise;
        }
      });
      const b2 = new ReadableStream({
        start(c) { c2 = c; },
        pull() { return pull(); },
        cancel(r) {
          canceled2 = true; reason2 = r;
          if (canceled1) reader.cancel([reason1, reason2]).then(cancelResolve, cancelReject);
          return cancelPromise;
        }
      });
      return [b1, b2];
    }
    pipeTo(destination, options) {
      const opts = options || {};
      if (!destination || typeof destination.getWriter !== 'function')
        return Promise.reject(new TypeError('pipeTo destination must be a WritableStream'));
      if (this._locked) return Promise.reject(new TypeError('ReadableStream is locked'));
      if (destination.locked) return Promise.reject(new TypeError('WritableStream is locked'));
      const reader = this.getReader();
      const writer = destination.getWriter();
      const signal = opts.signal;
      return (async () => {
        try {
          if (signal && signal.aborted) throw (signal.reason || new G.DOMException('The operation was aborted', 'AbortError'));
          while (true) {
            if (signal && signal.aborted) throw (signal.reason || new G.DOMException('The operation was aborted', 'AbortError'));
            const step = await reader.read();
            if (step.done) break;
            await writer.write(step.value);
          }
          if (!opts.preventClose) await writer.close();
        } catch (err) {
          if (!opts.preventAbort) { try { await writer.abort(err); } catch (_) {} }
          if (!opts.preventCancel) { try { await reader.cancel(err); } catch (_) {} }
          throw err;
        } finally {
          reader.releaseLock();
          writer.releaseLock();
        }
      })();
    }
    pipeThrough(transform, options) {
      if (transform && transform.writable && transform.readable) {
        this.pipeTo(transform.writable, options).catch(() => {});
        return transform.readable;
      }
      if (transform && typeof transform._transformBytes === 'function') {
        return new ReadableStream(transform._transformBytes(this._drainSyncBytes()));
      }
      return new ReadableStream(this._drainSyncBytes());
    }
    async *values(options) {
      const preventCancel = !!(options && options.preventCancel);
      const reader = this.getReader();
      try {
        while (true) {
          const step = await reader.read();
          if (step.done) return;
          yield step.value;
        }
      } finally {
        if (!preventCancel) { try { await reader.cancel(); } catch (_) {} }
        reader.releaseLock();
      }
    }
    [Symbol.asyncIterator](options) { return this.values(options); }
    static from(asyncIterable) {
      const iterFn = asyncIterable && (asyncIterable[Symbol.asyncIterator] || asyncIterable[Symbol.iterator]);
      if (typeof iterFn !== 'function') throw new TypeError('ReadableStream.from requires an iterable');
      const it = iterFn.call(asyncIterable);
      return new ReadableStream({
        async pull(controller) {
          const step = await it.next();
          if (step.done) controller.close();
          else controller.enqueue(step.value);
        },
        async cancel(reason) {
          if (typeof it.return === 'function') await it.return(reason);
        }
      });
    }
  }
  class WritableStream {
    constructor(underlyingSink, strategy) {
      this._sink = (underlyingSink && typeof underlyingSink === 'object') ? underlyingSink : {};
      this._hwm = (strategy && typeof strategy.highWaterMark === 'number') ? strategy.highWaterMark : 1;
      this._state = 'writable'; // 'writable' | 'closed' | 'errored'
      this._storedError = undefined;
      this._locked = false;
      this._closedResolvers = [];
      this._abortCtrl = new G.AbortController();
      const self = this;
      this._ctrl = {
        get signal() { return self._abortCtrl.signal; },
        error(e) {
          if (self._state !== 'writable') return;
          self._state = 'errored';
          self._storedError = e;
          self._settleClosed(true, e);
        }
      };
      this._startPromise = Promise.resolve();
      if (typeof this._sink.start === 'function') {
        try {
          const r = this._sink.start(this._ctrl);
          if (r && typeof r.then === 'function') {
            this._startPromise = r.catch((e) => { this._ctrl.error(e); throw e; });
          }
        } catch (e) {
          this._ctrl.error(e);
        }
      }
    }
    get locked() { return this._locked; }
    _settleClosed(isErr, err) {
      const list = this._closedResolvers.splice(0);
      for (const r of list) { if (isErr) r.reject(err); else r.resolve(undefined); }
    }
    _writeInternal(chunk) {
      if (this._state === 'errored') return Promise.reject(this._storedError);
      if (this._state === 'closed') return Promise.reject(new TypeError('WritableStream is closed'));
      return this._startPromise.then(() => {
        if (this._state === 'errored') throw this._storedError;
        if (this._state === 'closed') throw new TypeError('WritableStream is closed');
        if (typeof this._sink.write === 'function') return this._sink.write(chunk, this._ctrl);
      }).then(() => undefined, (e) => { this._ctrl.error(e); throw e; });
    }
    _closeInternal() {
      if (this._state === 'errored') return Promise.reject(this._storedError);
      if (this._state === 'closed') return Promise.resolve();
      this._state = 'closed';
      return this._startPromise.then(() => {
        if (typeof this._sink.close === 'function') return this._sink.close();
      }).then(() => { this._settleClosed(false); }, (e) => { this._state = 'errored'; this._storedError = e; this._settleClosed(true, e); throw e; });
    }
    _abortInternal(reason) {
      if (this._state === 'closed') return Promise.resolve();
      if (this._state === 'errored') return Promise.resolve();
      this._state = 'errored';
      this._storedError = reason;
      try { this._abortCtrl.abort(reason); } catch (_) {}
      this._settleClosed(true, reason);
      if (typeof this._sink.abort === 'function') {
        try { return Promise.resolve(this._sink.abort(reason)).then(() => undefined); }
        catch (e) { return Promise.reject(e); }
      }
      return Promise.resolve();
    }
    close() {
      if (this._locked) return Promise.reject(new TypeError('WritableStream is locked'));
      return this._closeInternal();
    }
    abort(reason) {
      if (this._locked) return Promise.reject(new TypeError('WritableStream is locked'));
      return this._abortInternal(reason);
    }
    getWriter() {
      if (this._locked) throw new TypeError('WritableStream is locked');
      this._locked = true;
      const self = this;
      let released = false;
      const closedPromise = new Promise((resolve, reject) => {
        if (self._state === 'errored') reject(self._storedError);
        else if (self._state === 'closed') resolve(undefined);
        else self._closedResolvers.push({ resolve, reject });
      });
      return {
        get desiredSize() { return self._state === 'writable' ? self._hwm : (self._state === 'closed' ? 0 : null); },
        get ready() { return self._state === 'errored' ? Promise.reject(self._storedError) : Promise.resolve(); },
        get closed() { return closedPromise; },
        write(chunk) {
          if (released) return Promise.reject(new TypeError('Writer lock has been released'));
          return self._writeInternal(chunk);
        },
        close() {
          if (released) return Promise.reject(new TypeError('Writer lock has been released'));
          return self._closeInternal();
        },
        abort(reason) {
          if (released) return Promise.reject(new TypeError('Writer lock has been released'));
          return self._abortInternal(reason);
        },
        releaseLock() {
          if (released) return;
          released = true;
          self._locked = false;
        }
      };
    }
  }
  class TransformStream {
    constructor(transformer, writableStrategy, readableStrategy) {
      const tr = (transformer && typeof transformer === 'object') ? transformer : {};
      let rCtrl = null;
      this.readable = new ReadableStream({ start(c) { rCtrl = c; } }, readableStrategy);
      const tCtrl = {
        get desiredSize() { return rCtrl ? rCtrl.desiredSize : 0; },
        enqueue(chunk) { if (rCtrl) rCtrl.enqueue(chunk); },
        error(e) { if (rCtrl) rCtrl.error(e); },
        terminate() { if (rCtrl) rCtrl.close(); }
      };
      this.writable = new WritableStream({
        start() {
          if (typeof tr.start === 'function') return tr.start(tCtrl);
        },
        write(chunk) {
          if (typeof tr.transform === 'function') return tr.transform(chunk, tCtrl);
          tCtrl.enqueue(chunk);
        },
        close() {
          if (typeof tr.flush === 'function') {
            return Promise.resolve(tr.flush(tCtrl)).then(() => { if (rCtrl) rCtrl.close(); });
          }
          if (rCtrl) rCtrl.close();
        },
        abort(reason) { if (rCtrl) rCtrl.error(reason); }
      }, writableStrategy);
    }
  }
  class TextEncoderStream {
    constructor() {
      this.encoding = 'utf-8';
      const enc = (typeof G.TextEncoder === 'function') ? new G.TextEncoder() : null;
      const ts = new TransformStream({
        transform(chunk, controller) {
          const s = String(chunk);
          controller.enqueue(enc ? enc.encode(s) : _utf8ToBytes(s));
        }
      });
      this.readable = ts.readable;
      this.writable = ts.writable;
    }
  }
  class TextDecoderStream {
    constructor(label, options) {
      const opts = options || {};
      this.encoding = String(label || 'utf-8').toLowerCase();
      this.fatal = !!opts.fatal;
      this.ignoreBOM = !!opts.ignoreBOM;
      const dec = (typeof G.TextDecoder === 'function') ? new G.TextDecoder(this.encoding, opts) : null;
      const ts = new TransformStream({
        transform(chunk, controller) {
          const u8 = (chunk instanceof Uint8Array) ? chunk
            : (chunk instanceof ArrayBuffer ? new Uint8Array(chunk)
            : (ArrayBuffer.isView(chunk) ? new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength) : _utf8ToBytes(chunk)));
          const s = dec ? dec.decode(u8, { stream: true }) : _bytesToUtf8(u8);
          if (s.length > 0) controller.enqueue(s);
        },
        flush(controller) {
          if (dec) {
            const s = dec.decode(new Uint8Array(0), { stream: false });
            if (s.length > 0) controller.enqueue(s);
          }
        }
      });
      this.readable = ts.readable;
      this.writable = ts.writable;
    }
  }
  class DecompressionStream {
    constructor(format) {
      this.format = String(format || 'deflate').toLowerCase();
      const chunks = [];
      let total = 0;
      const self = this;
      const ts = new TransformStream({
        transform(chunk) {
          const u = (chunk instanceof Uint8Array) ? chunk
            : (chunk instanceof ArrayBuffer ? new Uint8Array(chunk)
            : (ArrayBuffer.isView(chunk) ? new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength) : _utf8ToBytes(chunk)));
          chunks.push(u); total += u.length;
        },
        flush(controller) {
          const merged = new Uint8Array(total);
          let off = 0;
          for (const c of chunks) { merged.set(c, off); off += c.length; }
          const out = self._transformBytes(merged);
          if (out && out.length > 0) controller.enqueue(out);
        }
      });
      this.readable = ts.readable;
      this.writable = ts.writable;
    }
    _transformBytes(u8) {
      if (typeof G.__brwsr_inflate === 'function') {
        const ab = G.__brwsr_inflate(u8, this.format);
        if (ab && ab.byteLength) return new Uint8Array(ab);
      }
      return u8;
    }
  }
  class CompressionStream {
    constructor(format) {
      this.format = String(format || 'deflate').toLowerCase();
      const ts = new TransformStream({
        transform(chunk, controller) {
          const u = (chunk instanceof Uint8Array) ? chunk
            : (chunk instanceof ArrayBuffer ? new Uint8Array(chunk)
            : (ArrayBuffer.isView(chunk) ? new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength) : _utf8ToBytes(chunk)));
          controller.enqueue(u);
        }
      });
      this.readable = ts.readable;
      this.writable = ts.writable;
    }
    _transformBytes(u8) { return u8; }
  }
  G.ReadableStream = ReadableStream;
  G.WritableStream = WritableStream;
  G.TransformStream = TransformStream;
  G.TextEncoderStream = TextEncoderStream;
  G.TextDecoderStream = TextDecoderStream;
  G.DecompressionStream = DecompressionStream;
  G.CompressionStream = CompressionStream;
  G.ByteLengthQueuingStrategy = ByteLengthQueuingStrategy;
  G.CountQueuingStrategy = CountQueuingStrategy;

})(globalThis);
)JS";

// Process-wide immutable AST cache for kWebApiPrelude and lazy Web API chunks.
// Parser(std::string_view, nullptr) parses without copying the source literal; calling
// Compiler::precomputeAstFlags() once inside std::call_once guarantees every Ast node
// has SF_SCANNED set before concurrent read-only compilation across JSRuntimes.
struct CachedPreludeAst {
    std::unique_ptr<Parser> parser;
    const Ast* prog = nullptr;
};

const CachedPreludeAst& get_cached_prelude_ast(int slot_id) {
    static constexpr int kNumSlots = 7; // 0 = core prelude, 1..6 = lazy chunks 0..5
    static constexpr const char* kSources[kNumSlots] = {
        kWebApiPrelude,
        kLazyCanvas2D,
        kLazyWebGL,
        kLazyServiceWorker,
        kLazyIndexedDB,
        kLazyMedia,
        kLazyStreams,
    };
#ifndef BRWSR_KRNL
    static std::once_flag flags[kNumSlots];
#else
    static bool done[kNumSlots] = {};
#endif
    static CachedPreludeAst* slots[kNumSlots] = {};
    auto init_one = [&]() {
        auto* ca = new CachedPreludeAst();
        ca->parser = std::make_unique<Parser>(std::string_view(kSources[slot_id]), nullptr);
        Ast* root = ca->parser->parseProgram();
        Compiler::precomputeAstFlags(root);
        ca->prog = root;
        slots[slot_id] = ca;
    };
#ifndef BRWSR_KRNL
    std::call_once(flags[slot_id], init_one);
#else
    if (!done[slot_id]) { init_one(); done[slot_id] = true; }
#endif
    return *slots[slot_id];
}

void run_lazy_prelude_chunk(DomBridge* br, JSRuntime* rt, int chunk_id) {
    if (!br || !rt || chunk_id < 0 || chunk_id >= 6) return;
    const uint32_t bit = 1u << static_cast<uint32_t>(chunk_id);
    if (br->loaded_lazy_mask & bit) return;
    br->loaded_lazy_mask |= bit;
    const CachedPreludeAst& cached = get_cached_prelude_ast(chunk_id + 1);
    Compiler comp(*rt);
    JSProto* p = comp.compileProgram(cached.prog, false);
    JSClosure* cl = rt->newClosure(p);
    JSVal clv = fromPtr(TAG_FUNC, cl);
    GcFrame gf{rt->gcTop, &clv, 1};
    rt->gcTop = &gf;
    rt->runFunc(cl, rt->globalThisVal, nullptr, 0);
    rt->gcTop = gf.prev;
}

bool has_target_accessor(JSRuntime* rt, JSObject* tObj, u32 pid) {
    return tObj && (tObj->flags & OBJ_HAS_ACC) &&
           rt->accessors.count(tObj) && rt->accessors[tObj].count(pid);
}

// Write an own data slot directly on gtTarget without walking its prototype chain
// (preventing Object.prototype setters such as __proto__ or user-installed accessors from firing).
void set_target_own_raw(JSRuntime* rt, JSObject* tObj, u32 pid, JSVal val) {
    u32 saved_flags = tObj->flags & (OBJ_HAS_META | OBJ_FROZEN);
    JSObject* saved_proto = tObj->proto;
    tObj->flags &= ~(OBJ_HAS_META | OBJ_FROZEN);
    tObj->proto = nullptr;
    rt->setObjProp(tObj, pid, val);
    tObj->proto = saved_proto;
    tObj->flags |= saved_flags;
}

// Coordinated globalThis/window Proxy traps so Object.defineProperty(globalThis, ...)
// (e.g. core-js polyfills doing `delete globalThis.RegExp; Object.defineProperty(globalThis, 'RegExp', ...)`)
// keeps rt->globals[] in sync instead of stranding the global at JS_TDZ.
JSVal brwsr_global_get(JSRuntime* rt, JSVal th, const JSVal* a, u32 n) {
    if (n >= 2 && !isSym(a[1]) && isTag(a[0], TAG_OBJ)) {
        JSObject* tObj = asPtr<JSObject>(a[0]);
        u32 pid = rt->internProp(rt->toString(a[1]));
        if (has_target_accessor(rt, tObj, pid))
            return rt->getObjProp(tObj, pid, nullptr, n > 2 ? a[2] : rt->globalThisVal);
    }
    return natGlobalGet(rt, th, a, n);
}

JSVal brwsr_global_set(JSRuntime* rt, JSVal th, const JSVal* a, u32 n) {
    if (n >= 3 && !isSym(a[1]) && isTag(a[0], TAG_OBJ)) {
        JSObject* tObj = asPtr<JSObject>(a[0]);
        std::string k = rt->toString(a[1]);
        u32 pid = rt->internProp(k);
        JSVal receiver = (n > 3) ? a[3] : rt->globalThisVal;
        if (has_target_accessor(rt, tObj, pid))
            return rt->setObjPropBool(tObj, pid, a[2], nullptr, receiver) ? JS_TRUE : JS_FALSE;
        if (rt->objHasOwn(tObj, pid)) {
            if ((tObj->flags & OBJ_FROZEN) || ((tObj->flags & OBJ_HAS_META) && !rt->isPropWritable(tObj, pid)))
                return JS_FALSE;
            set_target_own_raw(rt, tObj, pid, a[2]);
            u32 gid = rt->internGlobal(k);
            rt->globals[gid] = a[2];
            rt->globalConst[gid] = 2;
            return JS_TRUE;
        }
    }
    return natGlobalSet(rt, th, a, n);
}

JSVal brwsr_global_has(JSRuntime* rt, JSVal th, const JSVal* a, u32 n) {
    if (n >= 2 && isTag(a[0], TAG_OBJ)) {
        JSObject* tObj = asPtr<JSObject>(a[0]);
        if (isSym(a[1])) {
            u32 pid = rt->propKeyId(a[1]);
            return (rt->objHasOwn(tObj, pid) || has_target_accessor(rt, tObj, pid)) ? JS_TRUE : JS_FALSE;
        }
        std::string k = rt->toString(a[1]);
        u32 pid = rt->internProp(k);
        if (has_target_accessor(rt, tObj, pid)) return JS_TRUE;
        if (natGlobalHas(rt, th, a, n) == JS_TRUE) return JS_TRUE;
        for (JSObject* p = tObj->proto; p; p = p->proto) {
            if (rt->objHasOwn(p, pid) || has_target_accessor(rt, p, pid)) return JS_TRUE;
        }
        return JS_FALSE;
    }
    return natGlobalHas(rt, th, a, n);
}

JSVal brwsr_global_del(JSRuntime* rt, JSVal th, const JSVal* a, u32 n) {
    if (n >= 2 && isTag(a[0], TAG_OBJ)) {
        JSObject* tObj = asPtr<JSObject>(a[0]);
        if (isSym(a[1])) {
            return rt->delProp(a[0], rt->propKeyId(a[1]), false);
        }
        std::string k = rt->toString(a[1]);
        auto it = rt->globalIds.find(k);
        if (it != rt->globalIds.end() && it->second < rt->globalNonConfig.size() && rt->globalNonConfig[it->second])
            return JS_FALSE;
        u32 pid = rt->internProp(k);
        if (has_target_accessor(rt, tObj, pid) || rt->objHasOwn(tObj, pid)) {
            if (rt->delProp(a[0], pid, false) == JS_FALSE) return JS_FALSE;
        }
    }
    return natGlobalDel(rt, th, a, n);
}

JSVal brwsr_global_get_own_prop_desc(JSRuntime* rt, JSVal th, const JSVal* a, u32 n) {
    if (n >= 2 && !isSym(a[1]) && isTag(a[0], TAG_OBJ)) {
        JSObject* tObj = asPtr<JSObject>(a[0]);
        std::string k = rt->toString(a[1]);
        u32 pid = rt->internProp(k);
        if (has_target_accessor(rt, tObj, pid)) {
            JSVal na[2] = {a[0], a[1]};
            return natObjectGetOwnPropDesc(rt, JS_UNDEF, na, 2);
        }
        if (rt->objHasOwn(tObj, pid)) {
            auto it = rt->globalIds.find(k);
            if (it != rt->globalIds.end() && rt->globals[it->second] != JS_TDZ) {
                set_target_own_raw(rt, tObj, pid, rt->globals[it->second]);
                JSVal na[2] = {a[0], a[1]};
                return natObjectGetOwnPropDesc(rt, JS_UNDEF, na, 2);
            }
            return JS_UNDEF;
        }
    }
    return natGlobalGetOwnPropDesc(rt, th, a, n);
}

JSVal brwsr_global_define_prop(JSRuntime* rt, JSVal, const JSVal* a, u32 n) {
    if (n < 3) return JS_FALSE;
    if (isSym(a[1])) return definePropertyCore(rt, a[0], a[1], a[2], false) ? JS_TRUE : JS_FALSE;

    std::string k = rt->toString(a[1]);
    u32 pid = rt->internProp(k);
    JSObject* tObj = isTag(a[0], TAG_OBJ) ? asPtr<JSObject>(a[0]) : nullptr;

    // Reconcile gtTarget with rt->globals[] before applying descriptor updates
    if (tObj) {
        auto it = rt->globalIds.find(k);
        u32 existing_gid = UINT32_MAX;
        if (it != rt->globalIds.end()) existing_gid = it->second;
        else if (rt->lazyGlobalsReady) existing_gid = rt->internGlobal(k);

        bool has_global = (existing_gid != UINT32_MAX && rt->globals[existing_gid] != JS_TDZ);
        if (!has_global && rt->objHasOwn(tObj, pid) && !has_target_accessor(rt, tObj, pid)) {
            // Clear stale own data slot left by unqualified `delete`
            rt->delProp(a[0], pid, false);
        } else if (has_global && !has_target_accessor(rt, tObj, pid)) {
            if (!rt->objHasOwn(tObj, pid)) {
                // Seed gtTarget with existing global attributes so partial descriptors preserve them
                bool is_imm = (k == "undefined" || k == "NaN" || k == "Infinity");
                bool non_cfg = existing_gid < rt->globalNonConfig.size() && rt->globalNonConfig[existing_gid] != 0;
                bool wr = !is_imm && !(existing_gid < rt->globalIsConst.size() && rt->globalIsConst[existing_gid]);
                bool en = existing_gid >= rt->builtinGlobalCount;
                set_target_own_raw(rt, tObj, pid, rt->globals[existing_gid]);
                tObj->flags |= OBJ_HAS_META;
                rt->propMeta[tObj][pid] = PropMeta{wr, en, !non_cfg && !is_imm};
            } else {
                // Sync any unqualified global assignment into gtTarget's raw slot
                set_target_own_raw(rt, tObj, pid, rt->globals[existing_gid]);
            }
        }
    }

    JSObject* saved_proto = nullptr;
    if (tObj) {
        saved_proto = tObj->proto;
        tObj->proto = nullptr;
    }
    bool ok = false;
    {
        ErrFrame ef;
        rt->pushErrFrame(ef);
        if (setjmp(ef.env) == 0) {
            ok = definePropertyCore(rt, a[0], a[1], a[2], false);
            rt->errTop = ef.prev;
            if (tObj) tObj->proto = saved_proto;
        } else {
            rt->errTop = ef.prev;
            if (tObj) tObj->proto = saved_proto;
            rt->throwVal(rt->thrownVal);
        }
    }
    if (!ok) return JS_FALSE;

    u32 gid = rt->internGlobal(k);
    bool wr = true, cfg = true;
    if (tObj && (tObj->flags & OBJ_HAS_META)) {
        auto mit = rt->propMeta.find(tObj);
        if (mit != rt->propMeta.end()) {
            auto pit = mit->second.find(pid);
            if (pit != mit->second.end()) {
                wr = pit->second.writable;
                cfg = pit->second.configurable;
            }
        }
    }
    // Check actual post-define state on tObj (not just descriptor keys) so applying a generic
    // descriptor (e.g. { enumerable: false }) to an existing accessor never invokes its getter.
    bool now_acc = has_target_accessor(rt, tObj, pid);
    if (now_acc) {
        rt->globals[gid] = JS_TDZ;
        rt->globalConst[gid] = 2;
        if (gid < rt->globalNonConfig.size()) rt->globalNonConfig[gid] = cfg ? 0 : 1;
        if (!rt->anyGlobalDeleted) {
            rt->anyGlobalDeleted = true;
            rt->invalidateAllJit();
        }
    } else {
        JSVal cur_val = JS_UNDEF;
        if (tObj) rt->objGetOwn(tObj, pid, cur_val);
        rt->globals[gid] = cur_val;
        rt->globalConst[gid] = 2;
        if (gid < rt->globalIsConst.size()) rt->globalIsConst[gid] = wr ? 0 : 1;
        if (gid < rt->globalNonConfig.size()) rt->globalNonConfig[gid] = cfg ? 0 : 1;
    }
    return JS_TRUE;
}

JSVal brwsr_global_own_keys(JSRuntime* rt, JSVal, const JSVal* a, u32 n) {
    JSArray* out = rt->newArray(0);
    JSVal ov = fromPtr(TAG_ARR, out);
    GcFrame gf{rt->gcTop, &ov, 1};
    rt->gcTop = &gf;
    std::unordered_set<u32> seen;

    for (const auto& kv : rt->globalIds) {
        if (rt->globals[kv.second] == JS_TDZ) continue;
        u32 pid = rt->internProp(kv.first);
        if (seen.insert(pid).second) {
            rt->arrAppend(out, fromPtr(TAG_STR, rt->newString(kv.first)));
        }
    }
    if (n >= 1 && isTag(a[0], TAG_OBJ)) {
        JSObject* tObj = asPtr<JSObject>(a[0]);
        if (tObj->flags & OBJ_HAS_ACC) {
            auto ait = rt->accessors.find(tObj);
            if (ait != rt->accessors.end()) {
                for (const auto& kv : ait->second) {
                    if (!rt->propIsSym[kv.first] && seen.insert(kv.first).second) {
                        rt->arrAppend(out, fromPtr(TAG_STR, rt->propStrs[kv.first]));
                    }
                }
            }
        }
        auto own = rt->objOwnKeys(tObj);
        for (u32 pid : own) {
            if (rt->propIsSym[pid] == 1 && seen.insert(pid).second) {
                rt->arrAppend(out, fromSym(rt->propSymId[pid]));
            }
        }
        if (tObj->flags & OBJ_HAS_ACC) {
            auto ait = rt->accessors.find(tObj);
            if (ait != rt->accessors.end()) {
                for (const auto& kv : ait->second) {
                    if (rt->propIsSym[kv.first] == 1 && seen.insert(kv.first).second) {
                        rt->arrAppend(out, fromSym(rt->propSymId[kv.first]));
                    }
                }
            }
        }
    }
    rt->gcTop = gf.prev;
    return ov;
}

void install_global_proxy_traps(JSRuntime* rt) {
    if (!isTag(rt->globalThisVal, TAG_OBJ)) return;
    JSObject* gtProxy = asPtr<JSObject>(rt->globalThisVal);
    if (!(gtProxy->flags & OBJ_PROXY)) return;
    auto* pr = rt->requireProxy(gtProxy);
    if (!isTag(pr->handler, TAG_OBJ)) return;
    JSObject* h = asPtr<JSObject>(pr->handler);
    rt->setObjProp(h, rt->internProp("get"), make_native_fn(rt, brwsr_global_get, "get"));
    rt->setObjProp(h, rt->internProp("set"), make_native_fn(rt, brwsr_global_set, "set"));
    rt->setObjProp(h, rt->internProp("has"), make_native_fn(rt, brwsr_global_has, "has"));
    rt->setObjProp(h, rt->internProp("deleteProperty"), make_native_fn(rt, brwsr_global_del, "deleteProperty"));
    rt->setObjProp(h, rt->internProp("getOwnPropertyDescriptor"), make_native_fn(rt, brwsr_global_get_own_prop_desc, "getOwnPropertyDescriptor"));
    rt->setObjProp(h, rt->internProp("defineProperty"), make_native_fn(rt, brwsr_global_define_prop, "defineProperty"));
    rt->setObjProp(h, rt->internProp("ownKeys"), make_native_fn(rt, brwsr_global_own_keys, "ownKeys"));
}

// --- Standards-Conformant HTTP ES Module Loader + HTML5 Import Maps (§8.1.6.5) ---

void rewrite_dyn_imports(Parser& parser) {
    size_t n = parser.pool.size();
    for (size_t i = 0; i < n; ++i) {
        Ast& node = parser.pool[i];
        if (node.kind == AstKind::DynImport) {
            Ast* callee = parser.mk(AstKind::Ident);
            callee->str = "__rv_dyn_import";
            Ast* spec = node.a;
            node.kind = AstKind::Call;
            node.a = callee;
            node.b = nullptr;
            node.flag = false;
            node.flag2 = false;
            node.list.clear();
            if (spec) node.list.push_back(spec);
        }
    }
}

bool is_valid_esm_specifier(std::string_view spec) {
    if (spec.empty()) return false;
    if (spec[0] == '.' || spec[0] == '/') return true;
    return ascii_istarts_with(spec, "http://") || ascii_istarts_with(spec, "https://") ||
           ascii_istarts_with(spec, "data:") || ascii_istarts_with(spec, "about:");
}

std::string url_dir_part(std::string_view u) {
    size_t q = u.find_first_of("?#");
    std::string_view base = (q == std::string_view::npos) ? u : u.substr(0, q);
    size_t sl = base.rfind('/');
    return (sl == std::string_view::npos) ? std::string(base) : std::string(base.substr(0, sl + 1));
}

struct ImportMapJsonParser {
    std::string_view s;
    size_t pos = 0;

    void skip_ws() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
    }
    bool consume(char c) {
        skip_ws();
        if (pos < s.size() && s[pos] == c) { ++pos; return true; }
        return false;
    }
    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    bool parse_hex4(uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[pos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }
    bool parse_string(std::string& out) {
        skip_ws();
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) return false;
                char e = s[pos++];
                switch (e) {
                case '"': case '\\': case '/': out.push_back(e); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                        pos += 2;
                        uint32_t lo = 0;
                        if (parse_hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool skip_value(int depth = 0) {
        if (depth > 32) return false;
        skip_ws();
        if (pos >= s.size()) return false;
        char c = s[pos];
        if (c == '"') { std::string tmp; return parse_string(tmp); }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            while (pos < s.size()) {
                std::string k;
                if (!parse_string(k) || !consume(':') || !skip_value(depth + 1)) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
            return false;
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            while (pos < s.size()) {
                if (!skip_value(depth + 1)) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
            return false;
        }
        if (s.compare(pos, 4, "true") == 0) { pos += 4; return true; }
        if (s.compare(pos, 5, "false") == 0) { pos += 5; return true; }
        if (s.compare(pos, 4, "null") == 0) { pos += 4; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            if (s[pos] == '-') ++pos;
            while (pos < s.size() && ((s[pos] >= '0' && s[pos] <= '9') || s[pos] == '.' ||
                                      s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) ++pos;
            return true;
        }
        return false;
    }
    bool parse_specifier_map(const Url& doc_base, std::unordered_map<std::string, std::string>& dst) {
        if (!consume('{')) return false;
        if (consume('}')) return true;
        while (pos < s.size()) {
            std::string k;
            if (!parse_string(k) || !consume(':')) return false;
            skip_ws();
            if (pos < s.size() && s[pos] == '"') {
                std::string v;
                if (!parse_string(v)) return false;
                if (!k.empty()) {
                    std::string norm_k = k;
                    if (is_valid_esm_specifier(k)) {
                        Url ku = Url::resolve(doc_base, k);
                        if (ku.valid) norm_k = ku.str();
                    }
                    Url vu = Url::resolve(doc_base, v);
                    if (vu.valid) {
                        std::string vs = vu.str();
                        if (norm_k.back() != '/' || (!vs.empty() && vs.back() == '/')) {
                            dst[std::move(norm_k)] = std::move(vs);
                        }
                    }
                }
            } else {
                if (!skip_value(1)) return false;
            }
            if (consume('}')) return true;
            if (!consume(',')) return false;
        }
        return false;
    }
};

void parse_import_map_into(DomBridge* b, std::string_view json_text) {
    if (!b || json_text.empty()) return;
    Url doc_base = Url::parse(b->url);
    ImportMapJsonParser p{json_text, 0};
    if (!p.consume('{')) return;
    if (p.consume('}')) return;
    while (p.pos < p.s.size()) {
        std::string key;
        if (!p.parse_string(key) || !p.consume(':')) return;
        if (key == "imports") {
            if (!p.parse_specifier_map(doc_base, b->import_map.imports)) return;
        } else if (key == "scopes") {
            if (!p.consume('{')) return;
            if (!p.consume('}')) {
                while (p.pos < p.s.size()) {
                    std::string scope_key;
                    if (!p.parse_string(scope_key) || !p.consume(':')) return;
                    Url su = Url::resolve(doc_base, scope_key);
                    std::unordered_map<std::string, std::string> smap;
                    if (!p.parse_specifier_map(doc_base, smap)) return;
                    if (su.valid && !smap.empty()) {
                        std::string pref = su.str();
                        bool merged = false;
                        for (auto& sc : b->import_map.scopes) {
                            if (sc.prefix == pref) {
                                for (auto& kv : smap) sc.imports[kv.first] = std::move(kv.second);
                                merged = true;
                                break;
                            }
                        }
                        if (!merged) {
                            b->import_map.scopes.push_back({std::move(pref), std::move(smap)});
                        }
                    }
                    if (p.consume('}')) break;
                    if (!p.consume(',')) return;
                }
            }
        } else {
            if (!p.skip_value(1)) return;
        }
        if (p.consume('}')) break;
        if (!p.consume(',')) return;
    }
}

void refresh_import_maps(DomBridge* b) {
    if (!b || !b->doc || !b->doc->root) return;
    std::function<void(Node*)> walk = [&](Node* n) {
        if (!n) return;
        if (n->is_element() && n->tag == "script") {
            std::string t = ascii_lower(trim(n->attr("type")));
            if (t == "importmap") {
                if (n->id == 0) n->id = b->doc->next_id++;
                if (b->import_map.parsed_script_ids.insert(n->id).second) {
                    parse_import_map_into(b, n->text_content());
                }
            }
        }
        for (const auto& ch : n->children) walk(ch.get());
    };
    walk(b->doc->root.get());
}

bool match_import_map_entry(const std::unordered_map<std::string, std::string>& map,
                            std::string_view norm_spec, std::string& out_url) {
    auto exact = map.find(std::string(norm_spec));
    if (exact != map.end() && !exact->second.empty()) {
        out_url = exact->second;
        return true;
    }
    const std::string* best_key = nullptr;
    const std::string* best_val = nullptr;
    for (const auto& kv : map) {
        const std::string& k = kv.first;
        if (k.empty() || k.back() != '/' || kv.second.empty() || kv.second.back() != '/') continue;
        if (norm_spec.size() >= k.size() && norm_spec.compare(0, k.size(), k) == 0) {
            if (!best_key || k.size() > best_key->size()) {
                best_key = &k;
                best_val = &kv.second;
            }
        }
    }
    if (best_key && best_val) {
        std::string_view after = norm_spec.substr(best_key->size());
        Url res = Url::resolve(Url::parse(*best_val), after);
        if (res.valid) {
            std::string rs = res.str();
            if (rs.size() >= best_val->size() && rs.compare(0, best_val->size(), *best_val) == 0) {
                out_url = std::move(rs);
                return true;
            }
        }
    }
    return false;
}

bool resolve_esm_specifier(DomBridge* b, std::string_view spec, std::string_view base_url, std::string& out_url) {
    if (!b || spec.empty()) return false;
    refresh_import_maps(b);
    Url base = Url::parse(base_url.empty() ? std::string_view(b->url) : base_url);
    Url as_url;
    if (is_valid_esm_specifier(spec)) {
        as_url = Url::resolve(base, spec);
    }
    std::string norm_spec = as_url.valid ? as_url.str() : std::string(spec);
    std::string base_str = base.valid ? base.str() : std::string(base_url);

    // Check matching scopes longest prefix first (HTML5 §8.1.6.5)
    if (!b->import_map.scopes.empty()) {
        std::vector<const DomBridge::ImportMap::Scope*> matching;
        for (const auto& sc : b->import_map.scopes) {
            if (base_str == sc.prefix ||
                (!sc.prefix.empty() && sc.prefix.back() == '/' &&
                 base_str.size() >= sc.prefix.size() && base_str.compare(0, sc.prefix.size(), sc.prefix) == 0)) {
                matching.push_back(&sc);
            }
        }
        std::sort(matching.begin(), matching.end(), [](const auto* a, const auto* c) {
            return a->prefix.size() > c->prefix.size();
        });
        for (const auto* sc : matching) {
            if (match_import_map_entry(sc->imports, norm_spec, out_url)) return true;
        }
    }

    // Check top-level imports
    if (!b->import_map.imports.empty()) {
        if (match_import_map_entry(b->import_map.imports, norm_spec, out_url)) return true;
    }

    if (as_url.valid) {
        out_url = as_url.str();
        return true;
    }
    return false;
}

JSVal make_import_meta_obj(JSRuntime* rt, const std::string& resolved_url) {
    JSObject* meta = rt->newObject(0, rt->objProto);
    JSVal meta_v = fromPtr(TAG_OBJ, meta);
    GcFrame gf{rt->gcTop, &meta_v, 1};
    rt->gcTop = &gf;
    rt->setObjProp(meta, rt->internProp("url"), fromPtr(TAG_STR, rt->newString(resolved_url)));
    JSClosure* res_cl = rt->newClosure(nullptr, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        std::string base_str = r->toString(r->curNativeCl->upvals[0]->val);
        if (argc == 0) return fromPtr(TAG_STR, r->newString(base_str));
        std::string sp = r->toString(a[0]);
        if (auto* br = get_bridge(r)) {
            std::string mapped;
            if (resolve_esm_specifier(br, sp, base_str, mapped))
                return fromPtr(TAG_STR, r->newString(mapped));
        }
        Url resolved = Url::resolve(Url::parse(base_str), sp);
        return fromPtr(TAG_STR, r->newString(resolved.valid ? resolved.str() : sp));
    }, 1);
    res_cl->upvals[0] = rt->newUpval(fromPtr(TAG_STR, rt->newString(resolved_url)));
    rt->setObjProp(meta, rt->internProp("resolve"), fromPtr(TAG_FUNC, res_cl));
    rt->gcTop = gf.prev;
    return meta_v;
}

JSVal brwsr_esm_import_with_base(JSRuntime* rt, const std::string& base_override, std::string_view spec, JSVal* out_eval_ret);
JSVal brwsr_dyn_import_with_base(JSRuntime* rt, const std::string& base_override, JSVal spec_val);

[[gnu::noinline]] JSVal eval_wrapped_module(DomBridge* b, std::string_view src, const std::string& resolved_url,
                                            bool cache_in_map, JSVal* out_eval_ret) {
    JSRuntime* rt = b->rt;
    JSObject* exp_obj = rt->newObject(0, rt->objProto);
    JSObject* mod_obj = rt->newObject(0, rt->objProto);
    JSVal exp_v = fromPtr(TAG_OBJ, exp_obj);
    JSVal mod_v = fromPtr(TAG_OBJ, mod_obj);
    JSVal roots[6] = {exp_v, mod_v, JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 6};
    rt->gcTop = &gf;

    rt->setObjProp(exp_obj, rt->propEsModule, JS_TRUE);
    rt->setObjProp(mod_obj, rt->internProp("exports"), exp_v);
    rt->setObjProp(mod_obj, rt->internProp("filename"), fromPtr(TAG_STR, rt->newString(resolved_url)));
    rt->setObjProp(mod_obj, rt->internProp("id"), fromPtr(TAG_STR, rt->newString(resolved_url)));
    const bool in_iframe = (b->current_iframe_id != 0 && isTag(b->current_iframe_win, TAG_OBJ));
    std::string cache_key = in_iframe
        ? ("if:" + std::to_string(b->current_iframe_id) + "|" + resolved_url)
        : resolved_url;
    if (cache_in_map && b->module_cache) {
        rt->setObjProp(b->module_cache, rt->internProp(cache_key), mod_v);
    }

    roots[2] = make_import_meta_obj(rt, resolved_url);

    // Per-module static & dynamic import closures capturing resolved_url so deferred
    // dynamic import('./chunk.js') inside timers/callbacks/async functions always resolves
    // relative to this module's exact URL (HTML5 §8.1.6.5).
    JSClosure* mod_esm_cl = rt->newClosure(nullptr, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc == 0) r->throwTypeError("import requires a module specifier");
        std::string cap_url = r->toString(r->curNativeCl->upvals[0]->val);
        std::string sp = r->toString(a[0]);
        return brwsr_esm_import_with_base(r, cap_url, sp, nullptr);
    }, 1);
    mod_esm_cl->upvals[0] = rt->newUpval(fromPtr(TAG_STR, rt->newString(resolved_url)));
    roots[4] = fromPtr(TAG_FUNC, mod_esm_cl);

    JSClosure* mod_dyn_cl = rt->newClosure(nullptr, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        std::string cap_url = r->toString(r->curNativeCl->upvals[0]->val);
        return brwsr_dyn_import_with_base(r, cap_url, argc > 0 ? a[0] : JS_UNDEF);
    }, 1);
    mod_dyn_cl->upvals[0] = rt->newUpval(fromPtr(TAG_STR, rt->newString(resolved_url)));
    roots[5] = fromPtr(TAG_FUNC, mod_dyn_cl);

    std::string prev_url = b->current_module_url;
    std::string prev_parse_file = rt->currentParseFile;
    b->current_module_url = resolved_url;
    rt->currentParseFile = resolved_url;

    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        bool is_tla = false;
        if (src.find("await") != std::string_view::npos) {
            Parser probe(src, rt);
            Ast* probe_prog = probe.parseProgram();
            is_tla = Compiler::hasTopLevelAwait(probe_prog);
        }
        static constexpr std::string_view kWrapAsync =
            "(async function(exports, require, module, __filename, __dirname, __import_meta, __rv_esm_import, __rv_dyn_import) {\n";
        static constexpr std::string_view kWrapSync =
            "(function(exports, require, module, __filename, __dirname, __import_meta, __rv_esm_import, __rv_dyn_import) {\n";
        static constexpr std::string_view kWrapIframeAsync =
            "(async function(exports, require, module, __filename, __dirname, __import_meta, __rv_esm_import, __rv_dyn_import, window, self, globalThis, document, location, parent, top, frameElement, history, performance, requestAnimationFrame, cancelAnimationFrame, addEventListener, removeEventListener, dispatchEvent, postMessage) {\n";
        static constexpr std::string_view kWrapIframeSync =
            "(function(exports, require, module, __filename, __dirname, __import_meta, __rv_esm_import, __rv_dyn_import, window, self, globalThis, document, location, parent, top, frameElement, history, performance, requestAnimationFrame, cancelAnimationFrame, addEventListener, removeEventListener, dispatchEvent, postMessage) {\n";
        const std::string_view prefix = in_iframe
            ? (is_tla ? kWrapIframeAsync : kWrapIframeSync)
            : (is_tla ? kWrapAsync : kWrapSync);
        std::string wrapped;
        wrapped.reserve(prefix.size() + src.size() + 4);
        wrapped.append(prefix);
        wrapped.append(src);
        wrapped.append("\n})");

        Parser parser(wrapped, rt);
        Ast* prog = parser.parseProgram();
        const bool has_import_kw = (src.find("import") != std::string_view::npos);
        if (has_import_kw) rewrite_dyn_imports(parser);

        // Batch-prefetch static ESM dependency URLs in parallel before module evaluation
        if (b->module_batch_prefetcher && *b->module_batch_prefetcher &&
            (has_import_kw || src.find("export") != std::string_view::npos)) {
            std::vector<std::string> dep_urls;
            std::unordered_set<std::string> seen_urls;
            const Ast* body_blk = nullptr;
            if (prog && prog->kind == AstKind::Block && !prog->list.empty()) {
                const Ast* st0 = prog->list[0];
                if (st0 && st0->kind == AstKind::ExprStmt) st0 = st0->a;
                if (st0 && st0->kind == AstKind::Func && st0->a && st0->a->kind == AstKind::Block)
                    body_blk = st0->a;
            }
            auto collect_spec = [&](const Ast* node) {
                if (!node) return;
                if (node->kind == AstKind::Import ||
                    (node->kind == AstKind::Export && !node->str.empty())) {
                    std::string dep_url;
                    if (!node->str.empty() && resolve_esm_specifier(b, node->str, resolved_url, dep_url)) {
                        if (b->module_cache) {
                            std::string dk = in_iframe
                                ? ("if:" + std::to_string(b->current_iframe_id) + "|" + dep_url)
                                : dep_url;
                            JSVal cached = rt->getObjProp(b->module_cache, rt->internProp(dk));
                            if (isTag(cached, TAG_OBJ)) return;
                        }
                        if (seen_urls.insert(dep_url).second) dep_urls.push_back(std::move(dep_url));
                    }
                }
            };
            if (body_blk) {
                for (const Ast* st : body_blk->list) collect_spec(st);
            } else {
                for (const Ast& node : parser.pool) collect_spec(&node);
            }
            if (!dep_urls.empty()) {
                const double t0 = vmNowMs();
                (*b->module_batch_prefetcher)(dep_urls);
                const double dt = vmNowMs() - t0;
                if (rt->execDeadlineMs > 0.0 && dt > 5.0) rt->execDeadlineMs += dt;
            }
        }

        Compiler comp(*rt);
        JSProto* p = comp.compileProgram(prog, true);
        rt->currentParseFile = prev_parse_file;
        JSClosure* cl = rt->newClosure(p);
        JSVal fn = rt->runFunc(cl, rt->globalThisVal, nullptr, 0);
        roots[3] = fn;

        std::string mod_dir = url_dir_part(resolved_url);
        JSVal eval_ret = JS_UNDEF;
        if (in_iframe) {
            JSVal iwin = b->current_iframe_win;
            JSVal args[24] = {
                roots[0],
                rt->requireVal,
                roots[1],
                fromPtr(TAG_STR, rt->newString(resolved_url)),
                fromPtr(TAG_STR, rt->newString(mod_dir)),
                roots[2],
                roots[4],
                roots[5],
                iwin,
                iwin,
                iwin,
                rt->getProp(iwin, rt->internProp("document")),
                rt->getProp(iwin, rt->internProp("location")),
                rt->globalThisVal,
                rt->globalThisVal,
                b->current_iframe_el,
                rt->getProp(iwin, rt->internProp("history")),
                rt->getProp(iwin, rt->internProp("performance")),
                rt->getProp(iwin, rt->internProp("requestAnimationFrame")),
                rt->getProp(iwin, rt->internProp("cancelAnimationFrame")),
                rt->getProp(iwin, rt->internProp("addEventListener")),
                rt->getProp(iwin, rt->internProp("removeEventListener")),
                rt->getProp(iwin, rt->internProp("dispatchEvent")),
                rt->getProp(iwin, rt->internProp("postMessage")),
            };
            GcFrame gf_args{rt->gcTop, args, 24};
            rt->gcTop = &gf_args;
            eval_ret = rt->call(fn, roots[0], args, 24);
            rt->gcTop = gf_args.prev;
        } else {
            JSVal args[8] = {
                roots[0],
                rt->requireVal,
                roots[1],
                fromPtr(TAG_STR, rt->newString(resolved_url)),
                fromPtr(TAG_STR, rt->newString(mod_dir)),
                roots[2],
                roots[4],
                roots[5],
            };
            eval_ret = rt->call(fn, roots[0], args, 8);
        }
        rt->errTop = ef.prev;
        b->current_module_url = prev_url;
        if (out_eval_ret) *out_eval_ret = eval_ret;
        JSVal exports_val = rt->getObjProp(asPtr<JSObject>(roots[1]), rt->internProp("exports"));
        rt->gcTop = gf.prev;
        return exports_val;
    } else {
        rt->errTop = ef.prev;
        b->current_module_url = prev_url;
        rt->currentParseFile = prev_parse_file;
        roots[3] = rt->thrownVal;
        if (cache_in_map && b->module_cache && isTag(roots[1], TAG_OBJ)) {
            JSObject* mobj = asPtr<JSObject>(roots[1]);
            rt->setObjProp(mobj, rt->internProp("__rv_failed"), JS_TRUE);
            rt->setObjProp(mobj, rt->internProp("__rv_eval_error"), roots[3]);
        }
        JSVal err = roots[3];
        rt->gcTop = gf.prev;
        rt->throwVal(err);
    }
}

JSVal brwsr_esm_import_with_base(JSRuntime* rt, const std::string& base_override, std::string_view spec, JSVal* out_eval_ret) {
    DomBridge* b = get_bridge(rt);
    std::string base_url = !base_override.empty() ? base_override
        : (!b ? std::string{} : (b->current_module_url.empty() ? b->url : b->current_module_url));
    std::string resolved_url;
    if (!b || !b->module_cache || !resolve_esm_specifier(b, spec, base_url, resolved_url)) {
        rt->throwVal(rt->newErrorObj("Error", "Cannot find module '" + std::string(spec) + "'"));
    }

    std::string cache_key = (b->current_iframe_id != 0 && isTag(b->current_iframe_win, TAG_OBJ))
        ? ("if:" + std::to_string(b->current_iframe_id) + "|" + resolved_url)
        : resolved_url;
    u32 cache_pid = rt->internProp(cache_key);
    JSVal cached = rt->getObjProp(b->module_cache, cache_pid);
    if (isTag(cached, TAG_OBJ)) {
        JSObject* cobj = asPtr<JSObject>(cached);
        if (rt->getObjProp(cobj, rt->internProp("__rv_failed")) == JS_TRUE) {
            rt->throwVal(rt->getObjProp(cobj, rt->internProp("__rv_eval_error")));
        }
        if (out_eval_ret) *out_eval_ret = JS_UNDEF;
        return rt->getObjProp(cobj, rt->internProp("exports"));
    }

    std::string src;
    if (b->module_load_count >= kMaxLoadedModules ||
        !b->module_fetcher || !(*b->module_fetcher) ||
        !(*b->module_fetcher)(resolved_url, src)) {
        rt->throwVal(rt->newErrorObj("Error", "Cannot find module '" + std::string(spec) + "'"));
    }
    ++b->module_load_count;

    return eval_wrapped_module(b, src, resolved_url, true, out_eval_ret);
}

JSVal wrap_module_namespace(JSRuntime* rt, JSVal m) {
    if (isTag(m, TAG_OBJ)) {
        JSObject* mo = asPtr<JSObject>(m);
        if (rt->getObjProp(mo, rt->propEsModule) == JS_TRUE) {
            if (!rt->objHasOwn(mo, rt->propSymToStringTag))
                rt->setObjProp(mo, rt->propSymToStringTag, fromPtr(TAG_STR, rt->newString("Module", true)));
            return m;
        }
        if (!rt->objHasOwn(mo, rt->propDefault)) {
            JSObject* ns = rt->newObject(0, nullptr);
            JSVal nsv = fromPtr(TAG_OBJ, ns);
            JSVal r2[2] = {m, nsv};
            GcFrame gf{rt->gcTop, r2, 2};
            rt->gcTop = &gf;
            for (u32 pid : rt->objOwnKeys(mo)) {
                JSVal mv = JS_UNDEF;
                if (rt->propIsSym[pid] != 2 && rt->isPropEnumerable(mo, pid) && rt->objGetOwn(mo, pid, mv))
                    rt->setObjProp(ns, pid, mv);
            }
            rt->setObjProp(ns, rt->propDefault, m);
            rt->setObjProp(ns, rt->propSymToStringTag, fromPtr(TAG_STR, rt->newString("Module", true)));
            rt->gcTop = gf.prev;
            return nsv;
        }
    }
    return m;
}

JSVal brwsr_dyn_import_with_base(JSRuntime* rt, const std::string& base_override, JSVal spec_val) {
    JSObject* p = rt->newPromise();
    JSVal roots[3] = {fromPtr(TAG_OBJ, p), spec_val, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 3};
    rt->gcTop = &gf;
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        std::string spec = rt->toString(roots[1]);
        JSVal eval_ret = JS_UNDEF;
        JSVal exp = brwsr_esm_import_with_base(rt, base_override, spec, &eval_ret);
        roots[2] = exp;
        rt->errTop = ef.prev;
        if (isTag(eval_ret, TAG_OBJ) && asNative<JSPromise, NK_PROMISE>(asPtr<JSObject>(eval_ret))) {
            JSClosure* fin_cl = rt->newClosure(nullptr, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
                return wrap_module_namespace(r, r->curNativeCl->upvals[0]->val);
            }, 1);
            fin_cl->upvals[0] = rt->newUpval(roots[2]);
            JSVal chained = rt->promiseThen(asPtr<JSObject>(eval_ret), fromPtr(TAG_FUNC, fin_cl), JS_UNDEF);
            rt->resolvePromise(p, chained);
        } else {
            rt->resolvePromise(p, wrap_module_namespace(rt, roots[2]));
        }
    } else {
        rt->errTop = ef.prev;
        rt->rejectPromise(p, rt->thrownVal);
    }
    rt->gcTop = gf.prev;
    return roots[0];
}

JSVal brwsr_esm_import(JSRuntime* rt, JSVal, const JSVal* a, u32 argc) {
    if (argc == 0) rt->throwTypeError("import requires a module specifier");
    std::string spec = rt->toString(a[0]);
    return brwsr_esm_import_with_base(rt, std::string{}, spec, nullptr);
}

JSVal brwsr_dyn_import(JSRuntime* rt, JSVal, const JSVal* a, u32 argc) {
    return brwsr_dyn_import_with_base(rt, std::string{}, argc > 0 ? a[0] : JS_UNDEF);
}

static std::string collect_inner_text(const Node* root) {
    if (!root) return {};
    if (root->is_text()) return root->text;
    auto is_non_rendered_tag = [](std::string_view tag) -> bool {
        return tag == "script" || tag == "style" || tag == "noscript" || tag == "template" ||
               tag == "head" || tag == "title" || tag == "meta" || tag == "link" || tag == "base" ||
               tag == "iframe" || tag == "noembed" || tag == "noframes";
    };
    auto is_block_tag = [](std::string_view tag) -> bool {
        return tag == "div" || tag == "p" || tag == "li" || tag == "tr" || tag == "blockquote" ||
               tag == "pre" || tag == "section" || tag == "article" || tag == "header" || tag == "footer" ||
               tag == "nav" || tag == "main" || tag == "aside" || tag == "hr" || tag == "dt" || tag == "dd" ||
               tag == "figcaption" || tag == "address" || tag == "table" || tag == "ul" || tag == "ol" ||
               tag == "dl" || tag == "form" || tag == "fieldset" ||
               (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6');
    };
    auto has_display_none = [](const Node* el) -> bool {
        if (!el->has_attr("style")) return false;
        std::string dv = get_inline_style_prop(el, "display");
        if (dv.empty()) return false;
        size_t b = 0, e = dv.size();
        while (b < e && (dv[b] == ' ' || dv[b] == '\t' || dv[b] == '\r' || dv[b] == '\n')) ++b;
        while (e > b && (dv[e - 1] == ' ' || dv[e - 1] == '\t' || dv[e - 1] == '\r' || dv[e - 1] == '\n')) --e;
        std::string low;
        low.reserve(e - b);
        for (size_t i = b; i < e; ++i) {
            char c = dv[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
            low.push_back(c);
        }
        if (low == "none") return true;
        if (low.size() > 4 && low.compare(0, 4, "none") == 0 &&
            (low[4] == ' ' || low[4] == '\t' || low[4] == '!')) return true;
        return false;
    };
    std::string out;
    auto push_break = [&]() {
        while (!out.empty() && out.back() == ' ') out.pop_back();
        if (!out.empty() && out.back() != '\n') out.push_back('\n');
    };
    auto walk = [&](auto&& self, const Node* node, bool in_pre) -> void {
        for (const auto& ch_ptr : node->children) {
            const Node* ch = ch_ptr.get();
            if (!ch) continue;
            if (ch->is_text()) {
                if (in_pre) {
                    out.append(ch->text);
                } else {
                    for (char c : ch->text) {
                        bool ws = (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f');
                        if (ws) {
                            if (!out.empty() && out.back() != ' ' && out.back() != '\n')
                                out.push_back(' ');
                        } else {
                            out.push_back(c);
                        }
                    }
                }
                continue;
            }
            if (!ch->is_element()) continue;
            if (is_non_rendered_tag(ch->tag) || ch->has_attr("hidden") || has_display_none(ch))
                continue;
            if (ch->tag == "br") {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                out.push_back('\n');
                continue;
            }
            bool blk = is_block_tag(ch->tag);
            if (blk) push_break();
            size_t before = out.size();
            self(self, ch, in_pre || ch->tag == "pre");
            if (blk && out.size() > before) push_break();
        }
    };
    bool root_pre = (root->is_element() && root->tag == "pre");
    walk(walk, root, root_pre);
    if (!root_pre) {
        while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
        size_t start = 0;
        while (start < out.size() && (out[start] == ' ' || out[start] == '\n')) ++start;
        if (start > 0) out.erase(0, start);
    }
    return out;
}

static std::string resolve_doc_url(DomBridge* br, std::string_view raw) {
    if (raw.empty()) return {};
    // Preserve non-hierarchical / opaque schemes (blob:, data:, javascript:, mailto:, tel:, about:) verbatim
    size_t colon = raw.find(':');
    if (colon != std::string_view::npos && colon > 0) {
        bool valid_scheme = (raw[0] >= 'a' && raw[0] <= 'z') || (raw[0] >= 'A' && raw[0] <= 'Z');
        for (size_t i = 1; valid_scheme && i < colon; ++i) {
            char c = raw[i];
            valid_scheme = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
        }
        if (valid_scheme) {
            Url parsed = Url::parse(raw);
            return parsed.valid ? parsed.str() : std::string(raw);
        }
    }
    if (!br) return std::string(raw);
    Url base = Url::parse(br->url);
    if (br->doc && br->doc->root) {
        if (Node* base_el = query_selector(br->doc->root.get(), "base[href]")) {
            std::string_view bh = base_el->attr("href");
            if (!bh.empty()) {
                Url bu = Url::resolve(base, bh);
                if (bu.valid) base = std::move(bu);
            }
        }
    }
    if (!base.valid) return std::string(raw);
    Url resolved = Url::resolve(base, raw);
    return resolved.valid ? resolved.str() : std::string(raw);
}

void install_native_dom_prototypes(DomBridge* b, JSObject* node_proto, JSObject* el_proto, JSObject* html_proto) {
    JSRuntime* rt = b->rt;
    auto def_acc = [&](JSObject* obj, const char* name, JSNativeFn get_fn, JSNativeFn set_fn) {
        u32 pid = rt->internProp(name);
        if (get_fn) rt->defineAccessor(obj, pid, make_native_fn(rt, get_fn, name), false);
        if (set_fn) rt->defineAccessor(obj, pid, make_native_fn(rt, set_fn, name), true);
    };

    // Element.prototype accessors
    auto check_svg = [](const Node* n) -> bool {
        for (const Node* p = n; p; p = p->parent)
            if (p->is_element() && p->tag == "svg") return true;
        return false;
    };
    (void)check_svg;
    def_acc(el_proto, "tagName",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!is_real_element(n)) return JS_UNDEF;
            for (const Node* p = n; p; p = p->parent)
                if (p->is_element() && p->tag == "svg") return fromPtr(TAG_STR, r->newString(n->tag));
            std::string up = n->tag;
            for (char& c : up) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
            return fromPtr(TAG_STR, r->newString(up));
        }, nullptr);

    def_acc(el_proto, "localName",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!is_real_element(n)) return JS_UNDEF;
            return fromPtr(TAG_STR, r->newString(n->tag));
        }, nullptr);

    // Node.prototype accessors
    def_acc(node_proto, "nodeName",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->emptyStr);
            if (is_fragment(n)) return fromPtr(TAG_STR, r->newString("#document-fragment"));
            switch (n->type) {
            case NodeType::Text: return fromPtr(TAG_STR, r->newString("#text"));
            case NodeType::Comment: return fromPtr(TAG_STR, r->newString("#comment"));
            case NodeType::Document: return fromPtr(TAG_STR, r->newString("#document"));
            case NodeType::Element: {
                for (const Node* p = n; p; p = p->parent)
                    if (p->is_element() && p->tag == "svg") return fromPtr(TAG_STR, r->newString(n->tag));
                std::string up = n->tag;
                for (char& c : up) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
                return fromPtr(TAG_STR, r->newString(up));
            }
            }
            return fromPtr(TAG_STR, r->emptyStr);
        }, nullptr);

    def_acc(node_proto, "nodeType",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromNum(1.0);
            if (is_fragment(n)) return fromNum(11.0);
            switch (n->type) {
            case NodeType::Element: return fromNum(1.0);
            case NodeType::Text: return fromNum(3.0);
            case NodeType::Comment: return fromNum(8.0);
            case NodeType::Document: return fromNum(9.0);
            }
            return fromNum(1.0);
        }, nullptr);

    auto get_node_val = [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (!n || (n->type != NodeType::Text && n->type != NodeType::Comment)) return JS_NULL;
        return fromPtr(TAG_STR, r->newString(n->text));
    };
    auto set_node_val = [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (n && argc > 0 && (n->type == NodeType::Text || n->type == NodeType::Comment)) {
            std::string old_txt = n->text;
            n->text = (a[0] == JS_NULL) ? std::string{} : r->toString(a[0]);
            if (auto* br = get_bridge(r)) {
                mark_dom_mutated(br->doc, n, old_txt.empty() != n->text.empty(), true);
                if (mo_matches_mutation(br, n, 4)) {
                    JSVal fn = get_mo_callback(r, br);
                    if (isTag(fn, TAG_FUNC)) {
                        JSVal args[6] = {
                            fromPtr(TAG_STR, r->newString("characterData")),
                            th, JS_NULL,
                            fromPtr(TAG_STR, r->newString(old_txt)),
                            JS_NULL, JS_NULL
                        };
                        GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                        r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                        r->gcTop = gf.prev;
                    }
                }
            }
        }
        return JS_UNDEF;
    };
    def_acc(node_proto, "nodeValue", get_node_val, set_node_val);
    def_acc(node_proto, "data", get_node_val, set_node_val);

    // Lazy cached style / classList / dataset accessors (CSSOM / HTMLOrSVGElement)
    def_acc(el_proto, "style",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            if (!br || !isTag(th, TAG_OBJ)) return JS_UNDEF;
            JSObject* o = asPtr<JSObject>(th);
            JSVal cached = r->getObjProp(o, br->pid_style);
            if (cached != JS_UNDEF) return cached;
            JSVal nid_v = r->getObjProp(o, br->pid_nid);
            if (!isNum(nid_v)) return JS_UNDEF;
            JSVal sp = make_style_proxy(br, static_cast<uint32_t>(asNum(nid_v)));
            r->setObjProp(o, br->pid_style, sp);
            return sp;
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                std::string val = r->toString(a[0]);
                if (n->attr("style") != val) {
                    n->set_attr("style", val);
                    if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, true, true);
                }
            }
            return JS_UNDEF;
        });

    def_acc(el_proto, "classList",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            if (!br || !isTag(th, TAG_OBJ)) return JS_UNDEF;
            JSObject* o = asPtr<JSObject>(th);
            JSVal cached = r->getObjProp(o, br->pid_classList);
            if (cached != JS_UNDEF) return cached;
            JSVal nid_v = r->getObjProp(o, br->pid_nid);
            if (!isNum(nid_v)) return JS_UNDEF;
            JSVal cl = make_classlist_obj(br, static_cast<uint32_t>(asNum(nid_v)));
            r->setObjProp(o, br->pid_classList, cl);
            return cl;
        }, nullptr);

    def_acc(el_proto, "namespaceURI",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            if (isTag(th, TAG_OBJ)) {
                JSVal ns = r->getObjProp(asPtr<JSObject>(th), r->internProp("__brwsr_ns"));
                if (isTag(ns, TAG_STR)) return ns;
            }
            Node* n = unwrap_node(r, th);
            if (!n) return JS_NULL;
            if (n->is_element()) {
                if (n->tag == "svg") return fromPtr(TAG_STR, r->newString("http://www.w3.org/2000/svg"));
                for (const Node* p = n->parent; p; p = p->parent) {
                    if (p->is_element() && p->tag == "svg")
                        return fromPtr(TAG_STR, r->newString("http://www.w3.org/2000/svg"));
                }
                return fromPtr(TAG_STR, r->newString("http://www.w3.org/1999/xhtml"));
            }
            return JS_NULL;
        }, nullptr);

    def_acc(el_proto, "dataset",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            if (!br || !isTag(th, TAG_OBJ)) return JS_UNDEF;
            JSObject* o = asPtr<JSObject>(th);
            JSVal cached = r->getObjProp(o, br->pid_dataset);
            if (cached != JS_UNDEF) return cached;
            JSVal nid_v = r->getObjProp(o, br->pid_nid);
            if (!isNum(nid_v)) return JS_UNDEF;
            JSVal ds = make_dataset_proxy(br, static_cast<uint32_t>(asNum(nid_v)));
            r->setObjProp(o, br->pid_dataset, ds);
            return ds;
        }, nullptr);

    def_acc(el_proto, "id",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->id_attr()) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                bool had = n->has_attr("id");
                std::string old_v = had ? std::string(n->attr("id")) : std::string();
                std::string new_v = r->toString(a[0]);
                n->set_attr("id", new_v);
                if (auto* br = get_bridge(r)) {
                    mark_dom_mutated(br->doc, n, true, true);
                    notify_ce_attr_changed(br, r, th, n, "id", had, old_v, true, new_v);
                }
            }
            return JS_UNDEF;
        });

    def_acc(el_proto, "className",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->attr("class")) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                bool had = n->has_attr("class");
                std::string old_v = had ? std::string(n->attr("class")) : std::string();
                std::string new_v = r->toString(a[0]);
                n->set_attr("class", new_v);
                if (auto* br = get_bridge(r)) {
                    mark_dom_mutated(br->doc, n, true, true);
                    notify_ce_attr_changed(br, r, th, n, "class", had, old_v, true, new_v);
                }
            }
            return JS_UNDEF;
        });

    def_acc(node_proto, "textContent",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->text_content()) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                auto* br = get_bridge(r);
                if (n->type == NodeType::Text || n->type == NodeType::Comment) {
                    std::string old_txt = n->text;
                    n->text = (a[0] == JS_NULL) ? std::string{} : r->toString(a[0]);
                    if (br) {
                        mark_dom_mutated(br->doc, n, old_txt.empty() != n->text.empty(), true);
                        if (mo_matches_mutation(br, n, 4)) {
                            JSVal fn = get_mo_callback(r, br);
                            if (isTag(fn, TAG_FUNC)) {
                                JSVal args[6] = {
                                    fromPtr(TAG_STR, r->newString("characterData")),
                                    th, JS_NULL,
                                    fromPtr(TAG_STR, r->newString(old_txt)),
                                    JS_NULL, JS_NULL
                                };
                                GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                                r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                                r->gcTop = gf.prev;
                            }
                        }
                    }
                    return JS_UNDEF;
                }
                Node* enc_sr = find_enclosing_shadow_root(n);
                bool had_slot = enc_sr && subtree_has_slot(n);
                std::vector<Node*> old_ce;
                detach_and_collect_ce_children(br, n, old_ce);
                untrack_children(br, n);
                n->set_text_content(a[0] == JS_NULL ? std::string{} : r->toString(a[0]));
                if (br) mark_dom_mutated(br->doc, n, true, true);
                notify_ce_disconnect_list(br, r, old_ce);
                if (n->shadow_root) notify_slot_change(br, r, n->shadow_root.get());
                if (had_slot) notify_slot_change(br, r, enc_sr);
            }
            return JS_UNDEF;
        });

    def_acc(html_proto, "innerText",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(collect_inner_text(n)) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                auto* br = get_bridge(r);
                if (n->type == NodeType::Text || n->type == NodeType::Comment) {
                    std::string old_txt = n->text;
                    n->text = (a[0] == JS_NULL) ? std::string{} : r->toString(a[0]);
                    if (br) {
                        mark_dom_mutated(br->doc, n, old_txt.empty() != n->text.empty(), true);
                        if (mo_matches_mutation(br, n, 4)) {
                            JSVal fn = get_mo_callback(r, br);
                            if (isTag(fn, TAG_FUNC)) {
                                JSVal args[6] = {
                                    fromPtr(TAG_STR, r->newString("characterData")),
                                    th, JS_NULL,
                                    fromPtr(TAG_STR, r->newString(old_txt)),
                                    JS_NULL, JS_NULL
                                };
                                GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                                r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                                r->gcTop = gf.prev;
                            }
                        }
                    }
                    return JS_UNDEF;
                }
                Node* enc_sr = find_enclosing_shadow_root(n);
                bool had_slot = enc_sr && subtree_has_slot(n);
                std::vector<Node*> old_ce;
                detach_and_collect_ce_children(br, n, old_ce);
                untrack_children(br, n);
                n->set_text_content(a[0] == JS_NULL ? std::string{} : r->toString(a[0]));
                if (br) mark_dom_mutated(br->doc, n, true, true);
                notify_ce_disconnect_list(br, r, old_ce);
                if (n->shadow_root) notify_slot_change(br, r, n->shadow_root.get());
                if (had_slot) notify_slot_change(br, r, enc_sr);
            }
            return JS_UNDEF;
        });

    def_acc(el_proto, "innerHTML",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->emptyStr);
            if (n->is_element() && n->tag == "template" && n->template_content) n = n->template_content.get();
            return fromPtr(TAG_STR, r->newString(serialize_inner_html(n)));
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            auto* br = get_bridge(r);
            if (Node* n = unwrap_node(r, th); n && br && br->doc && argc > 0) {
                bool is_template = (n->is_element() && n->tag == "template");
                if (is_template) {
                    if (!n->template_content) n->template_content = br->doc->create_element("#document-fragment");
                    n = n->template_content.get();
                }
                Node* enc_sr = is_template ? nullptr : find_enclosing_shadow_root(n);
                bool had_slot = enc_sr && subtree_has_slot(n);
                bool was_connected = !is_template && is_connected_node(br->doc->root.get(), n);
                std::vector<Node*> old_ce;
                if (was_connected) detach_and_collect_ce_children(br, n, old_ce);
                untrack_children(br, n);
                parse_html_fragment(*br->doc, n, r->toString(a[0]));
                notify_ce_disconnect_list(br, r, old_ce);
                if (!is_template && br->has_custom_elements) {
                    std::vector<Node*> new_ce;
                    for (const auto& ch : n->children) {
                        if (subtree_has_custom_tag(ch.get(), br->doc)) new_ce.push_back(ch.get());
                    }
                    notify_ce_upgrade_list(br, r, new_ce, was_connected);
                }
                if (!is_template && n->shadow_root) notify_slot_change(br, r, n->shadow_root.get());
                if (enc_sr && (had_slot || subtree_has_slot(n))) notify_slot_change(br, r, enc_sr);
            }
            return JS_UNDEF;
        });

    def_acc(html_proto, "content",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            Node* n = unwrap_node(r, th);
            if (!br || !br->doc || !n || !n->is_element()) return JS_UNDEF;
            if (n->tag == "template") {
                if (!n->template_content) {
                    n->template_content = br->doc->create_element("#document-fragment");
                    for (auto& ch : n->children) {
                        n->template_content->append_child(std::move(ch));
                    }
                    n->children.clear();
                }
                return wrap_node(br, n->template_content.get());
            }
            // HTML §4.2.5: HTMLMetaElement.content reflects the "content" attribute
            return fromPtr(TAG_STR, r->newString(n->attr("content")));
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n || !n->is_element() || n->tag == "template" || argc == 0) return JS_UNDEF;
            bool had = n->has_attr("content");
            std::string old_v = had ? std::string(n->attr("content")) : std::string();
            std::string new_v = r->toString(a[0]);
            n->set_attr("content", new_v);
            if (auto* br = get_bridge(r)) {
                mark_dom_mutated(br->doc, n, false, false);
                notify_ce_attr_changed(br, r, th, n, "content", had, old_v, true, new_v);
            }
            return JS_UNDEF;
        });

    def_acc(el_proto, "outerHTML",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->emptyStr);
            std::string out;
            serialize_html_node(n, out, false);
            return fromPtr(TAG_STR, r->newString(out));
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            auto* br = get_bridge(r);
            Node* n = unwrap_node(r, th);
            if (!n || !n->parent || !br || !br->doc || argc == 0) return JS_UNDEF;
            Node* parent = n->parent;
            Node* enc_sr = find_enclosing_shadow_root(parent);
            bool slot_touched = enc_sr && subtree_has_slot(n);
            bool was_connected = is_connected_node(br->doc->root.get(), n);
            bool old_has_ce = br->has_custom_elements && was_connected && subtree_has_custom_tag(n, br->doc);
            auto tmp = br->doc->create_element("#document-fragment");
            parse_html_fragment(*br->doc, tmp.get(), r->toString(a[0]));
            if (enc_sr && !slot_touched && subtree_has_slot(tmp.get())) slot_touched = true;
            size_t pos = 0;
            bool found = false;
            for (size_t i = 0; i < parent->children.size(); ++i) {
                if (parent->children[i].get() == n) { pos = i; found = true; break; }
            }
            if (!found) return JS_UNDEF;
            std::vector<Node*> new_ce;
            if (br->has_custom_elements) {
                for (const auto& ch : tmp->children) {
                    if (subtree_has_custom_tag(ch.get(), br->doc)) new_ce.push_back(ch.get());
                }
            }
            parent->insert_children_before(pos, std::move(tmp->children));
            tmp->children.clear();
            if (auto owned = parent->remove_child(n)) {
                uint32_t nid = owned->id;
                br->detached_nodes[nid] = std::move(owned);
            }
            mark_dom_mutated(br->doc, parent, true, true);
            if (old_has_ce) notify_ce_disconnect(br, r, wrap_node(br, n));
            notify_ce_upgrade_list(br, r, new_ce, was_connected);
            if (parent->shadow_root) notify_slot_change(br, r, parent->shadow_root.get());
            if (slot_touched) notify_slot_change(br, r, enc_sr);
            return JS_UNDEF;
        });

    // Reflected string attributes commonly accessed on DOM elements
#define DEF_STR_ATTR(OBJ, PROP, ATTR)                                                                  \
    def_acc(OBJ, PROP,                                                                                 \
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {                                       \
            Node* n = unwrap_node(r, th);                                                              \
            return fromPtr(TAG_STR, n ? r->newString(n->attr(ATTR)) : r->emptyStr);                    \
        },                                                                                             \
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {                                \
            if (Node* n = unwrap_node(r, th); n && argc > 0) {                                         \
                bool had = n->has_attr(ATTR);                                                          \
                std::string old_v = had ? std::string(n->attr(ATTR)) : std::string();                  \
                std::string new_v = r->toString(a[0]);                                                 \
                n->set_attr(ATTR, new_v);                                                              \
                if (auto* br = get_bridge(r)) {                                                        \
                    mark_dom_mutated(br->doc, n, true, true);                                          \
                    notify_ce_attr_changed(br, r, th, n, ATTR, had, old_v, true, new_v);               \
                    notify_attr_slot_change(br, r, n, ATTR, !had || old_v != new_v);                   \
                }                                                                                      \
            }                                                                                          \
            return JS_UNDEF;                                                                           \
        })

    def_acc(html_proto, "value",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->newString(""));
            if (n->tag == "input" || n->tag == "textarea" || n->tag == "select")
                return fromPtr(TAG_STR, r->newString(n->get_control_value()));
            return fromPtr(TAG_STR, r->newString(n->attr("value")));
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                std::string s = r->toString(a[0]);
                if (n->tag == "input" || n->tag == "textarea" || n->tag == "select") {
                    n->set_control_value(s);
                } else {
                    n->set_attr("value", s);
                }
                if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, true, true);
            }
            return JS_UNDEF;
        });

    def_acc(html_proto, "defaultValue",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->newString(""));
            if (n->tag == "textarea") return fromPtr(TAG_STR, r->newString(n->text_content()));
            return fromPtr(TAG_STR, r->newString(n->attr("value")));
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                std::string s = r->toString(a[0]);
                if (n->tag == "textarea") n->set_text_content(s);
                else n->set_attr("value", s);
                if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, true, true);
            }
            return JS_UNDEF;
        });

    def_acc(html_proto, "selectionStart",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return n ? fromNum(static_cast<double>(n->caret_pos)) : fromNum(0.0);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                size_t len = n->get_control_value().size();
                double v = toNumber(a[0]);
                n->caret_pos = (v <= 0.0) ? 0 : std::min(len, static_cast<size_t>(v));
                if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, false, false);
            }
            return JS_UNDEF;
        });

    def_acc(html_proto, "selectionEnd",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return n ? fromNum(static_cast<double>(n->caret_pos)) : fromNum(0.0);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                size_t len = n->get_control_value().size();
                double v = toNumber(a[0]);
                n->caret_pos = (v <= 0.0) ? 0 : std::min(len, static_cast<size_t>(v));
                if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, false, false);
            }
            return JS_UNDEF;
        });

    rt->setObjProp(html_proto, rt->internProp("setSelectionRange"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        if (Node* n = unwrap_node(r, th); n && argc > 0) {
            size_t len = n->get_control_value().size();
            double v = toNumber(a[0]);
            n->caret_pos = (v <= 0.0) ? 0 : std::min(len, static_cast<size_t>(v));
            if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, false, false);
        }
        return JS_UNDEF;
    }, "setSelectionRange"));

    def_acc(html_proto, "form",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            Node* n = unwrap_node(r, th);
            if (!br || !n) return JS_NULL;
            for (Node* p = n->parent; p; p = p->parent) {
                if (p->is_element() && p->tag == "form") return wrap_node(br, p);
            }
            return JS_NULL;
        }, nullptr);

#define DEF_URL_ATTR(OBJ, PROP, ATTR)                                                                  \
    def_acc(OBJ, PROP,                                                                                 \
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {                                       \
            Node* n = unwrap_node(r, th);                                                              \
            if (!n || !n->has_attr(ATTR)) return fromPtr(TAG_STR, r->emptyStr);                        \
            std::string_view raw = n->attr(ATTR);                                                      \
            if (raw.empty()) return fromPtr(TAG_STR, r->emptyStr);                                     \
            return fromPtr(TAG_STR, r->newString(resolve_doc_url(get_bridge(r), raw)));                \
        },                                                                                             \
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {                                \
            if (Node* n = unwrap_node(r, th); n && argc > 0) {                                         \
                bool had = n->has_attr(ATTR);                                                          \
                std::string old_v = had ? std::string(n->attr(ATTR)) : std::string();                  \
                std::string new_v = r->toString(a[0]);                                                 \
                n->set_attr(ATTR, new_v);                                                              \
                if (auto* br = get_bridge(r)) {                                                        \
                    mark_dom_mutated(br->doc, n, true, true);                                          \
                    notify_ce_attr_changed(br, r, th, n, ATTR, had, old_v, true, new_v);               \
                    notify_attr_slot_change(br, r, n, ATTR, !had || old_v != new_v);                   \
                }                                                                                      \
            }                                                                                          \
            return JS_UNDEF;                                                                           \
        })

    DEF_URL_ATTR(html_proto, "href", "href");
    DEF_URL_ATTR(html_proto, "src", "src");
    DEF_STR_ATTR(html_proto, "type", "type");
    DEF_STR_ATTR(html_proto, "name", "name");
    DEF_STR_ATTR(html_proto, "title", "title");
    DEF_STR_ATTR(html_proto, "rel", "rel");
    DEF_STR_ATTR(html_proto, "target", "target");
    DEF_STR_ATTR(html_proto, "alt", "alt");
    DEF_STR_ATTR(html_proto, "placeholder", "placeholder");
    DEF_URL_ATTR(html_proto, "action", "action");
    DEF_STR_ATTR(html_proto, "method", "method");
    // HTML §3.2.6.8 Cryptographic nonces: [[CryptographicNonce]] internal slot.
    // Setting the IDL `nonce` property updates ONLY [[CryptographicNonce]] (never the content attribute),
    // while setAttribute/removeAttribute("nonce", ...) syncs [[CryptographicNonce]].
    def_acc(html_proto, "nonce",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->emptyStr);
            if (auto* br = get_bridge(r)) {
                auto it = br->crypto_nonces.find(n->id);
                if (it != br->crypto_nonces.end())
                    return fromPtr(TAG_STR, r->newString(it->second));
            }
            return fromPtr(TAG_STR, n->has_attr("nonce") ? r->newString(n->attr("nonce")) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (auto* br = get_bridge(r); br && n && argc > 0) {
                br->crypto_nonces[n->id] = r->toString(a[0]);
            }
            return JS_UNDEF;
        });
    DEF_STR_ATTR(html_proto, "role", "role");
    DEF_STR_ATTR(el_proto, "slot", "slot");
    DEF_STR_ATTR(html_proto, "dir", "dir");
    DEF_STR_ATTR(html_proto, "lang", "lang");
    DEF_STR_ATTR(html_proto, "media", "media");
#undef DEF_URL_ATTR
#undef DEF_STR_ATTR

#define DEF_BOOL_ATTR(OBJ, PROP, ATTR)                                                                 \
    def_acc(OBJ, PROP,                                                                                 \
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {                                       \
            Node* n = unwrap_node(r, th);                                                              \
            return (n && n->has_attr(ATTR)) ? JS_TRUE : JS_FALSE;                                      \
        },                                                                                             \
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {                                \
            if (Node* n = unwrap_node(r, th); n && argc > 0) {                                         \
                bool had = n->has_attr(ATTR);                                                          \
                std::string old_v = had ? std::string(n->attr(ATTR)) : std::string();                  \
                bool want = isTruthy(a[0]);                                                            \
                if (want) n->set_attr(ATTR, "");                                                       \
                else n->remove_attr(ATTR);                                                             \
                if (auto* br = get_bridge(r)) {                                                        \
                    mark_dom_mutated(br->doc, n, true, true);                                          \
                    notify_ce_attr_changed(br, r, th, n, ATTR, had, old_v, want, "");                  \
                }                                                                                      \
            }                                                                                          \
            return JS_UNDEF;                                                                           \
        })

    DEF_BOOL_ATTR(html_proto, "disabled", "disabled");
    def_acc(html_proto, "checked",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return (n && n->is_checked()) ? JS_TRUE : JS_FALSE;
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_checked(isTruthy(a[0]));
                if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, true, true);
            }
            return JS_UNDEF;
        });
    DEF_BOOL_ATTR(html_proto, "defaultChecked", "checked");
    DEF_BOOL_ATTR(html_proto, "hidden", "hidden");
    DEF_BOOL_ATTR(html_proto, "async", "async");
    DEF_BOOL_ATTR(html_proto, "defer", "defer");
    DEF_BOOL_ATTR(html_proto, "readOnly", "readonly");
    DEF_BOOL_ATTR(html_proto, "required", "required");
    DEF_BOOL_ATTR(html_proto, "multiple", "multiple");
    DEF_BOOL_ATTR(html_proto, "selected", "selected");
    DEF_BOOL_ATTR(html_proto, "open", "open");
#undef DEF_BOOL_ATTR

    def_acc(html_proto, "tabIndex",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n || !n->has_attr("tabindex")) return fromNum(-1.0);
            float v = -1.0f;
            return parse_float(n->attr("tabindex"), v) ? fromNum(static_cast<double>(static_cast<int>(v))) : fromNum(-1.0);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_attr("tabindex", std::to_string(static_cast<int>(toNumber(a[0]))));
                if (auto* br = get_bridge(r)) mark_dom_mutated(br->doc, n, true, false);
            }
            return JS_UNDEF;
        });

    def_acc(node_proto, "ownerDocument",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc_obj) ? fromPtr(TAG_OBJ, br->doc_obj) : JS_NULL;
        }, nullptr);

    def_acc(node_proto, "isConnected",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            Node* n = unwrap_node(r, th);
            if (!br || !br->doc || !n) return JS_FALSE;
            return is_connected_node(br->doc->root.get(), n) ? JS_TRUE : JS_FALSE;
        }, nullptr);

    def_acc(node_proto, "parentElement",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && is_real_element(n->parent)) ? wrap_node(br, n->parent) : JS_NULL;
        }, nullptr);

    def_acc(node_proto, "parentNode",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            if (!br || !n || !n->parent) return JS_NULL;
            return wrap_node(br, n->parent);
        }, nullptr);

    def_acc(el_proto, "children",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            std::vector<Node*> chs;
            if (n) {
                for (const auto& c : n->children)
                    if (is_real_element(c.get())) chs.push_back(c.get());
            }
            return wrap_html_collection(br, chs);
        }, nullptr);

    def_acc(node_proto, "childNodes",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            std::vector<Node*> chs;
            if (n) {
                chs.reserve(n->children.size());
                for (const auto& c : n->children) chs.push_back(c.get());
            }
            return wrap_node_list(br, chs);
        }, nullptr);

    def_acc(el_proto, "childElementCount",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            size_t cnt = 0;
            if (n) {
                for (const auto& c : n->children)
                    if (is_real_element(c.get())) ++cnt;
            }
            return fromNum(static_cast<double>(cnt));
        }, nullptr);

    def_acc(node_proto, "firstChild",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && !n->children.empty()) ? wrap_node(br, n->children.front().get()) : JS_NULL;
        }, nullptr);

    def_acc(node_proto, "lastChild",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && !n->children.empty()) ? wrap_node(br, n->children.back().get()) : JS_NULL;
        }, nullptr);

    def_acc(el_proto, "firstElementChild",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            if (!n) return JS_NULL;
            for (const auto& c : n->children)
                if (is_real_element(c.get())) return wrap_node(br, c.get());
            return JS_NULL;
        }, nullptr);

    def_acc(el_proto, "lastElementChild",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            if (!n) return JS_NULL;
            for (auto it = n->children.rbegin(); it != n->children.rend(); ++it)
                if (is_real_element(it->get())) return wrap_node(br, it->get());
            return JS_NULL;
        }, nullptr);

    def_acc(node_proto, "nextSibling",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && br) ? wrap_node(br, n->next_sibling) : JS_NULL;
        }, nullptr);

    def_acc(node_proto, "previousSibling",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && br) ? wrap_node(br, n->prev_sibling) : JS_NULL;
        }, nullptr);

    def_acc(el_proto, "nextElementSibling",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && br) ? wrap_node(br, n->next_element_sibling()) : JS_NULL;
        }, nullptr);

    def_acc(el_proto, "previousElementSibling",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && br) ? wrap_node(br, n->prev_element_sibling()) : JS_NULL;
        }, nullptr);

    rt->setObjProp(el_proto, rt->internProp("__brwsr_raw_attrs"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        Node* n = unwrap_node(r, th);
        JSArray* arr = r->newArray(n ? static_cast<u32>(n->attrs.size()) : 0);
        if (n) {
            for (size_t i = 0; i < n->attrs.size(); ++i) {
                arr->data[i] = fromPtr(TAG_STR, r->newString(n->attrs[i].first));
            }
        }
        return fromPtr(TAG_ARR, arr);
    }, "__brwsr_raw_attrs"));

    // Element & Node methods
    rt->setObjProp(el_proto, rt->internProp("getAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (!n || argc == 0) return JS_NULL;
        std::string k = r->toString(a[0]);
        if (!n->has_attr(k)) return JS_NULL;
        return fromPtr(TAG_STR, r->newString(n->attr(k)));
    }, "getAttribute"));

    rt->setObjProp(el_proto, rt->internProp("setAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (n && argc >= 2) {
            std::string k = r->toString(a[0]);
            std::string new_v = r->toString(a[1]);
            bool had = n->has_attr(k);
            std::string old_v = had ? std::string(n->attr(k)) : std::string();
            n->set_attr(k, new_v);
            if (auto* br = get_bridge(r)) {
                if (ascii_ieq(k, "nonce")) br->crypto_nonces[n->id] = new_v;
                if (n->is_element() && n->tag == "canvas" && (k == "width" || k == "height")) {
                    auto wit = br->webgl_contexts.find(n->id);
                    if (wit != br->webgl_contexts.end() && wit->second) {
                        int cw = 300, ch = 150;
                        if (n->has_attr("width")) { int v = std::atoi(std::string(n->attr("width")).c_str()); if (v > 0) cw = std::clamp(v, 1, 4096); }
                        if (n->has_attr("height")) { int v = std::atoi(std::string(n->attr("height")).c_str()); if (v > 0) ch = std::clamp(v, 1, 4096); }
                        if (wit->second->width() != cw || wit->second->height() != ch) {
                            wit->second->resize(cw, ch);
                            n->media_image = wit->second->image();
                            br->dirty_webgl_nodes.erase(n->id);
                        }
                    }
                }
                mark_dom_mutated(br->doc, n, true, true);
                if (mo_matches_mutation(br, n, 1)) {
                    JSVal fn = get_mo_callback(r, br);
                    if (isTag(fn, TAG_FUNC)) {
                        JSVal args[6] = {
                            fromPtr(TAG_STR, r->newString("attributes")),
                            th,
                            fromPtr(TAG_STR, r->newString(k)),
                            had ? fromPtr(TAG_STR, r->newString(old_v)) : JS_NULL,
                            JS_NULL, JS_NULL
                        };
                        GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                        r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                        r->gcTop = gf.prev;
                    }
                }
                notify_ce_attr_changed(br, r, th, n, k, had, old_v, true, new_v);
                notify_attr_slot_change(br, r, n, k, !had || old_v != new_v);
            }
        }
        return JS_UNDEF;
    }, "setAttribute"));

    rt->setObjProp(el_proto, rt->internProp("removeAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (n && argc >= 1) {
            std::string k = r->toString(a[0]);
            bool had = n->has_attr(k);
            std::string old_v = had ? std::string(n->attr(k)) : std::string();
            n->remove_attr(k);
            if (auto* br = get_bridge(r)) {
                if (ascii_ieq(k, "nonce")) br->crypto_nonces[n->id].clear();
                mark_dom_mutated(br->doc, n, true, true);
                if (had && mo_matches_mutation(br, n, 1)) {
                    JSVal fn = get_mo_callback(r, br);
                    if (isTag(fn, TAG_FUNC)) {
                        JSVal args[6] = {
                            fromPtr(TAG_STR, r->newString("attributes")),
                            th,
                            fromPtr(TAG_STR, r->newString(k)),
                            fromPtr(TAG_STR, r->newString(old_v)),
                            JS_NULL, JS_NULL
                        };
                        GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                        r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                        r->gcTop = gf.prev;
                    }
                }
                if (had) {
                    notify_ce_attr_changed(br, r, th, n, k, true, old_v, false, "");
                    notify_attr_slot_change(br, r, n, k, true);
                }
            }
        }
        return JS_UNDEF;
    }, "removeAttribute"));

    rt->setObjProp(el_proto, rt->internProp("hasAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (!n || argc == 0) return JS_FALSE;
        return n->has_attr(r->toString(a[0])) ? JS_TRUE : JS_FALSE;
    }, "hasAttribute"));

    rt->setObjProp(el_proto, rt->internProp("hasAttributes"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        Node* n = unwrap_node(r, th);
        return (n && !n->attrs.empty()) ? JS_TRUE : JS_FALSE;
    }, "hasAttributes"));

    rt->setObjProp(el_proto, rt->internProp("toggleAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (!n || argc == 0) return JS_FALSE;
        std::string k = r->toString(a[0]);
        bool present = n->has_attr(k);
        std::string old_v = present ? std::string(n->attr(k)) : std::string();
        bool want = (argc >= 2 && a[1] != JS_UNDEF) ? isTruthy(a[1]) : !present;
        if (want) { if (!present) n->set_attr(k, ""); }
        else { if (present) n->remove_attr(k); }
        if (auto* br = get_bridge(r)) {
            if (ascii_ieq(k, "nonce") && (want != present)) br->crypto_nonces[n->id].clear();
            mark_dom_mutated(br->doc, n, true, true);
            if (want && !present) {
                notify_ce_attr_changed(br, r, th, n, k, false, "", true, "");
                notify_attr_slot_change(br, r, n, k, true);
            } else if (!want && present) {
                notify_ce_attr_changed(br, r, th, n, k, true, old_v, false, "");
                notify_attr_slot_change(br, r, n, k, true);
            }
        }
        return want ? JS_TRUE : JS_FALSE;
    }, "toggleAttribute"));

    rt->setObjProp(el_proto, rt->internProp("getAttributeNames"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        Node* n = unwrap_node(r, th);
        JSArray* arr = r->newArray(n ? static_cast<u32>(n->attrs.size()) : 0);
        if (n) {
            for (size_t i = 0; i < n->attrs.size(); ++i)
                arr->data[i] = fromPtr(TAG_STR, r->newString(n->attrs[i].first));
        }
        return fromPtr(TAG_ARR, arr);
    }, "getAttributeNames"));

    rt->setObjProp(node_proto, rt->internProp("appendChild"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* parent = unwrap_node(r, th);
        Node* child = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || !parent || !child) return JS_NULL;
        bool track_ce = br->has_custom_elements && br->doc != nullptr;
        bool was_frag = is_fragment(child);
        Node* old_parent = was_frag ? nullptr : child->parent;
        Node* old_enc_sr = old_parent ? find_enclosing_shadow_root(old_parent) : nullptr;
        Node* new_enc_sr = find_enclosing_shadow_root(parent);
        bool child_has_slot = (old_enc_sr || new_enc_sr) && subtree_has_slot(child);
        bool old_slot_parent = old_enc_sr && old_parent && is_real_element(old_parent) && old_parent->tag == "slot";
        bool new_slot_parent = new_enc_sr && is_real_element(parent) && parent->tag == "slot";
        bool was_connected = track_ce && !was_frag && is_connected_node(br->doc->root.get(), child);
        std::vector<Node*> inserted_ce;
        if (track_ce) {
            if (was_frag) {
                for (const auto& ch : child->children) {
                    if (subtree_has_custom_tag(ch.get(), br->doc)) inserted_ce.push_back(ch.get());
                }
            } else if (subtree_has_custom_tag(child, br->doc)) {
                inserted_ce.push_back(child);
            }
        }
        const bool mo_match = mo_matches_mutation(br, parent, 2);
        std::vector<Node*> mo_frag_children;
        if (was_frag && mo_match) {
            mo_frag_children.reserve(child->children.size());
            for (const auto& ch : child->children) mo_frag_children.push_back(ch.get());
        }
        bool ok = insert_node_before(br, parent, child, nullptr);
        JSVal ret = a[0];
        GcFrame gf_ret{r->gcTop, &ret, 1};
        r->gcTop = &gf_ret;
        if (ok && mo_match && (!was_frag || !mo_frag_children.empty())) {
            JSVal fn = get_mo_callback(r, br);
            if (isTag(fn, TAG_FUNC)) {
                JSVal added_arg = ret;
                if (was_frag) {
                    JSArray* arr = r->newArray(static_cast<u32>(mo_frag_children.size()));
                    JSVal aroot = fromPtr(TAG_ARR, arr);
                    GcFrame gfa{r->gcTop, &aroot, 1}; r->gcTop = &gfa;
                    for (size_t i = 0; i < mo_frag_children.size(); ++i)
                        arr->data[i] = wrap_node(br, mo_frag_children[i]);
                    arr->len = static_cast<u32>(mo_frag_children.size());
                    arr->flags |= ARR_HAS_HEAP;
                    r->gcTop = gfa.prev;
                    added_arg = aroot;
                }
                JSVal args[6] = { fromPtr(TAG_STR, r->newString("childList")), th, JS_NULL, JS_NULL, added_arg, JS_NULL };
                GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                r->gcTop = gf.prev;
            }
        }
        if (ok) {
            if (old_parent && old_parent != parent && old_parent->shadow_root)
                notify_slot_change(br, r, old_parent->shadow_root.get());
            if (parent->shadow_root)
                notify_slot_change(br, r, parent->shadow_root.get());
            if ((child_has_slot || old_slot_parent) && old_enc_sr && old_enc_sr != new_enc_sr)
                notify_slot_change(br, r, old_enc_sr);
            if ((child_has_slot || new_slot_parent) && new_enc_sr)
                notify_slot_change(br, r, new_enc_sr);
            if (track_ce && !inserted_ce.empty()) {
                bool now_connected = is_connected_node(br->doc->root.get(), parent);
                if (was_connected) notify_ce_disconnect(br, r, ret);
                if (now_connected) notify_ce_upgrade_list(br, r, inserted_ce, true);
            }
        }
        r->gcTop = gf_ret.prev;
        return ret;
    }, "appendChild"));

    rt->setObjProp(node_proto, rt->internProp("insertBefore"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* parent = unwrap_node(r, th);
        Node* child = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        Node* ref = (argc > 1 && a[1] != JS_NULL && a[1] != JS_UNDEF) ? unwrap_node(r, a[1]) : nullptr;
        if (!br || !parent || !child) return JS_NULL;
        bool track_ce = br->has_custom_elements && br->doc != nullptr && child != ref;
        bool was_frag = is_fragment(child);
        Node* old_parent = was_frag ? nullptr : child->parent;
        Node* old_enc_sr = old_parent ? find_enclosing_shadow_root(old_parent) : nullptr;
        Node* new_enc_sr = find_enclosing_shadow_root(parent);
        bool child_has_slot = (old_enc_sr || new_enc_sr) && subtree_has_slot(child);
        bool old_slot_parent = old_enc_sr && old_parent && is_real_element(old_parent) && old_parent->tag == "slot";
        bool new_slot_parent = new_enc_sr && is_real_element(parent) && parent->tag == "slot";
        bool was_connected = track_ce && !was_frag && is_connected_node(br->doc->root.get(), child);
        std::vector<Node*> inserted_ce;
        if (track_ce) {
            if (was_frag) {
                for (const auto& ch : child->children) {
                    if (subtree_has_custom_tag(ch.get(), br->doc)) inserted_ce.push_back(ch.get());
                }
            } else if (subtree_has_custom_tag(child, br->doc)) {
                inserted_ce.push_back(child);
            }
        }
        const bool mo_match = (child != ref) && mo_matches_mutation(br, parent, 2);
        std::vector<Node*> mo_frag_children;
        if (was_frag && mo_match) {
            mo_frag_children.reserve(child->children.size());
            for (const auto& ch : child->children) mo_frag_children.push_back(ch.get());
        }
        bool ok = insert_node_before(br, parent, child, ref);
        JSVal ret = a[0];
        GcFrame gf_ret{r->gcTop, &ret, 1};
        r->gcTop = &gf_ret;
        if (ok && mo_match && (!was_frag || !mo_frag_children.empty())) {
            JSVal fn = get_mo_callback(r, br);
            if (isTag(fn, TAG_FUNC)) {
                JSVal added_arg = ret;
                if (was_frag) {
                    JSArray* arr = r->newArray(static_cast<u32>(mo_frag_children.size()));
                    JSVal aroot = fromPtr(TAG_ARR, arr);
                    GcFrame gfa{r->gcTop, &aroot, 1}; r->gcTop = &gfa;
                    for (size_t i = 0; i < mo_frag_children.size(); ++i)
                        arr->data[i] = wrap_node(br, mo_frag_children[i]);
                    arr->len = static_cast<u32>(mo_frag_children.size());
                    arr->flags |= ARR_HAS_HEAP;
                    r->gcTop = gfa.prev;
                    added_arg = aroot;
                }
                JSVal args[6] = { fromPtr(TAG_STR, r->newString("childList")), th, JS_NULL, JS_NULL, added_arg, JS_NULL };
                GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                r->gcTop = gf.prev;
            }
        }
        if (ok && child != ref) {
            if (old_parent && old_parent != parent && old_parent->shadow_root)
                notify_slot_change(br, r, old_parent->shadow_root.get());
            if (parent->shadow_root)
                notify_slot_change(br, r, parent->shadow_root.get());
            if ((child_has_slot || old_slot_parent) && old_enc_sr && old_enc_sr != new_enc_sr)
                notify_slot_change(br, r, old_enc_sr);
            if ((child_has_slot || new_slot_parent) && new_enc_sr)
                notify_slot_change(br, r, new_enc_sr);
            if (track_ce && !inserted_ce.empty()) {
                bool now_connected = is_connected_node(br->doc->root.get(), parent);
                if (was_connected) notify_ce_disconnect(br, r, ret);
                if (now_connected) notify_ce_upgrade_list(br, r, inserted_ce, true);
            }
        }
        r->gcTop = gf_ret.prev;
        return ret;
    }, "insertBefore"));

    rt->setObjProp(node_proto, rt->internProp("removeChild"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* parent = unwrap_node(r, th);
        Node* child = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (br && parent && child) {
            Node* enc_sr = find_enclosing_shadow_root(parent);
            bool removed_slot = enc_sr && (subtree_has_slot(child) || (is_real_element(parent) && parent->tag == "slot"));
            bool was_connected_ce = br->has_custom_elements && br->doc &&
                                    is_connected_node(br->doc->root.get(), child) &&
                                    subtree_has_custom_tag(child, br->doc);
            if (auto owned = parent->remove_child(child)) {
                uint32_t cid = owned->id;
                br->detached_nodes[cid] = std::move(owned);
                mark_dom_mutated(br->doc, parent, true, true);
                JSVal ret = a[0];
                GcFrame gf_ret{r->gcTop, &ret, 1};
                r->gcTop = &gf_ret;
                if (mo_matches_mutation(br, parent, 2)) {
                    JSVal fn = get_mo_callback(r, br);
                    if (isTag(fn, TAG_FUNC)) {
                        JSVal args[6] = { fromPtr(TAG_STR, r->newString("childList")), th, JS_NULL, JS_NULL, JS_NULL, ret };
                        GcFrame gf{r->gcTop, args, 6}; r->gcTop = &gf;
                        r->runFunc(asPtr<JSClosure>(fn), r->globalThisVal, args, 6);
                        r->gcTop = gf.prev;
                    }
                }
                if (parent->shadow_root) notify_slot_change(br, r, parent->shadow_root.get());
                if (removed_slot) notify_slot_change(br, r, enc_sr);
                if (was_connected_ce) notify_ce_disconnect(br, r, ret);
                r->gcTop = gf_ret.prev;
                return ret;
            }
        }
        return JS_NULL;
    }, "removeChild"));

    rt->setObjProp(node_proto, rt->internProp("replaceChild"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* parent = unwrap_node(r, th);
        Node* nw = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        Node* old = (argc > 1) ? unwrap_node(r, a[1]) : nullptr;
        if (!br || !parent || !nw || !old || old->parent != parent) return JS_NULL;
        if (nw == old) return a[1];
        bool track_ce = br->has_custom_elements && br->doc != nullptr;
        bool was_frag = is_fragment(nw);
        Node* old_nw_parent = was_frag ? nullptr : nw->parent;
        Node* old_nw_sr = old_nw_parent ? find_enclosing_shadow_root(old_nw_parent) : nullptr;
        Node* enc_sr = find_enclosing_shadow_root(parent);
        bool nw_has_slot = (old_nw_sr || enc_sr) && subtree_has_slot(nw);
        bool old_nw_slot_parent = old_nw_sr && old_nw_parent && is_real_element(old_nw_parent) && old_nw_parent->tag == "slot";
        bool old_has_slot = enc_sr && (subtree_has_slot(old) || (is_real_element(parent) && parent->tag == "slot"));
        bool old_was_connected_ce = track_ce && is_connected_node(br->doc->root.get(), old) && subtree_has_custom_tag(old, br->doc);
        bool nw_was_connected = track_ce && !was_frag && is_connected_node(br->doc->root.get(), nw);
        std::vector<Node*> inserted_ce;
        if (track_ce) {
            if (was_frag) {
                for (const auto& ch : nw->children) {
                    if (subtree_has_custom_tag(ch.get(), br->doc)) inserted_ce.push_back(ch.get());
                }
            } else if (subtree_has_custom_tag(nw, br->doc)) {
                inserted_ce.push_back(nw);
            }
        }
        if (!insert_node_before(br, parent, nw, old)) return JS_NULL;
        if (auto owned = parent->remove_child(old)) {
            uint32_t oid = owned->id;
            br->detached_nodes[oid] = std::move(owned);
            mark_dom_mutated(br->doc, parent, true, true);
        }
        JSVal roots[2] = { a[1], a[0] };
        GcFrame gf_ret{r->gcTop, roots, 2};
        r->gcTop = &gf_ret;
        if (old_nw_parent && old_nw_parent != parent && old_nw_parent->shadow_root)
            notify_slot_change(br, r, old_nw_parent->shadow_root.get());
        if (parent->shadow_root)
            notify_slot_change(br, r, parent->shadow_root.get());
        if ((nw_has_slot || old_nw_slot_parent) && old_nw_sr && old_nw_sr != enc_sr)
            notify_slot_change(br, r, old_nw_sr);
        if (enc_sr && (nw_has_slot || old_has_slot))
            notify_slot_change(br, r, enc_sr);
        if (track_ce) {
            bool now_connected = is_connected_node(br->doc->root.get(), parent);
            if (old_was_connected_ce) notify_ce_disconnect(br, r, roots[0]);
            if (nw_was_connected && !inserted_ce.empty()) notify_ce_disconnect(br, r, roots[1]);
            if (now_connected && !inserted_ce.empty()) notify_ce_upgrade_list(br, r, inserted_ce, true);
        }
        r->gcTop = gf_ret.prev;
        return roots[0];
    }, "replaceChild"));

    rt->setObjProp(el_proto, rt->internProp("remove"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (br && n && n->parent) {
            Node* old_parent = n->parent;
            Node* enc_sr = find_enclosing_shadow_root(old_parent);
            bool removed_slot = enc_sr && (subtree_has_slot(n) || (is_real_element(old_parent) && old_parent->tag == "slot"));
            bool was_connected_ce = br->has_custom_elements && br->doc &&
                                    is_connected_node(br->doc->root.get(), n) &&
                                    subtree_has_custom_tag(n, br->doc);
            if (auto owned = old_parent->remove_child(n)) {
                uint32_t nid = owned->id;
                br->detached_nodes[nid] = std::move(owned);
                mark_dom_mutated(br->doc, old_parent, true, true);
                if (old_parent->shadow_root) notify_slot_change(br, r, old_parent->shadow_root.get());
                if (removed_slot) notify_slot_change(br, r, enc_sr);
                if (was_connected_ce) notify_ce_disconnect(br, r, th);
            }
        }
        return JS_UNDEF;
    }, "remove"));

    rt->setObjProp(node_proto, rt->internProp("cloneNode"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !br->doc || !n) return JS_NULL;
        bool deep = (argc > 0) && isTruthy(a[0]);
        auto copy = clone_node_rec(br, br->doc, n, deep);
        if (!copy) return JS_NULL;
        Node* raw = copy.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(copy);
        JSVal res = wrap_node(br, raw);
        if (br->has_custom_elements && !(n->is_element() && n->tag == "template") && subtree_has_custom_tag(raw, br->doc)) {
            GcFrame gf{r->gcTop, &res, 1};
            r->gcTop = &gf;
            notify_ce_upgrade(br, r, res, false);
            r->gcTop = gf.prev;
        }
        return res;
    }, "cloneNode"));

    rt->setObjProp(node_proto, rt->internProp("contains"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        Node* other = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        return (n && other && is_ancestor(n, other)) ? JS_TRUE : JS_FALSE;
    }, "contains"));

    rt->setObjProp(node_proto, rt->internProp("isSameNode"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        if (argc == 0 || a[0] == JS_NULL || a[0] == JS_UNDEF) return JS_FALSE;
        if (th == a[0]) return JS_TRUE;
        Node* na = unwrap_node(r, th);
        Node* nb = unwrap_node(r, a[0]);
        return (na && na == nb) ? JS_TRUE : JS_FALSE;
    }, "isSameNode"));

    rt->setObjProp(node_proto, rt->internProp("isEqualNode"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        if (argc == 0 || a[0] == JS_NULL || a[0] == JS_UNDEF || !isTag(a[0], TAG_OBJ)) return JS_FALSE;
        if (th == a[0]) return JS_TRUE;
        Node* na = unwrap_node(r, th);
        Node* nb = unwrap_node(r, a[0]);
        if (na && nb) return nodes_equal_rec(na, nb) ? JS_TRUE : JS_FALSE;
        return nodes_equal_js(r, th, a[0], 0) ? JS_TRUE : JS_FALSE;
    }, "isEqualNode"));

    rt->setObjProp(node_proto, rt->internProp("getRootNode"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n) return JS_NULL;
        bool composed = false;
        if (argc > 0 && isTag(a[0], TAG_OBJ)) {
            composed = isTruthy(r->getProp(a[0], r->internProp("composed")));
        }
        Node* cur = n;
        while (true) {
            if (cur->parent) cur = cur->parent;
            else if (composed && cur->shadow_host) cur = cur->shadow_host;
            else break;
        }
        return wrap_node(br, cur);
    }, "getRootNode"));

    rt->setObjProp(el_proto, rt->internProp("matches"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (!is_real_element(n) || argc == 0) return JS_FALSE;
        auto sels = parse_selector_list(r->toString(a[0]));
        return matches_selector_list(n, sels) ? JS_TRUE : JS_FALSE;
    }, "matches"));

    rt->setObjProp(el_proto, rt->internProp("closest"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return JS_NULL;
        auto sels = parse_selector_list(r->toString(a[0]));
        for (Node* cur = n; cur; cur = cur->parent) {
            if (is_real_element(cur) && matches_selector_list(cur, sels))
                return wrap_node(br, cur);
        }
        return JS_NULL;
    }, "closest"));

    rt->setObjProp(el_proto, rt->internProp("querySelector"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return JS_NULL;
        std::string sel = r->toString(a[0]);
        for (const auto& ch : n->children) {
            if (Node* found = query_selector(ch.get(), sel)) return wrap_node(br, found);
        }
        return JS_NULL;
    }, "querySelector"));

    rt->setObjProp(el_proto, rt->internProp("querySelectorAll"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        if (r->execDeadlineMs > 0.0 && vmNowMs() >= r->execDeadlineMs) {
            r->execTimedOut = true;
            r->throwRangeError("Script execution timed out");
        }
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return wrap_node_list(br, {});
        std::string sel = r->toString(a[0]);
        auto all = query_selector_all(n, sel);
        if (!all.empty() && all.front() == n) all.erase(all.begin());
        return wrap_node_list(br, all);
    }, "querySelectorAll"));

    rt->setObjProp(el_proto, rt->internProp("getElementsByTagName"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return wrap_html_collection(br, {});
        std::vector<Node*> out;
        find_tag_subtree(n, ascii_lower(r->toString(a[0])), out, false);
        return wrap_html_collection(br, out);
    }, "getElementsByTagName"));

    rt->setObjProp(el_proto, rt->internProp("getElementsByClassName"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return wrap_html_collection(br, {});
        std::string q = r->toString(a[0]);
        auto classes = split_ws(q);
        std::vector<Node*> out;
        find_class_subtree(n, classes, out, false);
        return wrap_html_collection(br, out);
    }, "getElementsByClassName"));

    rt->setObjProp(node_proto, rt->internProp("addEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (br && n) add_listener(br, r, n->id, a, argc);
        return JS_UNDEF;
    }, "addEventListener"));

    rt->setObjProp(node_proto, rt->internProp("removeEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (br && n) remove_listener(br, r, n->id, a, argc);
        return JS_UNDEF;
    }, "removeEventListener"));

    rt->setObjProp(node_proto, rt->internProp("dispatchEvent"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        return n ? dispatch_js_event(r, n->id, a, argc) : JS_FALSE;
    }, "dispatchEvent"));
}

void init_dom_bindings(DomBridge* b) {
    JSRuntime* rt = b->rt;
    bool prev_gc_enabled = rt->gcEnabled;
    rt->gcEnabled = false;
    b->pid_nid       = rt->internProp("__brwsr_nid");
    b->pid_style     = rt->internProp("__brwsr_style");
    b->pid_classList = rt->internProp("__brwsr_classList");
    b->pid_dataset   = rt->internProp("__brwsr_dataset");
    b->pid_ev_type             = rt->internProp("type");
    b->pid_ev_bubbles          = rt->internProp("bubbles");
    b->pid_ev_cancelable       = rt->internProp("cancelable");
    b->pid_ev_composed         = rt->internProp("composed");
    b->pid_ev_defaultPrevented = rt->internProp("defaultPrevented");
    b->pid_ev_target           = rt->internProp("target");
    b->pid_ev_currentTarget    = rt->internProp("currentTarget");
    b->pid_ev_eventPhase       = rt->internProp("eventPhase");
    b->pid_ev_view             = rt->internProp("view");
    b->pid_ev_detail           = rt->internProp("detail");
    b->pid_ev_clientX          = rt->internProp("clientX");
    b->pid_ev_clientY          = rt->internProp("clientY");
    b->pid_ev_pageX            = rt->internProp("pageX");
    b->pid_ev_pageY            = rt->internProp("pageY");
    b->pid_ev_screenX          = rt->internProp("screenX");
    b->pid_ev_screenY          = rt->internProp("screenY");
    b->pid_ev_button           = rt->internProp("button");
    b->pid_ev_buttons          = rt->internProp("buttons");
    b->pid_ev_ctrlKey          = rt->internProp("ctrlKey");
    b->pid_ev_shiftKey         = rt->internProp("shiftKey");
    b->pid_ev_altKey           = rt->internProp("altKey");
    b->pid_ev_metaKey          = rt->internProp("metaKey");
    b->pid_ev_relatedTarget    = rt->internProp("relatedTarget");
    b->pid_ev_timeStamp        = rt->internProp("timeStamp");
    b->pid_ev_stopProp         = rt->internProp("__stopProp");
    b->pid_ev_stopImm          = rt->internProp("__stopImm");
    b->pid_ev_composedPath     = rt->internProp("__composedPath");
    b->pid_ev_pointerId        = rt->internProp("pointerId");
    b->pid_ev_pointerType      = rt->internProp("pointerType");
    b->pid_ev_isPrimary        = rt->internProp("isPrimary");
    b->pid_ev_width            = rt->internProp("width");
    b->pid_ev_height           = rt->internProp("height");
    b->pid_ev_pressure         = rt->internProp("pressure");
    b->pid_ev_key              = rt->internProp("key");
    b->pid_ev_code             = rt->internProp("code");
    b->pid_ev_keyCode          = rt->internProp("keyCode");
    b->pid_ev_which            = rt->internProp("which");
    b->pid_ev_repeat           = rt->internProp("repeat");
    b->pid_ev_data             = rt->internProp("data");
    b->pid_ev_inputType        = rt->internProp("inputType");
    b->pid_ev_submitter        = rt->internProp("submitter");
    b->pid_on_mousemove        = rt->internProp("onmousemove");
    b->pid_on_pointermove      = rt->internProp("onpointermove");
    b->pid_on_mousedown        = rt->internProp("onmousedown");
    b->pid_on_mouseup          = rt->internProp("onmouseup");
    b->pid_on_pointerdown      = rt->internProp("onpointerdown");
    b->pid_on_pointerup        = rt->internProp("onpointerup");
    b->pid_on_click            = rt->internProp("onclick");
    b->pid_on_mouseover        = rt->internProp("onmouseover");
    b->pid_on_mouseout         = rt->internProp("onmouseout");
    b->pid_on_pointerover      = rt->internProp("onpointerover");
    b->pid_on_pointerout       = rt->internProp("onpointerout");
    b->gid_proxy     = rt->internGlobal("Proxy");
    // Remove Node.js-only globals so browser UMD/CJS-detecting scripts (jQuery, React, etc.)
    // cleanly take the Web Browser path instead of CommonJS/Node SSR branches.
    for (const char* ng : {"require", "module", "exports", "process", "Buffer"}) {
        auto it = rt->globalIds.find(ng);
        if (it != rt->globalIds.end() && it->second < rt->globals.size()) {
            rt->globals[it->second] = JS_TDZ;
        }
    }
    install_global_proxy_traps(rt);

    b->module_cache = rt->newObject(0, rt->objProto);
    b->module_cache->flags |= GC_PIN;
    ObjSlabPool::markSlow(b->module_cache);
    rt->globals[rt->internGlobal("__rv_esm_import")] = make_native_fn(rt, brwsr_esm_import, "__rv_esm_import");
    rt->globals[rt->internGlobal("__rv_dyn_import")] = make_native_fn(rt, brwsr_dyn_import, "__rv_dyn_import");
    rt->globals[rt->internGlobal("__brwsr_attach_shadow")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* host = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || !br->doc || !host || !is_real_element(host)) return JS_NULL;
        if (!host->shadow_root) {
            host->shadow_root = br->doc->create_element("#document-fragment");
            host->shadow_root->shadow_host = host;
            host->shadow_root->set_connected_recursive(host->connected);
            mark_dom_mutated(br->doc, host, true, true);
        }
        return wrap_node(br, host->shadow_root.get());
    }, "__brwsr_attach_shadow");
    rt->globals[rt->internGlobal("__brwsr_set_shadow_css")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* sr = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        Node* host = sr ? sr->shadow_host : nullptr;
        if (!br || !br->doc || !host) return JS_UNDEF;
        host->shadow_css.clear();
        if (argc > 1 && isTag(a[1], TAG_ARR)) {
            JSArray* arr = asPtr<JSArray>(a[1]);
            for (u32 i = 0; i < arr->len; ++i) {
                std::string s = r->toString(r->arrGetAt(arr, i));
                if (!s.empty()) host->shadow_css.push_back(std::move(s));
            }
        }
        mark_dom_mutated(br->doc, host, true, true);
        return JS_UNDEF;
    }, "__brwsr_set_shadow_css");
    rt->globals[rt->internGlobal("__brwsr_set_doc_css")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc) return JS_UNDEF;
        br->doc->adopted_css.clear();
        if (argc > 0 && isTag(a[0], TAG_ARR)) {
            JSArray* arr = asPtr<JSArray>(a[0]);
            for (u32 i = 0; i < arr->len; ++i) {
                std::string s = r->toString(r->arrGetAt(arr, i));
                if (!s.empty()) br->doc->adopted_css.push_back(std::move(s));
            }
        }
        br->doc->mark_stylesheets_dirty();
        return JS_UNDEF;
    }, "__brwsr_set_doc_css");
    rt->globals[rt->internGlobal("__brwsr_set_url_hash")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc) return JS_UNDEF;
        std::string h = (argc > 0) ? r->toString(a[0]) : std::string{};
        if (!h.empty() && h[0] == '#') h.erase(0, 1);
        if (br->doc->url_hash != h) {
            br->doc->url_hash = std::move(h);
            mark_dom_mutated(br->doc, nullptr, true, true);
        }
        return JS_UNDEF;
    }, "__brwsr_set_url_hash");

    auto def_acc = [&](JSObject* obj, const char* name, JSNativeFn get_fn, JSNativeFn set_fn) {
        u32 pid = rt->internProp(name);
        if (get_fn) rt->defineAccessor(obj, pid, make_native_fn(rt, get_fn, name), false);
        if (set_fn) rt->defineAccessor(obj, pid, make_native_fn(rt, set_fn, name), true);
    };

    // document object
    b->doc_obj = rt->newObject(0, rt->objProto);
    b->doc_obj->flags |= GC_PIN;
    ObjSlabPool::markSlow(b->doc_obj);

    def_acc(b->doc_obj, "title",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return fromPtr(TAG_STR, (br && br->doc) ? r->newString(br->doc->title) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
            if (auto* br = get_bridge(r); br && br->doc && argc > 0)
                br->doc->title = r->toString(a[0]);
            return JS_UNDEF;
        });

    def_acc(b->doc_obj, "body",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc) ? wrap_node(br, br->doc->body()) : JS_NULL;
        }, nullptr);

    def_acc(b->doc_obj, "head",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc) ? wrap_node(br, br->doc->head()) : JS_NULL;
        }, nullptr);

    def_acc(b->doc_obj, "documentElement",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc) ? wrap_node(br, br->doc->document_element()) : JS_NULL;
        }, nullptr);

    rt->setObjProp(b->doc_obj, rt->internProp("getElementById"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return JS_NULL;
        return wrap_node(br, br->doc->get_element_by_id(r->toString(a[0])));
    }, "getElementById"));

    rt->setObjProp(b->doc_obj, rt->internProp("querySelector"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return JS_NULL;
        return wrap_node(br, query_selector(br->doc->root.get(), r->toString(a[0])));
    }, "querySelector"));

    rt->setObjProp(b->doc_obj, rt->internProp("querySelectorAll"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (r->execDeadlineMs > 0.0 && vmNowMs() >= r->execDeadlineMs) {
            r->execTimedOut = true;
            r->throwRangeError("Script execution timed out");
        }
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return wrap_node_list(br, {});
        return wrap_node_list(br, query_selector_all(br->doc->root.get(), r->toString(a[0])));
    }, "querySelectorAll"));

    rt->setObjProp(b->doc_obj, rt->internProp("getElementsByTagName"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return wrap_html_collection(br, {});
        return wrap_html_collection(br, br->doc->get_elements_by_tag(r->toString(a[0])));
    }, "getElementsByTagName"));

    rt->setObjProp(b->doc_obj, rt->internProp("getElementsByClassName"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || !br->doc->root || argc == 0) return wrap_html_collection(br, {});
        std::string q = r->toString(a[0]);
        auto classes = split_ws(q);
        std::vector<Node*> out;
        find_class_subtree(br->doc->root.get(), classes, out, false);
        return wrap_html_collection(br, out);
    }, "getElementsByClassName"));

    rt->setObjProp(b->doc_obj, rt->internProp("createElement"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return JS_NULL;
        auto el = br->doc->create_element(r->toString(a[0]));
        Node* raw = el.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(el);
        return wrap_node(br, raw);
    }, "createElement"));

    rt->setObjProp(b->doc_obj, rt->internProp("createElementNS"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc < 2) return JS_NULL;
        auto el = br->doc->create_element(r->toString(a[1]));
        Node* raw = el.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(el);
        return wrap_node(br, raw);
    }, "createElementNS"));

    rt->setObjProp(b->doc_obj, rt->internProp("createTextNode"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc) return JS_NULL;
        auto tn = br->doc->create_text(argc > 0 ? r->toString(a[0]) : std::string{});
        Node* raw = tn.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(tn);
        return wrap_node(br, raw);
    }, "createTextNode"));

    rt->setObjProp(b->doc_obj, rt->internProp("createComment"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc) return JS_NULL;
        auto cn = br->doc->create_comment(argc > 0 ? r->toString(a[0]) : std::string{});
        Node* raw = cn.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(cn);
        return wrap_node(br, raw);
    }, "createComment"));

    rt->setObjProp(b->doc_obj, rt->internProp("createDocumentFragment"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc) return JS_NULL;
        auto frag = br->doc->create_element("#document-fragment");
        Node* raw = frag.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(frag);
        return wrap_node(br, raw);
    }, "createDocumentFragment"));

    rt->setObjProp(b->doc_obj, rt->internProp("contains"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* other = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || !br->doc || !other) return JS_FALSE;
        return is_ancestor(br->doc->root.get(), other) ? JS_TRUE : JS_FALSE;
    }, "contains"));

    rt->setObjProp(b->doc_obj, rt->internProp("addEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        add_listener(get_bridge(r), r, kDocNodeId, a, argc);
        return JS_UNDEF;
    }, "addEventListener"));

    rt->setObjProp(b->doc_obj, rt->internProp("removeEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        remove_listener(get_bridge(r), r, kDocNodeId, a, argc);
        return JS_UNDEF;
    }, "removeEventListener"));

    rt->setObjProp(b->doc_obj, rt->internProp("dispatchEvent"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        return dispatch_js_event(r, kDocNodeId, a, argc);
    }, "dispatchEvent"));

    // Window & core globals
    rt->globals[rt->internGlobal("document")] = fromPtr(TAG_OBJ, b->doc_obj);
    rt->globals[rt->internGlobal("window")] = rt->globalThisVal;
    rt->globals[rt->internGlobal("self")] = rt->globalThisVal;
    rt->globals[rt->internGlobal("event")] = JS_UNDEF;
    rt->globals[rt->internGlobal("innerWidth")] = fromNum(static_cast<double>(b->vw));
    rt->globals[rt->internGlobal("innerHeight")] = fromNum(static_cast<double>(b->vh));
    rt->globals[rt->internGlobal("outerWidth")] = fromNum(static_cast<double>(b->vw));
    rt->globals[rt->internGlobal("outerHeight")] = fromNum(static_cast<double>(b->vh));

    rt->globals[rt->internGlobal("__brwsr_active_element")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || !br->doc->focused_node) return JS_NULL;
        return wrap_node(br, br->doc->focused_node);
    }, "__brwsr_active_element");

    rt->globals[rt->internGlobal("__brwsr_focus")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* target = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || !br->doc || !target) return JS_UNDEF;
        if (br->focus_handler && *br->focus_handler) {
            (*br->focus_handler)(target);
        } else {
            br->doc->set_focused(target);
        }
        return JS_UNDEF;
    }, "__brwsr_focus");

    rt->globals[rt->internGlobal("__brwsr_blur")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* target = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || !br->doc) return JS_UNDEF;
        if (target && br->doc->focused_node != target) return JS_UNDEF;
        if (br->focus_handler && *br->focus_handler) {
            (*br->focus_handler)(nullptr);
        } else {
            br->doc->set_focused(nullptr);
        }
        return JS_UNDEF;
    }, "__brwsr_blur");

    rt->globals[rt->internGlobal("__brwsr_submit")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || br->detached) return JS_UNDEF;
        Node* form = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        Node* sub = (argc > 1) ? unwrap_node(r, a[1]) : nullptr;
        bool fire_ev = (argc > 2) ? isTruthy(a[2]) : false;
        if (!form) return JS_UNDEF;
        if (fire_ev) {
            JSObject* ev = r->newObject(0, r->eventProto ? r->eventProto : r->objProto);
            JSVal ev_root = fromPtr(TAG_OBJ, ev);
            GcFrame gf{r->gcTop, &ev_root, 1};
            r->gcTop = &gf;
            r->setObjProp(ev, r->internProp("type"), fromPtr(TAG_STR, r->newString("submit")));
            r->setObjProp(ev, r->internProp("bubbles"), JS_TRUE);
            r->setObjProp(ev, r->internProp("cancelable"), JS_TRUE);
            r->setObjProp(ev, r->internProp("defaultPrevented"), JS_FALSE);
            r->setObjProp(ev, r->internProp("submitter"), sub ? wrap_node(br, sub) : JS_NULL);
            dispatch_event_internal(br, form->id, ev_root, true);
            bool prevented = isTruthy(r->getObjProp(ev, r->internProp("defaultPrevented")));
            r->gcTop = gf.prev;
            if (prevented || br->detached) return JS_UNDEF;
        }
        if (br->submit_handler && *br->submit_handler) (*br->submit_handler)(form, sub);
        return JS_UNDEF;
    }, "__brwsr_submit");

    rt->globals[rt->internGlobal("__brwsr_navigate")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || br->detached) return JS_UNDEF;
        std::string url = (argc > 0 && a[0] != JS_UNDEF && a[0] != JS_NULL) ? r->toString(a[0]) : std::string();
        bool replace = (argc > 1) ? isTruthy(a[1]) : false;
        bool reload = (argc > 2) ? isTruthy(a[2]) : false;
        if (br->navigate_handler && *br->navigate_handler) (*br->navigate_handler)(url, replace, reload);
        return JS_UNDEF;
    }, "__brwsr_navigate");

    rt->globals[rt->internGlobal("__brwsr_reset_form")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* form = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || br->detached || !br->doc || !form) return JS_UNDEF;
        JSObject* ev = r->newObject(0, r->eventProto ? r->eventProto : r->objProto);
        JSVal ev_root = fromPtr(TAG_OBJ, ev);
        GcFrame gf{r->gcTop, &ev_root, 1};
        r->gcTop = &gf;
        r->setObjProp(ev, r->internProp("type"), fromPtr(TAG_STR, r->newString("reset")));
        r->setObjProp(ev, r->internProp("bubbles"), JS_TRUE);
        r->setObjProp(ev, r->internProp("cancelable"), JS_TRUE);
        r->setObjProp(ev, r->internProp("defaultPrevented"), JS_FALSE);
        dispatch_event_internal(br, form->id, ev_root, true);
        bool prevented = isTruthy(r->getObjProp(ev, r->internProp("defaultPrevented")));
        r->gcTop = gf.prev;
        if (prevented || br->detached || !br->doc) return JS_UNDEF;
        std::function<void(Node*)> walk = [&](Node* n) {
            if (!n) return;
            if (n->is_element() && (n->tag == "input" || n->tag == "textarea" || n->tag == "select")) {
                n->reset_control();
            }
            for (const auto& ch : n->children) walk(ch.get());
        };
        walk(form);
        mark_dom_mutated(br->doc, form, true, true);
        return JS_UNDEF;
    }, "__brwsr_reset_form");

    rt->globals[rt->internGlobal("__brwsr_canvas_op")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc < 2) return JS_UNDEF;
        Node* n = unwrap_node(r, a[0]);
        if (!n) return JS_UNDEF;
        std::string op = r->toString(a[1]);
        if (op == "toDataURL") {
            auto wit = br->webgl_contexts.find(n->id);
            if (wit != br->webgl_contexts.end() && wit->second) {
                sync_webgl_node(br, n);
                return fromPtr(TAG_STR, r->newString(webgl_encode_png_data_url(n->media_image.get())));
            }
        }
        int cw = 300, ch = 150;
        if (n->has_attr("width")) { float fw = 0; if (parse_float(n->attr("width"), fw) && fw > 0) cw = static_cast<int>(fw); }
        if (n->has_attr("height")) { float fh = 0; if (parse_float(n->attr("height"), fh) && fh > 0) ch = static_cast<int>(fh); }
        auto& slot = br->canvases[n->id];
        bool created = false;
        if (!slot) {
            slot = std::make_unique<Canvas2D>(n->media_image, cw, ch);
            n->media_image = slot->image();
            created = true;
        } else if (slot->width() != cw || slot->height() != ch) {
            slot->resize(cw, ch);
            n->media_image = slot->image();
            created = true;
        }
        Canvas2D& c = *slot;
        auto num = [&](u32 idx, float def = 0.0f) -> float {
            return (idx < argc && a[idx] != JS_UNDEF) ? static_cast<float>(toNumber(a[idx])) : def;
        };
        auto parse_style = [&](JSVal v, bool is_fill) {
            if (isTag(v, TAG_OBJ)) {
                JSVal gt = r->getProp(v, r->internProp("__grad"));
                if (isTag(gt, TAG_STR)) {
                    std::string kind = r->toString(gt);
                    CanvasGradientSpec g;
                    g.type = (kind == "radial") ? CanvasGradientSpec::Type::Radial : CanvasGradientSpec::Type::Linear;
                    g.x0 = static_cast<float>(toNumber(r->getProp(v, r->internProp("x0"))));
                    g.y0 = static_cast<float>(toNumber(r->getProp(v, r->internProp("y0"))));
                    g.r0 = static_cast<float>(toNumber(r->getProp(v, r->internProp("r0"))));
                    g.x1 = static_cast<float>(toNumber(r->getProp(v, r->internProp("x1"))));
                    g.y1 = static_cast<float>(toNumber(r->getProp(v, r->internProp("y1"))));
                    g.r1 = static_cast<float>(toNumber(r->getProp(v, r->internProp("r1"))));
                    JSVal sv = r->getProp(v, r->internProp("stops"));
                    if (isTag(sv, TAG_ARR)) {
                        JSArray* arr = asPtr<JSArray>(sv);
                        for (u32 i = 0; i < arr->len; ++i) {
                            if (!isTag(arr->data[i], TAG_ARR)) continue;
                            JSArray* stp = asPtr<JSArray>(arr->data[i]);
                            if (stp->len >= 2) {
                                Color col;
                                if (parse_css_color(r->toString(stp->data[1]), col))
                                    g.stops.emplace_back(static_cast<float>(toNumber(stp->data[0])), col);
                            }
                        }
                    }
                    std::sort(g.stops.begin(), g.stops.end(),
                              [](const auto& x, const auto& y) { return x.first < y.first; });
                    if (is_fill) c.set_fill_gradient(g); else c.set_stroke_gradient(g);
                    return;
                }
            }
            Color col;
            if (parse_css_color(r->toString(v), col)) {
                if (is_fill) c.set_fill_color(col); else c.set_stroke_color(col);
            }
        };

        bool mutated = created;
        if (op == "fillStyle" && argc >= 3) parse_style(a[2], true);
        else if (op == "strokeStyle" && argc >= 3) parse_style(a[2], false);
        else if (op == "globalAlpha") c.set_global_alpha(num(2, 1.0f));
        else if (op == "lineWidth") c.set_line_width(num(2, 1.0f));
        else if (op == "font" && argc >= 3) c.set_font(r->toString(a[2]));
        else if (op == "textAlign" && argc >= 3) c.set_text_align(r->toString(a[2]));
        else if (op == "textBaseline" && argc >= 3) c.set_text_baseline(r->toString(a[2]));
        else if (op == "fillRect") { c.fill_rect(num(2), num(3), num(4), num(5)); mutated = true; }
        else if (op == "strokeRect") { c.stroke_rect(num(2), num(3), num(4), num(5)); mutated = true; }
        else if (op == "clearRect") { c.clear_rect(num(2), num(3), num(4), num(5)); mutated = true; }
        else if (op == "beginPath") c.begin_path();
        else if (op == "closePath") c.close_path();
        else if (op == "moveTo") c.move_to(num(2), num(3));
        else if (op == "lineTo") c.line_to(num(2), num(3));
        else if (op == "quadraticCurveTo") c.quadratic_curve_to(num(2), num(3), num(4), num(5));
        else if (op == "bezierCurveTo") c.bezier_curve_to(num(2), num(3), num(4), num(5), num(6), num(7));
        else if (op == "arc") c.arc(num(2), num(3), num(4), num(5), num(6), argc >= 8 && isTruthy(a[7]));
        else if (op == "ellipse") c.ellipse(num(2), num(3), num(4), num(5), num(6), num(7), num(8), argc >= 10 && isTruthy(a[9]));
        else if (op == "rect") c.rect(num(2), num(3), num(4), num(5));
        else if (op == "roundRect") c.round_rect(num(2), num(3), num(4), num(5), num(6));
        else if (op == "fill") { c.fill(argc >= 3 && isTruthy(a[2])); mutated = true; }
        else if (op == "stroke") { c.stroke(); mutated = true; }
        else if (op == "save") c.save();
        else if (op == "restore") c.restore();
        else if (op == "translate") c.translate(num(2), num(3));
        else if (op == "scale") c.scale(num(2, 1.0f), num(3, 1.0f));
        else if (op == "rotate") c.rotate(num(2));
        else if (op == "transform") c.transform(num(2, 1.0f), num(3), num(4), num(5, 1.0f), num(6), num(7));
        else if (op == "setTransform") c.set_transform(num(2, 1.0f), num(3), num(4), num(5, 1.0f), num(6), num(7));
        else if (op == "resetTransform") c.reset_transform();
        else if (op == "getTransform") {
            auto m = c.current_transform();
            JSObject* o = r->newObject(0, r->objProto);
            r->setObjProp(o, r->internProp("a"), fromNum(m.a));
            r->setObjProp(o, r->internProp("b"), fromNum(m.b));
            r->setObjProp(o, r->internProp("c"), fromNum(m.c));
            r->setObjProp(o, r->internProp("d"), fromNum(m.d));
            r->setObjProp(o, r->internProp("e"), fromNum(m.e));
            r->setObjProp(o, r->internProp("f"), fromNum(m.f));
            return fromPtr(TAG_OBJ, o);
        } else if (op == "measureText" && argc >= 3) {
            if (!br->canvas_fonts) br->canvas_fonts = std::make_shared<FontEngine>();
            return fromNum(c.measure_text(r->toString(a[2]), *br->canvas_fonts));
        } else if (op == "fillText" && argc >= 5) {
            if (!br->canvas_fonts) br->canvas_fonts = std::make_shared<FontEngine>();
            c.fill_text(r->toString(a[2]), num(3), num(4), *br->canvas_fonts);
            mutated = true;
        } else if (op == "drawImage" && argc >= 11) {
            Node* src_node = unwrap_node(r, a[2]);
            if (!src_node && isTag(a[2], TAG_OBJ)) {
                JSVal inner = r->getProp(a[2], r->internProp("__brwsr_node"));
                src_node = unwrap_node(r, inner);
            }
            if (src_node) sync_webgl_node(br, src_node);
            if (src_node && (!src_node->media_image || !src_node->media_image->valid()) &&
                src_node->is_element() && src_node->tag == "img" &&
                br->image_loader && *br->image_loader) {
                std::string_view raw_src = src_node->attr("src");
                if (raw_src.empty()) raw_src = src_node->attr("data-resolved-src");
                if (!raw_src.empty()) {
                    int iw = 0, ih = 0;
                    const double t_io0 = vmNowMs();
                    (*br->image_loader)(src_node, raw_src, iw, ih);
                    const double io_ms = vmNowMs() - t_io0;
                    if (r->execDeadlineMs > 0.0 && io_ms > 0.0) r->execDeadlineMs += io_ms;
                }
            }
            if (src_node && src_node->media_image && src_node->media_image->valid()) {
                const float iw = static_cast<float>(src_node->media_image->width);
                const float ih = static_cast<float>(src_node->media_image->height);
                const float sx = (a[3] == JS_UNDEF) ? 0.0f : num(3);
                const float sy = (a[4] == JS_UNDEF) ? 0.0f : num(4);
                const float sw = (a[5] == JS_UNDEF) ? iw   : num(5);
                const float sh = (a[6] == JS_UNDEF) ? ih   : num(6);
                const float dx = num(7);
                const float dy = num(8);
                const float dw = (a[9] == JS_UNDEF)  ? iw   : num(9);
                const float dh = (a[10] == JS_UNDEF) ? ih   : num(10);
                if (src_node->media_image.get() == c.image().get()) {
                    Image copy = *src_node->media_image;
                    c.draw_image(copy, sx, sy, sw, sh, dx, dy, dw, dh);
                } else {
                    c.draw_image(*src_node->media_image, sx, sy, sw, sh, dx, dy, dw, dh);
                }
                mutated = true;
            }
        } else if (op == "getImageData" && argc >= 6) {
            std::vector<uint8_t> buf;
            c.get_image_data(static_cast<int>(num(2)), static_cast<int>(num(3)),
                             static_cast<int>(num(4)), static_cast<int>(num(5)), buf);
            JSTypedArray* ta = r->newTypedArray(TA_U8C, static_cast<u32>(buf.size()));
            if (ta && ta->data && !buf.empty())
                std::memcpy(ta->data, buf.data(), buf.size());
            return fromPtr(TAG_TYPED, ta);
        } else if (op == "putImageData" && argc >= 7) {
            int pw = static_cast<int>(num(3)), ph = static_cast<int>(num(4));
            int dx = static_cast<int>(num(5)), dy = static_cast<int>(num(6));
            if (pw > 0 && ph > 0) {
                size_t need = static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4;
                std::vector<uint8_t> buf;
                if (extract_bytes_val(r, a[2], buf) && buf.size() >= need) {
                    c.put_image_data(buf.data(), pw, ph, dx, dy);
                    mutated = true;
                } else if (isTag(a[2], TAG_OBJ)) {
                    buf.assign(need, 0);
                    for (size_t i = 0; i < need; ++i) {
                        JSVal bv = r->getProp(a[2], r->internProp(std::to_string(i)));
                        if (bv != JS_UNDEF) buf[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(toNumber(bv)), 0, 255));
                    }
                    c.put_image_data(buf.data(), pw, ph, dx, dy);
                    mutated = true;
                }
            }
        } else if (op == "toDataURL") {
            return fromPtr(TAG_STR, r->newString(c.to_data_url_png()));
        }
        if (mutated) {
            br->doc->dirty_paint = true;
            if (created) br->doc->dirty_layout = true;
        }
        return JS_UNDEF;
    }, "__brwsr_canvas_op");

    rt->globals[rt->internGlobal("__brwsr_webgl_op")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2) return JS_UNDEF;
        Node* n = unwrap_node(r, a[0]);
        if (!n) return JS_UNDEF;
        std::string op = r->toString(a[1]);

        int cw = 300, ch = 150;
        if (n->has_attr("width")) { int v = std::atoi(std::string(n->attr("width")).c_str()); if (v > 0) cw = std::clamp(v, 1, 4096); }
        if (n->has_attr("height")) { int v = std::atoi(std::string(n->attr("height")).c_str()); if (v > 0) ch = std::clamp(v, 1, 4096); }

        if (op == "init") {
            bool want_webgl2 = (argc >= 3 && isTruthy(a[2]));
            auto& ctx_ptr = br->webgl_contexts[n->id];
            if (!ctx_ptr) {
                ctx_ptr = std::make_unique<WebGLContext>(cw, ch, want_webgl2);
                if (want_webgl2 && !ctx_ptr->is_webgl2()) {
                    br->webgl_contexts.erase(n->id);
                    return JS_FALSE;
                }
                n->media_image = ctx_ptr->image();
                if (br->doc) {
                    br->doc->dirty_paint = true;
                    br->doc->dirty_layout = true;
                }
            } else {
                if (want_webgl2 && !ctx_ptr->is_webgl2()) return JS_FALSE;
                if (ctx_ptr->width() != cw || ctx_ptr->height() != ch) {
                    ctx_ptr->resize(cw, ch);
                    n->media_image = ctx_ptr->image();
                    br->dirty_webgl_nodes.erase(n->id);
                    if (br->doc) br->doc->dirty_paint = true;
                }
            }
            return JS_TRUE;
        }

        auto& ctx_ptr = br->webgl_contexts[n->id];
        bool resized = false;
        if (!ctx_ptr) {
            ctx_ptr = std::make_unique<WebGLContext>(cw, ch, false);
            n->media_image = ctx_ptr->image();
            resized = true;
        } else if (ctx_ptr->width() != cw || ctx_ptr->height() != ch) {
            ctx_ptr->resize(cw, ch);
            n->media_image = ctx_ptr->image();
            br->dirty_webgl_nodes.erase(n->id);
            resized = true;
        }
        if (resized && br->doc) br->doc->dirty_paint = true;
        WebGLContext& gl = *ctx_ptr;

        auto has_arg = [&](u32 idx) -> bool {
            return idx < argc && a[idx] != JS_UNDEF && a[idx] != JS_NULL;
        };
        auto num = [&](u32 idx, float def = 0.0f) -> float {
            return has_arg(idx) ? static_cast<float>(toNumber(a[idx])) : def;
        };
        auto inum = [&](u32 idx, int def = 0) -> int {
            return has_arg(idx) ? static_cast<int>(toNumber(a[idx])) : def;
        };
        auto i64num = [&](u32 idx, int64_t def = 0) -> int64_t {
            return has_arg(idx) ? static_cast<int64_t>(toNumber(a[idx])) : def;
        };
        auto unum = [&](u32 idx, uint32_t def = 0) -> uint32_t {
            if (!has_arg(idx)) return def;
            double d = toNumber(a[idx]);
            if (!std::isfinite(d)) return def;
            if (d < 0.0) return static_cast<uint32_t>(static_cast<int64_t>(d));
            return static_cast<uint32_t>(d);
        };
        auto id_arg = [&](u32 idx) -> uint32_t {
            if (!has_arg(idx)) return 0;
            JSVal v = a[idx];
            if (isNum(v)) {
                double d = asNum(v);
                return (std::isfinite(d) && d > 0.0) ? static_cast<uint32_t>(d) : 0u;
            }
            if (isTag(v, TAG_OBJ)) {
                JSVal iv = r->getProp(v, r->internProp("_id"));
                if (iv == JS_UNDEF) iv = r->getProp(v, r->internProp("_glId"));
                if (isNum(iv)) {
                    double d = asNum(iv);
                    return (std::isfinite(d) && d > 0.0) ? static_cast<uint32_t>(d) : 0u;
                }
            }
            return 0u;
        };
        auto loc_arg = [&](u32 idx) -> int {
            if (!has_arg(idx)) return -1;
            JSVal v = a[idx];
            if (isNum(v)) return static_cast<int>(asNum(v));
            if (isTag(v, TAG_OBJ)) {
                JSVal lv = r->getProp(v, r->internProp("_loc"));
                if (isNum(lv)) return static_cast<int>(asNum(lv));
            }
            return -1;
        };
        auto ta_valid_len = [](const JSTypedArray* ta) -> u32 {
            if (!ta || !ta->data) return 0;
            if (ta->bufferObj) {
                auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(ta->bufferObj);
                if (!ab || ab->detached || !ab->data || ta->byteOffset > ab->byteLen) return 0;
                u32 esz = taElemSize(ta->kind);
                u32 avail = static_cast<u32>((ab->byteLen - ta->byteOffset) / esz);
                return std::min(ta->len, avail);
            }
            return ta->len;
        };
        auto ta_read_double = [](const JSTypedArray* ta, u32 idx) -> double {
            const uint8_t* p = static_cast<const uint8_t*>(ta->data) + static_cast<size_t>(idx) * taElemSize(ta->kind);
            switch (ta->kind) {
            case TA_F32: { float v; std::memcpy(&v, p, 4); return static_cast<double>(v); }
            case TA_F64: { double v; std::memcpy(&v, p, 8); return v; }
            case TA_I32: { int32_t v; std::memcpy(&v, p, 4); return static_cast<double>(v); }
            case TA_U32: { uint32_t v; std::memcpy(&v, p, 4); return static_cast<double>(v); }
            case TA_I16: { int16_t v; std::memcpy(&v, p, 2); return static_cast<double>(v); }
            case TA_U16: { uint16_t v; std::memcpy(&v, p, 2); return static_cast<double>(v); }
            case TA_I8:  { int8_t v; std::memcpy(&v, p, 1); return static_cast<double>(v); }
            case TA_U8:
            case TA_U8C: return static_cast<double>(p[0]);
            case TA_I64: { int64_t v; std::memcpy(&v, p, 8); return static_cast<double>(v); }
            case TA_U64: { uint64_t v; std::memcpy(&v, p, 8); return static_cast<double>(v); }
            default:     return 0.0;
            }
        };
        auto view_bytes = [&](JSVal v, const uint8_t*& ptr, size_t& byte_len, size_t& elem_size) -> bool {
            ptr = nullptr; byte_len = 0; elem_size = 1;
            if (isTag(v, TAG_TYPED)) {
                JSTypedArray* ta = asPtr<JSTypedArray>(v);
                u32 len = ta_valid_len(ta);
                if (!ta || !ta->data) return false;
                elem_size = taElemSize(ta->kind);
                ptr = static_cast<const uint8_t*>(ta->data);
                byte_len = static_cast<size_t>(len) * elem_size;
                return true;
            }
            if (isTag(v, TAG_OBJ)) {
                JSObject* o = asPtr<JSObject>(v);
                if (auto* dv = asNative<JSDataView, NK_DATAVIEW>(o)) {
                    if (!dv->bufferObj) return false;
                    auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(dv->bufferObj);
                    if (!ab || ab->detached || !ab->data || dv->byteOffset > ab->byteLen) return false;
                    size_t avail = static_cast<size_t>(ab->byteLen - dv->byteOffset);
                    ptr = ab->data + dv->byteOffset;
                    byte_len = std::min(static_cast<size_t>(dv->byteLen), avail);
                    elem_size = 1;
                    return true;
                }
                if (auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(o)) {
                    if (ab->detached) return false;
                    ptr = ab->data;
                    byte_len = ab->byteLen;
                    elem_size = 1;
                    return true;
                }
            }
            return false;
        };
        auto mut_view_bytes = [&](JSVal v, uint8_t*& ptr, size_t& byte_len, size_t& elem_size) -> bool {
            ptr = nullptr; byte_len = 0; elem_size = 1;
            if (isTag(v, TAG_TYPED)) {
                JSTypedArray* ta = asPtr<JSTypedArray>(v);
                u32 len = ta_valid_len(ta);
                if (!ta || !ta->data) return false;
                elem_size = taElemSize(ta->kind);
                ptr = static_cast<uint8_t*>(ta->data);
                byte_len = static_cast<size_t>(len) * elem_size;
                return true;
            }
            if (isTag(v, TAG_OBJ)) {
                JSObject* o = asPtr<JSObject>(v);
                if (auto* dv = asNative<JSDataView, NK_DATAVIEW>(o)) {
                    if (!dv->bufferObj) return false;
                    auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(dv->bufferObj);
                    if (!ab || ab->detached || !ab->data || dv->byteOffset > ab->byteLen) return false;
                    size_t avail = static_cast<size_t>(ab->byteLen - dv->byteOffset);
                    ptr = ab->data + dv->byteOffset;
                    byte_len = std::min(static_cast<size_t>(dv->byteLen), avail);
                    elem_size = 1;
                    return true;
                }
                if (auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(o)) {
                    if (ab->detached) return false;
                    ptr = ab->data;
                    byte_len = ab->byteLen;
                    elem_size = 1;
                    return true;
                }
            }
            return false;
        };
        auto slice_bytes = [](const uint8_t*& ptr, size_t& byte_len, size_t elem_size, size_t src_off, size_t src_len) -> bool {
            size_t off_b = src_off * elem_size;
            if (off_b > byte_len) return false;
            ptr += off_b;
            byte_len -= off_b;
            if (src_len > 0) {
                size_t req_b = src_len * elem_size;
                if (req_b < byte_len) byte_len = req_b;
            }
            return true;
        };
        auto extract_floats = [&](JSVal v, size_t src_off, size_t src_len,
                                  const float*& out_ptr, size_t& out_count, std::vector<float>& scratch) -> bool {
            out_ptr = nullptr; out_count = 0;
            if (isTag(v, TAG_TYPED)) {
                JSTypedArray* ta = asPtr<JSTypedArray>(v);
                u32 total = ta_valid_len(ta);
                if (src_off >= total) return false;
                size_t count = total - src_off;
                if (src_len > 0 && src_len < count) count = src_len;
                if (ta->kind == TA_F32) {
                    out_ptr = static_cast<const float*>(ta->data) + src_off;
                    out_count = count;
                    return true;
                }
                scratch.resize(count);
                for (size_t i = 0; i < count; ++i)
                    scratch[i] = static_cast<float>(ta_read_double(ta, static_cast<u32>(src_off + i)));
                out_ptr = scratch.data();
                out_count = count;
                return true;
            }
            if (isTag(v, TAG_ARR)) {
                JSArray* arr = asPtr<JSArray>(v);
                if (src_off >= arr->len) return false;
                size_t count = arr->len - src_off;
                if (src_len > 0 && src_len < count) count = src_len;
                scratch.resize(count);
                for (size_t i = 0; i < count; ++i)
                    scratch[i] = static_cast<float>(toNumber(arr->data[src_off + i]));
                out_ptr = scratch.data();
                out_count = count;
                return true;
            }
            return false;
        };
        auto extract_ints = [&](JSVal v, size_t src_off, size_t src_len,
                                const int32_t*& out_ptr, size_t& out_count, std::vector<int32_t>& scratch) -> bool {
            out_ptr = nullptr; out_count = 0;
            if (isTag(v, TAG_TYPED)) {
                JSTypedArray* ta = asPtr<JSTypedArray>(v);
                u32 total = ta_valid_len(ta);
                if (src_off >= total) return false;
                size_t count = total - src_off;
                if (src_len > 0 && src_len < count) count = src_len;
                if (ta->kind == TA_I32) {
                    out_ptr = static_cast<const int32_t*>(ta->data) + src_off;
                    out_count = count;
                    return true;
                }
                scratch.resize(count);
                for (size_t i = 0; i < count; ++i)
                    scratch[i] = static_cast<int32_t>(ta_read_double(ta, static_cast<u32>(src_off + i)));
                out_ptr = scratch.data();
                out_count = count;
                return true;
            }
            if (isTag(v, TAG_ARR)) {
                JSArray* arr = asPtr<JSArray>(v);
                if (src_off >= arr->len) return false;
                size_t count = arr->len - src_off;
                if (src_len > 0 && src_len < count) count = src_len;
                scratch.resize(count);
                for (size_t i = 0; i < count; ++i)
                    scratch[i] = static_cast<int32_t>(toNumber(arr->data[src_off + i]));
                out_ptr = scratch.data();
                out_count = count;
                return true;
            }
            return false;
        };
        auto extract_uints = [&](JSVal v, size_t src_off, size_t src_len,
                                 const uint32_t*& out_ptr, size_t& out_count, std::vector<uint32_t>& scratch) -> bool {
            out_ptr = nullptr; out_count = 0;
            if (isTag(v, TAG_TYPED)) {
                JSTypedArray* ta = asPtr<JSTypedArray>(v);
                u32 total = ta_valid_len(ta);
                if (src_off >= total) return false;
                size_t count = total - src_off;
                if (src_len > 0 && src_len < count) count = src_len;
                if (ta->kind == TA_U32) {
                    out_ptr = static_cast<const uint32_t*>(ta->data) + src_off;
                    out_count = count;
                    return true;
                }
                scratch.resize(count);
                for (size_t i = 0; i < count; ++i) {
                    double d = ta_read_double(ta, static_cast<u32>(src_off + i));
                    scratch[i] = (d < 0.0) ? static_cast<uint32_t>(static_cast<int64_t>(d)) : static_cast<uint32_t>(d);
                }
                out_ptr = scratch.data();
                out_count = count;
                return true;
            }
            if (isTag(v, TAG_ARR)) {
                JSArray* arr = asPtr<JSArray>(v);
                if (src_off >= arr->len) return false;
                size_t count = arr->len - src_off;
                if (src_len > 0 && src_len < count) count = src_len;
                scratch.resize(count);
                for (size_t i = 0; i < count; ++i) {
                    double d = toNumber(arr->data[src_off + i]);
                    scratch[i] = (d < 0.0) ? static_cast<uint32_t>(static_cast<int64_t>(d)) : static_cast<uint32_t>(d);
                }
                out_ptr = scratch.data();
                out_count = count;
                return true;
            }
            return false;
        };
        auto extract_dom_rgba = [&](JSVal src, int& out_w, int& out_h,
                                    const uint8_t*& out_rgba, std::vector<uint8_t>& scratch) -> bool {
            out_w = 0; out_h = 0; out_rgba = nullptr;
            Node* sn = unwrap_node(r, src);
            if (!sn && isTag(src, TAG_OBJ)) {
                JSVal inner = r->getProp(src, r->internProp("__brwsr_node"));
                sn = unwrap_node(r, inner);
            }
            if (sn) {
                sync_webgl_node(br, sn);
                if (sn->media_image && sn->media_image->valid()) {
                    out_w = sn->media_image->width;
                    out_h = sn->media_image->height;
                    out_rgba = sn->media_image->rgba.data();
                    return true;
                }
                if (sn->is_element() && sn->tag == "canvas") {
                    int sw = 300, sh = 150;
                    if (sn->has_attr("width")) { int v = std::atoi(std::string(sn->attr("width")).c_str()); if (v > 0) sw = std::clamp(v, 1, 4096); }
                    if (sn->has_attr("height")) { int v = std::atoi(std::string(sn->attr("height")).c_str()); if (v > 0) sh = std::clamp(v, 1, 4096); }
                    scratch.assign(static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4u, 0);
                    out_w = sw; out_h = sh; out_rgba = scratch.data();
                    return true;
                }
                return false;
            }
            if (isTag(src, TAG_OBJ)) {
                JSVal dv = r->getProp(src, r->internProp("data"));
                JSVal wv = r->getProp(src, r->internProp("width"));
                JSVal hv = r->getProp(src, r->internProp("height"));
                int iw = isNum(wv) ? static_cast<int>(asNum(wv)) : 0;
                int ih = isNum(hv) ? static_cast<int>(asNum(hv)) : 0;
                if (iw > 0 && ih > 0 && iw <= 16384 && ih <= 16384) {
                    size_t need = static_cast<size_t>(iw) * static_cast<size_t>(ih) * 4u;
                    const uint8_t* p = nullptr;
                    size_t blen = 0, esz = 1;
                    if (view_bytes(dv, p, blen, esz) && p && blen >= need) {
                        out_w = iw; out_h = ih; out_rgba = p;
                        return true;
                    }
                    if (extract_bytes_val(r, dv, scratch) && scratch.size() >= need) {
                        out_w = iw; out_h = ih; out_rgba = scratch.data();
                        return true;
                    }
                }
            }
            return false;
        };
        auto convert_rgba_fmt = [](int w, int h, const uint8_t* rgba, uint32_t format,
                                   std::vector<uint8_t>& conv, const uint8_t*& out_ptr, size_t& out_len) {
            const size_t px_count = static_cast<size_t>(w) * static_cast<size_t>(h);
            if (format == 0x1907u) { // RGB
                conv.resize(px_count * 3u);
                for (size_t i = 0; i < px_count; ++i) {
                    conv[i * 3u + 0] = rgba[i * 4u + 0];
                    conv[i * 3u + 1] = rgba[i * 4u + 1];
                    conv[i * 3u + 2] = rgba[i * 4u + 2];
                }
                out_ptr = conv.data(); out_len = conv.size();
            } else if (format == 0x1906u) { // ALPHA
                conv.resize(px_count);
                for (size_t i = 0; i < px_count; ++i) conv[i] = rgba[i * 4u + 3];
                out_ptr = conv.data(); out_len = conv.size();
            } else if (format == 0x1903u || format == 0x1909u) { // RED / LUMINANCE
                conv.resize(px_count);
                for (size_t i = 0; i < px_count; ++i) conv[i] = rgba[i * 4u + 0];
                out_ptr = conv.data(); out_len = conv.size();
            } else if (format == 0x8227u) { // RG
                conv.resize(px_count * 2u);
                for (size_t i = 0; i < px_count; ++i) {
                    conv[i * 2u + 0] = rgba[i * 4u + 0];
                    conv[i * 2u + 1] = rgba[i * 4u + 1];
                }
                out_ptr = conv.data(); out_len = conv.size();
            } else if (format == 0x190Au) { // LUMINANCE_ALPHA
                conv.resize(px_count * 2u);
                for (size_t i = 0; i < px_count; ++i) {
                    conv[i * 2u + 0] = rgba[i * 4u + 0];
                    conv[i * 2u + 1] = rgba[i * 4u + 3];
                }
                out_ptr = conv.data(); out_len = conv.size();
            } else {
                out_ptr = rgba; out_len = px_count * 4u;
            }
        };

        bool drew = false;

        // Context info & queries
        if (op == "drawingBufferWidth") return fromNum(static_cast<double>(gl.width()));
        if (op == "drawingBufferHeight") return fromNum(static_cast<double>(gl.height()));
        if (op == "getError") return fromNum(static_cast<double>(gl.get_error()));
        if (op == "isEnabled") return gl.is_enabled(unum(2)) ? JS_TRUE : JS_FALSE;
        if (op == "getSupportedExtensions") {
            auto exts = gl.get_supported_extensions();
            JSArray* arr = r->newArray(static_cast<u32>(exts.size()));
            JSVal root = fromPtr(TAG_ARR, arr);
            GcFrame gf{r->gcTop, &root, 1};
            r->gcTop = &gf;
            arr->len = static_cast<u32>(exts.size());
            arr->flags |= ARR_HAS_HEAP;
            for (size_t i = 0; i < exts.size(); ++i)
                arr->data[i] = fromPtr(TAG_STR, r->newString(exts[i]));
            r->gcTop = gf.prev;
            return root;
        }
        if (op == "getParameter") {
            uint32_t pname = unum(2);
            switch (pname) {
            case 0x1F00u: case 0x1F01u: case 0x1F02u: case 0x8B8Cu:
            case 0x9245u: case 0x9246u:
                return fromPtr(TAG_STR, r->newString(gl.get_string_param(pname)));
            case 0x0BE2u: case 0x0B44u: case 0x0B71u: case 0x0BD0u:
            case 0x8037u: case 0x809Eu: case 0x80A0u: case 0x0C11u:
            case 0x0B90u: case 0x8C89u:
                return gl.is_enabled(pname) ? JS_TRUE : JS_FALSE;
            case 0x0B72u: case 0x80ABu: case 0x9240u: case 0x9241u: {
                int out[4] = {}; int cnt = 0;
                bool ok = gl.get_int_param(pname, out, cnt);
                return (ok ? (out[0] != 0) : (pname == 0x0B72u)) ? JS_TRUE : JS_FALSE;
            }
            case 0x0C23u: { // COLOR_WRITEMASK -> [bool, bool, bool, bool]
                int out[4] = {1, 1, 1, 1}; int cnt = 4;
                gl.get_int_param(pname, out, cnt);
                JSArray* arr = r->newArray(4);
                arr->len = 4;
                for (int i = 0; i < 4; ++i) arr->data[i] = out[i] ? JS_TRUE : JS_FALSE;
                return fromPtr(TAG_ARR, arr);
            }
            case 0x0BA2u: case 0x0C10u: case 0x0D3Au: { // Int32Array
                int out[4] = {}; int cnt = (pname == 0x0D3Au) ? 2 : 4;
                gl.get_int_param(pname, out, cnt);
                if (cnt <= 0) cnt = (pname == 0x0D3Au) ? 2 : 4;
                JSTypedArray* ta = r->newTypedArray(TA_I32, static_cast<u32>(cnt));
                if (ta && ta->data) {
                    int32_t tmp[4];
                    for (int i = 0; i < cnt && i < 4; ++i) tmp[i] = static_cast<int32_t>(out[i]);
                    std::memcpy(ta->data, tmp, static_cast<size_t>(cnt) * sizeof(int32_t));
                }
                return fromPtr(TAG_TYPED, ta);
            }
            case 0x0C22u: case 0x8005u: case 0x0B70u: case 0x846Eu: case 0x846Du: { // Float32Array
                float out[4] = {}; int cnt = (pname == 0x0C22u || pname == 0x8005u) ? 4 : 2;
                gl.get_float_param(pname, out, cnt);
                if (cnt <= 0) cnt = (pname == 0x0C22u || pname == 0x8005u) ? 4 : 2;
                JSTypedArray* ta = r->newTypedArray(TA_F32, static_cast<u32>(cnt));
                if (ta && ta->data) std::memcpy(ta->data, out, static_cast<size_t>(cnt) * sizeof(float));
                return fromPtr(TAG_TYPED, ta);
            }
            case 0x0B73u: case 0x0B21u: case 0x8038u: case 0x2A00u:
            case 0x80AAu: case 0x84FFu: case 0x84FDu: { // Float scalar
                float out[4] = {}; int cnt = 1;
                if (gl.get_float_param(pname, out, cnt)) return fromNum(static_cast<double>(out[0]));
                if (pname == 0x0B73u || pname == 0x0B21u || pname == 0x80AAu || pname == 0x84FFu) return fromNum(1.0);
                return fromNum(0.0);
            }
            default: {
                int out[4] = {}; int cnt = 1;
                if (gl.get_int_param(pname, out, cnt)) {
                    if (pname == 0x0B98u || pname == 0x8CA5u || pname == 0x0B93u || pname == 0x8CA4u)
                        return fromNum(static_cast<double>(static_cast<uint32_t>(out[0])));
                    return fromNum(static_cast<double>(out[0]));
                }
                switch (pname) {
                case 0x8A30u: return fromNum(16384.0); // MAX_UNIFORM_BLOCK_SIZE
                case 0x8A34u: return fromNum(256.0);   // UNIFORM_BUFFER_OFFSET_ALIGNMENT
                case 0x80E8u: case 0x80E9u: return fromNum(65536.0); // MAX_ELEMENTS_VERTICES / INDICES
                case 0x8D57u: return fromNum(4.0);     // MAX_SAMPLES
                case 0x0B98u: case 0x8CA5u: case 0x0B93u: case 0x8CA4u: return fromNum(4294967295.0);
                case 0x8B9Au: return fromNum(static_cast<double>(0x1401u)); // IMPLEMENTATION_COLOR_READ_TYPE = UNSIGNED_BYTE
                case 0x8B9Bu: return fromNum(static_cast<double>(0x1908u)); // IMPLEMENTATION_COLOR_READ_FORMAT = RGBA
                default: return fromNum(0.0);
                }
            }
            }
        }

        // Viewport, scissor, clear & state
        if (op == "viewport") gl.viewport(inum(2), inum(3), inum(4, cw), inum(5, ch));
        else if (op == "scissor") gl.scissor(inum(2), inum(3), inum(4), inum(5));
        else if (op == "clearColor") gl.clear_color(num(2), num(3), num(4), num(5, 1.0f));
        else if (op == "clearDepth") gl.clear_depth(num(2, 1.0f));
        else if (op == "clearStencil") gl.clear_stencil(inum(2));
        else if (op == "clear") { gl.clear(unum(2)); drew = true; }
        else if (op == "clearBufferfv") {
            const float* ptr = nullptr; size_t cnt = 0; std::vector<float> tmp;
            if (extract_floats(a[4], unum(5), 0, ptr, cnt, tmp) && cnt > 0) {
                float vals[4] = {0, 0, 0, 0};
                for (size_t i = 0; i < 4 && i < cnt; ++i) vals[i] = ptr[i];
                gl.clear_buffer_fv(unum(2), inum(3), vals);
                drew = true;
            }
        } else if (op == "clearBufferiv") {
            const int32_t* ptr = nullptr; size_t cnt = 0; std::vector<int32_t> tmp;
            if (extract_ints(a[4], unum(5), 0, ptr, cnt, tmp) && cnt > 0) {
                int32_t vals[4] = {0, 0, 0, 0};
                for (size_t i = 0; i < 4 && i < cnt; ++i) vals[i] = ptr[i];
                gl.clear_buffer_iv(unum(2), inum(3), vals);
                drew = true;
            }
        } else if (op == "clearBufferuiv") {
            const uint32_t* ptr = nullptr; size_t cnt = 0; std::vector<uint32_t> tmp;
            if (extract_uints(a[4], unum(5), 0, ptr, cnt, tmp) && cnt > 0) {
                uint32_t vals[4] = {0, 0, 0, 0};
                for (size_t i = 0; i < 4 && i < cnt; ++i) vals[i] = ptr[i];
                gl.clear_buffer_uiv(unum(2), inum(3), vals);
                drew = true;
            }
        } else if (op == "clearBufferfi") {
            gl.clear_buffer_fi(unum(2), inum(3), num(4), inum(5));
            drew = true;
        }
        else if (op == "enable") gl.enable(unum(2));
        else if (op == "disable") gl.disable(unum(2));
        else if (op == "blendFunc") gl.blend_func(unum(2), unum(3));
        else if (op == "blendFuncSeparate") gl.blend_func_separate(unum(2), unum(3), unum(4), unum(5));
        else if (op == "blendEquation") gl.blend_equation(unum(2));
        else if (op == "blendEquationSeparate") gl.blend_equation_separate(unum(2), unum(3));
        else if (op == "blendColor") gl.blend_color(num(2), num(3), num(4), num(5));
        else if (op == "depthFunc") gl.depth_func(unum(2));
        else if (op == "depthMask") gl.depth_mask(has_arg(2) && isTruthy(a[2]));
        else if (op == "depthRange") gl.depth_range(num(2, 0.0f), num(3, 1.0f));
        else if (op == "colorMask") gl.color_mask(isTruthy(a[2]), isTruthy(a[3]), isTruthy(a[4]), isTruthy(a[5]));
        else if (op == "cullFace") gl.cull_face(unum(2));
        else if (op == "frontFace") gl.front_face(unum(2));
        else if (op == "lineWidth") gl.line_width(num(2, 1.0f));
        else if (op == "polygonOffset") gl.polygon_offset(num(2), num(3));
        else if (op == "stencilFunc") gl.stencil_func(unum(2), inum(3), unum(4));
        else if (op == "stencilFuncSeparate") gl.stencil_func_separate(unum(2), unum(3), inum(4), unum(5));
        else if (op == "stencilOp") gl.stencil_op(unum(2), unum(3), unum(4));
        else if (op == "stencilOpSeparate") gl.stencil_op_separate(unum(2), unum(3), unum(4), unum(5));
        else if (op == "stencilMask") gl.stencil_mask(unum(2));
        else if (op == "stencilMaskSeparate") gl.stencil_mask_separate(unum(2), unum(3));
        else if (op == "sampleCoverage") gl.sample_coverage(num(2, 1.0f), has_arg(3) && isTruthy(a[3]));
        else if (op == "hint") gl.hint(unum(2), unum(3));
        else if (op == "flush") gl.flush();
        else if (op == "finish") gl.finish();

        // Buffers & VAOs
        else if (op == "createBuffer") return fromNum(static_cast<double>(gl.create_buffer()));
        else if (op == "deleteBuffer") gl.delete_buffer(id_arg(2));
        else if (op == "bindBuffer") gl.bind_buffer(unum(2), id_arg(3));
        else if (op == "bufferData") {
            uint32_t target = unum(2);
            uint32_t usage = unum(4, 0x88E4u);
            if (!has_arg(3)) {
                gl.buffer_data(target, nullptr, 0, usage);
            } else if (isNum(a[3])) {
                int64_t sz = i64num(3, 0);
                if (sz >= 0) gl.buffer_data(target, nullptr, static_cast<size_t>(sz), usage);
            } else {
                const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
                if (view_bytes(a[3], ptr, blen, esz)) {
                    if (slice_bytes(ptr, blen, esz, unum(5), unum(6)))
                        gl.buffer_data(target, ptr, blen, usage);
                } else {
                    std::vector<uint8_t> bytes;
                    if (extract_bytes_val(r, a[3], bytes))
                        gl.buffer_data(target, bytes.data(), bytes.size(), usage);
                }
            }
        } else if (op == "bufferSubData") {
            uint32_t target = unum(2);
            int64_t dst_off = i64num(3, 0);
            const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
            if (has_arg(4) && view_bytes(a[4], ptr, blen, esz)) {
                if (slice_bytes(ptr, blen, esz, unum(5), unum(6)))
                    gl.buffer_sub_data(target, dst_off, ptr, blen);
            } else if (has_arg(4)) {
                std::vector<uint8_t> bytes;
                if (extract_bytes_val(r, a[4], bytes))
                    gl.buffer_sub_data(target, dst_off, bytes.data(), bytes.size());
            }
        } else if (op == "bindBufferBase") gl.bind_buffer_base(unum(2), unum(3), id_arg(4));
        else if (op == "bindBufferRange") gl.bind_buffer_range(unum(2), unum(3), id_arg(4), i64num(5), i64num(6));
        else if (op == "copyBufferSubData") gl.copy_buffer_sub_data(unum(2), unum(3), i64num(4), i64num(5), i64num(6));
        else if (op == "createVertexArray") return fromNum(static_cast<double>(gl.create_vertex_array()));
        else if (op == "deleteVertexArray") gl.delete_vertex_array(id_arg(2));
        else if (op == "bindVertexArray") gl.bind_vertex_array(id_arg(2));

        // Shaders & Programs
        else if (op == "createShader") return fromNum(static_cast<double>(gl.create_shader(unum(2))));
        else if (op == "deleteShader") gl.delete_shader(id_arg(2));
        else if (op == "shaderSource" && has_arg(3)) gl.shader_source(id_arg(2), r->toString(a[3]));
        else if (op == "compileShader") gl.compile_shader(id_arg(2));
        else if (op == "getShaderParameter") return fromNum(static_cast<double>(gl.get_shader_param(id_arg(2), unum(3))));
        else if (op == "getShaderInfoLog") return fromPtr(TAG_STR, r->newString(gl.get_shader_info_log(id_arg(2))));
        else if (op == "getShaderPrecisionFormat") {
            auto fmt = gl.get_shader_precision_format(unum(2), unum(3));
            JSArray* arr = r->newArray(3);
            arr->len = 3;
            arr->data[0] = fromNum(static_cast<double>(fmt.range_min));
            arr->data[1] = fromNum(static_cast<double>(fmt.range_max));
            arr->data[2] = fromNum(static_cast<double>(fmt.precision));
            return fromPtr(TAG_ARR, arr);
        }
        else if (op == "createProgram") return fromNum(static_cast<double>(gl.create_program()));
        else if (op == "deleteProgram") gl.delete_program(id_arg(2));
        else if (op == "attachShader") gl.attach_shader(id_arg(2), id_arg(3));
        else if (op == "detachShader") gl.detach_shader(id_arg(2), id_arg(3));
        else if (op == "linkProgram") gl.link_program(id_arg(2));
        else if (op == "validateProgram") gl.validate_program(id_arg(2));
        else if (op == "useProgram") gl.use_program(id_arg(2));
        else if (op == "getProgramParameter") return fromNum(static_cast<double>(gl.get_program_param(id_arg(2), unum(3))));
        else if (op == "getProgramInfoLog") return fromPtr(TAG_STR, r->newString(gl.get_program_info_log(id_arg(2))));
        else if (op == "bindAttribLocation" && has_arg(4)) gl.bind_attrib_location(id_arg(2), unum(3), r->toString(a[4]));
        else if (op == "getAttribLocation" && has_arg(3)) return fromNum(static_cast<double>(gl.get_attrib_location(id_arg(2), r->toString(a[3]))));
        else if (op == "getUniformLocation" && has_arg(3)) return fromNum(static_cast<double>(gl.get_uniform_location(id_arg(2), r->toString(a[3]))));
        else if (op == "getActiveAttrib") {
            WebGLActiveInfo info;
            if (!gl.get_active_attrib(id_arg(2), unum(3), info)) return JS_NULL;
            JSArray* arr = r->newArray(3);
            JSVal root = fromPtr(TAG_ARR, arr);
            GcFrame gf{r->gcTop, &root, 1};
            r->gcTop = &gf;
            arr->len = 3;
            arr->flags |= ARR_HAS_HEAP;
            arr->data[0] = fromPtr(TAG_STR, r->newString(info.name));
            arr->data[1] = fromNum(static_cast<double>(info.size));
            arr->data[2] = fromNum(static_cast<double>(info.type));
            r->gcTop = gf.prev;
            return root;
        } else if (op == "getActiveUniform") {
            WebGLActiveInfo info;
            if (!gl.get_active_uniform(id_arg(2), unum(3), info)) return JS_NULL;
            JSArray* arr = r->newArray(3);
            JSVal root = fromPtr(TAG_ARR, arr);
            GcFrame gf{r->gcTop, &root, 1};
            r->gcTop = &gf;
            arr->len = 3;
            arr->flags |= ARR_HAS_HEAP;
            arr->data[0] = fromPtr(TAG_STR, r->newString(info.name));
            arr->data[1] = fromNum(static_cast<double>(info.size));
            arr->data[2] = fromNum(static_cast<double>(info.type));
            r->gcTop = gf.prev;
            return root;
        } else if (op == "getUniformBlockIndex" && has_arg(3)) {
            return fromNum(static_cast<double>(gl.get_uniform_block_index(id_arg(2), r->toString(a[3]))));
        } else if (op == "uniformBlockBinding") {
            gl.uniform_block_binding(id_arg(2), unum(3), unum(4));
        } else if (op == "getActiveUniformBlockParameter") {
            return fromNum(static_cast<double>(gl.get_active_uniform_block_param(id_arg(2), unum(3), unum(4))));
        }

        // Vertex attributes
        else if (op == "enableVertexAttribArray") gl.enable_vertex_attrib_array(inum(2));
        else if (op == "disableVertexAttribArray") gl.disable_vertex_attrib_array(inum(2));
        else if (op == "vertexAttribPointer") {
            gl.vertex_attrib_pointer(inum(2), inum(3, 4), unum(4, 0x1406u), has_arg(5) && isTruthy(a[5]), inum(6), inum(7));
        } else if (op == "vertexAttribIPointer") {
            gl.vertex_attrib_i_pointer(inum(2), inum(3, 4), unum(4, 0x1404u), inum(5), inum(6));
        } else if (op == "vertexAttribDivisor") {
            gl.vertex_attrib_divisor(inum(2), unum(3));
        } else if (op == "vertexAttribF") {
            gl.vertex_attrib_f(inum(2), inum(3, 4), num(4), num(5), num(6), num(7, 1.0f));
        }

        // Uniforms
        else if (op == "uniformF") {
            gl.uniform_f(loc_arg(2), inum(3, 4), num(4), num(5), num(6), num(7, 1.0f));
        } else if (op == "uniformI") {
            gl.uniform_i(loc_arg(2), inum(3, 1), inum(4), inum(5), inum(6), inum(7));
        } else if (op == "uniformUi") {
            uint32_t vals[4] = {unum(4), unum(5), unum(6), unum(7)};
            int comps = std::clamp(inum(3, 1), 1, 4);
            gl.uniform_uiv(loc_arg(2), comps, vals, 1);
        } else if (op == "uniformFv") {
            int comps = std::clamp(inum(3, 1), 1, 4);
            const float* ptr = nullptr; size_t cnt = 0; std::vector<float> tmp;
            if (has_arg(4) && extract_floats(a[4], unum(5), unum(6), ptr, cnt, tmp) && cnt >= static_cast<size_t>(comps))
                gl.uniform_fv(loc_arg(2), comps, ptr, cnt / static_cast<size_t>(comps));
        } else if (op == "uniformIv") {
            int comps = std::clamp(inum(3, 1), 1, 4);
            const int32_t* ptr = nullptr; size_t cnt = 0; std::vector<int32_t> tmp;
            if (has_arg(4) && extract_ints(a[4], unum(5), unum(6), ptr, cnt, tmp) && cnt >= static_cast<size_t>(comps))
                gl.uniform_iv(loc_arg(2), comps, ptr, cnt / static_cast<size_t>(comps));
        } else if (op == "uniformUiv") {
            int comps = std::clamp(inum(3, 1), 1, 4);
            const uint32_t* ptr = nullptr; size_t cnt = 0; std::vector<uint32_t> tmp;
            if (has_arg(4) && extract_uints(a[4], unum(5), unum(6), ptr, cnt, tmp) && cnt >= static_cast<size_t>(comps))
                gl.uniform_uiv(loc_arg(2), comps, ptr, cnt / static_cast<size_t>(comps));
        } else if (op == "uniformMat") {
            int cols = std::clamp(inum(3, 4), 2, 4);
            int rows = std::clamp(inum(4, 4), 2, 4);
            bool transpose = has_arg(5) && isTruthy(a[5]);
            const float* ptr = nullptr; size_t cnt = 0; std::vector<float> tmp;
            size_t elems_per_mat = static_cast<size_t>(cols) * static_cast<size_t>(rows);
            if (has_arg(6) && extract_floats(a[6], unum(7), unum(8), ptr, cnt, tmp) && cnt >= elems_per_mat)
                gl.uniform_mat(loc_arg(2), cols, rows, ptr, cnt / elems_per_mat, transpose);
        }

        // Textures, Samplers & PixelStore
        else if (op == "createTexture") return fromNum(static_cast<double>(gl.create_texture()));
        else if (op == "deleteTexture") gl.delete_texture(id_arg(2));
        else if (op == "bindTexture") gl.bind_texture(unum(2), id_arg(3));
        else if (op == "activeTexture") gl.active_texture(unum(2));
        else if (op == "pixelStorei") gl.pixel_store_i(unum(2), inum(3));
        else if (op == "texImage2DDom") {
            uint32_t target = unum(2), ifmt = unum(4), fmt = unum(5), ty = unum(6);
            int level = inum(3);
            int sw = 0, sh = 0;
            const uint8_t* rgba = nullptr;
            std::vector<uint8_t> scratch, conv;
            if (has_arg(7) && extract_dom_rgba(a[7], sw, sh, rgba, scratch) && sw > 0 && sh > 0 && rgba) {
                const uint8_t* out_p = nullptr; size_t out_len = 0;
                convert_rgba_fmt(sw, sh, rgba, fmt, conv, out_p, out_len);
                gl.tex_image_2d_full(target, level, ifmt, sw, sh, 0, fmt, ty, out_p, out_len);
            }
        } else if (op == "texImage2D") {
            uint32_t target = unum(2), ifmt = unum(4), fmt = unum(8), ty = unum(9);
            int level = inum(3), w = inum(5), h = inum(6), border = inum(7);
            if (!has_arg(10)) {
                gl.tex_image_2d_full(target, level, ifmt, w, h, border, fmt, ty, nullptr, 0);
            } else if (isNum(a[10])) {
                if (gl.has_pixel_unpack_buffer()) {
                    uintptr_t off = static_cast<uintptr_t>(std::max<int64_t>(0, i64num(10)));
                    gl.tex_image_2d_full(target, level, ifmt, w, h, border, fmt, ty, reinterpret_cast<const uint8_t*>(off), 0);
                }
            } else {
                const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
                if (view_bytes(a[10], ptr, blen, esz)) {
                    if (slice_bytes(ptr, blen, esz, unum(11), 0))
                        gl.tex_image_2d_full(target, level, ifmt, w, h, border, fmt, ty, ptr, blen);
                } else {
                    int sw = 0, sh = 0;
                    const uint8_t* rgba = nullptr;
                    std::vector<uint8_t> scratch, conv;
                    if (extract_dom_rgba(a[10], sw, sh, rgba, scratch) && sw > 0 && sh > 0 && rgba) {
                        const uint8_t* out_p = nullptr; size_t out_len = 0;
                        convert_rgba_fmt(sw, sh, rgba, fmt, conv, out_p, out_len);
                        gl.tex_image_2d_full(target, level, ifmt, w > 0 ? std::min(w, sw) : sw, h > 0 ? std::min(h, sh) : sh, border, fmt, ty, out_p, out_len);
                    } else {
                        std::vector<uint8_t> bytes;
                        if (extract_bytes_val(r, a[10], bytes))
                            gl.tex_image_2d_full(target, level, ifmt, w, h, border, fmt, ty, bytes.data(), bytes.size());
                    }
                }
            }
        } else if (op == "texSubImage2DDom") {
            uint32_t target = unum(2), fmt = unum(6), ty = unum(7);
            int level = inum(3), xoff = inum(4), yoff = inum(5);
            int sw = 0, sh = 0;
            const uint8_t* rgba = nullptr;
            std::vector<uint8_t> scratch, conv;
            if (has_arg(8) && extract_dom_rgba(a[8], sw, sh, rgba, scratch) && sw > 0 && sh > 0 && rgba) {
                const uint8_t* out_p = nullptr; size_t out_len = 0;
                convert_rgba_fmt(sw, sh, rgba, fmt, conv, out_p, out_len);
                gl.tex_sub_image_2d(target, level, xoff, yoff, sw, sh, fmt, ty, out_p, out_len);
            }
        } else if (op == "texSubImage2D") {
            uint32_t target = unum(2), fmt = unum(8), ty = unum(9);
            int level = inum(3), xoff = inum(4), yoff = inum(5), w = inum(6), h = inum(7);
            if (has_arg(10)) {
                if (isNum(a[10])) {
                    if (gl.has_pixel_unpack_buffer()) {
                        uintptr_t off = static_cast<uintptr_t>(std::max<int64_t>(0, i64num(10)));
                        gl.tex_sub_image_2d(target, level, xoff, yoff, w, h, fmt, ty, reinterpret_cast<const uint8_t*>(off), 0);
                    }
                } else {
                    const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
                    if (view_bytes(a[10], ptr, blen, esz)) {
                        if (slice_bytes(ptr, blen, esz, unum(11), 0))
                            gl.tex_sub_image_2d(target, level, xoff, yoff, w, h, fmt, ty, ptr, blen);
                    } else {
                        int sw = 0, sh = 0;
                        const uint8_t* rgba = nullptr;
                        std::vector<uint8_t> scratch, conv;
                        if (extract_dom_rgba(a[10], sw, sh, rgba, scratch) && sw > 0 && sh > 0 && rgba) {
                            const uint8_t* out_p = nullptr; size_t out_len = 0;
                            convert_rgba_fmt(sw, sh, rgba, fmt, conv, out_p, out_len);
                            gl.tex_sub_image_2d(target, level, xoff, yoff, w > 0 ? std::min(w, sw) : sw, h > 0 ? std::min(h, sh) : sh, fmt, ty, out_p, out_len);
                        } else {
                            std::vector<uint8_t> bytes;
                            if (extract_bytes_val(r, a[10], bytes))
                                gl.tex_sub_image_2d(target, level, xoff, yoff, w, h, fmt, ty, bytes.data(), bytes.size());
                        }
                    }
                }
            }
        } else if (op == "texStorage2D") {
            gl.tex_storage_2d(unum(2), inum(3), unum(4), inum(5), inum(6));
        } else if (op == "texStorage3D") {
            gl.tex_storage_3d(unum(2), inum(3), unum(4), inum(5), inum(6), inum(7));
        } else if (op == "texImage3D") {
            uint32_t target = unum(2), ifmt = unum(4), fmt = unum(9), ty = unum(10);
            int level = inum(3), w = inum(5), h = inum(6), depth = inum(7), border = inum(8);
            if (!has_arg(11)) {
                gl.tex_image_3d(target, level, ifmt, w, h, depth, border, fmt, ty, nullptr, 0);
            } else if (isNum(a[11])) {
                if (gl.has_pixel_unpack_buffer()) {
                    uintptr_t off = static_cast<uintptr_t>(std::max<int64_t>(0, i64num(11)));
                    gl.tex_image_3d(target, level, ifmt, w, h, depth, border, fmt, ty, reinterpret_cast<const uint8_t*>(off), 0);
                }
            } else {
                const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
                if (view_bytes(a[11], ptr, blen, esz)) {
                    if (slice_bytes(ptr, blen, esz, unum(12), 0))
                        gl.tex_image_3d(target, level, ifmt, w, h, depth, border, fmt, ty, ptr, blen);
                } else {
                    int sw = 0, sh = 0;
                    const uint8_t* rgba = nullptr;
                    std::vector<uint8_t> scratch, conv;
                    if (extract_dom_rgba(a[11], sw, sh, rgba, scratch) && sw > 0 && sh > 0 && rgba) {
                        const uint8_t* out_p = nullptr; size_t out_len = 0;
                        convert_rgba_fmt(sw, sh, rgba, fmt, conv, out_p, out_len);
                        gl.tex_image_3d(target, level, ifmt, w, h, depth, border, fmt, ty, out_p, out_len);
                    }
                }
            }
        } else if (op == "texSubImage3D") {
            uint32_t target = unum(2), fmt = unum(10), ty = unum(11);
            int level = inum(3), xoff = inum(4), yoff = inum(5), zoff = inum(6);
            int w = inum(7), h = inum(8), depth = inum(9);
            if (has_arg(12)) {
                if (isNum(a[12])) {
                    if (gl.has_pixel_unpack_buffer()) {
                        uintptr_t off = static_cast<uintptr_t>(std::max<int64_t>(0, i64num(12)));
                        gl.tex_sub_image_3d(target, level, xoff, yoff, zoff, w, h, depth, fmt, ty, reinterpret_cast<const uint8_t*>(off), 0);
                    }
                } else {
                    const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
                    if (view_bytes(a[12], ptr, blen, esz)) {
                        if (slice_bytes(ptr, blen, esz, unum(13), 0))
                            gl.tex_sub_image_3d(target, level, xoff, yoff, zoff, w, h, depth, fmt, ty, ptr, blen);
                    } else {
                        int sw = 0, sh = 0;
                        const uint8_t* rgba = nullptr;
                        std::vector<uint8_t> scratch, conv;
                        if (extract_dom_rgba(a[12], sw, sh, rgba, scratch) && sw > 0 && sh > 0 && rgba) {
                            const uint8_t* out_p = nullptr; size_t out_len = 0;
                            convert_rgba_fmt(sw, sh, rgba, fmt, conv, out_p, out_len);
                            gl.tex_sub_image_3d(target, level, xoff, yoff, zoff, w, h, depth, fmt, ty, out_p, out_len);
                        }
                    }
                }
            }
        } else if (op == "compressedTexImage2D") {
            const uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
            if (has_arg(8) && view_bytes(a[8], ptr, blen, esz)) {
                if (slice_bytes(ptr, blen, esz, unum(9), unum(10)))
                    gl.compressed_tex_image_2d(unum(2), inum(3), unum(4), inum(5), inum(6), inum(7), ptr, blen);
            }
        } else if (op == "copyTexImage2D") {
            gl.copy_tex_image_2d(unum(2), inum(3), unum(4), inum(5), inum(6), inum(7), inum(8), inum(9));
        } else if (op == "copyTexSubImage2D") {
            gl.copy_tex_sub_image_2d(unum(2), inum(3), inum(4), inum(5), inum(6), inum(7), inum(8), inum(9));
        } else if (op == "texParameteri") {
            gl.tex_parameter_i(unum(2), unum(3), inum(4));
        } else if (op == "texParameterf") {
            gl.tex_parameter_f(unum(2), unum(3), num(4));
        } else if (op == "generateMipmap") {
            gl.generate_mipmap(unum(2));
        } else if (op == "createSampler") {
            return fromNum(static_cast<double>(gl.create_sampler()));
        } else if (op == "deleteSampler") {
            gl.delete_sampler(id_arg(2));
        } else if (op == "bindSampler") {
            gl.bind_sampler(unum(2), id_arg(3));
        } else if (op == "samplerParameteri") {
            gl.sampler_parameter_i(id_arg(2), unum(3), inum(4));
        } else if (op == "samplerParameterf") {
            gl.sampler_parameter_f(id_arg(2), unum(3), num(4));
        }

        // Framebuffers & Renderbuffers
        else if (op == "createFramebuffer") return fromNum(static_cast<double>(gl.create_framebuffer()));
        else if (op == "deleteFramebuffer") gl.delete_framebuffer(id_arg(2));
        else if (op == "bindFramebuffer") gl.bind_framebuffer(unum(2), id_arg(3));
        else if (op == "framebufferTexture2D") gl.framebuffer_texture_2d(unum(2), unum(3), unum(4), id_arg(5), inum(6));
        else if (op == "framebufferTextureLayer") gl.framebuffer_texture_layer(unum(2), unum(3), id_arg(4), inum(5), inum(6));
        else if (op == "framebufferRenderbuffer") gl.framebuffer_renderbuffer(unum(2), unum(3), unum(4), id_arg(5));
        else if (op == "checkFramebufferStatus") return fromNum(static_cast<double>(gl.check_framebuffer_status(unum(2))));
        else if (op == "blitFramebuffer") {
            gl.blit_framebuffer(inum(2), inum(3), inum(4), inum(5), inum(6), inum(7), inum(8), inum(9), unum(10), unum(11));
            drew = true;
        } else if (op == "drawBuffers") {
            const uint32_t* ptr = nullptr; size_t cnt = 0; std::vector<uint32_t> tmp;
            if (has_arg(2) && extract_uints(a[2], 0, 0, ptr, cnt, tmp) && cnt > 0)
                gl.draw_buffers(ptr, cnt);
        } else if (op == "readBuffer") {
            gl.read_buffer(unum(2));
        } else if (op == "invalidateFramebuffer") {
            const uint32_t* ptr = nullptr; size_t cnt = 0; std::vector<uint32_t> tmp;
            if (has_arg(3) && extract_uints(a[3], 0, 0, ptr, cnt, tmp) && cnt > 0)
                gl.invalidate_framebuffer(unum(2), ptr, cnt);
        } else if (op == "createRenderbuffer") {
            return fromNum(static_cast<double>(gl.create_renderbuffer()));
        } else if (op == "deleteRenderbuffer") {
            gl.delete_renderbuffer(id_arg(2));
        } else if (op == "bindRenderbuffer") {
            gl.bind_renderbuffer(unum(2), id_arg(3));
        } else if (op == "renderbufferStorage") {
            gl.renderbuffer_storage(unum(2), unum(3), inum(4), inum(5));
        } else if (op == "renderbufferStorageMultisample") {
            gl.renderbuffer_storage_multisample(unum(2), inum(3), unum(4), inum(5), inum(6));
        }

        // Drawing & ReadPixels
        else if (op == "drawArrays") {
            gl.draw_arrays(unum(2), inum(3), inum(4));
            drew = true;
        } else if (op == "drawElements") {
            gl.draw_elements(unum(2), inum(3), unum(4), inum(5));
            drew = true;
        } else if (op == "drawArraysInstanced") {
            gl.draw_arrays_instanced(unum(2), inum(3), inum(4), inum(5));
            drew = true;
        } else if (op == "drawElementsInstanced") {
            gl.draw_elements_instanced(unum(2), inum(3), unum(4), inum(5), inum(6));
            drew = true;
        } else if (op == "drawRangeElements") {
            gl.draw_range_elements(unum(2), unum(3), unum(4), inum(5), unum(6), inum(7));
            drew = true;
        } else if (op == "readPixels") {
            int x = inum(2), y = inum(3), w = inum(4), h = inum(5);
            uint32_t fmt = unum(6, 0x1908u), ty = unum(7, 0x1401u);
            if (has_arg(8)) {
                if (isNum(a[8])) {
                    if (gl.has_pixel_pack_buffer()) {
                        uintptr_t off = static_cast<uintptr_t>(std::max<int64_t>(0, i64num(8)));
                        gl.read_pixels_full(x, y, w, h, fmt, ty, reinterpret_cast<uint8_t*>(off), 0);
                    }
                } else {
                    uint8_t* ptr = nullptr; size_t blen = 0, esz = 1;
                    if (mut_view_bytes(a[8], ptr, blen, esz) && ptr) {
                        size_t dst_off_b = static_cast<size_t>(unum(9)) * esz;
                        if (dst_off_b < blen)
                            gl.read_pixels_full(x, y, w, h, fmt, ty, ptr + dst_off_b, blen - dst_off_b);
                    }
                }
            }
        }

        // Queries & Fence Sync
        else if (op == "createQuery") return fromNum(static_cast<double>(gl.create_query()));
        else if (op == "deleteQuery") gl.delete_query(id_arg(2));
        else if (op == "beginQuery") gl.begin_query(unum(2), id_arg(3));
        else if (op == "endQuery") gl.end_query(unum(2));
        else if (op == "getQueryParameter") return fromNum(static_cast<double>(gl.get_query_param(id_arg(2), unum(3))));
        else if (op == "fenceSync") return fromNum(static_cast<double>(gl.fence_sync(unum(2), unum(3))));
        else if (op == "deleteSync") gl.delete_sync(id_arg(2));
        else if (op == "clientWaitSync") {
            uint64_t timeout = has_arg(4) ? static_cast<uint64_t>(std::max(0.0, toNumber(a[4]))) : 0ull;
            return fromNum(static_cast<double>(gl.client_wait_sync(id_arg(2), unum(3), timeout)));
        } else if (op == "getSyncParameter") {
            return fromNum(static_cast<double>(gl.get_sync_param(id_arg(2), unum(3))));
        }

        if (drew) {
            br->dirty_webgl_nodes.insert(n->id);
            if (br->doc) br->doc->dirty_paint = true;
        }
        return JS_UNDEF;
    }, "__brwsr_webgl_op");

    struct JsByteExtractor {
        static bool extract(JSVal v, std::vector<uint8_t>& out) {
            out.clear();
            if (isTag(v, TAG_TYPED)) {
                JSTypedArray* ta = asPtr<JSTypedArray>(v);
                if (!ta || !ta->data) return false;
                size_t n = static_cast<size_t>(ta->len) * taElemSize(ta->kind);
                const uint8_t* p = static_cast<const uint8_t*>(ta->data);
                out.assign(p, p + n);
                return true;
            }
            if (isTag(v, TAG_ARR)) {
                JSArray* arr = asPtr<JSArray>(v);
                out.resize(arr->len);
                for (u32 i = 0; i < arr->len; ++i)
                    out[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(toNumber(arr->data[i])), 0, 255));
                return true;
            }
            return false;
        }
    };

    rt->globals[rt->internGlobal("__brwsr_media_op")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->media_op_handler || !*br->media_op_handler || argc < 2) return fromPtr(TAG_STR, r->newString(""));
        Node* n = unwrap_node(r, a[0]);
        if (!n) return fromPtr(TAG_STR, r->newString(""));
        std::string op = r->toString(a[1]);
        std::string arg = (argc >= 3) ? r->toString(a[2]) : std::string{};
        std::string res = (*br->media_op_handler)(n, op, arg);
        return fromPtr(TAG_STR, r->newString(res));
    }, "__brwsr_media_op");

    rt->globals[rt->internGlobal("__brwsr_media_append")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->media_append_handler || !*br->media_append_handler || argc < 2) return JS_FALSE;
        Node* n = unwrap_node(r, a[0]);
        if (!n) return JS_FALSE;
        std::vector<uint8_t> bytes;
        if (!extract_bytes_val(r, a[1], bytes) || bytes.empty()) return JS_FALSE;
        std::string mime = (argc >= 3 && a[2] != JS_UNDEF && a[2] != JS_NULL) ? r->toString(a[2]) : std::string{};
        return (*br->media_append_handler)(n, bytes.data(), bytes.size(), mime) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_media_append");

    rt->globals[rt->internGlobal("__brwsr_audio_decode")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->audio_decode_handler || !*br->audio_decode_handler || argc < 1) return JS_NULL;
        std::vector<uint8_t> bytes;
        if (!JsByteExtractor::extract(a[0], bytes) || bytes.empty()) return JS_NULL;
        uint32_t rate = 48000, ch = 2;
        std::vector<float> pcm;
        if (!(*br->audio_decode_handler)(bytes.data(), bytes.size(), rate, ch, pcm) || pcm.empty()) return JS_NULL;
        JSObject* obj = r->newObject(0, r->objProto);
        JSArray* arr = r->newArray(static_cast<u32>(pcm.size()));
        JSVal roots[2] = {fromPtr(TAG_OBJ, obj), fromPtr(TAG_ARR, arr)};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        arr->len = static_cast<u32>(pcm.size());
        for (size_t i = 0; i < pcm.size(); ++i) arr->data[i] = fromNum(static_cast<double>(pcm[i]));
        r->setObjProp(obj, r->internProp("sampleRate"), fromNum(static_cast<double>(rate)));
        r->setObjProp(obj, r->internProp("channels"), fromNum(static_cast<double>(ch)));
        r->setObjProp(obj, r->internProp("samples"), roots[1]);
        r->gcTop = gf.prev;
        return roots[0];
    }, "__brwsr_audio_decode");

    rt->globals[rt->internGlobal("__brwsr_audio_push")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->audio_push_handler || !*br->audio_push_handler || argc < 3) return JS_UNDEF;
        uint32_t sr = static_cast<uint32_t>(std::max(8000.0, toNumber(a[1])));
        uint32_t ch = static_cast<uint32_t>(std::clamp(toNumber(a[2]), 1.0, 2.0));
        if (isTag(a[0], TAG_TYPED)) {
            JSTypedArray* ta = asPtr<JSTypedArray>(a[0]);
            if (ta && ta->data && ta->kind == TA_F32 && ta->len > 0) {
                (*br->audio_push_handler)(static_cast<const float*>(ta->data), ta->len, sr, ch);
            }
        }
        return JS_UNDEF;
    }, "__brwsr_audio_push");

    // Bootstrap inputs for the Web API prelude
    rt->globals[rt->internGlobal("__brwsr_url")] = fromPtr(TAG_STR, rt->newString(b->url));
    rt->globals[rt->internGlobal("__brwsr_vw")] = fromNum(static_cast<double>(b->vw));
    rt->globals[rt->internGlobal("__brwsr_vh")] = fromNum(static_cast<double>(b->vh));
    rt->globals[rt->internGlobal("__brwsr_dpr")] = fromNum(static_cast<double>(b->dpr));
    rt->globals[rt->internGlobal("__brwsr_coarse")] = b->coarse_pointer ? JS_TRUE : JS_FALSE;
    rt->globals[rt->internGlobal("__brwsr_match_media")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc == 0) return JS_FALSE;
        MediaEnv env{static_cast<float>(br->vw), static_cast<float>(br->vh), br->dpr, br->coarse_pointer};
        return eval_media_query(r->toString(a[0]), env) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_match_media");
    rt->globals[rt->internGlobal("__brwsr_mark_defined")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && br->doc && argc > 0) {
            br->has_custom_elements = true;
            std::string low = ascii_lower(r->toString(a[0]));
            br->doc->define_custom_element(low);
        }
        return JS_UNDEF;
    }, "__brwsr_mark_defined");
    rt->globals[rt->internGlobal("__brwsr_mark_node_defined")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (n && !n->custom_defined) {
            n->custom_defined = true;
            if (br) mark_dom_mutated(br->doc, n, true, true);
        }
        return JS_UNDEF;
    }, "__brwsr_mark_node_defined");
    rt->globals[rt->internGlobal("__brwsr_register_ce_hooks")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && argc >= 3) {
            br->ce_upgrade_fn = a[0];
            br->ce_disconnect_fn = a[1];
            br->ce_attr_changed_fn = a[2];
        }
        return JS_UNDEF;
    }, "__brwsr_register_ce_hooks");
    rt->globals[rt->internGlobal("__brwsr_collect_ce_nodes")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || br->detached || !br->doc || argc < 1) return JS_NULL;
        Node* root = unwrap_node(r, a[0]);
        if (!root) return JS_NULL;
        std::string only_tag;
        if (argc >= 2 && a[1] != JS_UNDEF && a[1] != JS_NULL) {
            only_tag = ascii_lower(r->toString(a[1]));
        }
        std::vector<Node*> found;
        std::vector<Node*> stack;
        stack.push_back(root);
        while (!stack.empty()) {
            Node* cur = stack.back();
            stack.pop_back();
            if (is_real_element(cur)) {
                if (!only_tag.empty()) {
                    if (cur->tag == only_tag) found.push_back(cur);
                } else {
                    if (cur->tag.find('-') != std::string::npos) found.push_back(cur);
                }
            }
            for (size_t i = cur->children.size(); i > 0; --i) {
                Node* c = cur->children[i - 1].get();
                if (c && (c->type == NodeType::Element || !c->children.empty() || c->shadow_root)) {
                    stack.push_back(c);
                }
            }
            if (cur->shadow_root) stack.push_back(cur->shadow_root.get());
        }
        if (found.empty()) return fromPtr(TAG_ARR, r->newArray(0));
        JSArray* arr = r->newArray(static_cast<u32>(found.size()));
        JSVal arr_val = fromPtr(TAG_ARR, arr);
        GcFrame gf{r->gcTop, &arr_val, 1};
        r->gcTop = &gf;
        arr->flags |= ARR_HAS_HEAP;
        for (size_t i = 0; i < found.size(); ++i) {
            arr->data[i] = wrap_node(br, found[i]);
        }
        r->gcTop = gf.prev;
        return arr_val;
    }, "__brwsr_collect_ce_nodes");
    rt->globals[rt->internGlobal("__brwsr_register_slot_hook")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && argc >= 1) br->slot_change_fn = a[0];
        return JS_UNDEF;
    }, "__brwsr_register_slot_hook");
    rt->globals[rt->internGlobal("__brwsr_load_img")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!br || !n || argc < 2) return JS_NULL;
        std::string url = r->toString(a[1]);
        int w = 0, h = 0;
        bool ok = false;
        if (ascii_istarts_with(url, "blob:")) {
            std::vector<uint8_t> bytes;
            bool got_bytes = false;
            JSVal roots[3] = {JS_UNDEF, JS_UNDEF, fromPtr(TAG_STR, r->newString(url))};
            GcFrame gf{r->gcTop, roots, 3};
            r->gcTop = &gf;
            roots[0] = r->globals[r->internGlobal("__brwsr_blob_objs")];
            if (isTag(roots[0], TAG_OBJ)) {
                roots[1] = r->getProp(roots[0], r->internProp("get"));
                if (isTag(roots[1], TAG_FUNC)) {
                    JSVal bobj = r->call(roots[1], roots[0], &roots[2], 1);
                    if (isTag(bobj, TAG_OBJ)) {
                        JSVal u8 = r->getProp(bobj, r->internProp("_u8"));
                        got_bytes = extract_bytes_val(r, u8, bytes) && !bytes.empty();
                    }
                }
            }
            if (!got_bytes) {
                roots[0] = r->globals[r->internGlobal("__brwsr_blob_urls")];
                if (isTag(roots[0], TAG_OBJ)) {
                    roots[1] = r->getProp(roots[0], r->internProp("get"));
                    if (isTag(roots[1], TAG_FUNC)) {
                        JSVal sval = r->call(roots[1], roots[0], &roots[2], 1);
                        got_bytes = extract_bytes_val(r, sval, bytes) && !bytes.empty();
                    }
                }
            }
            r->gcTop = gf.prev;
            if (got_bytes) {
                auto img = std::make_shared<Image>();
                if (decode_image(bytes.data(), bytes.size(), *img) && img->valid()) {
                    w = img->width;
                    h = img->height;
                    n->media_image = std::move(img);
                    ok = true;
                }
            }
        } else if (br->image_loader && *br->image_loader) {
            const double t_io0 = vmNowMs();
            ok = (*br->image_loader)(n, url, w, h);
            const double io_ms = vmNowMs() - t_io0;
            if (r->execDeadlineMs > 0.0 && io_ms > 0.0) r->execDeadlineMs += io_ms;
        } else {
            return JS_NULL;
        }
        if (ok) mark_dom_mutated(br->doc, n, false, true);
        JSArray* arr = r->newArray(3);
        arr->data[0] = ok ? JS_TRUE : JS_FALSE;
        arr->data[1] = fromNum(static_cast<double>(w));
        arr->data[2] = fromNum(static_cast<double>(h));
        return fromPtr(TAG_ARR, arr);
    }, "__brwsr_load_img");
    rt->globals[rt->internGlobal("__brwsr_create_image_bitmap")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc < 1) return JS_NULL;
        std::shared_ptr<Image> src_img;
        if (Node* sn = unwrap_node(r, a[0])) {
            sync_webgl_node(br, sn);
            if (sn->media_image && sn->media_image->valid()) {
                src_img = sn->media_image;
            } else if (sn->is_element() && sn->tag == "canvas") {
                int cw = 300, ch = 150;
                if (sn->has_attr("width")) { int v = std::atoi(std::string(sn->attr("width")).c_str()); if (v > 0) cw = v; }
                if (sn->has_attr("height")) { int v = std::atoi(std::string(sn->attr("height")).c_str()); if (v > 0) ch = v; }
                auto img = std::make_shared<Image>();
                img->width = cw;
                img->height = ch;
                img->rgba.assign(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4, 0);
                src_img = std::move(img);
            }
        } else if (isTag(a[0], TAG_TYPED)) {
            std::vector<uint8_t> bytes;
            if (extract_bytes_val(r, a[0], bytes) && !bytes.empty()) {
                auto img = std::make_shared<Image>();
                if (decode_image(bytes.data(), bytes.size(), *img) && img->valid()) {
                    src_img = std::move(img);
                }
            }
        } else if (isTag(a[0], TAG_OBJ)) {
            JSVal dv = r->getProp(a[0], r->internProp("data"));
            JSVal wv = r->getProp(a[0], r->internProp("width"));
            JSVal hv = r->getProp(a[0], r->internProp("height"));
            int iw = isNum(wv) ? static_cast<int>(asNum(wv)) : 0;
            int ih = isNum(hv) ? static_cast<int>(asNum(hv)) : 0;
            if (iw > 0 && ih > 0 && iw <= 16384 && ih <= 16384) {
                std::vector<uint8_t> px;
                size_t need = static_cast<size_t>(iw) * static_cast<size_t>(ih) * 4;
                if (extract_bytes_val(r, dv, px) && px.size() >= need) {
                    auto img = std::make_shared<Image>();
                    img->width = iw;
                    img->height = ih;
                    img->rgba.assign(px.begin(), px.begin() + static_cast<ptrdiff_t>(need));
                    src_img = std::move(img);
                }
            }
        }
        if (!src_img || !src_img->valid()) return JS_NULL;

        bool has_crop = (argc >= 6 && isTruthy(a[1]));
        std::shared_ptr<Image> dst_img;
        if (!has_crop) {
            dst_img = std::make_shared<Image>(*src_img);
        } else {
            int sx = static_cast<int>(toNumber(a[2]));
            int sy = static_cast<int>(toNumber(a[3]));
            int sw = static_cast<int>(toNumber(a[4]));
            int sh = static_cast<int>(toNumber(a[5]));
            if (sw == 0 || sh == 0) return JS_NULL;
            if (sw < 0) { sx += sw; sw = -sw; }
            if (sh < 0) { sy += sh; sh = -sh; }
            if (sw > 16384 || sh > 16384) return JS_NULL;
            dst_img = std::make_shared<Image>();
            dst_img->width = sw;
            dst_img->height = sh;
            dst_img->rgba.assign(static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4, 0);
            for (int y = 0; y < sh; ++y) {
                int src_y = sy + y;
                if (src_y < 0 || src_y >= src_img->height) continue;
                int x0 = std::max(0, -sx);
                int x1 = std::min(sw, src_img->width - sx);
                if (x0 >= x1) continue;
                const uint8_t* sp = src_img->rgba.data() + (static_cast<size_t>(src_y) * src_img->width + static_cast<size_t>(sx + x0)) * 4;
                uint8_t* dp = dst_img->rgba.data() + (static_cast<size_t>(y) * sw + static_cast<size_t>(x0)) * 4;
                std::memcpy(dp, sp, static_cast<size_t>(x1 - x0) * 4);
            }
        }
        auto backing = br->doc->create_element("img");
        Node* raw = backing.get();
        raw->media_image = dst_img;
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(backing);
        JSVal nv = wrap_node(br, raw);
        GcFrame gf{r->gcTop, &nv, 1};
        r->gcTop = &gf;
        JSArray* arr = r->newArray(3);
        arr->data[0] = nv;
        arr->data[1] = fromNum(static_cast<double>(dst_img->width));
        arr->data[2] = fromNum(static_cast<double>(dst_img->height));
        arr->flags |= ARR_HAS_HEAP;
        r->gcTop = gf.prev;
        return fromPtr(TAG_ARR, arr);
    }, "__brwsr_create_image_bitmap");
    rt->globals[rt->internGlobal("__brwsr_img_dims")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        Node* n = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (!n || !n->media_image || !n->media_image->valid()) return JS_NULL;
        JSArray* arr = r->newArray(2);
        arr->data[0] = fromNum(static_cast<double>(n->media_image->width));
        arr->data[1] = fromNum(static_cast<double>(n->media_image->height));
        return fromPtr(TAG_ARR, arr);
    }, "__brwsr_img_dims");
    rt->globals[rt->internGlobal("__brwsr_fetch")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->http_fetcher || !(*br->http_fetcher) || argc < 2) return JS_NULL;
        if (br->http_fetch_count >= kMaxHttpFetches || br->http_fetch_attempts >= kMaxHttpFetchAttempts) return JS_NULL;
        JsHttpRequest req;
        req.method = r->toString(a[0]);
        req.url = r->toString(a[1]);
        std::string fail_key = req.method + " " + req.url;
        double now_ms = vmNowMs();
        if (auto fit = br->fetch_failures.find(fail_key); fit != br->fetch_failures.end()) {
            if (fit->second.count >= 4 && (now_ms - fit->second.last_ms) < 5000.0) {
                return JS_NULL;
            }
            if ((now_ms - fit->second.last_ms) >= 5000.0) {
                fit->second.count = 0;
            }
        }
        if (argc >= 3 && isTag(a[2], TAG_ARR)) {
            JSArray* ha = asPtr<JSArray>(a[2]);
            for (u32 i = 0; i < ha->len; ++i) {
                JSVal pair = r->arrGetAt(ha, i);
                if (isTag(pair, TAG_ARR)) {
                    JSArray* pa = asPtr<JSArray>(pair);
                    if (pa->len >= 2)
                        req.headers.emplace_back(r->toString(r->arrGetAt(pa, 0)), r->toString(r->arrGetAt(pa, 1)));
                }
            }
        }
        if (argc >= 4 && a[3] != JS_UNDEF && a[3] != JS_NULL) req.body = r->toString(a[3]);
        ++br->http_fetch_attempts;
        JsHttpResponse res;
        // Network I/O wait time must not count against the JS CPU execution deadline.
        const double t_io0 = vmNowMs();
        const bool fetched_ok = (*br->http_fetcher)(req, res);
        const double io_ms = vmNowMs() - t_io0;
        if (r->execDeadlineMs > 0.0 && io_ms > 0.0) r->execDeadlineMs += io_ms;
        if (!fetched_ok) {
            auto& fs = br->fetch_failures[fail_key];
            ++fs.count;
            fs.last_ms = now_ms;
            return JS_NULL;
        }
        br->fetch_failures.erase(fail_key);
        ++br->http_fetch_count;
        JSObject* obj = r->newObject(0, r->objProto);
        JSArray* hdrs = r->newArray(static_cast<u32>(res.headers.size()));
        JSVal roots[2] = {fromPtr(TAG_OBJ, obj), fromPtr(TAG_ARR, hdrs)};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        for (const auto& kv : res.headers) {
            JSArray* pair = r->newArray(2);
            JSVal pRoot = fromPtr(TAG_ARR, pair);
            GcFrame gf2{r->gcTop, &pRoot, 1};
            r->gcTop = &gf2;
            pair->data[0] = fromPtr(TAG_STR, r->newString(kv.first));
            pair->data[1] = fromPtr(TAG_STR, r->newString(kv.second));
            pair->len = 2;
            pair->flags |= ARR_HAS_HEAP;
            r->arrEnsure(hdrs, hdrs->len + 1);
            hdrs->data[hdrs->len++] = pRoot;
            hdrs->flags |= ARR_HAS_HEAP;
            r->gcTop = gf2.prev;
        }
        r->setObjProp(obj, r->internProp("status"), fromNum(static_cast<double>(res.status)));
        r->setObjProp(obj, r->internProp("statusText"), fromPtr(TAG_STR, r->newString(res.status_text)));
        r->setObjProp(obj, r->internProp("url"), fromPtr(TAG_STR, r->newString(res.final_url)));
        r->setObjProp(obj, r->internProp("body"), fromPtr(TAG_STR, r->newString(res.body)));
        r->setObjProp(obj, r->internProp("bodyBuffer"),
                      make_array_buffer(r, reinterpret_cast<const uint8_t*>(res.body.data()), res.body.size()));
        r->setObjProp(obj, r->internProp("headers"), roots[1]);
        r->gcTop = gf.prev;
        return roots[0];
    }, "__brwsr_fetch");

    rt->globals[rt->internGlobal("__brwsr_set_mo_active")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* br = get_bridge(r)) {
            bool active = (argc >= 1 && isTruthy(a[0]));
            br->has_mutation_observers = active;
            if (!active) {
                br->mo_watch_attrs = br->mo_watch_childlist = br->mo_watch_chardata = false;
                br->mo_direct_targets.clear();
                br->mo_subtree_targets.clear();
            }
        }
        return JS_UNDEF;
    }, "__brwsr_set_mo_active");

    rt->globals[rt->internGlobal("__brwsr_sync_mo")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return JS_UNDEF;
        int flags = (argc >= 1) ? static_cast<int>(toNumber(a[0])) : 0;
        br->mo_watch_attrs = (flags & 1) != 0;
        br->mo_watch_childlist = (flags & 2) != 0;
        br->mo_watch_chardata = (flags & 4) != 0;
        br->mo_direct_targets.clear();
        br->mo_subtree_targets.clear();
        auto add_targets = [&](JSVal arr_val, std::unordered_set<uint32_t>& dst) {
            if (!isTag(arr_val, TAG_ARR)) return;
            JSArray* arr = asPtr<JSArray>(arr_val);
            for (u32 i = 0; i < arr->len; ++i) {
                if (Node* nd = unwrap_node(r, r->arrGetAt(arr, i))) {
                    dst.insert(nd->id);
                }
            }
        };
        if (argc >= 2) add_targets(a[1], br->mo_direct_targets);
        if (argc >= 3) add_targets(a[2], br->mo_subtree_targets);
        br->has_mutation_observers = (flags != 0) &&
            (!br->mo_direct_targets.empty() || !br->mo_subtree_targets.empty());
        return JS_UNDEF;
    }, "__brwsr_sync_mo");

    rt->globals[rt->internGlobal("__brwsr_load_lazy")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_UNDEF;
        int chunk_id = static_cast<int>(toNumber(a[0]));
        run_lazy_prelude_chunk(br, r, chunk_id);
        return JS_UNDEF;
    }, "__brwsr_load_lazy");

    rt->globals[rt->internGlobal("__brwsr_layout_rect")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->layout_rect_query || !(*br->layout_rect_query) || argc < 1) return JS_NULL;
        Node* n = unwrap_node(r, a[0]);
        if (!n) return JS_NULL;
        float x = 0, y = 0, w = 0, h = 0;
        const double t0 = vmNowMs();
        const bool ok = (*br->layout_rect_query)(n, x, y, w, h);
        const double dt = vmNowMs() - t0;
        if (r->execDeadlineMs > 0.0 && dt > 5.0) r->execDeadlineMs += dt;
        if (!ok) return JS_NULL;
        JSArray* arr = r->newArray(4);
        arr->data[0] = fromNum(x);
        arr->data[1] = fromNum(y);
        arr->data[2] = fromNum(w);
        arr->data[3] = fromNum(h);
        arr->len = 4;
        return fromPtr(TAG_ARR, arr);
    }, "__brwsr_layout_rect");

    rt->globals[rt->internGlobal("__brwsr_computed_style")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->computed_style_query || !(*br->computed_style_query) || argc < 2) return JS_NULL;
        Node* n = unwrap_node(r, a[0]);
        if (!n) return JS_NULL;
        std::string prop = r->toString(a[1]);
        std::string pseudo = (argc >= 3 && a[2] != JS_NULL && a[2] != JS_UNDEF) ? r->toString(a[2]) : std::string();
        std::string val;
        const double t0 = vmNowMs();
        const bool ok = (*br->computed_style_query)(n, prop, pseudo, val);
        const double dt = vmNowMs() - t0;
        if (r->execDeadlineMs > 0.0 && dt > 5.0) r->execDeadlineMs += dt;
        if (!ok) return JS_NULL;
        return fromPtr(TAG_STR, r->newString(val));
    }, "__brwsr_computed_style");

    rt->globals[rt->internGlobal("__brwsr_decode_bytes")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2) return fromPtr(TAG_STR, r->emptyStr);
        const uint8_t* data = nullptr;
        size_t len = 0;
        if (isTag(a[0], TAG_OBJ)) {
            if (auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(asPtr<JSObject>(a[0])); ab && !ab->detached) {
                data = ab->data;
                len = ab->byteLen;
            }
        } else if (isTag(a[0], TAG_TYPED)) {
            uint8_t* p = nullptr; size_t n = 0;
            if (ta_valid_bytes(asPtr<JSTypedArray>(a[0]), p, n)) {
                data = p;
                len = n;
            }
        }
        if (!data || len == 0) return fromPtr(TAG_STR, r->emptyStr);
        std::string enc = ascii_lower(r->toString(a[1]));
        std::string out;
        if (enc == "x-user-defined") {
            // WHATWG Encoding §14.2: b < 0x80 -> U+0000..U+007F; b >= 0x80 -> U+F780..U+F7FF
            out.reserve(len + (len >> 1));
            for (size_t i = 0; i < len; ++i) {
                uint8_t b = data[i];
                if (b < 0x80u) {
                    out.push_back(static_cast<char>(b));
                } else {
                    uint32_t cp = 0xF700u + static_cast<uint32_t>(b);
                    out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
                    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                }
            }
            return fromPtr(TAG_STR, r->newString(out));
        }
        if (enc == "iso-8859-1" || enc == "latin1" || enc == "windows-1252" || enc == "iso_8859-1" || enc == "l1") {
            // 1:1 byte-to-codepoint decoding: 0x00..0xFF -> U+0000..U+00FF
            out.reserve(len + (len >> 1));
            for (size_t i = 0; i < len; ++i) {
                uint8_t b = data[i];
                if (b < 0x80u) {
                    out.push_back(static_cast<char>(b));
                } else {
                    out.push_back(static_cast<char>(0xC0u | (b >> 6)));
                    out.push_back(static_cast<char>(0x80u | (b & 0x3Fu)));
                }
            }
            return fromPtr(TAG_STR, r->newString(out));
        }
        return JS_NULL;
    }, "__brwsr_decode_bytes");

    rt->globals[rt->internGlobal("__brwsr_iframe_doc")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc < 1) return JS_NULL;
        Node* n = unwrap_node(r, a[0]);
        if (!n) return JS_NULL;
        if (!n->iframe_doc && n->is_element() && n->tag == "iframe") {
            // HTML5 §4.8.5: Every connected or created <iframe> starts with an about:blank Document
            auto blank = parse_html("<!doctype html><html><head></head><body></body></html>");
            if (blank && blank->root) {
                std::function<void(Node*)> reindex = [&](Node* sn) {
                    if (!sn) return;
                    sn->id = br->doc->next_id++;
                    br->node_ptrs[sn->id] = sn;
                    for (const auto& ch : sn->children) reindex(ch.get());
                };
                reindex(blank->root.get());
                blank->next_id = br->doc->next_id;
                n->iframe_doc = std::shared_ptr<Document>(std::move(blank));
            }
        }
        if (!n->iframe_doc || !n->iframe_doc->root) return JS_NULL;
        Document* sdoc = n->iframe_doc.get();
        uint32_t root_id = sdoc->root->id;
        br->node_ptrs[root_id] = sdoc->root.get();
        br->iframe_root_to_el[root_id] = n;
        auto cached = br->iframe_doc_wrappers.find(root_id);
        if (cached != br->iframe_doc_wrappers.end() && cached->second) {
            return fromPtr(TAG_OBJ, cached->second);
        }
        JSObject* dobj = r->newObject(0, r->objProto);
        JSVal root_val = fromPtr(TAG_OBJ, dobj);
        GcFrame gf{r->gcTop, &root_val, 1};
        r->gcTop = &gf;
        br->iframe_doc_wrappers[root_id] = dobj;
        br->node_wrappers.erase(root_id);
        r->setObjProp(dobj, r->internProp("nodeType"), fromNum(9));
        r->setObjProp(dobj, r->internProp("nodeName"), fromPtr(TAG_STR, r->newString("#document")));
        r->setObjProp(dobj, r->internProp("__brwsr_nid"), fromNum(static_cast<double>(root_id)));

        auto def_get = [&](const char* name, JSNativeFn fn) {
            r->defineAccessor(dobj, r->internProp(name), make_native_fn(r, fn, name), false);
        };
        def_get("documentElement", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            if (!b2 || !rn) return JS_NULL;
            for (const auto& ch : rn->children)
                if (ch->is_element() && ch->tag == "html") return wrap_node(b2, ch.get());
            return wrap_node(b2, rn->first_element_child());
        });
        def_get("head", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            if (!b2 || !rn) return JS_NULL;
            Node* html = nullptr;
            for (const auto& ch : rn->children) if (ch->is_element() && ch->tag == "html") { html = ch.get(); break; }
            if (!html) html = rn->first_element_child();
            if (!html) return JS_NULL;
            for (const auto& ch : html->children) if (ch->is_element() && ch->tag == "head") return wrap_node(b2, ch.get());
            return JS_NULL;
        });
        def_get("body", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            if (!b2 || !rn) return JS_NULL;
            Node* html = nullptr;
            for (const auto& ch : rn->children) if (ch->is_element() && ch->tag == "html") { html = ch.get(); break; }
            if (!html) html = rn->first_element_child();
            if (!html) return JS_NULL;
            for (const auto& ch : html->children) if (ch->is_element() && ch->tag == "body") return wrap_node(b2, ch.get());
            return wrap_node(b2, html);
        });
        def_get("activeElement", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            if (!b2 || !rn) return JS_NULL;
            if (b2->doc && b2->doc->focused_node && is_ancestor(rn, b2->doc->focused_node))
                return wrap_node(b2, b2->doc->focused_node);
            Node* html = rn->first_element_child();
            if (html) {
                for (const auto& ch : html->children) if (ch->is_element() && ch->tag == "body") return wrap_node(b2, ch.get());
            }
            return wrap_node(b2, html);
        });
        def_get("firstChild", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            return (b2 && rn && !rn->children.empty()) ? wrap_node(b2, rn->children.front().get()) : JS_NULL;
        });
        def_get("lastChild", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            return (b2 && rn && !rn->children.empty()) ? wrap_node(b2, rn->children.back().get()) : JS_NULL;
        });
        def_get("childNodes", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            std::vector<Node*> out;
            if (rn) for (const auto& ch : rn->children) out.push_back(ch.get());
            return b2 ? wrap_node_list(b2, out) : fromPtr(TAG_ARR, rr->newArray(0));
        });
        def_get("children", [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* rn = unwrap_node(rr, th);
            std::vector<Node*> out;
            if (rn) for (const auto& ch : rn->children) if (ch->is_element()) out.push_back(ch.get());
            return b2 ? wrap_html_collection(b2, out) : fromPtr(TAG_ARR, rr->newArray(0));
        });

        r->setObjProp(dobj, r->internProp("title"), fromPtr(TAG_STR, r->newString(sdoc->title)));
        r->setObjProp(dobj, r->internProp("getElementById"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* root = unwrap_node(rr, th);
            if (!b2 || !root || ac < 1) return JS_NULL;
            std::string id = rr->toString(aa[0]);
            std::function<Node*(Node*)> find_id = [&](Node* cur) -> Node* {
                if (!cur) return nullptr;
                if (cur->is_element() && cur->attr("id") == id) return cur;
                for (const auto& ch : cur->children) {
                    if (Node* hit = find_id(ch.get())) return hit;
                }
                return nullptr;
            };
            return wrap_node(b2, find_id(root));
        }, "getElementById"));
        r->setObjProp(dobj, r->internProp("getElementsByTagName"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* root = unwrap_node(rr, th);
            if (!b2 || !root || ac < 1) return wrap_html_collection(b2, {});
            std::string tag = ascii_lower(rr->toString(aa[0]));
            std::vector<Node*> out;
            std::function<void(Node*)> walk = [&](Node* cur) {
                if (!cur) return;
                if (cur->is_element() && (tag == "*" || cur->tag == tag)) out.push_back(cur);
                for (const auto& ch : cur->children) walk(ch.get());
            };
            walk(root);
            return wrap_html_collection(b2, out);
        }, "getElementsByTagName"));
        r->setObjProp(dobj, r->internProp("getElementsByClassName"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* root = unwrap_node(rr, th);
            if (!b2 || !root || ac < 1) return wrap_html_collection(b2, {});
            std::string q = rr->toString(aa[0]);
            auto classes = split_ws(q);
            std::vector<Node*> out;
            find_class_subtree(root, classes, out, false);
            return wrap_html_collection(b2, out);
        }, "getElementsByClassName"));
        r->setObjProp(dobj, r->internProp("getElementsByName"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* root = unwrap_node(rr, th);
            if (!b2 || !root || ac < 1) return wrap_node_list(b2, {});
            std::string nm = rr->toString(aa[0]);
            std::vector<Node*> out;
            std::function<void(Node*)> walk = [&](Node* cur) {
                if (!cur) return;
                if (cur->is_element() && cur->attr("name") == nm) out.push_back(cur);
                for (const auto& ch : cur->children) walk(ch.get());
            };
            walk(root);
            return wrap_node_list(b2, out);
        }, "getElementsByName"));
        r->setObjProp(dobj, r->internProp("querySelector"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* root = unwrap_node(rr, th);
            if (!b2 || !root || ac < 1) return JS_NULL;
            return wrap_node(b2, query_selector(root, rr->toString(aa[0])));
        }, "querySelector"));
        r->setObjProp(dobj, r->internProp("querySelectorAll"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            Node* root = unwrap_node(rr, th);
            if (!b2 || !root || ac < 1) return wrap_node_list(b2, {});
            return wrap_node_list(b2, query_selector_all(root, rr->toString(aa[0])));
        }, "querySelectorAll"));
        r->setObjProp(dobj, r->internProp("createElement"), make_native_fn(r, [](JSRuntime* rr, JSVal, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            if (!b2 || !b2->doc || ac < 1) return JS_NULL;
            auto el = b2->doc->create_element(rr->toString(aa[0]));
            Node* raw = el.get();
            b2->detached_nodes[raw->id] = std::move(el);
            return wrap_node(b2, raw);
        }, "createElement"));
        r->setObjProp(dobj, r->internProp("createElementNS"), make_native_fn(r, [](JSRuntime* rr, JSVal, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            if (!b2 || !b2->doc || ac < 2) return JS_NULL;
            auto el = b2->doc->create_element(rr->toString(aa[1]));
            Node* raw = el.get();
            b2->detached_nodes[raw->id] = std::move(el);
            return wrap_node(b2, raw);
        }, "createElementNS"));
        r->setObjProp(dobj, r->internProp("createTextNode"), make_native_fn(r, [](JSRuntime* rr, JSVal, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            if (!b2 || !b2->doc) return JS_NULL;
            auto tn = b2->doc->create_text(ac > 0 ? rr->toString(aa[0]) : std::string{});
            Node* raw = tn.get();
            b2->detached_nodes[raw->id] = std::move(tn);
            return wrap_node(b2, raw);
        }, "createTextNode"));
        r->setObjProp(dobj, r->internProp("createComment"), make_native_fn(r, [](JSRuntime* rr, JSVal, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            if (!b2 || !b2->doc) return JS_NULL;
            auto cn = b2->doc->create_comment(ac > 0 ? rr->toString(aa[0]) : std::string{});
            Node* raw = cn.get();
            b2->detached_nodes[raw->id] = std::move(cn);
            return wrap_node(b2, raw);
        }, "createComment"));
        r->setObjProp(dobj, r->internProp("createDocumentFragment"), make_native_fn(r, [](JSRuntime* rr, JSVal, const JSVal*, u32) -> JSVal {
            auto* b2 = get_bridge(rr);
            if (!b2 || !b2->doc) return JS_NULL;
            auto frag = b2->doc->create_element("#document-fragment");
            Node* raw = frag.get();
            b2->detached_nodes[raw->id] = std::move(frag);
            return wrap_node(b2, raw);
        }, "createDocumentFragment"));
        r->setObjProp(dobj, r->internProp("importNode"), make_native_fn(r, [](JSRuntime* rr, JSVal, const JSVal* aa, u32 ac) -> JSVal {
            auto* b2 = get_bridge(rr);
            if (!b2 || !b2->doc || ac < 1) return JS_NULL;
            Node* src = unwrap_node(rr, aa[0]);
            if (!src) return JS_NULL;
            bool deep = (ac >= 2) ? isTruthy(aa[1]) : false;
            std::function<std::unique_ptr<Node>(const Node*)> clone_rec = [&](const Node* s) -> std::unique_ptr<Node> {
                auto c = std::make_unique<Node>();
                c->id = b2->doc->next_id++;
                c->type = s->type;
                c->tag = s->tag;
                c->text = s->text;
                c->attrs = s->attrs;
                if (deep) {
                    for (const auto& ch : s->children) c->append_child(clone_rec(ch.get()));
                }
                return c;
            };
            auto cl = clone_rec(src);
            Node* raw = cl.get();
            b2->detached_nodes[raw->id] = std::move(cl);
            return wrap_node(b2, raw);
        }, "importNode"));
        r->setObjProp(dobj, r->internProp("adoptNode"), make_native_fn(r, [](JSRuntime*, JSVal, const JSVal* aa, u32 ac) -> JSVal {
            return (ac > 0) ? aa[0] : JS_NULL;
        }, "adoptNode"));
        r->setObjProp(dobj, r->internProp("contains"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            Node* root = unwrap_node(rr, th);
            Node* other = (ac > 0) ? unwrap_node(rr, aa[0]) : nullptr;
            return (root && other && is_ancestor(root, other)) ? JS_TRUE : JS_FALSE;
        }, "contains"));
        r->setObjProp(dobj, r->internProp("addEventListener"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            Node* root = unwrap_node(rr, th);
            if (root) add_listener(get_bridge(rr), rr, root->id, aa, ac);
            return JS_UNDEF;
        }, "addEventListener"));
        r->setObjProp(dobj, r->internProp("removeEventListener"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            Node* root = unwrap_node(rr, th);
            if (root) remove_listener(get_bridge(rr), rr, root->id, aa, ac);
            return JS_UNDEF;
        }, "removeEventListener"));
        r->setObjProp(dobj, r->internProp("dispatchEvent"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            Node* root = unwrap_node(rr, th);
            return root ? dispatch_js_event(rr, root->id, aa, ac) : JS_FALSE;
        }, "dispatchEvent"));
        r->setObjProp(dobj, r->internProp("open"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            Node* root = unwrap_node(rr, th);
            if (root) {
                for (const auto& ch : root->children) {
                    if (ch->is_element() && ch->tag == "html") {
                        for (const auto& hch : ch->children) {
                            if (hch->is_element() && hch->tag == "body") hch->clear_children();
                        }
                    }
                }
            }
            return th;
        }, "open"));
        r->setObjProp(dobj, r->internProp("close"), make_native_fn(r, [](JSRuntime*, JSVal, const JSVal*, u32) -> JSVal {
            return JS_UNDEF;
        }, "close"));
        r->setObjProp(dobj, r->internProp("write"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            JSVal wfn = rr->globals[rr->internGlobal("__brwsr_iframe_write")];
            if (isTag(wfn, TAG_FUNC) && ac >= 1) {
                JSVal args[2] = { th, aa[0] };
                rr->call(wfn, rr->globalThisVal, args, 2);
            }
            return JS_UNDEF;
        }, "write"));
        r->setObjProp(dobj, r->internProp("writeln"), make_native_fn(r, [](JSRuntime* rr, JSVal th, const JSVal* aa, u32 ac) -> JSVal {
            JSVal wfn = rr->globals[rr->internGlobal("__brwsr_iframe_write")];
            if (isTag(wfn, TAG_FUNC) && ac >= 1) {
                std::string s = rr->toString(aa[0]) + "\n";
                JSVal args[2] = { th, fromPtr(TAG_STR, rr->newString(s)) };
                rr->call(wfn, rr->globalThisVal, args, 2);
            }
            return JS_UNDEF;
        }, "writeln"));
        r->setObjProp(dobj, r->internProp("hasFocus"), make_native_fn(r, [](JSRuntime*, JSVal, const JSVal*, u32) -> JSVal {
            return JS_TRUE;
        }, "hasFocus"));
        r->setObjProp(dobj, r->internProp("readyState"), fromPtr(TAG_STR, r->newString("complete")));
        r->setObjProp(dobj, r->internProp("compatMode"), fromPtr(TAG_STR, r->newString("CSS1Compat")));
        r->setObjProp(dobj, r->internProp("visibilityState"), fromPtr(TAG_STR, r->newString("visible")));
        r->setObjProp(dobj, r->internProp("hidden"), JS_FALSE);
        r->gcTop = gf.prev;
        return root_val;
    }, "__brwsr_iframe_doc");

    rt->globals[rt->internGlobal("__brwsr_iframe_write")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc < 2) return JS_UNDEF;
        Node* root = unwrap_node(r, a[0]);
        if (!root) return JS_UNDEF;
        auto it = br->iframe_root_to_el.find(root->id);
        if (it == br->iframe_root_to_el.end() || !it->second || !it->second->iframe_doc) return JS_UNDEF;
        Node* iframe_el = it->second;
        Document* sdoc = iframe_el->iframe_doc.get();
        std::string html = r->toString(a[1]);
        auto parsed = parse_html(html);
        if (!parsed || !parsed->root) return JS_UNDEF;

        std::function<void(Node*)> reindex = [&](Node* sn) {
            if (!sn) return;
            sn->id = br->doc->next_id++;
            br->node_ptrs[sn->id] = sn;
            for (const auto& ch : sn->children) reindex(ch.get());
        };
        sdoc->root->clear_children();
        for (auto& ch : parsed->root->children) {
            reindex(ch.get());
            sdoc->root->append_child(std::move(ch));
        }
        sdoc->title = parsed->title;
        sdoc->next_id = br->doc->next_id;
        sdoc->mark_dirty();
        br->doc->mark_dirty();

        // Collect & execute <script> tags written via document.write() inside the iframe realm
        std::vector<Node*> scripts;
        std::function<void(Node*)> collect_sc = [&](Node* sn) {
            if (!sn) return;
            if (sn->is_element() && sn->tag == "script") scripts.push_back(sn);
            for (const auto& ch : sn->children) collect_sc(ch.get());
        };
        collect_sc(sdoc->root.get());

        // Resolve iframe URL for script evaluation
        std::string base_url = br->url;
        if (iframe_el->has_attr("src")) {
            Url u = Url::resolve(Url::parse(br->url), iframe_el->attr("src"));
            if (u.valid) base_url = u.str();
        }
        JSVal blob_map = r->globals[r->internGlobal("__brwsr_blob_urls")];
        JSVal blob_get = isTag(blob_map, TAG_OBJ) ? r->getProp(blob_map, r->internProp("get")) : JS_UNDEF;
        JSVal get_win = r->globals[r->internGlobal("__brwsr_iframe_window")];
        if (!isTag(get_win, TAG_FUNC)) return JS_UNDEF;
        JSVal iframe_val = wrap_node(br, iframe_el);
        JSVal url_val = fromPtr(TAG_STR, r->newString(base_url));
        JSVal gargs[2] = { iframe_val, url_val };
        JSVal iwin = r->call(get_win, r->globalThisVal, gargs, 2);
        if (!isTag(iwin, TAG_OBJ)) return JS_UNDEF;
        JSVal idoc = r->getProp(iwin, r->internProp("document"));
        JSVal iloc = r->getProp(iwin, r->internProp("location"));
        JSVal ihist = r->getProp(iwin, r->internProp("history"));
        JSVal iown = r->getProp(iwin, r->internProp("_brwsr_own"));

        for (Node* sc : scripts) {
            if (sc->has_attr("nomodule")) continue;
            std::string type = ascii_lower(trim(sc->attr("type")));
            if (!type.empty() && type != "module" && type != "text/javascript" &&
                type != "application/javascript" && type != "application/x-javascript") continue;
            std::string code;
            if (sc->has_attr("src")) {
                std::string raw_src(sc->attr("src"));
                if (ascii_istarts_with(raw_src, "blob:") && isTag(blob_get, TAG_FUNC)) {
                    JSVal kv = fromPtr(TAG_STR, r->newString(raw_src));
                    JSVal bv = r->call(blob_get, blob_map, &kv, 1);
                    if (isTag(bv, TAG_STR)) code = r->toString(bv);
                } else if (br->http_fetcher && *br->http_fetcher) {
                    Url su = Url::resolve(Url::parse(base_url), raw_src);
                    if (su.valid) {
                        JsHttpRequest hreq;
                        hreq.url = su.str();
                        JsHttpResponse hres;
                        const double t_io0 = vmNowMs();
                        const bool hok = (*br->http_fetcher)(hreq, hres);
                        const double io_ms = vmNowMs() - t_io0;
                        if (r->execDeadlineMs > 0.0 && io_ms > 0.0) r->execDeadlineMs += io_ms;
                        if (hok && hres.status >= 200 && hres.status < 300) {
                            code = std::move(hres.body);
                        }
                    }
                }
            } else {
                code = sc->text_content();
            }
            if (code.empty()) continue;

            // Execute inside the iframe's Window/Document realm
            ErrFrame ef;
            r->pushErrFrame(ef);
            if (setjmp(ef.env) == 0) {
                auto new_decls = extract_top_level_decls(code);
                std::unordered_set<std::string> new_decl_set(new_decls.begin(), new_decls.end());
                std::vector<JSVal> arg_vals = {
                    iwin, iwin, iwin, idoc, iloc, r->globalThisVal, r->globalThisVal,
                    iframe_val, ihist,
                    r->getProp(iwin, r->internProp("addEventListener")),
                    r->getProp(iwin, r->internProp("removeEventListener")),
                    r->getProp(iwin, r->internProp("dispatchEvent")),
                    r->getProp(iwin, r->internProp("postMessage"))
                };
                std::string wrapped = "(function(window,self,globalThis,document,location,parent,top,frameElement,history,addEventListener,removeEventListener,dispatchEvent,postMessage";
                if (isTag(iown, TAG_OBJ)) {
                    JSVal obj_ctor = r->globals[r->internGlobal("Object")];
                    JSVal keys_fn = isTag(obj_ctor, TAG_FUNC) ? r->getProp(obj_ctor, r->internProp("keys")) : JS_UNDEF;
                    if (isTag(keys_fn, TAG_FUNC)) {
                        JSVal karr = r->call(keys_fn, obj_ctor, &iown, 1);
                        if (isTag(karr, TAG_ARR)) {
                            JSArray* arr = asPtr<JSArray>(karr);
                            for (u32 ki = 0; ki < arr->len; ++ki) {
                                std::string nm = r->toString(arr->data[ki]);
                                if (nm.empty() || new_decl_set.count(nm) || nm == "window" || nm == "self" || nm == "globalThis" ||
                                    nm == "document" || nm == "location" || nm == "parent" || nm == "top" ||
                                    nm == "frameElement" || nm == "history" || nm == "frames" || nm == "name" ||
                                    nm == "innerWidth" || nm == "innerHeight" || nm == "outerWidth" || nm == "outerHeight" ||
                                    nm == "devicePixelRatio" || nm == "scrollX" || nm == "scrollY" ||
                                    nm == "pageXOffset" || nm == "pageYOffset" || nm == "scrollTo" ||
                                    nm == "scrollBy" || nm == "scroll" || nm == "focus" || nm == "blur" ||
                                    nm == "close" || nm == "addEventListener" || nm == "removeEventListener" ||
                                    nm == "dispatchEvent" || nm == "postMessage" || nm == "_brwsr_own") continue;
                                bool ok = (nm[0] >= 'a' && nm[0] <= 'z') || (nm[0] >= 'A' && nm[0] <= 'Z') || nm[0] == '_' || nm[0] == '$';
                                for (size_t k = 1; ok && k < nm.size(); ++k) {
                                    char c = nm[k];
                                    ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
                                }
                                if (!ok) continue;
                                wrapped += ',';
                                wrapped += nm;
                                arg_vals.push_back(r->getObjProp(asPtr<JSObject>(iown), r->internProp(nm)));
                            }
                        }
                    }
                }
                wrapped += "){\n";
                wrapped += code;
                wrapped += "\n";
                for (const auto& nm : new_decls) {
                    wrapped += "try{if(typeof ";
                    wrapped += nm;
                    wrapped += "!=='undefined')window.";
                    wrapped += nm;
                    wrapped += "=";
                    wrapped += nm;
                    wrapped += ";}catch(_){}\n";
                }
                wrapped += "})";
                GcFrame gf2{r->gcTop, arg_vals.data(), static_cast<u32>(arg_vals.size())};
                r->gcTop = &gf2;
                Parser parser(wrapped, r);
                Ast* prog = parser.parseProgram();
                if (wrapped.find("import") != std::string::npos) rewrite_dyn_imports(parser);
                Compiler comp(*r);
                JSProto* p = comp.compileProgram(prog, true);
                JSClosure* outer = r->newClosure(p);
                JSVal fn_val = r->runFunc(outer, r->globalThisVal, nullptr, 0);
                if (isTag(fn_val, TAG_FUNC)) {
                    r->call(fn_val, iwin, arg_vals.data(), static_cast<u32>(arg_vals.size()));
                }
                if (r->callDepth == 0) r->drainMicrotasks();
                r->gcTop = gf2.prev;
                r->errTop = ef.prev;
            } else {
                r->errTop = ef.prev;
            }
        }
        return JS_UNDEF;
    }, "__brwsr_iframe_write");

    rt->globals[rt->internGlobal("__brwsr_ws_open")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_NULL;
        Url u = Url::parse(r->toString(a[0]));
        std::string origin = (argc >= 2) ? r->toString(a[1]) : std::string();
        std::string prot = (argc >= 3) ? r->toString(a[2]) : std::string();
        auto ws = std::make_unique<WebSocketClient>();
        if (!ws->connect(u, origin, prot)) return JS_NULL;
        uint32_t id = br->next_ws_id++;
        std::string neg_prot = ws->protocol();
        br->websockets[id] = std::move(ws);
        JSObject* o = r->newObject(0, r->objProto);
        r->setObjProp(o, r->internProp("id"), fromNum(static_cast<double>(id)));
        r->setObjProp(o, r->internProp("protocol"), fromPtr(TAG_STR, r->newString(neg_prot)));
        return fromPtr(TAG_OBJ, o);
    }, "__brwsr_ws_open");

    rt->globals[rt->internGlobal("__brwsr_ws_send")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2) return JS_FALSE;
        uint32_t id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->websockets.find(id);
        if (it == br->websockets.end() || !it->second) return JS_FALSE;
        if (isTag(a[1], TAG_TYPED)) {
            uint8_t* p = nullptr; size_t n = 0;
            if (ta_valid_bytes(asPtr<JSTypedArray>(a[1]), p, n)) {
                return it->second->send_binary(p, n) ? JS_TRUE : JS_FALSE;
            }
        }
        return it->second->send_text(r->toString(a[1])) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_ws_send");

    rt->globals[rt->internGlobal("__brwsr_ws_close")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_UNDEF;
        uint32_t id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->websockets.find(id);
        if (it != br->websockets.end() && it->second) {
            uint16_t code = (argc >= 2) ? static_cast<uint16_t>(toNumber(a[1])) : 1000u;
            std::string reason = (argc >= 3) ? r->toString(a[2]) : std::string();
            it->second->close(code, reason);
            br->websockets.erase(it);
        }
        return JS_UNDEF;
    }, "__brwsr_ws_close");

    rt->globals[rt->internGlobal("__brwsr_parse_sse")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 1) return fromPtr(TAG_ARR, r->newArray(0));
        std::string body = r->toString(a[0]);
        SseParser parser;
        std::vector<SseEvent> evs;
        parser.feed(body, evs);
        parser.flush(evs);
        JSArray* arr = r->newArray(static_cast<u32>(evs.size()));
        JSVal arr_root = fromPtr(TAG_ARR, arr);
        GcFrame gf{r->gcTop, &arr_root, 1};
        r->gcTop = &gf;
        for (size_t i = 0; i < evs.size(); ++i) {
            JSObject* o = r->newObject(0, r->objProto);
            JSVal oroot = fromPtr(TAG_OBJ, o);
            GcFrame gf2{r->gcTop, &oroot, 1};
            r->gcTop = &gf2;
            r->setObjProp(o, r->internProp("type"), fromPtr(TAG_STR, r->newString(evs[i].event_type)));
            r->setObjProp(o, r->internProp("data"), fromPtr(TAG_STR, r->newString(evs[i].data)));
            r->setObjProp(o, r->internProp("lastEventId"), fromPtr(TAG_STR, r->newString(evs[i].last_event_id)));
            arr->data[i] = oroot;
            arr->flags |= ARR_HAS_HEAP;
            r->gcTop = gf2.prev;
        }
        arr->len = static_cast<u32>(evs.size());
        r->gcTop = gf.prev;
        return arr_root;
    }, "__brwsr_parse_sse");

    // --- Origin-keyed persistent localStorage & IndexedDB backing store ---
    rt->globals[rt->internGlobal("__brwsr_storage_load")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return fromPtr(TAG_ARR, r->newArray(0));
        std::string path = storage_file_for_origin(br->url, "ls");
        if (path.empty()) return fromPtr(TAG_ARR, r->newArray(0));
        FILE* fp = std::fopen(path.c_str(), "rb");
        if (!fp) return fromPtr(TAG_ARR, r->newArray(0));
        std::vector<std::pair<std::string, std::string>> pairs;
        uint32_t count = 0;
        if (std::fread(&count, 4, 1, fp) == 1) {
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t kl = 0, vl = 0;
                if (std::fread(&kl, 4, 1, fp) != 1 || std::fread(&vl, 4, 1, fp) != 1) break;
                std::string k(kl, '\0'), v(vl, '\0');
                if (kl && std::fread(&k[0], 1, kl, fp) != kl) break;
                if (vl && std::fread(&v[0], 1, vl, fp) != vl) break;
                pairs.emplace_back(std::move(k), std::move(v));
            }
        }
        std::fclose(fp);
        JSArray* arr = r->newArray(static_cast<u32>(pairs.size()));
        JSVal root = fromPtr(TAG_ARR, arr);
        GcFrame gf{r->gcTop, &root, 1};
        r->gcTop = &gf;
        for (size_t i = 0; i < pairs.size(); ++i) {
            JSArray* p = r->newArray(2);
            JSVal pr = fromPtr(TAG_ARR, p);
            GcFrame gf2{r->gcTop, &pr, 1};
            r->gcTop = &gf2;
            p->data[0] = fromPtr(TAG_STR, r->newString(pairs[i].first));
            p->data[1] = fromPtr(TAG_STR, r->newString(pairs[i].second));
            p->len = 2;
            p->flags |= ARR_HAS_HEAP;
            arr->data[i] = pr;
            arr->flags |= ARR_HAS_HEAP;
            r->gcTop = gf2.prev;
        }
        arr->len = static_cast<u32>(pairs.size());
        r->gcTop = gf.prev;
        return root;
    }, "__brwsr_storage_load");

    rt->globals[rt->internGlobal("__brwsr_storage_save")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1 || !isTag(a[0], TAG_ARR)) return JS_UNDEF;
        std::string path = storage_file_for_origin(br->url, "ls");
        if (path.empty()) return JS_UNDEF;
        JSVal arr_root = a[0];
        GcFrame gf{r->gcTop, &arr_root, 1};
        r->gcTop = &gf;
        // Snapshot pairs safely across potential re-entrant toString() / GC
        std::vector<std::pair<std::string, std::string>> items;
        size_t total_bytes = 0;
        constexpr size_t kQuotaBytes = 5u << 20;
        for (u32 i = 0; ; ++i) {
            JSArray* arr = asPtr<JSArray>(arr_root);
            if (!arr || i >= arr->len) break;
            JSVal entry = arr->data[i];
            if (!isTag(entry, TAG_ARR)) continue;
            JSVal eroot = entry;
            GcFrame gf2{r->gcTop, &eroot, 1};
            r->gcTop = &gf2;
            JSArray* p = asPtr<JSArray>(eroot);
            std::string k, v;
            bool ok = false;
            if (p && p->len >= 2) {
                JSVal kv = p->data[0];
                JSVal vv = p->data[1];
                k = r->toString(kv);
                v = r->toString(vv);
                ok = true;
            }
            r->gcTop = gf2.prev;
            if (ok && total_bytes + k.size() + v.size() <= kQuotaBytes) {
                total_bytes += k.size() + v.size();
                items.emplace_back(std::move(k), std::move(v));
            }
        }
        r->gcTop = gf.prev;
        FILE* fp = std::fopen(path.c_str(), "wb");
        if (!fp) return JS_UNDEF;
        uint32_t count = static_cast<uint32_t>(items.size());
        std::fwrite(&count, 4, 1, fp);
        for (const auto& kv : items) {
            uint32_t kl = static_cast<uint32_t>(kv.first.size());
            uint32_t vl = static_cast<uint32_t>(kv.second.size());
            std::fwrite(&kl, 4, 1, fp);
            std::fwrite(&vl, 4, 1, fp);
            if (kl) std::fwrite(kv.first.data(), 1, kl, fp);
            if (vl) std::fwrite(kv.second.data(), 1, vl, fp);
        }
        std::fclose(fp);
        return JS_UNDEF;
    }, "__brwsr_storage_save");

    rt->globals[rt->internGlobal("__brwsr_idb_load")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return JS_NULL;
        std::string path = storage_file_for_origin(br->url, "idb");
        if (path.empty()) return JS_NULL;
        FILE* fp = std::fopen(path.c_str(), "rb");
        if (!fp) return JS_NULL;
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        std::string content;
        if (sz > 0) {
            content.resize(static_cast<size_t>(sz));
            if (std::fread(&content[0], 1, content.size(), fp) != content.size()) content.clear();
        }
        std::fclose(fp);
        return content.empty() ? JS_NULL : fromPtr(TAG_STR, r->newString(content));
    }, "__brwsr_idb_load");

    rt->globals[rt->internGlobal("__brwsr_idb_save")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_UNDEF;
        std::string path = storage_file_for_origin(br->url, "idb");
        if (path.empty()) return JS_UNDEF;
        std::string content = r->toString(a[0]);
        if (FILE* fp = std::fopen(path.c_str(), "wb")) {
            if (!content.empty()) std::fwrite(content.data(), 1, content.size(), fp);
            std::fclose(fp);
        }
        return JS_UNDEF;
    }, "__brwsr_idb_save");

    // --- W3C Web Cryptography native hooks ---
    rt->globals[rt->internGlobal("__brwsr_crypto_random")] = make_native_fn(rt, [](JSRuntime*, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc >= 1 && isTag(a[0], TAG_TYPED)) {
            uint8_t* p = nullptr; size_t n = 0;
            if (ta_valid_bytes(asPtr<JSTypedArray>(a[0]), p, n)) {
                // W3C WebCrypto §10.1: QuotaExceededError above 65536 bytes
                if (n > 65536u) n = 65536u;
                webcrypto_random(p, n);
            }
        }
        return JS_UNDEF;
    }, "__brwsr_crypto_random");

    rt->globals[rt->internGlobal("__brwsr_crypto_uuid")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        return fromPtr(TAG_STR, r->newString(webcrypto_random_uuid()));
    }, "__brwsr_crypto_uuid");

    rt->globals[rt->internGlobal("__brwsr_crypto_copy_ab")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        std::vector<uint8_t> bytes;
        if (argc < 1 || !extract_bytes_val(r, a[0], bytes)) return JS_NULL;
        return make_array_buffer(r, bytes.data(), bytes.size());
    }, "__brwsr_crypto_copy_ab");

    rt->globals[rt->internGlobal("__brwsr_crypto_digest")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 2) return JS_NULL;
        std::string alg = r->toString(a[0]);
        std::vector<uint8_t> in, out;
        if (!extract_bytes_val(r, a[1], in)) return JS_NULL;
        if (!webcrypto_digest(alg, in.data(), in.size(), out)) return JS_NULL;
        return make_array_buffer(r, out.data(), out.size());
    }, "__brwsr_crypto_digest");

    rt->globals[rt->internGlobal("__brwsr_crypto_aes_gcm")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 5) return JS_NULL;
        bool enc = isTruthy(a[0]);
        std::vector<uint8_t> key, iv, aad, data, out;
        if (!extract_bytes_val(r, a[1], key) || !extract_bytes_val(r, a[2], iv) || !extract_bytes_val(r, a[4], data))
            return JS_NULL;
        if (a[3] != JS_NULL && a[3] != JS_UNDEF) extract_bytes_val(r, a[3], aad);
        bool ok = enc
            ? webcrypto_aes_gcm_encrypt(key.data(), key.size(), iv.data(), iv.size(), aad.data(), aad.size(), data.data(), data.size(), out)
            : webcrypto_aes_gcm_decrypt(key.data(), key.size(), iv.data(), iv.size(), aad.data(), aad.size(), data.data(), data.size(), out);
        return ok ? make_array_buffer(r, out.data(), out.size()) : JS_NULL;
    }, "__brwsr_crypto_aes_gcm");

    rt->globals[rt->internGlobal("__brwsr_crypto_aes_ctr")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 4) return JS_NULL;
        std::vector<uint8_t> key, ctr, data, out;
        if (!extract_bytes_val(r, a[0], key) || !extract_bytes_val(r, a[1], ctr) || ctr.size() != 16 || !extract_bytes_val(r, a[3], data))
            return JS_NULL;
        size_t bits = static_cast<size_t>(std::clamp(static_cast<int>(toNumber(a[2])), 1, 128));
        if (!webcrypto_aes_ctr_crypt(key.data(), key.size(), ctr.data(), bits, data.data(), data.size(), out))
            return JS_NULL;
        return make_array_buffer(r, out.data(), out.size());
    }, "__brwsr_crypto_aes_ctr");

    rt->globals[rt->internGlobal("__brwsr_crypto_hmac_sign")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 3) return JS_NULL;
        std::string hash = r->toString(a[0]);
        std::vector<uint8_t> key, data, out;
        if (!extract_bytes_val(r, a[1], key) || !extract_bytes_val(r, a[2], data)) return JS_NULL;
        if (!webcrypto_hmac_sign(hash, key.data(), key.size(), data.data(), data.size(), out)) return JS_NULL;
        return make_array_buffer(r, out.data(), out.size());
    }, "__brwsr_crypto_hmac_sign");

    rt->globals[rt->internGlobal("__brwsr_crypto_hmac_verify")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 4) return JS_FALSE;
        std::string hash = r->toString(a[0]);
        std::vector<uint8_t> key, sig, data;
        if (!extract_bytes_val(r, a[1], key) || !extract_bytes_val(r, a[2], sig) || !extract_bytes_val(r, a[3], data))
            return JS_FALSE;
        return webcrypto_hmac_verify(hash, key.data(), key.size(), sig.data(), sig.size(), data.data(), data.size())
            ? JS_TRUE : JS_FALSE;
    }, "__brwsr_crypto_hmac_verify");

    rt->globals[rt->internGlobal("__brwsr_crypto_pbkdf2")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 5) return JS_NULL;
        std::string hash = r->toString(a[0]);
        std::vector<uint8_t> pass, salt, out;
        if (!extract_bytes_val(r, a[1], pass) || !extract_bytes_val(r, a[2], salt)) return JS_NULL;
        uint32_t iters = static_cast<uint32_t>(std::max(1.0, toNumber(a[3])));
        size_t out_len = static_cast<size_t>(std::clamp(static_cast<int>(toNumber(a[4])), 1, 4096));
        if (!webcrypto_pbkdf2(hash, pass.data(), pass.size(), salt.data(), salt.size(), iters, out_len, out))
            return JS_NULL;
        return make_array_buffer(r, out.data(), out.size());
    }, "__brwsr_crypto_pbkdf2");

    // --- Dedicated Web Worker native hooks (isolated child JSRuntime) ---
    rt->globals[rt->internGlobal("__brwsr_worker_create")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_NULL;
        std::string code = r->toString(a[0]);
        auto ws = std::make_unique<DomBridge::WorkerState>();
        ws->rt = std::make_unique<JSRuntime>();
        ws->rt->jitEnabled = (std::getenv("BRWSR_NO_JIT") == nullptr);
        JSRuntime* wrt = ws->rt.get();
        worker_rt_map()[wrt] = ws.get();

        wrt->globals[wrt->internGlobal("self")] = wrt->globalThisVal;
        wrt->globals[wrt->internGlobal("__w_post")] = make_native_fn(wrt, [](JSRuntime* wr, JSVal, const JSVal* wa, u32 wac) -> JSVal {
            auto it = worker_rt_map().find(wr);
            if (it != worker_rt_map().end() && it->second && wac >= 1)
                it->second->outbox.push_back(wr->toString(wa[0]));
            return JS_UNDEF;
        }, "__w_post");

        wrt->globals[wrt->internGlobal("__w_has_webgl2")] = make_native_fn(wrt, [](JSRuntime*, JSVal, const JSVal*, u32) -> JSVal {
            WebGLContext probe(1, 1, true);
            return probe.is_webgl2() ? JS_TRUE : JS_FALSE;
        }, "__w_has_webgl2");

        std::string prelude =
            "globalThis.self = globalThis;\n"
            "globalThis.postMessage = function(v){ try { __w_post(JSON.stringify(v === undefined ? null : v)); } catch(_) { __w_post('null'); } };\n"
            "globalThis.onmessage = null;\n"
            "globalThis.onerror = null;\n"
            "globalThis.close = function(){};\n"
            "globalThis.importScripts = function(){};\n"
            "globalThis._w_listeners = Object.create(null);\n"
            "globalThis.addEventListener = function(t, fn) {\n"
            "  if (typeof fn !== 'function' && (!fn || typeof fn.handleEvent !== 'function')) return;\n"
            "  var k = String(t); if (!globalThis._w_listeners[k]) globalThis._w_listeners[k] = [];\n"
            "  if (globalThis._w_listeners[k].indexOf(fn) < 0) globalThis._w_listeners[k].push(fn);\n"
            "};\n"
            "globalThis.removeEventListener = function(t, fn) {\n"
            "  var arr = globalThis._w_listeners[String(t)];\n"
            "  if (!arr) return; var i = arr.indexOf(fn); if (i >= 0) arr.splice(i, 1);\n"
            "};\n"
            "globalThis.dispatchEvent = function(ev) {\n"
            "  if (!ev || !ev.type) return true;\n"
            "  var arr = (globalThis._w_listeners[String(ev.type)] || []).slice();\n"
            "  for (var i = 0; i < arr.length; i++) {\n"
            "    var fn = arr[i];\n"
            "    if (typeof fn === 'function') fn.call(globalThis, ev);\n"
            "    else if (fn && typeof fn.handleEvent === 'function') fn.handleEvent(ev);\n"
            "  }\n"
            "  return !ev.defaultPrevented;\n"
            "};\n"
            "globalThis.navigator = { userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36', language: 'en-US', languages: ['en-US', 'en'], onLine: true, hardwareConcurrency: 4 };\n"
            "globalThis.location = { href: 'about:blank', origin: 'null', protocol: 'about:', host: '', hostname: '', port: '', pathname: 'blank', search: '', hash: '' };\n"
            "if (!globalThis.performance) globalThis.performance = { timeOrigin: Date.now(), now: function(){ return Date.now() - this.timeOrigin; } };\n"
            "globalThis.OffscreenCanvas = class OffscreenCanvas {\n"
            "  constructor(w, h) { this.width = Math.max(0, w | 0); this.height = Math.max(0, h | 0); }\n"
            "  getContext(type) {\n"
            "    var t = String(type || '').toLowerCase();\n"
            "    if (t === 'webgl2') return __w_has_webgl2() ? { canvas: this, VERSION: 0x1F02, getParameter: function(){ return 'WebGL 2.0'; } } : null;\n"
            "    if (t === 'webgl' || t === 'experimental-webgl') return { canvas: this, VERSION: 0x1F02, getParameter: function(){ return 'WebGL 1.0'; } };\n"
            "    if (t === '2d') return { canvas: this };\n"
            "    return null;\n"
            "  }\n"
            "};\n"
            "globalThis.__w_deliver = function(raw){\n"
            "  var d = raw; try { d = JSON.parse(raw); } catch(_){}\n"
            "  var ev = { type: 'message', data: d, target: globalThis, currentTarget: globalThis };\n"
            "  globalThis.dispatchEvent(ev);\n"
            "  if (typeof globalThis.onmessage === 'function') globalThis.onmessage(ev);\n"
            "};\n";
        std::string full_src = prelude + code;
        ErrFrame ef;
        wrt->pushErrFrame(ef);
        bool ok = false;
        if (setjmp(ef.env) == 0) {
            Parser parser(full_src, wrt);
            Ast* prog = parser.parseProgram();
            Compiler comp(*wrt);
            JSProto* p = comp.compileProgram(prog, false);
            JSClosure* cl = wrt->newClosure(p);
            wrt->runFunc(cl, wrt->globalThisVal, nullptr, 0);
            wrt->drainMicrotasks();
            wrt->errTop = ef.prev;
            ok = true;
        } else {
            wrt->errTop = ef.prev;
        }
        if (!ok) {
            worker_rt_map().erase(wrt);
            return JS_NULL;
        }

        uint32_t id = br->next_worker_id++;
        std::vector<std::string> msgs = std::move(ws->outbox);
        ws->outbox.clear();
        br->workers[id] = std::move(ws);

        JSObject* o = r->newObject(0, r->objProto);
        JSArray* arr = r->newArray(static_cast<u32>(msgs.size()));
        JSVal roots[2] = { fromPtr(TAG_OBJ, o), fromPtr(TAG_ARR, arr) };
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        for (size_t i = 0; i < msgs.size(); ++i) {
            arr->data[i] = fromPtr(TAG_STR, r->newString(msgs[i]));
            arr->flags |= ARR_HAS_HEAP;
        }
        arr->len = static_cast<u32>(msgs.size());
        r->setObjProp(o, r->internProp("id"), fromNum(static_cast<double>(id)));
        r->setObjProp(o, r->internProp("messages"), roots[1]);
        r->gcTop = gf.prev;
        return roots[0];
    }, "__brwsr_worker_create");

    rt->globals[rt->internGlobal("__brwsr_worker_post")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2) return fromPtr(TAG_ARR, r->newArray(0));
        uint32_t id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->workers.find(id);
        if (it == br->workers.end() || !it->second || !it->second->rt || it->second->terminated)
            return fromPtr(TAG_ARR, r->newArray(0));
        auto* ws = it->second.get();
        JSRuntime* wrt = ws->rt.get();
        std::string payload = r->toString(a[1]);
        JSVal fn = wrt->globals[wrt->internGlobal("__w_deliver")];
        if (isTag(fn, TAG_FUNC)) {
            ErrFrame ef;
            wrt->pushErrFrame(ef);
            if (setjmp(ef.env) == 0) {
                JSVal arg = fromPtr(TAG_STR, wrt->newString(payload));
                GcFrame gf{wrt->gcTop, &arg, 1};
                wrt->gcTop = &gf;
                wrt->runFunc(asPtr<JSClosure>(fn), wrt->globalThisVal, &arg, 1);
                wrt->drainMicrotasks();
                wrt->gcTop = gf.prev;
                wrt->errTop = ef.prev;
            } else {
                wrt->errTop = ef.prev;
            }
        }
        std::vector<std::string> msgs = std::move(ws->outbox);
        ws->outbox.clear();
        JSArray* arr = r->newArray(static_cast<u32>(msgs.size()));
        JSVal root = fromPtr(TAG_ARR, arr);
        GcFrame gf{r->gcTop, &root, 1};
        r->gcTop = &gf;
        for (size_t i = 0; i < msgs.size(); ++i) {
            arr->data[i] = fromPtr(TAG_STR, r->newString(msgs[i]));
            arr->flags |= ARR_HAS_HEAP;
        }
        arr->len = static_cast<u32>(msgs.size());
        r->gcTop = gf.prev;
        return root;
    }, "__brwsr_worker_post");

    rt->globals[rt->internGlobal("__brwsr_worker_terminate")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_UNDEF;
        uint32_t id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->workers.find(id);
        if (it != br->workers.end()) {
            if (it->second && it->second->rt) worker_rt_map().erase(it->second->rt.get());
            br->workers.erase(it);
        }
        return JS_UNDEF;
    }, "__brwsr_worker_terminate");

#ifndef RIVR_JS_WASM
    // --- Fallback WebAssembly 1.0 interpreter hooks (superseded by rivr Wasm 2.0 JIT when RIVR_JS_WASM is enabled) ---
    rt->globals[rt->internGlobal("__brwsr_wasm_validate")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        std::vector<uint8_t> bytes;
        if (argc < 1 || !extract_bytes_val(r, a[0], bytes)) return JS_FALSE;
        return wasm_validate(bytes.data(), bytes.size()) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_wasm_validate");

    rt->globals[rt->internGlobal("__brwsr_wasm_compile")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        std::vector<uint8_t> bytes;
        if (!br || argc < 1 || !extract_bytes_val(r, a[0], bytes)) return JS_NULL;
        auto mod = std::make_shared<WasmModule>();
        if (!wasm_parse_module(bytes.data(), bytes.size(), *mod)) return JS_NULL;
        uint32_t id = br->next_wasm_id++;
        br->wasm_modules[id] = mod;
        JSObject* o = r->newObject(0, r->objProto);
        JSArray* exps = r->newArray(static_cast<u32>(mod->exports.size()));
        JSVal roots[2] = { fromPtr(TAG_OBJ, o), fromPtr(TAG_ARR, exps) };
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        for (size_t i = 0; i < mod->exports.size(); ++i) {
            JSObject* eo = r->newObject(0, r->objProto);
            JSVal er = fromPtr(TAG_OBJ, eo);
            GcFrame gf2{r->gcTop, &er, 1};
            r->gcTop = &gf2;
            r->setObjProp(eo, r->internProp("name"), fromPtr(TAG_STR, r->newString(mod->exports[i].name)));
            r->setObjProp(eo, r->internProp("kind"), fromNum(mod->exports[i].kind));
            r->setObjProp(eo, r->internProp("index"), fromNum(mod->exports[i].index));
            exps->data[i] = er;
            exps->flags |= ARR_HAS_HEAP;
            r->gcTop = gf2.prev;
        }
        exps->len = static_cast<u32>(mod->exports.size());
        r->setObjProp(o, r->internProp("id"), fromNum(static_cast<double>(id)));
        r->setObjProp(o, r->internProp("exports"), roots[1]);
        r->gcTop = gf.prev;
        return roots[0];
    }, "__brwsr_wasm_compile");

    rt->globals[rt->internGlobal("__brwsr_wasm_instantiate")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_NULL;
        uint32_t mod_id = static_cast<uint32_t>(toNumber(a[0]));
        auto mit = br->wasm_modules.find(mod_id);
        if (mit == br->wasm_modules.end() || !mit->second) return JS_NULL;
        auto mod = mit->second;

        std::unordered_map<std::string, WasmHostFunc> host_imports;
        std::shared_ptr<WasmMemory> ext_mem;
        if (argc >= 2 && isTag(a[1], TAG_OBJ)) {
            for (const auto& imp : mod->imports) {
                JSVal mobj = r->getProp(a[1], r->internProp(imp.module));
                if (!isTag(mobj, TAG_OBJ)) continue;
                JSVal fval = r->getProp(mobj, r->internProp(imp.name));
                if (imp.kind == 0 && isTag(fval, TAG_FUNC)) {
                    JSClosure* cl = asPtr<JSClosure>(fval);
                    cl->flags |= GC_PIN;
                    ClosureSlabPool::markSlow(cl);
                    const WasmFuncType ft = (imp.type_idx < mod->types.size()) ? mod->types[imp.type_idx] : WasmFuncType{};
                    host_imports[imp.module + "." + imp.name] = [r, cl, ft](const std::vector<WasmVal>& wargs, std::vector<WasmVal>& wres) -> bool {
                        std::vector<JSVal> jargs;
                        jargs.reserve(wargs.size());
                        for (const auto& wv : wargs) {
                            if (wv.type == WasmValType::I32) jargs.push_back(fromNum(wv.u.i32));
                            else if (wv.type == WasmValType::I64) jargs.push_back(fromNum(static_cast<double>(wv.u.i64)));
                            else if (wv.type == WasmValType::F32) jargs.push_back(fromNum(wv.u.f32));
                            else jargs.push_back(fromNum(wv.u.f64));
                        }
                        JSVal ret = r->runFunc(cl, r->globalThisVal, jargs.empty() ? nullptr : jargs.data(), static_cast<u32>(jargs.size()));
                        wres.clear();
                        if (!ft.results.empty()) {
                            double d = toNumber(ret);
                            if (ft.results[0] == WasmValType::I32) wres.push_back(WasmVal::make_i32(static_cast<int32_t>(d)));
                            else if (ft.results[0] == WasmValType::I64) wres.push_back(WasmVal::make_i64(static_cast<int64_t>(d)));
                            else if (ft.results[0] == WasmValType::F32) wres.push_back(WasmVal::make_f32(static_cast<float>(d)));
                            else wres.push_back(WasmVal::make_f64(d));
                        }
                        return true;
                    };
                } else if (imp.kind == 2 && isTag(fval, TAG_OBJ)) {
                    JSVal mid = r->getProp(fval, r->internProp("_id"));
                    if (isNum(mid)) {
                        auto memit = br->wasm_memories.find(static_cast<uint32_t>(asNum(mid)));
                        if (memit != br->wasm_memories.end()) ext_mem = memit->second;
                    }
                }
            }
        }

        auto inst = std::make_shared<WasmInstance>();
        if (!inst->instantiate(mod, host_imports, ext_mem)) return JS_NULL;
        uint32_t inst_id = br->next_wasm_id++;
        br->wasm_instances[inst_id] = inst;
        uint32_t mem_id = 0;
        if (inst->memory()) {
            mem_id = br->next_wasm_id++;
            br->wasm_memories[mem_id] = inst->memory();
        }

        JSObject* o = r->newObject(0, r->objProto);
        JSArray* exps = r->newArray(static_cast<u32>(mod->exports.size()));
        JSVal roots[2] = { fromPtr(TAG_OBJ, o), fromPtr(TAG_ARR, exps) };
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        for (size_t i = 0; i < mod->exports.size(); ++i) {
            const auto& ex = mod->exports[i];
            JSObject* eo = r->newObject(0, r->objProto);
            JSVal er = fromPtr(TAG_OBJ, eo);
            GcFrame gf2{r->gcTop, &er, 1};
            r->gcTop = &gf2;
            r->setObjProp(eo, r->internProp("name"), fromPtr(TAG_STR, r->newString(ex.name)));
            r->setObjProp(eo, r->internProp("kind"), fromNum(ex.kind));
            if (ex.kind == 3 && ex.index < inst->globals().size()) {
                const auto& gv = inst->globals()[ex.index];
                double d = (gv.type == WasmValType::I32) ? gv.u.i32 : (gv.type == WasmValType::F32 ? gv.u.f32 : gv.u.f64);
                r->setObjProp(eo, r->internProp("value"), fromNum(d));
            }
            exps->data[i] = er;
            exps->flags |= ARR_HAS_HEAP;
            r->gcTop = gf2.prev;
        }
        exps->len = static_cast<u32>(mod->exports.size());
        r->setObjProp(o, r->internProp("id"), fromNum(static_cast<double>(inst_id)));
        r->setObjProp(o, r->internProp("memId"), fromNum(static_cast<double>(mem_id)));
        r->setObjProp(o, r->internProp("exports"), roots[1]);
        r->gcTop = gf.prev;
        return roots[0];
    }, "__brwsr_wasm_instantiate");

    rt->globals[rt->internGlobal("__brwsr_wasm_call")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2) return JS_UNDEF;
        uint32_t inst_id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->wasm_instances.find(inst_id);
        if (it == br->wasm_instances.end() || !it->second) return JS_UNDEF;
        std::string fname = r->toString(a[1]);
        const WasmModule* mod = it->second->module();
        const WasmFuncType* ft = nullptr;
        uint32_t imp_funcs = 0;
        for (const auto& imp : mod->imports) if (imp.kind == 0) ++imp_funcs;
        for (const auto& ex : mod->exports) {
            if (ex.kind == 0 && ex.name == fname) {
                if (ex.index >= imp_funcs && (ex.index - imp_funcs) < mod->funcs.size())
                    ft = &mod->types[mod->funcs[ex.index - imp_funcs].type_idx];
                break;
            }
        }
        std::vector<WasmVal> wargs;
        if (argc >= 3 && isTag(a[2], TAG_ARR)) {
            JSArray* arr = asPtr<JSArray>(a[2]);
            for (u32 i = 0; i < arr->len; ++i) {
                double d = toNumber(arr->data[i]);
                WasmValType vt = (ft && i < ft->params.size()) ? ft->params[i] : WasmValType::I32;
                if (vt == WasmValType::I32) wargs.push_back(WasmVal::make_i32(static_cast<int32_t>(d)));
                else if (vt == WasmValType::I64) wargs.push_back(WasmVal::make_i64(static_cast<int64_t>(d)));
                else if (vt == WasmValType::F32) wargs.push_back(WasmVal::make_f32(static_cast<float>(d)));
                else wargs.push_back(WasmVal::make_f64(d));
            }
        }
        std::vector<WasmVal> wres;
        if (!it->second->call(fname, wargs, wres) || wres.empty()) return JS_UNDEF;
        const WasmVal& rv = wres[0];
        if (rv.type == WasmValType::I32) return fromNum(rv.u.i32);
        if (rv.type == WasmValType::I64) return fromNum(static_cast<double>(rv.u.i64));
        if (rv.type == WasmValType::F32) return fromNum(rv.u.f32);
        return fromNum(rv.u.f64);
    }, "__brwsr_wasm_call");

    rt->globals[rt->internGlobal("__brwsr_wasm_mem_new")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return fromNum(0);
        uint32_t init = (argc >= 1) ? static_cast<uint32_t>(std::max(0.0, toNumber(a[0]))) : 1u;
        uint32_t maxp = (argc >= 2) ? static_cast<uint32_t>(std::max(double(init), toNumber(a[1]))) : 256u;
        uint32_t id = br->next_wasm_id++;
        br->wasm_memories[id] = std::make_shared<WasmMemory>(init, maxp);
        return fromNum(static_cast<double>(id));
    }, "__brwsr_wasm_mem_new");

    rt->globals[rt->internGlobal("__brwsr_wasm_mem_buffer")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return make_array_buffer(r, nullptr, 0);
        uint32_t id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->wasm_memories.find(id);
        if (it == br->wasm_memories.end() || !it->second) return make_array_buffer(r, nullptr, 0);
        return make_array_buffer(r, it->second->data.data(), it->second->data.size());
    }, "__brwsr_wasm_mem_buffer");

    rt->globals[rt->internGlobal("__brwsr_wasm_mem_grow")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2) return fromNum(-1);
        uint32_t id = static_cast<uint32_t>(toNumber(a[0]));
        auto it = br->wasm_memories.find(id);
        if (it == br->wasm_memories.end() || !it->second) return fromNum(-1);
        return fromNum(it->second->grow(static_cast<uint32_t>(std::max(0.0, toNumber(a[1])))));
    }, "__brwsr_wasm_mem_grow");
#endif

    // W3C Compression Streams API native inflate (deflate / deflate-raw / gzip)
    rt->globals[rt->internGlobal("__brwsr_inflate")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 1) return make_array_buffer(r, nullptr, 0);
        std::vector<uint8_t> in;
        if (!extract_bytes_val(r, a[0], in) || in.empty()) return make_array_buffer(r, nullptr, 0);
        std::string fmt = (argc >= 2) ? ascii_lower(r->toString(a[1])) : std::string("deflate");
        std::vector<uint8_t> out;
        bool ok = false;
        if (fmt == "gzip") {
            if (in.size() >= 18 && in[0] == 0x1F && in[1] == 0x8B && in[2] == 8) {
                uint8_t flg = in[3];
                size_t pos = 10;
                if ((flg & 0x04) && pos + 2 <= in.size()) pos += 2 + abi::rd_le16(in.data() + pos);
                if (flg & 0x08) { while (pos < in.size() && in[pos] != 0) ++pos; ++pos; }
                if (flg & 0x10) { while (pos < in.size() && in[pos] != 0) ++pos; ++pos; }
                if (flg & 0x02) pos += 2;
                if (pos + 8 <= in.size()) {
                    size_t cap = std::max<size_t>(in.size() * 4 + 4096, 16384);
                    for (int attempt = 0; attempt < 16; ++attempt) {
                        out.resize(cap);
                        size_t actual = 0;
                        if (usr::inflate_raw(in.data() + pos, in.size() - pos - 8, out.data(), out.size(), &actual)) {
                            out.resize(actual);
                            ok = true;
                            break;
                        }
                        if (cap > SIZE_MAX / 2) break;
                        cap *= 2;
                    }
                }
            }
        } else {
            size_t cap = std::max<size_t>(in.size() * 4 + 4096, 16384);
            for (int attempt = 0; attempt < 16; ++attempt) {
                out.resize(cap);
                size_t actual = 0;
                if (fmt == "deflate-raw") {
                    if (usr::inflate_raw(in.data(), in.size(), out.data(), out.size(), &actual)) {
                        out.resize(actual); ok = true; break;
                    }
                } else {
                    if (usr::inflate_zlib(in.data(), in.size(), out.data(), out.size(), &actual) ||
                        usr::inflate_raw(in.data(), in.size(), out.data(), out.size(), &actual)) {
                        out.resize(actual); ok = true; break;
                    }
                }
                if (cap > SIZE_MAX / 2) break;
                cap *= 2;
            }
        }
        return ok ? make_array_buffer(r, out.data(), out.size()) : make_array_buffer(r, nullptr, 0);
    }, "__brwsr_inflate");

    // Live capture / MediaRecorder / WebRTC native hooks
    rt->globals[rt->internGlobal("__brwsr_enumerate_devices")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->enumerate_devices_handler || !*br->enumerate_devices_handler)
            return fromPtr(TAG_STR, r->newString("[]"));
        return fromPtr(TAG_STR, r->newString((*br->enumerate_devices_handler)()));
    }, "__brwsr_enumerate_devices");

    rt->globals[rt->internGlobal("__brwsr_capture_open")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->capture_open_handler || !*br->capture_open_handler || argc < 1) return JS_FALSE;
        std::string sid = r->toString(a[0]);
        bool want_v = (argc >= 2) ? isTruthy(a[1]) : true;
        bool want_a = (argc >= 3) ? isTruthy(a[2]) : false;
        bool is_scr = (argc >= 4) ? isTruthy(a[3]) : false;
        return (*br->capture_open_handler)(sid, want_v, want_a, is_scr) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_capture_open");

    rt->globals[rt->internGlobal("__brwsr_attach_stream")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->attach_stream_handler || !*br->attach_stream_handler || argc < 2) return JS_UNDEF;
        Node* n = unwrap_node(r, a[0]);
        if (n) (*br->attach_stream_handler)(n, r->toString(a[1]));
        return JS_UNDEF;
    }, "__brwsr_attach_stream");

    rt->globals[rt->internGlobal("__brwsr_recorder_chunk")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->recorder_chunk_handler || !*br->recorder_chunk_handler || argc < 1)
            return make_array_buffer(r, nullptr, 0);
        std::string sid = r->toString(a[0]);
        std::string mime = (argc >= 2) ? r->toString(a[1]) : std::string("video/mp4");
        std::vector<uint8_t> bytes;
        if (!(*br->recorder_chunk_handler)(sid, mime, bytes) || bytes.empty())
            return make_array_buffer(r, nullptr, 0);
        return make_array_buffer(r, bytes.data(), bytes.size());
    }, "__brwsr_recorder_chunk");

    rt->globals[rt->internGlobal("__brwsr_rtc_create_offer")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->rtc_offer_handler || !*br->rtc_offer_handler)
            return fromPtr(TAG_STR, r->newString(""));
        bool has_a = (argc >= 1) ? isTruthy(a[0]) : true;
        bool has_v = (argc >= 2) ? isTruthy(a[1]) : true;
        bool has_d = (argc >= 3) ? isTruthy(a[2]) : false;
        return fromPtr(TAG_STR, r->newString((*br->rtc_offer_handler)(has_a, has_v, has_d)));
    }, "__brwsr_rtc_create_offer");

    rt->globals[rt->internGlobal("__brwsr_rtc_create_answer")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->rtc_answer_handler || !*br->rtc_answer_handler || argc < 1)
            return fromPtr(TAG_STR, r->newString(""));
        return fromPtr(TAG_STR, r->newString((*br->rtc_answer_handler)(r->toString(a[0]))));
    }, "__brwsr_rtc_create_answer");

    // Clipboard API, Fullscreen API, and top-layer state native bridges
    rt->globals[rt->internGlobal("__brwsr_clipboard_read")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return fromPtr(TAG_STR, r->emptyStr);
        if (br->clipboard_read_handler && *br->clipboard_read_handler) {
            std::string text;
            if ((*br->clipboard_read_handler)(text))
                return fromPtr(TAG_STR, r->newString(text));
        }
        return fromPtr(TAG_STR, r->newString(br->clipboard_fallback));
    }, "__brwsr_clipboard_read");

    rt->globals[rt->internGlobal("__brwsr_clipboard_write")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return JS_FALSE;
        std::string text = (argc >= 1 && a[0] != JS_UNDEF && a[0] != JS_NULL) ? r->toString(a[0]) : std::string();
        br->clipboard_fallback = text;
        if (br->clipboard_write_handler && *br->clipboard_write_handler) {
            return (*br->clipboard_write_handler)(text) ? JS_TRUE : JS_FALSE;
        }
        return JS_TRUE;
    }, "__brwsr_clipboard_write");

    rt->globals[rt->internGlobal("__brwsr_fullscreen")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return JS_FALSE;
        Node* target = (argc >= 1) ? unwrap_node(r, a[0]) : nullptr;
        bool enter = (argc >= 2) ? isTruthy(a[1]) : true;
        if (br->fullscreen_handler && *br->fullscreen_handler) {
            return (*br->fullscreen_handler)(target, enter) ? JS_TRUE : JS_FALSE;
        }
        return JS_TRUE;
    }, "__brwsr_fullscreen");

    rt->globals[rt->internGlobal("__brwsr_set_top_layer_open")] = make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* br = get_bridge(r)) br->has_top_layer_open = (argc >= 1 && isTruthy(a[0]));
        return JS_UNDEF;
    }, "__brwsr_set_top_layer_open");

    // Eagerly materialize SharedArrayBuffer & Atomics on globalThis/window
    {
        u32 sab_gid = rt->internGlobal("SharedArrayBuffer");
        rt->initLazyGlobal("SharedArrayBuffer", sab_gid);
        u32 atm_gid = rt->internGlobal("Atomics");
        rt->initLazyGlobal("Atomics", atm_gid);
    }

    // ECMA-262 §23.1.3.30: Array.prototype.splice is intentionally generic and must work
    // on Proxy-wrapped arrays and array-like objects (fast-pathing native arrays to natArrSplice).
    if (rt->arrProto) {
        JSVal sp_fn = make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (isTag(th, TAG_ARR)) return natArrSplice(r, th, a, argc);
            if (isNullish(th)) r->throwTypeError("Array.prototype.splice called on null or undefined");
            if (!isObjectLike(th)) th = r->boxPrimitive(th);
            uint64_t len = toGenericLen(r, th);
            int64_t start = 0;
            if (argc > 0) {
                double sd = r->toNumberVal(a[0]);
                if (std::isnan(sd) || sd == -INFINITY) start = 0;
                else if (sd == INFINITY) start = static_cast<int64_t>(len);
                else {
                    int64_t rel = static_cast<int64_t>(std::trunc(sd));
                    start = (rel < 0) ? std::max<int64_t>(static_cast<int64_t>(len) + rel, 0)
                                      : std::min<int64_t>(rel, static_cast<int64_t>(len));
                }
            }
            int64_t del = 0;
            u32 ins = 0;
            if (argc == 0) {
                del = 0;
            } else if (argc == 1) {
                del = static_cast<int64_t>(len) - start;
            } else {
                ins = argc - 2;
                double dd = r->toNumberVal(a[1]);
                if (std::isnan(dd) || dd <= 0.0) del = 0;
                else if (dd == INFINITY) del = static_cast<int64_t>(len) - start;
                else del = std::min<int64_t>(static_cast<int64_t>(std::trunc(dd)), static_cast<int64_t>(len) - start);
            }
            if (len - static_cast<uint64_t>(del) + ins > 9007199254740991ULL)
                r->throwTypeError("Invalid array length");

            u32 out_len = static_cast<u32>(std::min<int64_t>(del, static_cast<int64_t>(kMaxDenseArr)));
            JSVal outV = arrSpeciesCreate(r, th, out_len);
            std::vector<JSVal> roots;
            roots.reserve(2 + ins);
            roots.push_back(th);
            roots.push_back(outV);
            for (u32 i = 0; i < ins; ++i) roots.push_back(a[2 + i]);
            GcFrame gf{r->gcTop, roots.data(), roots.size()};
            r->gcTop = &gf;

            for (int64_t k = 0; k < del; ++k) {
                JSVal fromV = fromNum(static_cast<double>(start + k));
                if (r->evalBin(B_IN, fromV, roots[0]) == JS_TRUE) {
                    JSVal fv = r->getElem(roots[0], fromV);
                    if (isTag(roots[1], TAG_ARR)) {
                        JSArray* res = asPtr<JSArray>(roots[1]);
                        r->arrSetAt(res, static_cast<u32>(k), fv);
                    } else {
                        r->setElem(roots[1], fromNum(static_cast<double>(k)), fv, nullptr, true);
                    }
                } else if (isTag(roots[1], TAG_ARR)) {
                    r->markArrHole(asPtr<JSArray>(roots[1]), static_cast<u32>(k));
                }
            }
            if (isTag(roots[1], TAG_ARR)) asPtr<JSArray>(roots[1])->len = out_len;
            else r->setProp(roots[1], r->propLength, fromNum(static_cast<double>(del)), nullptr, true);

            if (static_cast<int64_t>(ins) < del) {
                for (int64_t k = start; k < static_cast<int64_t>(len) - del; ++k) {
                    JSVal fromV = fromNum(static_cast<double>(k + del));
                    JSVal toV = fromNum(static_cast<double>(k + static_cast<int64_t>(ins)));
                    if (r->evalBin(B_IN, fromV, roots[0]) == JS_TRUE) {
                        JSVal fv = r->getElem(roots[0], fromV);
                        r->setElem(roots[0], toV, fv, nullptr, true);
                    } else {
                        r->delElem(roots[0], toV, true);
                    }
                }
                for (int64_t k = static_cast<int64_t>(len); k > static_cast<int64_t>(len) - del + static_cast<int64_t>(ins); --k) {
                    r->delElem(roots[0], fromNum(static_cast<double>(k - 1)), true);
                }
            } else if (static_cast<int64_t>(ins) > del) {
                for (int64_t k = static_cast<int64_t>(len) - del; k > start; --k) {
                    JSVal fromV = fromNum(static_cast<double>(k + del - 1));
                    JSVal toV = fromNum(static_cast<double>(k + static_cast<int64_t>(ins) - 1));
                    if (r->evalBin(B_IN, fromV, roots[0]) == JS_TRUE) {
                        JSVal fv = r->getElem(roots[0], fromV);
                        r->setElem(roots[0], toV, fv, nullptr, true);
                    } else {
                        r->delElem(roots[0], toV, true);
                    }
                }
            }
            for (u32 k = 0; k < ins; ++k) {
                r->setElem(roots[0], fromNum(static_cast<double>(start + k)), roots[2 + k], nullptr, true);
            }
            r->setProp(roots[0], r->propLength, fromNum(static_cast<double>(static_cast<int64_t>(len) - del + static_cast<int64_t>(ins))), nullptr, true);

            JSVal res = roots[1];
            r->gcTop = gf.prev;
            return res;
        }, "splice");
        asPtr<JSClosure>(sp_fn)->nativeLen = 2;
        rt->setObjProp(rt->arrProto, rt->internProp("splice"), sp_fn);
    }

    // Execute the Web API prelude with GC disabled throughout bootstrap using
    // the process-wide cached immutable Ast (zero 415 KB copy, zero re-parse, zero bootstrap GC cycles).
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        const CachedPreludeAst& cached_prelude = get_cached_prelude_ast(0);
        Compiler comp(*rt);
        JSProto* p = comp.compileProgram(cached_prelude.prog, false);
        JSClosure* cl = rt->newClosure(p);
        rt->runFunc(cl, rt->globalThisVal, nullptr, 0);
        rt->drainMicrotasks();
        rt->errTop = ef.prev;
    } else {
        rt->errTop = ef.prev;
    }
    b->gid_raf_clock = rt->internGlobal("__brwsr_raf_clock");
    b->gid_ws_dispatch = rt->internGlobal("__brwsr_ws_dispatch");
    b->gid_on_mutation = rt->internGlobal("__brwsr_on_mutation");

    auto get_ctor_proto = [&](const char* name) -> JSObject* {
        JSVal ctor = rt->globals[rt->internGlobal(name)];
        if (isTag(ctor, TAG_FUNC)) {
            JSVal pv = rt->getProp(ctor, rt->propPrototype);
            if (isTag(pv, TAG_OBJ)) {
                JSObject* o = asPtr<JSObject>(pv);
                o->flags |= GC_PIN;
                ObjSlabPool::markSlow(o);
                return o;
            }
        }
        return nullptr;
    };

    // Attach Window.prototype (which inherits from EventTarget.prototype) as globalThis's
    // prototype per HTML Standard §7.2, and route EventTarget.prototype listener methods
    // for Window / Document / DOM Nodes cleanly through DomBridge while preserving native
    // EventTarget behavior for non-DOM EventTarget instances.
    if (JSObject* win_proto = get_ctor_proto("Window")) {
        if (JSObject* gt = rt->globalTargetObj()) {
            gt->proto = win_proto;
        }
    }
    if (JSObject* et_proto = get_ctor_proto("EventTarget")) {
        rt->setObjProp(et_proto, rt->internProp("addEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (auto* br = get_bridge(r)) {
                if (th == r->globalThisVal || isNullish(th)) {
                    add_listener(br, r, kWinNodeId, a, argc);
                    return JS_UNDEF;
                }
                if (isTag(th, TAG_OBJ) && asPtr<JSObject>(th) == br->doc_obj) {
                    add_listener(br, r, kDocNodeId, a, argc);
                    return JS_UNDEF;
                }
                if (Node* nd = unwrap_node(r, th)) {
                    if (nd->id == 0 && br->doc) nd->id = br->doc->next_id++;
                    add_listener(br, r, nd->id, a, argc);
                    return JS_UNDEF;
                }
            }
            return natEtAddListener(r, th, a, argc);
        }, "addEventListener"));
        rt->setObjProp(et_proto, rt->internProp("removeEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (auto* br = get_bridge(r)) {
                if (th == r->globalThisVal || isNullish(th)) {
                    remove_listener(br, r, kWinNodeId, a, argc);
                    return JS_UNDEF;
                }
                if (isTag(th, TAG_OBJ) && asPtr<JSObject>(th) == br->doc_obj) {
                    remove_listener(br, r, kDocNodeId, a, argc);
                    return JS_UNDEF;
                }
                if (Node* nd = unwrap_node(r, th)) {
                    remove_listener(br, r, nd->id, a, argc);
                    return JS_UNDEF;
                }
            }
            return natEtRemoveListener(r, th, a, argc);
        }, "removeEventListener"));
        rt->setObjProp(et_proto, rt->internProp("dispatchEvent"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (auto* br = get_bridge(r)) {
                if (th == r->globalThisVal || isNullish(th)) {
                    return dispatch_js_event(r, kWinNodeId, a, argc);
                }
                if (isTag(th, TAG_OBJ) && asPtr<JSObject>(th) == br->doc_obj) {
                    return dispatch_js_event(r, kDocNodeId, a, argc);
                }
                if (Node* nd = unwrap_node(r, th)) {
                    if (nd->id == 0 && br->doc) nd->id = br->doc->next_id++;
                    return dispatch_js_event(r, nd->id, a, argc);
                }
            }
            return natEtDispatchEvent(r, th, a, argc);
        }, "dispatchEvent"));
    }

    JSObject* node_proto = get_ctor_proto("Node");
    JSObject* el_proto = get_ctor_proto("Element");
    JSObject* html_proto = get_ctor_proto("HTMLElement");
    b->dom_token_list_proto = get_ctor_proto("DOMTokenList");
    b->style_proto = get_ctor_proto("CSSStyleDeclaration");
    b->dataset_proto = get_ctor_proto("DOMStringMap");
    b->mouse_event_proto = get_ctor_proto("MouseEvent");
    b->pointer_event_proto = get_ctor_proto("PointerEvent");
    b->keyboard_event_proto = get_ctor_proto("KeyboardEvent");
    b->focus_event_proto = get_ctor_proto("FocusEvent");
    b->input_event_proto = get_ctor_proto("InputEvent");
    b->touch_event_proto = get_ctor_proto("TouchEvent");
    b->html_collection_proto = get_ctor_proto("HTMLCollection");
    b->node_list_proto = get_ctor_proto("NodeList");
    if (b->html_collection_proto) rt->markProtoChain(b->html_collection_proto);
    if (b->node_list_proto) rt->markProtoChain(b->node_list_proto);
    init_shared_dom_proxy_handlers(b);

    if (!html_proto) {
        html_proto = rt->newObject(0, rt->objProto);
        html_proto->flags |= GC_PIN;
        ObjSlabPool::markSlow(html_proto);
    }
    if (!el_proto) el_proto = html_proto;
    if (!node_proto) node_proto = el_proto;

    // Install native DOM accessors & methods directly onto Node.prototype, Element.prototype,
    // and HTMLElement.prototype so standard prototype inspection & descriptor patching work cleanly.
    install_native_dom_prototypes(b, node_proto, el_proto, html_proto);
    b->elem_proto = html_proto;
    b->text_proto = get_ctor_proto("Text");
    b->comment_proto = get_ctor_proto("Comment");
    b->fragment_proto = get_ctor_proto("DocumentFragment");
    b->shadow_root_proto = get_ctor_proto("ShadowRoot");
    b->svg_elem_proto = get_ctor_proto("SVGElement");
    // W3C DOM ParentNode native accessors/methods on DocumentFragment.prototype (shared by ShadowRoot)
    if (b->fragment_proto) {
        auto copy_prop = [&](JSObject* dst, JSObject* src, const char* name) {
            u32 pid = rt->internProp(name);
            auto ait = rt->accessors.find(src);
            if (ait != rt->accessors.end()) {
                auto it = ait->second.find(pid);
                if (it != ait->second.end()) {
                    if (it->second.getter != JS_UNDEF) rt->defineAccessor(dst, pid, it->second.getter, false);
                    if (it->second.setter != JS_UNDEF) rt->defineAccessor(dst, pid, it->second.setter, true);
                    return;
                }
            }
            JSVal v = rt->getObjProp(src, pid);
            if (v != JS_UNDEF) rt->setObjProp(dst, pid, v);
        };
        for (const char* nm : {"querySelector", "querySelectorAll", "children", "firstElementChild",
                               "lastElementChild", "childElementCount"}) {
            copy_prop(b->fragment_proto, el_proto, nm);
        }
        if (b->svg_elem_proto) {
            copy_prop(b->svg_elem_proto, html_proto, "nonce");
            copy_prop(b->svg_elem_proto, el_proto, "dataset");
        }
        copy_prop(html_proto, el_proto, "dataset");
        if (b->shadow_root_proto) {
            copy_prop(b->shadow_root_proto, el_proto, "innerHTML");
            rt->defineAccessor(b->shadow_root_proto, rt->internProp("host"),
                make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
                    auto* br = get_bridge(r);
                    Node* sr = unwrap_node(r, th);
                    return (br && sr && sr->shadow_host) ? wrap_node(br, sr->shadow_host) : JS_NULL;
                }, "host"), false);
        }
        // Standard WebIDL prototype descriptors on HTML element subclasses
        if (JSObject* sp = get_ctor_proto("HTMLScriptElement")) copy_prop(sp, html_proto, "src");
        if (JSObject* ip = get_ctor_proto("HTMLIFrameElement")) copy_prop(ip, html_proto, "src");
        if (JSObject* ap = get_ctor_proto("HTMLAnchorElement")) copy_prop(ap, html_proto, "href");
        if (JSObject* bp = get_ctor_proto("HTMLBaseElement")) copy_prop(bp, html_proto, "href");
        if (JSObject* lp = get_ctor_proto("HTMLLinkElement")) copy_prop(lp, html_proto, "href");
        if (JSObject* inp = get_ctor_proto("HTMLInputElement")) copy_prop(inp, html_proto, "value");
        if (JSObject* tap = get_ctor_proto("HTMLTextAreaElement")) copy_prop(tap, html_proto, "value");
        if (JSObject* selp = get_ctor_proto("HTMLSelectElement")) copy_prop(selp, html_proto, "value");
        // Standard WebIDL accessors & methods on Document.prototype (supporting both
        // the primary document and subdocuments from DOMParser/DOMImplementation/iframes)
        if (JSObject* doc_proto = get_ctor_proto("Document")) {
            auto def_doc_acc = [&](const char* name, JSNativeFn get_fn, JSNativeFn set_fn) {
                u32 pid = rt->internProp(name);
                if (get_fn) rt->defineAccessor(doc_proto, pid, make_native_fn(rt, get_fn, name), false);
                if (set_fn) rt->defineAccessor(doc_proto, pid, make_native_fn(rt, set_fn, name), true);
            };
            def_doc_acc("body",
                [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
                    auto* br = get_bridge(r);
                    if (isTag(th, TAG_OBJ) && br && asPtr<JSObject>(th) != br->doc_obj) {
                        JSVal v = r->getObjProp(asPtr<JSObject>(th), r->internProp("_body"));
                        return (v != JS_UNDEF) ? v : JS_NULL;
                    }
                    return (br && br->doc) ? wrap_node(br, br->doc->body()) : JS_NULL;
                },
                [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
                    auto* br = get_bridge(r);
                    if (isTag(th, TAG_OBJ) && br && asPtr<JSObject>(th) != br->doc_obj && argc > 0)
                        r->setObjProp(asPtr<JSObject>(th), r->internProp("_body"), a[0]);
                    return JS_UNDEF;
                });
            def_doc_acc("head",
                [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
                    auto* br = get_bridge(r);
                    if (isTag(th, TAG_OBJ) && br && asPtr<JSObject>(th) != br->doc_obj) {
                        JSVal v = r->getObjProp(asPtr<JSObject>(th), r->internProp("_head"));
                        return (v != JS_UNDEF) ? v : JS_NULL;
                    }
                    return (br && br->doc) ? wrap_node(br, br->doc->head()) : JS_NULL;
                }, nullptr);
            def_doc_acc("documentElement",
                [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
                    auto* br = get_bridge(r);
                    if (isTag(th, TAG_OBJ) && br && asPtr<JSObject>(th) != br->doc_obj) {
                        JSVal v = r->getObjProp(asPtr<JSObject>(th), r->internProp("_documentElement"));
                        return (v != JS_UNDEF) ? v : JS_NULL;
                    }
                    return (br && br->doc) ? wrap_node(br, br->doc->document_element()) : JS_NULL;
                }, nullptr);
            def_doc_acc("title",
                [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
                    auto* br = get_bridge(r);
                    if (isTag(th, TAG_OBJ) && br && asPtr<JSObject>(th) != br->doc_obj) {
                        JSVal v = r->getObjProp(asPtr<JSObject>(th), r->internProp("_title"));
                        return isTag(v, TAG_STR) ? v : fromPtr(TAG_STR, r->emptyStr);
                    }
                    return fromPtr(TAG_STR, (br && br->doc) ? r->newString(br->doc->title) : r->emptyStr);
                },
                [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
                    auto* br = get_bridge(r);
                    if (!br || argc == 0) return JS_UNDEF;
                    if (isTag(th, TAG_OBJ) && asPtr<JSObject>(th) != br->doc_obj) {
                        r->setObjProp(asPtr<JSObject>(th), r->internProp("_title"), fromPtr(TAG_STR, r->newString(r->toString(a[0]))));
                        return JS_UNDEF;
                    }
                    if (br->doc) br->doc->title = r->toString(a[0]);
                    return JS_UNDEF;
                });
            for (const char* nm : {"getElementById", "querySelector", "querySelectorAll",
                                   "getElementsByTagName", "getElementsByClassName",
                                   "createElement", "createElementNS", "createTextNode",
                                   "createComment", "createDocumentFragment", "contains"}) {
                copy_prop(doc_proto, b->doc_obj, nm);
            }
        }
    }
    static const std::pair<const char*, const char*> kTagCtors[] = {
        {"script", "HTMLScriptElement"}, {"div", "HTMLDivElement"}, {"span", "HTMLSpanElement"},
        {"a", "HTMLAnchorElement"}, {"base", "HTMLBaseElement"}, {"input", "HTMLInputElement"}, {"button", "HTMLButtonElement"},
        {"img", "HTMLImageElement"}, {"form", "HTMLFormElement"}, {"template", "HTMLTemplateElement"},
        {"slot", "HTMLSlotElement"}, {"style", "HTMLStyleElement"}, {"link", "HTMLLinkElement"},
        {"iframe", "HTMLIFrameElement"}, {"canvas", "HTMLCanvasElement"}, {"meta", "HTMLMetaElement"},
        {"head", "HTMLHeadElement"}, {"body", "HTMLBodyElement"}, {"html", "HTMLHtmlElement"},
        {"select", "HTMLSelectElement"}, {"option", "HTMLOptionElement"}, {"textarea", "HTMLTextAreaElement"},
        {"video", "HTMLVideoElement"}, {"audio", "HTMLAudioElement"}, {"svg", "SVGSVGElement"},
        {"dialog", "HTMLDialogElement"},
    };
    b->tag_protos.clear();
    for (const auto& tc : kTagCtors) {
        if (JSObject* tp = get_ctor_proto(tc.second)) b->tag_protos[tc.first] = tp;
    }

    // Native C++ console.{log,warn,error,info} ring buffer hook (cap 256)
    if (isTag(rt->consoleVal, TAG_OBJ)) {
        JSObject* con = asPtr<JSObject>(rt->consoleVal);
        rt->setObjProp(con, rt->internProp("log"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
            std::string s = formatConsoleArgs(r, a, argc, false);
            if (auto* br = get_bridge(r)) {
                if (br->console_ring.size() >= DomBridge::kMaxConsoleRing) br->console_ring.pop_front();
                br->console_ring.push_back("[log] " + s);
            }
            fwrite(s.data(), 1, s.size(), stdout);
            fputc('\n', stdout);
            return JS_UNDEF;
        }, "log"));
        rt->setObjProp(con, rt->internProp("info"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
            std::string s = formatConsoleArgs(r, a, argc, false);
            if (auto* br = get_bridge(r)) {
                if (br->console_ring.size() >= DomBridge::kMaxConsoleRing) br->console_ring.pop_front();
                br->console_ring.push_back("[info] " + s);
            }
            fwrite(s.data(), 1, s.size(), stdout);
            fputc('\n', stdout);
            return JS_UNDEF;
        }, "info"));
        rt->setObjProp(con, rt->internProp("warn"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
            std::string s = formatConsoleArgs(r, a, argc, true);
            if (auto* br = get_bridge(r)) {
                if (br->console_ring.size() >= DomBridge::kMaxConsoleRing) br->console_ring.pop_front();
                br->console_ring.push_back("[warn] " + s);
            }
            fwrite(s.data(), 1, s.size(), stderr);
            fputc('\n', stderr);
            return JS_UNDEF;
        }, "warn"));
        rt->setObjProp(con, rt->internProp("error"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
            std::string s = formatConsoleArgs(r, a, argc, true);
            if (auto* br = get_bridge(r)) {
                if (br->console_ring.size() >= DomBridge::kMaxConsoleRing) br->console_ring.pop_front();
                br->console_ring.push_back("[error] " + s);
            }
            fwrite(s.data(), 1, s.size(), stderr);
            fputc('\n', stderr);
            return JS_UNDEF;
        }, "error"));
    }
    // Recalibrate GC counters once after prelude bootstrap completes so permanent
    // Web API prototypes/closures don't trigger an immediate GC cycle on first page script.
    rt->allocSinceGC = 0;
    rt->allocBytes = 0;
    rt->gcThreshold = std::max(rt->gcThreshold, rt->gcMinObjThreshold);
    rt->gcByteThreshold = std::max(rt->gcByteThreshold, rt->gcMinByteThreshold);
    rt->gcEnabled = prev_gc_enabled;
}

[[gnu::noinline]] void drain_microtasks_safe(JSRuntime& rt) {
    if (rt.microtasks.empty() && rt.nextTicks.empty() && !rt.hasReadyWasmAsync()) return;
    DomBridge* br = get_bridge(&rt);
    if (br && br->detached) return;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        rt.drainMicrotasks();
        rt.errTop = ef.prev;
    } else {
        rt.errTop = ef.prev;
        report_uncaught_error(rt, rt.thrownVal);
    }
}

[[gnu::noinline]] void call_timer_safe(JSRuntime& rt, JSVal fn, JSVal* args, u32 argc) {
    DomBridge* br = get_bridge(&rt);
    if (br && br->detached) return;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        rt.call(fn, JS_UNDEF, args, argc);
        rt.errTop = ef.prev;
    } else {
        rt.errTop = ef.prev;
        report_uncaught_error(rt, rt.thrownVal);
    }
}

} // namespace

struct JsEngine::Impl {
    struct RuntimeState {
        std::unique_ptr<JSRuntime> rt;
        DomBridge bridge;

        ~RuntimeState() {
            for (auto& kv : bridge.workers) {
                if (kv.second && kv.second->rt) worker_rt_map().erase(kv.second->rt.get());
            }
            bridge.workers.clear();
            if (rt) {
                rt->hostMarkRoots = nullptr;
                rt->hostPostGcSweep = nullptr;
                rt->hostUnhandledRejection = nullptr;
                rt->hostMarkData = nullptr;
                rt->hostScheduleAsync = nullptr;
                rt->hostScheduleAsyncData = nullptr;
            }
        }
    };

    std::shared_ptr<RuntimeState> active;
    bool bootstrap_gc_mode = false;
    JsEngine::ModuleFetcher module_fetcher;
    JsEngine::ModuleBatchPrefetcher module_batch_prefetcher;
    JsEngine::HttpFetcher   http_fetcher;
    JsEngine::FocusHandler  focus_handler;
    JsEngine::SubmitHandler submit_handler;
    JsEngine::NavigateHandler navigate_handler;
    JsEngine::MediaOpHandler media_op_handler;
    JsEngine::MediaAppendHandler media_append_handler;
    JsEngine::AudioDecodeHandler audio_decode_handler;
    JsEngine::AudioPushHandler audio_push_handler;
    JsEngine::LayoutRectQuery  layout_rect_query;
    JsEngine::ComputedStyleQuery computed_style_query;
    JsEngine::EnumerateDevicesHandler enumerate_devices_handler;
    JsEngine::CaptureOpenHandler      capture_open_handler;
    JsEngine::AttachStreamHandler     attach_stream_handler;
    JsEngine::RecorderChunkHandler    recorder_chunk_handler;
    JsEngine::RtcOfferHandler         rtc_offer_handler;
    JsEngine::RtcAnswerHandler        rtc_answer_handler;
    JsEngine::ImageLoaderHandler      image_loader;
    JsEngine::ClipboardReadHandler    clipboard_read_handler;
    JsEngine::ClipboardWriteHandler   clipboard_write_handler;
    JsEngine::FullscreenHandler       fullscreen_handler;

    ~Impl() {
        if (active) {
            active->bridge.detached = true;
            active->bridge.doc = nullptr;
            active.reset();
        }
    }
};

bool wrapper_has_js_expandos(const JSRuntime* rt, const DomBridge* b, const JSObject* o) {
    if (!rt || !b || !o) return false;
    if (o->flags & (OBJ_HAS_ACC | OBJ_HAS_META)) return true;
    auto is_internal_pid = [&](u32 pid) {
        return pid == b->pid_nid || pid == b->pid_style || pid == b->pid_classList || pid == b->pid_dataset;
    };
    if (o->flags & OBJ_DICT) {
        const JSDict* d = JSRuntime::asDict(o);
        if (!d) return false;
        for (u32 i = 0; i < d->cap; ++i) {
            u32 pid = d->tbl[i].pid;
            if (pid < JSDict::TOMB && !is_internal_pid(pid)) return true;
        }
        return false;
    }
    const Shape& sh = rt->shapes[o->shapeId];
    if (sh.nslots <= 1) return false;
    for (u32 pid : sh.propOrder) {
        if (!is_internal_pid(pid)) return true;
    }
    return false;
}

bool subtree_has_live_wrapper(const DomBridge* b, const Node* n) {
    if (!b || !n) return false;
    if (n->id != 0 && n->id == b->wrapping_node_id) return true;
    auto wit = b->node_wrappers.find(n->id);
    if (wit != b->node_wrappers.end() && wit->second && (wit->second->flags & (GC_MARK | GC_PIN)))
        return true;
    auto lit = b->listeners_by_node.find(n->id);
    if (lit != b->listeners_by_node.end() && !lit->second.empty())
        return true;
    if (n->shadow_root && subtree_has_live_wrapper(b, n->shadow_root.get())) return true;
    if (n->template_content && subtree_has_live_wrapper(b, n->template_content.get())) return true;
    for (const auto& ch : n->children) {
        if (subtree_has_live_wrapper(b, ch.get())) return true;
    }
    return false;
}

void cleanup_reclaimed_subtree(DomBridge* b, Node* n) {
    if (!b || !n) return;
    if (n->shadow_root) cleanup_reclaimed_subtree(b, n->shadow_root.get());
    if (n->template_content) cleanup_reclaimed_subtree(b, n->template_content.get());
    for (const auto& ch : n->children) cleanup_reclaimed_subtree(b, ch.get());
    uint32_t id = n->id;
    b->node_ptrs.erase(id);
    b->node_wrappers.erase(id);
    b->crypto_nonces.erase(id);
    b->canvases.erase(id);
    b->webgl_contexts.erase(id);
    b->dirty_webgl_nodes.erase(id);
    b->iframe_doc_wrappers.erase(id);
    b->iframe_root_to_el.erase(id);
}

void mark_dom_bridge_roots(JSRuntime* rt, void* userdata) {
    auto* b = static_cast<DomBridge*>(userdata);
    if (!b || !rt) return;
    if (b->elem_proto) rt->markObj(b->elem_proto);
    if (b->text_proto) rt->markObj(b->text_proto);
    if (b->comment_proto) rt->markObj(b->comment_proto);
    if (b->fragment_proto) rt->markObj(b->fragment_proto);
    if (b->shadow_root_proto) rt->markObj(b->shadow_root_proto);
    if (b->svg_elem_proto) rt->markObj(b->svg_elem_proto);
    if (b->dom_token_list_proto) rt->markObj(b->dom_token_list_proto);
    if (b->style_proto) rt->markObj(b->style_proto);
    if (b->style_handler) rt->markObj(b->style_handler);
    if (b->dataset_proto) rt->markObj(b->dataset_proto);
    if (b->dataset_handler) rt->markObj(b->dataset_handler);
    if (b->classlist_handler) rt->markObj(b->classlist_handler);
    if (b->mouse_event_proto) rt->markObj(b->mouse_event_proto);
    if (b->pointer_event_proto) rt->markObj(b->pointer_event_proto);
    if (b->keyboard_event_proto) rt->markObj(b->keyboard_event_proto);
    if (b->focus_event_proto) rt->markObj(b->focus_event_proto);
    if (b->input_event_proto) rt->markObj(b->input_event_proto);
    if (b->touch_event_proto) rt->markObj(b->touch_event_proto);
    if (b->html_collection_proto) rt->markObj(b->html_collection_proto);
    if (b->node_list_proto) rt->markObj(b->node_list_proto);
    rt->markVal(b->ce_upgrade_fn);
    rt->markVal(b->ce_disconnect_fn);
    rt->markVal(b->ce_attr_changed_fn);
    rt->markVal(b->slot_change_fn);
    for (const auto& kv : b->tag_protos) {
        if (kv.second) rt->markObj(kv.second);
    }
    if (b->doc_obj) rt->markObj(b->doc_obj);
    if (b->module_cache) rt->markObj(b->module_cache);
    if (b->current_iframe_win != JS_UNDEF) rt->markVal(b->current_iframe_win);
    if (b->current_iframe_el != JS_UNDEF) rt->markVal(b->current_iframe_el);

    const Node* doc_root = (b->doc && b->doc->root) ? b->doc->root.get() : nullptr;
    for (const auto& kv : b->node_wrappers) {
        JSObject* obj = kv.second;
        if (!obj) continue;
        uint32_t nid = kv.first;
        Node* n = b->doc ? b->doc->find_by_node_id(nid) : nullptr;
        bool connected = n && n->connected;
        if (!connected && !n) {
            auto pit = b->node_ptrs.find(nid);
            if (pit != b->node_ptrs.end() && pit->second) {
                const Node* pn = pit->second;
                if (pn->connected && pn->owner_doc && pn->owner_doc->root) {
                    const Node* r = pn->owner_doc->root.get();
                    if (r == doc_root) {
                        connected = true;
                    } else if (auto iit = b->iframe_root_to_el.find(r->id);
                               iit != b->iframe_root_to_el.end() && iit->second && iit->second->connected) {
                        connected = true;
                    }
                }
            }
        }
        if (connected) {
            rt->markObj(obj);
            continue;
        }
        // Detached node: strongly keep wrapper only if it has active listeners or user JS expandos;
        // otherwise treat node_wrappers as weak so unreachable detached subtrees are GC-reclaimed.
        auto lit = b->listeners_by_node.find(nid);
        bool has_listeners = (lit != b->listeners_by_node.end() && !lit->second.empty());
        if (has_listeners || wrapper_has_js_expandos(rt, b, obj)) {
            rt->markObj(obj);
        }
    }
    for (const auto& kv : b->iframe_doc_wrappers) {
        if (kv.second) rt->markObj(kv.second);
    }
    for (const auto& kv : b->listeners_by_node) {
        for (const auto& l : kv.second) rt->markVal(l.fn);
    }
}

void sweep_dom_bridge_weak_refs(JSRuntime* rt, void* userdata) {
    auto* b = static_cast<DomBridge*>(userdata);
    if (!b || !rt) return;
    std::vector<uint32_t> dead_detached_roots;
    for (auto it = b->node_wrappers.begin(); it != b->node_wrappers.end(); ) {
        JSObject* obj = it->second;
        if (!obj || !(obj->flags & (GC_MARK | GC_PIN))) {
            uint32_t nid = it->first;
            if (!b->detached_nodes.empty()) {
                if (b->detached_nodes.count(nid)) {
                    dead_detached_roots.push_back(nid);
                } else if (auto pit = b->node_ptrs.find(nid); pit != b->node_ptrs.end() && pit->second) {
                    const Node* cur = pit->second;
                    while (cur->parent || cur->shadow_host) cur = cur->parent ? cur->parent : cur->shadow_host;
                    if (b->detached_nodes.count(cur->id)) dead_detached_roots.push_back(cur->id);
                }
            }
            it = b->node_wrappers.erase(it);
            if (!b->doc || !b->doc->find_by_node_id(nid)) {
                // Keep node_ptrs for live detached subtrees; dead ones are cleaned below
                if (b->detached_nodes.empty()) b->node_ptrs.erase(nid);
            }
        } else {
            ++it;
        }
    }
    for (uint32_t root_id : dead_detached_roots) {
        auto dit = b->detached_nodes.find(root_id);
        if (dit == b->detached_nodes.end() || !dit->second) continue;
        if (!subtree_has_live_wrapper(b, dit->second.get())) {
            cleanup_reclaimed_subtree(b, dit->second.get());
            b->detached_nodes.erase(dit);
        }
    }
}

JsEngine::JsEngine() : _impl(std::make_unique<Impl>()) {}
JsEngine::~JsEngine() = default;

bool JsEngine::available() const { return true; }

void JsEngine::set_module_fetcher(ModuleFetcher fn) {
    _impl->module_fetcher = std::move(fn);
    if (_impl->active) _impl->active->bridge.module_fetcher = &_impl->module_fetcher;
}

void JsEngine::set_module_batch_prefetcher(ModuleBatchPrefetcher fn) {
    _impl->module_batch_prefetcher = std::move(fn);
    if (_impl->active) _impl->active->bridge.module_batch_prefetcher = &_impl->module_batch_prefetcher;
}

void JsEngine::set_bootstrap_gc_mode(bool on) {
    _impl->bootstrap_gc_mode = on;
    if (_impl->active && _impl->active->rt) {
        const MemoryProfile mp = active_memory_profile();
        if (on) {
            _impl->active->rt->setGcProfile(mp.js_gc_obj_threshold * 3u, mp.js_gc_byte_threshold * 3u, mp.js_gc_max_objs);
        } else {
            _impl->active->rt->setGcProfile(mp.js_gc_obj_threshold, mp.js_gc_byte_threshold, mp.js_gc_max_objs);
        }
    }
}

void JsEngine::set_http_fetcher(HttpFetcher fn) {
    _impl->http_fetcher = std::move(fn);
    if (_impl->active) _impl->active->bridge.http_fetcher = &_impl->http_fetcher;
}

void JsEngine::set_focus_handler(FocusHandler fn) {
    _impl->focus_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.focus_handler = &_impl->focus_handler;
}

void JsEngine::set_submit_handler(SubmitHandler fn) {
    _impl->submit_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.submit_handler = &_impl->submit_handler;
}

void JsEngine::set_navigate_handler(NavigateHandler fn) {
    _impl->navigate_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.navigate_handler = &_impl->navigate_handler;
}

void JsEngine::set_media_op_handler(MediaOpHandler fn) {
    _impl->media_op_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.media_op_handler = &_impl->media_op_handler;
}

void JsEngine::set_layout_rect_query(LayoutRectQuery fn) {
    _impl->layout_rect_query = std::move(fn);
    if (_impl->active) _impl->active->bridge.layout_rect_query = &_impl->layout_rect_query;
}

void JsEngine::set_computed_style_query(ComputedStyleQuery fn) {
    _impl->computed_style_query = std::move(fn);
    if (_impl->active) _impl->active->bridge.computed_style_query = &_impl->computed_style_query;
}

void JsEngine::set_enumerate_devices_handler(EnumerateDevicesHandler fn) {
    _impl->enumerate_devices_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.enumerate_devices_handler = &_impl->enumerate_devices_handler;
}

void JsEngine::set_capture_open_handler(CaptureOpenHandler fn) {
    _impl->capture_open_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.capture_open_handler = &_impl->capture_open_handler;
}

void JsEngine::set_attach_stream_handler(AttachStreamHandler fn) {
    _impl->attach_stream_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.attach_stream_handler = &_impl->attach_stream_handler;
}

void JsEngine::set_recorder_chunk_handler(RecorderChunkHandler fn) {
    _impl->recorder_chunk_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.recorder_chunk_handler = &_impl->recorder_chunk_handler;
}

void JsEngine::set_rtc_offer_handler(RtcOfferHandler fn) {
    _impl->rtc_offer_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.rtc_offer_handler = &_impl->rtc_offer_handler;
}

void JsEngine::set_rtc_answer_handler(RtcAnswerHandler fn) {
    _impl->rtc_answer_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.rtc_answer_handler = &_impl->rtc_answer_handler;
}

void JsEngine::set_image_loader_handler(ImageLoaderHandler fn) {
    _impl->image_loader = std::move(fn);
    if (_impl->active) _impl->active->bridge.image_loader = &_impl->image_loader;
}

void JsEngine::set_clipboard_read_handler(ClipboardReadHandler fn) {
    _impl->clipboard_read_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.clipboard_read_handler = &_impl->clipboard_read_handler;
}

void JsEngine::set_clipboard_write_handler(ClipboardWriteHandler fn) {
    _impl->clipboard_write_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.clipboard_write_handler = &_impl->clipboard_write_handler;
}

void JsEngine::set_fullscreen_handler(FullscreenHandler fn) {
    _impl->fullscreen_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.fullscreen_handler = &_impl->fullscreen_handler;
}

namespace {
struct ScopedExecDeadline {
    JSRuntime& rt;
    double prev_deadline;
    bool prev_timed_out;
    ScopedExecDeadline(JSRuntime& r, double budget_ms)
        : rt(r), prev_deadline(r.execDeadlineMs), prev_timed_out(r.execTimedOut) {
        double target = vmNowMs() + budget_ms;
        if (prev_deadline <= 0.0 || target < prev_deadline) {
            rt.execDeadlineMs = target;
        }
        rt.execTimedOut = false;
    }
    ~ScopedExecDeadline() {
        rt.execDeadlineMs = prev_deadline;
        rt.execTimedOut = prev_timed_out;
    }
};
} // namespace

void JsEngine::notify_layout_and_scroll(float scroll_x, float scroll_y, float vw, float vh) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached) return;
    JSRuntime& rt = *state->rt;
    ScopedExecDeadline deadline_guard(rt, 3000.0);
    JSVal fn = rt.globals[rt.internGlobal("__brwsr_check_observers")];
    if (!isTag(fn, TAG_FUNC)) return;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        JSVal args[4] = { fromNum(scroll_x), fromNum(scroll_y), fromNum(vw), fromNum(vh) };
        rt.runFunc(asPtr<JSClosure>(fn), rt.globalThisVal, args, 4);
        if (!state->bridge.detached) rt.drainMicrotasks();
        rt.errTop = ef.prev;
    } else {
        rt.errTop = ef.prev;
    }
}

void JsEngine::set_media_append_handler(MediaAppendHandler fn) {
    _impl->media_append_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.media_append_handler = &_impl->media_append_handler;
}

void JsEngine::set_audio_decode_handler(AudioDecodeHandler fn) {
    _impl->audio_decode_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.audio_decode_handler = &_impl->audio_decode_handler;
}

void JsEngine::set_audio_push_handler(AudioPushHandler fn) {
    _impl->audio_push_handler = std::move(fn);
    if (_impl->active) _impl->active->bridge.audio_push_handler = &_impl->audio_push_handler;
}

void JsEngine::attach(Document* doc, const std::string& url, int vw, int vh,
                      float dpr, bool coarse_pointer,
                      std::shared_ptr<FontEngine> shared_fonts) {
    if (_impl->active) {
        _impl->active->bridge.detached = true;
        _impl->active->bridge.doc = nullptr;
        _impl->active->bridge.node_ptrs.clear();
        _impl->active->bridge.iframe_root_to_el.clear();
    }
    auto st = std::make_shared<Impl::RuntimeState>();
    st->rt = std::make_unique<JSRuntime>();
    st->rt->jitEnabled = (std::getenv("BRWSR_NO_JIT") == nullptr);
    {
        const MemoryProfile mp = active_memory_profile();
        if (_impl->bootstrap_gc_mode) {
            st->rt->setGcProfile(mp.js_gc_obj_threshold * 3u, mp.js_gc_byte_threshold * 3u, mp.js_gc_max_objs);
        } else {
            st->rt->setGcProfile(mp.js_gc_obj_threshold, mp.js_gc_byte_threshold, mp.js_gc_max_objs);
        }
    }
    st->bridge.doc = doc;
    st->bridge.url = url;
    st->bridge.vw = vw;
    st->bridge.vh = vh;
    st->bridge.dpr = (dpr > 0.1f) ? dpr : 1.0f;
    st->bridge.coarse_pointer = coarse_pointer;
    st->bridge.rt = st->rt.get();
    st->bridge.canvas_fonts = std::move(shared_fonts);
    st->bridge.module_fetcher = &_impl->module_fetcher;
    st->bridge.module_batch_prefetcher = &_impl->module_batch_prefetcher;
    st->bridge.http_fetcher = &_impl->http_fetcher;
    st->bridge.focus_handler = &_impl->focus_handler;
    st->bridge.submit_handler = &_impl->submit_handler;
    st->bridge.navigate_handler = &_impl->navigate_handler;
    st->bridge.media_op_handler = &_impl->media_op_handler;
    st->bridge.media_append_handler = &_impl->media_append_handler;
    st->bridge.audio_decode_handler = &_impl->audio_decode_handler;
    st->bridge.audio_push_handler = &_impl->audio_push_handler;
    st->bridge.layout_rect_query = &_impl->layout_rect_query;
    st->bridge.computed_style_query = &_impl->computed_style_query;
    st->bridge.enumerate_devices_handler = &_impl->enumerate_devices_handler;
    st->bridge.capture_open_handler = &_impl->capture_open_handler;
    st->bridge.attach_stream_handler = &_impl->attach_stream_handler;
    st->bridge.recorder_chunk_handler = &_impl->recorder_chunk_handler;
    st->bridge.rtc_offer_handler = &_impl->rtc_offer_handler;
    st->bridge.rtc_answer_handler = &_impl->rtc_answer_handler;
    st->bridge.image_loader = &_impl->image_loader;
    st->bridge.clipboard_read_handler = &_impl->clipboard_read_handler;
    st->bridge.clipboard_write_handler = &_impl->clipboard_write_handler;
    st->bridge.fullscreen_handler = &_impl->fullscreen_handler;
    st->rt->hostMarkRoots = mark_dom_bridge_roots;
    st->rt->hostPostGcSweep = sweep_dom_bridge_weak_refs;
    st->rt->hostUnhandledRejection = report_unhandled_rejection;
    st->rt->hostMarkData = &st->bridge;
    st->rt->hostScheduleAsync = [](std::function<void()> work, void*) {
        global_thread_pool().submit(std::move(work));
    };
    st->rt->hostScheduleAsyncData = nullptr;
    _impl->active = st;
    init_dom_bindings(&st->bridge);
}

void JsEngine::drain_console_logs(std::vector<std::string>& out) {
    auto state = _impl->active;
    if (!state || state->bridge.detached || state->bridge.console_ring.empty()) return;
    out.reserve(out.size() + state->bridge.console_ring.size());
    for (auto& line : state->bridge.console_ring)
        out.push_back(std::move(line));
    state->bridge.console_ring.clear();
}

void JsEngine::sync_visual_viewport(float offset_x, float offset_y, float page_x, float page_y,
                                    float width, float height, float scale) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached) return;
    JSRuntime& rt = *state->rt;
    JSVal vv = rt.globals[rt.internGlobal("visualViewport")];
    if (!isTag(vv, TAG_OBJ)) return;
    JSObject* o = asPtr<JSObject>(vv);
    double prev_s = toNumber(rt.getObjProp(o, rt.internProp("scale")));
    double prev_w = toNumber(rt.getObjProp(o, rt.internProp("width")));
    double prev_h = toNumber(rt.getObjProp(o, rt.internProp("height")));
    double prev_px = toNumber(rt.getObjProp(o, rt.internProp("pageLeft")));
    double prev_py = toNumber(rt.getObjProp(o, rt.internProp("pageTop")));
    rt.setObjProp(o, rt.internProp("offsetLeft"), fromNum(offset_x));
    rt.setObjProp(o, rt.internProp("offsetTop"), fromNum(offset_y));
    rt.setObjProp(o, rt.internProp("pageLeft"), fromNum(page_x));
    rt.setObjProp(o, rt.internProp("pageTop"), fromNum(page_y));
    rt.setObjProp(o, rt.internProp("width"), fromNum(width));
    rt.setObjProp(o, rt.internProp("height"), fromNum(height));
    rt.setObjProp(o, rt.internProp("scale"), fromNum(scale));
    rt.globals[rt.internGlobal("scrollX")] = fromNum(page_x);
    rt.globals[rt.internGlobal("scrollY")] = fromNum(page_y);
    rt.globals[rt.internGlobal("pageXOffset")] = fromNum(page_x);
    rt.globals[rt.internGlobal("pageYOffset")] = fromNum(page_y);
    auto fire_vv = [&](const char* type) {
        JSVal fn = rt.getObjProp(o, rt.internProp("dispatchEvent"));
        if (!isTag(fn, TAG_FUNC)) return;
        JSObject* ev = rt.newObject(0, rt.eventProto ? rt.eventProto : rt.objProto);
        rt.setObjProp(ev, rt.internProp("type"), fromPtr(TAG_STR, rt.newString(type)));
        JSVal arg = fromPtr(TAG_OBJ, ev);
        ErrFrame ef;
        rt.pushErrFrame(ef);
        if (setjmp(ef.env) == 0) {
            rt.call(fn, vv, &arg, 1);
            JSVal h = rt.getObjProp(o, rt.internProp(std::string("on") + type));
            if (isTag(h, TAG_FUNC)) rt.call(h, vv, &arg, 1);
            rt.drainMicrotasks();
            rt.errTop = ef.prev;
        } else {
            rt.errTop = ef.prev;
        }
    };
    if (std::fabs(prev_s - scale) > 1e-3 || std::fabs(prev_w - width) > 0.5 || std::fabs(prev_h - height) > 0.5)
        fire_vv("resize");
    if (std::fabs(prev_px - page_x) > 0.5 || std::fabs(prev_py - page_y) > 0.5)
        fire_vv("scroll");
}

bool JsEngine::eval(std::string_view code, std::string* out_result, std::string* out_error,
                    std::string_view script_url) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached) return false;
    JSRuntime& rt = *state->rt;
    // Scale execution budget for large bundles and exclude parse/compile time so
    // multi-MB SPA bundles (e.g. Polymer/React apps) aren't aborted mid-init.
    const double exec_budget_ms = std::clamp(6000.0 + static_cast<double>(code.size()) * 0.001, 6000.0, 18000.0);
    std::string prev_parse_file = rt.currentParseFile;
    if (!script_url.empty()) rt.currentParseFile.assign(script_url.data(), script_url.size());
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        Parser parser(code, &rt);
        Ast* prog = parser.parseProgram();
        if (code.find("import") != std::string_view::npos) rewrite_dyn_imports(parser);
        Compiler comp(rt);
        JSProto* p = comp.compileProgram(prog, out_result != nullptr);
        JSClosure* cl = rt.newClosure(p);
        JSVal res = JS_UNDEF;
        {
            ScopedExecDeadline deadline_guard(rt, exec_budget_ms);
            res = rt.runFunc(cl, rt.globalThisVal, nullptr, 0);
        }
        if (!state->bridge.detached) {
            ScopedExecDeadline micro_guard(rt, 5000.0);
            rt.drainMicrotasks();
        }
        rt.errTop = ef.prev;
        rt.currentParseFile = std::move(prev_parse_file);
        sync_dirty_webgl(&state->bridge);
        if (out_result) *out_result = rt.toString(res);
        return true;
    } else {
        rt.errTop = ef.prev;
        rt.currentParseFile = std::move(prev_parse_file);
        sync_dirty_webgl(&state->bridge);
        if (out_error) {
            ErrFrame ef2;
            rt.pushErrFrame(ef2);
            if (setjmp(ef2.env) == 0) {
                std::string msg = rt.toString(rt.thrownVal);
                if (isTag(rt.thrownVal, TAG_OBJ)) {
                    JSVal st = rt.getObjProp(asPtr<JSObject>(rt.thrownVal), rt.internProp("stack"));
                    if (isTag(st, TAG_STR)) {
                        std::string ss = rt.toString(st);
                        size_t nl1 = ss.find('\n');
                        if (nl1 != std::string::npos) {
                            size_t nl3 = ss.find('\n', nl1 + 1);
                            if (nl3 != std::string::npos) nl3 = ss.find('\n', nl3 + 1);
                            msg += " | " + ss.substr(nl1 + 1, (nl3 == std::string::npos) ? std::string::npos : (nl3 - nl1 - 1));
                        }
                    }
                }
                *out_error = std::move(msg);
                rt.errTop = ef2.prev;
            } else {
                rt.errTop = ef2.prev;
                *out_error = "JavaScript error";
            }
        }
        return false;
    }
}

bool JsEngine::eval_module(std::string_view code, std::string_view module_url,
                           std::string* out_result, std::string* out_error) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached) return false;
    JSRuntime& rt = *state->rt;
    DomBridge* b = &state->bridge;
    std::string resolved_url = module_url.empty() ? b->url : std::string(module_url);
    bool should_cache = !module_url.empty() && resolved_url != b->url && b->module_cache != nullptr;

    if (should_cache) {
        JSVal cached = rt.getObjProp(b->module_cache, rt.internProp(resolved_url));
        if (isTag(cached, TAG_OBJ)) {
            JSObject* cobj = asPtr<JSObject>(cached);
            if (rt.getObjProp(cobj, rt.internProp("__rv_failed")) == JS_TRUE) {
                if (out_error) {
                    JSVal ev = rt.getObjProp(cobj, rt.internProp("__rv_eval_error"));
                    ErrFrame ef2;
                    rt.pushErrFrame(ef2);
                    if (setjmp(ef2.env) == 0) {
                        *out_error = rt.toString(ev);
                        rt.errTop = ef2.prev;
                    } else {
                        rt.errTop = ef2.prev;
                        *out_error = "JavaScript error";
                    }
                }
                return false;
            }
            if (out_result) *out_result = "undefined";
            return true;
        }
    }

    ScopedExecDeadline deadline_guard(rt, 60000.0);
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        JSVal eval_ret = JS_UNDEF;
        eval_wrapped_module(b, code, resolved_url, should_cache, &eval_ret);
        rt.drainMicrotasks();
        rt.errTop = ef.prev;
        sync_dirty_webgl(b);
        if (out_result) *out_result = rt.toString(eval_ret);
        return true;
    } else {
        rt.errTop = ef.prev;
        sync_dirty_webgl(b);
        if (out_error) {
            ErrFrame ef2;
            rt.pushErrFrame(ef2);
            if (setjmp(ef2.env) == 0) {
                std::string msg = rt.toString(rt.thrownVal);
                if (isTag(rt.thrownVal, TAG_OBJ)) {
                    JSVal st = rt.getObjProp(asPtr<JSObject>(rt.thrownVal), rt.internProp("stack"));
                    if (isTag(st, TAG_STR)) {
                        std::string ss = rt.toString(st);
                        size_t nl1 = ss.find('\n');
                        if (nl1 != std::string::npos) {
                            size_t nl3 = ss.find('\n', nl1 + 1);
                            if (nl3 != std::string::npos) nl3 = ss.find('\n', nl3 + 1);
                            msg += " | " + ss.substr(nl1 + 1, (nl3 == std::string::npos) ? std::string::npos : (nl3 - nl1 - 1));
                        }
                    }
                }
                *out_error = std::move(msg);
                rt.errTop = ef2.prev;
            } else {
                rt.errTop = ef2.prev;
                *out_error = "JavaScript error";
            }
        }
        return false;
    }
}

void JsEngine::set_current_script(Node* script_node) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc_obj) return;
    JSRuntime& rt = *state->rt;
    JSVal v = script_node ? wrap_node(&state->bridge, script_node) : JS_NULL;
    rt.setObjProp(state->bridge.doc_obj, rt.internProp("_currentScript"), v);
}

void JsEngine::notify_node_destroyed(const Node* n) {
    if (!n || n->id == 0) return;
    auto state = _impl->active;
    if (!state || state->bridge.detached) return;
    DomBridge& b = state->bridge;
    const uint32_t id = n->id;
    b.node_ptrs.erase(id);
    b.crypto_nonces.erase(id);
    b.canvases.erase(id);
    b.webgl_contexts.erase(id);
    b.dirty_webgl_nodes.erase(id);
    b.iframe_doc_wrappers.erase(id);
    b.iframe_root_to_el.erase(id);
    b.mo_direct_targets.erase(id);
    b.mo_subtree_targets.erase(id);
    for (auto it = b.iframe_root_to_el.begin(); it != b.iframe_root_to_el.end();) {
        if (it->second == n) it = b.iframe_root_to_el.erase(it);
        else ++it;
    }
}

bool JsEngine::eval_in_iframe(Node* iframe, std::string_view code, std::string_view base_url,
                              std::string* out_error, bool is_module) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached || !iframe || !iframe->iframe_doc || !iframe->iframe_doc->root) return false;
    JSRuntime& rt = *state->rt;
    DomBridge* b = &state->bridge;

    ScopedExecDeadline deadline_guard(rt, is_module ? 15000.0 : 3000.0);
    JSVal prev_iframe_win = b->current_iframe_win;
    JSVal prev_iframe_el = b->current_iframe_el;
    uint32_t prev_iframe_id = b->current_iframe_id;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        JSVal get_win = rt.globals[rt.internGlobal("__brwsr_iframe_window")];
        if (!isTag(get_win, TAG_FUNC)) {
            rt.errTop = ef.prev;
            return false;
        }
        JSVal iframe_val = wrap_node(b, iframe);
        JSVal url_val = fromPtr(TAG_STR, rt.newString(base_url));
        JSVal gargs[2] = { iframe_val, url_val };
        JSVal iwin = rt.call(get_win, rt.globalThisVal, gargs, 2);
        if (!isTag(iwin, TAG_OBJ)) {
            rt.errTop = ef.prev;
            return false;
        }
        if (is_module) {
            JSVal mroots[2] = { iwin, iframe_val };
            GcFrame gf_m{rt.gcTop, mroots, 2};
            rt.gcTop = &gf_m;
            b->current_iframe_win = iwin;
            b->current_iframe_el = iframe_val;
            b->current_iframe_id = iframe->id ? iframe->id : 1u;
            std::string mod_url = base_url.empty() ? b->url : std::string(base_url);
            JSVal eval_ret = JS_UNDEF;
            eval_wrapped_module(b, code, mod_url, !base_url.empty(), &eval_ret);
            rt.drainMicrotasks();
            b->current_iframe_win = prev_iframe_win;
            b->current_iframe_el = prev_iframe_el;
            b->current_iframe_id = prev_iframe_id;
            rt.gcTop = gf_m.prev;
            rt.errTop = ef.prev;
            return true;
        }
        JSVal idoc = rt.getProp(iwin, rt.internProp("document"));
        JSVal iloc = rt.getProp(iwin, rt.internProp("location"));
        JSVal ihist = rt.getProp(iwin, rt.internProp("history"));
        JSVal iown = rt.getProp(iwin, rt.internProp("_brwsr_own"));

        // Collect existing custom globals already published on this iframe's window
        static const std::unordered_set<std::string_view> kBuiltins = {
            "window", "self", "globalThis", "document", "location", "parent", "top",
            "frameElement", "history", "performance", "requestAnimationFrame", "cancelAnimationFrame",
            "frames", "name", "innerWidth", "innerHeight",
            "outerWidth", "outerHeight", "devicePixelRatio", "scrollX", "scrollY",
            "pageXOffset", "pageYOffset", "scrollTo", "scrollBy", "scroll",
            "focus", "blur", "close", "addEventListener", "removeEventListener",
            "dispatchEvent", "postMessage", "_brwsr_own"
        };
        std::vector<std::string> extra_names;
        std::vector<JSVal> arg_vals;
        arg_vals.push_back(iwin);
        arg_vals.push_back(iwin);
        arg_vals.push_back(iwin);
        arg_vals.push_back(idoc);
        arg_vals.push_back(iloc);
        arg_vals.push_back(rt.globalThisVal);
        arg_vals.push_back(rt.globalThisVal);
        arg_vals.push_back(iframe_val);
        arg_vals.push_back(ihist);
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("performance")));
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("requestAnimationFrame")));
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("cancelAnimationFrame")));
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("addEventListener")));
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("removeEventListener")));
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("dispatchEvent")));
        arg_vals.push_back(rt.getProp(iwin, rt.internProp("postMessage")));

        auto new_decls = extract_top_level_decls(code, false);
        auto var_decls = extract_top_level_decls(code, true);
        std::unordered_set<std::string> new_decl_set(new_decls.begin(), new_decls.end());
        std::unordered_set<std::string> var_decl_set(var_decls.begin(), var_decls.end());

        if (isTag(iown, TAG_OBJ)) {
            JSVal obj_ctor = rt.globals[rt.internGlobal("Object")];
            JSVal keys_fn = isTag(obj_ctor, TAG_FUNC) ? rt.getProp(obj_ctor, rt.internProp("keys")) : JS_UNDEF;
            if (isTag(keys_fn, TAG_FUNC)) {
                JSVal karr = rt.call(keys_fn, obj_ctor, &iown, 1);
                if (isTag(karr, TAG_ARR)) {
                    JSArray* arr = asPtr<JSArray>(karr);
                    for (u32 ki = 0; ki < arr->len; ++ki) {
                        std::string nm = rt.toString(arr->data[ki]);
                        if (nm.empty() || kBuiltins.count(nm) || new_decl_set.count(nm)) continue;
                        bool ok = is_js_ident_start(nm[0]);
                        for (size_t k = 1; ok && k < nm.size(); ++k) ok = is_js_ident_part(nm[k]);
                        if (!ok) continue;
                        extra_names.push_back(nm);
                        arg_vals.push_back(rt.getObjProp(asPtr<JSObject>(iown), rt.internProp(nm)));
                    }
                }
            }
        }

        std::string wrapped = "(function(window,self,globalThis,document,location,parent,top,frameElement,history,performance,requestAnimationFrame,cancelAnimationFrame,addEventListener,removeEventListener,dispatchEvent,postMessage";
        for (const auto& nm : extra_names) {
            wrapped += ',';
            wrapped += nm;
        }
        wrapped += "){\n";
        // Live-alias hoisted top-level `var` and `function` declarations onto iframe `window`
        // BEFORE script execution so patterns like `var ytcfg={...}; window.ytcfg.x=1;` work
        // identically to top-level global execution.
        for (const auto& nm : var_decls) {
            wrapped += "try{void ";
            wrapped += nm;
            wrapped += ";var __p_";
            wrapped += nm;
            wrapped += "=window.";
            wrapped += nm;
            wrapped += ";if(typeof ";
            wrapped += nm;
            wrapped += "==='undefined'&&__p_";
            wrapped += nm;
            wrapped += "!==undefined)";
            wrapped += nm;
            wrapped += "=__p_";
            wrapped += nm;
            wrapped += ";Object.defineProperty(window,'";
            wrapped += nm;
            wrapped += "',{configurable:true,enumerable:true,get:function(){return ";
            wrapped += nm;
            wrapped += ";},set:function(v){";
            wrapped += nm;
            wrapped += "=v;}});}catch(_){}\n";
        }
        wrapped.append(code.data(), code.size());
        wrapped += "\n";
        for (const auto& nm : new_decls) {
            if (var_decl_set.count(nm)) continue;
            wrapped += "try{if(typeof ";
            wrapped += nm;
            wrapped += "!=='undefined')window.";
            wrapped += nm;
            wrapped += "=";
            wrapped += nm;
            wrapped += ";}catch(_){}\n";
        }
        wrapped += "})";

        GcFrame gf{rt.gcTop, arg_vals.data(), static_cast<u32>(arg_vals.size())};
        rt.gcTop = &gf;
        Parser parser(wrapped, &rt);
        Ast* prog = parser.parseProgram();
        if (code.find("import") != std::string_view::npos) rewrite_dyn_imports(parser);
        Compiler comp(rt);
        JSProto* p = comp.compileProgram(prog, true);
        JSClosure* outer = rt.newClosure(p);
        JSVal fn_val = rt.runFunc(outer, rt.globalThisVal, nullptr, 0);
        if (isTag(fn_val, TAG_FUNC)) {
            rt.call(fn_val, iwin, arg_vals.data(), static_cast<u32>(arg_vals.size()));
        }
        rt.drainMicrotasks();
        rt.gcTop = gf.prev;
        rt.errTop = ef.prev;
        return true;
    } else {
        b->current_iframe_win = prev_iframe_win;
        b->current_iframe_el = prev_iframe_el;
        b->current_iframe_id = prev_iframe_id;
        rt.errTop = ef.prev;
        if (out_error) {
            ErrFrame ef2;
            rt.pushErrFrame(ef2);
            if (setjmp(ef2.env) == 0) {
                std::string msg = rt.toString(rt.thrownVal);
                if (isTag(rt.thrownVal, TAG_OBJ)) {
                    JSVal st = rt.getObjProp(asPtr<JSObject>(rt.thrownVal), rt.internProp("stack"));
                    if (isTag(st, TAG_STR)) {
                        std::string ss = rt.toString(st);
                        size_t nl1 = ss.find('\n');
                        if (nl1 != std::string::npos) {
                            size_t nl3 = ss.find('\n', nl1 + 1);
                            if (nl3 != std::string::npos) nl3 = ss.find('\n', nl3 + 1);
                            msg += " | " + ss.substr(nl1 + 1, (nl3 == std::string::npos) ? std::string::npos : (nl3 - nl1 - 1));
                        }
                    }
                }
                *out_error = std::move(msg);
                rt.errTop = ef2.prev;
            } else {
                rt.errTop = ef2.prev;
                *out_error = "JavaScript error";
            }
        }
        return false;
    }
}

bool JsEngine::dispatch_iframe_window_event(Node* iframe, std::string_view event_type) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached || !iframe || !iframe->iframe_doc) return false;
    JSRuntime& rt = *state->rt;
    DomBridge* b = &state->bridge;
    ScopedExecDeadline deadline_guard(rt, 2000.0);
    JSVal roots[3] = { JS_UNDEF, JS_UNDEF, JS_UNDEF }; // iframe_val, iwin, ev_val
    GcFrame gf{rt.gcTop, roots, 3};
    rt.gcTop = &gf;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        JSVal get_win = rt.globals[rt.internGlobal("__brwsr_iframe_window")];
        if (!isTag(get_win, TAG_FUNC)) { rt.errTop = ef.prev; rt.gcTop = gf.prev; return false; }
        roots[0] = wrap_node(b, iframe);
        roots[1] = rt.call(get_win, rt.globalThisVal, &roots[0], 1);
        if (!isTag(roots[1], TAG_OBJ)) { rt.errTop = ef.prev; rt.gcTop = gf.prev; return false; }
        JSVal disp = rt.getProp(roots[1], rt.internProp("dispatchEvent"));
        if (isTag(disp, TAG_FUNC)) {
            JSObject* ev = rt.newObject(0, rt.eventProto ? rt.eventProto : rt.objProto);
            roots[2] = fromPtr(TAG_OBJ, ev);
            rt.setObjProp(ev, rt.internProp("type"), fromPtr(TAG_STR, rt.newString(event_type)));
            rt.call(disp, roots[1], &roots[2], 1);
            rt.drainMicrotasks();
        }
        rt.errTop = ef.prev;
        rt.gcTop = gf.prev;
        return true;
    } else {
        rt.errTop = ef.prev;
        rt.gcTop = gf.prev;
        return false;
    }
}

bool JsEngine::resolve_blob_url(std::string_view url, std::string& out_data) {
    auto state = _impl->active;
    if (!state || !state->rt || !ascii_istarts_with(url, "blob:")) return false;
    JSRuntime& rt = *state->rt;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        JSVal bm = rt.globals[rt.internGlobal("__brwsr_blob_objs")];
        if (isTag(bm, TAG_OBJ)) {
            JSVal get_fn = rt.getProp(bm, rt.internProp("get"));
            if (isTag(get_fn, TAG_FUNC)) {
                JSVal key = fromPtr(TAG_STR, rt.newString(url));
                JSVal bobj = rt.call(get_fn, bm, &key, 1);
                if (isTag(bobj, TAG_OBJ)) {
                    JSVal u8 = rt.getProp(bobj, rt.internProp("_u8"));
                    std::vector<uint8_t> bytes;
                    if (extract_bytes_val(&rt, u8, bytes)) {
                        out_data.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                        rt.errTop = ef.prev;
                        return true;
                    }
                }
            }
        }
        JSVal m = rt.globals[rt.internGlobal("__brwsr_blob_urls")];
        if (isTag(m, TAG_OBJ)) {
            JSVal get_fn = rt.getProp(m, rt.internProp("get"));
            if (isTag(get_fn, TAG_FUNC)) {
                JSVal key = fromPtr(TAG_STR, rt.newString(url));
                JSVal val = rt.call(get_fn, m, &key, 1);
                if (isTag(val, TAG_STR)) {
                    out_data = rt.toString(val);
                    rt.errTop = ef.prev;
                    return true;
                }
            }
        }
        rt.errTop = ef.prev;
    } else {
        rt.errTop = ef.prev;
    }
    return false;
}

namespace {

inline u32 cached_on_event_pid(DomBridge& br, JSRuntime& rt, std::string_view event_type) {
    if (event_type == "mousemove")   return br.pid_on_mousemove;
    if (event_type == "pointermove") return br.pid_on_pointermove;
    if (event_type == "mousedown")   return br.pid_on_mousedown;
    if (event_type == "mouseup")     return br.pid_on_mouseup;
    if (event_type == "pointerdown") return br.pid_on_pointerdown;
    if (event_type == "pointerup")   return br.pid_on_pointerup;
    if (event_type == "click")       return br.pid_on_click;
    if (event_type == "mouseover")   return br.pid_on_mouseover;
    if (event_type == "mouseout")    return br.pid_on_mouseout;
    if (event_type == "pointerover") return br.pid_on_pointerover;
    if (event_type == "pointerout")  return br.pid_on_pointerout;
    std::string on_name;
    on_name.reserve(2 + event_type.size());
    on_name.append("on");
    on_name.append(event_type);
    return rt.internProp(on_name);
}

// Fast zero-allocation pre-check for mouse/pointer events: skips JSObject allocation
// and 25+ property writes when no addEventListener, inline on* attr, or IDL on* handler exists.
bool has_mouse_or_pointer_listener(DomBridge& br, JSRuntime& rt, Node* target, std::string_view event_type) {
    if (!br.listener_type_counts.empty()) {
        std::string key(event_type);
        if (auto cit = br.listener_type_counts.find(key);
            cit != br.listener_type_counts.end() && cit->second > 0) {
            return true;
        }
    }
    const bool is_click = (event_type == "click");
    if (is_click && br.has_top_layer_open) return true;

    const u32 pid_idl = cached_on_event_pid(br, rt, event_type);
    if (isTag(rt.getProp(rt.globalThisVal, pid_idl), TAG_FUNC)) return true;
    if (br.doc_obj && isTag(rt.getProp(fromPtr(TAG_OBJ, br.doc_obj), pid_idl), TAG_FUNC)) return true;

    char on_buf[64];
    std::string on_heap;
    std::string_view on_attr;
    if (event_type.size() + 2 <= sizeof(on_buf)) {
        on_buf[0] = 'o';
        on_buf[1] = 'n';
        std::memcpy(on_buf + 2, event_type.data(), event_type.size());
        on_attr = std::string_view(on_buf, event_type.size() + 2);
    } else {
        on_heap.reserve(event_type.size() + 2);
        on_heap.append("on");
        on_heap.append(event_type);
        on_attr = on_heap;
    }

    if (br.doc) {
        if (Node* bd = br.doc->body(); bd && bd->is_element() && bd->has_attr(on_attr)) return true;
    }
    const Node* doc_root = (br.doc && br.doc->root) ? br.doc->root.get() : nullptr;
    for (Node* cur = target; cur && cur != doc_root; ) {
        if (!br.node_wrappers.empty()) {
            if (auto wit = br.node_wrappers.find(cur->id);
                wit != br.node_wrappers.end() && wit->second &&
                isTag(rt.getProp(fromPtr(TAG_OBJ, wit->second), pid_idl), TAG_FUNC)) {
                return true;
            }
        }
        if (cur->is_element()) {
            if (cur->has_attr(on_attr)) return true;
            if (is_click && cur->has_attr("popovertarget")) return true;
        }
        cur = cur->parent ? cur->parent : cur->shadow_host;
    }
    return false;
}

} // namespace

bool JsEngine::dispatch_event(Node* target, std::string_view event_type, bool* out_default_prevented) {
    if (out_default_prevented) *out_default_prevented = false;
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return false;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    ScopedExecDeadline deadline_guard(rt, 5000.0);

    bool bubbles = !(event_type == "load" || event_type == "error" || event_type == "readystatechange" ||
                     event_type == "focus" || event_type == "blur" || event_type == "scroll" ||
                     event_type == "resize" || event_type == "mouseenter" || event_type == "mouseleave" ||
                     event_type == "pointerenter" || event_type == "pointerleave");

    JSObject* ev = rt.newObject(0, rt.eventProto ? rt.eventProto : rt.objProto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, br.pid_ev_bubbles, bubbles ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_cancelable, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    bool handled = dispatch_event_internal(&br, start_nid, ev_root, bubbles);
    if (out_default_prevented) {
        *out_default_prevented = isTruthy(rt.getObjProp(ev, br.pid_ev_defaultPrevented));
    }
    rt.gcTop = gf.prev;
    return handled;
}

bool JsEngine::dispatch_mouse_event(Node* target, std::string_view event_type, const DomPointerEvent& info) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return true;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    if (!has_mouse_or_pointer_listener(br, rt, target, event_type)) return true;
    const bool bubbles = !(event_type == "mouseenter" || event_type == "mouseleave");
    const bool cancelable = !(event_type == "mouseenter" || event_type == "mouseleave");
    JSObject* proto = br.mouse_event_proto ? br.mouse_event_proto
                    : (rt.eventProto ? rt.eventProto : rt.objProto);
    JSObject* ev = rt.newObject(0, proto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, br.pid_ev_bubbles, bubbles ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_cancelable, cancelable ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_view, rt.globalThisVal);
    rt.setObjProp(ev, br.pid_ev_detail, fromNum(static_cast<double>(info.detail)));
    rt.setObjProp(ev, br.pid_ev_clientX, fromNum(info.client_x));
    rt.setObjProp(ev, br.pid_ev_clientY, fromNum(info.client_y));
    rt.setObjProp(ev, br.pid_ev_pageX, fromNum(info.page_x));
    rt.setObjProp(ev, br.pid_ev_pageY, fromNum(info.page_y));
    rt.setObjProp(ev, br.pid_ev_screenX, fromNum(info.client_x));
    rt.setObjProp(ev, br.pid_ev_screenY, fromNum(info.client_y));
    rt.setObjProp(ev, br.pid_ev_button, fromNum(static_cast<double>(info.button)));
    rt.setObjProp(ev, br.pid_ev_buttons, fromNum(static_cast<double>(info.buttons)));
    rt.setObjProp(ev, br.pid_ev_ctrlKey, info.ctrl ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_shiftKey, info.shift ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_altKey, info.alt ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_metaKey, info.meta ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_relatedTarget,
                  info.related_target ? wrap_node(&br, info.related_target) : JS_NULL);
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    dispatch_event_internal(&br, start_nid, ev_root, bubbles);
    bool allowed = !isTruthy(rt.getObjProp(ev, br.pid_ev_defaultPrevented));
    rt.gcTop = gf.prev;
    return allowed;
}

bool JsEngine::dispatch_pointer_event(Node* target, std::string_view event_type, const DomPointerEvent& info) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return true;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    if (!has_mouse_or_pointer_listener(br, rt, target, event_type)) return true;
    const bool bubbles = !(event_type == "pointerenter" || event_type == "pointerleave");
    const bool cancelable = !(event_type == "pointerenter" || event_type == "pointerleave" ||
                              event_type == "pointercancel" || event_type == "gotpointercapture" ||
                              event_type == "lostpointercapture");
    JSObject* proto = br.pointer_event_proto ? br.pointer_event_proto
                    : (br.mouse_event_proto ? br.mouse_event_proto
                    : (rt.eventProto ? rt.eventProto : rt.objProto));
    JSObject* ev = rt.newObject(0, proto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, br.pid_ev_bubbles, bubbles ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_cancelable, cancelable ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_view, rt.globalThisVal);
    rt.setObjProp(ev, br.pid_ev_detail, fromNum(static_cast<double>(info.detail)));
    rt.setObjProp(ev, br.pid_ev_clientX, fromNum(info.client_x));
    rt.setObjProp(ev, br.pid_ev_clientY, fromNum(info.client_y));
    rt.setObjProp(ev, br.pid_ev_pageX, fromNum(info.page_x));
    rt.setObjProp(ev, br.pid_ev_pageY, fromNum(info.page_y));
    rt.setObjProp(ev, br.pid_ev_screenX, fromNum(info.client_x));
    rt.setObjProp(ev, br.pid_ev_screenY, fromNum(info.client_y));
    rt.setObjProp(ev, br.pid_ev_button, fromNum(static_cast<double>(info.button)));
    rt.setObjProp(ev, br.pid_ev_buttons, fromNum(static_cast<double>(info.buttons)));
    rt.setObjProp(ev, br.pid_ev_pointerId, fromNum(static_cast<double>(info.pointer_id)));
    rt.setObjProp(ev, br.pid_ev_pointerType, fromPtr(TAG_STR, rt.newString(info.pointer_type)));
    rt.setObjProp(ev, br.pid_ev_isPrimary, info.is_primary ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_width, fromNum(1.0));
    rt.setObjProp(ev, br.pid_ev_height, fromNum(1.0));
    rt.setObjProp(ev, br.pid_ev_pressure, fromNum(info.buttons ? 0.5 : 0.0));
    rt.setObjProp(ev, br.pid_ev_ctrlKey, info.ctrl ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_shiftKey, info.shift ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_altKey, info.alt ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_metaKey, info.meta ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_relatedTarget,
                  info.related_target ? wrap_node(&br, info.related_target) : JS_NULL);
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    dispatch_event_internal(&br, start_nid, ev_root, bubbles);
    bool allowed = !isTruthy(rt.getObjProp(ev, br.pid_ev_defaultPrevented));
    rt.gcTop = gf.prev;
    return allowed;
}

bool JsEngine::dispatch_keyboard_event(Node* target, std::string_view event_type, const DomKeyboardEvent& info) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return true;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    JSObject* proto = br.keyboard_event_proto ? br.keyboard_event_proto
                    : (rt.eventProto ? rt.eventProto : rt.objProto);
    JSObject* ev = rt.newObject(0, proto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, br.pid_ev_bubbles, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_cancelable, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_view, rt.globalThisVal);
    rt.setObjProp(ev, br.pid_ev_key, fromPtr(TAG_STR, rt.newString(info.key)));
    rt.setObjProp(ev, br.pid_ev_code, fromPtr(TAG_STR, rt.newString(info.code)));
    rt.setObjProp(ev, br.pid_ev_keyCode, fromNum(static_cast<double>(info.key_code)));
    rt.setObjProp(ev, br.pid_ev_which, fromNum(static_cast<double>(info.key_code)));
    rt.setObjProp(ev, br.pid_ev_ctrlKey, info.ctrl ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_shiftKey, info.shift ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_altKey, info.alt ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_metaKey, info.meta ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_repeat, info.repeat ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    dispatch_event_internal(&br, start_nid, ev_root, true);
    bool allowed = !isTruthy(rt.getObjProp(ev, br.pid_ev_defaultPrevented));
    rt.gcTop = gf.prev;
    return allowed;
}

bool JsEngine::dispatch_focus_event(Node* target, std::string_view event_type, Node* related_target) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return true;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    const bool bubbles = (event_type == "focusin" || event_type == "focusout");
    JSObject* proto = br.focus_event_proto ? br.focus_event_proto
                    : (rt.eventProto ? rt.eventProto : rt.objProto);
    JSObject* ev = rt.newObject(0, proto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, br.pid_ev_bubbles, bubbles ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_cancelable, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_view, rt.globalThisVal);
    rt.setObjProp(ev, br.pid_ev_relatedTarget,
                  related_target ? wrap_node(&br, related_target) : JS_NULL);
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    dispatch_event_internal(&br, start_nid, ev_root, bubbles);
    rt.gcTop = gf.prev;
    return true;
}

bool JsEngine::dispatch_input_event(Node* target, std::string_view event_type, const DomInputEvent& info) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return true;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    const bool cancelable = (event_type == "beforeinput");
    JSObject* proto = br.input_event_proto ? br.input_event_proto
                    : (rt.eventProto ? rt.eventProto : rt.objProto);
    JSObject* ev = rt.newObject(0, proto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, br.pid_ev_bubbles, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_cancelable, cancelable ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_data, info.data.empty() ? JS_NULL : fromPtr(TAG_STR, rt.newString(info.data)));
    rt.setObjProp(ev, br.pid_ev_inputType, fromPtr(TAG_STR, rt.newString(info.input_type)));
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    dispatch_event_internal(&br, start_nid, ev_root, true);
    bool allowed = !isTruthy(rt.getObjProp(ev, br.pid_ev_defaultPrevented));
    rt.gcTop = gf.prev;
    return allowed;
}

bool JsEngine::dispatch_submit_event(Node* form, Node* submitter) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached || !form) return true;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    ScopedExecDeadline deadline_guard(rt, 3000.0);
    JSObject* ev = rt.newObject(0, rt.eventProto ? rt.eventProto : rt.objProto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, br.pid_ev_type, fromPtr(TAG_STR, rt.newString("submit")));
    rt.setObjProp(ev, br.pid_ev_bubbles, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_cancelable, JS_TRUE);
    rt.setObjProp(ev, br.pid_ev_composed, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, br.pid_ev_submitter, submitter ? wrap_node(&br, submitter) : JS_NULL);
    rt.setObjProp(ev, br.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, br.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, br.pid_ev_stopImm, JS_FALSE);

    dispatch_event_internal(&br, form->id, ev_root, true);
    bool allowed = !isTruthy(rt.getObjProp(ev, br.pid_ev_defaultPrevented));
    rt.gcTop = gf.prev;
    return allowed;
}

bool JsEngine::dispatch_touch_event(Node* target, std::string_view event_type,
                                    float client_x, float client_y, int64_t touch_id) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return false;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    JSVal roots[5] = { JS_NULL, JS_NULL, JS_NULL, JS_NULL, JS_NULL }; // target, pt, changed, active, ev
    GcFrame gf{rt.gcTop, roots, 5};
    rt.gcTop = &gf;
    roots[0] = target ? wrap_node(&br, target) : fromPtr(TAG_OBJ, br.doc_obj);
    JSObject* pt = rt.newObject(0, rt.objProto);
    roots[1] = fromPtr(TAG_OBJ, pt);
    rt.setObjProp(pt, rt.internProp("identifier"), fromNum(static_cast<double>(touch_id)));
    rt.setObjProp(pt, rt.internProp("target"), roots[0]);
    rt.setObjProp(pt, rt.internProp("clientX"), fromNum(client_x));
    rt.setObjProp(pt, rt.internProp("clientY"), fromNum(client_y));
    rt.setObjProp(pt, rt.internProp("pageX"), fromNum(client_x));
    rt.setObjProp(pt, rt.internProp("pageY"), fromNum(client_y));

    JSArray* changed = rt.newArray(1);
    roots[2] = fromPtr(TAG_ARR, changed);
    changed->data[0] = roots[1];
    changed->flags |= ARR_HAS_HEAP;
    JSArray* active = (event_type == "touchend" || event_type == "touchcancel") ? rt.newArray(0) : changed;
    roots[3] = fromPtr(TAG_ARR, active);

    JSObject* proto = br.touch_event_proto ? br.touch_event_proto
                    : (rt.eventProto ? rt.eventProto : rt.objProto);
    JSObject* ev = rt.newObject(0, proto);
    roots[4] = fromPtr(TAG_OBJ, ev);
    rt.setObjProp(ev, rt.internProp("type"), fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, rt.internProp("bubbles"), JS_TRUE);
    rt.setObjProp(ev, rt.internProp("cancelable"), JS_TRUE);
    rt.setObjProp(ev, rt.internProp("composed"), JS_TRUE);
    rt.setObjProp(ev, rt.internProp("defaultPrevented"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("target"), JS_NULL);
    rt.setObjProp(ev, rt.internProp("currentTarget"), JS_NULL);
    rt.setObjProp(ev, rt.internProp("touches"), roots[3]);
    rt.setObjProp(ev, rt.internProp("targetTouches"), roots[3]);
    rt.setObjProp(ev, rt.internProp("changedTouches"), roots[2]);
    rt.setObjProp(ev, rt.internProp("clientX"), fromNum(client_x));
    rt.setObjProp(ev, rt.internProp("clientY"), fromNum(client_y));
    rt.setObjProp(ev, rt.internProp("pointerId"), fromNum(static_cast<double>(touch_id)));
    rt.setObjProp(ev, rt.internProp("pointerType"), fromPtr(TAG_STR, rt.newString("touch")));
    rt.setObjProp(ev, rt.internProp("timeStamp"), fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, rt.internProp("__stopProp"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("__stopImm"), JS_FALSE);

    uint32_t start_nid = target ? target->id : kDocNodeId;
    bool handled = dispatch_event_internal(&br, start_nid, roots[4], true);
    rt.gcTop = gf.prev;
    return handled;
}

bool JsEngine::dispatch_window_event(std::string_view event_type) {
    auto state = _impl->active;
    if (!state || !state->rt || !state->bridge.doc || state->bridge.detached) return false;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;
    ScopedExecDeadline deadline_guard(rt, 5000.0);
    JSObject* ev = rt.newObject(0, rt.eventProto ? rt.eventProto : rt.objProto);
    JSVal ev_root = fromPtr(TAG_OBJ, ev);
    GcFrame gf{rt.gcTop, &ev_root, 1};
    rt.gcTop = &gf;
    rt.setObjProp(ev, rt.internProp("type"), fromPtr(TAG_STR, rt.newString(event_type)));
    rt.setObjProp(ev, rt.internProp("bubbles"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("cancelable"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("composed"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("defaultPrevented"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("target"), rt.globalThisVal);
    rt.setObjProp(ev, rt.internProp("currentTarget"), JS_NULL);
    rt.setObjProp(ev, rt.internProp("timeStamp"), fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, rt.internProp("__stopProp"), JS_FALSE);
    rt.setObjProp(ev, rt.internProp("__stopImm"), JS_FALSE);
    bool handled = dispatch_event_internal(&br, kWinNodeId, ev_root, false);
    rt.gcTop = gf.prev;
    return handled;
}

bool JsEngine::has_pending_work() const {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached) return false;
    const JSRuntime& rt = *state->rt;
    const DomBridge& br = state->bridge;
    if (!rt.microtasks.empty() || !rt.nextTicks.empty()) return true;
    if (rt.hasActiveTimers()) return true;
    if (!br.websockets.empty() || !br.dirty_webgl_nodes.empty()) return true;
    if (rt.hasPendingWasmAsync()) return true;
    return false;
}

void JsEngine::tick_timers(double advance_ms, int64_t budget_ms) {
    auto state = _impl->active;
    if (!state || !state->rt || state->bridge.detached) return;
    JSRuntime& rt = *state->rt;
    DomBridge& br = state->bridge;

#ifdef RIVR_JS_WASM
    if (rt.hasReadyWasmAsync()) {
        drainWasmAsyncJobs(&rt);
    }
#endif
    // Zero-cost idle fast path: skip clock/syscall/setjmp work when completely idle
    if (br.websockets.empty() && rt.timers.empty() && rt.microtasks.empty() &&
        rt.nextTicks.empty() && br.dirty_webgl_nodes.empty()) {
        return;
    }

    if (advance_ms > 0.0 && br.gid_raf_clock != UINT32_MAX) {
        double cur = toNumber(rt.globals[br.gid_raf_clock]);
        double now_rel = std::max(0.0, vmNowMs() - rt.startTimeMs);
        if (!std::isfinite(cur) || cur < now_rel) cur = now_rel;
        rt.globals[br.gid_raf_clock] = fromNum(cur + advance_ms);
    }

    // Poll active RFC 6455 WebSocket connections without blocking
    if (!br.websockets.empty()) {
        JSVal disp = (br.gid_ws_dispatch != UINT32_MAX) ? rt.globals[br.gid_ws_dispatch] : JS_UNDEF;
        std::vector<uint32_t> ids;
        ids.reserve(br.websockets.size());
        for (const auto& kv : br.websockets) ids.push_back(kv.first);
        for (uint32_t id : ids) {
            if (br.detached) break;
            auto it = br.websockets.find(id);
            if (it == br.websockets.end() || !it->second) continue;
            std::vector<WsEvent> evs;
            it->second->poll(evs);
            bool closed = (it->second->state() == WebSocketClient::State::Closed);
            if (isTag(disp, TAG_FUNC)) {
                for (const auto& ev : evs) {
                    if (br.detached) break;
                    ErrFrame ef;
                    rt.pushErrFrame(ef);
                    if (setjmp(ef.env) == 0) {
                        JSVal args[5] = { fromNum(static_cast<double>(id)), JS_UNDEF, JS_UNDEF, fromNum(ev.close_code), JS_UNDEF };
                        if (ev.type == WsEvent::Type::MessageText) {
                            args[1] = fromPtr(TAG_STR, rt.newString("message"));
                            args[2] = fromPtr(TAG_STR, rt.newString(ev.text));
                        } else if (ev.type == WsEvent::Type::MessageBinary) {
                            args[1] = fromPtr(TAG_STR, rt.newString("message"));
                            JSTypedArray* ta = rt.newTypedArray(TA_U8, static_cast<u32>(ev.binary.size()));
                            if (ta && ta->data && !ev.binary.empty())
                                std::memcpy(ta->data, ev.binary.data(), ev.binary.size());
                            args[2] = fromPtr(TAG_TYPED, ta);
                        } else if (ev.type == WsEvent::Type::Close) {
                            args[1] = fromPtr(TAG_STR, rt.newString("close"));
                            args[4] = fromPtr(TAG_STR, rt.newString(ev.close_reason));
                        } else if (ev.type == WsEvent::Type::Error) {
                            args[1] = fromPtr(TAG_STR, rt.newString("error"));
                        }
                        GcFrame gf{rt.gcTop, args, 5};
                        rt.gcTop = &gf;
                        rt.runFunc(asPtr<JSClosure>(disp), rt.globalThisVal, args, 5);
                        rt.gcTop = gf.prev;
                        rt.errTop = ef.prev;
                    } else {
                        rt.errTop = ef.prev;
                        report_uncaught_error(rt, rt.thrownVal);
                    }
                }
            }
            if (closed) br.websockets.erase(id);
        }
    }

    if (br.detached) return;
    const double micro_budget = (budget_ms > 0)
        ? std::min<double>(std::max<double>(8.0, static_cast<double>(budget_ms) * 2.0), 100.0)
        : 5000.0;
    if (!rt.microtasks.empty() || !rt.nextTicks.empty()) {
        ScopedExecDeadline micro_guard(rt, micro_budget);
        drain_microtasks_safe(rt);
    }

    // Fire due timers via O(1) min-heap peek / O(log N) pop with bounded interactive budgets
    if (!rt.timers.empty()) {
        constexpr int kMaxTimersPerTick = 128;
        const double tick_start_ms = vmNowMs();
        const double loop_deadline = tick_start_ms + ((budget_ms > 0) ? static_cast<double>(budget_ms) : 8000.0);
        const double cutoff = tick_start_ms + std::max(0.0, advance_ms);
        // loop_deadline keeps multi-timer frames within budget_ms (16ms), while per_timer_budget
        // allows legitimate compute-heavy single callbacks (e.g. Octane zlib/Speedometer/Photopea)
        // to complete cleanly without aborting; UI thread remains 100% responsive via AsyncBrowserHost.
        const double per_timer_budget = 60000.0;
        for (int fired = 0; fired < kMaxTimersPerTick; ++fired) {
            const double now_ms = (fired == 0) ? tick_start_ms : vmNowMs();
            if (br.detached || now_ms >= loop_deadline) break;
            const double due_cutoff = std::max(cutoff, now_ms);
            JSTimer tm;
            if (!rt.popDueTimer(due_cutoff, tm)) break;

            std::vector<JSVal> roots;
            roots.reserve(2 + tm.args.size());
            roots.push_back(tm.fn);
            roots.push_back(tm.alsSnap);
            roots.insert(roots.end(), tm.args.begin(), tm.args.end());
            GcFrame gf{rt.gcTop, roots.data(), roots.size()};
            rt.gcTop = &gf;
            JSVal prev_als = rt.alsContext;
            rt.alsContext = tm.alsSnap;

            {
                ScopedExecDeadline per_timer_guard(rt, per_timer_budget);
                call_timer_safe(rt, tm.fn, tm.args.empty() ? nullptr : tm.args.data(), static_cast<u32>(tm.args.size()));
            }

            rt.alsContext = prev_als;
            rt.gcTop = gf.prev;

            if (br.detached) break;
            if (tm.isInterval && !tm.cancelled && !rt.cancelledTimers.count(tm.id)) {
                tm.seq = rt.nextTimerSeq++;
                tm.fireAtMs = std::max(vmNowMs(), cutoff) + std::max(1.0, tm.intervalMs);
                rt.pushTimer(std::move(tm));
            } else {
                rt.cancelledTimers.erase(tm.id);
            }
            if (!rt.microtasks.empty() || !rt.nextTicks.empty()) {
                ScopedExecDeadline micro_guard(rt, micro_budget);
                drain_microtasks_safe(rt);
            }
        }
    }
    sync_dirty_webgl(&br);
}

} // namespace brwsr

#else

namespace brwsr {

struct JsEngine::Impl {};

JsEngine::JsEngine() : _impl(std::make_unique<Impl>()) {}
JsEngine::~JsEngine() = default;
bool JsEngine::available() const { return false; }
void JsEngine::set_module_fetcher(ModuleFetcher) {}
void JsEngine::set_module_batch_prefetcher(ModuleBatchPrefetcher) {}
void JsEngine::set_bootstrap_gc_mode(bool) {}
void JsEngine::set_http_fetcher(HttpFetcher) {}
void JsEngine::set_focus_handler(FocusHandler) {}
void JsEngine::set_submit_handler(SubmitHandler) {}
void JsEngine::set_navigate_handler(NavigateHandler) {}
void JsEngine::set_media_op_handler(MediaOpHandler) {}
void JsEngine::set_media_append_handler(MediaAppendHandler) {}
void JsEngine::set_audio_decode_handler(AudioDecodeHandler) {}
void JsEngine::set_audio_push_handler(AudioPushHandler) {}
void JsEngine::set_layout_rect_query(LayoutRectQuery) {}
void JsEngine::set_computed_style_query(ComputedStyleQuery) {}
void JsEngine::set_enumerate_devices_handler(EnumerateDevicesHandler) {}
void JsEngine::set_capture_open_handler(CaptureOpenHandler) {}
void JsEngine::set_attach_stream_handler(AttachStreamHandler) {}
void JsEngine::set_recorder_chunk_handler(RecorderChunkHandler) {}
void JsEngine::set_rtc_offer_handler(RtcOfferHandler) {}
void JsEngine::set_rtc_answer_handler(RtcAnswerHandler) {}
void JsEngine::set_image_loader_handler(ImageLoaderHandler) {}
void JsEngine::set_clipboard_read_handler(ClipboardReadHandler) {}
void JsEngine::set_clipboard_write_handler(ClipboardWriteHandler) {}
void JsEngine::set_fullscreen_handler(FullscreenHandler) {}
void JsEngine::notify_layout_and_scroll(float, float, float, float) {}
void JsEngine::attach(Document*, const std::string&, int, int, float, bool, std::shared_ptr<FontEngine>) {}
void JsEngine::drain_console_logs(std::vector<std::string>&) {}
void JsEngine::sync_visual_viewport(float, float, float, float, float, float, float) {}
bool JsEngine::eval(std::string_view, std::string*, std::string*, std::string_view) { return false; }
bool JsEngine::eval_module(std::string_view, std::string_view, std::string*, std::string*) { return false; }
bool JsEngine::eval_in_iframe(Node*, std::string_view, std::string_view, std::string*, bool) { return false; }
bool JsEngine::dispatch_iframe_window_event(Node*, std::string_view) { return false; }
bool JsEngine::resolve_blob_url(std::string_view, std::string&) { return false; }
void JsEngine::set_current_script(Node*) {}
void JsEngine::notify_node_destroyed(const Node*) {}
bool JsEngine::dispatch_event(Node*, std::string_view, bool* out_dp) { if (out_dp) *out_dp = false; return false; }
bool JsEngine::dispatch_mouse_event(Node*, std::string_view, const DomPointerEvent&) { return true; }
bool JsEngine::dispatch_pointer_event(Node*, std::string_view, const DomPointerEvent&) { return true; }
bool JsEngine::dispatch_keyboard_event(Node*, std::string_view, const DomKeyboardEvent&) { return true; }
bool JsEngine::dispatch_focus_event(Node*, std::string_view, Node*) { return true; }
bool JsEngine::dispatch_input_event(Node*, std::string_view, const DomInputEvent&) { return true; }
bool JsEngine::dispatch_submit_event(Node*, Node*) { return true; }
bool JsEngine::dispatch_touch_event(Node*, std::string_view, float, float, int64_t) { return false; }
bool JsEngine::dispatch_window_event(std::string_view) { return false; }
void JsEngine::tick_timers(double, int64_t) {}
bool JsEngine::has_pending_work() const { return false; }

} // namespace brwsr

#endif
