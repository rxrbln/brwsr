// Places in the DOM that follow its changes: the ends of live ranges and of selections (DOM 5.5)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "html/live_point.h"
#include "html/dom.h"
#include "html/form_values.h"

#include <algorithm>
#include <string>
#include <vector>

namespace brwsr {

namespace {

bool is_data(const Node& n) { return n.type == NodeType::Text || n.type == NodeType::Comment; }

// The nodes below `top` at which there are points, with itself if wanted
std::vector<Node*> with_points(Node& top, bool itself) {
    std::vector<Node*> out;
    const Document* doc = top.owner_doc;
    if (!doc || doc->_live_points.empty()) return out;
    if (itself && top.live_points) out.push_back(&top);
    // Whichever is less: to look through the tree, or to look where each point is
    size_t left = doc->_live_points.size() * 4 + 16;
    const size_t own = out.size();
    for (Node* n = &top; left; --left) {
        if (!n->children.empty()) n = n->children.front().get();
        else {
            while (n != &top && !n->next_sibling) n = n->parent;
            if (n == &top) return out;
            n = n->next_sibling;
        }
        if (n->live_points) out.push_back(n);
    }
    out.resize(own);
    for (const auto& kv : doc->_live_points) {
        const Node* n = kv.first->parent;
        while (n && n != &top) n = n->parent;
        if (n) out.push_back(const_cast<Node*>(kv.first));
    }
    return out;
}

} // namespace

LivePoint& LivePoint::operator=(const LivePoint& o) {
    if (this == &o) return *this;
    if (_unit == o._unit) place(o._node, o._before, o._at);
    else set(o._node, !o._node || !is_data(*o._node) ? o.offset() : _unit == Unit::Bytes ? byte_of_unit(o._node->text, static_cast<double>(o._at)) : utf16_units(std::string_view(o._node->text).substr(0, o._at)));
    return *this;
}

size_t LivePoint::offset() const {
    if (!_node) return 0;
    return is_data(*_node) ? _at : _before ? _node->children.index_of(_before) + 1 : 0;
}

void LivePoint::set(Node* node, size_t offset) {
    if (!node) return place(nullptr, nullptr, 0);
    if (is_data(*node)) {
        const size_t bytes = node->text.size();
        // A unit has at most three bytes, so only what is near the end needs a count
        const size_t end = _unit == Unit::Bytes || offset <= bytes / 3 ? bytes : utf16_units(node->text);
        return place(node, nullptr, std::min(offset, end));
    }
    offset = std::min(offset, node->children.size());
    place(node, offset ? node->children[offset - 1].get() : nullptr, 0);
}

void LivePoint::place(Node* node, Node* before, size_t at) {
    unlink();
    _node = node;
    _before = before;
    _at = at;
    link();
}

void LivePoint::link() {
    Node* n = _before ? _before : _node;
    if (!n || !n->owner_doc) {
        _node = _before = nullptr;
        return;
    }
    LivePoint*& first = n->owner_doc->_live_points[n];
    if (first) first->_prev = this;
    _next = first;
    first = this;
    n->live_points = true;
}

void LivePoint::unlink() {
    if (_prev) _prev->_next = _next;
    else if (Node* n = _before ? _before : _node) {
        auto& all = n->owner_doc->_live_points;
        if (_next) all[n] = _next;
        else {
            all.erase(n);
            n->live_points = false;
        }
    }
    if (_next) _next->_prev = _prev;
    _prev = _next = nullptr;
}

void LivePoints::move(Node& at, Node& node, Node* before) {
    LivePoint* const first = take(at);
    LivePoint* last = nullptr;
    for (LivePoint* p = first; p; p = p->_next) {
        p->_node = &node;
        p->_before = before;
        p->_at = 0;
        last = p;
    }
    Node& to = before ? *before : node;
    LivePoint*& there = to.owner_doc->_live_points[&to];
    last->_next = there;
    if (there) there->_prev = last;
    there = first;
    to.live_points = true;
}

void LivePoints::leave(Node& n) {
    for (Node* at : with_points(n, true)) move(*at, *n.parent, n.prev_sibling);
}

void LivePoints::leave_children(Node& n) {
    for (Node* at : with_points(n, false)) move(*at, n, nullptr);
}

void LivePoints::text_changes(Node& n, std::string_view next, const TextChange& change) {
    if (!n.live_points) return;
    for (LivePoint* p = n.owner_doc->_live_points.find(&n)->second; p; p = p->_next) {
        if (p->_node != &n) continue; // it is behind this text
        const bool bytes = p->_unit == LivePoint::Unit::Bytes;
        size_t unit = bytes ? utf16_units(std::string_view(n.text).substr(0, p->_at)) : p->_at;
        if (unit <= change.from) continue;
        unit = unit - change.from <= change.count ? change.from : unit - change.count + change.added;
        p->_at = bytes ? byte_of_unit(next, static_cast<double>(unit)) : unit;
    }
}

void LivePoints::split(Node& text, size_t unit, Node& rest) {
    if (!text.live_points) return;
    const size_t byte = byte_of_unit(text.text, static_cast<double>(unit));
    for (LivePoint *p = text.owner_doc->_live_points.find(&text)->second, *next; p; p = next) {
        next = p->_next;
        const size_t at = p->_unit == LivePoint::Unit::Bytes ? byte : unit;
        if (p->_before == &text) p->place(p->_node, &rest, 0);
        else if (p->_at > at) p->place(&rest, nullptr, p->_at - at);
    }
}

void LivePoints::join(Node& text, size_t unit, Node& from) {
    const size_t byte = text.live_points || from.live_points ? byte_of_unit(text.text, static_cast<double>(unit)) : 0;
    for (Node* n : {&text, &from}) {
        if (!n->live_points) continue;
        for (LivePoint *p = n->owner_doc->_live_points.find(n)->second, *next; p; p = next) {
            next = p->_next;
            const size_t at = p->_unit == LivePoint::Unit::Bytes ? byte : unit;
            if (n == &text ? p->_before == n : p->_node == n) p->place(&text, nullptr, n == &text ? at : at + p->_at);
        }
    }
}

void LivePoints::drop(Node& n) {
    while (n.live_points) n.owner_doc->_live_points.find(&n)->second->place(nullptr, nullptr, 0);
}

LivePoint* LivePoints::take(Node& n) {
    if (!n.live_points) return nullptr;
    const auto it = n.owner_doc->_live_points.find(&n);
    LivePoint* first = it->second;
    n.owner_doc->_live_points.erase(it);
    n.live_points = false;
    return first;
}

void LivePoints::give(Node& n, LivePoint* first) {
    if (!first) return;
    n.owner_doc->_live_points[&n] = first;
    n.live_points = true;
}

int compare_points(const Node* a, size_t a_offset, const Node* b, size_t b_offset) {
    if (!a || !b) return a ? 1 : b ? -1 : 0;
    if (a == b) return a_offset < b_offset ? -1 : a_offset > b_offset;
    const auto depth = [](const Node* n) {
        size_t d = 0;
        while ((n = n->parent)) ++d;
        return d;
    };
    size_t da = depth(a), db = depth(b);
    const Node *in_a = nullptr, *in_b = nullptr; // the children through which the ways went
    for (; da > db; --da) in_a = a, a = a->parent;
    for (; db > da; --db) in_b = b, b = b->parent;
    for (; a != b; in_a = a, in_b = b, a = a->parent, b = b->parent)
        if (!a->parent || !b->parent) return 0;
    if (!in_a) return a_offset <= a->children.index_of(in_b) ? -1 : 1;
    if (!in_b) return a->children.index_of(in_a) < b_offset ? -1 : 1;
    return a->children.index_of(in_a) < a->children.index_of(in_b) ? -1 : 1;
}

bool same_tree(const Node* a, const Node* b) {
    while (a->parent) a = a->parent;
    while (b->parent) b = b->parent;
    return a == b;
}

} // namespace brwsr
