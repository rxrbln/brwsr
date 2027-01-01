// Division of a laid out flow into columns: CSS Multi-column 1, CSS Fragmentation 3
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "layout/layout.h"

#include <cstddef>
#include <vector>

namespace brwsr {

struct ColumnArea {
    Rect first;          // the column in which the flow is laid out; h: what a column may have, below 0 without a limit
    float gap = 0.0f;
    int count = 2;
    bool balance = true;
    bool backwards = false; // the first one is at the right
};

// What the flow has from `start` to `end` is in one column, moved by dx and dy
struct ColumnPart {
    float start = 0.0f, end = 0.0f;
    float dx = 0.0f, dy = 0.0f;
    float top = 0.0f, height = 0.0f; // of the column
    bool first = false;              // of its row
    bool across = false;             // it is an element with column-span: all
};

struct ColumnDivision {
    float height = 0.0f; // of all rows
    std::vector<ColumnPart> parts;

    const ColumnPart& at(float y) const;
};

// Divides the children and the text of `box`; they end at `bottom`, with the last margin
ColumnDivision divide_into_columns(LayoutBox& box, float bottom, const ColumnArea& area);

} // namespace brwsr
