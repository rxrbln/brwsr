// The text of an element as rendered, for innerText: HTML 3.2.7
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/rendered_text.h"

#include "core/str.h"
#include "html/dom.h"
#include "layout/layout.h"

#include <algorithm>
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
            if (level.next == level.node->children.size()) {
                leave(level);
                _levels.pop_back();
            } else if (const Node* child = level.node->children[level.next++].get()) {
                if (level.closed && (!child->is_element() || child->tag != "summary")) continue;
                if (level.closed) level.next = level.node->children.size(); // the first one only
                if (child->is_text()) add_text(child->text, level);
                else if (child->is_element()) enter(*child, level);
            }
        }
        return true;
    }

    std::string text;

private:
    struct Level {
        const Node* node;
        const ComputedStyle* style;
        size_t next = 0;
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
        if (parent) {
            level.table = parent->table;
            level.row = parent->row;
            level.svg = parent->svg;
            level.shows_text = parent->shows_text;
        }
        if (st.display == Display::Table) level.table = _levels.size();
        if (st.display == Display::TableRow) level.row = _levels.size();
        level.flex = st.display == Display::Contents ? parent && parent->flex
                   : st.display == Display::Flex || st.display == Display::InlineFlex || st.display == Display::Grid || st.display == Display::InlineGrid;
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

    void add_text(const std::string& raw, const Level& level) {
        const ComputedStyle& st = *level.style;
        if (raw.empty() || !st.visible || !level.shows_text) return;
        std::string changed;
        if (st.text_transform != TextTransform::None) changed = apply_text_transform(raw, st.text_transform);
        const std::string_view s = st.text_transform != TextTransform::None ? changed : raw;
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
    int _breaks = 0;
    bool _space = false, _line_start = true;
};

} // namespace

bool rendered_text(const Node& root, const StyleMap& styles, std::string& out) {
    TextCollector collector(styles);
    if (!collector.collect(root)) return false;
    out = std::move(collector.text);
    return true;
}

} // namespace brwsr
