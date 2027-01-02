// Compact live DOM tree (Document, DocumentType, Element, Text, Comment)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/encoding.h"
#include "core/id_map.h"
#include "html/live_point.h"

#include <array>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace brwsr {

// An element and its pseudo-elements that have transitions and animations, in the order of CSS Animations 2, 4.4
enum StylePart : uint8_t { kElement, kMarker, kBefore, kBackdrop, kFileButton, kPlaceholder, kAfter, kStyleParts };

struct Image;
struct DisplayList;
struct Document;
struct Node;

// Node ids of one page: a top-level document and all its frames share the table. Ids are never reused.
struct NodeTable {
    IdMap<Node*> nodes;
    uint32_t next_id = 1;
    Document* page = nullptr; // inherits nodes that outlive a frame's document
    // Set once the nodes joined another page: id n became n + moved_by there
    std::shared_ptr<NodeTable> moved_to;
    uint32_t moved_by = 0;
};

// Read-only outside Document: id, owner and table slot change together (Document::adopt / release).
class NodeId {
public:
    NodeId() = default;
    NodeId(const NodeId&) = default;
    NodeId& operator=(const NodeId&) = delete;
    operator uint32_t() const { return _v; }
private:
    friend struct Document;
    uint32_t _v = 0;
};

class NodeOwner {
public:
    NodeOwner() = default;
    NodeOwner(const NodeOwner&) = default;
    NodeOwner& operator=(const NodeOwner&) = delete;
    operator Document*() const { return _doc; }
    Document* operator->() const { return _doc; }
private:
    friend struct Document;
    Document* _doc = nullptr;
};

// Weak node handle: null once the node is destroyed. Use it wherever a node is held across script.
class NodeRef {
public:
    NodeRef() = default;
    NodeRef(const Node* n);
    Node* get() const {
        const NodeTable* t = _table.get();
        uint32_t id = _id;
        for (; t && t->moved_to; t = t->moved_to.get()) id += t->moved_by;
        return t ? t->nodes.get(id) : nullptr;
    }
    operator Node*() const { return get(); }
    Node* operator->() const { return get(); }
private:
    std::shared_ptr<const NodeTable> _table;
    uint32_t _id = 0;
};

// Child nodes in tree order; both ends grow and shrink in amortised constant time.
class ChildList {
public:
    using Ptr = std::unique_ptr<Node>;

    ChildList() = default;
    ChildList(ChildList&& o) noexcept { swap(o); }
    ChildList(std::vector<Ptr>&& v) : _v(std::move(v)) { renumber(0, _v.size()); }
    ChildList& operator=(ChildList&& o) noexcept { swap(o); return *this; }

    size_t size() const { return _v.size() - _head; }
    bool empty() const { return size() == 0; }
    Ptr* begin() { return _v.data() + _head; }
    Ptr* end() { return _v.data() + _v.size(); }
    const Ptr* begin() const { return _v.data() + _head; }
    const Ptr* end() const { return _v.data() + _v.size(); }
    auto rbegin() { return std::reverse_iterator(end()); }
    auto rend() { return std::reverse_iterator(begin()); }
    auto rbegin() const { return std::reverse_iterator(end()); }
    auto rend() const { return std::reverse_iterator(begin()); }
    Ptr& operator[](size_t i) { return begin()[i]; }
    const Ptr& operator[](size_t i) const { return begin()[i]; }
    Ptr& front() { return *begin(); }
    const Ptr& front() const { return *begin(); }
    Ptr& back() { return _v.back(); }
    const Ptr& back() const { return _v.back(); }

    void swap(ChildList& o) noexcept { _v.swap(o._v); std::swap(_head, o._head); }
    void clear() { std::vector<Ptr>().swap(_v); _head = 0; }
    void push_back(Ptr n);
    Ptr* insert(Ptr* pos, Ptr n);
    void insert(size_t pos, std::vector<Ptr>&& nodes);
    Ptr* erase(Ptr* pos);
    std::vector<Ptr> take_all();
    size_t index_of(const Node* child) const; // size() when absent

private:
    void renumber(size_t from, size_t to);

    std::vector<Ptr> _v; // [0, _head) is an empty gap
    size_t _head = 0;
};

enum class NodeType : uint8_t {
    Document,
    Element,
    Text,
    Comment,
    DocumentType,
    ProcessingInstruction,
};

struct StringViewHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};

struct StringViewEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return a == b;
    }
};

// Element state other than attributes that pseudo-classes test
enum class StyleState : uint8_t { Hover, Active, Focus, FocusWithin, Checked, Value, Defined, TopLayer, Custom, Validity, Picture, DefaultButton, Fullscreen, Transition, Count };

struct SelectorDeps;
struct ShadowSheetStore;
struct Stylesheet;

enum class InputType : uint8_t;
// CSSOM: the open sheet of a <style> or <link>, dropped when the element leaves the document
struct SheetRules {
    std::string source; // text or address the sheet was made of
    std::vector<std::string> rules;
    bool changed = false;  // `rules` count, not the source
    bool disabled = false; // by a script, there is no text then
    std::string text() const;
};

