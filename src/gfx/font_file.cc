// OpenType font files: character map, metrics, TrueType and CFF outlines, variations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/font_file.h"
#include "gfx/font_layout.h"

#include "gfx/font.h"
#include "gfx/path_raster.h"

#if !defined(_WIN32) && !defined(BRWSR_KRNL)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#define BRWSR_FONT_MMAP 1
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <utility>

namespace brwsr {

namespace {

constexpr uint32_t tag(const char (&s)[5]) {
    return static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8 | static_cast<uint8_t>(s[3]);
}

// How much a region of the design space counts at one axis position.
float axis_scalar(float v, float start, float peak, float end) {
    if (peak == 0.0f || v == peak || start > peak || peak > end || (start < 0.0f && end > 0.0f)) return 1.0f;
    if (v <= start || v >= end) return 0.0f;
    return v < peak ? (v - start) / (peak - start) : (end - v) / (end - peak);
}

// OpenType item variation store
struct VariationStore {
    FontBytes data;

    size_t subtable(uint32_t outer) const { return outer < data.u16(6) ? data.u32(8 + size_t{outer} * 4) : 0; }
    uint32_t region_count(uint32_t outer) const { const size_t s = subtable(outer); return s ? data.u16(s + 4) : 0; }
    float scalar(uint32_t outer, uint32_t i, const std::vector<float>& coords) const {
        const size_t s = subtable(outer), regions = data.u32(2);
        const uint32_t region = data.u16(s + 6 + size_t{i} * 2), axes = data.u16(regions);
        if (region >= data.u16(regions + 2)) return 0.0f;
        const size_t at = regions + 4 + size_t{region} * axes * 6;
        float f = 1.0f;
        for (uint32_t a = 0; a < axes && f != 0.0f; ++a)
            f *= axis_scalar(a < coords.size() ? coords[a] : 0.0f, data.f2dot14(at + a * 6), data.f2dot14(at + a * 6 + 2), data.f2dot14(at + a * 6 + 4));
        return f;
    }
    float delta(uint32_t outer, uint32_t inner, const std::vector<float>& coords) const {
        const size_t s = subtable(outer);
        if (!s || inner >= data.u16(s)) return 0.0f;
        const uint32_t words = data.u16(s + 2) & 0x7FFFu, count = data.u16(s + 4);
        const bool wide = (data.u16(s + 2) & 0x8000u) != 0;
        const size_t small = wide ? 2 : 1, row = (size_t{count} + words) * small;
        size_t at = s + 6 + size_t{count} * 2 + row * inner;
        float sum = 0.0f;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t size = i < words ? small * 2 : small;
            const int32_t v = size == 4 ? static_cast<int32_t>(data.u32(at)) : size == 2 ? data.s16(at) : static_cast<int8_t>(data.u8(at));
            at += size;
            if (v) sum += static_cast<float>(v) * scalar(outer, i, coords);
        }
        return sum;
    }
};

// Outer and inner index by a DeltaSetIndexMap, whose last entry also counts for all behind it
std::pair<uint32_t, uint32_t> mapped_delta(FontBytes m, uint32_t index) {
    const uint32_t format = m.u8(1), count = m.u8(0) ? m.u32(2) : m.u16(2);
    const size_t size = ((format >> 4) & 3u) + 1, e = (m.u8(0) ? 6 : 4) + size_t{std::min(index, count ? count - 1 : 0u)} * size;
    uint32_t v = 0;
    for (size_t i = 0; i < size; ++i) v = (v << 8) | m.u8(e + i);
    const uint32_t bits = (format & 0x0Fu) + 1;
    return {v >> bits, v & ((1u << bits) - 1u)};
}

// CFF INDEX: `count_size` is 4 in CFF2
struct CffIndex {
    FontBytes data;
    uint32_t count = 0;
    size_t offsets = 0, base = 0, end = 0;
    uint32_t off_size = 0;

    CffIndex() = default;
    CffIndex(FontBytes all, size_t at, uint32_t count_size) : data(all) {
        count = count_size == 4 ? all.u32(at) : all.u16(at);
        end = at + count_size;
        if (count == 0) return;
        off_size = all.u8(end);
        offsets = end + 1;
        if (off_size < 1 || off_size > 4 || size_t{count} + 1 > (all.n - std::min(all.n, offsets)) / off_size) { count = 0; return; }
        base = offsets + (size_t{count} + 1) * off_size - 1;
        end = base + offset(count);
    }
    size_t offset(uint32_t i) const {
        size_t v = 0;
        for (uint32_t b = 0; b < off_size; ++b) v = (v << 8) | data.u8(offsets + size_t{i} * off_size + b);
        return v;
    }
    FontBytes at(uint32_t i) const {
        if (i >= count) return {};
        const size_t a = offset(i), b = offset(i + 1);
        return b > a ? data.sub(base + a, b - a) : FontBytes{};
    }
};

// Calls fn(operator, operands) for each entry of a CFF DICT; two-byte operators are 0x0C00 + the second byte.
template <typename F>
void each_dict_entry(FontBytes d, F fn) {
    std::vector<double> args;
    for (size_t i = 0; i < d.n;) {
        const uint32_t b = d.u8(i++);
        if (b <= 27 && b != 22 && b != 23) {
            fn(b == 12 ? 0x0C00u + d.u8(i++) : b, args);
            args.clear();
        } else if (b == 28) { args.push_back(d.s16(i)); i += 2; }
        else if (b == 29) { args.push_back(static_cast<int32_t>(d.u32(i))); i += 4; }
        else if (b == 30) { // only font matrices and hints have real numbers
            while (i < d.n && (d.u8(i) & 0x0Fu) != 0x0Fu && (d.u8(i) >> 4) != 0x0Fu) ++i;
            ++i;
            args.push_back(0.0);
        } else if (b >= 32 && b <= 246) args.push_back(static_cast<int>(b) - 139);
        else if (b >= 247 && b <= 250) args.push_back((static_cast<int>(b) - 247) * 256 + static_cast<int>(d.u8(i++)) + 108);
        else if (b >= 251 && b <= 254) args.push_back(-(static_cast<int>(b) - 251) * 256 - static_cast<int>(d.u8(i++)) - 108);
        else args.clear(); // vsindex and blend are for hints
    }
}

struct GlyphPoint {
    float x = 0.0f, y = 0.0f;
    bool on = false, last = false; // on the curve, last of its contour
};

// Variation of one glyph: reads packed point numbers and deltas
struct PackedReader {
    FontBytes d;
    size_t at = 0;

    // Empty means all points
    std::vector<uint32_t> points() {
        uint32_t count = d.u8(at++);
        if (count & 0x80u) count = (count & 0x7Fu) << 8 | d.u8(at++);
        std::vector<uint32_t> out;
        uint32_t v = 0;
        while (out.size() < count && at < d.n) {
            const uint32_t run = d.u8(at++);
            for (uint32_t i = 0; i <= (run & 0x7Fu) && out.size() < count; ++i) {
                if (run & 0x80u) { v += d.u16(at); at += 2; }
                else v += d.u8(at++);
                out.push_back(v);
            }
        }
        return out;
    }
    void deltas(std::vector<float>& out, size_t count) {
        out.clear();
        while (out.size() < count && at < d.n) {
            const uint32_t run = d.u8(at++);
            for (uint32_t i = 0; i <= (run & 0x3Fu) && out.size() < count; ++i) {
                if (run & 0x80u) out.push_back(0.0f);
                else if (run & 0x40u) { out.push_back(static_cast<float>(d.s16(at))); at += 2; }
                else out.push_back(static_cast<float>(static_cast<int8_t>(d.u8(at++))));
            }
        }
        out.resize(count, 0.0f);
    }
};

// Moves the points of a contour that have no delta along with their neighbours that have one.
void interpolate_untouched(const std::vector<GlyphPoint>& pts, const std::vector<uint8_t>& touched, std::vector<float>& d,
                           size_t first, size_t last, float GlyphPoint::* axis) {
    std::vector<size_t> refs;
    for (size_t i = first; i <= last; ++i) if (touched[i]) refs.push_back(i);
    if (refs.empty()) return;
    for (size_t r = 0; r < refs.size(); ++r) {
        const size_t a = refs[r], b = refs[(r + 1) % refs.size()];
        float lo = pts[a].*axis, hi = pts[b].*axis, dlo = d[a], dhi = d[b];
        if (lo > hi) { std::swap(lo, hi); std::swap(dlo, dhi); }
        for (size_t i = a == last ? first : a + 1; i != b; i = i == last ? first : i + 1) {
            const float v = pts[i].*axis;
            if (lo == hi) d[i] = dlo == dhi ? dlo : 0.0f;
            else d[i] = v <= lo ? dlo : v >= hi ? dhi : dlo + (dhi - dlo) * (v - lo) / (hi - lo);
        }
    }
}

} // namespace

