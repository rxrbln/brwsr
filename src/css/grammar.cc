// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Matches values with the grammars of their properties (CSS Values 4, chapter 2).

#include "css/grammar.h"

#include "core/str.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace brwsr {

namespace {

#include "css/grammars.inc"

constexpr double kNoLimit = std::numeric_limits<double>::infinity();
constexpr unsigned kMany = ~0u;

struct Node {
    enum class Kind : unsigned char { Word, Type, Ref, Function, Row, AllOf, AnyOf, OneOf };
    Kind kind = Kind::Word;
    std::string_view text;    // of a word or a function
    size_t index = 0;         // of a reference in kGrammars
    GrammarType type;
    std::vector<Node> parts;
    unsigned least = 1, most = 1;
    bool commas = false;      // between the repetitions
};

constexpr size_t kGrammarCount = std::size(kGrammars);

// kGrammarCount if there is none
size_t grammar_index(std::string_view name) {
    const auto it = std::lower_bound(std::begin(kGrammars), std::end(kGrammars), name, [](const Grammar& g, std::string_view n) { return g.name < n; });
    return it != std::end(kGrammars) && it->name == name ? static_cast<size_t>(it - std::begin(kGrammars)) : kGrammarCount;
}

// Reads a grammar. From weak to strong: | || && and one after the other
class Reader {
public:
    explicit Reader(std::string_view s) : _s(s) {}
    Node read() { return list(0); }

private:
    void space() { while (_at < _s.size() && _s[_at] == ' ') ++_at; }
    bool take(std::string_view what) {
        space();
        if (_s.substr(_at, what.size()) != what || (what == "|" && _s.substr(_at, 2) == "||")) return false;
        _at += what.size();
        return true;
    }
    bool at_end() {
        space();
        return _at >= _s.size() || _s[_at] == ']' || _s[_at] == ')' || _s[_at] == '|' || _s[_at] == '&';
    }

    Node list(unsigned level) {
        static constexpr std::pair<std::string_view, Node::Kind> kLevels[] = {{"|", Node::Kind::OneOf}, {"||", Node::Kind::AnyOf}, {"&&", Node::Kind::AllOf}};
        Node out;
        out.kind = level < 3 ? kLevels[level].second : Node::Kind::Row;
        if (level < 3) {
            do out.parts.push_back(list(level + 1)); while (take(kLevels[level].first));
        } else {
            while (!at_end()) out.parts.push_back(item());
        }
        if (out.parts.size() != 1) return out;
        Node only = std::move(out.parts[0]);
        return only;
    }

    Node item() {
        Node out;
        const size_t from = _at;
        if (_s[_at] == '[') {
            ++_at;
            out = list(0);
            take("]");
            if (out.least != 1 || out.most != 1) { // has repetitions of its own
                Node around;
                around.kind = Node::Kind::Row;
                around.parts.push_back(std::move(out));
                out = std::move(around);
            }
        } else if (_s[_at] == '<') {
            _at = std::min(_s.find('>', _at), _s.size() - 1) + 1;
            name(_s.substr(from + 1, _at - from - 2), out);
        } else if (_s[_at] == ',' || _s[_at] == '/') {
            out.text = _s.substr(_at++, 1);
        } else {
            while (_at < _s.size() && std::string_view(" []()|&,?*+#{").find(_s[_at]) == std::string_view::npos) ++_at;
            out.text = _s.substr(from, _at - from);
            if (_at < _s.size() && _s[_at] == '(') {
                ++_at;
                out.kind = Node::Kind::Function;
                out.parts.push_back(list(0));
                take(")");
            }
        }
        repeat(out);
        return out;
    }

    void repeat(Node& out) {
        for (; _at < _s.size(); ++_at) {
            const char c = _s[_at];
            if (c == '?') out.least = 0;
            else if (c == '*') { out.least = 0; out.most = kMany; }
            else if (c == '+') out.most = kMany;
            else if (c == '#') { out.most = kMany; out.commas = true; }
            else if (c == '{') {
                out.least = out.most = number();
                if (_s[_at] == ',') out.most = _s[_at + 1] == '}' ? (++_at, kMany) : number();
            } else return;
        }
    }
    unsigned number() {
        unsigned n = 0;
        while (++_at < _s.size() && is_ascii_digit(_s[_at])) n = n * 10 + static_cast<unsigned>(_s[_at] - '0');
        return n;
    }

