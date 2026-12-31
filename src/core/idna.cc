// International host names: UTS 46 mapping, normalisation form C, Punycode (RFC 3492), rules for bidi and joiners
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/idna.h"
#include "core/str.h"

#include "common/decompress.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#ifdef __rivr__
static const char brwsr_idna_begin[] = {
#embed "idna.dat"
};
static constexpr auto brwsr_idna_end = brwsr_idna_begin + sizeof(brwsr_idna_begin);
#else
__asm__(
#ifdef _WIN32
    ".section .rdata,\"dr\"\n"
#else
    ".pushsection .rodata\n"
#endif
    ".globl brwsr_idna_begin\n"
    ".globl brwsr_idna_end\n"
    "brwsr_idna_begin:\n"
    ".incbin \"src/core/idna.dat\"\n"
    "brwsr_idna_end:\n"
    ".byte 0\n"
#ifdef _WIN32
    ".text\n");
#else
    ".popsection\n");
#endif

extern "C" const char brwsr_idna_begin[];
extern "C" const char brwsr_idna_end[];
#endif

namespace brwsr {

namespace {

constexpr size_t kUnpackedSize = 62659; // as scripts/make-idna.py says

// The order of scripts/make-idna.py
enum Status : uint8_t { Valid, Ignored, Disallowed, Mapped };
enum Bidi : uint8_t { L, R, AL, EN, ES, CS, ET, AN, ON, BN, NSM };
enum Join : uint8_t { NoJoin, LeftJoin, RightJoin, DualJoin, Transparent };
enum Script : uint8_t { Common, Inherited, Latin, Cyrillic, Greek, Han, Hiragana, Katakana, Hangul, Bopomofo };

struct Properties {
    uint32_t word;
    Status status() const { return static_cast<Status>(word & 3); }
    uint32_t combining() const { return word >> 2 & 0xFF; }
    uint32_t bidi() const { return word >> 10 & 0xF; }
    uint32_t join() const { return word >> 14 & 7; }
    bool mark() const { return word >> 17 & 1; }
    uint32_t script() const { return word >> 18; }
};

using Text = std::vector<uint32_t>;

constexpr uint32_t kHangul = 0xAC00, kLeads = 0x1100, kVowels = 0x1161, kTails = 0x11A7;
constexpr uint32_t kHangulCount = 11172, kLeadCount = 19, kVowelCount = 21, kTailCount = 28;

struct Tables {
    struct Range { uint32_t from, word; };
    struct Mapping { uint32_t c, at, count; };
    struct Pair { uint32_t c, first, second; };
    std::vector<Range> ranges;
    std::vector<Mapping> mappings;
    Text mapped;
    std::vector<Pair> decomposed, composed; // sorted by c, and by first and second

    Tables() {
        std::vector<uint8_t> data(kUnpackedSize);
        size_t size = 0;
        const auto* packed = reinterpret_cast<const uint8_t*>(brwsr_idna_begin);
        if (!usr::inflate_zlib(packed, static_cast<size_t>(brwsr_idna_end - brwsr_idna_begin), data.data(), data.size(), &size)) size = 0;
        const uint8_t *p = data.data(), *end = p + size;
        const auto get = [&] {
            uint32_t v = 0;
            for (int shift = 0; p < end; shift += 7) {
                v |= (*p & 0x7Fu) << shift;
                if (!(*p++ & 0x80u)) break;
            }
            return v;
        };
        ranges.resize(get());
        uint32_t c = 0;
        for (Range& r : ranges) r.from = c += get(), r.word = get();
        mappings.resize(get());
        c = 0;
        for (Mapping& m : mappings) {
            m = {c += get(), static_cast<uint32_t>(mapped.size()), get()};
            const uint32_t v = get();
            mapped.push_back(v & 1 ? c - (v >> 1) : c + (v >> 1));
            for (uint32_t i = 1; i < m.count; ++i) mapped.push_back(get());
        }
        decomposed.resize(get());
        c = 0;
        for (Pair& d : decomposed) {
            const uint32_t from = c += get(), first = get();
            d = {from, first >> 1, get()};
            if (d.second && !(first & 1)) composed.push_back(d);
        }
        std::sort(composed.begin(), composed.end(), [](const Pair& a, const Pair& b) { return a.first != b.first ? a.first < b.first : a.second < b.second; });
    }

