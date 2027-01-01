// Where text may be split: characters as users see them, words and lines, by UAX 29 and UAX 14
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/segment.h"
#include "core/segment_tables.h"
#include "core/str.h"

#include <algorithm>
#include <iterator>

namespace brwsr {

using namespace segment_tables;

namespace {

const Properties& properties(uint32_t c) {
    const auto* r = std::upper_bound(std::begin(kRanges), std::end(kRanges), c << 8 | 0xFFu);
    return kProperties[r[-1] & 0xFFu];
}

// Characters of UTF-8 with their properties
struct Reader {
    std::string_view s;
    size_t at = 0, end = 0; // of the character read last
    uint32_t c = 0;
    const Properties* p = nullptr;

    Reader(std::string_view text, size_t from) : s(text), at(from), end(from) {}
    bool next() {
        if (end >= s.size()) return false;
        at = end;
        const auto b = static_cast<uint8_t>(s[at]);
        const size_t n = b < 0xC0 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
        c = n == 1 ? b : b & (0x7Fu >> n);
        for (++end; end < s.size() && end < at + n && is_tail(s[end]); ++end) c = c << 6 | (static_cast<uint8_t>(s[end]) & 0x3Fu);
        p = &properties(c < 0x110000 ? c : 0xFFFD);
        return true;
    }
    static bool is_tail(char x) { return (static_cast<uint8_t>(x) & 0xC0u) == 0x80; }
};

size_t character_before(std::string_view s, size_t pos) {
    if (pos) --pos;
    while (pos && Reader::is_tail(s[pos])) --pos;
    return pos;
}

template <class T, class... U> bool any(T v, U... of) { return ((v == of) || ...); }

// What GB9c, GB11 and GB12 need to know of the cluster so far
struct Cluster {
    const Properties* last = nullptr;
    enum : uint8_t { No, Pictograph, Joined } emoji = No;
    bool linked = false; // the last one that is no conjunct extender was a linker
    bool odd_indicator = false;

