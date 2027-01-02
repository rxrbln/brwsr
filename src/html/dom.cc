// Compact live DOM tree implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/dom.h"
#include "core/str.h"
#include "core/text.h"
#include "css/invalidation.h"
#include "html/form_values.h"
#include "unicode/bidi.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace brwsr {

namespace {

bool is_all_lower_ascii(std::string_view s) {
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') return false;
    }
    return true;
}

bool is_stylesheet_node(const Node* n) {
    return n && n->is_element() && (n->tag == "style" || n->tag == "link");
}

// Null while changes of this node need no marking of their own.
SelectorDeps* style_deps(const Node* n) {
    return n->connected && n->owner_doc && !n->owner_doc->dirty_style ? n->owner_doc->selector_deps.get() : nullptr;
}

void set_state(Node* n, StyleState state, bool on) {
    bool old = false;
    switch (state) {
    case StyleState::Hover:       old = n->hovered; n->hovered = on; break;
    case StyleState::Active:      old = n->active; n->active = on; break;
    case StyleState::Focus:       old = n->focused; n->focused = on; break;
    case StyleState::FocusWithin: old = n->focus_within; n->focus_within = on; break;
    case StyleState::TopLayer:    old = n->top_layer; n->top_layer = on; break;
    case StyleState::Defined:     old = n->custom_defined; n->custom_defined = on; break;
    case StyleState::Fullscreen:  old = n->fullscreen; n->fullscreen = on; break;
    case StyleState::Picture:     old = n->img_failed; n->img_failed = on; break;
    default: return;
    }
    if (old == on) return;
    if (auto* deps = style_deps(n)) deps->state_changed(*n, state);
}

bool is_resource_node(const Node* n) {
    if (!n || !n->is_element()) return false;
    const std::string& t = n->tag;
    return t == "img" || t == "use" || t == "image" || t == "feimage" || t == "picture" || t == "source" || t == "video" || t == "audio" || t == "iframe";
}

// HTML 4.8.4.3: an <img> loads when it gets a source, in the document or not
void note_image(Node* n) {
    if (n->owner_doc) n->owner_doc->image_changes.emplace_back(n);
}

void image_source_changed(Node* n) {
    if (n->tag != "img") return;
    ++n->img_version;
    n->img_settled = false;
    n->img_announced = 0;
    note_image(n);
}

// A <picture> has other sources now
void note_picture(const Node* picture) {
    if (!picture || picture->tag != "picture") return;
    for (const auto& ch : picture->children) if (ch->tag == "img") image_source_changed(ch.get());
}

// The collection of resources finds those in the document
void note_loose_image(Node* n) {
    if (n->tag == "img" && !n->connected && !n->attrs.empty()) note_image(n);
}

// Another address of an <img>: its picture is not known to fail
void picture_changed(Node* n, bool lacked, std::string_view key) {
    n->img_failed = false;
    if (ascii_ieq(key, "src") || ascii_ieq(key, "srcset")) image_source_changed(n);
    if (n->lacks_picture() == lacked) return;
    if (auto* deps = style_deps(n)) deps->state_changed(*n, StyleState::Picture);
}

constexpr std::string_view kPictureAttrs[] = {"src", "srcset", "data-src", "data-srcset"};

// HTML 4.8.4.3.5: another CORS mode asks for the picture again
void cors_changed(Node* n, ImageCors before) {
    if (image_cors_of(*n) == before) return;
    n->img_failed = false;
    image_source_changed(n);
    if (n->owner_doc && n->connected) n->owner_doc->resources_dirty = true;
}

bool is_picture_attr(std::string_view key) {
    return std::any_of(std::begin(kPictureAttrs), std::end(kPictureAttrs), [&](std::string_view a) { return ascii_ieq(a, key); });
}

} // namespace

ImageCors image_cors_of(const Node& img) {
    if (img.tag != "img" && img.tag != "a-img" && img.tag != "image" && img.tag != "feimage") return ImageCors::None;
    const std::string* value = img.find_attr_lower("crossorigin");
    return !value ? ImageCors::None : ascii_ieq(trim_view(*value), "use-credentials") ? ImageCors::Credentials : ImageCors::Anonymous;
}

bool Node::lacks_picture() const {
    if (tag != "img") return false;
    if (img_failed) return true;
    for (std::string_view name : kPictureAttrs) if (!trim_view(attr(name)).empty()) return false;
    return !(parent && parent->is_element() && parent->tag == "picture");
}

NodeRef::NodeRef(const Node* n) {
    if (!n || !n->owner_doc) return;
    _table = n->owner_doc->_table;
    _id = n->id;
}

void ChildList::renumber(size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) {
        if (_v[i]) _v[i]->_child_slot = static_cast<uint32_t>(i);
    }
}

void ChildList::push_back(Ptr n) {
    // Reuse the front gap instead of growing, so append/remove-first queues stay bounded
    if (_v.size() == _v.capacity() && _head > size()) {
        _v.erase(_v.begin(), _v.begin() + static_cast<ptrdiff_t>(_head));
        _head = 0;
        renumber(0, _v.size());
    }
    if (n) n->_child_slot = static_cast<uint32_t>(_v.size());
    _v.push_back(std::move(n));
}

ChildList::Ptr* ChildList::insert(Ptr* pos, Ptr n) {
    const size_t at = static_cast<size_t>(pos - begin());
    if (at >= size()) {
        push_back(std::move(n));
        return end() - 1;
    }
    if (at < size() / 2) {
        if (_head == 0) {
            const size_t gap = size() / 2 + 4;
            std::vector<Ptr> grown(gap + _v.size());
            std::move(_v.begin(), _v.end(), grown.begin() + static_cast<ptrdiff_t>(gap));
            _v = std::move(grown);
            _head = gap;
            renumber(_head, _v.size());
        }
        std::move(begin(), begin() + at, begin() - 1);
        --_head;
        (*this)[at] = std::move(n);
        renumber(_head, _head + at + 1);
    } else {
        _v.insert(_v.begin() + static_cast<ptrdiff_t>(_head + at), std::move(n));
        renumber(_head + at, _v.size());
    }
    return begin() + at;
}

void ChildList::insert(size_t pos, std::vector<Ptr>&& nodes) {
    if (nodes.size() == 1) {
        insert(begin() + pos, std::move(nodes.front()));
        return;
    }
    const size_t at = _head + pos;
    _v.insert(_v.begin() + static_cast<ptrdiff_t>(at), std::make_move_iterator(nodes.begin()),
              std::make_move_iterator(nodes.end()));
    renumber(at, _v.size());
}

ChildList::Ptr* ChildList::erase(Ptr* pos) {
    const size_t at = static_cast<size_t>(pos - begin());
    if (at < size() / 2) {
        std::move_backward(begin(), begin() + at, begin() + at + 1);
        (*this)[0].reset();
        ++_head;
        renumber(_head, _head + at);
    } else {
        _v.erase(_v.begin() + static_cast<ptrdiff_t>(_head + at));
        renumber(_head + at, _v.size());
    }
    if (empty()) clear();
    return begin() + at;
}

std::vector<ChildList::Ptr> ChildList::take_all() {
    if (_head) _v.erase(_v.begin(), _v.begin() + static_cast<ptrdiff_t>(_head));
    _head = 0;
    return std::exchange(_v, {});
}

size_t ChildList::index_of(const Node* child) const {
    if (child && child->_child_slot >= _head && child->_child_slot < _v.size() &&
        _v[child->_child_slot].get() == child) {
        return child->_child_slot - _head;
    }
    size_t i = 0;
    while (i < size() && (*this)[i].get() != child) ++i;
    return i;
}

namespace {
void adopt_inserted(Node* parent, Node* child) {
    Document* doc = parent->owner_doc;
    if (!doc || child->owner_doc == doc) return;
    doc->adopt(child);
}
} // namespace

Node::~Node() {
    if (owner_doc) owner_doc->release(this);
    if (children.empty() && !shadow_root && !template_content) return;
    // Destroy descendants from a list, so tree depth never turns into stack depth.
    std::vector<std::unique_ptr<Node>> work;
    auto take = [&work](Node& n) {
        for (auto& ch : n.children) {
            if (!ch) continue;
            ch->parent = ch->prev_sibling = ch->next_sibling = nullptr;
            work.push_back(std::move(ch));
        }
        n.children.clear();
        if (n.template_content) {
            n.template_content->parent = n.template_content->prev_sibling = n.template_content->next_sibling = nullptr;
            work.push_back(std::move(n.template_content));
        }
        if (n.shadow_root) {
            n.shadow_root->shadow_host = nullptr;
            n.shadow_root->parent = n.shadow_root->prev_sibling = n.shadow_root->next_sibling = nullptr;
            work.push_back(std::move(n.shadow_root));
        }
    };
    take(*this);
    while (!work.empty()) {
        std::unique_ptr<Node> n = std::move(work.back());
        work.pop_back();
        take(*n);
    }
}

const std::string* Node::find_attr(std::string_view name) const {
    for (const auto& kv : attrs)
        if (ascii_ieq(kv.first, name)) return &kv.second;
    return nullptr;
}

const std::string* Node::find_attr_lower(std::string_view lower_name) const {
    for (const auto& kv : attrs)
        if (kv.first == lower_name) return &kv.second;
    return nullptr;
}

std::string_view Node::attr(std::string_view name) const {
    if (const std::string* v = find_attr(name)) return *v;
    return {};
}

bool Node::has_attr(std::string_view name) const {
    return find_attr(name) != nullptr;
}

void Node::append_attr_initial(std::string_view name, std::string_view value) {
    char stack_buf[64];
    std::string heap_buf;
    std::string_view key = name;
    if (!is_all_lower_ascii(name)) {
        if (name.size() <= sizeof(stack_buf)) {
            for (size_t i = 0; i < name.size(); ++i) stack_buf[i] = ascii_lower_char(name[i]);
            key = std::string_view(stack_buf, name.size());
        } else {
            heap_buf = ascii_lower(name);
            key = heap_buf;
        }
    }
    style_bits = 0;
    for (auto& kv : attrs) {
        if (kv.first == key) {
            kv.second.assign(value.data(), value.size());
            return;
        }
    }
    attrs.emplace_back(std::string(key), std::string(value));
}

// WHATWG MIME Sniffing Standard §4.3: JavaScript MIME type essence matching
bool is_js_mime_type(std::string_view type) {
    std::string_view trimmed = trim_view(type);
    if (trimmed.empty()) return true;
    size_t semi = trimmed.find(';');
    std::string_view essence = trim_view(semi == std::string_view::npos ? trimmed : trimmed.substr(0, semi));
    if (essence.empty()) return false;
    static constexpr std::string_view kJsMimes[] = {
        "application/ecmascript",
        "application/javascript",
        "application/x-ecmascript",
        "application/x-javascript",
        "text/ecmascript",
        "text/javascript",
        "text/javascript1.0",
        "text/javascript1.1",
        "text/javascript1.2",
        "text/javascript1.3",
        "text/javascript1.4",
        "text/javascript1.5",
        "text/jscript",
        "text/livescript",
        "text/x-ecmascript",
        "text/x-javascript",
    };
    for (auto m : kJsMimes) {
        if (ascii_ieq(essence, m)) return true;
    }
    return false;
}

// Unknown ones follow from the place; an integration point holds HTML again. Kept, so that a deep tree is walked once.
Node::Ns namespace_of(const Node* n) {
    std::vector<const Node*> path;
    const Node* p = n;
    for (; p && p->ns == Node::Ns::Unknown; p = p->parent) path.push_back(p);
    Node::Ns ns = p ? p->ns : Node::Ns::Html;
    const Node* up = p;
    for (auto it = path.rbegin(); it != path.rend(); up = *it++) {
        if (!(*it)->is_element()) continue;
        if (up && (ascii_ieq(up->tag, "foreignObject") || up->tag == "annotation-xml")) ns = Node::Ns::Html;
        if ((*it)->tag == "svg") ns = Node::Ns::Svg;
        else if ((*it)->tag == "math") ns = Node::Ns::MathMl;
        if ((*it)->connected || ns != Node::Ns::Html) (*it)->ns = ns;
    }
    return ns;
}

