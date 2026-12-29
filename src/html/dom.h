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

enum class NodeType : uint8_t {
    Document,
    Element,
    Text,
    Comment,
};

struct Node {
    uint32_t id = 0;
    NodeType type = NodeType::Element;
    std::string tag;       // lowercase tag name for Element
    std::string text;      // data for Text / Comment
    std::vector<std::pair<std::string, std::string>> attrs;
    Node* parent = nullptr;
    std::vector<std::unique_ptr<Node>> children;

    // Interactive & custom-element state flags
    bool hovered = false;
    bool active = false;
    bool focused = false;
    bool custom_defined = false;

    // Shadow DOM v1 & HTML <template> content (DOM Living Standard)
    Node* shadow_host = nullptr; // non-null on a ShadowRoot node (points to its host element)
    std::unique_ptr<Node> shadow_root;
    std::unique_ptr<Node> template_content;
    std::vector<std::string> shadow_css; // CSS text from shadowRoot.adoptedStyleSheets

    bool is_element() const { return type == NodeType::Element; }
    bool is_text() const { return type == NodeType::Text; }
    bool is_document() const { return type == NodeType::Document; }

    std::string_view attr(std::string_view name) const;
    bool has_attr(std::string_view name) const;
    void set_attr(std::string_view name, std::string_view value);
    void remove_attr(std::string_view name);

    std::string_view id_attr() const { return attr("id"); }
    bool has_class(std::string_view cls) const;
    void add_class(std::string_view cls);
    void remove_class(std::string_view cls);
    bool toggle_class(std::string_view cls);

    std::string text_content() const;
    void set_text_content(std::string_view s);

    Node* append_child(std::unique_ptr<Node> child);
    std::unique_ptr<Node> remove_child(Node* child);
    void clear_children();

    Node* first_element_child() const;
    Node* next_element_sibling() const;
    Node* prev_element_sibling() const;
};

struct Document {
    std::unique_ptr<Node> root;
    uint32_t next_id = 1;
    std::string title;
    bool dirty_style = true;
    bool dirty_layout = true;
    bool dirty_paint = true;
    std::unordered_set<std::string> defined_custom_elements;

    Document();

    void define_custom_element(std::string_view tag);

    std::unique_ptr<Node> create_element(std::string_view tag);
    std::unique_ptr<Node> create_text(std::string_view text);
    std::unique_ptr<Node> create_comment(std::string_view text);

    Node* document_element() const;
    Node* head() const;
    Node* body() const;
    Node* get_element_by_id(std::string_view id) const;
    std::vector<Node*> get_elements_by_tag(std::string_view tag) const;
    std::vector<Node*> get_elements_by_class(std::string_view cls) const;
    Node* find_by_node_id(uint32_t nid) const;

    void mark_dirty() { dirty_style = dirty_layout = dirty_paint = true; }
};

} // namespace brwsr
