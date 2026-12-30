// Compact live DOM tree (Document, Element, Text, Comment)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace brwsr {

struct Image;
struct Document;

enum class NodeType : uint8_t {
    Document,
    Element,
    Text,
    Comment,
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

struct FormControlState {
    std::string value;
    bool value_dirty = false;
    bool checked_dirty = false;
    bool checked = false;
};

struct Node {
    uint32_t id = 0;
    uint32_t _child_idx = 0;
    NodeType type = NodeType::Element;
    // Interactive, custom-element & fine-grained dirty flags (bit-packed into 1 byte)
    bool hovered : 1;
    bool active : 1;
    bool focused : 1;
    bool focus_within : 1;
    bool custom_defined : 1;
    bool dirty_style_subtree : 1;
    bool connected : 1;
    // HTML5 §4.8.4.3.1: density descriptor (e.g. 2.0 for 2x srcset candidate) for intrinsic sizing
    float img_density = 1.0f;

    std::string tag;       // lowercase tag name for Element
    std::string text;      // data for Text / Comment
    std::vector<std::pair<std::string, std::string>> attrs;
    Node* parent = nullptr;
    Node* prev_sibling = nullptr;
    Node* next_sibling = nullptr;
    Document* owner_doc = nullptr;
    std::vector<std::unique_ptr<Node>> children;

    // Sub-container scroll offset (overflow: auto | scroll)
    float scroll_left = 0.0f;
    float scroll_top = 0.0f;

    // Live HTML5 form control state (allocated on demand to keep non-form Nodes slim)
    std::unique_ptr<FormControlState> _form_state;
    size_t caret_pos = 0;

    // Shadow DOM v1 & HTML <template> content (DOM Living Standard)
    Node* shadow_host = nullptr; // non-null on a ShadowRoot node (points to its host element)
    std::unique_ptr<Node> shadow_root;
    std::unique_ptr<Node> template_content;
    std::vector<std::string> shadow_css; // CSS text from shadowRoot.adoptedStyleSheets

    // Live pixel backing shared by <canvas> (2D/WebGL), <video> frames, and <iframe> snapshots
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
    } media_ui;

    Node()
        : hovered(false), active(false), focused(false), focus_within(false),
          custom_defined(false), dirty_style_subtree(false), connected(false) {}

    bool is_element() const { return type == NodeType::Element; }
    bool is_text() const { return type == NodeType::Text; }
    bool is_document() const { return type == NodeType::Document; }

    ~Node();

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

    std::string_view id_attr() const { return attr_lower("id"); }
    bool has_class(std::string_view cls) const;
    void add_class(std::string_view cls);
    void remove_class(std::string_view cls);
    bool toggle_class(std::string_view cls);

    std::string text_content() const;
    void append_text_content(std::string& out) const;
    void set_text_content(std::string_view s);

    Node* append_child(std::unique_ptr<Node> child);
    Node* insert_child_before(std::unique_ptr<Node> child, size_t pos);
    void insert_children_before(size_t pos, std::vector<std::unique_ptr<Node>>&& moved);
    std::unique_ptr<Node> remove_child(Node* child);
    void clear_children();
    void relink_children();
    void set_connected_recursive(bool val);

    Node* first_element_child() const;
    Node* next_element_sibling() const;
    Node* prev_element_sibling() const;

    // HTML5 form control helpers
    std::string get_control_value() const;
    void set_control_value(std::string_view v);
    bool is_checked() const;
    void set_checked(bool c);
    void reset_control();
    Node* selected_option() const;
    int selected_option_index() const;
    void select_option_index(int idx);
    std::string selected_option_label() const;
};

struct Document {
    // O(1) node-id & element-id indices declared before `root` so `root` tears down first
    mutable std::vector<Node*> _nid_vec;
    mutable uint64_t _dom_gen = 1;
    mutable uint64_t _nid_map_gen = 0;
    mutable uint32_t _nid_map_next_id = 0;
    mutable std::unordered_map<std::string, Node*, StringViewHash, StringViewEq> _id_map;
    mutable std::unordered_map<std::string, uint32_t, StringViewHash, StringViewEq> _id_counts;
    mutable bool _id_map_valid = false;
    mutable bool _has_iframes = false;
    bool _destroying = false;

    std::unique_ptr<Node> root;
    uint32_t next_id = 1;
    std::string title;
    bool dirty_style = true;
    bool dirty_layout = true;
    bool dirty_paint = true;
    bool stylesheets_dirty = true;
    bool resources_dirty = true;
    bool has_subtree_dirty_style = false;
    Node* focused_node = nullptr;
    std::function<void(Node*)> on_node_destroyed;
    std::unordered_set<std::string> defined_custom_elements;
    std::vector<std::string> adopted_css; // CSS text from document.adoptedStyleSheets
    std::string url_hash;                 // URL fragment (without leading '#') for :target

    Document();
    ~Document();

    void register_node(Node* n) const;
    void unregister_node(Node* n) const;

    void set_focused(Node* node);

    void define_custom_element(std::string_view tag);

    std::unique_ptr<Node> create_element(std::string_view tag);
    std::unique_ptr<Node> create_text(std::string_view text);
    std::unique_ptr<Node> create_comment(std::string_view text);

    Node* document_element() const;
    Node* head() const;
    Node* body() const;
    Node* get_element_by_id(std::string_view id) const;
    bool is_unique_id(std::string_view id) const;
    std::vector<Node*> get_elements_by_tag(std::string_view tag) const;
    std::vector<Node*> get_elements_by_class(std::string_view cls) const;
    Node* find_by_node_id(uint32_t nid) const;

    void mark_dirty();
    void mark_style_dirty(Node* subtree = nullptr, bool mark_layout = true);
    void mark_paint_dirty();
    void mark_stylesheets_dirty();
    void mark_resources_dirty();
    bool needs_style_recompute() const { return dirty_style || has_subtree_dirty_style; }

    // Internal incremental #id index maintenance hooks
    void _on_id_changed(Node* n, std::string_view old_id, std::string_view new_id) const;
    void _on_subtree_attached(Node* subtree) const;
    void _on_subtree_detached(Node* subtree) const;
    void _invalidate_id_map() const;
};

void mark_dom_mutated(Document* doc, Node* target, bool affects_style = true, bool affects_layout = true);

} // namespace brwsr