static bool has_form_owner(const Node& n) {
    return n.tag == "input" || n.tag == "button" || n.tag == "select" || n.tag == "textarea" || n.tag == "fieldset" ||
           n.tag == "output" || n.tag == "object" || n.tag == "img" || n.is_custom_control();
}

Node* form_owner(const Node* control) {
    const Node* top = control;
    while (top->parent) top = top->parent;
    if (const std::string* id = control->find_attr_lower("form"); id && control->tag != "img" && has_form_owner(*control) && !id->empty()) {
        Node* named = find_in_tree(const_cast<Node*>(top), false, [&](const Node* n) { return n->is_element() && n->id_attr() == *id; });
        return named && named->tag == "form" ? named : nullptr;
    }
    for (Node* p = control->parent; p; p = p->parent)
        if (p->is_element() && p->tag == "form") return p;
    if (!control->form_mark) return nullptr;
    return find_in_tree(const_cast<Node*>(top), false, [&](const Node* n) { return n->form_mark == control->form_mark && n->tag == "form"; });
}

std::vector<Node*> form_controls(const Node* form) {
    const Node* top = form;
    while (top->parent) top = top->parent;
    const std::string_view id = form->id_attr();
    const bool named = !id.empty() && find_in_tree(top, false, [&](const Node* n) { return n->is_element() && n->id_attr() == id; }) == form;
    std::vector<Node*> out;
    // The open <form> elements around a node are those on its path
    std::vector<std::pair<Node*, const Node*>> work{{const_cast<Node*>(top), nullptr}};
    while (!work.empty()) {
        auto [n, around] = work.back();
        work.pop_back();
        if (n->is_element() && has_form_owner(*n)) {
            const std::string* wanted = n->tag == "img" ? nullptr : n->find_attr_lower("form");
            if (wanted && !wanted->empty() ? named && *wanted == id : around ? around == form : n->form_mark && n->form_mark == form->form_mark) out.push_back(n);
        }
        if (n->tag == "form" && n->is_element()) around = n;
        for (size_t i = n->children.size(); i-- > 0;) work.push_back({n->children[i].get(), around});
    }
    return out;
}

void associate_form(Node& control, Node& form) {
    static std::atomic<uint32_t> last{0};
    while (!form.form_mark) form.form_mark = ++last;
    control.form_mark = form.form_mark;
}

static void leave_page_objects(Node* n) {
    n->in_page_objects = false;
    if (n->owner_doc) n->owner_doc->left_page.push_back(n->id);
}

static void note_script(Node* n) {
    if (n->tag != "script" || n->script_started || !n->connected || !n->owner_doc) return;
    const bool has_src = n->has_attr("src"), is_module = ascii_ieq(trim_view(n->attr("type")), "module");
    if (!is_module && !is_js_mime_type(n->attr("type"))) return; // may still get a type
    if (!has_src && n->text_content().empty()) return;
    n->script_started = true; // nor does a clone of it run
    if (is_module || !n->has_attr("nomodule")) n->owner_doc->inserted_scripts.push_back({NodeRef(n), is_module, has_src, std::string(n->attr("src")), n->force_async || n->has_attr("async")});
}

static bool is_policy(const Node& n) {
    return n.tag == "meta" && n.owner_doc && n.parent && n.parent->tag == "head" &&
           ascii_ieq(n.attr("http-equiv"), "content-security-policy") && !n.attr("content").empty();
}

// CSP 3, 3.3: a <meta> does not apply to what came before it, until that gets another address or text
static void meet_policies(Node& n) {
    if (n.owner_doc && (n.tag == "script" || n.tag == "style" || n.tag == "link")) n.meta_policies = n.owner_doc->policy_count;
}

static bool names_source(std::string_view attr) {
    return attr == "src" || attr == "href" || attr == "rel" || attr == "type" || attr == "crossorigin" || attr == "disabled";
}

static void selected_attr_changed(Node& option, bool on);

static bool is_media(const Node* n) { return n && (n->tag == "audio" || n->tag == "video"); }

namespace {
// Takes an element out of named_members and brings it back with its new names
struct Renaming {
    Node* n;
    Renaming(Node& node, bool named) : n(named && node.connected && node.owner_doc ? &node : nullptr) { if (n) n->owner_doc->note_named(*n, false); }
    ~Renaming() { if (n) n->owner_doc->note_named(*n, true); }
    Renaming(const Renaming&) = delete;
    Renaming& operator=(const Renaming&) = delete;
};
} // namespace