    // Takes the next character; true if a cluster ends before it
    bool add(const Properties& p) {
        const bool cut = last && ends_before(p);
        if (cut) *this = {};
        emoji = p.flags & kPictographic ? Pictograph : emoji == Pictograph && p.grapheme == Grapheme::EX ? Pictograph : emoji == Pictograph && p.grapheme == Grapheme::ZWJ ? Joined : No;
        linked = p.conjunct == Conjunct::Linker || (linked && p.conjunct == Conjunct::Extend);
        odd_indicator = p.grapheme == Grapheme::RI && !odd_indicator;
        last = &p;
        return cut;
    }
    bool ends_before(const Properties& p) const {
        using enum Grapheme;
        const Grapheme a = last->grapheme, b = p.grapheme;
        if (a == CR && b == LF) return false;
        if (any(a, CN, CR, LF) || any(b, CN, CR, LF)) return true;
        if (a == L && any(b, L, V, LV, LVT)) return false;
        if (any(a, LV, V) && any(b, V, T)) return false;
        if (any(a, LVT, T) && b == T) return false;
        if (any(b, EX, ZWJ, SM) || a == PP) return false;
        if (linked && p.conjunct == Conjunct::Consonant) return false;
        if (emoji == Joined && p.flags & kPictographic) return false;
        return !(odd_indicator && b == RI);
    }
};

// Whether a cluster ends between two characters whatever is around them
bool certain_end(const Properties& a, const Properties& b) {
    using enum Grapheme;
    return a.conjunct != Conjunct::Linker && any(a.grapheme, XX, CN, LF) && any(b.grapheme, XX, CN, CR);
}

} // namespace

size_t next_grapheme(std::string_view text, size_t pos) {
    if (pos + 1 < text.size() && static_cast<uint8_t>(text[pos]) < 0x80 && static_cast<uint8_t>(text[pos + 1]) < 0x80 && text[pos] != '\r') return pos + 1;
    Reader r(text, std::min(pos, text.size()));
    for (Cluster cluster; r.next();)
        if (cluster.add(*r.p)) return r.at;
    return text.size();
}

size_t previous_grapheme(std::string_view text, size_t pos) {
    pos = std::min(pos, text.size());
    size_t from = character_before(text, pos);
    for (const Properties* after = nullptr; from; from = character_before(text, from)) {
        Reader r(text, from);
        r.next();
        if (after && certain_end(*r.p, *after)) {
            from = r.end;
            break;
        }
        after = r.p;
    }
    size_t begin = from;
    for (size_t next; (next = next_grapheme(text.substr(0, pos), begin)) < pos;) begin = next;
    return begin;
}

std::string_view cut_text(std::string_view text, size_t bytes) {
    if (text.size() <= bytes) return text;
    size_t end = 0;
    for (size_t next; (next = next_grapheme(text, end)) <= bytes;) end = next;
    return text.substr(0, end);
}

WordSpan word_at(std::string_view text, size_t pos) {
    using enum Word;
    WordSpan word{0, 0, false};
    const Properties* last = nullptr; // without the marks that belong to a character
    Word before = XX;                 // the one ahead of last
    bool joined = false, odd_indicator = false;
    const auto skipped = [](Word w) { return any(w, Extend, FO, ZWJ); };
    const auto letter = [](Word w) { return any(w, LE, HL); };
    Reader r(text, 0);
    while (r.next()) {
        const Word b = r.p->word, a = last ? last->word : XX;
        const auto after = [&] { // the next one that counts
            Reader ahead = r;
            while (ahead.next())
                if (!skipped(ahead.p->word)) return ahead.p->word;
            return XX;
        };
        bool end = false;
        if (!last) end = false;
        else if (a == CR && b == LF && r.at && text[r.at - 1] == '\r') end = false;
        else if (any(a, NL, CR, LF) || any(b, NL, CR, LF)) end = true;
        else if (joined && r.p->flags & kPictographic) end = false;
        else if (a == WSegSpace && b == WSegSpace && r.at && !skipped(properties(static_cast<uint8_t>(text[r.at - 1])).word)) {
            Reader prior(text, character_before(text, r.at));
            prior.next();
            end = prior.p->word != WSegSpace;
        } else if (skipped(b)) end = false;
        else if (letter(a) && letter(b)) end = false;
        else if (letter(a) && any(b, ML, MB, SQ) && letter(after())) end = false;
        else if (letter(before) && any(a, ML, MB, SQ) && letter(b)) end = false;
        else if (a == HL && b == SQ) end = false;
        else if (a == HL && b == DQ && after() == HL) end = false;
        else if (before == HL && a == DQ && b == HL) end = false;
        else if ((a == NU || letter(a)) && (b == NU || letter(b))) end = false;
        else if (before == NU && any(a, MN, MB, SQ) && b == NU) end = false;
        else if (a == NU && any(b, MN, MB, SQ) && after() == NU) end = false;
        else if (a == KA && b == KA) end = false;
        else if ((letter(a) || any(a, NU, KA, EX)) && b == EX) end = false;
        else if (a == EX && (letter(b) || any(b, NU, KA))) end = false;
        else end = !(odd_indicator && b == RI);
        if (end) {
            if (pos < r.at) break;
            word = {r.at, r.at, false};
            before = XX, last = nullptr, odd_indicator = false;
        }
        joined = b == ZWJ;
        word.to = r.end;
        word.letters |= letter(b) || any(b, NU, KA) || any(r.p->line, Line::ID, Line::SA, Line::CJ, Line::H2, Line::H3);
        if (skipped(b) && last && !any(last->word, CR, LF, NL)) continue;
        odd_indicator = b == RI && !odd_indicator;
        before = last ? last->word : XX;
        last = r.p;
    }
    return word;
}

namespace {

struct Unit { // one character with the marks behind it
    size_t at;
    Line line;
    uint8_t flags;
    bool dotted; // U+25CC
    bool joined; // the last mark is a ZWJ
};

Line resolved(const Properties& p) {
    using enum Line;
    switch (p.line) {
    case AI: case SG: case XX: return AL;
    case SA: return p.flags & kMark ? CM : AL;
    case CJ: return NS;
    default: return p.line;
    }
}

} // namespace

void line_breaks(std::string_view text, std::vector<LineBreak>& out) {
    using enum Line;
    std::vector<Unit> u;
    u.reserve(text.size());
    for (Reader r(text, 0); r.next();) {
        Line line = resolved(*r.p);
        if (any(line, CM, ZWJ)) {
            if (!u.empty() && !any(u.back().line, BK, CR, LF, NL, SP, ZW)) {
                u.back().joined = line == ZWJ;
                continue;
            }
            u.push_back({r.at, AL, 0, false, line == ZWJ});
            continue;
        }
        u.push_back({r.at, line, r.p->flags, r.c == 0x25CC, false});
    }
    const size_t n = u.size();
    const auto at = [&](size_t i) { return i < n ? u[i].line : XX; }; // XX: the start or end of the text
    const auto letter = [](Line l) { return any(l, AL, HL); };
    const auto hangul = [](Line l) { return any(l, JL, JV, JT, H2, H3); };
    const auto hard = [](Line l) { return any(l, BK, CR, LF, NL); };
    const auto east = [&](size_t i) { return i < n && u[i].flags & kEastAsian; };
    const auto aksara = [&](size_t i) { return i < n && (any(u[i].line, AK, AS) || u[i].dotted); };

    // What is known of the text before the place: the last one that is no space, and the number that ends there
    size_t word = n;
    bool number = false, closed = false, quote_opens = false;
    size_t indicators = 0;
    for (size_t i = 0; i < n; ++i) {
        // Takes u[i] in; the place in question is behind it
        const Line a = u[i].line, before = i ? u[i - 1].line : XX;
        if (a != SP) {
            word = i;
            quote_opens = a == QU && u[i].flags & kInitialQuote && (!i || hard(before) || any(before, OP, QU, GL, SP, ZW));
        }
        const bool parts = number && any(a, SY, IS);
        closed = number && any(a, CL, CP);
        number = a == NU || parts;
        indicators = a == RI ? indicators + 1 : 0;
        if (i + 1 == n) break;

        const Line b = u[i + 1].line, w = word < n ? u[word].line : XX;
        const uint8_t fa = u[i].flags, fb = u[i + 1].flags;
        const bool spaces = a == SP;
        const auto end = [&](bool must) { out.push_back({u[i + 1].at, must}); };
        if (hard(a)) { if (!(a == CR && b == LF)) end(true); continue; }                                   // LB4, LB5
        if (hard(b) || any(b, SP, ZW)) continue;                                                           // LB6, LB7
        if (w == ZW) { end(false); continue; }                                                             // LB8
        if (u[i].joined || a == WJ || b == WJ || a == GL) continue;                                        // LB8a, LB11, LB12
        if (b == GL && !any(a, SP, HY, HH)) continue;                                                  // LB12a
        if (any(b, CL, CP, EX, SY)) continue;                                                              // LB13
        if (w == OP || quote_opens) continue;                                                              // LB14, LB15a
        if (b == QU && fb & kFinalQuote && (i + 2 == n || hard(at(i + 2)) || any(at(i + 2), SP, GL, WJ, CL, QU, CP, EX, IS, SY, ZW))) continue; // LB15b
        if (spaces && b == IS && at(i + 2) == NU) { end(false); continue; }                                // LB15c
        if (b == IS) continue;                                                                             // LB15d
        if (any(w, CL, CP) && b == NS) continue;                                                           // LB16
        if (w == B2 && b == B2) continue;                                                                  // LB17
        if (spaces) { end(false); continue; }                                                              // LB18
        if (b == QU && (!(fb & kInitialQuote) || !east(i) || i + 2 == n || !east(i + 2))) continue;        // LB19, LB19a
        if (a == QU && (!(fa & kFinalQuote) || !east(i + 1) || !i || !east(i - 1))) continue;
        if (a == CB || b == CB) { end(false); continue; }                                                  // LB20
        if (any(a, HY, HH) && letter(b) && (!i || hard(before) || any(before, SP, ZW, CB, GL))) continue;  // LB20a
        if (any(b, BA, HH, HY, NS) || a == BB) continue;                                                   // LB21
        if (before == HL && any(a, HY, HH) && b != HL) continue;                                           // LB21a
        if (a == SY && b == HL) continue;                                                                  // LB21b
        if (b == IN) continue;                                                                             // LB22
        if ((letter(a) && b == NU) || (a == NU && letter(b))) continue;                                    // LB23
        if ((a == PR && any(b, ID, EB, EM)) || (any(a, ID, EB, EM) && b == PO)) continue;                  // LB23a
        if ((any(a, PR, PO) && letter(b)) || (letter(a) && any(b, PR, PO))) continue;                      // LB24
        if ((closed || number) && any(b, PO, PR)) continue;                                                // LB25
        if (any(a, PO, PR) && b == OP && (at(i + 2) == NU || (at(i + 2) == IS && at(i + 3) == NU))) continue;
        if (b == NU && (any(a, PO, PR, HY, IS) || number)) continue;
        if (a == JL && any(b, JL, JV, H2, H3)) continue;                                                   // LB26
        if ((any(a, JV, H2) && any(b, JV, JT)) || (any(a, JT, H3) && b == JT)) continue;
        if ((hangul(a) && b == PO) || (a == PR && hangul(b))) continue;                                    // LB27
        if (letter(a) && letter(b)) continue;                                                              // LB28
        if (a == AP && aksara(i + 1)) continue;                                                            // LB28a
        if (aksara(i) && any(b, VF, VI)) continue;
        if (a == VI && i && aksara(i - 1) && (b == AK || u[i + 1].dotted)) continue;
        if (aksara(i) && aksara(i + 1) && at(i + 2) == VF) continue;
        if (a == IS && letter(b)) continue;                                                                // LB29
        if ((letter(a) || a == NU) && b == OP && !(fb & kEastAsian)) continue;                             // LB30
        if (a == CP && !(fa & kEastAsian) && (letter(b) || b == NU)) continue;
        if (a == RI && b == RI && indicators % 2) continue;                                                // LB30a
        if (b == EM && (a == EB || (fa & kPictographic && fa & kUnassigned))) continue;                    // LB30b
        end(false);                                                                                        // LB31
    }
}

bool is_ideographic(uint32_t c) { return c < 0x110000 && properties(c).line == Line::ID; }

} // namespace brwsr