// Lines and curves in pixels, y down
struct FontFile::Outline {
    std::vector<Subpath> polys;
    float s = 1.0f, slant = 0.0f; // font units to pixels
    float x = 0.0f, y = 0.0f;     // current point in font units

    std::pair<float, float> px(float fx, float fy) const { return {(fx + fy * slant) * s, -fy * s}; }
    void move(float fx, float fy) {
        polys.emplace_back();
        polys.back().closed = true;
        polys.back().pts.push_back(px(fx, fy));
        x = fx; y = fy;
    }
    void line(float fx, float fy) {
        if (polys.empty()) move(x, y);
        polys.back().pts.push_back(px(fx, fy));
        x = fx; y = fy;
    }
    void quad(float cx, float cy, float fx, float fy) {
        if (polys.empty()) move(x, y);
        const auto a = px(x, y), c = px(cx, cy), b = px(fx, fy);
        flatten_quad(a.first, a.second, c.first, c.second, b.first, b.second, 0.01f, polys.back().pts);
        x = fx; y = fy;
    }
    void cubic(float ax, float ay, float bx, float by, float fx, float fy) {
        if (polys.empty()) move(x, y);
        const auto p0 = px(x, y), p1 = px(ax, ay), p2 = px(bx, by), p3 = px(fx, fy);
        flatten_cubic(p0.first, p0.second, p1.first, p1.second, p2.first, p2.second, p3.first, p3.second, 0.01f, polys.back().pts);
        x = fx; y = fy;
    }
};

struct FontFile::Cff {
    FontBytes data;
    bool v2 = false;
    CffIndex glyphs, global;
    std::vector<CffIndex> local; // subroutines of each font DICT
    size_t fd_select = 0;
    VariationStore store;

    bool load(FontBytes d) {
        data = d;
        v2 = d.u8(0) == 2;
        if (d.u8(0) != 1 && !v2) return false;
        FontBytes top;
        if (v2) {
            top = d.sub(d.u8(2), d.u16(3));
            global = CffIndex(d, size_t{d.u8(2)} + d.u16(3), 4);
        } else {
            const CffIndex names(d, d.u8(2), 2), tops(d, names.end, 2), strings(d, tops.end, 2);
            top = tops.at(0);
            global = CffIndex(d, strings.end, 2);
        }
        size_t chars = 0, fd_array = 0, vstore = 0;
        std::pair<size_t, size_t> priv{0, 0};
        auto offset = [](const std::vector<double>& a, size_t i) { return i < a.size() && a[i] > 0.0 ? static_cast<size_t>(a[i]) : size_t{0}; };
        auto on_private = [&](uint32_t op, const std::vector<double>& a) { if (op == 18) priv = {offset(a, 1), offset(a, 0)}; };
        each_dict_entry(top, [&](uint32_t op, const std::vector<double>& a) {
            if (op == 17) chars = offset(a, 0);
            else if (op == 24) vstore = offset(a, 0);
            else if (op == 0x0C24) fd_array = offset(a, 0);
            else if (op == 0x0C25) fd_select = offset(a, 0);
            on_private(op, a);
        });
        glyphs = CffIndex(d, chars, v2 ? 4 : 2);
        if (!chars || glyphs.count == 0) return false;
        if (vstore) store.data = d.sub(vstore + 2);
        auto add_local = [&] {
            size_t subrs = 0;
            each_dict_entry(d.sub(priv.first, priv.second), [&](uint32_t op, const std::vector<double>& a) { if (op == 19) subrs = offset(a, 0); });
            local.push_back(subrs ? CffIndex(d, priv.first + subrs, v2 ? 4 : 2) : CffIndex());
        };
        if (!fd_array) { add_local(); return true; }
        const CffIndex dicts(d, fd_array, v2 ? 4 : 2);
        for (uint32_t i = 0; i < std::min(dicts.count, 65536u); ++i) {
            priv = {0, 0};
            each_dict_entry(dicts.at(i), on_private);
            add_local();
        }
        return true;
    }