void Node::set_attr(std::string_view name, std::string_view value) {
    char stack_buf[64];
    std::string lower_buf;
    std::string_view key = name;
    if (!is_all_lower_ascii(name)) {
        if (name.size() <= sizeof(stack_buf)) {
            for (size_t i = 0; i < name.size(); ++i) stack_buf[i] = ascii_lower_char(name[i]);
            key = std::string_view(stack_buf, name.size());
        } else {
            lower_buf = ascii_lower(name);
            key = lower_buf;
        }
    }
    if (tag == "input" && key == "type" && !has_text_selection(input_type(*this))) selection_anchor = caret = 0;
    const Renaming renaming(*this, key == "id" || key == "name");
    const bool is_id = (key == "id"), is_type = tag == "input" && key == "type";
    const InputType old_type = is_type ? input_type(*this) : InputType::Text;
    if (owner_doc && connected && (is_id || key == "name" || key == "form" || (key == "type" && tag == "input"))) ++owner_doc->_names_gen;
    if (owner_doc && tag == "base") owner_doc->_base_known = false;
    const bool is_iframe_src = is_element() && tag == "iframe" && (key == "src" || key == "srcdoc");
    if (is_iframe_src) {
        ++iframe_nav_gen;
        if (owner_doc) {
            owner_doc->_has_iframes = true;
            if (connected) owner_doc->resources_dirty = true;
            if (connected && key == "src") owner_doc->note_blob_frame(*this, value);
        }
    }
    if (owner_doc && connected) {
        if (is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
        if (key == "src" || key == "srcdoc" || key == "srcset" || key == "poster" || ((tag == "use" || tag == "image" || tag == "feimage") && (key == "href" || key == "xlink:href")) ||
            (key == "style" && (value.find("url(") != std::string_view::npos ||
                                value.find("URL(") != std::string_view::npos))) {
            owner_doc->resources_dirty = true;
        }
    }
    if (owner_doc && (key == "preload" || key == "src") && is_media(this)) (key == "src" ? owner_doc->media_sources : owner_doc->inserted_media).emplace_back(this); // it may load now
    if (owner_doc && tag == "track" && (key == "src" || key == "default") && parent) owner_doc->track_changes.emplace_back(this);
    style_bits = 0;
    if (key == "style") style_is_plain = false;
    if (key.starts_with("on") && owner_doc && tag != "script") owner_doc->script_places.erase(id); // that was of another text
    const bool is_picture = tag == "img" && is_picture_attr(key), lacked = is_picture && lacks_picture();
    const bool is_cors = key == "crossorigin";
    const ImageCors cors = is_cors ? image_cors_of(*this) : ImageCors::None;
    const bool is_source = tag == "source" && (key == "srcset" || key == "media" || key == "type");
    for (auto& kv : attrs) {
        if (kv.first == key) {
            if (kv.second == value) return;
            if (names_source(key)) meet_policies(*this);
            const std::string old = std::exchange(kv.second, std::string(value));
            if (is_id && owner_doc) owner_doc->_on_id_changed(this, old, kv.second);
            if (auto* deps = style_deps(this)) deps->attr_changed(*this, key, &old, &kv.second);
            if (is_picture) picture_changed(this, lacked, key);
            if (is_cors) cors_changed(this, cors);
            if (is_source) note_picture(parent);
            if (is_type) type_changed(old_type);
            return;
        }
    }
    attrs.emplace_back(std::string(key), std::string(value));
    if (names_source(key)) meet_policies(*this);
    if (key == "src") note_script(this);
    if (tag == "option" && key == "selected") selected_attr_changed(*this, true);
    if (is_id && owner_doc) owner_doc->_on_id_changed(this, {}, attrs.back().second);
    if (auto* deps = style_deps(this)) deps->attr_changed(*this, key, nullptr, &attrs.back().second);
    if (is_picture) picture_changed(this, lacked, key);
    if (is_cors) cors_changed(this, cors);
    if (is_source) note_picture(parent);
    if (is_type) type_changed(old_type);
}

// HTML 4.10.5, input type change: the value moves to the attribute or from it, and loses what the new type does not allow
void Node::type_changed(InputType before) {
    const InputType now = input_type(*this);
    FormControlState* state = _form_state.get();
    if (!state || !state->value_dirty || now == before) return;
    const bool keeps = !value_is_attribute(before) && before != InputType::File;
    if (keeps && !value_is_attribute(now) && now != InputType::File) {
        state->value = sanitize_value(*this, state->value);
        return select_text(selection_anchor, caret);
    }
    const std::string value = std::exchange(state->value, std::string());
    state->value_dirty = state->user_edited = false;
    if (keeps && value_is_attribute(now) && !value.empty()) set_attr("value", value);
}

void Node::remove_attr(std::string_view name) {
    const bool is_id = ascii_ieq(name, "id");
    const Renaming renaming(*this, is_id || ascii_ieq(name, "name"));
    if (owner_doc && connected && (is_id || ascii_ieq(name, "name") || ascii_ieq(name, "form") || (tag == "input" && ascii_ieq(name, "type")))) ++owner_doc->_names_gen;
    const bool is_selected = tag == "option" && ascii_ieq(name, "selected");
    const bool is_type = tag == "input" && ascii_ieq(name, "type");
    const InputType old_type = is_type ? input_type(*this) : InputType::Text;
    if (owner_doc && tag == "base") owner_doc->_base_known = false;
    if (owner_doc && connected) {
        if (is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
        if (ascii_ieq(name, "src") || ascii_ieq(name, "srcdoc") || ascii_ieq(name, "srcset") || ascii_ieq(name, "poster") || tag == "use" || tag == "image" || tag == "feimage")
            owner_doc->resources_dirty = true;
    }
    if (owner_doc && ascii_ieq(name, "preload") && is_media(this)) owner_doc->inserted_media.emplace_back(this);
    style_bits = 0;
    const bool is_picture = tag == "img" && is_picture_attr(name), lacked = is_picture && lacks_picture();
    const bool is_cors = ascii_ieq(name, "crossorigin");
    const ImageCors cors = is_cors ? image_cors_of(*this) : ImageCors::None;
    for (auto it = attrs.begin(); it != attrs.end(); ++it) {
        if (ascii_ieq(it->first, name)) {
            const auto [key, old] = std::move(*it);
            attrs.erase(it);
            if (names) std::erase_if(names->attrs, [&](const Names::Attr& a) { return a.key == key; });
            if (names_source(key)) meet_policies(*this);
            if (is_selected) selected_attr_changed(*this, false);
            if (is_id && owner_doc && !old.empty()) owner_doc->_on_id_changed(this, old, {});
            if (auto* deps = style_deps(this)) deps->attr_changed(*this, key, &old, nullptr);
            if (is_picture) picture_changed(this, lacked, key);
            if (is_cors) cors_changed(this, cors);
            if (tag == "source" && (key == "srcset" || key == "media" || key == "type")) note_picture(parent);
            if (is_type) type_changed(old_type);
            return;
        }
    }
}

bool Node::has_class(std::string_view cls) const {
    if (cls.empty()) return false;
    const std::string_view ca = attr_lower("class");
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
    std::string cur(attr_lower("class"));
    if (!cur.empty()) cur.push_back(' ');
    cur.append(cls);
    set_attr("class", cur);
}

void Node::remove_class(std::string_view cls) {
    auto list = split_ws(attr_lower("class"));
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
    walk_nodes(this, false, [&out](const Node* n) {
        if (n->type == NodeType::Text) out.append(n->text);
    });
}

std::string Node::text_content() const {
    if (type == NodeType::Text) return text;
    std::string out;
    append_text_content(out);
    return out;
}

// Such content is drawn from the DOM when layout runs.
bool in_svg(const Node* n) {
    while (n && n->tag != "svg") n = n->parent;
    return n;
}

void Document::note_blob_frame(Node& frame, std::string_view src) {
    std::erase_if(blob_frames, [&](const BlobFrame& b) { return !b.frame || b.frame == &frame; });
    if (ascii_istarts_with(trim_view(src), "blob:") && !frame.has_attr("srcdoc")) blob_frames.push_back({&frame, frame.iframe_nav_gen, nullptr});
}


// HTML 4.8.11: it loads from then on, even if it leaves again, but it does not play outside of the document
static void note_media(Node* n, bool came) {
    if (!n->owner_doc) return;
    if (came && n->tag == "iframe") n->owner_doc->note_blob_frame(*n, n->attr("src"));
    if (is_media(n)) (came ? n->owner_doc->inserted_media : n->owner_doc->removed_media).emplace_back(n);
    else if (n->tag == "track") { if (came || is_media(n->parent)) n->owner_doc->track_changes.emplace_back(came ? n : n->parent); }
    else if (came && n->tag == "source" && is_media(n->parent) && !n->parent->has_attr("src")) n->owner_doc->inserted_media.emplace_back(n->parent);
}

static bool has_name(const Node& n) {
    return std::any_of(n.attrs.begin(), n.attrs.end(), [](const auto& a) { return a.first == "id" || a.first == "name"; });
}

void Document::note_named(Node& n, bool on) {
    const bool by_id = n.tag == "object" || n.tag == "img";
    if (!by_id && n.tag != "form" && n.tag != "iframe" && n.tag != "embed") return;
    const std::string_view name = n.attr("name"), id = by_id && (n.tag == "object" || !name.empty()) ? n.attr("id") : std::string_view();
    for (const std::string_view key : {name, id == name ? std::string_view() : id}) {
        if (key.empty()) continue;
        if (on) {
            named_members[std::string(key)].push_back(&n);
        } else if (const auto it = named_members.find(key); it != named_members.end()) {
            std::erase(it->second, &n);
            if (it->second.empty()) named_members.erase(it);
        }
    }
}

std::string SheetRules::text() const {
    std::string out;
    if (disabled) return out;
    for (const auto& r : rules) (out += r) += '\n';
    return out;
}

const std::string& AdoptedSheet::text() const {
    if (!_read) {
        _text.clear();
        if (!disabled) for (const auto& r : rules) (_text += r) += '\n';
        if (!media.empty() && !_text.empty()) _text = "@media " + media + "{" + _text + "}";
        _read = true;
    }
    return _text;
}

bool AdoptedSheet::change() {
    return std::exchange(_read, false);
}

std::string Node::style_text() const {
    std::string source = text_content();
    const SheetRules* changed = changed_sheet(source);
    return changed ? changed->text() : source;
}

// A text that leaves the page: whether it had no box in the last layout, as an ancestor is display: none
static void note_hidden(const Node* text, const Node* up) {
    if (text->is_element()) return;
    while (up && !up->not_shown) up = up->parent;
    text->not_shown = up != nullptr;
}

void Node::set_connected_recursive(bool val) {
    std::vector<Node*> work;
    bool policies = false;
    if (val && parent) { // its text came
        meet_policies(*parent);
        note_script(parent);
    }
    if (val && parent && !connected && is_element() && owner_doc) owner_doc->note_connected(this);
    for (Node* n = this;;) {
        if (n->connected != val) {
            n->connected = val;
            if (!val) n->sheet_rules.reset();
            if (val) {
                if (!n->is_element()) n->not_shown = false;
                if (n->owner_doc) n->layout_mark = n->owner_doc->layout_round;
                note_script(n);
                meet_policies(*n);
                policies |= is_policy(*n);
            } else {
                n->top_layer = false;
                n->left_page = true;
                if (n->parent) note_hidden(n, n->parent);
                if (n->owner_doc && n->owner_doc->focused_node == n) n->owner_doc->focused_node = nullptr; // HTML 2.1.4, without an event
            }
            if (n->in_page_objects) leave_page_objects(n);
            note_media(n, val);
            if (n->owner_doc && n->tag == "base") n->owner_doc->_base_known = false;
            if (n->owner_doc && n->tag == "title") n->owner_doc->_title_known = false;
            if (n->owner_doc && has_name(*n)) {
                ++n->owner_doc->_names_gen;
                n->owner_doc->note_named(*n, val);
            }
            if (n->owner_doc && n->tag == "svg") n->owner_doc->svg_changed(n);
            if (val && n->owner_doc) {
                if (is_stylesheet_node(n)) n->owner_doc->stylesheets_dirty = true;
                if (is_resource_node(n)) n->owner_doc->resources_dirty = true;
            }
            if (n->owner_doc && n->owner_doc->selector_deps) n->owner_doc->selector_deps->connection_changed(*n);
            for (size_t i = n->children.size(); i-- > 0;) work.push_back(n->children[i].get()); // in tree order, as scripts run
            if (n->shadow_root) work.push_back(n->shadow_root.get());
        }
        if (work.empty()) break;
        n = work.back();
        work.pop_back();
    }
    // HTML 4.2.5.3: a policy counts when it comes into the head, and stays whatever happens to the element
    if (policies) walk_nodes(this, true, [](Node* n) {
        meet_policies(*n);
        if (!is_policy(*n)) return;
        n->owner_doc->inserted_policies.emplace_back(n->attr("content"));
        ++n->owner_doc->policy_count;
    }, false);
}

std::string Node::set_data(std::string data, const TextChange& change) {
    note_children_changed();
    LivePoints::text_changes(*this, data, change);
    std::string old = std::exchange(text, std::move(data));
    if (parent) meet_policies(*parent);
    if (owner_doc && connected && is_stylesheet_node(parent)) owner_doc->stylesheets_dirty = true;
    return old;
}

void Node::replace_text(size_t from, size_t count, std::string_view with) {
    from = std::min(from, text.size());
    count = std::min(count, text.size() - from);
    if (!live_points) {
        note_children_changed();
        text.replace(from, count, with.data(), with.size());
        return;
    }
    const std::string_view old = text;
    std::string next(old.substr(0, from));
    next.append(with).append(old.substr(from + count));
    set_data(std::move(next), {utf16_length(old.substr(0, from)), utf16_length(old.substr(from, count)), utf16_length(with)});
}

void Node::set_text_content(std::string_view s) {
    if (type == NodeType::Text) {
        set_data(std::string(s));
        return;
    }
    if (owner_doc && connected && is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
    clear_children();
    meet_policies(*this);
    if (!s.empty()) {
        auto t = std::make_unique<Node>();
        t->type = NodeType::Text;
        t->text.assign(s.data(), s.size());
        if (owner_doc) owner_doc->adopt(t.get());
        append_child(std::move(t));
    }
}

void Node::relink_children() {
    Node* prev = nullptr;
    note_children_changed();
    children = ChildList(children.take_all());
    for (auto& ch : children) {
        ch->parent = this;
        if (owner_doc && ch->owner_doc != owner_doc) owner_doc->adopt(ch.get());
        ch->prev_sibling = prev;
        ch->next_sibling = nullptr;
        if (prev) prev->next_sibling = ch.get();
        prev = ch.get();
        ch->set_connected_recursive(connected);
    }
    if (owner_doc) {
        owner_doc->_invalidate_id_map();
    }
}

Node* Node::append_child(std::unique_ptr<Node> child) {
    if (!child) return nullptr;
    child->parent = this;
    Node* raw = child.get();
    Node* prev = children.empty() ? nullptr : children.back().get();
    raw->prev_sibling = prev;
    raw->next_sibling = nullptr;
    if (prev) prev->next_sibling = raw;
    children.push_back(std::move(child));
    note_children_changed();
    adopt_inserted(this, raw);
    raw->set_connected_recursive(connected);
    note_loose_image(raw);
    if (raw->tag == "source") note_picture(this);
    if (owner_doc && connected) {
        if (!owner_doc->stylesheets_dirty && (is_stylesheet_node(raw) || is_stylesheet_node(this)))
            owner_doc->stylesheets_dirty = true;
        if (!owner_doc->resources_dirty && is_resource_node(raw)) owner_doc->resources_dirty = true;
        if (owner_doc->_id_map_valid && (raw->is_element() || !raw->children.empty())) {
            owner_doc->_on_subtree_attached(raw);
        }
    }
    return raw;
}

Node* Node::insert_child_before(std::unique_ptr<Node> child, size_t pos) {
    if (!child) return nullptr;
    if (pos >= children.size()) return append_child(std::move(child));
    Node* raw = child.get();
    Node* prev = (pos > 0) ? children[pos - 1].get() : nullptr;
    Node* next = children[pos].get();
    raw->parent = this;
    raw->prev_sibling = prev;
    raw->next_sibling = next;
    if (prev) prev->next_sibling = raw;
    if (next) next->prev_sibling = raw;
    children.insert(children.begin() + pos, std::move(child));
    note_children_changed();
    adopt_inserted(this, raw);
    raw->set_connected_recursive(connected);
    note_loose_image(raw);
    if (raw->tag == "source") note_picture(this);
    if (owner_doc && connected) {
        if (is_stylesheet_node(raw) || is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
        if (is_resource_node(raw)) owner_doc->resources_dirty = true;
        if (owner_doc->_id_map_valid && (raw->is_element() || !raw->children.empty())) {
            owner_doc->_on_subtree_attached(raw);
        }
    }
    return raw;
}

void Node::insert_children_before(size_t pos, std::vector<std::unique_ptr<Node>>&& moved) {
    if (moved.empty()) return;
    if (pos > children.size()) pos = children.size();
    const size_t count = moved.size();
    Node* prev = (pos > 0) ? children[pos - 1].get() : nullptr;
    Node* next = (pos < children.size()) ? children[pos].get() : nullptr;
    for (size_t k = 0; k < count; ++k) {
        Node* cur = moved[k].get();
        cur->parent = this;
        cur->prev_sibling = (k == 0) ? prev : moved[k - 1].get();
        cur->next_sibling = (k + 1 < count) ? moved[k + 1].get() : next;
    }
    if (prev) prev->next_sibling = moved.front().get();
    if (next) next->prev_sibling = moved.back().get();
    children.insert(pos, std::move(moved));
    note_children_changed();
    for (size_t i = pos; i < pos + count; ++i) {
        Node* raw = children[i].get();
        adopt_inserted(this, raw);
        raw->set_connected_recursive(connected);
        note_loose_image(raw);
        if (raw->tag == "source") note_picture(this);
        if (owner_doc && connected) {
            if (is_stylesheet_node(raw) || is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
            if (is_resource_node(raw)) owner_doc->resources_dirty = true;
            if (owner_doc->_id_map_valid && (raw->is_element() || !raw->children.empty())) {
                owner_doc->_on_subtree_attached(raw);
            }
        }
    }
}

std::unique_ptr<Node> Node::remove_child(Node* child) {
    if (!child || child->parent != this || children.empty()) return nullptr;
    const size_t idx = children.index_of(child);
    if (idx == children.size()) return nullptr;
    LivePoints::leave(*child);

    auto owned = std::move(children[idx]);
    if (owned->prev_sibling) owned->prev_sibling->next_sibling = owned->next_sibling;
    if (owned->next_sibling) owned->next_sibling->prev_sibling = owned->prev_sibling;
    owned->prev_sibling = nullptr;
    owned->next_sibling = nullptr;
    owned->parent = nullptr;
    children.erase(children.begin() + idx);
    note_children_changed();
    const bool was_connected = connected;
    meet_policies(*this);
    if (was_connected) note_hidden(owned.get(), this);
    owned->set_connected_recursive(false);
    if (owned->tag == "source") note_picture(this);
    if (owner_doc && was_connected) {
        if (is_stylesheet_node(owned.get()) || is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
        if (is_resource_node(owned.get())) owner_doc->resources_dirty = true;
        if (owner_doc->_id_map_valid && (owned->is_element() || !owned->children.empty())) {
            owner_doc->_on_subtree_detached(owned.get());
        }
    }
    return owned;
}

std::vector<std::unique_ptr<Node>> Node::take_children() {
    LivePoints::leave_children(*this);
    note_children_changed();
    return children.take_all();
}

void Node::clear_children() {
    if (children.empty()) return;
    LivePoints::leave_children(*this);
    note_children_changed();
    if (owner_doc && connected) {
        if (is_stylesheet_node(this)) owner_doc->stylesheets_dirty = true;
        if (owner_doc->_id_map_valid) {
            for (const auto& ch : children) {
                if (ch->is_element()) owner_doc->_on_subtree_detached(ch.get());
            }
        }
    }
    for (auto& ch : children) {
        ch->parent = nullptr;
        ch->prev_sibling = nullptr;
        ch->next_sibling = nullptr;
        if (connected) note_hidden(ch.get(), this);
        ch->set_connected_recursive(false);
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
bool is_tag(const Node& n, std::string_view tag) { return n.is_element() && n.tag == tag; }

bool in_group(const Node& n) {
    for (const Node* p = n.parent; p && p->is_element() && p->tag != "select"; p = p->parent)
        if (p->tag == "optgroup") return true;
    return false;
}

// Whether options inside of this element, which is in a select, can belong to that select
bool holds_options(const Node& n) {
    if (!n.is_element() || n.tag == "option" || n.tag == "select" || n.tag == "datalist" || n.tag == "hr") return false;
    return n.tag != "optgroup" || !in_group(n);
}

// HTML 4.10.10 "option element nearest ancestor select"
Node* select_of(const Node& option) {
    for (Node* p = option.parent; p && p->is_element(); p = p->parent) {
        if (p->tag == "select") return p;
        if (!holds_options(*p)) return nullptr;
    }
    return nullptr;
}
} // namespace

std::vector<Node*> Node::select_options() const {
    std::vector<Node*> out;
    walk_nodes(const_cast<Node*>(this), false, [&](Node* n) {
        if (n == this) return true;
        if (is_tag(*n, "option")) out.push_back(n);
        return holds_options(*n);
    });
    return out;
}

std::vector<Node*> Node::selected_contents() const {
    std::vector<Node*> out;
    if (has_attr_lower("multiple")) return out;
    walk_nodes(const_cast<Node*>(this), false, [&](Node* n) {
        if (n == this) return true;
        const bool shows = is_tag(*n, "selectedcontent");
        if (shows) out.push_back(n);
        return !shows && n->is_element() && n->tag != "option" && n->tag != "select";
    });
    return out;
}

// Selectedness of the options of a <select> (HTML 4.10.7 and 4.10.10)
namespace {
bool own_selectedness(const Node& option) {
    return option._form_state && option._form_state->checked_dirty ? option._form_state->checked : option.has_attr_lower("selected");
}

void store_selectedness(Node& option, bool on) {
    const bool was = own_selectedness(option);
    if (!option._form_state) option._form_state = std::make_unique<FormControlState>();
    option._form_state->checked = on;
    option._form_state->checked_dirty = true;
    if (was == on) return;
    if (auto* deps = style_deps(&option)) deps->state_changed(option, StyleState::Checked);
}

// The next option of the select, or the one before
const Node* option_beside(const Node* option, const Node* select, bool after) {
    const auto beside = [&](const Node* n) -> const Node* { return after ? n->next_sibling : n->prev_sibling; };
    for (const Node* n = option;;) {
        while (!beside(n))
            if ((n = n->parent) == select) return nullptr;
        for (n = beside(n); holds_options(*n) && !n->children.empty();) n = (after ? n->children.front() : n->children.back()).get();
        if (is_tag(*n, "option")) return n;
    }
}

bool can_be_default(const Node& option) {
    return !option.has_attr_lower("disabled") && !(option.parent && is_tag(*option.parent, "optgroup") && option.parent->has_attr_lower("disabled"));
}

size_t options_key(const std::vector<Node*>& opts) {
    size_t key = 1469598103934665603ull;
    for (const Node* o : opts) key = (key ^ static_cast<size_t>(o->id)) * 1099511628211ull;
    return key | 1;
}
} // namespace

// The attribute changed: it counts until a script or the user has set the state
static void selected_attr_changed(Node& option, bool on) {
    if (option._form_state && option._form_state->value_dirty) return;
    option._form_state.reset();
    Node* sel = on ? select_of(option) : nullptr;
    if (!sel || sel->has_attr_lower("multiple")) return;
    const std::vector<Node*> opts = sel->select_options();
    for (Node* o : opts) if (o != &option && own_selectedness(*o)) store_selectedness(*o, false);
}

Node* Node::selected_option() const {
    if (!is_element() || tag != "select") return nullptr;
    const std::vector<Node*> opts = select_options();
    if (has_attr_lower("multiple")) {
        for (Node* o : opts) if (own_selectedness(*o)) return o;
        return nullptr;
    }
    for (size_t i = opts.size(); i-- > 0;) if (own_selectedness(*opts[i])) return opts[i];
    int lines = 0; // a list box can have none
    if (parse_int(attr_lower("size"), lines) && lines > 1) return nullptr;
    if (_form_state && _form_state->none_of && _form_state->none_of == options_key(opts)) return nullptr;
    for (Node* o : opts)
        if (can_be_default(*o)) return o;
    return nullptr;
}

int Node::selected_option_index() const {
    const Node* selected = selected_option();
    if (!selected) return -1;
    const std::vector<Node*> opts = select_options();
    return static_cast<int>(std::find(opts.begin(), opts.end(), selected) - opts.begin());
}

bool Node::option_selected() const {
    if (!is_element() || tag != "option") return false;
    const Node* sel = select_of(*this);
    const bool own = own_selectedness(*this);
    if (!sel || sel->has_attr_lower("multiple")) return own;
    // Most options are decided by those beside them: asking all of them stays linear
    if (!own && !can_be_default(*this)) return false;
    for (const Node* o = option_beside(this, sel, own); o; o = option_beside(o, sel, own)) {
        if (own && own_selectedness(*o)) return false;
        if (!own && (own_selectedness(*o) || can_be_default(*o))) return false;
    }
    return own || sel->selected_option() == this;
}

void Node::set_option_selected(bool on) {
    if (!is_element() || tag != "option") return;
    store_selectedness(*this, on);
    _form_state->value_dirty = true;
    Node* sel = select_of(*this);
    if (!sel) return;
    if (auto* deps = style_deps(sel)) deps->state_changed(*sel, StyleState::Value);
    if (sel->_form_state) sel->_form_state->none_of = 0;
    if (!on || sel->has_attr_lower("multiple")) return;
    const std::vector<Node*> opts = sel->select_options();
    for (Node* o : opts) if (o != this && own_selectedness(*o)) store_selectedness(*o, false);
}

void Node::select_option_index(int idx) {
    if (!is_element() || tag != "select") return;
    const std::vector<Node*> opts = select_options();
    for (Node* o : opts) if (own_selectedness(*o)) store_selectedness(*o, false);
    if (!_form_state) _form_state = std::make_unique<FormControlState>();
    _form_state->none_of = options_key(opts);
    if (idx >= 0 && idx < static_cast<int>(opts.size())) opts[static_cast<size_t>(idx)]->set_option_selected(true);
    else if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Value);
}

// HTML 4.10.10: without the text of scripts, and its white space stripped and collapsed
std::string option_text(const Node& opt) {
    std::string raw, out;
    walk_nodes(const_cast<Node*>(&opt), false, [&](Node* n) {
        if (n->type == NodeType::Text && !(n->parent && n->parent->tag == "script")) raw += n->text;
    });
    for (const auto word : split_ws(raw)) (out += out.empty() ? "" : " ") += word;
    return out;
}

std::string option_value(const Node& opt) {
    return opt.has_attr_lower("value") ? std::string(opt.attr_lower("value")) : option_text(opt);
}

std::string option_label(const Node& opt) {
    const std::string_view label = opt.attr_lower("label");
    return label.empty() ? option_text(opt) : std::string(label);
}

std::vector<std::string> Node::selected_values() const {
    const std::vector<Node*> opts = select_options();
    const Node* one = has_attr_lower("multiple") ? nullptr : selected_option();
    std::vector<std::string> values;
    for (const Node* o : opts)
        if (can_be_default(*o) && (one ? o == one : own_selectedness(*o))) values.push_back(option_value(*o));
    return values;
}

std::string Node::selected_option_label() const {
    const Node* opt = selected_option();
    return opt ? option_label(*opt) : std::string();
}

bool Node::can_be_disabled() const {
    return tag == "input" || tag == "button" || tag == "select" || tag == "textarea" || tag == "fieldset" || tag == "option" || tag == "optgroup" || is_custom_control();
}

bool Node::is_disabled() const {
    if (!can_be_disabled()) return false;
    if (has_attr("disabled")) return true;
    if (tag == "option") return !can_be_default(*this);
    if (tag == "optgroup") return false;
    for (const Node* p = parent, *from = this; p; from = p, p = p->parent) {
        if (p->tag != "fieldset" || !p->has_attr("disabled")) continue;
        // Not what is in its first legend
        const auto legend = std::find_if(p->children.begin(), p->children.end(), [](const auto& ch) { return ch->tag == "legend"; });
        if (legend == p->children.end() || legend->get() != from) return true;
    }
    return false;
}

const Node* Node::tree_root() const {
    const Node* n = this;
    while (n->parent) n = n->parent;
    return n;
}

Node* Node::retarget(const Node* against) {
    const auto around = [](const Node* root, const Node* n) { // shadow-including inclusive ancestor
        for (; n; n = n->shadow_host) if ((n = n->tree_root()) == root) return true;
        return false;
    };
    Node* n = this;
    for (const Node* root = tree_root(); root->shadow_host && !around(root, against); root = n->tree_root()) n = root->shadow_host;
    return n;
}

Node* Node::event_parent() const {
    if (!parent) return shadow_host;
    Node* slot = parent->shadow_root ? find_assigned_slot(parent, this) : nullptr;
    return slot ? slot : parent;
}

bool Node::is_interactive() const {
    if (!is_element()) return false;
    if (tag == "input") return !ascii_ieq(attr_lower("type"), "hidden");
    if (tag == "a") return has_attr_lower("href");
    if (tag == "audio" || tag == "video") return has_attr_lower("controls");
    if (tag == "img") return has_attr_lower("usemap");
    return tag == "button" || tag == "details" || tag == "embed" || tag == "iframe" || tag == "label" || tag == "select" || tag == "textarea";
}

bool Node::is_labelable() const {
    if (!is_element()) return false;
    if (tag == "input") return !ascii_ieq(attr_lower("type"), "hidden");
    return tag == "button" || tag == "meter" || tag == "output" || tag == "progress" || tag == "select" || tag == "textarea" || is_custom_control();
}

Node* Node::labeled_control() const {
    const Node* top = this;
    const std::string* id = find_attr_lower("for");
    if (!id) return find_in_tree(const_cast<Node*>(this), false, [](const Node* n) { return n->is_labelable(); });
    while (top->parent) top = top->parent;
    Node* named = id->empty() ? nullptr : find_in_tree(const_cast<Node*>(top), false, [&](const Node* n) { return n->is_element() && n->id_attr() == *id; });
    return named && named->is_labelable() ? named : nullptr;
}

Node* Node::summarized_details() const {
    if (tag != "summary" || !parent || parent->tag != "details") return nullptr;
    for (const auto& ch : parent->children)
        if (ch->is_element() && ch->tag == "summary") return ch.get() == this ? parent : nullptr;
    return nullptr;
}

std::vector<std::string> Node::option_labels() const {
    const std::vector<Node*> opts = select_options();
    std::vector<std::string> labels;
    for (const Node* opt : opts) labels.push_back(option_label(*opt));
    return labels;
}

int Node::list_rows() const {
    float size = 0.0f;
    if (!parse_float(attr("size"), size) || size < 1.0f) size = 0.0f;
    if (has_attr("multiple")) return size > 0.0f ? static_cast<int>(size) : 4;
    return size >= 2.0f ? static_cast<int>(size) : 0;
}

bool is_text_editable_input(const Node* n) {
    if (!n || !n->is_element()) return false;
    if (n->tag == "textarea") return true;
    if (n->tag != "input") return false;
    std::string_view t = n->attr("type");
    if (t.empty()) return true;
    return ascii_ieq(t, "text") || ascii_ieq(t, "search") || ascii_ieq(t, "email") ||
           ascii_ieq(t, "url") || ascii_ieq(t, "tel") || ascii_ieq(t, "number") ||
           ascii_ieq(t, "password");
}

bool is_contenteditable(const Node* n) {
    for (const Node* cur = n; cur; cur = cur->parent) {
        if (!cur->is_element()) continue;
        if (const std::string* ce = cur->find_attr_lower("contenteditable")) {
            if (ce->empty() || ascii_ieq(*ce, "true") || ascii_ieq(*ce, "plaintext-only")) return true;
            if (ascii_ieq(*ce, "false")) return false;
        }
    }
    return false;
}

bool is_plaintext_only_editable(const Node* n) {
    for (const Node* cur = n; cur; cur = cur->parent) {
        if (!cur->is_element()) continue;
        if (const std::string* ce = cur->find_attr_lower("contenteditable")) {
            if (ascii_ieq(*ce, "plaintext-only")) return true;
            if (ce->empty() || ascii_ieq(*ce, "true") || ascii_ieq(*ce, "false")) return false;
        }
    }
    return false;
}

Node* editable_host(Node* n) {
    Node* host = nullptr;
    for (Node* cur = n; cur; cur = cur->parent) {
        if (!cur->is_element()) continue;
        if (const std::string* ce = cur->find_attr_lower("contenteditable")) {
            if (ascii_ieq(*ce, "false")) return host;
            if (ce->empty() || ascii_ieq(*ce, "true") || ascii_ieq(*ce, "plaintext-only")) {
                host = cur;
            }
        }
    }
    return host;
}

bool normalize_hex_color(std::string_view in, std::string& out) {
    std::string_view s = trim_view(in);
    if (s.size() != 7 || s[0] != '#') return false;
    std::string norm;
    norm.reserve(7);
    norm.push_back('#');
    for (size_t i = 1; i < 7; ++i) {
        char c = s[i];
        if (c >= '0' && c <= '9') norm.push_back(c);
        else if (c >= 'a' && c <= 'f') norm.push_back(c);
        else if (c >= 'A' && c <= 'F') norm.push_back(static_cast<char>(c - 'A' + 'a'));
        else return false;
    }
    out = std::move(norm);
    return true;
}

int days_in_month(int year, int month) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 31;
    if (month == 2) {
        const bool leap = (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
        return leap ? 29 : 28;
    }
    return kDays[month - 1];
}

namespace {
bool parse_uint_digits(std::string_view s, int& out) {
    if (s.empty()) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}
} // namespace

bool parse_iso_date(std::string_view in, int& year, int& month, int& day) {
    std::string_view s = trim_view(in);
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    int y = 0, m = 0, d = 0;
    if (!parse_uint_digits(s.substr(0, 4), y) ||
        !parse_uint_digits(s.substr(5, 2), m) ||
        !parse_uint_digits(s.substr(8, 2), d)) {
        return false;
    }
    if (y < 1 || y > 9999 || m < 1 || m > 12) return false;
    if (d < 1 || d > days_in_month(y, m)) return false;
    year = y;
    month = m;
    day = d;
    return true;
}

std::string format_iso_date(int year, int month, int day) {
    year = std::clamp(year, 1, 9999);
    month = std::clamp(month, 1, 12);
    day = std::clamp(day, 1, days_in_month(year, month));
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
    return std::string(buf);
}

void step_iso_date(int& year, int& month, int& day, int segment, int delta) {
    if (delta == 0) return;
    if (segment == 0) {
        year = std::clamp(year + delta, 1, 9999);
        day = std::min(day, days_in_month(year, month));
    } else if (segment == 1) {
        int total_m = (year * 12 + (month - 1)) + delta;
        if (total_m < 12) total_m = 12;
        if (total_m > 9999 * 12 + 11) total_m = 9999 * 12 + 11;
        year = total_m / 12;
        month = (total_m % 12) + 1;
        day = std::min(day, days_in_month(year, month));
    } else {
        int rem = delta;
        while (rem > 0) {
            int dim = days_in_month(year, month);
            if (day + rem <= dim) {
                day += rem;
                rem = 0;
            } else {
                rem -= (dim - day + 1);
                day = 1;
                if (++month > 12) {
                    month = 1;
                    if (year < 9999) ++year;
                }
            }
        }
        while (rem < 0) {
            if (day + rem >= 1) {
                day += rem;
                rem = 0;
            } else {
                rem += day;
                if (--month < 1) {
                    month = 12;
                    if (year > 1) --year;
                }
                day = days_in_month(year, month);
            }
        }
    }
}

bool parse_iso_time(std::string_view in, int& hour, int& minute) {
    std::string_view s = trim_view(in);
    if (s.size() != 5 && s.size() != 8) return false;
    if (s[2] != ':') return false;
    if (s.size() == 8 && s[5] != ':') return false;
    int hh = 0, mm = 0, ss = 0;
    if (!parse_uint_digits(s.substr(0, 2), hh) ||
        !parse_uint_digits(s.substr(3, 2), mm)) {
        return false;
    }
    if (s.size() == 8) {
        if (!parse_uint_digits(s.substr(6, 2), ss) || ss < 0 || ss > 59) return false;
    }
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
    hour = hh;
    minute = mm;
    return true;
}

std::string format_iso_time(int hour, int minute) {
    hour = std::clamp(hour, 0, 23);
    minute = std::clamp(minute, 0, 59);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", hour, minute);
    return std::string(buf);
}

void step_iso_time(int& hour, int& minute, int segment, int delta) {
    if (delta == 0) return;
    if (segment == 0) {
        hour = ((hour + delta) % 24 + 24) % 24;
    } else {
        int total = ((hour * 60 + minute + delta) % (24 * 60) + (24 * 60)) % (24 * 60);
        hour = total / 60;
        minute = total % 60;
    }
}

std::string Node::get_control_value() const {
    if (!is_element()) return {};
    if (tag == "select") {
        const Node* opt = selected_option();
        return opt ? option_value(*opt) : std::string();
    }
    std::string raw;
    if (_form_state && _form_state->value_dirty) raw = _form_state->value;
    else if (tag == "textarea") raw = text_content();
    else if (tag != "input" || input_type(*this) != InputType::File) raw = std::string(attr_lower("value"));

    if (tag == "input" && !(_form_state && _form_state->user_edited)) return sanitize_value(*this, raw);
    return raw;
}

std::string Node::control_value() const {
    std::string raw = get_control_value();
    return tag == "input" && _form_state && _form_state->user_edited ? sanitize_value(*this, raw) : raw;
}

constexpr std::string_view kFakePath = "C:\\fakepath\\"; // HTML 4.10.5.4

void Node::set_files(std::string_view first, size_t count) {
    set_control_value(count ? std::string(kFakePath) + std::string(first) : std::string());
    _form_state->files = count;
}

std::string Node::file_label() const {
    const std::string path = get_control_value();
    if (!path.starts_with(kFakePath)) return "No file chosen";
    if (_form_state->files > 1) return std::to_string(_form_state->files) + " files";
    return path.substr(kFakePath.size());
}

void Node::set_user_value(std::string_view v) {
    if (!is_element() || tag == "select") return set_control_value(v);
    store_value(std::string(v));
    _form_state->user_edited = true;
}

void Node::set_user_interacted() {
    if (!_form_state) _form_state = std::make_unique<FormControlState>();
    if (std::exchange(_form_state->user_interacted, true)) return;
    if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Validity);
}

void Node::set_custom_error(std::string_view message) {
    if (!_form_state) _form_state = std::make_unique<FormControlState>();
    _form_state->custom_error = message;
    if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Validity);
}

static std::string with_plain_newlines(std::string_view v) {
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        out.push_back(v[i] == '\r' ? '\n' : v[i]);
        if (v[i] == '\r' && i + 1 < v.size() && v[i + 1] == '\n') ++i;
    }
    return out;
}

void Node::set_control_value(std::string_view v) {
    if (!is_element()) return;
    if (tag == "select") {
        if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Value);
        const std::vector<Node*> opts = select_options();
        for (size_t i = 0; i < opts.size(); ++i) {
            if (option_value(*opts[i]) == v) {
                select_option_index(static_cast<int>(i));
                return;
            }
        }
        select_option_index(-1);
        return;
    }
    std::string now = tag == "input" ? sanitize_value(*this, v) : with_plain_newlines(v);
    const bool same = now == get_control_value();
    store_value(std::move(now));
    if (!same) select_text(SIZE_MAX, SIZE_MAX); // HTML 4.10.11: behind the text
}

void Node::store_value(std::string v) {
    if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Value);
    if (!_form_state) _form_state = std::make_unique<FormControlState>();
    _form_state->value = std::move(v);
    _form_state->value_dirty = true;
    _form_state->user_edited = false;
    select_text(selection_anchor, caret);
    if (owner_doc && static_cast<Document*>(owner_doc)->auto_directions) text_direction_changed(*this);
}

void Node::select_text(size_t anchor, size_t end) {
    const std::string value = get_control_value();
    selection_anchor = static_cast<uint32_t>(utf8::start(value.data(), value.size(), anchor));
    caret = static_cast<uint32_t>(utf8::start(value.data(), value.size(), end));
}

bool Node::is_checked() const {
    if (_form_state && _form_state->checked_dirty) return _form_state->checked;
    return has_attr_lower("checked");
}

using NameMap = std::unordered_map<std::string, std::string_view>;

static NameMap names_by_lower(std::string_view names) {
    NameMap map;
    for (std::string_view name : split_ws(names)) map[ascii_lower(name)] = name;
    return map;
}

static std::string_view name_in(const NameMap& map, std::string_view lower) {
    const auto it = map.find(std::string(lower));
    return it == map.end() ? lower : it->second;
}

std::string_view foreign_tag_name(Node::Ns ns, std::string_view lower) {
    if (ns != Node::Ns::Svg) return lower;
    static const NameMap map = names_by_lower(
        "altGlyph altGlyphDef altGlyphItem animateColor animateMotion animateTransform clipPath feBlend feColorMatrix feComponentTransfer "
        "feComposite feConvolveMatrix feDiffuseLighting feDisplacementMap feDistantLight feDropShadow feFlood feFuncA feFuncB feFuncG feFuncR "
        "feGaussianBlur feImage feMerge feMergeNode feMorphology feOffset fePointLight feSpecularLighting feSpotLight feTile feTurbulence "
        "foreignObject glyphRef linearGradient radialGradient textPath");
    return name_in(map, lower);
}

std::string_view foreign_attribute_name(Node::Ns ns, std::string_view lower) {
    if (ns == Node::Ns::MathMl) return lower == "definitionurl" ? std::string_view("definitionURL") : lower;
    if (ns != Node::Ns::Svg) return lower;
    static const NameMap map = names_by_lower(
        "attributeName attributeType baseFrequency baseProfile calcMode clipPathUnits diffuseConstant edgeMode filterUnits glyphRef "
        "gradientTransform gradientUnits kernelMatrix kernelUnitLength keyPoints keySplines keyTimes lengthAdjust limitingConeAngle markerHeight "
        "markerUnits markerWidth maskContentUnits maskUnits numOctaves pathLength patternContentUnits patternTransform patternUnits pointsAtX "
        "pointsAtY pointsAtZ preserveAlpha preserveAspectRatio primitiveUnits refX refY repeatCount repeatDur requiredExtensions "
        "requiredFeatures specularConstant specularExponent spreadMethod startOffset stdDeviation stitchTiles surfaceScale systemLanguage "
        "tableValues targetX targetY textLength viewBox viewTarget xChannelSelector yChannelSelector zoomAndPan");
    return name_in(map, lower);
}

const Node::Names::Attr* Node::Names::find(std::string_view key) const {
    const auto it = std::find_if(attrs.begin(), attrs.end(), [&](const Attr& a) { return a.key == key; });
    return it == attrs.end() ? nullptr : &*it;
}

void Node::set_name(std::string_view qualified, std::string_view uri) {
    ns = uri == kSvgNs ? Ns::Svg : uri == kMathMlNs ? Ns::MathMl : uri == kHtmlNs ? Ns::Html : Ns::Other;
    const size_t colon = qualified.find(':');
    const std::string_view local = colon == std::string_view::npos ? qualified : qualified.substr(colon + 1);
    tag = ascii_lower(local);
    const bool exact = foreign_tag_name(ns, tag) != local, other = ns == Ns::Other && !uri.empty();
    if (!names && (exact || other || local.size() != qualified.size())) names = std::make_unique<Names>();
    if (!names) return;
    names->local = exact ? local : std::string_view();
    names->prefix = qualified.substr(0, colon == std::string_view::npos ? 0 : colon);
    names->uri = other ? uri : std::string_view();
}

void Node::set_attr_name(std::string_view qualified, std::string_view uri) {
    const std::string key = ascii_lower(qualified);
    const bool plain = uri.empty() && foreign_attribute_name(brwsr::namespace_of(this), key) == qualified;
    if (plain && !names) return;
    if (!names) names = std::make_unique<Names>();
    std::erase_if(names->attrs, [&](const Names::Attr& a) { return a.key == key; });
    if (!plain) names->attrs.push_back({key, std::string(qualified), std::string(uri)});
}

std::string_view Node::local_name() const {
    return names && !names->local.empty() ? std::string_view(names->local) : foreign_tag_name(brwsr::namespace_of(this), tag);
}

std::string Node::qualified_name() const {
    const std::string_view local = local_name();
    return names && !names->prefix.empty() ? (names->prefix + ":").append(local) : std::string(local);
}

std::string_view Node::namespace_uri() const {
    switch (brwsr::namespace_of(this)) {
    case Ns::Svg: return kSvgNs;
    case Ns::MathMl: return kMathMlNs;
    case Ns::Other: return names ? std::string_view(names->uri) : std::string_view();
    default: return kHtmlNs;
    }
}

std::string_view Node::attr_name(std::string_view key) const {
    const Names::Attr* a = names ? names->find(key) : nullptr;
    return a ? std::string_view(a->shown) : foreign_attribute_name(brwsr::namespace_of(this), key);
}

std::string_view Node::attr_namespace(std::string_view key) const {
    const Names::Attr* a = names ? names->find(key) : nullptr;
    return a ? std::string_view(a->uri) : std::string_view();
}

std::string_view Node::attr_local_name(std::string_view key) const {
    const std::string_view name = attr_name(key);
    return attr_namespace(key).empty() ? name : name.substr(name.find(':') + 1);
}

const std::string* Node::find_attr_ns(std::string_view uri, std::string_view local) const {
    for (const auto& [key, value] : attrs)
        if (attr_local_name(key) == local && attr_namespace(key) == uri) return &key;
    return nullptr;
}

std::string_view Node::declared_namespace(std::string_view prefix, const Node* top) const {
    if (prefix == "xml") return kXmlNs;
    if (prefix == "xmlns") return kXmlnsNs;
    const std::string name = prefix.empty() ? "xmlns" : "xmlns:" + ascii_lower(prefix);
    for (const Node* n = this; n; n = n == top ? nullptr : n->parent)
        if (const std::string* uri = n->is_element() ? n->find_attr_lower(name) : nullptr) return *uri;
    return {};
}

static bool is_input_of_type(const Node* n, std::string_view type) {
    return n->is_element() && n->tag == "input" && ascii_ieq(n->attr_lower("type"), type);
}

// The radio button group of n without n (HTML 4.10.5.1.15)
std::vector<Node*> radio_group(const Node* n) {
    std::vector<Node*> group;
    const std::string_view name = n->attr_lower("name");
    if (name.empty()) return group;
    const Node* root = n;
    while (root->parent) root = root->parent;
    const Node* form = form_owner(n);
    walk_nodes(const_cast<Node*>(root), false, [&](Node* other) {
        if (other != n && is_input_of_type(other, "radio") && other->attr_lower("name") == name && form_owner(other) == form) group.push_back(other);
    });
    return group;
}

void Node::set_checked(bool c) {
    const bool was = is_checked();
    if (!_form_state) _form_state = std::make_unique<FormControlState>();
    _form_state->checked = c;
    _form_state->checked_dirty = true;
    if (was == c) return;
    auto* deps = style_deps(this);
    if (deps) deps->state_changed(*this, StyleState::Checked);
    if (!is_input_of_type(this, "radio")) return;
    for (Node* other : radio_group(this)) {
        if (c && other->is_checked()) {
            if (!other->_form_state) other->_form_state = std::make_unique<FormControlState>();
            other->_form_state->checked = false;
            other->_form_state->checked_dirty = true;
        }
        if (deps) deps->state_changed(*other, StyleState::Checked); // :indeterminate looks at the group
    }
}

void Node::set_indeterminate(bool on) {
    if (is_indeterminate() == on) return;
    if (!_form_state) _form_state = std::make_unique<FormControlState>();
    _form_state->indeterminate = on;
    if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Checked);
}