// A constructed sheet, one for all the documents and shadow roots that adopt it
struct AdoptedSheet {
    std::vector<std::string> rules;
    std::string media;
    bool disabled = false;
    std::unordered_set<uint32_t> users; // node ids: documents, and hosts of shadow roots
    const std::string& text() const;    // empty when it does not count
    bool change();                      // false if nobody has read the text since the last change
private:
    mutable std::string _text;
    mutable bool _read = false;
};
using AdoptedSheets = std::vector<std::shared_ptr<AdoptedSheet>>;

struct FormControlState {
    std::string value;
    bool value_dirty = false;
    bool checked_dirty = false;
    bool checked = false; // of an <option>: its selectedness, value_dirty is its dirtiness
    bool indeterminate = false; // of a checkbox, set by scripts only
    bool user_edited = false; // the value is what the user typed, which its type may not allow
    bool user_interacted = false; // for :user-valid and :user-invalid
    std::string custom_error; // of setCustomValidity()
    std::optional<std::string> output_default; // of an <output> whose value a script has set
    size_t none_of = 0;   // of a <select>: the options that were there when a script selected none
    size_t files = 0;     // of a file field, the value is the path of the first
};

// What a custom element says of itself by its ElementInternals (HTML 4.13.7)
struct CustomElementState {
    bool in_form = false; // form-associated: a control of its form
    std::optional<std::string> value; // sent under the name of the element
    std::vector<std::pair<std::string, std::string>> entries; // sent as they are
    std::vector<std::string> states; // for :state()
    bool invalid = false; // by setValidity()
};

// For Node::img_announced, never 0
inline uint32_t image_url_hash(std::string_view url) { return static_cast<uint32_t>(std::hash<std::string_view>{}(url)) | 1u; }

// The "list of available images" of HTML has them by address and CORS mode: one address may be readable in one way only
enum class ImageCors : char { None = 0, Anonymous = 1, Credentials = 2 };
inline std::string image_key(std::string_view url, ImageCors cors) {
    std::string key;
    if (url.empty()) return key;
    if (cors != ImageCors::None) key += static_cast<char>(cors);
    return key += url;
}
inline ImageCors cors_of_key(std::string_view key) {
    return !key.empty() && (key[0] == 1 || key[0] == 2) ? static_cast<ImageCors>(key[0]) : ImageCors::None;
}

struct Node;
ImageCors image_cors_of(const Node& img); // by its crossorigin attribute

// What ::view-transition-old() and ::view-transition-new() show, in pixels of the layout
struct TransitionPicture {
    std::shared_ptr<Image> image;                       // of the old state
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;       // its place, from the corner of the border box
    uint32_t element = 0;                               // shown as it is now, for the new state
    float view_x = 0.0f, view_y = 0.0f;                 // what of the page is seen, if that is the document element
    float width = 0.0f, height = 0.0f;                  // natural size: that of the border box
};

struct Node {
    NodeId id;
    uint32_t _child_slot = 0; // maintained by ChildList
    uint32_t top_order = 0;   // in the top layer, the last one is above
    uint64_t layout_mark = 0; // Document::layout_round, if something in this subtree changed since the last layout, and 1 more if its style did
    NodeType type = NodeType::Element;
    // Interactive, custom-element & fine-grained dirty flags (bit-packed into 1 byte)
    bool hovered : 1;
    bool active : 1;
    bool focused : 1;
    bool focus_within : 1;
    bool focus_visible : 1; // focused in a way that the user should see
    bool top_layer : 1; // a modal dialog, an open popover or what fills the window
    bool fullscreen : 1;
    bool custom_defined : 1;
    bool dirty_style_subtree : 1;
    bool dirty_style_self : 1;   // what is below it only if it inherits something else now
    bool dirty_style_kids : 1;   // children came or went
    bool dirty_style_listed : 1; // in the list of its document
    mutable bool place_matters : 1, place_matters_below : 1; // rules asked where it is among its siblings, for itself or for something in it
    mutable bool gives_all : 1;  // something below has `inherit` for a property that is not inherited by itself
    bool connected : 1;
    mutable bool near_view : 1; // content-visibility: auto was near the window once, so its contents are laid out
    mutable bool asked_view : 1; // see LayoutCtx::lays_out_far()
    mutable bool auto_dir : 1, auto_rtl : 1; // the last style pass took the direction from the text; which one
    mutable bool not_shown : 1; // display: none in the last style pass; of a removed text: it had no box
    mutable bool left_page : 1; // was out of the document since the last style pass, so that nothing goes on from before
    bool script_started : 1; // HTML "already started": does not run (again)
    bool in_page_objects : 1; // see DomBridge::page_objects
    bool force_async : 1;     // of a <script>, see HTML 4.12.1; not if a parser made it
    bool parser_inserted : 1; // by the page's markup or document.write(); CSP 'strict-dynamic' asks
    bool other_document : 1;  // stands for a document of a script, which has no window
    bool live_points : 1; // its document has some for this node
    bool style_is_plain : 1; // the attribute `style` is as style_text() gives it
    bool in_transition : 1;  // "captured in a view transition"
    enum class Ns : uint8_t { Unknown, Html, Svg, MathMl, Other };
    mutable Ns ns = Ns::Unknown; // of an element: fixed when it is made, or taken from its place at the first use
    // HTML5 §4.8.4.3.1: density descriptor (e.g. 2.0 for 2x srcset candidate) for intrinsic sizing
    float img_density = 1.0f;
    uint32_t form_mark = 0;     // of a control that the parser gave to a <form> that is not around it, and of this form
    uint32_t meta_policies = UINT32_MAX; // of a script or sheet: so many of the <meta> policies came before it, and only they apply
    uint32_t img_announced = 0; // hash of the URL whose load or error event went to this <img>
    uint32_t img_version = 0;   // of an <img>: goes up with each new source
    bool img_failed = false;    // the picture of this <img> could not be had
    bool img_settled = false;   // it came or failed: HTMLImageElement.complete
    bool img_awaited = false;   // by decode()

