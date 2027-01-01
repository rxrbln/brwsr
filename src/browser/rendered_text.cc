// The text of an element as rendered, for innerText: HTML 3.2.7; also of a selection
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/rendered_text.h"

#include "core/str.h"
#include "html/dom.h"
#include "layout/layout.h"

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

namespace {

// Elements whose children are no content of the page
bool is_replaced(std::string_view tag) {
    for (const std::string_view t : {"img", "input", "textarea", "iframe", "audio", "video", "canvas", "object", "embed", "progress", "meter"})
        if (tag == t) return true;
    return false;
}

bool is_block(const ComputedStyle& st) {
    if (st.float_mode != FloatMode::None || st.position == Position::Absolute || st.position == Position::Fixed) return true;
    switch (st.display) {
        case Display::Block: case Display::Flex: case Display::Grid: case Display::Table: case Display::ListItem: case Display::TableCaption: return true;
        default: return false;
    }
}

bool is_flexible(Display d) { return d == Display::Flex || d == Display::InlineFlex || d == Display::Grid || d == Display::InlineGrid; }

bool is_atomic(Display d) { return d == Display::InlineBlock || d == Display::InlineFlex || d == Display::InlineGrid; }

class TextCollector {
public:
    explicit TextCollector(const StyleMap& styles) : _styles(styles) {}

    bool collect(const Node& root) {
        const ComputedStyle* st = style_of(root);
        if (!st || root.tag == "option" || root.tag == "optgroup") return false;
        if (is_replaced(root.tag)) return true;
        push(root, *st, nullptr);
        while (!_levels.empty()) {
            Level& level = _levels.back();
            if (level.next >= level.end) {
                if (_space && _span && !_passed && _end.count(level.node) && line_goes_on(level)) add({}); // one between words
                if (_span && _end.count(level.node)) _passed = true;
                leave(level);
                _levels.pop_back();
            } else if (const Node* child = level.node->children[level.next++].get()) {
                if (level.closed && (!child->is_element() || child->tag != "summary")) continue;
                if (level.closed) level.next = level.end; // the first one only
                if (child->is_text()) add_text(part_of(*child), level);
                else if (child->is_element()) enter(*child, level);
            }
        }
        return true;
    }

    // Only what is in the span; gives the element to collect from
    const Node* limit(const TextSpan& span) {
        _span = &span;
        const auto path = [](const Node* n, size_t at, bool end, std::unordered_map<const Node*, size_t>& out) {
            if (!n->is_text()) out.emplace(n, at);
            for (const Node* up; (up = n->parent); n = up) {
                size_t i = 0;
                while (up->children[i].get() != n) ++i;
                out.emplace(up, i + end);
            }
        };
        path(span.start, span.from, false, _first);
        path(span.end, span.to, true, _end);
        const Node* root = span.start->is_text() ? span.start->parent : span.start;
        while (root && (!root->is_element() || !_end.count(root))) root = root->parent;
        if (span.start->is_text() && span.from) _line_start = false; // a space there is one between words
        return root;
    }

    std::string text;

private:
    struct Level {
        const Node* node;
        const ComputedStyle* style;
        size_t next = 0, end = 0; // children
        size_t table = 0, row = 0; // levels of the nearest ones
        int breaks = 0;
        bool block = false, atomic = false, flex = false, select = false, svg = false, shows_text = true;
        bool has_row = false, has_cell = false;
        bool closed = false; // <details> that shows its summary only
    };

    const ComputedStyle* style_of(const Node& n) const {
        const auto it = _styles.find(&n);
        return it == _styles.end() || it->second.display == Display::None ? nullptr : &it->second;
    }

    void push(const Node& n, const ComputedStyle& st, const Level* parent) {
        Level level{&n, &st};
        level.end = n.children.size();
        if (_span) {
            if (const auto it = _first.find(&n); it != _first.end()) level.next = it->second;
            if (const auto it = _end.find(&n); it != _end.end()) level.end = std::min(level.end, it->second);
        }
        if (parent) {
            level.table = parent->table;
            level.row = parent->row;
            level.svg = parent->svg;
            level.shows_text = parent->shows_text;
        }
        if (st.display == Display::Table) level.table = _levels.size();
        if (st.display == Display::TableRow) level.row = _levels.size();
        level.flex = st.display == Display::Contents ? parent && parent->flex
                   : is_flexible(st.display);
        level.closed = n.tag == "details" && !n.has_attr("open");
        level.select = n.tag == "select" || (parent && parent->select);
        if (level.select) level.shows_text = n.tag == "option";
        if (n.tag == "svg") {
            level.svg = true;
            level.shows_text = false;
        } else if (level.svg && (n.tag == "text" || n.tag == "foreignobject")) {
            level.shows_text = true;
        }
        _levels.push_back(level);
    }