Node* Node::checked_in_group() const {
    const auto group = radio_group(this);
    const auto it = std::find_if(group.begin(), group.end(), [](const Node* other) { return other->is_checked(); });
    return it == group.end() ? nullptr : *it;
}

bool Node::matches_indeterminate() const {
    if (is_element() && tag == "progress") return !has_attr_lower("value");
    if (is_input_of_type(this, "checkbox")) return is_indeterminate();
    if (!is_input_of_type(this, "radio") || is_checked()) return false;
    const auto group = radio_group(this);
    return std::none_of(group.begin(), group.end(), [](const Node* other) { return other->is_checked(); });
}

void Node::reset_control() {
    if (tag == "select") {
        const std::vector<Node*> opts = select_options();
        for (Node* o : opts) o->_form_state.reset();
    }
    std::string error = _form_state ? std::move(_form_state->custom_error) : std::string(); // a reset leaves it
    _form_state.reset();
    if (!error.empty()) (_form_state = std::make_unique<FormControlState>())->custom_error = std::move(error);
    select_text(SIZE_MAX, SIZE_MAX);
    if (auto* deps = style_deps(this)) {
        deps->state_changed(*this, StyleState::Checked);
        deps->state_changed(*this, StyleState::Value);
    }
}

void Node::set_custom_states(std::vector<std::string> states) {
    if (!custom) custom = std::make_unique<CustomElementState>();
    custom->states = std::move(states);
    if (auto* deps = style_deps(this)) deps->state_changed(*this, StyleState::Custom);
}

