// OpenType layout: substitution (GSUB) and placement (GPOS) of the glyphs of a run
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/font_layout.h"

#include <algorithm>
#include <utility>

namespace brwsr {

namespace {

enum : uint32_t { kRightToLeft = 1, kIgnoreBases = 2, kIgnoreLigatures = 4, kIgnoreMarks = 8, kUseMarkSet = 16 };

// Position of a glyph in a coverage table, -1 if it is not in there
int64_t covered(FontBytes c, uint32_t gid) {
    const size_t entry = c.u16(0) == 1 ? 2 : 6;
    uint32_t lo = 0, hi = c.u16(2);
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const size_t e = 4 + mid * entry;
        const uint32_t first = c.u16(e), last = entry == 2 ? first : c.u16(e + 2);
        if (gid < first) hi = mid;
        else if (gid > last) lo = mid + 1;
        else return entry == 2 ? mid : static_cast<int64_t>(c.u16(e + 4)) + gid - first;
    }
    return -1;
}

uint32_t class_of(FontBytes c, uint32_t gid) {
    if (c.u16(0) == 1) {
        const uint32_t first = c.u16(2);
        return gid >= first && gid - first < c.u16(4) ? c.u16(6 + size_t{gid - first} * 2) : 0;
    }
    uint32_t lo = 0, hi = c.u16(2);
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const size_t e = 4 + size_t{mid} * 6;
        if (gid < c.u16(e)) hi = mid;
        else if (gid > c.u16(e + 2)) lo = mid + 1;
        else return c.u16(e + 4);
    }
    return 0;
}

struct Anchor { int32_t x = 0, y = 0; };

class Engine {
public:
    Engine(const FontLayoutTables& tables, FontBytes table, std::vector<RunGlyph>& run, bool placing, bool right)
        : _gdef(tables.gdef), _classes(at(tables.gdef, 4)), _mark_classes(at(tables.gdef, 10)),
          _mark_sets(tables.gdef.u16(2) >= 2 ? at(tables.gdef, 12) : FontBytes{}), _lookups(at(table, 8)), _run(run), _placing(placing), _right(right),
          _budget(std::max<size_t>(16384, run.size() * 1024)), _longest(std::max<size_t>(1024, run.size() * 64)) {
        for (const RunGlyph& g : run) _ligatures = std::max(_ligatures, g.ligature);
    }

    void apply(const LayoutPlan::Lookup& l) {
        const FontBytes lookup = lookup_at(l.index);
        if (!lookup.n) return;
        set_flags(lookup);
        const uint32_t type = lookup_type(lookup);
        if (!_placing && type == 8) { // from the end to the start
            for (size_t i = _run.size(); i-- > 0;) if (_run[i].features & l.features && !ignored(_run[i])) at_position(lookup, i, 0);
            return;
        }
        for (size_t i = 0; i < _run.size();) {
            const size_t next = _run[i].features & l.features && !ignored(_run[i]) ? at_position(lookup, i, 0) : 0;
            if (!std::exchange(_removed, false)) i = std::max(next, i + 1);
        }
    }

private:
    static FontBytes at(FontBytes t, size_t where) {
        const uint32_t off = t.u16(where);
        return off ? t.sub(off) : FontBytes{};
    }

    FontBytes lookup_at(uint32_t index) const { return index < _lookups.u16(0) ? at(_lookups, 2 + size_t{index} * 2) : FontBytes{}; }

    uint32_t lookup_type(FontBytes lookup) const {
        const uint32_t type = lookup.u16(0);
        return type == (_placing ? 9u : 7u) ? at(lookup, 6).u16(2) : type;
    }

    void set_flags(FontBytes lookup) {
        _flags = lookup.u16(2);
        _set = {};
        if (_flags & kUseMarkSet) {
            const uint32_t n = lookup.u16(6 + size_t{lookup.u16(4)} * 2);
            if (n < _mark_sets.u16(2)) _set = _mark_sets.sub(_mark_sets.u32(4 + size_t{n} * 4));
        }
    }