    uint32_t font_dict(uint32_t gid) const {
        if (!fd_select) return 0;
        const uint32_t format = data.u8(fd_select);
        if (format == 0) return data.u8(fd_select + 1 + gid);
        // Ranges with their first glyph, 16 bit in format 3 and 32 bit in format 4
        const bool wide = format == 4;
        const size_t entry = wide ? 6 : 3, first = fd_select + (wide ? 5 : 3);
        uint32_t lo = 0, hi = wide ? data.u32(fd_select + 1) : data.u16(fd_select + 1);
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            const size_t e = first + mid * entry;
            if ((wide ? data.u32(e) : data.u16(e)) <= gid) lo = mid + 1;
            else hi = mid;
        }
        if (lo == 0) return 0;
        const size_t e = first + (lo - 1) * entry;
        return wide ? data.u16(e + 4) : data.u8(e + 2);
    }

    // Runs a Type 2 charstring.
    struct Run {
        const Cff& cff;
        const CffIndex& subrs;
        const std::vector<float>& coords;
        Outline& out;
        std::vector<float> st;
        size_t stems = 0;
        uint32_t vsindex = 0;
        size_t budget = 200000; // operators and numbers per glyph, calls can multiply them
        bool width_seen = false, done = false;

        float arg(size_t i) const { return i < st.size() ? st[i] : 0.0f; }
        // The first operator that clears the stack may have the width in front.
        size_t skip_width(bool present) {
            const size_t skip = !cff.v2 && !width_seen && present ? 1 : 0;
            width_seen = true;
            return skip;
        }
        void rmove(float dx, float dy) { out.move(out.x + dx, out.y + dy); }
        void rline(float dx, float dy) { out.line(out.x + dx, out.y + dy); }
        void rcurve(float ax, float ay, float bx, float by, float cx, float cy) {
            const float x1 = out.x + ax, y1 = out.y + ay, x2 = x1 + bx, y2 = y1 + by;
            out.cubic(x1, y1, x2, y2, x2 + cx, y2 + cy);
        }
        void call(const CffIndex& index, int depth) {
            if (st.empty()) return;
            const int bias = index.count < 1240 ? 107 : index.count < 33900 ? 1131 : 32768;
            const float v = st.back() + static_cast<float>(bias);
            st.pop_back();
            if (v >= 0.0f && v < static_cast<float>(index.count)) run(index.at(static_cast<uint32_t>(v)), depth + 1);
        }
        void blend() {
            if (st.empty()) return;
            const uint32_t regions = cff.store.region_count(vsindex);
            const size_t n = st.back() > 0.0f ? static_cast<size_t>(st.back()) : 0;
            st.pop_back();
            if (n > st.size() || n * (size_t{regions} + 1) > st.size()) { st.clear(); return; }
            const size_t base = st.size() - n * (size_t{regions} + 1);
            for (uint32_t r = 0; r < regions; ++r) {
                const float f = coords.empty() ? 0.0f : cff.store.scalar(vsindex, r, coords);
                if (f != 0.0f) for (size_t i = 0; i < n; ++i) st[base + i] += f * st[base + n + i * regions + r];
            }
            st.resize(base + n);
        }
        // Curves that alternate between horizontal and vertical tangents
        void alternating(bool horizontal) {
            size_t i = 0;
            while (i + 4 <= st.size()) {
                const float last = st.size() - i == 5 ? st[i + 4] : 0.0f;
                if (horizontal) rcurve(st[i], 0, st[i + 1], st[i + 2], last, st[i + 3]);
                else rcurve(0, st[i], st[i + 1], st[i + 2], st[i + 3], last);
                horizontal = !horizontal;
                i += 4;
            }
        }
        void flex(uint32_t op) {
            if (op == 35) for (size_t i = 0; i < 12; i += 6) rcurve(arg(i), arg(i + 1), arg(i + 2), arg(i + 3), arg(i + 4), arg(i + 5));
            if (op == 34) {
                rcurve(arg(0), 0, arg(1), arg(2), arg(3), 0);
                rcurve(arg(4), 0, arg(5), -arg(2), arg(6), 0);
            }
            if (op == 36) {
                rcurve(arg(0), arg(1), arg(2), arg(3), arg(4), 0);
                rcurve(arg(5), 0, arg(6), arg(7), arg(8), -(arg(1) + arg(3) + arg(7)));
            }
            if (op == 37) {
                const float dx = arg(0) + arg(2) + arg(4) + arg(6) + arg(8), dy = arg(1) + arg(3) + arg(5) + arg(7) + arg(9);
                const bool wide = std::fabs(dx) > std::fabs(dy);
                rcurve(arg(0), arg(1), arg(2), arg(3), arg(4), arg(5));
                rcurve(arg(6), arg(7), arg(8), arg(9), wide ? arg(10) : -dx, wide ? -dy : arg(10));
            }
        }

        void run(FontBytes c, int depth) {
            if (depth > 16) return;
            size_t i = 0;
            while (i < c.n && !done) {
                if (budget-- == 0) { done = true; return; }
                const uint32_t b = c.u8(i++);
                if (b >= 32 || b == 28) {
                    float v;
                    if (b == 28) { v = static_cast<float>(c.s16(i)); i += 2; }
                    else if (b <= 246) v = static_cast<float>(static_cast<int>(b) - 139);
                    else if (b <= 250) v = static_cast<float>((static_cast<int>(b) - 247) * 256 + static_cast<int>(c.u8(i++)) + 108);
                    else if (b <= 254) v = static_cast<float>(-(static_cast<int>(b) - 251) * 256 - static_cast<int>(c.u8(i++)) - 108);
                    else { v = static_cast<float>(static_cast<int32_t>(c.u32(i))) / 65536.0f; i += 4; }
                    st.push_back(v);
                    continue;
                }
                const size_t n = st.size();
                switch (b) {
                case 1: case 3: case 18: case 23: // stems
                    skip_width(n & 1);
                    stems += n / 2;
                    break;
                case 19: case 20: // the operands left are a vstem
                    skip_width(n & 1);
                    stems += n / 2;
                    i += (stems + 7) / 8;
                    break;
                case 21: { const size_t w = skip_width(n > 2); rmove(arg(w), arg(w + 1)); break; }
                case 22: { const size_t w = skip_width(n > 1); rmove(arg(w), 0); break; }
                case 4: { const size_t w = skip_width(n > 1); rmove(0, arg(w)); break; }
                case 5: for (size_t k = 0; k + 2 <= n; k += 2) rline(st[k], st[k + 1]); break;
                case 6: case 7:
                    for (size_t k = 0; k < n; ++k) {
                        if ((b == 6) == ((k & 1) == 0)) rline(st[k], 0);
                        else rline(0, st[k]);
                    }
                    break;
                case 8: for (size_t k = 0; k + 6 <= n; k += 6) rcurve(st[k], st[k + 1], st[k + 2], st[k + 3], st[k + 4], st[k + 5]); break;
                case 24: {
                    size_t k = 0;
                    for (; k + 8 <= n; k += 6) rcurve(st[k], st[k + 1], st[k + 2], st[k + 3], st[k + 4], st[k + 5]);
                    if (k + 2 <= n) rline(st[k], st[k + 1]);
                    break;
                }
                case 25: {
                    size_t k = 0;
                    for (; k + 8 <= n; k += 2) rline(st[k], st[k + 1]);
                    if (k + 6 <= n) rcurve(st[k], st[k + 1], st[k + 2], st[k + 3], st[k + 4], st[k + 5]);
                    break;
                }
                case 26: case 27: { // mostly vertical or horizontal
                    size_t k = n & 1;
                    float first = k ? st[0] : 0.0f;
                    for (; k + 4 <= n; k += 4, first = 0.0f) {
                        if (b == 26) rcurve(first, st[k], st[k + 1], st[k + 2], 0, st[k + 3]);
                        else rcurve(st[k], first, st[k + 1], st[k + 2], st[k + 3], 0);
                    }
                    break;
                }
                case 30: alternating(false); break;
                case 31: alternating(true); break;
                case 10: call(subrs, depth); continue;
                case 29: call(cff.global, depth); continue;
                case 11: return;
                case 14: done = true; return;
                case 15: vsindex = arg(0) > 0.0f ? static_cast<uint32_t>(arg(0)) : 0; break;
                case 16: blend(); continue;
                case 12: flex(c.u8(i++)); break;
                default: break;
                }
                st.clear();
            }
        }
    };
};

static std::atomic<size_t> g_font_files{0};

struct FontFile::Tables {
    Tables() { g_font_files.fetch_add(1, std::memory_order_relaxed); }
    ~Tables() {
#ifdef BRWSR_FONT_MMAP
        if (mapped) ::munmap(const_cast<uint8_t*>(data), size);
#endif
        g_font_files.fetch_sub(1, std::memory_order_relaxed);
    }
    Tables(const Tables&) = delete;
    Tables& operator=(const Tables&) = delete;

    uint64_t identity = 0;
    struct Axis { uint32_t tag; float min, def, max; };

    std::vector<uint8_t> bytes;
    const uint8_t* data = nullptr; // of `bytes` or of the mapped file
    size_t size = 0;
    bool mapped = false;
    FontBytes head, hhea, hmtx, maxp, cmap, glyf, loca, os2, gvar, avar, hvar, gsub, gpos, gdef, cblc, cbdt, sbix, colr, cpal;
    std::vector<uint32_t> kern_lookups; // of gpos, in order
    std::vector<uint32_t> liga_lookups; // of gsub, in order
    std::vector<Axis> axes;
    Cff cff;
    bool has_cff = false, symbol = false;
    uint32_t glyphs = 0;
    size_t map = 0; // chosen subtable of cmap
    uint32_t map_format = 0;

