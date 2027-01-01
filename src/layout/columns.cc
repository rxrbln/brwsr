// Division of a laid out flow into columns: CSS Multi-column 1, CSS Fragmentation 3
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "layout/columns.h"

#include "core/stack.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace brwsr {

namespace {

constexpr float kEps = 0.01f;
constexpr float kInf = std::numeric_limits<float>::infinity();

// How bad it is to break somewhere: only if no better place fits
enum class Cost : uint8_t { None, FewLines, Avoided };

// The flow can end a column at `end` and go on at `start` in the next one, or end it anywhere up to `until`
struct Break {
    float end = 0.0f, start = 0.0f, until = 0.0f;
    Cost cost = Cost::None;
    bool forced = false;
    // Between lines: those of the same run above and below it, and how many there should be
    int above = 0, below = 0, orphans = 0, widows = 0;
    size_t run = 0;

    // With `gone` lines of them in columns before. Too few for both: those above count more
    Cost cost_after(int gone) const {
        const int here = above - gone;
        const bool few = here > 0 && below > 0 && (here < orphans || (below < widows && here > orphans));
        return few ? std::max(cost, Cost::FewLines) : cost;
    }
};

struct Cut {
    float start = 0.0f, end = 0.0f;
};

std::string_view word_of(const ComputedStyle& st, std::string_view prop) {
    const std::string* v = st.svg.find(prop);
    return v ? std::string_view(*v) : std::string_view();
}

int lines_of(const ComputedStyle& st, std::string_view prop) {
    float n = 2.0f;
    if (const std::string* v = st.svg.find(prop)) parse_float(*v, n);
    return static_cast<int>(std::clamp(n, 1.0f, 1e6f));
}

bool is_inline_level(Display d) {
    return d == Display::Inline || d == Display::InlineBlock || d == Display::InlineFlex || d == Display::InlineGrid;
}

bool is_flex_or_grid(Display d) {
    return d == Display::Flex || d == Display::InlineFlex || d == Display::Grid || d == Display::InlineGrid;
}

bool is_out_of_flow(const LayoutBox& b) { return b.style->position == Position::Absolute || b.style->position == Position::Fixed; }

// Goes to one column as a whole
bool is_monolithic(const LayoutBox& b) {
    const ComputedStyle& st = b.style;
    const auto scrolls = [](Overflow o) { return o != Overflow::Visible && o != Overflow::Clip; };
    if (b.spans_columns) return true;
    if (b.inline_fragment) return !b.block_part;
    if (b.image || scrolls(st.overflow_x) || scrolls(st.overflow_y) || st.column_count > 0 || !st.column_width.is_auto() || st.writing_mode != WritingMode::HorizontalTb) return true;
    for (std::string_view rest = word_of(st, "contain"); !rest.empty();) {
        const size_t end = std::min(rest.find(' '), rest.size());
        if (const std::string_view word = rest.substr(0, end); word == "size" || word == "strict") return true;
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    if (!b.node || !b.node->is_element()) return false;
    if (b.node->shows_image) return true;
    static constexpr std::string_view kWhole[] = {"img", "svg", "video", "audio", "canvas", "iframe", "object", "embed", "input", "button", "select", "textarea", "meter", "progress"};
    return std::find(std::begin(kWhole), std::end(kWhole), b.node->tag) != std::end(kWhole);
}

float flow_top(const LayoutBox& b) { return b.border_box.y - b.rel_y; }
float flow_bottom(const LayoutBox& b) { return flow_top(b) + b.border_box.h; }

// A line or a block in the flow, or several beside each other
struct Item {
    float top = 0.0f, bottom = 0.0f;
    const LayoutBox* block = nullptr;
    bool whole = false; // more than one
};

bool in_flow(const LayoutBox& parent, const LayoutBox& ch) {
    if (is_out_of_flow(ch) || ch.style->float_mode != FloatMode::None || (ch.inline_fragment && !ch.block_part)) return false;
    return is_flex_or_grid(parent.style->display) || !is_inline_level(ch.style->display) || ch.block_part;
}

std::vector<Item> items_of(const LayoutBox& b) {
    std::vector<Item> all;
    for (const LineSpan& l : b.line_spans) all.push_back({l.top, l.bottom, nullptr, false});
    for (const auto& ch : b.children) if (in_flow(b, *ch)) all.push_back({flow_top(*ch), flow_bottom(*ch), ch.get(), false});
    const auto above = [](const Item& x, const Item& y) { return x.top < y.top; };
    if (!std::is_sorted(all.begin(), all.end(), above)) std::stable_sort(all.begin(), all.end(), above);
    std::vector<Item> out;
    for (const Item& it : all) {
        const bool across = (it.block && it.block->spans_columns) || (!out.empty() && out.back().block && out.back().block->spans_columns);
        if (!out.empty() && !across && it.top < out.back().bottom - 0.5f) {
            out.back().bottom = std::max(out.back().bottom, it.bottom);
            out.back().whole = true;
        } else {
            out.push_back(it);
        }
    }
    return out;
}

// What the block, or the first or last one in it, wants before or after it
std::string_view wish_of(const LayoutBox* b, bool before) {
    const std::string_view prop = before ? "break-before" : "break-after";
    while (b) {
        const std::string_view wish = word_of(b->style, prop);
        if (!wish.empty() && wish != "auto") return wish;
        if (is_monolithic(*b) || !b->line_spans.empty()) break;
        const LayoutBox* next = nullptr;
        for (const auto& ch : b->children) if (in_flow(*b, *ch) && (!before || !next)) next = ch.get();
        b = next;
    }
    return {};
}

// What is between two elements across all columns
struct Row {
    float top = 0.0f, bottom = 0.0f;
    float end = 0.0f; // with the margin below
    std::vector<Break> breaks; // from the top to the bottom
    std::vector<Cut> floats;

    void finish(float end_y) {
        end = std::max(end_y, bottom);
        for (Break& b : breaks) {
            const auto in_float = [&](const Cut& f) { return b.end > f.start + kEps && b.end < f.end - kEps; };
            if (b.cost_after(0) == Cost::None && !b.forced && std::any_of(floats.begin(), floats.end(), in_float)) b.cost = Cost::FewLines;
        }
    }

    // The columns of height `h`; `more` is what makes another division possible, infinite if nothing does
    std::vector<Cut> cut(float h, float& more) const {
        std::vector<Cut> cuts;
        more = kInf;
        float from = top;
        const Break* last = nullptr;
        // The cost of each depends on the cut before it
        const auto cost_of = [&](const Break& b) { return b.cost_after(last && last->run == b.run ? last->above : 0); };
        for (size_t i = 0;;) {
            const Break* best = nullptr;
            size_t j = i;
            float end = 0.0f;
            for (; j < breaks.size(); ++j) {
                const Break& b = breaks[j];
                if (b.end > from + h + kEps) break;
                const float here = std::max(b.end, std::min(b.until, from + h));
                if (!b.forced && here <= from + kEps) continue;
                if (b.forced || !best || cost_of(b) <= cost_of(*best)) best = &b, end = here;
                if (b.forced) break;
            }
            if (!(best && best->forced) && j == breaks.size() && bottom <= from + h + kEps) break;
            for (size_t k = i; !best && k < breaks.size(); ++k) // nothing fits
                if (breaks[k].forced || breaks[k].end > from + kEps) best = &breaks[k], end = best->end;
            if (!best) break;
            if (!best->forced) {
                size_t k = static_cast<size_t>(best - breaks.data());
                if (end < best->until - kEps) {
                    more = std::min(more, 1.0f);
                } else {
                    while (k < breaks.size() && (cost_of(breaks[k]) != Cost::None || breaks[k].until <= from + h + kEps)) ++k;
                    more = std::min(more, std::max(0.0f, (k < breaks.size() ? breaks[k].end : bottom) - from - h));
                }
            }
            cuts.push_back({from, end});
            i = static_cast<size_t>(best - breaks.data());
            last = best;
            if (end < best->until - kEps) {
                from = end;
            } else {
                from = best->end < best->until ? end : best->start;
                ++i;
            }
        }
        cuts.push_back({from, std::max(from, bottom)});
        return cuts;
    }

    // The least height for which `count` columns can do, and never less than the highest part that has no break
    float balanced(int count) const {
        float highest = 0.0f, from = top, begin = top;
        std::vector<float> runs; // between forced breaks
        for (const Break& b : breaks) {
            if (b.forced) runs.push_back(b.end - std::exchange(begin, b.start));
            if (b.cost_after(0) != Cost::None && !b.forced) continue;
            highest = std::max(highest, b.end - from);
            from = b.end < b.until ? b.until : b.start;
        }
        highest = std::max(highest, bottom - from);
        runs.push_back(end - begin);
        float all = 0.0f;
        for (float r : runs) all += std::max(0.0f, r);
        if (all <= 0.0f) return highest;
        std::vector<int> shares;
        size_t used = 0;
        for (float r : runs) used += static_cast<size_t>(shares.emplace_back(std::max(1, static_cast<int>(std::max(0.0f, r) / all * static_cast<float>(count)))));
        const auto share = [&](size_t i) { return runs[i] / static_cast<float>(shares[i]); };
        const auto most = [&] {
            size_t at = 0;
            for (size_t i = 1; i < runs.size(); ++i) if (share(i) > share(at)) at = i;
            return at;
        };
        for (; used < static_cast<size_t>(count); ++used) ++shares[most()];
        return std::max(highest, share(most()));
    }

    size_t runs() const { return 1 + static_cast<size_t>(std::count_if(breaks.begin(), breaks.end(), [](const Break& b) { return b.forced; })); }

    // Heights go in steps of 1/64 px
    static float stepped(float h) { return std::ceil(h * 64.0f - 0.05f) / 64.0f; }

    // As high as the flow wants it, in no more than `count` columns if `limit` has room for that
    std::vector<Cut> divide(int count, bool balance, float limit, float& h) const {
        h = balance ? std::min(stepped(balanced(count)), limit) : limit;
        float more = 0.0f;
        std::vector<Cut> cuts = cut(h, more);
        while (runs() <= static_cast<size_t>(count) && cuts.size() > static_cast<size_t>(count) && h < limit && more < kInf) {
            h = std::min(stepped(h + std::max(more, 1.0f / 64.0f)), limit);
            cuts = cut(h, more);
        }
        if (h == kInf) h = stepped(end - top);
        return cuts;
    }
};

class Flow {
public:
    Flow(const LayoutBox& box, float first_y, float end_y) {
        rows.emplace_back();
        rows.back().top = rows.back().bottom = first_y;
        collect(box, Cost::None, true);
        rows.back().finish(end_y);
    }

    std::vector<Row> rows;
    std::vector<Cut> across; // between them, with margins

private:
    float _last = -kInf; // where the last line or block ends
    size_t _runs = 0;    // of lines

    void collect(const LayoutBox& b, Cost least, bool outer) {
        if (stack_low()) return;
        std::vector<const LayoutBox*> floats;
        for (const auto& ch : b.children) if (ch->style->float_mode != FloatMode::None && !is_out_of_flow(*ch)) floats.push_back(ch.get());
        size_t next_float = 0;
        const auto add_floats = [&](float above) {
            for (; next_float < floats.size() && flow_top(*floats[next_float]) < above; ++next_float) {
                rows.back().floats.push_back({flow_top(*floats[next_float]), flow_bottom(*floats[next_float])});
                rows.back().bottom = std::max(rows.back().bottom, flow_bottom(*floats[next_float]));
            }
        };
        const std::vector<Item> items = items_of(b);
        const Rect& in = b.content_box;
        const float content_top = in.y - b.rel_y, content_bottom = content_top + in.h;
        if (!outer) _last = std::max(_last, content_top);
        if (items.empty()) {
            add_floats(kInf);
            if (!outer && in.h > 0.0f) rows.back().breaks.push_back({content_top, content_top, content_bottom, least, false});
            return;
        }
        const int orphans = lines_of(b.style, "orphans"), widows = lines_of(b.style, "widows");
        int lines = 0, left = 0; // above and below, without a block between
        for (size_t i = 0; i < items.size(); ++i) {
            const Item& it = items[i];
            if (it.block && it.block->spans_columns) {
                add_floats(it.top);
                lines = left = 0;
                start_row(*it.block);
                continue;
            }
            if (i > 0 && !(items[i - 1].block && items[i - 1].block->spans_columns)) {
                between(items[i - 1], it, least);
                if (Break& at = rows.back().breaks.back(); lines > 0 && left > 0 && !at.forced) {
                    at.above = lines, at.below = left, at.orphans = orphans, at.widows = widows;
                    at.run = _runs;
                }
            }
            if (it.block) {
                lines = left = 0;
                if (!it.whole && !is_monolithic(*it.block)) collect(*it.block, it.block->style->break_inside_avoid ? Cost::Avoided : least, false);
                _last = it.bottom;
                if (outer) rows.back().bottom = std::max(rows.back().bottom, it.bottom);
                continue;
            }
            _last = it.bottom;
            if (outer) rows.back().bottom = std::max(rows.back().bottom, it.bottom);
            if (lines == 0) ++_runs;
            if (lines++ == 0) for (size_t k = i; k < items.size() && !items[k].block; ++k) ++left;
            --left;
        }
        add_floats(kInf);
        const bool high = !outer && (!b.style->height.is_auto() || !b.style->min_height.is_auto());
        if (high && content_bottom > items.back().bottom + 0.5f) rows.back().breaks.push_back({items.back().bottom, items.back().bottom, content_bottom, least, false});
    }

    void start_row(const LayoutBox& b) {
        const Cut at{flow_top(b) - b.mar_t, flow_bottom(b) + b.mar_b};
        Row& row = rows.back();
        row.bottom = std::max(row.bottom, std::min(_last, at.start));
        row.finish(at.start);
        across.push_back(at);
        rows.emplace_back();
        rows.back().top = rows.back().bottom = _last = at.end;
    }

    void between(const Item& a, const Item& b, Cost cost) {
        const std::string_view after = a.whole ? std::string_view() : wish_of(a.block, false), before = b.whole ? std::string_view() : wish_of(b.block, true);
        if (after == "column" || before == "column") { // keeps the margins
            const float end = a.bottom + (a.block ? std::max(0.0f, a.block->mar_b) : 0.0f);
            rows.back().breaks.push_back({end, b.top - (b.block ? std::max(0.0f, b.block->mar_t) : 0.0f), end, Cost::None, true});
            return;
        }
        const auto avoids = [](std::string_view w) { return w == "avoid" || w == "avoid-column"; };
        if (avoids(after) || avoids(before)) cost = Cost::Avoided;
        rows.back().breaks.push_back({a.bottom, b.top, a.bottom, cost, false});
    }
};

class Divider {
public:
    explicit Divider(const ColumnDivision& to) : _to(to) {}

    using Parts = std::vector<std::pair<size_t, std::unique_ptr<LayoutBox>>>;

    // Hands the children and the text to the boxes in the columns of `first` and behind
    void share(std::vector<std::unique_ptr<LayoutBox>>& children, std::vector<InlineRun>& runs, const std::vector<LayoutBox*>& into, size_t first) {
        const auto box_at = [&](size_t column) {
            size_t i = std::min(std::max(column, first) - first, into.size() - 1);
            while (!into[i]) --i;
            return into[i];
        };
        for (std::unique_ptr<LayoutBox>& ch : children) {
            Parts parts;
            divide(std::move(ch), parts);
            for (auto& [column, part] : parts) box_at(column)->children.push_back(std::move(part));
        }
        for (InlineRun& r : runs) {
            const size_t column = column_of(r.rect.y + r.rect.h * 0.5f);
            r.rect.x += _to.parts[column].dx;
            r.rect.y += _to.parts[column].dy;
            box_at(column)->inline_runs.push_back(std::move(r));
        }
    }

private:
    const ColumnDivision& _to;
    size_t _across = 0; // the next part of this kind

    size_t column_of(float y) const { return static_cast<size_t>(&_to.at(y) - _to.parts.data()); }
    size_t column_of_end(float y) const {
        size_t c = 0;
        while (c + 1 < _to.parts.size() && y > _to.parts[c + 1].start + kEps) ++c;
        return c;
    }

    void divide(std::unique_ptr<LayoutBox> b, Parts& out) {
        const bool on_line = b->inline_fragment && !b->block_part;
        size_t first = column_of(on_line ? flow_top(*b) + b->border_box.h * 0.5f : flow_top(*b));
        if (b->spans_columns) first = next_across();
        else if (_to.parts[first].across && first > 0) --first; // it begins above that element
        size_t last = is_monolithic(*b) || is_out_of_flow(*b) || is_inline_level(b->style->display) || stack_low() ? first : std::max(first, column_of_end(flow_bottom(*b)));
        if (_to.parts[last].across && !b->spans_columns) ++last;
        if (first == last) {
            move_tree(*b, _to.parts[first].dx, _to.parts[first].dy);
            if (!b->spans_columns) move_strays(*b, _to.parts[first], b->has_abs_children);
            clear_spans(*b);
            out.emplace_back(first, std::move(b));
            return;
        }
        std::vector<std::unique_ptr<LayoutBox>> children = std::move(b->children);
        std::vector<InlineRun> runs = std::move(b->inline_runs);
        b->children.clear();
        b->inline_runs.clear();
        b->line_spans.clear();
        std::vector<LayoutBox*> into;
        const size_t from = out.size();
        for (size_t c = first; c <= last; ++c) {
            if (!_to.parts[c].across) out.emplace_back(c, c == first ? nullptr : part_of(*b, c, c == last));
            into.push_back(nullptr);
        }
        cut_edges(*b, false, true);
        b->border_box = place(b->border_box, first, true, false, b->rel_y);
        b->content_box = inner(*b, _to.parts[first].dx);
        out[from].second = std::move(b);
        for (size_t i = from; i < out.size(); ++i) {
            if (i > from) out[i - 1].second->next_part = out[i].second.get();
            into[out[i].first - first] = out[i].second.get();
        }
        std::vector<LayoutBox*> parts;
        for (LayoutBox* p : into) if (p) parts.push_back(p);
        join_parts(parts, true);
        share(children, runs, into, first);
    }

    size_t next_across() {
        while (_across + 1 < _to.parts.size() && !_to.parts[_across].across) ++_across;
        return _across++;
    }

    // The containing block of an absolute box can be divided although the box around it is not
    void move_strays(LayoutBox& b, const ColumnPart& with, bool contains) const {
        if (contains || stack_low()) return;
        for (const auto& ch : b.children) {
            if (ch->style->position == Position::Absolute) {
                const ColumnPart& own = _to.at(ch->border_box.y - with.dy);
                move_tree(*ch, own.dx - with.dx, own.dy - with.dy);
            } else {
                move_strays(*ch, with, ch->has_abs_children);
            }
        }
    }

    static void clear_spans(LayoutBox& b) {
        if (stack_low()) return;
        b.line_spans.clear();
        for (const auto& ch : b.children) clear_spans(*ch);
    }

    Rect place(const Rect& all, size_t column, bool first, bool last, float rel_y) const {
        const ColumnPart& p = _to.parts[column];
        // Above an element across all columns it ends with the content
        const float h = column + 1 < _to.parts.size() && _to.parts[column + 1].across ? std::min(p.height, _to.parts[column + 1].start - p.start) : p.height;
        const float y = first ? all.y + p.dy : p.top + rel_y, end = last ? all.y + all.h + p.dy : p.top + h + rel_y;
        return {all.x + p.dx, y, all.w, std::max(0.0f, end - y)};
    }

    static Rect inner(const LayoutBox& b, float dx) {
        const float y = b.border_box.y + b.style->border_top + b.pad_t;
        return {b.content_box.x + dx, y, b.content_box.w, std::max(0.0f, b.border_box.y + b.border_box.h - b.style->border_bottom - b.pad_b - y)};
    }

    // CSS Fragmentation 3 6.2, box-decoration-break: slice
    static void cut_edges(LayoutBox& b, bool top, bool bottom) {
        if (b.style->corners) {
            CornerStyle c = b.style->corners.get();
            for (size_t i : {size_t{0}, size_t{1}}) if (top) c.x[i] = c.y[i] = Length::px(0.0f);
            for (size_t i : {size_t{2}, size_t{3}}) if (bottom) c.x[i] = c.y[i] = Length::px(0.0f);
            b.style.edit().corners.set(c);
        }
        if (top) b.pad_t = b.mar_t = b.style.edit().border_top = 0.0f;
        if (bottom) b.pad_b = b.mar_b = b.style.edit().border_bottom = 0.0f;
    }

    std::unique_ptr<LayoutBox> part_of(const LayoutBox& b, size_t column, bool last) const {
        auto p = std::make_unique<LayoutBox>();
        p->node = b.node;
        p->style = b.style;
        p->dom_order = b.dom_order;
        p->pad_t = b.pad_t;
        p->pad_r = b.pad_r;
        p->pad_b = b.pad_b;
        p->pad_l = b.pad_l;
        p->mar_r = b.mar_r;
        p->mar_b = b.mar_b;
        p->mar_l = b.mar_l;
        p->rel_x = b.rel_x;
        p->rel_y = b.rel_y;
        p->has_abs_children = b.has_abs_children;
        p->inline_fragment = b.inline_fragment;
        p->block_part = b.block_part;
        p->lasting = b.lasting;
        p->content_box = b.content_box;
        cut_edges(*p, true, !last);
        p->border_box = place(b.border_box, column, false, last, b.rel_y);
        p->content_box = inner(*p, _to.parts[column].dx);
        return p;
    }
};

} // namespace

const ColumnPart& ColumnDivision::at(float y) const {
    size_t c = 0;
    while (c + 1 < parts.size() && y >= std::min(parts[c].end, parts[c + 1].start) - kEps) ++c;
    return parts[c];
}

ColumnDivision divide_into_columns(LayoutBox& box, float bottom, const ColumnArea& area) {
    const Flow flow(box, area.first.y, bottom);
    ColumnDivision out;
    float y = area.first.y;
    for (size_t r = 0; r < flow.rows.size(); ++r) {
        float h = 0.0f;
        const float limit = area.first.h >= 0.0f ? std::max(0.0f, area.first.h - (y - area.first.y)) : kInf;
        const std::vector<Cut> cuts = flow.rows[r].divide(area.count, area.balance, limit, h);
        for (size_t i = 0; i < cuts.size(); ++i) {
            const float n = static_cast<float>(i);
            const float dx = (area.first.w + area.gap) * (area.backwards ? static_cast<float>(area.count - 1) - n : n);
            out.parts.push_back({cuts[i].start, cuts[i].end, dx, y - cuts[i].start, y, h, i == 0, false});
        }
        y += h;
        if (r == flow.across.size()) break;
        const Cut& c = flow.across[r];
        out.parts.push_back({c.start, c.end, 0.0f, y - c.start, y, c.end - c.start, true, true});
        y += c.end - c.start;
    }
    out.height = y - area.first.y;
    std::vector<std::unique_ptr<LayoutBox>> children = std::move(box.children);
    std::vector<InlineRun> runs = std::move(box.inline_runs);
    box.children.clear();
    box.inline_runs.clear();
    box.line_spans.clear();
    Divider(out).share(children, runs, {&box}, 0);
    return out;
}

} // namespace brwsr