    bool ignored(const RunGlyph& g) const {
        if (g.ignorable) return true;
        if (g.kind == 1) return _flags & kIgnoreBases;
        if (g.kind == 2) return _flags & kIgnoreLigatures;
        if (g.kind != 3) return false;
        if (_flags & kIgnoreMarks) return true;
        if (_flags & kUseMarkSet) return covered(_set, g.gid) < 0;
        return _flags & 0xFF00u && class_of(_mark_classes, g.gid) != _flags >> 8;
    }

    // The next glyph that counts, the size of the run if there is none
    size_t after(size_t i) const {
        for (++i; i < _run.size() && ignored(_run[i]);) ++i;
        return std::min(i, _run.size());
    }
    // The glyph before, or none
    size_t before(size_t i) const {
        while (i-- > 0) if (!ignored(_run[i])) return i;
        return kNone;
    }

    // Applies the first subtable that fits; the result is where to go on, 0 if none did
    size_t at_position(FontBytes lookup, size_t i, int depth) {
        for (uint32_t k = 0; k < lookup.u16(4); ++k) {
            if (_budget == 0) return 0;
            --_budget;
            FontBytes t = at(lookup, 6 + size_t{k} * 2);
            uint32_t type = lookup.u16(0);
            if (type == (_placing ? 9u : 7u)) {
                type = t.u16(2);
                t = t.sub(t.u32(4));
            }
            if (const size_t next = _placing ? place(t, type, i, depth) : substitute(t, type, i, depth)) return next;
        }
        return 0;
    }

    void become(RunGlyph& g, uint32_t gid) {
        g.gid = gid;
        if (_classes.n) g.kind = static_cast<uint8_t>(class_of(_classes, gid));
    }

    size_t substitute(FontBytes t, uint32_t type, size_t i, int depth) {
        if (type == 5 || type == 6) return in_context(t, type == 6, i, depth);
        const int64_t c = covered(at(t, 2), _run[i].gid);
        if (c < 0) return 0;
        const size_t n = static_cast<size_t>(c);
        if (type == 1) {
            if (t.u16(0) == 2 && n >= t.u16(4)) return 0;
            become(_run[i], t.u16(0) == 1 ? (_run[i].gid + t.u16(4)) & 0xFFFFu : t.u16(6 + n * 2));
            return i + 1;
        }
        if (type == 2) return n < t.u16(4) ? divide(at(t, 6 + n * 2), i) : 0;
        if (type == 3) {
            const FontBytes set = at(t, 6 + n * 2);
            if (n >= t.u16(4) || !set.u16(0)) return 0;
            become(_run[i], set.u16(2));
            return i + 1;
        }
        if (type == 4) return n < t.u16(4) ? ligate(at(t, 6 + n * 2), i) : 0;
        if (type == 8) return reverse(t, n, i);
        return 0;
    }

    size_t divide(FontBytes sequence, size_t i) {
        const uint32_t n = sequence.u16(0);
        if (!sequence.n || _run.size() + n > _longest) return 0;
        if (n == 0) {
            _run.erase(_run.begin() + static_cast<ptrdiff_t>(i));
            _removed = true;
            return std::max<size_t>(i, 1);
        }
        const RunGlyph first = _run[i];
        _run.insert(_run.begin() + static_cast<ptrdiff_t>(i) + 1, n - 1, first);
        for (uint32_t k = 0; k < n; ++k) become(_run[i + k], sequence.u16(2 + size_t{k} * 2));
        return i + n;
    }

    size_t ligate(FontBytes set, size_t i) {
        for (uint32_t k = 0; k < set.u16(0); ++k) {
            const FontBytes lig = at(set, 2 + size_t{k} * 2);
            const uint32_t n = lig.u16(2);
            if (n == 0) continue;
            std::vector<size_t> parts{i};
            for (uint32_t c = 1; c < n; ++c) {
                const size_t next = after(parts.back());
                if (next >= _run.size() || _run[next].gid != lig.u16(4 + size_t{c - 1} * 2)) break;
                parts.push_back(next);
            }
            if (parts.size() != n) continue;
            join(parts, lig.u16(0));
            return i + 1;
        }
        return 0;
    }

