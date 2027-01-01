// Places in the DOM that follow its changes: the ends of live ranges and of selections (DOM 5.5)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace brwsr {

struct Document;
struct Node;

// In text it is an offset, elsewhere it stays behind a child: what comes or goes before that child costs nothing.
// Its document knows it by this child, or else by the node. It does not keep the node alive.
class LivePoint {
public:
    enum class Unit : uint8_t { Utf16, Bytes };

    explicit LivePoint(Unit unit) : _unit(unit) {}
    LivePoint(const LivePoint& o) : _unit(o._unit) { *this = o; }
    LivePoint& operator=(const LivePoint& o);
    ~LivePoint() { unlink(); }

    Node* node() const { return _node; } // null if there is none, or none any more
    size_t offset() const;
    void set(Node* node, size_t offset); // not behind the end of the node

private:
    friend struct LivePoints;
    void place(Node* node, Node* before, size_t at);
    void link();
    void unlink();

    Node* _node = nullptr;
    Node* _before = nullptr; // the child in front of it, null at the start
    size_t _at = 0;          // in text
    LivePoint *_prev = nullptr, *_next = nullptr; // those that the document finds at the same node
    Unit _unit;
};

// What replaces a part of a text, in UTF-16 units
struct TextChange {
    size_t from = 0, count = SIZE_MAX, added = 0;
};

// The steps for live ranges of the changes of a tree
struct LivePoints {
    static void move(Node& at, Node& node, Node* before); // all of those at a node
    static void leave(Node& n);          // before n goes from its parent
    static void leave_children(Node& n); // before all children go
    static void text_changes(Node& n, std::string_view next, const TextChange& change); // before it has the next text
    static void split(Node& text, size_t unit, Node& rest); // after the insertion of rest, before the text is cut
    static void join(Node& text, size_t unit, Node& from);  // before the removal of from, whose text is in `text` from this unit on
    static void drop(Node& n);           // n is destroyed
    static LivePoint* take(Node& n);     // for another document
    static void give(Node& n, LivePoint* first);
};

// Order of two places in one tree: -1, 0 or 1
int compare_points(const Node* a, size_t a_offset, const Node* b, size_t b_offset);
bool same_tree(const Node* a, const Node* b);

} // namespace brwsr