    bool load(uint32_t index) {
        const FontBytes all{data, size};
        size_t dir = 0;
        if (all.u32(0) == tag("ttcf")) {
            if (index >= all.u32(8)) return false;
            dir = all.u32(12 + size_t{index} * 4);
        }
        FontBytes fvar, cff1, cff2;
        const struct { uint32_t name; FontBytes* to; } wanted[] = {
            {tag("head"), &head}, {tag("hhea"), &hhea}, {tag("hmtx"), &hmtx}, {tag("maxp"), &maxp}, {tag("cmap"), &cmap},
            {tag("glyf"), &glyf}, {tag("loca"), &loca}, {tag("OS/2"), &os2}, {tag("gvar"), &gvar}, {tag("avar"), &avar},
            {tag("HVAR"), &hvar}, {tag("GSUB"), &gsub}, {tag("GPOS"), &gpos}, {tag("GDEF"), &gdef}, {tag("CBLC"), &cblc}, {tag("CBDT"), &cbdt}, {tag("sbix"), &sbix}, {tag("COLR"), &colr}, {tag("CPAL"), &cpal}, {tag("fvar"), &fvar}, {tag("CFF "), &cff1}, {tag("CFF2"), &cff2}};
        const uint32_t count = all.u16(dir + 4);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t e = dir + 12 + size_t{i} * 16;
            for (const auto& w : wanted) if (all.u32(e) == w.name) *w.to = all.sub(all.u32(e + 8), all.u32(e + 12));
        }
        glyphs = maxp.u16(4);
        if (!glyphs || !head.u16(18) || !hhea.u16(34) || hmtx.n == 0) return false;
        has_cff = cff2.n ? cff.load(cff2) : cff1.n && cff.load(cff1);
        choose_map();
        kern_lookups = feature_lookups(gpos, {tag("kern")});
        liga_lookups = feature_lookups(gsub, {tag("liga"), tag("clig"), tag("rlig")});
        const uint32_t axis_count = fvar.u16(8), axis_size = fvar.u16(10);
        for (uint32_t i = 0; i < axis_count && axis_size >= 20; ++i) {
            const FontBytes a = fvar.sub(size_t{fvar.u16(4)} + size_t{i} * axis_size, 20);
            auto fixed = [&](size_t at) { return static_cast<float>(static_cast<int32_t>(a.u32(at))) / 65536.0f; };
            if (a.n == 20) axes.push_back({a.u32(0), fixed(4), fixed(8), fixed(12)});
        }
        return true;
    }

    void choose_map() {
        int best = 0;
        for (uint32_t i = 0; i < cmap.u16(2); ++i) {
            const uint32_t platform = cmap.u16(4 + size_t{i} * 8), encoding = cmap.u16(6 + size_t{i} * 8);
            const size_t at = cmap.u32(8 + size_t{i} * 8);
            const uint32_t format = cmap.u16(at);
            const bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
            int rank = 0;
            if (format == 12) rank = unicode ? 5 : 0;
            else if (format == 4) rank = unicode ? 4 : platform == 3 && encoding == 0 ? 3 : 1;
            else if (format == 6 || format == 0 || format == 10) rank = unicode ? 2 : 1;
            if (rank <= best) continue;
            best = rank;
            map = at;
            map_format = format;
            symbol = rank == 3;
        }
    }

    uint32_t lookup(uint32_t cp) const {
        const FontBytes m = cmap.sub(map);
        if (!map || !m.n) return 0;
        if (map_format == 12) {
            uint32_t lo = 0, hi = m.u32(12);
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                const size_t g = 16 + size_t{mid} * 12;
                if (cp < m.u32(g)) hi = mid;
                else if (cp > m.u32(g + 4)) lo = mid + 1;
                else return m.u32(g + 8) + (cp - m.u32(g));
            }
            return 0;
        }
        if (map_format == 0) return cp < 256 ? m.u8(6 + cp) : 0;
        if (map_format == 6) return cp >= m.u16(6) && cp - m.u16(6) < m.u16(8) ? m.u16(10 + size_t{cp - m.u16(6)} * 2) : 0;
        if (map_format == 10) return cp >= m.u32(12) && cp - m.u32(12) < m.u32(16) ? m.u16(20 + size_t{cp - m.u32(12)} * 2) : 0;
        if (map_format != 4 || cp > 0xFFFFu) return 0;
        const uint32_t segs = m.u16(6) / 2;
        uint32_t lo = 0, hi = segs;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            if (m.u16(14 + size_t{mid} * 2) < cp) lo = mid + 1;
            else hi = mid;
        }
        const size_t starts = 16 + size_t{segs} * 2, deltas = starts + size_t{segs} * 2, ranges = deltas + size_t{segs} * 2;
        if (lo >= segs || m.u16(starts + size_t{lo} * 2) > cp) return 0;
        const uint32_t delta = m.u16(deltas + size_t{lo} * 2), range = m.u16(ranges + size_t{lo} * 2);
        if (range == 0) return (cp + delta) & 0xFFFFu;
        const uint32_t g = m.u16(ranges + size_t{lo} * 2 + range + size_t{cp - m.u16(starts + size_t{lo} * 2)} * 2);
        return g ? (g + delta) & 0xFFFFu : 0;
    }

    std::vector<std::pair<uint32_t, uint32_t>> coverage() const {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        auto add = [&](uint32_t first, uint32_t last) {
            if (!out.empty() && first <= out.back().second + 1 && first >= out.back().first) out.back().second = std::max(out.back().second, last);
            else out.emplace_back(first, last);
        };
        const FontBytes m = cmap.sub(map);
        if (!map) return out;
        if (map_format == 12) {
            const size_t groups = std::min<size_t>(m.u32(12), m.n / 12);
            for (size_t i = 0; i < groups; ++i) {
                const uint32_t first = m.u32(16 + i * 12), last = std::min(m.u32(20 + i * 12), 0x10FFFFu);
                if (first <= last) add(first, last);
            }
        } else if (map_format == 4) {
            const uint32_t segs = m.u16(6) / 2;
            for (uint32_t i = 0; i < segs; ++i) {
                const uint32_t first = m.u16(16 + size_t{segs} * 2 + size_t{i} * 2), last = m.u16(14 + size_t{i} * 2);
                for (uint32_t cp = first; cp <= last && cp < 0xFFFFu; ++cp) if (lookup(cp)) add(cp, cp);
            }
        } else {
            for (uint32_t cp = 0; cp < 0x10000u; ++cp) if (lookup(cp)) add(cp, cp);
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    // Position of a glyph in a coverage table, -1 if it is not in there
    static int64_t coverage_index(FontBytes c, uint32_t gid) {
        const uint32_t n = c.u16(2);
        const size_t entry = c.u16(0) == 1 ? 2 : 6;
        uint32_t lo = 0, hi = n;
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

    static uint32_t glyph_class(FontBytes c, uint32_t gid) {
        if (c.u16(0) == 1) {
            const uint32_t i = gid - c.u16(2);
            return gid >= c.u16(2) && i < c.u16(4) ? c.u16(6 + size_t{i} * 2) : 0;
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

    // The lookups of some features for Latin or else for any script, in their order
    static std::vector<uint32_t> feature_lookups(FontBytes table, std::initializer_list<uint32_t> names) {
        std::vector<uint32_t> out;
        const FontBytes scripts = table.sub(table.u16(4)), features = table.sub(table.u16(6));
        FontBytes script;
        for (uint32_t i = 0; table.n && i < scripts.u16(0); ++i) {
            const uint32_t name = scripts.u32(2 + size_t{i} * 6);
            if (name == tag("latn") || (name == tag("DFLT") && !script.n)) script = scripts.sub(scripts.u16(6 + size_t{i} * 6));
        }
        if (!script.n || !script.u16(0)) return out;
        const FontBytes lang = script.sub(script.u16(0));
        for (uint32_t i = 0; i < lang.u16(4); ++i) {
            const size_t f = 2 + size_t{lang.u16(6 + size_t{i} * 2)} * 6;
            if (f + 6 > features.n || std::find(names.begin(), names.end(), features.u32(f)) == names.end()) continue;
            const FontBytes feature = features.sub(features.u16(f + 4));
            for (uint32_t k = 0; k < feature.u16(2); ++k) out.push_back(feature.u16(4 + size_t{k} * 2));
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    // Calls fn(subtable) for the ligature subtables of a lookup.
    template <typename F> void each_ligature_table(uint32_t lookup, F fn) const {
        each_table(lookup, [&](uint32_t type, FontBytes sub) { if (type == 4 && sub.u16(0) == 1) fn(sub); });
    }

    template <typename F> void each_table(uint32_t lookup, F fn) const {
        const FontBytes lookups = gsub.sub(gsub.u16(8));
        if (!gsub.n || lookup >= lookups.u16(0)) return;
        const FontBytes l = lookups.sub(lookups.u16(2 + size_t{lookup} * 2));
        for (uint32_t k = 0; k < l.u16(4); ++k) {
            FontBytes sub = l.sub(l.u16(6 + size_t{k} * 2));
            uint32_t type = l.u16(0);
            if (type == 7) { // extension
                type = sub.u16(2);
                sub = sub.sub(sub.u32(4));
            }
            fn(type, sub);
        }
    }

    // Reads one pair adjustment subtable; false if it says nothing about the pair.
    static bool pair_adjustment(FontBytes t, uint32_t left, uint32_t right, int32_t& advance) {
        const int64_t at = coverage_index(t.sub(t.u16(2)), left);
        if (at < 0) return false;
        auto size = [](uint32_t format) { size_t n = 0; for (; format; format &= format - 1) n += 2; return n; };
        const uint32_t format = t.u16(4);
        const size_t both = size(format & 0xFFu) + size(t.u16(6) & 0xFFu), x_advance = size(format & 3u);
        size_t value = 0;
        if (t.u16(0) == 1) {
            if (at >= t.u16(8)) return false;
            const size_t set = t.u16(10 + static_cast<size_t>(at) * 2), record = 2 + both;
            uint32_t lo = 0, hi = t.u16(set);
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                if (t.u16(set + 2 + mid * record) < right) lo = mid + 1;
                else hi = mid;
            }
            if (lo >= t.u16(set) || t.u16(set + 2 + lo * record) != right) return false;
            value = set + 4 + lo * record;
        } else if (t.u16(0) == 2) {
            const uint32_t a = glyph_class(t.sub(t.u16(8)), left), b = glyph_class(t.sub(t.u16(10)), right), columns = t.u16(14);
            if (a >= t.u16(12) || b >= columns) return false;
            value = 16 + (size_t{a} * columns + b) * both;
        } else {
            return false;
        }
        if (format & 4u) advance += t.s16(value + x_advance);
        return true;
    }

    static FontBytes ligature_set(FontBytes t, uint32_t gid) {
        const int64_t at = coverage_index(t.sub(t.u16(2)), gid);
        return at < 0 || at >= t.u16(4) ? FontBytes{} : t.sub(t.u16(6 + static_cast<size_t>(at) * 2));
    }

    // Applies one ligature subtable to the glyphs; `lengths` counts the glyphs that are in each.
    static void ligate(FontBytes t, std::vector<uint32_t>& gids, std::vector<uint32_t>& lengths) {
        for (size_t at = 0; at < gids.size(); ++at) {
            const FontBytes set = ligature_set(t, gids[at]);
            for (uint32_t i = 0; i < set.u16(0); ++i) {
                const FontBytes lig = set.sub(set.u16(2 + size_t{i} * 2));
                const uint32_t parts = lig.u16(2);
                if (parts < 1 || at + parts > gids.size()) continue;
                bool same = true;
                for (uint32_t k = 1; k < parts && same; ++k) same = lig.u16(4 + size_t{k - 1} * 2) == gids[at + k];
                if (!same) continue;
                gids[at] = lig.u16(0);
                for (uint32_t k = 1; k < parts; ++k) lengths[at] += lengths[at + k];
                const auto first = static_cast<ptrdiff_t>(at) + 1, last = static_cast<ptrdiff_t>(at + parts);
                gids.erase(gids.begin() + first, gids.begin() + last);
                lengths.erase(lengths.begin() + first, lengths.begin() + last);
                break;
            }
        }
    }

    FontBytes glyph_data(uint32_t gid) const {
        if (gid >= glyphs) return {};
        const bool wide = head.u16(50) != 0;
        const size_t a = wide ? loca.u32(size_t{gid} * 4) : loca.u16(size_t{gid} * 2) * size_t{2};
        const size_t b = wide ? loca.u32(size_t{gid} * 4 + 4) : loca.u16(size_t{gid} * 2 + 2) * size_t{2};
        return b > a ? glyf.sub(a, b - a) : FontBytes{};
    }

    // Adds the variation of a glyph to its points, the last four of which are the phantom points.
    void vary(uint32_t gid, const std::vector<float>& coords, std::vector<GlyphPoint>& pts, bool composite) const {
        if (coords.empty() || gid >= gvar.u16(12)) return;
        const bool wide = (gvar.u16(14) & 1u) != 0;
        const size_t table = 20, a = wide ? gvar.u32(table + size_t{gid} * 4) : gvar.u16(table + size_t{gid} * 2) * size_t{2};
        const size_t b = wide ? gvar.u32(table + size_t{gid} * 4 + 4) : gvar.u16(table + size_t{gid} * 2 + 2) * size_t{2};
        if (b <= a) return;
        const FontBytes d = gvar.sub(gvar.u32(16) + a, b - a);
        const uint32_t axis_count = gvar.u16(4), tuples = d.u16(0) & 0x0FFFu;
        if (axis_count != coords.size()) return;
        const std::vector<GlyphPoint> orig = pts;
        PackedReader r{d, d.u16(2)};
        std::vector<uint32_t> shared;
        if (d.u16(0) & 0x8000u) shared = r.points();
        size_t header = 4, data = r.at;
        std::vector<float> dx, dy, full;
        std::vector<uint8_t> touched;
        for (uint32_t t = 0; t < tuples && header < d.n; ++t) {
            const uint32_t size = d.u16(header), index = d.u16(header + 2);
            header += 4;
            const size_t coord_bytes = size_t{axis_count} * 2;
            FontBytes peak = gvar.sub(gvar.u32(8) + (index & 0x0FFFu) * coord_bytes, coord_bytes), start, end;
            if (index & 0x8000u) { peak = d.sub(header, coord_bytes); header += coord_bytes; }
            const bool between = (index & 0x4000u) != 0;
            if (between) { start = d.sub(header, coord_bytes); end = d.sub(header + coord_bytes, coord_bytes); header += coord_bytes * 2; }
            float f = 1.0f;
            for (uint32_t i = 0; i < axis_count && f != 0.0f; ++i) {
                const float p = peak.f2dot14(size_t{i} * 2);
                f *= axis_scalar(coords[i], between ? start.f2dot14(size_t{i} * 2) : std::min(p, 0.0f), p, between ? end.f2dot14(size_t{i} * 2) : std::max(p, 0.0f));
            }
            PackedReader tr{d.sub(data, size), 0};
            data += size;
            if (f == 0.0f) continue;
            const std::vector<uint32_t> own = index & 0x2000u ? tr.points() : shared;
            const size_t count = own.empty() ? pts.size() : own.size();
            tr.deltas(dx, count);
            tr.deltas(dy, count);
            touched.assign(pts.size(), own.empty());
            for (std::vector<float>* v : {&dx, &dy}) {
                float GlyphPoint::* axis = v == &dx ? &GlyphPoint::x : &GlyphPoint::y;
                if (!own.empty()) {
                    full.assign(pts.size(), 0.0f);
                    for (size_t i = 0; i < count; ++i) if (own[i] < pts.size()) { full[own[i]] = (*v)[i]; touched[own[i]] = 1; }
                    if (!composite) {
                        size_t first = 0;
                        for (size_t i = 0; i + 4 < pts.size(); ++i) {
                            if (!pts[i].last) continue;
                            interpolate_untouched(orig, touched, full, first, i, axis);
                            first = i + 1;
                        }
                    }
                    v->swap(full);
                }
                for (size_t i = 0; i < pts.size(); ++i) pts[i].*axis += (*v)[i] * f;
            }
        }
    }

    // Points of a TrueType glyph in font units; `phantom` receives the change of the advance.
    void points(uint32_t gid, const std::vector<float>& coords, std::vector<GlyphPoint>& out, int depth, size_t& budget,
                float* advance_delta = nullptr) const {
        const FontBytes g = glyph_data(gid);
        const int contours = g.s16(0);
        if (depth > 8 || budget == 0) return;
        --budget;
        std::vector<GlyphPoint> pts;
        auto finish = [&](bool composite) {
            pts.resize(pts.size() + 4);
            vary(gid, coords, pts, composite);
            if (advance_delta) *advance_delta = pts[pts.size() - 3].x - pts[pts.size() - 4].x;
            pts.resize(pts.size() - 4);
        };
        if (g.n < 10 || contours == 0) { if (advance_delta) finish(false); return; }
        if (contours > 0) {
            const size_t ends = 10, count = size_t{g.u16(ends + size_t(contours) * 2 - 2)} + 1;
            size_t at = ends + size_t(contours) * 2;
            at += 2 + g.u16(at);
            if (at >= g.n || count > g.n * 256) return;
            std::vector<uint8_t> flags;
            while (flags.size() < count && at < g.n) {
                const uint8_t f = static_cast<uint8_t>(g.u8(at++));
                const uint32_t repeat = f & 8u ? g.u8(at++) : 0u;
                flags.insert(flags.end(), std::min<size_t>(repeat + 1u, count - flags.size()), f);
            }
            flags.resize(count, 0x31);
            pts.resize(count);
            for (int axis = 0; axis < 2; ++axis) {
                const uint32_t is_short = axis ? 4u : 2u, same = axis ? 0x20u : 0x10u;
                int32_t v = 0;
                for (size_t i = 0; i < count; ++i) {
                    if (flags[i] & is_short) { const int32_t d = static_cast<int32_t>(g.u8(at++)); v += flags[i] & same ? d : -d; }
                    else if (!(flags[i] & same)) { v += g.s16(at); at += 2; }
                    (axis ? pts[i].y : pts[i].x) = static_cast<float>(v);
                    pts[i].on = flags[i] & 1u;
                }
            }
            for (int c = 0; c < contours; ++c) if (const size_t e = g.u16(ends + size_t(c) * 2); e < count) pts[e].last = true;
            pts.back().last = true;
            finish(false);
            out.insert(out.end(), pts.begin(), pts.end());
            return;
        }
        struct Part { uint32_t gid, flags; int a, b; Affine m; };
        std::vector<Part> parts;
        size_t at = 10;
        uint32_t flags = 0x20u;
        while ((flags & 0x20u) && at < g.n && parts.size() < budget) {
            Part p{g.u16(at + 2), flags = g.u16(at), 0, 0, {}};
            at += 4;
            const bool words = flags & 1u, xy = flags & 2u;
            auto arg = [&]() {
                const uint32_t v = words ? g.u16(at) : g.u8(at);
                at += words ? 2 : 1;
                return !xy ? static_cast<int>(v) : words ? static_cast<int>(static_cast<int16_t>(v)) : static_cast<int>(static_cast<int8_t>(v));
            };
            p.a = arg();
            p.b = arg();
            auto next = [&]() { const float v = g.f2dot14(at); at += 2; return v; };
            if (flags & 8u) p.m.a = p.m.d = next();
            else if (flags & 0x40u) { p.m.a = next(); p.m.d = next(); }
            else if (flags & 0x80u) { p.m.a = next(); p.m.b = next(); p.m.c = next(); p.m.d = next(); }
            pts.push_back(xy ? GlyphPoint{static_cast<float>(p.a), static_cast<float>(p.b), true, false} : GlyphPoint{});
            parts.push_back(p);
        }
        finish(true);
        const size_t base = out.size();
        for (size_t i = 0; i < parts.size(); ++i) {
            const Part& p = parts[i];
            const size_t first = out.size();
            points(p.gid, coords, out, depth + 1, budget);
            float dx = pts[i].x, dy = pts[i].y;
            for (size_t k = first; k < out.size(); ++k) std::tie(out[k].x, out[k].y) = p.m.apply(out[k].x, out[k].y);
            if (!(p.flags & 2u)) { // one point of each part comes together
                const size_t a = base + static_cast<size_t>(p.a), b = first + static_cast<size_t>(p.b);
                dx = a < first && b < out.size() ? out[a].x - out[b].x : 0.0f;
                dy = a < first && b < out.size() ? out[a].y - out[b].y : 0.0f;
            } else if (p.flags & 0x800u) {
                dx *= std::hypot(p.m.a, p.m.b);
                dy *= std::hypot(p.m.c, p.m.d);
            }
            for (size_t k = first; k < out.size(); ++k) { out[k].x += dx; out[k].y += dy; }
        }
    }

    float advance_change(uint32_t gid, const std::vector<float>& coords) const {
        if (coords.empty()) return 0.0f;
        if (hvar.n) {
            const auto [outer, inner] = hvar.u32(8) ? mapped_delta(hvar.sub(hvar.u32(8)), gid) : std::pair{0u, gid};
            return VariationStore{hvar.sub(hvar.u32(4))}.delta(outer, inner, coords);
        }
        float d = 0.0f;
        size_t budget = 1;
        std::vector<GlyphPoint> unused;
        if (gvar.n) points(gid, coords, unused, 0, budget, &d);
        return d;
    }
};

std::vector<std::pair<uint32_t, uint32_t>> cmap_coverage(const std::vector<uint8_t>& cmap) { return FontFile::coverage_of({cmap.data(), cmap.size()}); }

std::vector<std::pair<uint32_t, uint32_t>> FontFile::coverage_of(FontBytes cmap) {
    Tables t;
    t.cmap = cmap;
    t.choose_map();
    return t.coverage();
}

FontFile::~FontFile() = default;

std::shared_ptr<const FontFile> FontFile::load(std::vector<uint8_t> bytes, uint32_t index) {
    auto t = std::make_shared<Tables>();
    t->bytes = std::move(bytes);
    t->data = t->bytes.data();
    const size_t hashed = t->size = t->bytes.size();
    return finish(std::move(t), index, hashed);
}

std::shared_ptr<const FontFile> FontFile::open(const std::string& path, uint32_t index) {
#ifdef BRWSR_FONT_MMAP
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st{};
    void* at = ::fstat(fd, &st) == 0 && st.st_size > 12 ? ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    ::close(fd);
    if (at == MAP_FAILED) return nullptr;
    auto t = std::make_shared<Tables>();
    t->data = static_cast<const uint8_t*>(at);
    t->size = static_cast<size_t>(st.st_size);
    t->mapped = true;
    // The table directory with the checksums of all tables tells files apart without reading all of them
    const FontBytes all{t->data, t->size};
    const size_t dir = all.u32(0) == tag("ttcf") ? all.u32(12 + size_t{index} * 4) : 0;
    const size_t hashed = std::min(t->size, dir + 12 + size_t{all.u16(dir + 4)} * 16);
    return finish(std::move(t), index, hashed);
#else
    std::vector<uint8_t> bytes;
    if (FILE* fp = std::fopen(path.c_str(), "rb")) {
        if (std::fseek(fp, 0, SEEK_END) == 0) {
            const long n = std::ftell(fp);
            std::fseek(fp, 0, SEEK_SET);
            if (n > 12) bytes.resize(static_cast<size_t>(n));
            if (std::fread(bytes.data(), 1, bytes.size(), fp) != bytes.size()) bytes.clear();
        }
        std::fclose(fp);
    }
    return bytes.empty() ? nullptr : load(std::move(bytes), index);
#endif
}

std::shared_ptr<const FontFile> FontFile::finish(std::shared_ptr<Tables> t, uint32_t index, size_t hashed) {
    if (!t->load(index)) return nullptr;
    uint64_t hash = t->size * 31u + index;
    for (size_t i = 0; i < hashed; i += 8) {
        uint64_t word = 0;
        std::memcpy(&word, t->data + i, std::min<size_t>(8, hashed - i));
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }
    t->identity = hash;
    std::shared_ptr<FontFile> f(new FontFile());
    f->_upem = static_cast<float>(t->head.u16(18));
    f->_t = std::move(t);
    return f;
}

bool FontFile::has_axis(const char (&name)[5]) const {
    return std::any_of(_t->axes.begin(), _t->axes.end(), [&](const Tables::Axis& a) { return a.tag == tag(name); });
}

std::shared_ptr<const FontFile> FontFile::instance(float weight, bool italic, float em_px, const FontAxes& axes) const {
    if (_t->axes.empty()) return nullptr;
    std::shared_ptr<FontFile> f(new FontFile(*this));
    f->_coords.clear();
    size_t map = 8; // of avar
    for (const Tables::Axis& a : _t->axes) {
        float v = a.def;
        if (a.tag == tag("wght")) v = weight;
        else if (a.tag == tag("ital")) v = italic ? 1.0f : 0.0f;
        else if (a.tag == tag("slnt")) v = italic ? -14.0f : 0.0f;
        else if (a.tag == tag("opsz")) v = axes.optical ? em_px : a.def;
        else if (a.tag == tag("wdth")) v = axes.stretch;
        for (const auto& [name, value] : axes.settings) if (name == a.tag) v = value;
        v = std::clamp(v, std::min(a.min, a.max), std::max(a.min, a.max));
        float n = 0.0f;
        if (v < a.def && a.def > a.min) n = (v - a.def) / (a.def - a.min);
        else if (v > a.def && a.max > a.def) n = (v - a.def) / (a.max - a.def);
        const uint32_t pairs = _t->avar.u16(map);
        for (uint32_t i = 1; i < pairs; ++i) {
            const size_t e = map + 2 + size_t{i} * 4;
            const float from = _t->avar.f2dot14(e), before = _t->avar.f2dot14(e - 4);
            if (n > from && i + 1 < pairs) continue;
            const float to = _t->avar.f2dot14(e + 2), to_before = _t->avar.f2dot14(e - 2);
            n = from > before ? to_before + (to - to_before) * (n - before) / (from - before) : to;
            break;
        }
        map += 2 + size_t{pairs} * 4;
        f->_coords.push_back(std::clamp(n, -1.0f, 1.0f));
    }
    if (std::all_of(f->_coords.begin(), f->_coords.end(), [](float c) { return c == 0.0f; })) f->_coords.clear();
    return f;
}

FontBytes FontFile::bytes() const { return {_t->data, _t->size}; }

FontSynthesis FontFile::own_style() const {
    const FontBytes &os2 = _t->os2, &head = _t->head;
    if (os2.n >= 64) return {os2.u16(4) >= 600, (os2.u16(62) & 0x201u) != 0}; // usWeightClass; ITALIC or OBLIQUE
    if (head.n >= 46) return {(head.u16(44) & 1u) != 0, (head.u16(44) & 2u) != 0};
    return {};
}

void FontFile::vmetrics(float em_px, float& ascent, float& descent, float& line_gap) const {
    int a = _t->hhea.s16(4), d = _t->hhea.s16(6), g = _t->hhea.s16(8);
    // USE_TYPO_METRICS, or no values in hhea
    if (_t->os2.n >= 74 && ((_t->os2.u16(62) & 0x80u) || (a == 0 && d == 0))) {
        a = _t->os2.s16(68);
        d = _t->os2.s16(70);
        g = _t->os2.s16(72);
    }
    const float s = scale(em_px);
    ascent = static_cast<float>(a) * s;
    descent = static_cast<float>(-d) * s;
    line_gap = static_cast<float>(g) * s;
}

float FontFile::em_ascent() const {
    const auto share = [](int up, int down) { return up >= 0 && down >= 0 && up + down > 0 ? static_cast<float>(up) / static_cast<float>(up + down) : -1.0f; };
    const float typo = _t->os2.n >= 74 ? share(_t->os2.s16(68), -_t->os2.s16(70)) : -1.0f;
    return typo >= 0.0f ? typo : share(_t->hhea.s16(4), -_t->hhea.s16(6));
}

void FontFile::letter_heights(float em_px, float& cap, float& ex) const {
    const bool told = _t->os2.n >= 90 && _t->os2.u16(0) >= 2;
    const auto height = [&](size_t at, uint32_t letter, float& out) {
        if (const int h = told ? _t->os2.s16(at) : 0; h > 0) {
            out = static_cast<float>(h) * scale(em_px);
            return;
        }
        std::vector<Subpath> paths;
        if (const uint32_t gid = glyph_index(letter)) contours(gid, em_px, paths);
        float top = 0.0f;
        for (const Subpath& p : paths) for (const auto& [px, py] : p.pts) top = std::max(top, -py);
        if (top > 0.0f) out = top;
    };
    height(86, 'x', ex);
    height(88, 'H', cap);
}

void FontFile::letter_widths(float em_px, float& average, float& most) const {
    const float s = scale(em_px);
    if (const int w = _t->os2.n >= 4 ? _t->os2.s16(2) : 0; w > 0) average = static_cast<float>(w) * s;
    if (const int w = _t->head.n >= 44 ? _t->head.s16(40) - _t->head.s16(36) : 0; w > 0) most = static_cast<float>(w) * s;
}

uint32_t FontFile::glyph_index(uint32_t cp) const {
    uint32_t g = _t->lookup(cp);
    if (g == 0 && _t->symbol && cp < 256) g = _t->lookup(0xF000u + cp);
    return g < _t->glyphs ? g : 0;
}

float FontFile::advance(uint32_t gid, float em_px) const {
    const uint32_t row = std::min(gid, _t->hhea.u16(34) - 1u);
    return std::max(0.0f, static_cast<float>(_t->hmtx.u16(size_t{row} * 4)) + _t->advance_change(gid, _coords)) * scale(em_px);
}

bool FontFile::has_kerning() const { return !_t->kern_lookups.empty(); }

int32_t FontFile::kerning(uint32_t left, uint32_t right) const {
    const FontBytes lookups = _t->gpos.sub(_t->gpos.u16(8));
    int32_t sum = 0;
    for (const uint32_t i : _t->kern_lookups) {
        if (i >= lookups.u16(0)) continue;
        const FontBytes l = lookups.sub(lookups.u16(2 + size_t{i} * 2));
        for (uint32_t k = 0; k < l.u16(4); ++k) {
            FontBytes sub = l.sub(l.u16(6 + size_t{k} * 2));
            uint32_t type = l.u16(0);
            if (type == 9) { // extension
                type = sub.u16(2);
                sub = sub.sub(sub.u32(4));
            }
            if (type == 2 && Tables::pair_adjustment(sub, left, right, sum)) break;
        }
    }
    return sum;
}

uint32_t FontFile::ligature(std::vector<uint32_t> gids) const {
    std::vector<uint32_t> lengths(gids.size(), 1);
    const uint32_t count = _t->gsub.n ? _t->gsub.sub(_t->gsub.u16(8)).u16(0) : 0;
    for (uint32_t i = 0; i < count && gids.size() > 1; ++i) _t->each_ligature_table(i, [&](FontBytes t) { Tables::ligate(t, gids, lengths); });
    return gids.size() == 1 && gids[0] < _t->glyphs ? gids[0] : 0;
}

FontFile::Replacements FontFile::replacements(const std::vector<std::pair<uint32_t, uint32_t>>& features) const {
    Replacements out;
    for (const auto& [name, value] : features) {
        if (!value || name == tag("frac") || name == tag("afrc")) continue; // these depend on the glyphs around
        for (const uint32_t lookup : Tables::feature_lookups(_t->gsub, {name})) out.emplace_back(lookup, value - 1u);
    }
    std::sort(out.begin(), out.end());
    return out;
}

uint32_t FontFile::replaced(uint32_t gid, const Replacements& by) const {
    for (const auto& [lookup, which] : by) {
        bool done = false;
        _t->each_table(lookup, [&](uint32_t type, FontBytes t) {
            if (done || (type != 1 && type != 3)) return;
            const int64_t at = Tables::coverage_index(t.sub(t.u16(2)), gid);
            if (at < 0) return;
            const size_t i = static_cast<size_t>(at);
            uint32_t to = gid;
            if (type == 1 && t.u16(0) == 1) to = (gid + t.u16(4)) & 0xFFFFu;
            else if (i < t.u16(4)) {
                const size_t place = t.u16(6 + i * 2);
                to = type == 1 ? static_cast<uint32_t>(place) : which < t.u16(place) ? t.u16(place + 2 + size_t{which} * 2) : gid;
            }
            if (to < _t->glyphs) gid = to;
            done = true;
        });
    }
    return gid;
}

bool FontFile::has_ligatures() const { return !_t->liga_lookups.empty(); }
uint64_t FontFile::identity() const { return _t->identity; }
size_t FontFile::count() { return g_font_files.load(std::memory_order_relaxed); }
FontLayoutTables FontFile::layout_tables() const { return {_t->gsub, _t->gpos, _t->gdef}; }

void FontFile::join(std::vector<uint32_t>& gids, std::vector<uint32_t>& lengths) const {
    for (const uint32_t i : _t->liga_lookups) _t->each_ligature_table(i, [&](FontBytes t) { Tables::ligate(t, gids, lengths); });
    for (uint32_t& gid : gids) if (gid >= _t->glyphs) gid = 0;
}

void FontFile::ligature_starts(uint32_t gid, std::vector<uint32_t>& second) const {
    for (const uint32_t i : _t->liga_lookups) {
        _t->each_ligature_table(i, [&](FontBytes t) {
            const FontBytes set = Tables::ligature_set(t, gid);
            for (uint32_t k = 0; k < set.u16(0); ++k) {
                const FontBytes lig = set.sub(set.u16(2 + size_t{k} * 2));
                if (lig.u16(2) > 1) second.push_back(lig.u16(4));
            }
        });
    }
}

// Apple's table of glyph pictures: strikes of one size each, with the image of every glyph
static FontFile::Picture sbix_picture(FontBytes t, uint32_t glyphs, uint32_t gid, float em_px) {
    FontFile::Picture out;
    if (gid >= glyphs) return out;
    const auto image = [&](size_t strike, uint32_t g) {
        const size_t at = strike + 4 + size_t{g} * 4, from = t.u32(at), to = t.u32(at + 4);
        return to > from + 8 ? t.sub(strike + from, to - from) : FontBytes{};
    };
    size_t strike = 0;
    for (uint32_t i = 0; i < t.u32(4) && 8 + (size_t{i} + 1) * 4 <= t.n; ++i) {
        const size_t s = t.u32(8 + size_t{i} * 4);
        const float ppem = static_cast<float>(t.u16(s));
        if (ppem == 0.0f || !image(s, gid).n) continue;
        // The smallest one that does not have to be enlarged, else the largest
        if (strike && (out.ppem >= em_px ? ppem < em_px || ppem >= out.ppem : ppem <= out.ppem)) continue;
        strike = s;
        out.ppem = ppem;
    }
    if (!strike) return {};
    FontBytes g = image(strike, gid);
    for (int hops = 0; hops < 4 && g.u32(4) == 0x64757065u; ++hops) g = image(strike, g.u16(8)); // 'dupe'
    if (g.u32(4) != 0x706E6720u) return {}; // 'png '
    const FontBytes png = g.sub(8);
    if (png.u32(12) != 0x49484452u) return {}; // IHDR
    // The origin is the lower left corner of the image, upwards from the baseline
    out.bearing_x = g.s16(0);
    out.bearing_y = g.s16(2) + static_cast<int>(png.u32(20));
    out.png = png;
    return out;
}

FontFile::Picture FontFile::picture(uint32_t gid, float em_px) const {
    Picture out;
    if (_t->sbix.n && !_t->cbdt.n) return sbix_picture(_t->sbix, _t->glyphs, gid, em_px);
    const FontBytes loc = _t->cblc, dat = _t->cbdt;
    if (!dat.n) return out;
    size_t strike = 0;
    for (uint32_t i = 0; i < loc.u32(4) && 8 + (size_t{i} + 1) * 48 <= loc.n; ++i) {
        const size_t s = 8 + size_t{i} * 48;
        const float ppem = static_cast<float>(loc.u8(s + 44));
        if (gid < loc.u16(s + 40) || gid > loc.u16(s + 42) || ppem == 0.0f) continue;
        // The smallest one that does not have to be enlarged, else the largest
        if (strike && (out.ppem >= em_px ? ppem < em_px || ppem >= out.ppem : ppem <= out.ppem)) continue;
        strike = s;
        out.ppem = ppem;
    }
    if (!strike) return {};
    const FontBytes list = loc.sub(loc.u32(strike));
    for (uint32_t i = 0; i < loc.u32(strike + 8) && size_t{i} * 8 < list.n; ++i) {
        const uint32_t first = list.u16(size_t{i} * 8), last = list.u16(size_t{i} * 8 + 2);
        if (gid < first || gid > last) continue;
        const FontBytes t = list.sub(list.u32(size_t{i} * 8 + 4));
        const uint32_t format = t.u16(0), image = t.u16(2), n = gid - first;
        size_t off = 0;
        FontBytes metrics;
        if (format == 1) off = t.u32(8 + size_t{n} * 4);
        else if (format == 3) off = t.u16(8 + size_t{n} * 2);
        else if (format == 2) { off = size_t{n} * t.u32(8); metrics = t.sub(12); }
        else if (format == 4 || format == 5) {
            const size_t ids = format == 4 ? 12 : 24, entry = format == 4 ? 4 : 2;
            uint32_t lo = 0, hi = t.u32(format == 4 ? 8 : 20);
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                if (t.u16(ids + mid * entry) < gid) lo = mid + 1;
                else hi = mid;
            }
            if (t.u16(ids + lo * entry) != gid) return {};
            off = format == 4 ? t.u16(ids + lo * entry + 2) : size_t{lo} * t.u32(8);
            if (format == 5) metrics = t.sub(12);
        }
        const FontBytes g = dat.sub(size_t{t.u32(4)} + off);
        const size_t head = image == 17 ? 5 : image == 18 ? 8 : 0;
        if (head) metrics = g;
        else if (image != 19) return {};
        out.bearing_x = static_cast<int8_t>(metrics.u8(2));
        out.bearing_y = static_cast<int8_t>(metrics.u8(3));
        out.png = g.sub(head + 4, g.u32(head));
        return out;
    }
    return {};
}

FontBytes FontFile::colr() const { return _t->colr; }
FontBytes FontFile::cpal() const { return _t->cpal; }

float FontFile::colr_delta(uint32_t index) const {
    const FontBytes t = _t->colr;
    if (_coords.empty() || t.u16(0) == 0 || !t.u32(30)) return 0.0f;
    const auto [outer, inner] = t.u32(26) ? mapped_delta(t.sub(t.u32(26)), index) : std::pair{index >> 16, index & 0xFFFFu};
    return VariationStore{t.sub(t.u32(30))}.delta(outer, inner, _coords);
}

void FontFile::contours(uint32_t gid, float em_px, std::vector<Subpath>& out) const {
    Outline o;
    if (outline(gid, em_px, {}, o)) out = std::move(o.polys);
}

bool FontFile::outline(uint32_t gid, float em_px, FontSynthesis synth, Outline& out) const {
    out.s = scale(em_px);
    out.slant = synth.slant ? 0.25f : 0.0f;
    if (_t->has_cff) {
        const Cff& cff = _t->cff;
        static const CffIndex none;
        const uint32_t fd = cff.font_dict(gid);
        Cff::Run run{cff, fd < cff.local.size() ? cff.local[fd] : none, _coords, out, {}};
        run.run(cff.glyphs.at(gid), 0);
        return !out.polys.empty();
    }
    std::vector<GlyphPoint> pts;
    size_t budget = 256; // parts of a composite glyph
    _t->points(gid, _coords, pts, 0, budget);
    for (size_t first = 0; first < pts.size();) {
        size_t last = first;
        while (last + 1 < pts.size() && !pts[last].last) ++last;
        const size_t n = last - first + 1;
        // Starts on the curve, or between two control points
        size_t s = 0;
        while (s < n && !pts[first + s].on) ++s;
        const GlyphPoint& c0 = pts[first];
        const GlyphPoint begin = s < n ? pts[first + s] : GlyphPoint{(c0.x + pts[last].x) * 0.5f, (c0.y + pts[last].y) * 0.5f, true, false};
        out.move(begin.x, begin.y);
        const GlyphPoint* ctrl = nullptr;
        for (size_t k = s < n ? 1 : 0; k < n; ++k) {
            const GlyphPoint& p = pts[first + ((s < n ? s : 0) + k) % n];
            if (p.on && ctrl) out.quad(ctrl->x, ctrl->y, p.x, p.y);
            else if (p.on) out.line(p.x, p.y);
            else if (ctrl) out.quad(ctrl->x, ctrl->y, (ctrl->x + p.x) * 0.5f, (ctrl->y + p.y) * 0.5f);
            ctrl = p.on ? nullptr : &p;
        }
        if (ctrl) out.quad(ctrl->x, ctrl->y, begin.x, begin.y);
        first = last + 1;
    }
    return !out.polys.empty();
}

void FontFile::rasterize(uint32_t gid, float em_px, FontSynthesis synth, GlyphBitmap& out) const {
    out.width = out.height = out.bearing_x = out.bearing_y = 0;
    out.alpha.clear();
    out.advance = advance(gid, em_px);
    Outline o;
    if (!outline(gid, em_px, synth, o)) return;
    // A damaged font must not ask for more than this
    const int far = static_cast<int>(em_px * 8.0f) + 16;
    std::vector<Subpath> edge;
    if (synth.bold) {
        StrokeStyle pen;
        pen.width = em_px / 24.0f;
        // The left and the lower edge stay where they are
        for (Subpath& p : o.polys) for (auto& [x, y] : p.pts) x += pen.width * 0.5f, y -= pen.width * 0.5f;
        edge = stroke_outline(o.polys, pen, Affine{}, {-far, -far, far, far});
    }
    PixelRect box = path_bounds(o.polys);
    if (!edge.empty()) {
        const PixelRect e = path_bounds(edge);
        box = {std::min(box.x0, e.x0), std::min(box.y0, e.y0), std::max(box.x1, e.x1), std::max(box.y1, e.y1)};
    }
    box = box.intersect({-far, -far, far, far});
    if (box.empty()) return;
    out.width = box.x1 - box.x0;
    out.height = box.y1 - box.y0;
    out.bearing_x = box.x0;
    out.bearing_y = -box.y0;
    out.alpha.assign(static_cast<size_t>(out.width) * static_cast<size_t>(out.height), 0);
    const CoverageRow add = [&](int y, int x0, int x1, const uint8_t* cov) {
        uint8_t* row = out.alpha.data() + static_cast<size_t>(y - box.y0) * static_cast<size_t>(out.width);
        for (int x = x0; x < x1; ++x) {
            uint8_t& a = row[x - box.x0];
            a = static_cast<uint8_t>(a + (255 - a) * cov[x - x0] / 255);
        }
    };
    fill_path(o.polys, false, box, add);
    if (!edge.empty()) fill_path(edge, false, box, add);
}

} // namespace brwsr