    // Marks between the parts stay, and remember on which part they are
    void join(const std::vector<size_t>& parts, uint32_t gid) {
        const bool marks = std::all_of(parts.begin(), parts.end(), [&](size_t p) { return _run[p].kind == 3; });
        const uint32_t number = marks ? _run[parts[0]].ligature : ++_ligatures;
        uint32_t done = 0;
        for (size_t c = 0; c < parts.size(); ++c) {
            const uint32_t own = _run[parts[c]].ligature, has = _run[parts[c]].kind == 2 ? std::max(1u, _run[parts[c]].part) : 1u;
            const size_t end = c + 1 < parts.size() ? parts[c + 1] : _run.size();
            for (size_t k = parts[c] + 1; k < end && !marks && (c + 1 < parts.size() || _run[k].kind == 3); ++k) {
                if (_run[k].kind != 3) continue;
                _run[k].part = done + (own && _run[k].ligature == own && _run[k].part ? std::min(_run[k].part, has) : has);
                _run[k].ligature = number;
            }
            done += has;
        }
        RunGlyph& g = _run[parts[0]];
        for (const size_t p : parts) g.from = std::min(g.from, _run[p].from);
        become(g, gid);
        if (!marks) {
            g.ligature = number;
            g.part = done;
            if (!_classes.n) g.kind = 2;
        }
        for (size_t c = parts.size(); c-- > 1;) _run.erase(_run.begin() + static_cast<ptrdiff_t>(parts[c]));
    }

    size_t reverse(FontBytes t, size_t n, size_t i) {
        const uint32_t back = t.u16(4);
        const size_t ahead_at = 6 + size_t{back} * 2;
        const uint32_t ahead = t.u16(ahead_at);
        const size_t out = ahead_at + 2 + size_t{ahead} * 2;
        if (n >= t.u16(out)) return 0;
        size_t p = i;
        for (uint32_t k = 0; k < back; ++k) if ((p = before(p)) == kNone || covered(at(t, 6 + size_t{k} * 2), _run[p].gid) < 0) return 0;
        p = i;
        for (uint32_t k = 0; k < ahead; ++k) if ((p = after(p)) >= _run.size() || covered(at(t, ahead_at + 2 + size_t{k} * 2), _run[p].gid) < 0) return 0;
        become(_run[i], t.u16(out + 2 + n * 2));
        return i + 1;
    }

    // What a rule of a context compares: glyph numbers, classes, or coverage tables
    struct Sequence { FontBytes list; uint32_t count = 0; };

    template <typename Fits> size_t match(const Sequence& back, const Sequence& input, const Sequence& ahead, size_t i, FontBytes records, uint32_t record_count, int depth, Fits fits) {
        if (input.count == 0) return 0;
        std::vector<size_t> where{i};
        for (uint32_t k = 1; k < input.count; ++k) {
            const size_t p = after(where.back());
            if (p >= _run.size() || !fits(1, input.list, k, _run[p].gid)) return 0;
            where.push_back(p);
        }
        size_t p = i;
        for (uint32_t k = 0; k < back.count; ++k) if ((p = before(p)) == kNone || !fits(0, back.list, k, _run[p].gid)) return 0;
        p = where.back();
        for (uint32_t k = 0; k < ahead.count; ++k) if ((p = after(p)) >= _run.size() || !fits(2, ahead.list, k, _run[p].gid)) return 0;
        size_t end = where.back() + 1;
        if (depth >= 16) return end;
        const uint32_t flags = _flags;
        const FontBytes set = _set;
        for (uint32_t k = 0; k < record_count; ++k) {
            const size_t n = records.u16(size_t{k} * 4);
            if (n >= where.size() || where[n] >= _run.size()) continue;
            const FontBytes lookup = lookup_at(records.u16(size_t{k} * 4 + 2));
            if (!lookup.n) continue;
            const size_t had = _run.size();
            set_flags(lookup);
            if (!ignored(_run[where[n]])) at_position(lookup, where[n], depth + 1);
            _flags = flags;
            _set = set;
            _removed = false;
            if (_run.size() == had) continue;
            // The places of what follows change
            const ptrdiff_t change = static_cast<ptrdiff_t>(_run.size()) - static_cast<ptrdiff_t>(had);
            end = static_cast<size_t>(std::max<ptrdiff_t>(static_cast<ptrdiff_t>(end) + change, static_cast<ptrdiff_t>(where[n])));
            const auto next = where.begin() + static_cast<ptrdiff_t>(n) + 1;
            if (change > 0) {
                const size_t first = where[n];
                for (auto w = next; w != where.end(); ++w) *w += static_cast<size_t>(change);
                std::vector<size_t> fresh;
                for (ptrdiff_t c = 1; c <= change; ++c) fresh.push_back(first + static_cast<size_t>(c));
                where.insert(where.begin() + static_cast<ptrdiff_t>(n) + 1, fresh.begin(), fresh.end());
            } else {
                where.erase(next, next + std::min<ptrdiff_t>(-change, where.end() - next));
                for (auto w = where.begin() + static_cast<ptrdiff_t>(n) + 1; w != where.end(); ++w) *w -= std::min(*w, static_cast<size_t>(-change));
            }
        }
        return std::max<size_t>(end, 1);
    }