    Properties of(uint32_t cp) const {
        const auto r = std::upper_bound(ranges.begin(), ranges.end(), cp, [](uint32_t v, const Range& e) { return v < e.from; });
        return {r == ranges.begin() ? static_cast<uint32_t>(Disallowed) : (r - 1)->word};
    }
    void decompose(uint32_t cp, Text& out) const {
        if (cp - kHangul < kHangulCount) {
            const uint32_t i = cp - kHangul;
            out.push_back(kLeads + i / (kVowelCount * kTailCount));
            out.push_back(kVowels + i / kTailCount % kVowelCount);
            if (i % kTailCount) out.push_back(kTails + i % kTailCount);
            return;
        }
        const auto d = std::lower_bound(decomposed.begin(), decomposed.end(), cp, [](const Pair& e, uint32_t v) { return e.c < v; });
        if (cp < 0xC0 || d == decomposed.end() || d->c != cp) return out.push_back(cp);
        decompose(d->first, out);
        if (d->second) decompose(d->second, out);
    }
    uint32_t compose(uint32_t a, uint32_t b) const { // 0 = they stay two
        if (a - kLeads < kLeadCount && b - kVowels < kVowelCount) return kHangul + ((a - kLeads) * kVowelCount + b - kVowels) * kTailCount;
        if (a - kHangul < kHangulCount && (a - kHangul) % kTailCount == 0 && b > kTails && b < kTails + kTailCount) return a + b - kTails;
        const auto e = std::lower_bound(composed.begin(), composed.end(), std::pair(a, b), [](const Pair& x, const auto& v) {
            return x.first != v.first ? x.first < v.first : x.second < v.second;
        });
        return e != composed.end() && e->first == a && e->second == b ? e->c : 0;
    }
};

const Tables& tables() {
    static const Tables* const all = new Tables;
    return *all;
}

Text normalized(const Text& text) { // form C
    const Tables& t = tables();
    Text out;
    out.reserve(text.size());
    for (const uint32_t c : text) t.decompose(c, out);
    std::vector<uint32_t> order(out.size());
    for (size_t i = 0; i < out.size(); ++i) {
        const uint32_t c = out[i], cc = order[i] = t.of(c).combining();
        size_t to = i;
        if (cc) while (to && order[to - 1] > cc) out[to] = out[to - 1], order[to] = order[to - 1], --to;
        out[to] = c, order[to] = cc;
    }
    size_t starter = out.size(), n = 0;
    uint32_t last = 0; // the class of what stands before, if anything stands behind the starter
    for (size_t i = 0; i < out.size(); ++i) {
        const uint32_t c = out[i], cc = order[i];
        if (starter < n && (n == starter + 1 || (last && last < cc))) {
            if (const uint32_t both = t.compose(out[starter], c)) {
                out[starter] = both;
                continue;
            }
        }
        if (!cc) starter = n;
        last = cc;
        out[n++] = c;
    }
    out.resize(n);
    return out;
}

uint64_t adapted_bias(uint64_t delta, uint64_t count, bool first) {
    delta = first ? delta / 700 : delta / 2;
    delta += delta / count;
    uint64_t k = 0;
    for (; delta > 455; k += 36) delta /= 35;
    return k + 36 * delta / (delta + 38);
}

uint64_t threshold(uint64_t k, uint64_t bias) { return k <= bias ? 1 : std::min<uint64_t>(k - bias, 26); }

void to_punycode(const Text& label, std::string& out) {
    const size_t start = out.size();
    for (const uint32_t c : label)
        if (c < 0x80) out.push_back(static_cast<char>(c));
    const size_t basic = out.size() - start;
    if (basic) out.push_back('-');
    uint64_t n = 128, delta = 0, bias = 72;
    for (size_t done = basic; done < label.size(); ++delta, ++n) {
        uint64_t next = UINT32_MAX;
        for (const uint32_t c : label)
            if (c >= n) next = std::min<uint64_t>(next, c);
        delta += (next - n) * (done + 1);
        n = next;
        for (const uint32_t c : label) {
            if (c < n) ++delta;
            if (c != n) continue;
            uint64_t q = delta;
            for (uint64_t k = 36;; k += 36) {
                const uint64_t t = threshold(k, bias), digit = q < t ? q : t + (q - t) % (36 - t);
                out.push_back(static_cast<char>(digit < 26 ? 'a' + digit : '0' + (digit - 26)));
                if (q < t) break;
                q = (q - t) / (36 - t);
            }
            bias = adapted_bias(delta, done + 1, done == basic);
            delta = 0;
            ++done;
        }
    }
}

bool from_punycode(const Text& in, size_t from, Text& out) {
    size_t p = in.size();
    while (p > from && in[p - 1] != '-') --p;
    out.clear();
    if (p > from) out.assign(in.begin() + static_cast<std::ptrdiff_t>(from), in.begin() + static_cast<std::ptrdiff_t>(p) - 1);
    else p = from;
    uint64_t n = 128, i = 0, bias = 72;
    while (p < in.size()) {
        const uint64_t before = i;
        uint64_t weight = 1;
        for (uint64_t k = 36;; k += 36) {
            if (p == in.size()) return false;
            const uint32_t c = in[p++];
            const uint64_t digit = c >= 'a' && c <= 'z' ? c - 'a' : c >= '0' && c <= '9' ? c - '0' + 26 : 36;
            if (digit > 35) return false;
            i += digit * weight;
            if (i > UINT32_MAX) return false;
            const uint64_t t = threshold(k, bias);
            if (digit < t) break;
            weight *= 36 - t;
            if (weight > UINT32_MAX) return false;
        }
        const uint64_t count = out.size() + 1;
        bias = adapted_bias(i - before, count, before == 0);
        n += i / count;
        i %= count;
        if (n > 0x10FFFF || (n >= 0xD800 && n < 0xE000)) return false;
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(i++), static_cast<uint32_t>(n));
    }
    return true;
}

// RFC 5892, appendix A: the joiners are for where they change how letters look
bool joiner_fits(const Text& label, size_t at) {
    const Tables& t = tables();
    if (at && t.of(label[at - 1]).combining() == 9) return true; // virama
    if (label[at] == 0x200D) return false;
    size_t l = at, r = at + 1;
    while (l && t.of(label[l - 1]).join() == Transparent) --l;
    while (r < label.size() && t.of(label[r]).join() == Transparent) ++r;
    if (!l || r == label.size()) return false;
    const uint32_t left = t.of(label[l - 1]).join(), right = t.of(label[r]).join();
    return (left == LeftJoin || left == DualJoin) && (right == RightJoin || right == DualJoin);
}

bool is_valid_label(const Text& label) {
    const Tables& t = tables();
    if (label.empty()) return true;
    if (label.size() >= 4 && label[0] == 'x' && label[1] == 'n' && label[2] == '-' && label[3] == '-') return false;
    if (t.of(label[0]).mark()) return false;
    for (size_t i = 0; i < label.size(); ++i) {
        const uint32_t c = label[i];
        if (c == '.' || t.of(c).status() != Valid) return false;
        if ((c == 0x200C || c == 0x200D) && !joiner_fits(label, i)) return false;
    }
    return true;
}

bool goes_right_to_left(const Text& label) {
    return std::any_of(label.begin(), label.end(), [](uint32_t c) {
        const uint32_t b = tables().of(c).bidi();
        return b == R || b == AL || b == AN;
    });
}

// RFC 5893, section 2, for the labels of a name that has one from right to left
bool obeys_bidi_rule(const Text& label) {
    if (label.empty()) return true;
    const Tables& t = tables();
    const auto one_of = [](uint32_t b, uint32_t set) { return (set >> b & 1) != 0; };
    const uint32_t first = t.of(label[0]).bidi();
    if (!one_of(first, 1u << L | 1u << R | 1u << AL)) return false;
    const uint32_t either = 1u << EN | 1u << ES | 1u << CS | 1u << ET | 1u << ON | 1u << BN | 1u << NSM;
    const uint32_t allowed = first == L ? either | 1u << L : either | 1u << R | 1u << AL | 1u << AN;
    uint32_t seen = 0, last = first;
    for (const uint32_t c : label) {
        const uint32_t b = t.of(c).bidi();
        if (!one_of(b, allowed)) return false;
        seen |= 1u << b;
        if (b != NSM) last = b;
    }
    if (first == L) return one_of(last, 1u << L | 1u << EN);
    return one_of(last, 1u << R | 1u << AL | 1u << EN | 1u << AN) && !(one_of(EN, seen) && one_of(AN, seen));
}

bool has_only_ascii(const Text& label) {
    return std::all_of(label.begin(), label.end(), [](uint32_t c) { return c < 0x80; });
}

// Labels as people read them; false if the name is not valid
bool labels_of(std::string_view host, std::vector<Text>& labels) {
    const Tables& t = tables();
    Text text;
    for (const char *p = host.data(), *end = p + host.size(); p < end;) {
        const uint32_t c = utf8::take(p, end);
        if (c == utf8::kInvalid) return false;
        const Status status = t.of(c).status();
        if (status == Disallowed) return false;
        if (status == Valid) text.push_back(c);
        if (status != Mapped) continue;
        const auto m = std::lower_bound(t.mappings.begin(), t.mappings.end(), c, [](const Tables::Mapping& e, uint32_t v) { return e.c < v; });
        for (uint32_t i = 0; i < m->count; ++i) text.push_back(t.mapped[m->at + i]);
    }
    text = normalized(text);
    labels.emplace_back();
    for (const uint32_t c : text) {
        if (c == '.') labels.emplace_back();
        else labels.back().push_back(c);
    }
    bool right_to_left = false;
    for (Text& label : labels) {
        if (label.size() >= 4 && label[0] == 'x' && label[1] == 'n' && label[2] == '-' && label[3] == '-') {
            Text decoded;
            if (!from_punycode(label, 4, decoded) || decoded.empty() || normalized(decoded) != decoded) return false;
            if (has_only_ascii(decoded)) return false;
            label = std::move(decoded);
        }
        if (!is_valid_label(label)) return false;
        right_to_left |= goes_right_to_left(label);
    }
    return !right_to_left || std::all_of(labels.begin(), labels.end(), obeys_bidi_rule);
}

bool is_ascii(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return !(static_cast<uint8_t>(c) & 0x80); });
}