    // What the lower case names in `tag` and `attrs` do not tell
    struct Names {
        struct Attr { std::string key, shown, uri; }; // in `attrs`, as written, its namespace
        std::string local;  // as written
        std::string prefix;
        std::string uri;    // of Ns::Other
        std::vector<Attr> attrs;
        const Attr* find(std::string_view key) const;
    };

    std::string tag;       // name for Element / DocumentType
    std::string text;      // data for Text / Comment
    std::vector<std::pair<std::string, std::string>> attrs;
    std::unique_ptr<Names> names;
    mutable uint64_t style_bits = 0; // node_bloom_bits(), 0: a change of the attributes made it unknown
    Node* parent = nullptr;
    Node* prev_sibling = nullptr;
    Node* next_sibling = nullptr;
    NodeOwner owner_doc;
    ChildList children;
    // In an <svg>: what the style sheets of the page and `style` say, in cascade order
    mutable std::unique_ptr<std::vector<std::pair<std::string, std::string>>> svg_css;
    mutable std::shared_ptr<const struct SvgFont> svg_font; // and the font of its text
    mutable std::shared_ptr<struct SvgMaskPictures> svg_mask; // and the pictures that mask it
    mutable std::unique_ptr<std::vector<std::pair<std::string, std::string>>> svg_shown; // what its animations and transitions show at the moment
    mutable bool shows_image = false; // instead of its children: content: url(), <object>
    mutable bool shows_alt = false;   // an <img> without a picture that is a box with ordinary content
    bool lacks_picture() const;       // an <img> that will show none: HTML 15.4.2

    // Sub-container scroll offset (overflow: auto | scroll)
    float scroll_left = 0.0f;
    float scroll_top = 0.0f;

    // Live HTML5 form control state (allocated on demand to keep non-form Nodes slim)
    std::unique_ptr<FormControlState> _form_state;
    std::unique_ptr<CustomElementState> custom;
    // Selection in the value of a text field, in bytes: where it began, and its other end with the caret
    uint32_t selection_anchor = 0, caret = 0;
    std::unique_ptr<SheetRules> sheet_rules;

    // Shadow DOM v1 & HTML <template> content (DOM Living Standard)
    Node* shadow_host = nullptr; // non-null on a ShadowRoot node (points to its host element)
    uint64_t gc_tree = 0; // belongs to js/removed_trees.h
    Node* template_host = nullptr; // the <template> whose content this fragment is
    std::unique_ptr<Node> shadow_root;
    // On a ShadowRoot that the parser made from <template shadowrootmode>
    bool shadow_declared = false, shadow_closed = false, shadow_delegates_focus = false;
    std::unique_ptr<Node> template_content;
    AdoptedSheets adopted_sheets; // of its shadow root

    // Live pixel backing shared by <canvas> (2D/WebGL) and <video> frames
    std::shared_ptr<Image> media_image;
    std::shared_ptr<Document> iframe_doc;
    uint32_t iframe_nav_gen = 0;

    // Built-in <audio controls> / <video controls> UI state
    struct MediaUiState {
        bool  has_controls = false;
        bool  playing = false;
        bool  muted = false;
        float progress = 0.0f;
        float current_sec = 0.0f;
        float duration_sec = 0.0f;
        std::string captions; // the lines of the cues that show now
    } media_ui;

    Node()
        : hovered(false), active(false), focused(false), focus_within(false), focus_visible(false), top_layer(false), fullscreen(false),
          custom_defined(false), dirty_style_subtree(false), dirty_style_self(false), dirty_style_kids(false), dirty_style_listed(false), place_matters(false), place_matters_below(false), gives_all(false), connected(false), near_view(false), asked_view(false), auto_dir(false), auto_rtl(false), not_shown(false), left_page(false), script_started(false), in_page_objects(false), force_async(true), parser_inserted(false), other_document(false), live_points(false), style_is_plain(false), in_transition(false) {}