    // "length", "integer 1", "number 0 1", or the name of a grammar
    static void name(std::string_view s, Node& out) {
        static constexpr std::pair<std::string_view, GrammarType::Name> kTypes[] = {
            {"length", GrammarType::Name::Length}, {"percentage", GrammarType::Name::Percentage}, {"lp", GrammarType::Name::LengthPercentage}, {"number", GrammarType::Name::Number},
            {"integer", GrammarType::Name::Integer}, {"angle", GrammarType::Name::Angle}, {"time", GrammarType::Name::Time}, {"flex", GrammarType::Name::Flex},
            {"resolution", GrammarType::Name::Resolution}, {"color", GrammarType::Name::Color}, {"url", GrammarType::Name::Url}, {"string", GrammarType::Name::String},
            {"ident", GrammarType::Name::Ident}, {"any", GrammarType::Name::Any}, {"line-name", GrammarType::Name::LineName},
            {"line-ident", GrammarType::Name::LineIdent}, {"line-number", GrammarType::Name::LineNumber}, {"dashed", GrammarType::Name::Dashed}, {"not-auto", GrammarType::Name::NotAuto}, {"anchored", GrammarType::Name::Anchored}, {"area", GrammarType::Name::Area}};
        const size_t space = s.find(' ');
        const auto type = std::find_if(std::begin(kTypes), std::end(kTypes), [&](const auto& t) { return t.first == s.substr(0, space); });
        if (type == std::end(kTypes)) {
            out.kind = Node::Kind::Ref;
            out.index = grammar_index(s);
            return;
        }
        out.kind = Node::Kind::Type;
        out.type = {type->second, -kNoLimit, kNoLimit};
        if (space == std::string_view::npos) return;
        double* limit = &out.type.least;
        *limit = 0.0;
        for (const char c : s.substr(space + 1)) {
            if (c == ' ') *(limit = &out.type.most) = 0.0;
            else *limit = *limit * 10.0 + (c - '0');
        }
    }

    std::string_view _s;
    size_t _at = 0;
};

std::atomic<const Node*> g_nodes[kGrammarCount]; // read at the first use, by any thread

const Node* grammar(size_t index) {
    if (index >= kGrammarCount) return nullptr;
    if (const Node* known = g_nodes[index].load(std::memory_order_acquire)) return known;
    auto made = std::make_unique<const Node>(Reader(kGrammars[index].syntax).read());
    const Node* expected = nullptr;
    return g_nodes[index].compare_exchange_strong(expected, made.get(), std::memory_order_acq_rel) ? made.release() : expected;
}

std::vector<std::string_view> tokens_of(std::string_view s) {
    std::vector<std::string_view> out;
    out.reserve(8);
    for (size_t i = 0; i < s.size();) {
        if (is_ascii_space(s[i])) { ++i; continue; }
        if (s.substr(i, 2) == "/*") {
            i = std::min(s.find("*/", i + 2), s.size() - 2) + 2;
            continue;
        }
        const size_t from = i;
        int depth = 0;
        char quote = 0;
        for (; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '\\') { ++i; continue; }
            if (quote) { if (c == quote) quote = 0; continue; }
            if (c == '"' || c == '\'') quote = c;
            else if (c == '(' || c == '[') ++depth;
            else if (c == ')' || c == ']') --depth;
            else if (depth <= 0 && (is_ascii_space(c) || c == ',' || c == '/')) break;
        }
        if (i == from) ++i; // a comma or slash
        i = std::min(i, s.size());
        out.push_back(s.substr(from, i - from));
    }
    return out;
}

// Positions behind a match, each once. Nearly always there is one at most
class Ends {
public:
    bool empty() const { return !_has; }
    void add(size_t at) {
        if (!_has) { _first = at; _has = true; return; }
        if (at != _first && std::find(_more.begin(), _more.end(), at) == _more.end()) _more.push_back(at);
    }
    template <typename F> void each(F&& f) const {
        if (!_has) return;
        f(_first);
        for (const size_t at : _more) f(at);
    }
    bool has(size_t at) const { return _has && (_first == at || std::find(_more.begin(), _more.end(), at) != _more.end()); }

private:
    size_t _first = 0;
    bool _has = false;
    std::vector<size_t> _more;
};