// Small letters of other scripts that look like Latin ones
bool looks_latin(uint32_t c) {
    static constexpr char32_t kSame[] = U"\u0430\u0435\u043E\u0440\u0441\u0443\u0445\u0455\u0456\u0458\u04BB\u04BD\u04CF\u0501\u051B\u051D\u0475\u0461\u0432\u043A\u043C\u043D\u0442\u0433\u043F\u044C\u044A\u0437"
                                        U"\u03B1\u03BD\u03BF\u03C1\u03C5\u03B9\u03BA\u03C4\u03C7\u03B3\u03C9\u03F2\u03F3";
    return c < 0x80 || std::find(std::begin(kSame), std::end(kSame) - 1, static_cast<char32_t>(c)) != std::end(kSame) - 1;
}

// One script, or those that are written together, and not a word that only looks like a Latin one
bool is_clear(const Text& label) {
    uint32_t east = 0, other = Common; // bits of Latin and Han to Bopomofo; the only one of the others
    bool latin_look = true;
    for (const uint32_t c : label) {
        const Properties p = tables().of(c);
        const uint32_t script = p.script();
        if (c == 0x200C || c == 0x200D || c == 0x0307 || c == 0x0338 || c == 0x2027 || c == 0x30FB || c == 0x00B7) return false;
        if (script == Common || script == Inherited) {
            if (c >= 0x80 && !p.mark() && c != 0x30FC) return false; // signs and look-alikes of ASCII
            continue;
        }
        latin_look &= looks_latin(c);
        if (script == Latin || (script >= Han && script <= Bopomofo)) east |= 1u << script;
        else if (other == Common || other == script) other = script;
        else return false;
    }
    if (other != Common) return !east && !latin_look;
    const auto only = [&](uint32_t with) { return !(east & ~(1u << Latin | 1u << Han | with)); };
    return only(1u << Hiragana | 1u << Katakana) || only(1u << Hangul) || only(1u << Bopomofo);
}