Document::Document() : _table(std::make_shared<NodeTable>()) {
    _table->page = this;
    root = std::make_unique<Node>();
    root->type = NodeType::Document;
    root->connected = true;
    adopt_one(root.get());
}

Document::~Document() {
    root.reset();
    Document* heir = (_table->page != this) ? _table->page : nullptr;
    // Script may still hold detached nodes: the page inherits them, or they become ownerless.
    if (_owned) {
        _table->nodes.for_each([&](uint32_t, Node* n) {
            if (n->owner_doc != this) return;
            if (heir) heir->adopt_one(n);
            else release(n);
        });
    }
    if (_table->page == this) _table->page = nullptr;
}

void Document::adopt(Node* subtree) {
    if (!subtree) return;
    if (subtree->children.empty() && !subtree->shadow_root && !subtree->template_content) {
        adopt_one(subtree);
        return;
    }
    walk_nodes(subtree, true, [this](Node* n) { adopt_one(n); });
}

std::unique_ptr<Node> Document::clone(const Node& src, bool deep, const std::function<void(const Node&, Node&)>& each) {
    const auto copy_one = [&](const Node& from) {
        auto copy = std::make_unique<Node>();
        copy->type = from.type;
        copy->tag = from.tag;
        copy->ns = from.ns;
        copy->text = from.text;
        copy->attrs = from.attrs;
        if (from.names) copy->names = std::make_unique<Node::Names>(*from.names);
        copy->script_started = from.script_started;
        adopt(copy.get());
        if (each) each(from, *copy);
        if (copy->is_element() && defined_custom_elements.count(copy->tag)) copy->custom_defined = true;
        return copy;
    };
    auto top = copy_one(src);
    std::vector<std::pair<const Node*, Node*>> work;
    if (deep) work.emplace_back(&src, top.get());
    while (!work.empty()) {
        const auto [from, to] = work.back();
        work.pop_back();
        if (from->is_element() && from->tag == "template" && from->template_content) {
            to->template_content = copy_one(*from->template_content);
            to->template_content->template_host = to;
            work.emplace_back(from->template_content.get(), to->template_content.get());
        }
        for (const auto& ch : from->children) work.emplace_back(ch.get(), to->append_child(copy_one(*ch)));
    }
    return top;
}