    size_t in_context(FontBytes t, bool chained, size_t i, int depth) {
        const uint32_t format = t.u16(0);
        const uint32_t gid = _run[i].gid;
        if (format == 3) {
            Sequence back, input, ahead;
            size_t p = 2;
            if (chained) {
                back = {t.sub(p + 2), t.u16(p)};
                p += 2 + size_t{back.count} * 2;
            }
            input.count = t.u16(p);
            uint32_t records = 0;
            if (chained) {
                input.list = t.sub(p + 2);
                p += 2 + size_t{input.count} * 2;
                ahead = {t.sub(p + 2), t.u16(p)};
                p += 2 + size_t{ahead.count} * 2;
                records = t.u16(p);
                p += 2;
            } else {
                records = t.u16(p + 2);
                input.list = t.sub(p + 4);
                p += 4 + size_t{input.count} * 2;
            }
            auto fits = [&](int, FontBytes list, uint32_t k, uint32_t g) { return list.u16(size_t{k} * 2) && covered(t.sub(list.u16(size_t{k} * 2)), g) >= 0; };
            return fits(1, input.list, 0, gid) ? match(back, input, ahead, i, t.sub(p), records, depth, fits) : 0;
        }
        const int64_t c = covered(at(t, 2), gid);
        if (c < 0 || (format != 1 && format != 2)) return 0;
        FontBytes classes[3]; // before, input, after
        size_t sets = 4;
        size_t n = static_cast<size_t>(c);
        if (format == 2) {
            if (chained) for (int k = 0; k < 3; ++k) classes[k] = at(t, 4 + static_cast<size_t>(k) * 2);
            else classes[1] = at(t, 4);
            sets = chained ? 10 : 6;
            n = class_of(classes[1], gid);
        }
        if (n >= t.u16(sets)) return 0;
        const FontBytes set = at(t, sets + 2 + n * 2);
        // The lists of the input begin with the second glyph
        auto fits = [&](int part, FontBytes list, uint32_t k, uint32_t g) {
            const uint32_t want = list.u16(size_t{part == 1 ? k - 1 : k} * 2);
            return format == 1 ? want == g : want == class_of(classes[part], g);
        };
        for (uint32_t k = 0; k < set.u16(0); ++k) {
            const FontBytes rule = at(set, 2 + size_t{k} * 2);
            Sequence back, input, ahead;
            size_t p = 0;
            uint32_t records = 0;
            if (chained) {
                back = {rule.sub(2), rule.u16(0)};
                p = 2 + size_t{back.count} * 2;
                input = {rule.sub(p + 2), rule.u16(p)};
                p += 2 + size_t{std::max(1u, input.count) - 1} * 2;
                ahead = {rule.sub(p + 2), rule.u16(p)};
                p += 2 + size_t{ahead.count} * 2;
                records = rule.u16(p);
                p += 2;
            } else {
                input = {rule.sub(4), rule.u16(0)};
                records = rule.u16(2);
                p = 4 + size_t{std::max(1u, input.count) - 1} * 2;
            }
            if (const size_t next = match(back, input, ahead, i, rule.sub(p), records, depth, fits)) return next;
        }
        return 0;
    }

