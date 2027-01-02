// Content-Encoding of HTTP bodies (gzip, deflate, br, zstd), undone while a body arrives or as a whole
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace brwsr {

class ContentCoding;

class ContentDecoder {
public:
    using Sink = std::function<bool(const uint8_t* data, size_t len)>; // false = stop

    // An unknown coding leaves the body as it is
    explicit ContentDecoder(std::string_view content_encoding);
    ~ContentDecoder();
    ContentDecoder(const ContentDecoder&) = delete;
    ContentDecoder& operator=(const ContentDecoder&) = delete;

    // Gives all that can be decoded to the sink, in parts. False: the data is damaged, or the sink wants no more.
    bool feed(const uint8_t* data, size_t len, const Sink& sink);
    bool finish(const Sink& sink); // false as well if the body is not complete

private:
    bool pass(size_t stage, const uint8_t* data, size_t len, bool last, const Sink& sink);

    std::vector<std::unique_ptr<ContentCoding>> _stages;
    bool _any = false;
    bool _bad = false;
};

// A DEFLATE stream as the format that a program names, for data that comes in parts: nothing is guessed,
// the checksums count, and no byte may follow
class InflateStream {
public:
    enum class Format : uint8_t { Raw, Zlib, Gzip };
    enum class Result : uint8_t { Ok, Bad, Junk, Short };

    explicit InflateStream(Format format);
    ~InflateStream();
    InflateStream(const InflateStream&) = delete;
    InflateStream& operator=(const InflateStream&) = delete;

    Result feed(const uint8_t* data, size_t len, const ContentDecoder::Sink& sink); // the sink gets what was before an error, too
    Result finish() const;                                                          // Short: the end is missing

private:
    std::unique_ptr<ContentCoding> _coding;
};

// Decodes in place. Unknown codings leave the body as received; false if a known coding fails to decode.
bool decompress_body(std::string_view content_encoding, std::vector<uint8_t>& body);

} // namespace brwsr