void Document::adopt_one(Node* n) {
    Document* old = n->owner_doc;
    if (old == this) return;
    if (n->in_page_objects) leave_page_objects(n);
    LivePoint* const points = LivePoints::take(*n);
    if (old && old->_table == _table) old->forget(n);
    else if (old) old->release(n);
    n->owner_doc._doc = this;
    n->dirty_style_subtree = n->dirty_style_self = n->dirty_style_kids = n->dirty_style_listed = false; // the list was that of the other document
    ++_owned;
    if (n->id == 0) {
        n->id._v = _table->next_id++;
        _table->nodes.set(n->id, n);
    }
    LivePoints::give(*n, points);
    if (n->iframe_doc) n->iframe_doc->join_page(*this);
    if (n->iframe_doc || (n->is_element() && n->tag == "iframe")) _has_iframes = true;
    if (n->is_element() && n->tag == "selectedcontent") has_selected_content = true;
    note_loose_image(n);
}

void Document::forget(Node* n) {
    if (focused_node == n) focused_node = nullptr;
    if (n->connected && !named_members.empty()) note_named(*n, false);
    if (_id_map_valid && n->is_element() && !n->id_attr().empty()) {
        auto it = _id_map.find(n->id_attr());
        if (n->connected || (it != _id_map.end() && it->second == n)) _id_map_valid = false;
    }
    --_owned;
}

void Document::release(Node* n) {
    if (!n || n->owner_doc != this) return;
    if (n == _base) _base_known = false;
    if (n == _title) _title_known = false;
    if (_table->page && _table->page->on_node_destroyed) _table->page->on_node_destroyed(n);
    LivePoints::drop(*n);
    forget(n);
    _table->nodes.set(n->id, nullptr);
    n->id._v = 0;
    n->owner_doc._doc = nullptr;
}

void Document::join_page(Document& page) {
    if (_table == page._table) return;
    const std::shared_ptr<NodeTable> from = _table;
    const std::shared_ptr<NodeTable> to = page._table;
    from->moved_by = to->next_id - 1;
    from->nodes.for_each([&](uint32_t id, Node* n) {
        n->owner_doc->_table = to;
        n->id._v = id + from->moved_by;
        to->nodes.set(n->id, n);
    });
    to->next_id += from->next_id - 1;
    from->nodes = {};
    from->page = nullptr;
    from->moved_to = to;
    _table = to;
}

void Document::mark_dirty() {
    dirty_style = dirty_layout = dirty_paint = true;
    stylesheets_dirty = resources_dirty = true;
    has_subtree_dirty_style = false;
}

void Document::mark_style_dirty(Node* subtree, bool mark_layout) {
    if (!subtree || subtree == root.get()) {
        dirty_style = true;
        if (mark_layout) dirty_layout = true;
        dirty_paint = true;
        return;
    }
    note_dirty_subtree(subtree);
    if (mark_layout) dirty_layout = true;
    dirty_paint = true;
}

void Document::note_dirty_subtree(Node* n) {
    if (!has_subtree_dirty_style) forget_dirty_subtrees(); // a restyle of the whole document did those
    n->dirty_style_subtree = true;
    list_dirty(n);
}

void Document::note_dirty_self(Node* n) {
    if (!has_subtree_dirty_style) forget_dirty_subtrees();
    n->dirty_style_self = true;
    list_dirty(n);
}

void Document::note_dirty_kids(Node* n) {
    if (!has_subtree_dirty_style) forget_dirty_subtrees();
    n->dirty_style_kids = true;
    list_dirty(n);
}

// Below another one that came it needs no place in the list
void Document::note_connected(Node* n) {
    if (n->parent && n->parent->is_element() && n->parent->dirty_style_subtree) n->dirty_style_subtree = true;
    else note_dirty_subtree(n);
}

void Document::list_dirty(Node* n) {
    has_subtree_dirty_style = true;
    if (n->dirty_style_listed) return;
    n->dirty_style_listed = true;
    _dirty_subtrees.emplace_back(n);
}

void Document::mark_own_style_dirty(Node* n) {
    note_dirty_self(n);
    dirty_paint = true;
}