    static size_t value_size(uint32_t format) { return static_cast<size_t>(__builtin_popcount(format & 0xFFu)) * 2; }

    static void add_value(FontBytes v, uint32_t format, RunGlyph& g) {
        size_t p = 0;
        auto next = [&](uint32_t bit) { return format & bit ? v.s16((p += 2) - 2) : 0; };
        g.x += next(1);
        g.y += next(2);
        g.advance += next(4);
    }

    static bool anchor(FontBytes t, Anchor& out) {
        if (!t.n) return false;
        out = {t.s16(2), t.s16(4)};
        return true;
    }

    size_t place(FontBytes t, uint32_t type, size_t i, int depth) {
        if (type == 7 || type == 8) return in_context(t, type == 8, i, depth);
        const int64_t c = covered(at(t, 2), _run[i].gid);
        if (c < 0) return 0;
        const size_t n = static_cast<size_t>(c);
        if (type == 1) {
            const uint32_t format = t.u16(4);
            if (t.u16(0) == 2 && n >= t.u16(6)) return 0;
            add_value(t.sub(t.u16(0) == 1 ? 6 : 8 + n * value_size(format)), format, _run[i]);
            return i + 1;
        }
        if (type == 2) return pair(t, n, i);
        if (type == 3) return cursive(t, n, i);
        if (type >= 4 && type <= 6) return mark(t, type, n, i);
        return 0;
    }

