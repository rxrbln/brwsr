// The encodings of the web: labels, decoding to UTF-8 and encoding from it, by the Encoding Standard
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace brwsr {

enum class Encoding : uint8_t { // in the order of encoding_tables::kNames
    None, // of a label that nobody knows
    Utf8, Ibm866, Iso88592, Iso88593, Iso88594, Iso88595, Iso88596, Iso88597, Iso88598, Iso88598I, Iso885910, Iso885913, Iso885914, Iso885915,
    Iso885916, Koi8R, Koi8U, Macintosh, Windows874, Windows1250, Windows1251, Windows1252, Windows1253, Windows1254, Windows1255, Windows1256,
    Windows1257, Windows1258, XMacCyrillic, Gbk, Gb18030, Big5, EucJp, Iso2022Jp, ShiftJis, EucKr, Replacement, Utf16be, Utf16le, XUserDefined,
};

Encoding encoding_of_label(std::string_view label);
std::string_view encoding_name(Encoding encoding);
// The one for forms and addresses of a document that has `encoding`
Encoding output_encoding(Encoding encoding);

// The bytes at the start that are valid UTF-8 and end with a character
size_t valid_utf8_prefix(std::string_view bytes);
inline bool is_valid_utf8(std::string_view bytes) { return valid_utf8_prefix(bytes) == bytes.size(); }

// Makes UTF-8 of bytes that come in pieces. A byte order mark is a character like others here.
class StreamDecoder {
public:
    explicit StreamDecoder(Encoding encoding, bool fatal = false) : _encoding(encoding), _fatal(fatal) {}
    // Appends to `out`, U+FFFD for what is not valid. False if it is fatal; the decoder is of no use then.
    bool decode(std::string_view bytes, std::string& out, bool last);
    Encoding encoding() const { return _encoding; }
    // What lies between two pieces as a number, with a mark of the caller; 0 at the start. restore() returns the mark
    double save(bool mark) const;
    bool restore(double saved);

private:
    friend struct DecoderSteps;
    enum class Jis : uint8_t { Ascii, Roman, Katakana, Lead, Trail, EscapeStart, Escape };

    Encoding _encoding;
    bool _fatal;
    bool _failed = false;
    bool _flag = false;     // jis0212 of EUC-JP, output of ISO-2022-JP, error sent of replacement
    uint8_t _held[3] = {};  // bytes of a character that is not complete
    uint8_t _count = 0;
    Jis _state = Jis::Ascii, _output_state = Jis::Ascii;
    uint32_t _surrogate = 0; // the first half in UTF-16
};

// The encoding that a byte order mark at the start names, and how long it is
Encoding byte_order_mark(std::string_view bytes, size_t& length);
// "Decode" of the standard: a byte order mark wins over `encoding`, and is no part of the text
std::string decode_text(std::string_view bytes, Encoding encoding, Encoding* used = nullptr);
// The same without a copy for what is UTF-8 already; the view is of `bytes` or of `storage`
std::string_view decode_view(std::string_view bytes, Encoding encoding, std::string& storage, Encoding* used = nullptr);
void decode_in_place(std::string& bytes, Encoding encoding, Encoding* used = nullptr);

// Which encoding text has before its bytes are looked at as text; None if nothing says so
Encoding type_encoding(std::string_view content_type); // the charset of a Content-Type
Encoding html_encoding(std::string_view bytes);        // of a <meta> or XML declaration in the first 1024 bytes
Encoding meta_encoding(std::string_view charset, std::string_view http_equiv, std::string_view content); // of these attributes
Encoding xml_encoding(std::string_view bytes);
// By the Content-Type, by @charset, or else what the page or sheet around it has
Encoding css_encoding(std::string_view bytes, std::string_view content_type, Encoding around);
// A classic script; `charset` is the attribute of its element
std::string script_text(std::string_view bytes, std::string_view content_type, std::string_view charset, Encoding around);

// Makes bytes of characters
class StreamEncoder {
public:
    // `encoding` must be one of output_encoding()
    explicit StreamEncoder(Encoding encoding);
    // Appends to `out`. Returns 0, or the character that has no bytes; those before it may have been completed.
    uint32_t encode(uint32_t character, std::string& out);
    void finish(std::string& out);

private:
    struct Index;
    static const Index& index_of(Encoding encoding);

    Encoding _encoding;
    uint8_t _state = 0; // of ISO-2022-JP
    const Index* _index = nullptr;
};

// With &#...; for characters that the encoding does not have, as forms are sent
std::string encode_text(std::string_view text, Encoding encoding);

} // namespace brwsr