std::vector<Node*> Document::dirty_subtrees() const {
    std::vector<Node*> out;
    std::unordered_map<const Node*, bool> inside; // whether a node is in one of the subtrees
    std::vector<const Node*> way;
    for (const NodeRef& ref : _dirty_subtrees) {
        Node* const n = ref.get();
        if (!n || n->owner_doc != this || !n->connected || !awaits_style(n)) continue;
        bool found = false;
        way.clear();
        for (const Node* p = n->parent ? n->parent : n->shadow_host; p; p = p->parent ? p->parent : p->shadow_host) {
            if (const auto it = inside.find(p); it != inside.end()) found = it->second;
            else if (p->dirty_style_subtree && p->dirty_style_listed) found = true;
            else {
                way.push_back(p);
                continue;
            }
            break;
        }
        for (const Node* p : way) inside.emplace(p, found);
        if (!found) out.push_back(n);
    }
    return out;
}

void Document::svg_changed(const Node* n) {
    ++_svg_gen;
    if (!_svg_hashes.of.empty()) for (; n; n = n->parent) _svg_hashes.of.erase(n->id);
}

void Document::forget_dirty_subtrees() {
    for (const NodeRef& ref : _dirty_subtrees)
        if (Node* n = ref.get(); n && n->owner_doc == this) n->dirty_style_subtree = n->dirty_style_self = n->dirty_style_kids = n->dirty_style_listed = false;
    _dirty_subtrees.clear();
}

void Document::mark_paint_dirty() {
    dirty_paint = true;
}

static bool in_shadow_tree(const Node* n) {
    while (n && !n->shadow_host) n = n->parent;
    return n != nullptr;
}

void Document::mark_stylesheets_dirty(const Node* changed) {
    stylesheets_dirty = true;
    dirty_style.by_sheets();
    dirty_layout.by_sheets();
    if (in_shadow_tree(changed)) dirty_style = dirty_layout = true;
    dirty_paint = true;
}

void Document::mark_layout_dirty(const Node* n, bool own_style) {
    dirty_layout.by_nodes();
    dirty_paint = true;
    note_layout_change(n, own_style);
    if (!own_style || !n) return;
    const_cast<Node*>(n)->layout_mark = layout_round | 1u;
    style_round = layout_round;
}

void Document::note_layout_change(const Node* n, bool own_style) {
    const Node* from = nullptr;
    for (; n; from = n, n = n->parent ? n->parent : n->shadow_host) {
        if (n->shadow_root && from != n->shadow_root.get() && (from || !own_style)) dirty_layout = true; // slots show these children, in boxes that have no mark
        if (layout_changed(n)) break;
        const_cast<Node*>(n)->layout_mark = layout_round;
    }
}

void Node::note_children_changed() {
    if (connected && owner_doc) owner_doc->note_layout_change(this);
}

void Document::mark_resources_dirty() {
    resources_dirty = true;
    dirty_layout = true;
    dirty_paint = true;
}

bool is_css_style(const Node& n) {
    const std::string_view type = n.tag == "style" ? n.attr("type") : std::string_view();
    return n.tag == "style" && (type.empty() || ascii_ieq(type, "text/css"));
}

bool Sandbox::allows(std::string_view token) const {
    if (!active) return true;
    for (std::string_view t : split_ws(tokens))
        if (ascii_ieq(t, token)) return true;
    return false;
}

Sandbox sandbox_of(const Node& frame) {
    Sandbox own{frame.has_attr("sandbox"), std::string(frame.attr("sandbox"))};
    const Document* doc = frame.owner_doc;
    if (!doc || !doc->sandbox.active) return own;
    if (!own.active) return doc->sandbox;
    std::string both;
    for (std::string_view t : split_ws(own.tokens))
        if (doc->sandbox.allows(t)) both.append(both.empty() ? "" : " ").append(t);
    return {true, std::move(both)};
}

bool sandbox_allows(const Node& frame, std::string_view token) { return sandbox_of(frame).allows(token); }

namespace {

bool in_hidden_head(const Node* n) {
    while (n && n->tag != "head") n = n->parent;
    return n && n->not_shown;
}

// A layout for a change of this node. Lists are shown by other nodes
void need_layout(Document* doc, const Node* target) {
    const Node* const e = target->is_element() ? target : target->parent;
    if (!e || e->tag == "option" || e->tag == "optgroup") doc->dirty_layout = true;
    else doc->mark_layout_dirty(e);
}

enum class Changed { All, Children, Attribute, OwnAttribute }; // Children: nodes or text in it came or went. OwnAttribute: nothing below it reads that

void mark_mutated(Document* doc, Node* target, bool affects_style, bool affects_layout, Changed what) {
    if (!target->connected) return; // No-op for detached subtrees & <template> content
    if (target->owner_doc && target->owner_doc != doc) {
        mark_mutated(target->owner_doc, target, affects_style, affects_layout, what);
        doc->dirty_paint = true;
        return;
    }
    if (doc->auto_directions) text_direction_changed(*target);
    if (const Node* e = target->is_element() ? target : target->parent; e && namespace_of(e) == Node::Ns::Svg) doc->svg_changed(e); // known from the first time on
    if (is_stylesheet_node(target->is_element() ? target : target->parent)) {
        doc->mark_stylesheets_dirty(target);
        return;
    }
    if (!affects_style && in_hidden_head(target)) return; // like a new title
    if (is_resource_node(target) || (target->is_element() && target->tag == "script")) doc->resources_dirty = true;
    if (doc->stylesheets_dirty) {
        doc->dirty_style.by_sheets();
        doc->dirty_layout.by_sheets();
    }
    if (affects_style) {
        Node* scope = target;
        if (!scope->is_element() && !scope->is_document()) scope = scope->parent;
        if (scope && (what == Changed::All || what == Changed::Children))
            if (auto* deps = style_deps(scope)) deps->structure_changed(*scope);
        // Slots, pictures of SVG and counters pass on more than styles do
        const bool kids = what == Changed::Children && scope && scope->is_element() && !scope->shadow_root && scope->tag != "slot" && !doc->orders_content && namespace_of(scope) != Node::Ns::Svg;
        if (scope && scope->shadow_host) scope = scope->shadow_host;
        if (kids) {
            doc->note_dirty_kids(scope);
            doc->dirty_paint = true;
        } else if (what == Changed::OwnAttribute && scope == target) doc->mark_own_style_dirty(scope);
        else doc->mark_style_dirty(scope, false);
        if (affects_layout) need_layout(doc, target);
    } else {
        if (affects_layout) need_layout(doc, target);
        doc->dirty_paint = true;
    }
}

// Attributes of HTML that layout, painting, presentational hints, form controls or the loading of pictures and frames read
bool is_read_attribute(std::string_view name) {
    static const auto* names = new std::unordered_set<std::string_view>{
        "align", "alt", "autoplay", "background", "bgcolor", "border", "bordercolor", "bottommargin", "cellpadding", "cellspacing", "charset", "checked", "clear", "color",
        "cols", "colspan", "contenteditable", "controls", "crossorigin", "data", "data-resolved-src", "data-src", "data-srcset", "dir", "disabled", "exportparts", "face",
        "for", "form", "frame", "frameborder", "height", "hidden", "high", "href", "hspace", "http-equiv", "inert", "is", "kind", "label", "lang", "leftmargin", "list",
        "loading", "loop", "low", "marginheight", "marginwidth", "max", "maxlength", "media", "min", "minlength", "multiple", "muted", "name", "noshade", "nowrap", "open",
        "optimum", "part", "pattern", "placeholder", "popover", "poster", "preload", "readonly", "referrerpolicy", "rel", "required", "reversed", "rightmargin", "rows",
        "rowspan", "sandbox", "scrolling", "selected", "size", "sizes", "slot", "span", "src", "srcdoc", "srcset", "start", "step", "style", "summary", "text", "topmargin",
        "type", "usemap", "valign", "value", "vspace", "width", "wrap"};
    return names->find(name) != names->end();
}

// Of those: no element inside has hints from it, as the cells of a table have from that
bool only_own_style_reads(std::string_view name) {
    static constexpr std::string_view kOwn[] = {"alt", "checked", "hidden", "href", "placeholder", "sizes", "src", "srcset", "style", "value"};
    return std::binary_search(std::begin(kOwn), std::end(kOwn), std::string_view(ascii_lower(name)));
}

bool only_selectors_read(const Node* n, std::string_view name) {
    if (in_svg(n)) return false; // references by id, and attributes of its own
    if (ascii_ieq(name, "content")) return n->tag != "meta"; // color-scheme of the page
    return !is_read_attribute(ascii_lower(name));
}

} // namespace

void mark_dom_mutated(Document* doc, Node* target, bool affects_style, bool affects_layout) {
    if (!doc) return;
    if (target) return mark_mutated(doc, target, affects_style, affects_layout, Changed::All);
    ++doc->_svg_gen;
    doc->_svg_hashes.of.clear();
    if (affects_style) {
        doc->dirty_style = true;
        doc->has_subtree_dirty_style = false;
    }
    if (affects_layout) doc->dirty_layout = true;
    doc->dirty_paint = true;
}

void mark_children_mutated(Document* doc, Node* target, bool affects_style) {
    if (doc && target) mark_mutated(doc, target, affects_style, true, Changed::Children);
}

void mark_attr_mutated(Document* doc, Node* target, std::string_view name, bool affects_layout) {
    if (!doc || !target || !target->connected) return;
    Document* own = target->owner_doc ? static_cast<Document*>(target->owner_doc) : doc;
    if (own->selector_deps && !is_stylesheet_node(target) && only_selectors_read(target, name)) {
        if (own != doc && own->needs_style_recompute()) doc->dirty_paint = true;
        return;
    }
    // Restyling finds out whether these need a layout
    if (ascii_ieq(name, "style") || ascii_ieq(name, "lang") || ascii_ieq(name, "dir")) affects_layout = in_svg(target);
    mark_mutated(doc, target, true, affects_layout, !in_svg(target) && only_own_style_reads(name) ? Changed::OwnAttribute : Changed::Attribute);
    // Assignment to another slot changes what nodes elsewhere inherit
    if (ascii_ieq(name, "slot") && target->parent && target->parent->shadow_root) own->mark_style_dirty(target->parent);
    if (target->tag == "slot" && ascii_ieq(name, "name")) {
        for (Node* p = target->parent; p; p = p->parent)
            if (p->shadow_host) { own->mark_style_dirty(p->shadow_host); break; }
    }
}

Node* find_title(Node* root) {
    return find_in_tree(root, false, [](const Node* n) {
        if (!n->is_element() || n->tag != "title") return false;
        const Node* up = n->parent; // an <svg> has others
        while (up && up->tag != "svg" && up->tag != "math") up = up->parent;
        return !up;
    });
}

std::string title_text(const Node* title) {
    std::string text;
    if (title) for (const auto& ch : title->children) if (ch->type == NodeType::Text) text += ch->text;
    return collapse_whitespace(trim_view(text));
}

Node* Document::title_element() const {
    if (!std::exchange(_title_known, true)) _title = find_title(root.get());
    return _title;
}

std::string Document::title() const { return title_text(title_element()); }

Node* Document::base_element() const {
    if (!_base_known) {
        _base = find_in_tree(root.get(), false, [](const Node* n) {
            return n->is_element() && n->tag == "base" && n->has_attr_lower("href");
        });
        _base_known = true;
    }
    return _base;
}

void Document::_invalidate_id_map() const {
    _id_map_valid = false;
}

void Document::_on_id_changed(Node* n, std::string_view old_id, std::string_view new_id) const {
    if (!_id_map_valid || !n || !n->is_element()) return;
    if (!old_id.empty()) {
        auto cit = _id_counts.find(old_id);
        if (cit != _id_counts.end()) {
            if (cit->second <= 1u) {
                auto mit = _id_map.find(old_id);
                if (mit != _id_map.end() && mit->second == n) {
                    _id_map.erase(mit);
                    _id_counts.erase(cit);
                }
            } else {
                // Duplicate IDs existed; rebuild lazily to preserve first-in-tree-order semantics
                _id_map_valid = false;
                return;
            }
        }
    }
    if (!new_id.empty() && n->connected) {
        auto cit = _id_counts.find(new_id);
        if (cit == _id_counts.end()) {
            std::string key(new_id);
            _id_map.emplace(key, n);
            _id_counts.emplace(std::move(key), 1u);
        } else {
            // Multiple elements share this ID; rebuild lazily to guarantee tree order
            _id_map_valid = false;
        }
    }
}