    // Only doctypes with identifiers need storage. Reuse the otherwise empty
    // attribute vector without adding fields to every node.
    std::string_view public_id() const { return attr("public"); }
    std::string_view instruction_target() const { return attr("target"); }
    bool is_character_data() const { return type == NodeType::Text || type == NodeType::Comment || type == NodeType::ProcessingInstruction; }
    std::string_view system_id() const { return attr("system"); }
    bool is_element() const { return type == NodeType::Element; }
    bool is_text() const { return type == NodeType::Text; }
    bool is_document() const { return type == NodeType::Document; }
    bool is_transition_part() const { return !tag.empty() && tag[0] == ':' && is_element(); } // see Document::transition
    bool is_document_element() const { return is_element() && parent && (parent->is_document() || parent->other_document) && !parent->shadow_host; }
    // Not every <html> and <body> is that of its document: scripts put some into shadow trees
    bool is_root_element() const { return tag == "html" && is_document_element(); }
    bool is_root_or_body() const { return is_root_element() || (is_element() && tag == "body" && parent && parent->is_root_element()); }

    ~Node();

    // The sheet as changed by scripts, null as long as `source` is what counts
    const SheetRules* changed_sheet(std::string_view source) const {
        return sheet_rules && (sheet_rules->changed || sheet_rules->disabled) && sheet_rules->source == source ? sheet_rules.get() : nullptr;
    }
    std::string style_text() const; // CSS of a <style>

    const std::string* find_attr(std::string_view name) const;
    const std::string* find_attr_lower(std::string_view lower_name) const;
    std::string_view attr(std::string_view name) const;
    std::string_view attr_lower(std::string_view lower_name) const {
        if (const std::string* v = find_attr_lower(lower_name)) return *v;
        return {};
    }
    bool has_attr(std::string_view name) const;
    bool has_attr_lower(std::string_view lower_name) const {
        return find_attr_lower(lower_name) != nullptr;
    }
    void set_attr(std::string_view name, std::string_view value);
    void append_attr_initial(std::string_view name, std::string_view value);
    void remove_attr(std::string_view name);

    void set_name(std::string_view qualified, std::string_view uri);
    void set_attr_name(std::string_view qualified, std::string_view uri); // before or after its value
    std::string_view local_name() const;
    std::string qualified_name() const;
    std::string_view namespace_uri() const;
    std::string_view attr_name(std::string_view key) const;
    std::string_view attr_namespace(std::string_view key) const;
    std::string_view attr_local_name(std::string_view key) const;
    const std::string* find_attr_ns(std::string_view uri, std::string_view local) const; // its key
    std::string_view declared_namespace(std::string_view prefix, const Node* top = nullptr) const; // not above `top`

    std::string_view id_attr() const { return attr_lower("id"); }
    bool has_class(std::string_view cls) const;
    void add_class(std::string_view cls);
    void remove_class(std::string_view cls);
    bool toggle_class(std::string_view cls);

    std::string text_content() const;
    void append_text_content(std::string& out) const;
    void set_text_content(std::string_view s);
    std::string set_data(std::string data, const TextChange& change = {}); // of a text or comment; returns the old one
    void replace_text(size_t from, size_t count, std::string_view with); // in bytes

    Node* append_child(std::unique_ptr<Node> child);
    Node* insert_child_before(std::unique_ptr<Node> child, size_t pos);
    void insert_children_before(size_t pos, std::vector<std::unique_ptr<Node>>&& moved);
    std::unique_ptr<Node> remove_child(Node* child);
    void clear_children();
    std::vector<std::unique_ptr<Node>> take_children();
    void relink_children();
    void set_connected_recursive(bool val);
    void note_children_changed(); // or its text, for Document::layout_changed(); all that adds or takes one calls it

    Node* first_element_child() const;
    Node* next_element_sibling() const;
    Node* prev_element_sibling() const;

    // HTML5 form control helpers
    bool has_changed_value() const { return _form_state && _form_state->value_dirty; }
    std::string get_control_value() const; // as it is shown
    std::string control_value() const; // as scripts and servers see it: none if the user typed something wrong
    void set_control_value(std::string_view v);
    void select_text(size_t anchor, size_t end);
    void type_changed(InputType before);
    void set_user_value(std::string_view v);
    void set_files(std::string_view first, size_t count);
    std::string file_label() const; // what a file field shows beside its button
    void store_value(std::string v);
    void set_user_interacted();
    void set_custom_error(std::string_view message);
    bool is_checked() const;
    void set_checked(bool c); // of a radio button: the others of its group lose theirs
    bool is_indeterminate() const { return _form_state && _form_state->indeterminate; }
    void set_indeterminate(bool on);
    bool matches_indeterminate() const; // :indeterminate
    Node* checked_in_group() const; // another radio button of the group of this one
    void reset_control();
    bool is_custom_control() const { return custom && custom->in_form; }
    void set_custom_states(std::vector<std::string> states);
    std::vector<Node*> select_options() const; // of a <select>, at any depth
    std::vector<Node*> selected_contents() const; // the <selectedcontent> elements that show the choice of a <select>
    Node* selected_option() const;
    bool option_selected() const;
    void set_option_selected(bool on);
    int selected_option_index() const;
    void select_option_index(int idx); // none if there is no such option
    std::string selected_option_label() const;
    std::vector<std::string> selected_values() const; // that a form sends
    std::vector<std::string> option_labels() const;
    bool can_be_disabled() const;
    bool is_disabled() const; // HTML 4.10.18.5, 4.10.10.1: by its own attribute, or that of a fieldset or optgroup
    // For events and clicks: the slot that shows this node, else its parent or the host of its shadow tree
    Node* event_parent() const;
    const Node* tree_root() const;
    Node* retarget(const Node* against); // DOM 4.8: what `against` may see of this node, null is the document
    bool is_interactive() const; // HTML 3.2.5.2.7
    bool is_labelable() const;
    Node* labeled_control() const; // of a <label>
    Node* summarized_details() const; // the <details> that this <summary> opens and closes
    int list_rows() const; // a <select> that is a list shows this many options, 0 = a menu
};

