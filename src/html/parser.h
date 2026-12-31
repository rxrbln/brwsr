// HTML5 tokenizer and tree builder
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "html/dom.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

std::string decode_html_entities(std::string_view input);
// With `scripting` the content of <noscript> is text
std::unique_ptr<Document> parse_html(std::string_view html, bool scripting = false);

// What the parser put into a document, by node id
struct ParsedNodes {
    std::vector<uint32_t> all;    // in the order of their insertion
    std::vector<uint32_t> top;    // those of them in a parent that was there before
    std::vector<uint32_t> longer; // text that was there and goes on
    bool moved = false;           // it also moved or removed some
};

// Reads a document up to the end of each script, as scripts must not see what comes after them (HTML 13.2.6.4.8),
// and up to the start of each custom element that is defined, which gets its class before its content
class DocumentParser {
public:
    DocumentParser(Document& doc, std::string html, bool scripting);
    ~DocumentParser();
    DocumentParser(const DocumentParser&) = delete;
    DocumentParser& operator=(const DocumentParser&) = delete;

    // Reads on. True if it stopped, with a script in the inserted_scripts of the document; false at the end, where the document is complete
    bool next();
    ParsedNodes take_added(); // since the last call

    // While a script of the markup runs, document.write() adds to the text behind it
    class ScriptRun {
    public:
        explicit ScriptRun(DocumentParser& p) : _p(p), _behind(p._behind) { p._behind = p._text.size() - p._pos; }
        ~ScriptRun() { _p._behind = _behind; }
        ScriptRun(const ScriptRun&) = delete;
        ScriptRun& operator=(const ScriptRun&) = delete;
    private:
        DocumentParser& _p;
        size_t _behind;
    };
    bool takes_text() const { return _behind != kNowhere || _open; }
    void write(std::string_view text);
    // Reads what was written so far, without what is not complete yet. True if it stopped, as next()
    bool next_written();
    // document.open(): all of the text comes from document.write(), until close()
    void open() { _open = _opened = true; }
    void close() { _open = false; }
    bool opened() const { return _opened; }
    bool in_script() const { return _behind != kNowhere; }
    bool done() const { return _done; }

private:
    static constexpr size_t kNowhere = static_cast<size_t>(-1);
    bool read(size_t end);
    size_t place() const { return _text.size() - (in_script() ? _behind : 0); }

    struct State;
    std::unique_ptr<State> _state;
    std::string _text;
    size_t _pos = 0;
    size_t _behind = kNowhere; // how much of the text comes after the place for document.write()
    bool _done = false;
    bool _open = false, _opened = false;
};

// Replaces the content of `container` by what `html` is inside of `context`, by default the container itself
void parse_html_fragment(Document& doc, Node* container, std::string_view html, const Node* context = nullptr, bool scripting = false);
// Elements nest as written. Names are in lower case here, too
// With `dom` for scripts: an element without a namespace has none, otherwise it gets that of its place
void parse_xml(Document& doc, Node* container, std::string_view xml, bool dom = false);
// Length of the text before the first '<'; `special` tells whether it holds a '&'
// or CR. `wide` selects the SIMD scan of the tokenizer, where there is one, for tests.
size_t scan_text_run(std::string_view text, bool wide, bool& special);

} // namespace brwsr