    // Is anything on the line behind the end of the span, which is in this level
    bool line_goes_on(const Level& level) const {
        const auto has_word = [](std::string_view s) { return std::any_of(s.begin(), s.end(), [](char c) { return !is_ascii_space(c); }); };
        if (_span->end->is_text() && _span->end->parent == level.node && has_word(std::string_view(_span->end->text).substr(std::min(_span->to, _span->end->text.size())))) return true;
        const auto own_line = [&](const Node& n, const ComputedStyle& st) { // blocks, cells and the items of a flexible box
            const ComputedStyle* outer = n.parent ? style_of(*n.parent) : nullptr;
            return is_block(st) || st.display == Display::TableCell || st.display == Display::TableRow || (outer && is_flexible(outer->display));
        };
        const Node *up = level.node, *n = level.end < up->children.size() ? up->children[level.end].get() : nullptr;
        for (;;) {
            if (!n) { // behind its parent
                const ComputedStyle* st = up ? style_of(*up) : nullptr;
                if (!st || !up->parent || own_line(*up, *st) || is_atomic(st->display)) return false;
                n = up->next_sibling;
                up = up->parent;
                continue;
            }
            if (n->is_text()) {
                const ComputedStyle* st = style_of(*up);
                if (st && st->visible && has_word(n->text)) return true;
            } else if (const ComputedStyle* st = n->is_element() ? style_of(*n) : nullptr) {
                if (n->tag == "br" || own_line(*n, *st)) return false;
                if (is_replaced(n->tag) || is_atomic(st->display)) return true;
                if (!n->children.empty()) {
                    up = n;
                    n = n->children[0].get();
                    continue;
                }
            }
            n = n->next_sibling;
        }
    }

    std::string_view part_of(const Node& n) const {
        const std::string_view s = n.text;
        const size_t from = _span && _span->start == &n ? std::min(_span->from, s.size()) : 0, to = _span && _span->end == &n ? std::min(_span->to, s.size()) : s.size();
        return s.substr(from, std::max(from, to) - from);
    }

    void enter(const Node& n, const Level& parent) {
        const bool choice = parent.select && (n.tag == "option" || n.tag == "optgroup");
        const ComputedStyle* st = style_of(n);
        if (!st && (choice || parent.svg)) st = parent.style; // these have no styles of their own
        if (!st || (parent.select && !choice)) return;
        if (n.tag == "br") {
            if (st->visible) add_break('\n');
            return;
        }
        if (is_replaced(n.tag)) {
            if (is_block(*st) || parent.flex) require(1);
            else add({});
            return;
        }
        const bool inner = st->display != Display::Contents, block = choice || (parent.svg && n.tag == "text") || (inner && (is_block(*st) || parent.flex));
        if (st->visible && !block) {
            if (st->display == Display::TableRow && std::exchange(_levels[parent.table].has_row, true)) add_break('\n');
            if (st->display == Display::TableCell && std::exchange(_levels[parent.row].has_cell, true)) add_break('\t');
        }
        const int breaks = !st->visible ? 0 : n.tag == "p" ? 2 : block ? 1 : 0;
        const bool atomic = !block && is_atomic(st->display);
        if (block || breaks) require(breaks);
        if (atomic) {
            add({});
            _line_start = true;
        }
        push(n, *st, &parent);
        _levels.back().block = block || breaks;
        _levels.back().breaks = breaks;
        _levels.back().atomic = atomic;
    }

    void leave(const Level& level) {
        if (level.block) require(level.breaks);
        if (level.atomic) _space = _line_start = false;
    }

    // Before and after blocks: the largest number of a run counts, none at the start and at the end
    void require(int breaks) {
        _breaks = std::max(_breaks, breaks);
        _space = false;
        _line_start = true;
    }

    void add_break(char c) {
        _space = false;
        add({&c, 1});
        _line_start = true;
    }

    // With the space and the line breaks that wait for it
    void add(std::string_view s) {
        if (_breaks && !text.empty()) text.append(static_cast<size_t>(_breaks), '\n');
        _breaks = 0;
        if (_space) text += ' ';
        _space = _line_start = false;
        text += s;
    }

    void add_text(std::string_view raw, const Level& level) {
        const ComputedStyle& st = *level.style;
        if (raw.empty() || !st.visible || !level.shows_text) return;
        std::string changed;
        std::string_view s = raw;
        if (st.text_transform != TextTransform::None) s = changed = apply_text_transform(std::string(raw), st.text_transform);
        if (st.white_space == WhiteSpace::Pre || st.white_space == WhiteSpace::PreWrap) return add(s);
        for (size_t i = 0; i < s.size();) {
            if (s[i] == '\n' && st.white_space == WhiteSpace::PreLine) {
                add_break('\n');
                ++i;
            } else if (is_ascii_space(s[i])) {
                _space = !_line_start;
                ++i;
            } else {
                size_t end = i + 1;
                while (end < s.size() && !is_ascii_space(s[end])) ++end;
                add(s.substr(i, end - i));
                i = end;
            }
        }
    }

    const StyleMap& _styles;
    std::vector<Level> _levels;
    const TextSpan* _span = nullptr;
    std::unordered_map<const Node*, size_t> _first, _end; // for the nodes around the two points: the children between them
    int _breaks = 0;
    bool _space = false, _line_start = true, _passed = false; // the end of the span
};

} // namespace

bool rendered_text(const Node& root, const StyleMap& styles, std::string& out) {
    TextCollector collector(styles);
    if (!collector.collect(root)) return false;
    out = std::move(collector.text);
    return true;
}

bool rendered_text(const TextSpan& span, const StyleMap& styles, std::string& out) {
    TextCollector collector(styles);
    const Node* root = collector.limit(span);
    if (!root || !collector.collect(*root)) return false;
    out = std::move(collector.text);
    return true;
}

} // namespace brwsr