// The sandbox attribute of a frame
struct Sandbox {
    bool active = false;
    std::string tokens;
    bool allows(std::string_view token) const;
};

bool in_svg(const Node* n); // an <svg>, or inside of one

// Namespace of an element, also where nobody has set it yet
Node::Ns namespace_of(const Node* n);

// The <form> that a control belongs to (HTML 4.10.18.3), and all controls of a form in tree order
Node* form_owner(const Node* control);
std::vector<Node*> form_controls(const Node* form);
std::string option_text(const Node& opt);
std::string option_value(const Node& opt);
std::string option_label(const Node& opt);
std::vector<Node*> radio_group(const Node* radio); // without itself
void associate_form(Node& control, Node& form);

bool is_js_mime_type(std::string_view type); // also true for the empty one

// A place in the text of a document: lines and columns count from 1, columns in UTF-16 units. 0: not known
struct SourcePlace {
    uint32_t line = 0, column = 0;
};

// What a blob: address stands for
struct BlobFile {
    std::string bytes, type;
};

// What takes part in a view transition; the texts are declarations for its ::view-transition-group()
struct CapturedElement {
    std::string name, classes;
    std::unique_ptr<TransitionPicture> old; // null if only the new state has it
    std::string old_place, old_backdrop;
    NodeRef now;                            // null if only the old state has it
    std::string place, look, backdrop;
    float w = 0.0f, h = 0.0f;
};

struct TransitionState {
    std::vector<CapturedElement> named;
    float w = 0.0f, h = 0.0f;          // of the window at the beginning
    bool holds = true;                 // what is seen stays until the new state is there
    std::shared_ptr<DisplayList> held; // that, of a page
    float held_x = 0.0f, shown_x = 0.0f, shown_y = 0.0f; // scroll positions: of `held`, and where it was painted
    // Its child is ::view-transition, a real element below the document element that is not among its children. The attribute `name`
    // is the name of the transition, `class` the value of view-transition-class
    std::unique_ptr<Node> holder;
    std::unordered_map<const Node*, TransitionPicture> pictures;
    std::string css;
    std::shared_ptr<const Stylesheet> sheet; // the "dynamic view transition style sheet"
    Node* root() const { return holder ? holder->children[0].get() : nullptr; }
};

struct Document {
    // Element-id index declared before `root` so `root` tears down first
    uint64_t _names_gen = 1; // raised when an element with an id or a name joins, leaves or changes
    uint64_t _svg_gen = 1;   // raised when something in an <svg> or the rules for it change, or an <svg> joins or leaves
    // Hashes of what each <svg> draws, by node id. One that refers to something, perhaps elsewhere, holds as long as both counts stay
    struct SvgHashes {
        struct Hash {
            uint64_t hash = 0, svg_gen = 0, names_gen = 0;
            bool refers = false;
        };
        uint64_t fonts_gen = 0;
        std::unordered_map<uint32_t, Hash> of;
    };
    mutable SvgHashes _svg_hashes;
    void svg_changed(const Node* n); // something that is drawn in the <svg> around it, or of itself
    mutable std::vector<std::weak_ptr<struct SvgMaskPictures>> _svg_masks; // of its nodes, for attach_svg_masks()
    mutable std::unordered_map<std::string, Node*, StringViewHash, StringViewEq> _id_map;
    mutable std::unordered_map<std::string, uint32_t, StringViewHash, StringViewEq> _id_counts;
    // HTML 3.1.5: connected elements that may be a property of the document, by name, in no order
    std::unordered_map<std::string, std::vector<Node*>, StringViewHash, StringViewEq> named_members;
    void note_named(Node& n, bool on);
    mutable bool _id_map_valid = false;
    bool leaving = false; // its scripts hear that it goes away
    bool first_blank = false; // HTML "is initial about:blank": that of a frame which nobody has navigated
    bool _has_iframes = false;
    bool has_selected_content = false; // or had: a <selectedcontent>
    mutable bool _base_known = false; // _base is current; cleared when a <base> or its href changes
    mutable Node* _base = nullptr;
    mutable bool _title_known = false; // the same for the first <title>
    mutable Node* _title = nullptr;