class Matcher {
public:
    Matcher(std::string_view s, GrammarTest test) : _tokens(tokens_of(s)), _test(test) {}
    bool all(const Node& n) const {
        Ends ends;
        run(n, 0, ends);
        return !_tokens.empty() && ends.has(_tokens.size());
    }

private:
    void run(const Node& n, size_t from, Ends& out) const {
        if (n.least == 1 && n.most == 1) return once(n, from, out);
        if (n.least == 0) out.add(from);
        Ends at;
        at.add(from);
        for (unsigned count = 1; count <= n.most && !at.empty(); ++count) {
            Ends next;
            at.each([&](size_t a) {
                if (count > 1 && n.commas) {
                    if (a >= _tokens.size() || _tokens[a] != ",") return;
                    ++a;
                }
                Ends behind;
                once(n, a, behind);
                behind.each([&](size_t b) { if (b > a) next.add(b); });
            });
            if (count >= n.least) next.each([&](size_t b) { out.add(b); });
            at = std::move(next);
        }
    }

    void once(const Node& n, size_t from, Ends& out) const {
        if (from >= _tokens.size() && (n.kind == Node::Kind::Word || n.kind == Node::Kind::Type || n.kind == Node::Kind::Function)) return;
        switch (n.kind) {
        case Node::Kind::Row: {
            Ends at;
            at.add(from);
            for (const Node& part : n.parts) {
                Ends next;
                at.each([&](size_t a) { run(part, a, next); });
                at = std::move(next);
            }
            at.each([&](size_t a) { out.add(a); });
            return;
        }
        case Node::Kind::OneOf:
            for (const Node& part : n.parts) run(part, from, out);
            return;
        case Node::Kind::AllOf:
        case Node::Kind::AnyOf: return in_any_order(n, 0, n.parts.size(), from, out);
        case Node::Kind::Ref:
            if (const Node* other = grammar(n.index)) run(*other, from, out);
            return;
        default: break;
        }
        const std::string_view token = _tokens[from];
        if (n.kind == Node::Kind::Word ? ascii_ieq(token, n.text) : n.kind == Node::Kind::Type ? _test(n.type, token) : function(n, token)) out.add(from + 1);
    }

    // `used`: a bit for each part; a grammar has few of them
    void in_any_order(const Node& n, uint64_t used, size_t left, size_t from, Ends& out) const {
        for (size_t i = 0; i < n.parts.size(); ++i) {
            if (used >> i & 1) continue;
            Ends behind;
            run(n.parts[i], from, behind);
            if (behind.empty()) continue;
            behind.each([&](size_t b) {
                if (left == 1 || n.kind == Node::Kind::AnyOf) out.add(b);
                if (left > 1) in_any_order(n, used | uint64_t{1} << i, left - 1, b, out);
            });
        }
    }

    bool function(const Node& n, std::string_view token) const {
        if (token.size() < n.text.size() + 2 || (token[0] | 0x20) != (n.text[0] | 0x20) || token[n.text.size()] != '(' || token.back() != ')' || !ascii_istarts_with(token, n.text)) return false;
        const Matcher inner(token.substr(n.text.size() + 1, token.size() - n.text.size() - 2), _test);
        Ends ends;
        inner.run(n.parts[0], 0, ends);
        return ends.has(inner._tokens.size());
    }

    std::vector<std::string_view> _tokens;
    GrammarTest _test;
};

} // namespace

GrammarMatch match_property(std::string_view prop, std::string_view value, GrammarTest test) {
    const Node* n = grammar(grammar_index(prop));
    if (!n) return GrammarMatch::None;
    return Matcher(value, test).all(*n) ? GrammarMatch::Yes : GrammarMatch::No;
}

std::string words_in_grammar_order(std::string_view prop, std::string_view value) {
    const size_t index = grammar_index(prop);
    if (index == kGrammarCount) return std::string(value);
    const std::string_view syntax = kGrammars[index].syntax;
    const auto place = [&](std::string_view word) { // not within a longer word
        size_t at = syntax.find(word);
        const auto in_word = [&](size_t i) { return i < syntax.size() && (is_ascii_alpha(syntax[i]) || syntax[i] == '-'); };
        while (at != std::string_view::npos && ((at && in_word(at - 1)) || in_word(at + word.size()))) at = syntax.find(word, at + 1);
        return at;
    };
    std::vector<std::pair<size_t, std::string_view>> words;
    for (size_t at = 0; (at = value.find_first_not_of(' ', at)) < value.size();) {
        const std::string_view word = value.substr(at, std::min(value.find(' ', at), value.size()) - at);
        words.emplace_back(place(word), word);
        at += word.size();
    }
    std::stable_sort(words.begin(), words.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string out;
    for (const auto& w : words) out.append(out.empty() ? "" : " ").append(w.second);
    return out;
}

} // namespace brwsr