void append(std::string& out, const Text& label) {
    for (const uint32_t c : label) append_utf8(out, c);
}

} // namespace

std::string host_to_ascii(std::string_view host) {
    std::string out;
    if (is_ascii(host)) out = ascii_lower(host);
    if (!is_ascii(host) || out.starts_with("xn--") || out.find(".xn--") != std::string::npos) {
        std::vector<Text> labels;
        if (!labels_of(host, labels)) return {};
        out.clear();
        for (const Text& label : labels) {
            if (&label != &labels[0]) out.push_back('.');
            if (has_only_ascii(label)) append(out, label);
            else out += "xn--", to_punycode(label, out);
        }
    }
    const bool forbidden = std::any_of(out.begin(), out.end(), [](char c) {
        return static_cast<uint8_t>(c) <= 0x20 || c == 0x7F || std::string_view("#/:<>?@[\\]^|%").find(c) != std::string_view::npos;
    });
    return forbidden ? std::string() : out;
}

std::string host_for_display(std::string_view host) {
    if (host.find("xn--") == std::string_view::npos) return std::string(host);
    std::vector<Text> labels;
    if (!labels_of(host, labels)) return std::string(host);
    std::string out;
    for (const Text& label : labels) {
        if (&label != &labels[0]) out.push_back('.');
        if (has_only_ascii(label) || is_clear(label)) append(out, label);
        else out += "xn--", to_punycode(label, out);
    }
    return out;
}

} // namespace brwsr