    // Content boxes of the query containers in the last layout, for @container and cqw; the nodes may be gone
    struct ContainerSize { float w = 0.0f, h = 0.0f; };
    std::unordered_map<const Node*, ContainerSize> containers;
    bool has_containers = false; // some element was one
    bool orders_content = false; // counters or quotes were in use: what follows an element depends on it
    float page_x = 0.0f, page_y = 0.0f; // scroll position of the page for the layout
    mutable bool anchored_to_page = false; // a fixed box is beside something that scrolls with the page
    bool has_snap = false; // some element has scroll-snap-type
    bool has_zoom = false; // some element had a zoom other than 1
    bool has_auto_content = false, skips_far = false; // some element has content-visibility: auto; far ones are laid out without contents
    mutable bool page_dark = false; // what color-scheme: normal is, by the <meta> of the page
    // What animations make of custom properties: of an element and its parts
    using CustomValues = std::vector<std::pair<std::string, std::string>>;
    std::unordered_map<const Node*, std::array<CustomValues, kStyleParts>> animated_custom;

    std::unordered_map<const Node*, LivePoint*> _live_points; // the first one at each node
    std::unique_ptr<Node> root;
    Encoding encoding = Encoding::Utf8;   // of the bytes it came from; the text here is always UTF-8
    bool quirks = false; // HTML quirks mode
    bool is_srcdoc = false; // of an iframe, which has no quirks (HTML 13.2.6.4.1)
    // The places right after the start tags of inline scripts and of elements with on... attributes, by node id
    std::unordered_map<uint32_t, SourcePlace> script_places;
    // Set for everything, or only since the style sheets changed: then their rules tell which elements that can concern
    class SheetsFlag {
    public:
        SheetsFlag& operator=(bool on) {
            _all = on;
            _sheets = false;
            return *this;
        }
        operator bool() const { return _all || _sheets; }
        void by_sheets() { _sheets = true; }
        void sheets_done() { _sheets = false; }
        bool all() const { return _all; }
    private:
        bool _all = true, _sheets = false;
    };
    SheetsFlag dirty_style;
    // Set for everything, or only for the nodes of mark_layout_dirty()
    class LayoutFlag {
    public:
        LayoutFlag& operator=(bool on) {
            _all = on;
            if (!on) _nodes = false;
            return *this;
        }
        operator bool() const { return _all || _nodes; }
        void by_sheets() { _all.by_sheets(); }
        void sheets_done() { _all.sheets_done(); }
        void by_nodes() { _nodes = true; }
        bool all() const { return _all; }
    private:
        SheetsFlag _all;
        bool _nodes = false;
    };
    LayoutFlag dirty_layout;
    uint64_t layout_round = 2; // goes up by 2 with each layout
    uint64_t style_round = 0;  // the last one before which the style of an element changed
    bool dirty_paint = true;
    std::shared_ptr<const DisplayList> shown; // of a frame: what its window shows, for the painter of the element
    // Counts how often it was set, for what is kept as long as the style sheets are the same
    class CountedFlag {
    public:
        CountedFlag& operator=(bool on) {
            _count += on;
            _on = on;
            return *this;
        }
        operator bool() const { return _on; }
        uint64_t count() const { return _count; }
    private:
        uint64_t _count = 1;
        bool _on = true;
    };
    CountedFlag stylesheets_dirty;
    bool resources_dirty = true;
    bool has_subtree_dirty_style = false;
    bool auto_directions = false; // some node is or was Node::auto_dir
    Sandbox sandbox;                      // of its frame when it was loaded
    Node* focused_node = nullptr;
    std::function<void(Node*)> on_node_destroyed; // on the page's document; covers its frames too
    std::vector<uint32_t> left_page; // nodes with in_page_objects that were taken out of it since the last collection
    // HTML 4.12.1.1: a script is prepared when it is in the document and has a source, whatever happens to it later
    struct InsertedScript {
        NodeRef node;
        bool is_module;
        bool has_src; // what it had at that time
        std::string src;
        bool async; // no order with others
    };
    std::vector<InsertedScript> inserted_scripts; // those that did not run yet
    std::vector<std::string> inserted_policies;   // of <meta http-equiv=content-security-policy>, not in force yet
    uint32_t policy_count = 0;                    // all that came so far
    struct BlobFrame {
        NodeRef frame;
        uint32_t nav_gen;
        std::shared_ptr<const BlobFile> file; // if the address was revoked since
    };
    std::vector<BlobFrame> blob_frames;  // <iframe> that asked for a blob: address and did not load it yet
    void note_blob_frame(Node& frame, std::string_view src);
    std::vector<NodeRef> track_changes;  // <track> that came or got another address, and media elements that one has left
    std::vector<NodeRef> media_sources;  // <audio> and <video> whose src was set
    std::vector<NodeRef> inserted_media; // <audio> and <video> that came in, or got a <source>, and have to load
    std::vector<NodeRef> removed_media;  // that have to pause
    std::vector<NodeRef> image_changes;  // <img> with a new source, and those that came into a tree outside of the document
    std::unordered_set<std::string> defined_custom_elements;
    std::string referrer;                 // document.referrer
    int64_t last_modified = 0;            // as its server says, in seconds; 0: unknown
    AdoptedSheets adopted_sheets;
    std::string url_hash;                 // URL fragment (without leading '#') for :target
    // Selectors of the rules last applied; decide what a change restyles (css/invalidation.h)
    mutable std::shared_ptr<SelectorDeps> selector_deps;
    // Which of these sheets come from shadow trees only, by their hashes and the count of stylesheets_dirty
    struct ShadowSheets {
        uint64_t count = 0;
        std::vector<uint64_t> hashes;
        std::vector<bool> shadow_only;
    };
    mutable ShadowSheets shadow_sheets;
    mutable std::shared_ptr<ShadowSheetStore> shadow_sheet_store;
    std::shared_ptr<const Stylesheet> registered_properties; // by CSS.registerProperty()
    // CSS View Transitions 1, from the picture of the old state to the end
    std::unique_ptr<TransitionState> transition;
    std::unique_ptr<std::vector<std::string>> transition_types; // of the active view transition, null without one
    void set_transition_types(std::unique_ptr<std::vector<std::string>> types);
    Node* transition_root() const { return transition ? transition->root() : nullptr; }

