// Compact live DOM tree implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/dom.h"
#include "core/str.h"

#include <unordered_map>

namespace brwsr {

namespace {
uint64_t g_dom_gen = 1;
}

Node::~Node() {
    if (owner_doc && id != 0) owner_doc->unregister_node(this);
}

std::string_view Node::attr(std::string_view name) const {
    for (const auto& kv : attrs)
        if (ascii_ieq(kv.first, name)) return kv.second;
    return {};
}

bool Node::has_attr(std::string_view name) const {
    for (const auto& kv : attrs)
        if (ascii_ieq(kv.first, name)) return true;
    return false;
}

void Node::set_attr(std::string_view name, std::string_view value) {
    std::string key = ascii_lower(name);
    if (key == "id") ++g_dom_gen;
    for (auto& kv : attrs) {
        if (kv.first == key) {
            kv.second = std::string(value);
            return;
        }
    }
    attrs.emplace_back(std::move(key), std::string(value));
}

void Node::remove_attr(std::string_view name) {
    if (ascii_ieq(name, "id")) ++g_dom_gen;
    for (auto it = attrs.begin(); it != attrs.end(); ++it) {
        if (ascii_ieq(it->first, name)) {
            attrs.erase(it);
            return;
        }
    }
}

bool Node::has_class(std::string_view cls) const {
    if (cls.empty()) return false;
    const std::string_view ca = attr("class");
    const size_t n = ca.size();
    const size_t clen = cls.size();
    size_t i = 0;
    while (i < n) {
        while (i < n && is_ascii_space(ca[i])) ++i;
        size_t start = i;
        while (i < n && !is_ascii_space(ca[i])) ++i;
        if (i - start == clen && ca.substr(start, clen) == cls) return true;
    }
    return false;
}

void Node::add_class(std::string_view cls) {
    if (cls.empty() || has_class(cls)) return;
    std::string cur(attr("class"));
    if (!cur.empty()) cur.push_back(' ');
    cur.append(cls);
    set_attr("class", cur);
}

void Node::remove_class(std::string_view cls) {
    auto list = split_ws(attr("class"));
    std::string out;
    for (auto tok : list) {
        if (tok == cls) continue;
        if (!out.empty()) out.push_back(' ');
        out.append(tok);
    }
    set_attr("class", out);
}

bool Node::toggle_class(std::string_view cls) {
    if (has_class(cls)) {
        remove_class(cls);
        return false;
    }
    add_class(cls);
    return true;
}

void Node::append_text_content(std::string& out) const {
    if (type == NodeType::Text) {
        out.append(text);
        return;
    }
    for (const auto& ch : children) ch->append_text_content(out);
}

std::string Node::text_content() const {
    if (type == NodeType::Text) return text;
    std::string out;
    append_text_content(out);
    return out;
}

void Node::set_text_content(std::string_view s) {
    if (type == NodeType::Text) {
        text = std::string(s);
        return;
    }
    ++g_dom_gen;
    children.clear();
    if (!s.empty()) {
        auto t = std::make_unique<Node>();
        t->type = NodeType::Text;
        t->text = std::string(s);
        t->parent = this;
        t->prev_sibling = nullptr;
        t->next_sibling = nullptr;
        children.push_back(std::move(t));
    }
}

void Node::relink_children() {
    Node* prev = nullptr;
    for (auto& ch : children) {
        ch->parent = this;
        ch->prev_sibling = prev;
        ch->next_sibling = nullptr;
        if (prev) prev->next_sibling = ch.get();
        prev = ch.get();
    }
}

Node* Node::append_child(std::unique_ptr<Node> child) {
    if (!child) return nullptr;
    ++g_dom_gen;
    child->parent = this;
    Node* raw = child.get();
    Node* prev = children.empty() ? nullptr : children.back().get();
    raw->prev_sibling = prev;
    raw->next_sibling = nullptr;
    if (prev) prev->next_sibling = raw;
    children.push_back(std::move(child));
    return raw;
}

std::unique_ptr<Node> Node::remove_child(Node* child) {
    for (auto it = children.begin(); it != children.end(); ++it) {
        if (it->get() == child) {
            ++g_dom_gen;
            auto owned = std::move(*it);
            if (owned->prev_sibling) owned->prev_sibling->next_sibling = owned->next_sibling;
            if (owned->next_sibling) owned->next_sibling->prev_sibling = owned->prev_sibling;
            owned->prev_sibling = nullptr;
            owned->next_sibling = nullptr;
            owned->parent = nullptr;
            children.erase(it);
            return owned;
        }
    }
    return nullptr;
}

void Node::clear_children() {
    ++g_dom_gen;
    for (auto& ch : children) {
        ch->parent = nullptr;
        ch->prev_sibling = nullptr;
        ch->next_sibling = nullptr;
    }
    children.clear();
}

Node* Node::first_element_child() const {
    for (const auto& ch : children)
        if (ch->is_element()) return ch.get();
    return nullptr;
}

Node* Node::next_element_sibling() const {
    for (Node* n = next_sibling; n; n = n->next_sibling)
        if (n->is_element()) return n;
    return nullptr;
}

Node* Node::prev_element_sibling() const {
    for (Node* n = prev_sibling; n; n = n->prev_sibling)
        if (n->is_element()) return n;
    return nullptr;
}

namespace {
void collect_select_options(const Node* n, std::vector<Node*>& out) {
    if (!n) return;
    for (const auto& ch : n->children) {
        if (!ch->is_element()) continue;
        if (ch->tag == "option") out.push_back(ch.get());
        else if (ch->tag == "optgroup") collect_select_options(ch.get(), out);
    }
}
} // namespace

Node* Node::selected_option() const {
    if (!is_element() || tag != "select") return nullptr;
    std::vector<Node*> opts;
    collect_select_options(this, opts);
    if (opts.empty()) return nullptr;
    for (Node* o : opts) {
        if (o->has_attr("selected")) return o;
    }
    return opts[0];
}

int Node::selected_option_index() const {
    if (!is_element() || tag != "select") return -1;
    std::vector<Node*> opts;
    collect_select_options(this, opts);
    if (opts.empty()) return -1;
    for (size_t i = 0; i < opts.size(); ++i) {
        if (opts[i]->has_attr("selected")) return static_cast<int>(i);
    }
    return 0;
}

void Node::select_option_index(int idx) {
    if (!is_element() || tag != "select") return;
    std::vector<Node*> opts;
    collect_select_options(this, opts);
    if (opts.empty()) return;
    if (idx < 0) idx = 0;
    if (idx >= static_cast<int>(opts.size())) idx = static_cast<int>(opts.size()) - 1;
    for (size_t i = 0; i < opts.size(); ++i) {
        if (static_cast<int>(i) == idx) opts[i]->set_attr("selected", "");
        else opts[i]->remove_attr("selected");
    }
}

std::string Node::selected_option_label() const {
    Node* opt = selected_option();
    if (!opt) return {};
    std::string label = opt->text_content();
    if (label.empty()) label = std::string(opt->attr("label"));
    if (label.empty()) label = std::string(opt->attr("value"));
    return std::string(trim_view(label));
}

std::string Node::get_control_value() const {
    if (!is_element()) return {};
    if (tag == "select") {
        Node* opt = selected_option();
        if (!opt) return {};
        if (opt->has_attr("value")) return std::string(opt->attr("value"));
        return std::string(trim_view(opt->text_content()));
    }
    if (value_dirty) return control_value;
    if (tag == "textarea") return text_content();
    return std::string(attr("value"));
}

void Node::set_control_value(std::string_view v) {
    if (!is_element()) return;
    if (tag == "select") {
        std::vector<Node*> opts;
        collect_select_options(this, opts);
        for (size_t i = 0; i < opts.size(); ++i) {
            std::string ov = opts[i]->has_attr("value")
                ? std::string(opts[i]->attr("value"))
                : std::string(trim_view(opts[i]->text_content()));
            if (ov == v) {
                select_option_index(static_cast<int>(i));
                return;
            }
        }
        return;
    }
    control_value.assign(v.data(), v.size());
    value_dirty = true;
    if (caret_pos > control_value.size()) caret_pos = control_value.size();
}

bool Node::is_checked() const {
    if (checked_dirty) return control_checked;
    return has_attr("checked");
}

void Node::set_checked(bool c) {
    control_checked = c;
    checked_dirty = true;
}

void Node::reset_control() {
    value_dirty = false;
    control_value.clear();
    checked_dirty = false;
    control_checked = false;
    caret_pos = 0;
}

Document::Document() {
    root = std::make_unique<Node>();
    root->id = next_id++;
    root->type = NodeType::Document;
    register_node(root.get());
}

Document::~Document() {
    root.reset();
    for (auto& kv : _nid_map) {
        if (kv.second && kv.second->owner_doc == this) kv.second->owner_doc = nullptr;
    }
    _nid_map.clear();
}

void Document::register_node(Node* n) const {
    if (!n || n->id == 0) return;
    if (n->owner_doc && n->owner_doc != this) n->owner_doc->unregister_node(n);
    n->owner_doc = const_cast<Document*>(this);
    _nid_map[n->id] = n;
    if (n->iframe_doc || (n->is_element() && n->tag == "iframe")) _has_iframes = true;
}

void Document::unregister_node(Node* n) const {
    if (!n || n->id == 0) return;
    if (focused_node == n) const_cast<Document*>(this)->focused_node = nullptr;
    if (on_node_destroyed) on_node_destroyed(n);
    auto it = _nid_map.find(n->id);
    if (it != _nid_map.end() && it->second == n) _nid_map.erase(it);
}

void Document::mark_dirty() {
    dirty_style = dirty_layout = dirty_paint = true;
}

void Document::set_focused(Node* node) {
    if (node == focused_node) return;
    if (focused_node) {
        focused_node->focused = false;
        for (Node* p = focused_node; p; p = p->parent) p->focus_within = false;
    }
    focused_node = node;
    if (focused_node) {
        focused_node->focused = true;
        for (Node* p = focused_node; p; p = p->parent) p->focus_within = true;
    }
    dirty_style = true;
    dirty_paint = true;
}

void Document::define_custom_element(std::string_view tag) {
    std::string low = ascii_lower(tag);
    if (low.empty()) return;
    if (!defined_custom_elements.insert(low).second) return;
    bool changed = false;
    std::function<void(Node*)> walk = [&](Node* n) {
        if (!n) return;
        if (n->is_element() && n->tag == low && !n->custom_defined) {
            n->custom_defined = true;
            changed = true;
        }
        if (n->shadow_root) walk(n->shadow_root.get());
        if (n->template_content) walk(n->template_content.get());
        for (const auto& ch : n->children) walk(ch.get());
    };
    walk(root.get());
    if (changed) mark_dirty();
}

std::unique_ptr<Node> Document::create_element(std::string_view tag) {
    auto n = std::make_unique<Node>();
    n->id = next_id++;
    n->type = NodeType::Element;
    n->tag = ascii_lower(tag);
    if (defined_custom_elements.count(n->tag)) n->custom_defined = true;
    register_node(n.get());
    return n;
}

std::unique_ptr<Node> Document::create_text(std::string_view text) {
    auto n = std::make_unique<Node>();
    n->id = next_id++;
    n->type = NodeType::Text;
    n->text = std::string(text);
    register_node(n.get());
    return n;
}

std::unique_ptr<Node> Document::create_comment(std::string_view text) {
    auto n = std::make_unique<Node>();
    n->id = next_id++;
    n->type = NodeType::Comment;
    n->text = std::string(text);
    register_node(n.get());
    return n;
}

Node* Document::document_element() const {
    for (const auto& ch : root->children)
        if (ch->is_element() && ch->tag == "html") return ch.get();
    return root->first_element_child();
}

Node* Document::head() const {
    Node* html = document_element();
    if (!html) return nullptr;
    for (const auto& ch : html->children)
        if (ch->is_element() && ch->tag == "head") return ch.get();
    return nullptr;
}

Node* Document::body() const {
    Node* html = document_element();
    if (!html) return nullptr;
    for (const auto& ch : html->children)
        if (ch->is_element() && ch->tag == "body") return ch.get();
    return html;
}

namespace {

Node* find_id_rec(Node* n, std::string_view id) {
    if (n->is_element() && n->id_attr() == id) return n;
    for (const auto& ch : n->children)
        if (Node* f = find_id_rec(ch.get(), id)) return f;
    return nullptr;
}

void index_nid_rec(Node* n, const Document* doc) {
    if (!n) return;
    if (n->id != 0) doc->register_node(n);
    if (n->shadow_root) index_nid_rec(n->shadow_root.get(), doc);
    if (n->template_content) index_nid_rec(n->template_content.get(), doc);
    for (const auto& ch : n->children) index_nid_rec(ch.get(), doc);
}

Node* find_in_iframes_rec(Node* n, uint32_t nid) {
    if (!n) return nullptr;
    if (n->iframe_doc) {
        if (Node* hit = n->iframe_doc->find_by_node_id(nid)) return hit;
    }
    if (n->shadow_root) {
        if (Node* hit = find_in_iframes_rec(n->shadow_root.get(), nid)) return hit;
    }
    for (const auto& ch : n->children) {
        if (Node* hit = find_in_iframes_rec(ch.get(), nid)) return hit;
    }
    return nullptr;
}

void find_tag_rec(Node* n, std::string_view tag, std::vector<Node*>& out) {
    if (n->is_element() && (tag == "*" || n->tag == tag)) out.push_back(n);
    for (const auto& ch : n->children) find_tag_rec(ch.get(), tag, out);
}

void find_cls_rec(Node* n, std::string_view cls, std::vector<Node*>& out) {
    if (n->is_element() && n->has_class(cls)) out.push_back(n);
    for (const auto& ch : n->children) find_cls_rec(ch.get(), cls, out);
}

} // namespace

void index_id_rec(Node* n, std::unordered_map<std::string, Node*>& out) {
    if (!n) return;
    if (n->is_element()) {
        std::string_view id = n->id_attr();
        if (!id.empty()) {
            std::string key(id);
            if (out.find(key) == out.end()) out.emplace(std::move(key), n);
        }
    }
    for (const auto& ch : n->children) index_id_rec(ch.get(), out);
}

Node* Document::get_element_by_id(std::string_view id) const {
    if (!root || id.empty()) return nullptr;
    if (_id_map_gen != g_dom_gen) {
        _id_map.clear();
        index_id_rec(root.get(), _id_map);
        _id_map_gen = g_dom_gen;
    }
    auto it = _id_map.find(std::string(id));
    return (it != _id_map.end()) ? it->second : nullptr;
}

Node* Document::find_by_node_id(uint32_t nid) const {
    if (!root || nid == 0) return nullptr;
    auto it = _nid_map.find(nid);
    if (it != _nid_map.end() && it->second && it->second->id == nid) return it->second;

    if (_nid_map_gen != g_dom_gen || _nid_map_next_id != next_id) {
        index_nid_rec(root.get(), this);
        _nid_map_gen = g_dom_gen;
        _nid_map_next_id = next_id;
        it = _nid_map.find(nid);
        if (it != _nid_map.end() && it->second && it->second->id == nid) return it->second;
    }
    return _has_iframes ? find_in_iframes_rec(root.get(), nid) : nullptr;
}

std::vector<Node*> Document::get_elements_by_tag(std::string_view tag) const {
    std::vector<Node*> out;
    if (root) find_tag_rec(root.get(), ascii_lower(tag), out);
    return out;
}

std::vector<Node*> Document::get_elements_by_class(std::string_view cls) const {
    std::vector<Node*> out;
    if (root) find_cls_rec(root.get(), cls, out);
    return out;
}

} // namespace brwsr