    size_t pair(FontBytes t, size_t n, size_t i) {
        const size_t k = after(i);
        if (k >= _run.size()) return 0;
        const uint32_t f1 = t.u16(4), f2 = t.u16(6);
        const size_t s1 = value_size(f1), s2 = value_size(f2);
        FontBytes values;
        if (t.u16(0) == 1) {
            const FontBytes set = n < t.u16(8) ? at(t, 10 + n * 2) : FontBytes{};
            uint32_t lo = 0, hi = set.u16(0);
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                const size_t e = 2 + mid * (2 + s1 + s2);
                if (_run[k].gid < set.u16(e)) hi = mid;
                else if (_run[k].gid > set.u16(e)) lo = mid + 1;
                else {
                    values = set.sub(e + 2);
                    break;
                }
            }
        } else if (t.u16(0) == 2) {
            const uint32_t a = class_of(at(t, 8), _run[i].gid), b = class_of(at(t, 10), _run[k].gid);
            if (a < t.u16(12) && b < t.u16(14)) values = t.sub(16 + (size_t{a} * t.u16(14) + b) * (s1 + s2));
        }
        if (!values.n) return 0;
        add_value(values, f1, _run[i]);
        if (!f2) return k;
        add_value(values.sub(s1), f2, _run[k]);
        return k + 1;
    }

    // The end of a letter meets the start of the next one
    size_t cursive(FontBytes t, size_t n, size_t i) {
        const size_t k = after(i);
        if (k >= _run.size()) return 0;
        const int64_t m = covered(at(t, 2), _run[k].gid);
        Anchor exit, entry;
        if (m < 0 || !anchor(at(t, 6 + n * 4 + 2), exit) || !anchor(at(t, 6 + static_cast<size_t>(m) * 4), entry)) return 0;
        RunGlyph &a = _run[i], &b = _run[k];
        if (_right) {
            const int32_t d = exit.x + a.x;
            a.advance -= d;
            a.x -= d;
            b.advance = entry.x + b.x;
        } else {
            a.advance = exit.x + a.x;
            const int32_t d = entry.x + b.x;
            b.advance -= d;
            b.x -= d;
        }
        const bool first = _flags & kRightToLeft; // it moves up or down to the one behind it
        RunGlyph& moved = first ? a : b;
        moved.y = first ? entry.y - exit.y : exit.y - entry.y;
        moved.attached = static_cast<int32_t>(first ? k : i);
        return i + 1;
    }

    size_t mark(FontBytes t, uint32_t type, size_t n, size_t i) {
        const uint32_t flags = _flags;
        _flags = type == 6 ? flags & ~uint32_t{kIgnoreBases | kIgnoreLigatures | kIgnoreMarks} : uint32_t{kIgnoreMarks};
        const size_t k = before(i);
        _flags = flags;
        if (k == kNone) return 0;
        const RunGlyph& on = _run[k];
        if (type == 6) {
            if (on.kind != 3) return 0;
            const RunGlyph& g = _run[i];
            const bool together = on.ligature == g.ligature ? !g.ligature || on.part == g.part : (on.ligature && !on.part) || (g.ligature && !g.part);
            if (!together) return 0;
        }
        const int64_t c = covered(at(t, 4), on.gid);
        if (c < 0) return 0;
        const uint32_t classes = t.u16(6);
        const FontBytes marks = at(t, 8), bases = at(t, 10);
        if (n >= marks.u16(0) || static_cast<size_t>(c) >= bases.u16(0)) return 0;
        const uint32_t cls = marks.u16(2 + n * 4);
        Anchor own, other;
        if (cls >= classes || !anchor(at(marks, 2 + n * 4 + 2), own)) return 0;
        FontBytes rows = bases;
        size_t row = static_cast<size_t>(c);
        if (type == 5) {
            rows = at(bases, 2 + static_cast<size_t>(c) * 2);
            const uint32_t parts = rows.u16(0);
            if (!parts) return 0;
            row = (_run[i].ligature && _run[i].ligature == on.ligature && _run[i].part ? std::min(_run[i].part, parts) : parts) - 1;
        }
        if (!anchor(at(rows, 2 + (row * classes + cls) * 2), other)) return 0;
        _run[i].x = other.x - own.x;
        _run[i].y = other.y - own.y;
        _run[i].attached = static_cast<int32_t>(k);
        return i + 1;
    }

    static constexpr size_t kNone = SIZE_MAX;
    FontBytes _gdef, _classes, _mark_classes, _mark_sets, _lookups, _set;
    std::vector<RunGlyph>& _run;
    bool _placing, _right, _removed = false;
    uint32_t _flags = 0, _ligatures = 0;
    size_t _budget, _longest; // a font could go on without end
};

void collect_lookups(FontBytes table, uint32_t script, const std::vector<LayoutFeature>& wanted, std::vector<std::vector<LayoutPlan::Lookup>>& out) {
    const FontBytes scripts = table.sub(table.u16(4)), features = table.sub(table.u16(6));
    FontBytes found;
    int best = 0;
    for (uint32_t i = 0; table.n && i < scripts.u16(0); ++i) {
        const uint32_t name = scripts.u32(2 + size_t{i} * 6);
        const int rank = name == script ? 4 : name == font_tag("DFLT") ? 3 : name == font_tag("dflt") ? 2 : name == font_tag("latn") ? 1 : 0;
        if (rank <= best) continue;
        best = rank;
        found = scripts.sub(scripts.u16(6 + size_t{i} * 6));
    }
    if (!found.n || !found.u16(0)) return;
    const FontBytes lang = found.sub(found.u16(0));
    auto add = [&](uint32_t index, const LayoutFeature& f) {
        if (index >= features.u16(0)) return;
        const FontBytes feature = features.sub(features.u16(2 + size_t{index} * 6 + 4));
        if (out.size() <= f.stage) out.resize(f.stage + 1);
        for (uint32_t k = 0; k < feature.u16(2); ++k) {
            const uint32_t lookup = feature.u16(4 + size_t{k} * 2);
            auto& stage = out[f.stage];
            const auto it = std::find_if(stage.begin(), stage.end(), [&](const LayoutPlan::Lookup& l) { return l.index == lookup; });
            if (it == stage.end()) stage.push_back({lookup, f.bit});
            else it->features |= f.bit;
        }
    };
    if (lang.u16(2) != 0xFFFFu) add(lang.u16(2), {0, 1, 0}); // required
    for (uint32_t i = 0; i < lang.u16(4); ++i) {
        const uint32_t index = lang.u16(6 + size_t{i} * 2), name = features.u32(2 + size_t{index} * 6);
        for (const LayoutFeature& f : wanted) if (f.name == name) add(index, f);
    }
    for (auto& stage : out) std::sort(stage.begin(), stage.end(), [](const auto& a, const auto& b) { return a.index < b.index; });
}

} // namespace