    Document();
    ~Document();

    // Takes over an inclusive subtree (shadow and template content too). Nodes from the same page
    // keep their ids, all others get new ones. Inserting into an owned tree adopts implicitly.
    void adopt(Node* subtree);
    // A copy that belongs to this document; `each` gets every node and its copy
    std::unique_ptr<Node> clone(const Node& src, bool deep, const std::function<void(const Node&, Node&)>& each = {});
    // Inverse of adopt() for one node: clears id, owner and table slot.
    void release(Node* n);
    // Makes this document a frame of `page`: its nodes get ids that are unique across the page.
    void join_page(Document& page);
    bool same_page(const Document& o) const { return _table == o._table; }
    // Live nodes owned by this document, detached ones included.
    size_t node_count() const { return _owned; }

    void set_focused(Node* node);
    void set_top_layer(Node* node, bool on);
    void set_fullscreen(Node* node, bool on);
    void set_picture_failed(Node* img, bool failed);
    uint32_t top_order = 0; // the last one given
    std::vector<NodeRef> modal_dialogs; // from the first to the last one opened
    struct Fullscreen {
        NodeRef node;
        bool asked = false; // else a frame that only holds such an element
    };
    std::vector<Fullscreen> fullscreen; // elements with the flag, the last one is seen
    bool pointer_input = false; // the last input was made with a pointer, not with the keyboard

    void define_custom_element(std::string_view tag);

    std::unique_ptr<Node> create_element(std::string_view tag);
    std::unique_ptr<Node> create_text(std::string_view text);
    std::unique_ptr<Node> create_comment(std::string_view text);
    std::unique_ptr<Node> create_instruction(std::string_view target, std::string_view data);

    std::unique_ptr<Node> create_doctype(std::string_view name, std::string_view public_id,
                                         std::string_view system_id);
    Node* doctype() const;
    Node* document_element() const;
    Node* head() const;
    Node* body() const;
    Node* base_element() const; // first base[href] in tree order
    Node* title_element() const; // the first of HTML
    std::string title() const;
    Node* get_element_by_id(std::string_view id) const;
    bool is_unique_id(std::string_view id) const;
    std::vector<Node*> get_elements_by_tag(std::string_view tag) const;
    std::vector<Node*> get_elements_by_class(std::string_view cls) const;
    Node* find_by_node_id(uint32_t nid) const;

    void mark_dirty();
    void mark_style_dirty(Node* subtree = nullptr, bool mark_layout = true);
    void mark_own_style_dirty(Node* n);
    void note_dirty_subtree(Node* n); // only its style; mark_style_dirty() also has it painted
    void note_dirty_self(Node* n);
    void note_dirty_kids(Node* n);
    void note_connected(Node* n);
    bool awaits_style(const Node* n) const { return n->dirty_style_subtree || n->dirty_style_self || n->dirty_style_kids; }
    // The nodes of mark_style_dirty() in the order of the calls, without those below another one
    std::vector<Node*> dirty_subtrees() const;
    void forget_dirty_subtrees();
    void mark_paint_dirty();
    void mark_stylesheets_dirty(const Node* changed = nullptr); // the <style> or <link>, null for a sheet of the document itself
    void mark_resources_dirty();
    // `n` or its children changed in a way that only its own layout and that of the boxes around it reads
    void mark_layout_dirty(const Node* n, bool own_style = false);
    void note_layout_change(const Node* n, bool own_style = false); // without asking for a layout
    bool layout_changed(const Node* n) const { return (n->layout_mark | 1u) == (layout_round | 1u); }
    bool needs_style_recompute() const { return dirty_style || has_subtree_dirty_style; }

    // Internal incremental #id index maintenance hooks
    void _on_id_changed(Node* n, std::string_view old_id, std::string_view new_id) const;
    void _on_subtree_attached(Node* subtree) const;
    void _on_subtree_detached(Node* subtree) const;
    void _invalidate_id_map() const;

private:
    friend class NodeRef;
    void adopt_one(Node* n);
    void forget(Node* n);
    const std::unordered_map<std::string, Node*, StringViewHash, StringViewEq>& id_index() const;