void Document::_on_subtree_attached(Node* subtree) const {
    walk_nodes(subtree, false, [this](Node* n) {
        if (!_id_map_valid) return false;
        if (n->is_element()) {
            std::string_view id = n->id_attr();
            if (!id.empty()) _on_id_changed(n, {}, id);
        }
        return _id_map_valid;
    });
}

void Document::_on_subtree_detached(Node* subtree) const {
    walk_nodes(subtree, false, [this](Node* n) {
        if (!_id_map_valid) return false;
        if (n->is_element()) {
            std::string_view id = n->id_attr();
            if (!id.empty()) _on_id_changed(n, id, {});
        }
        return _id_map_valid;
    });
}

std::vector<NodeRef> node_path(Node* leaf) {
    std::vector<NodeRef> path;
    for (Node* p = leaf; p; p = p->parent ? p->parent : p->shadow_host) path.emplace_back(p);
    return path;
}

void move_path_state(std::vector<NodeRef>& path, std::vector<NodeRef> to, StyleState state) {
    std::unordered_set<const Node*> keep;
    for (Node* p : to) {
        if (!p) continue;
        keep.insert(p);
        set_state(p, state, true);
    }
    for (Node* p : path)
        if (p && !keep.count(p)) set_state(p, state, false);
    path = std::move(to);
}

void Document::set_focused(Node* node) {
    if (node == focused_node) return;
    Node* const old = focused_node;
    focused_node = node;
    if (old) set_state(old, StyleState::Focus, false);
    if (node) {
        node->focus_visible = !pointer_input || is_text_editable_input(node) || is_contenteditable(node);
        set_state(node, StyleState::Focus, true);
    }
    std::vector<NodeRef> path = node_path(node), hosts;
    for (Node* p : path) {
        if (!p->shadow_host) continue;
        p->shadow_host->focus_visible = false;
        hosts.emplace_back(p->shadow_host);
    }
    move_path_state(_focus_hosts, std::move(hosts), StyleState::Focus);
    move_path_state(_focus_path, std::move(path), StyleState::FocusWithin);
    dirty_layout = true; // carets and control borders
    dirty_paint = true;
}

void Document::set_top_layer(Node* node, bool on) {
    if (on) node->top_order = ++top_order;
    if (node->tag == "dialog") {
        modal_dialogs.erase(std::remove_if(modal_dialogs.begin(), modal_dialogs.end(), [&](const NodeRef& d) { return !d || d == node; }), modal_dialogs.end());
        if (on) modal_dialogs.emplace_back(node);
    }
    if (on != node->top_layer && node->connected) dirty_layout = dirty_paint = true;
    set_state(node, StyleState::TopLayer, on);
}

void Document::set_transition_types(std::unique_ptr<std::vector<std::string>> types) {
    transition_types = std::move(types);
    if (Node* const el = document_element()) if (auto* deps = style_deps(el)) deps->state_changed(*el, StyleState::Transition);
}

void Document::set_fullscreen(Node* node, bool on) {
    set_state(node, StyleState::Fullscreen, on);
    if (!node->is_document_element()) set_top_layer(node, on);
    else if (node->connected) dirty_layout = dirty_paint = true;
}

void Document::set_picture_failed(Node* img, bool failed) { set_state(img, StyleState::Picture, failed); }

void Document::define_custom_element(std::string_view tag) {
    std::string low = ascii_lower(tag);
    if (low.empty()) return;
    if (!defined_custom_elements.insert(low).second) return;
    walk_nodes(root.get(), true, [&](Node* n) {
        if (n->is_element() && n->tag == low) set_state(n, StyleState::Defined, true);
    });
}

std::unique_ptr<Node> Document::create_element(std::string_view tag) {
    auto n = std::make_unique<Node>();
    n->type = NodeType::Element;
    if (is_all_lower_ascii(tag)) n->tag.assign(tag.data(), tag.size());
    else n->tag = ascii_lower(tag);
    if (!defined_custom_elements.empty() && defined_custom_elements.count(n->tag)) n->custom_defined = true;
    adopt_one(n.get());
    return n;
}

std::unique_ptr<Node> Document::create_text(std::string_view text) {
    auto n = std::make_unique<Node>();
    n->type = NodeType::Text;
    n->text = std::string(text);
    adopt_one(n.get());
    return n;
}

std::unique_ptr<Node> Document::create_comment(std::string_view text) {
    auto n = std::make_unique<Node>();
    n->type = NodeType::Comment;
    n->text = std::string(text);
    adopt_one(n.get());
    return n;
}

std::unique_ptr<Node> Document::create_instruction(std::string_view target, std::string_view data) {
    auto n = std::make_unique<Node>();
    n->type = NodeType::ProcessingInstruction;
    n->text = std::string(data);
    n->attrs.emplace_back("target", target);
    adopt_one(n.get());
    return n;
}

std::unique_ptr<Node> Document::create_doctype(std::string_view name, std::string_view public_id,
                                               std::string_view system_id) {
    auto n = std::make_unique<Node>();
    n->type = NodeType::DocumentType;
    n->tag = name;
    if (!public_id.empty()) n->attrs.emplace_back("public", public_id);
    if (!system_id.empty()) n->attrs.emplace_back("system", system_id);
    adopt_one(n.get());
    return n;
}

Node* find_assigned_slot(const Node* host, const Node* child) {
    if (!host || !host->shadow_root || !child || !(child->is_element() || child->is_text())) return nullptr;
    const std::string_view name = child->is_element() ? child->attr("slot") : std::string_view();
    return find_in_tree(host->shadow_root.get(), false, [&](const Node* n) { return n->is_element() && n->tag == "slot" && n->attr("name") == name; });
}

DirAttr dir_attr(const Node& n) {
    if (const std::string* v = n.find_attr_lower("dir"))
        for (const auto& [name, dir] : {std::pair<std::string_view, DirAttr>{"ltr", DirAttr::Ltr}, {"rtl", DirAttr::Rtl}, {"auto", DirAttr::Auto}})
            if (ascii_ieq(*v, name)) return dir;
    return n.tag == "bdi" ? DirAttr::Auto : DirAttr::None;
}

// By the first letter that has a direction; isolates count here, other than in UAX 9
static utf8::Direction direction_by_letters(std::string_view text) {
    for (const char *p = text.data(), *end = p + text.size(); p < end;) {
        const utf8::Bidi b = utf8::bidi(utf8::take_wtf(p, end));
        if (b == utf8::Bidi::L) return utf8::Direction::Left;
        if (b == utf8::Bidi::R || b == utf8::Bidi::AL) return utf8::Direction::Right;
    }
    return utf8::Direction::Auto;
}

static bool without_direction(const Node& n) { // for the elements around it
    return n.tag == "script" || n.tag == "style" || n.tag == "textarea" || dir_attr(n) != DirAttr::None;
}

static const Node* host_of(const Node& n) { return n.tree_root()->shadow_host; }

static utf8::Direction direction_below(const Node& top) {
    for (const Node* n = &top;;) {
        utf8::Direction found = utf8::Direction::Auto;
        const bool skip = n != &top && n->is_element() && without_direction(*n);
        if (n->is_text()) found = direction_by_letters(n->text);
        else if (!skip && n != &top && n->tag == "slot" && host_of(*n)) return right_to_left(host_of(*n)) ? utf8::Direction::Right : utf8::Direction::Left;
        if (found != utf8::Direction::Auto) return found;
        if (!skip && !n->children.empty()) {
            n = n->children.front().get();
            continue;
        }
        while (n != &top && !n->next_sibling) n = n->parent;
        if (n == &top) return found;
        n = n->next_sibling;
    }
}

static utf8::Direction direction_by_text(const Node& top) {
    if (top.tag == "textarea") return direction_by_letters(top.get_control_value());
    if (top.tag == "input") {
        const InputType t = input_type(top);
        const bool text = t == InputType::Text || t == InputType::Hidden || t == InputType::Search || t == InputType::Tel || t == InputType::Url || t == InputType::Email ||
                          t == InputType::Password || t == InputType::Submit || t == InputType::Reset || t == InputType::Button;
        return text ? direction_by_letters(top.get_control_value()) : utf8::Direction::Auto;
    }
    const Node* const host = top.tag == "slot" ? host_of(top) : nullptr;
    if (!host) return direction_below(top);
    for (const auto& ch : host->children) { // what is shown in the slot
        if (find_assigned_slot(host, ch.get()) != &top || (ch->is_element() && without_direction(*ch))) continue;
        const utf8::Direction d = ch->is_text() ? direction_by_letters(ch->text) : direction_below(*ch);
        if (d != utf8::Direction::Auto) return d;
    }
    return utf8::Direction::Auto;
}

bool right_to_left(const Node* n) {
    for (; n; n = n->parent ? n->parent : n->shadow_host) {
        if (!n->is_element()) continue;
        const DirAttr dir = dir_attr(*n);
        if (dir == DirAttr::Auto) return direction_by_text(*n) == utf8::Direction::Right;
        if (dir != DirAttr::None) return dir == DirAttr::Rtl;
        if (n->tag == "input" && input_type(*n) == InputType::Tel) return false;
    }
    return false;
}

void note_auto_direction(const Node& n) {
    n.auto_dir = true;
    n.auto_rtl = right_to_left(&n);
    if (n.owner_doc) static_cast<Document*>(n.owner_doc)->auto_directions = true;
}

void text_direction_changed(Node& changed) {
    const auto check = [](Node& n) {
        if (!n.auto_dir || !n.owner_doc || n.auto_rtl == right_to_left(&n)) return;
        static const std::string kAuto = "auto";
        if (auto* deps = style_deps(&n)) deps->attr_changed(n, "dir", nullptr, &kAuto); // for :dir()
        static_cast<Document*>(n.owner_doc)->mark_style_dirty(&n);
    };
    for (Node* n = &changed; n; n = n->parent ? n->parent : n->shadow_host) {
        check(*n);
        if (Node* const slot = n->parent && n->parent->shadow_root ? find_assigned_slot(n->parent, n) : nullptr) check(*slot);
    }
}

Node* Document::doctype() const {
    for (const auto& child : root->children)
        if (child->type == NodeType::DocumentType) return child.get();
    return nullptr;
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

const std::unordered_map<std::string, Node*, StringViewHash, StringViewEq>& Document::id_index() const {
    if (_id_map_valid) return _id_map;
    _id_map.clear();
    _id_counts.clear();
    walk_nodes(root.get(), false, [this](Node* n) {
        if (!n->is_element()) return;
        std::string_view id = n->id_attr();
        if (id.empty()) return;
        auto cit = _id_counts.find(id);
        if (cit != _id_counts.end()) {
            ++cit->second;
            return;
        }
        _id_map.emplace(std::string(id), n);
        _id_counts.emplace(std::string(id), 1u);
    });
    _id_map_valid = true;
    return _id_map;
}

Node* Document::get_element_by_id(std::string_view id) const {
    if (!root || id.empty()) return nullptr;
    const auto& index = id_index();
    auto it = index.find(id);
    return (it != index.end()) ? it->second : nullptr;
}

bool Document::is_unique_id(std::string_view id) const {
    if (!root || id.empty()) return true;
    id_index();
    auto cit = _id_counts.find(id);
    return cit == _id_counts.end() || cit->second <= 1u;
}

Node* Document::find_by_node_id(uint32_t nid) const {
    Node* n = _table->nodes.get(nid);
    // The page also resolves nodes that belong to its frames.
    return (n && (n->owner_doc == this || _table->page == this)) ? n : nullptr;
}

std::vector<Node*> Document::get_elements_by_tag(std::string_view tag) const {
    std::vector<Node*> out;
    const std::string low = ascii_lower(tag);
    walk_nodes(root.get(), false, [&](Node* n) {
        if (n->is_element() && (low == "*" || n->tag == low)) out.push_back(n);
    });
    return out;
}

std::vector<Node*> Document::get_elements_by_class(std::string_view cls) const {
    std::vector<Node*> out;
    walk_nodes(root.get(), false, [&](Node* n) {
        if (n->is_element() && n->has_class(cls)) out.push_back(n);
    });
    return out;
}

} // namespace brwsr