LayoutPlan make_layout_plan(const FontLayoutTables& t, uint32_t script, const std::vector<LayoutFeature>& substitute, const std::vector<LayoutFeature>& place) {
    LayoutPlan plan;
    collect_lookups(t.gsub, script, substitute, plan.substitute);
    std::vector<std::vector<LayoutPlan::Lookup>> stages;
    collect_lookups(t.gpos, script, place, stages);
    for (const auto& stage : stages) plan.place.insert(plan.place.end(), stage.begin(), stage.end());
    const FontBytes lookups = t.gpos.n ? t.gpos.sub(t.gpos.u16(8)) : FontBytes{};
    for (const auto& l : plan.place) {
        const FontBytes lookup = l.index < lookups.u16(0) ? lookups.sub(lookups.u16(2 + size_t{l.index} * 2)) : FontBytes{};
        const uint32_t type = lookup.u16(0) == 9 ? lookup.sub(lookup.u16(6)).u16(2) : lookup.u16(0);
        plan.marks |= type >= 4 && type <= 6;
    }
    return plan;
}

uint8_t layout_glyph_kind(const FontLayoutTables& t, uint32_t gid) {
    const uint32_t off = t.gdef.u16(4);
    return off ? static_cast<uint8_t>(class_of(t.gdef.sub(off), gid)) : uint8_t{0};
}

void substitute_glyphs(const FontLayoutTables& t, const LayoutPlan& plan, std::vector<RunGlyph>& run) {
    if (plan.substitute.empty() || run.empty()) return;
    Engine engine(t, t.gsub, run, false, false);
    for (const auto& stage : plan.substitute) for (const auto& lookup : stage) engine.apply(lookup);
}

void place_glyphs(const FontLayoutTables& t, const LayoutPlan& plan, std::vector<RunGlyph>& run, bool right) {
    if (run.empty()) return;
    for (RunGlyph& g : run) {
        g.attached = -1;
        g.x = g.y = 0;
    }
    if (!plan.place.empty()) {
        Engine engine(t, t.gpos, run, true, right);
        for (const auto& lookup : plan.place) engine.apply(lookup);
    }
    for (RunGlyph& g : run) if (g.kind == 3) g.advance = 0;
    // What is attached moves with the glyph it is on; each once, parents first
    std::vector<uint8_t> done(run.size(), 0);
    std::vector<size_t> chain;
    for (size_t i = 0; i < run.size(); ++i) {
        for (size_t at = i; !done[at]; at = static_cast<size_t>(run[at].attached)) {
            done[at] = 1;
            chain.push_back(at);
            if (run[at].attached < 0 || static_cast<size_t>(run[at].attached) >= run.size()) break;
        }
        for (; !chain.empty(); chain.pop_back()) {
            RunGlyph& g = run[chain.back()];
            if (g.attached < 0 || static_cast<size_t>(g.attached) >= run.size()) continue;
            const size_t self = chain.back(), on = static_cast<size_t>(g.attached);
            g.y += run[on].y;
            if (g.kind != 3 || on > self) continue; // cursive: only up and down
            g.x += run[on].x;
            if (right) for (size_t k = on + 1; k <= self; ++k) g.x += run[k].advance;
            else for (size_t k = on; k < self; ++k) g.x -= run[k].advance;
        }
    }
}

} // namespace brwsr