    std::shared_ptr<NodeTable> _table;
    size_t _owned = 0; // nodes whose owner_doc is this document
    std::vector<NodeRef> _focus_hosts; // shadow hosts around the focused element
    std::vector<NodeRef> _focus_path; // where focus_within is set
    std::vector<NodeRef> _dirty_subtrees;
    void list_dirty(Node* n);
};

// The node and its ancestors; they may be destroyed while the path is kept.
std::vector<NodeRef> node_path(Node* leaf);
// Moves a state that a node shares with its ancestors, such as :hover, from `path` to `to`, which becomes the path.
// Only nodes where it changes restyle what depends on them.
void move_path_state(std::vector<NodeRef>& path, std::vector<NodeRef> to, StyleState state);

bool is_css_style(const Node& n); // a <style> whose type is CSS
inline constexpr std::string_view kHtmlNs = "http://www.w3.org/1999/xhtml", kSvgNs = "http://www.w3.org/2000/svg", kMathMlNs = "http://www.w3.org/1998/Math/MathML",
    kXmlNs = "http://www.w3.org/XML/1998/namespace", kXmlnsNs = "http://www.w3.org/2000/xmlns/", kXlinkNs = "http://www.w3.org/1999/xlink";
// Names are kept in lower case; these are the ones SVG and MathML have (HTML 13.2.6.5 and 13.2.6.1)
std::string_view foreign_tag_name(Node::Ns ns, std::string_view lower);
std::string_view foreign_attribute_name(Node::Ns ns, std::string_view lower);

// Preorder walk of an inclusive subtree without recursion. `f(Node*)` may return false to skip
// the node's descendants; `deep` also enters shadow roots and, with `templates`, template content.
template <class N, class F>
void walk_nodes(N* start, bool deep, F&& f, bool templates = true) {
    if (!start) return;
    std::vector<N*> work;
    for (N* n = start;;) {
        bool descend = true;
        if constexpr (std::is_same_v<decltype(f(n)), bool>) descend = f(n);
        else f(n);
        if (descend) {
            for (size_t i = n->children.size(); i-- > 0;) {
                if (N* ch = n->children[i].get()) work.push_back(ch);
            }
            if (deep && templates && n->template_content) work.push_back(n->template_content.get());
            if (deep && n->shadow_root) work.push_back(n->shadow_root.get());
        }
        if (work.empty()) return;
        n = work.back();
        work.pop_back();
    }
}

// The slot in the shadow tree of `host` that shows its child, or null (DOM 4.2.2.3)
Node* find_assigned_slot(const Node* host, const Node* child);

// HTML 3.2.6.4: what the element itself says; <bdi> is Auto without the attribute
enum class DirAttr : uint8_t { None, Ltr, Rtl, Auto };
DirAttr dir_attr(const Node& n);
bool right_to_left(const Node* n);          // the directionality
void note_auto_direction(const Node& n);    // its style depends on the text from now on
void text_direction_changed(Node& changed); // restyles what has the direction of the text of `changed`

// First node in walk_nodes() order that satisfies `pred`, or null.
template <class N, class P>
N* find_in_tree(N* start, bool deep, P&& pred) {
    if (!start) return nullptr;
    std::vector<N*> work{start};
    while (!work.empty()) {
        N* n = work.back();
        work.pop_back();
        if (pred(n)) return n;
        if (n != start && n->next_sibling) work.push_back(n->next_sibling);
        if (!n->children.empty()) work.push_back(n->children.front().get());
        if (deep && n->template_content) work.push_back(n->template_content.get());
        if (deep && n->shadow_root) work.push_back(n->shadow_root.get());
    }
    return nullptr;
}

Node* find_title(Node* root); // the title element of the tree
std::string title_text(const Node* title); // as document.title gives it
Sandbox sandbox_of(const Node& frame);
// True without a sandbox attribute or if it has this token, e.g. "allow-scripts".
bool sandbox_allows(const Node& frame, std::string_view token);

void mark_dom_mutated(Document* doc, Node* target, bool affects_style = true, bool affects_layout = true);
// Nodes in the target came or went, or its text is another one
void mark_children_mutated(Document* doc, Node* target, bool affects_style = true);
// After set_attr() or remove_attr(), which already marked what selectors make of the change.
void mark_attr_mutated(Document* doc, Node* target, std::string_view name, bool affects_layout = true);

// Contenteditable helpers (HTML §6.6)
bool is_contenteditable(const Node* n);
bool is_text_editable_input(const Node* n);
bool is_plaintext_only_editable(const Node* n);
Node* editable_host(Node* n);

// HTML5 color/date/time form input value parsing, formatting, and stepping helpers
bool normalize_hex_color(std::string_view in, std::string& out);
int  days_in_month(int year, int month);
bool parse_iso_date(std::string_view in, int& year, int& month, int& day);
std::string format_iso_date(int year, int month, int day);
void step_iso_date(int& year, int& month, int& day, int segment, int delta);
bool parse_iso_time(std::string_view in, int& hour, int& minute);
std::string format_iso_time(int hour, int minute);
void step_iso_time(int& hour, int& minute, int segment, int delta);

} // namespace brwsr
