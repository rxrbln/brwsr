// Content-Encoding of HTTP bodies (gzip, deflate, br, zstd), undone while a body arrives or as a whole
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/content_decoder.h"

#include "abi/endian.h"
#include "common/decompress.h"
#include "core/bytes.h"
#include "core/memory_profile.h"
#include "core/str.h"
#include "deflate/checksum.h"
#include "deflate/symbols.h"
#include "net/brotli.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>

namespace brwsr {

// One coding. The output stays in _out as far as later data may refer to it.
class ContentCoding {
public:
    virtual ~ContentCoding() = default;

    bool feed(const uint8_t* data, size_t len, bool last, const ContentDecoder::Sink& sink) {
        if (_ended) { // servers append bytes
            _junk = _junk || len > 0;
            return true;
        }
        if (_rest.empty()) {
            _src = data, _len = len;
        } else {
            append_bytes(_rest, data, len);
            _src = _rest.data(), _len = _rest.size();
        }
        _pos = 0;
        _last = last;
        for (;;) {
            const DecodeStep step = run(_given + kStretch, std::numeric_limits<size_t>::max());
            if (step == DecodeStep::Bad) return false;
            if (_end > _given && !sink(_out.data() + _given, _end - _given)) return false;
            _given = _end;
            if (const size_t keep = window(); _given > 2 * keep + kStretch) {
                const size_t gone = _given - keep;
                _out.erase(_out.begin(), _out.begin() + static_cast<ptrdiff_t>(gone));
                _given = _end = keep;
                trimmed(gone);
            }
            if (step == DecodeStep::Full) continue;
            _ended = step == DecodeStep::End;
            _junk = _ended && _pos < _len;
            if (_ended) _rest.clear();
            else if (_src == _rest.data()) _rest.erase(_rest.begin(), _rest.begin() + static_cast<ptrdiff_t>(_pos));
            else _rest.assign(_src + _pos, _src + _len);
            return _ended || !last;
        }
    }

    bool whole(const uint8_t* data, size_t len, std::vector<uint8_t>& out, size_t max_out) {
        _src = data, _len = len, _last = true;
        _out.reserve(std::min(max_out, size_hint()));
        if (run(std::numeric_limits<size_t>::max(), max_out) != DecodeStep::End) return false;
        _out.resize(_end);
        out = std::move(_out);
        return true;
    }

    bool ended() const { return _ended; }
    bool junk() const { return _junk; } // bytes after the end; only strict codings take the whole end

protected:
    static constexpr size_t kStretch = 256u << 10; // about what the sink gets at once

    // Decodes from _pos and _bit on to _out until _end reaches `full`; on return these tell how far it came
    virtual DecodeStep run(size_t full, size_t max_out) = 0;
    virtual size_t window() const = 0;
    virtual void trimmed(size_t) {}
    virtual size_t size_hint() const { return _len * 4u + 4096u; }

    const uint8_t* _src = nullptr;
    size_t _len = 0, _pos = 0;
    uint32_t _bit = 0;
    bool _last = false; // no more input follows
    std::vector<uint8_t> _out;
    size_t _end = 0;

private:
    std::vector<uint8_t> _rest; // an unfinished element of the input
    size_t _given = 0;
    bool _ended = false, _junk = false;
};

namespace {

using usr::detail::DeflateBitReader;
using usr::detail::DeflateHuffTable;

// RFC 1951 in the wrapping of RFC 1950 or 1952, or in none
class DeflateCoding final : public ContentCoding {
public:
    explicit DeflateCoding(bool gzip) : _gzip(gzip) {}
    explicit DeflateCoding(InflateStream::Format format) : _gzip(format == InflateStream::Format::Gzip), _strict(true), _bare(format == InflateStream::Format::Raw) {}

protected:
    size_t window() const override { return 32768; }

    size_t size_hint() const override {
        return _gzip && _len >= 12 ? std::min<size_t>(abi::rd_le32(_src + _len - 4), _len * 8 + 65536) : ContentCoding::size_hint();
    }

    DecodeStep run(size_t full, size_t max_out) override {
        size_t summed = _out.size();
        auto sum = [&] {
            const uint8_t* const p = _out.data() + summed;
            const size_t n = _out.size() - summed;
            if (_zlib) _sum = flate::adler32(_sum, p, n);
            else if (_gzip && _strict) _sum = flate::crc32(_sum, p, n), _size += static_cast<uint32_t>(n);
            summed = _out.size();
        };
        if (_at == At::Head && !read_wrapping()) return _bad ? DecodeStep::Bad : DecodeStep::Input;
        DeflateBitReader br{_src, _len, _pos, 0u, 0u};
        uint32_t skip = 0;
        if (_bit && !br.read_bits(_bit, &skip)) return DecodeStep::Input;
        DecodeStep step = DecodeStep::Full;
        while (_at != At::Trailer && _out.size() < full) {
            const DeflateBitReader mark = br;
            bool ok = true;
            switch (_at) {
            case At::Block:
                ok = read_block_head(br);
                if (!ok && br.pos < br.len) _bad = true;
                break;
            case At::Stored: ok = copy_stored(br, max_out); break;
            case At::Codes: ok = read_codes(br, full, max_out); break;
            case At::Head: case At::Trailer: break;
            }
            if (ok) continue;
            step = _bad ? DecodeStep::Bad : DecodeStep::Input;
            if (_at == At::Block) br = mark;
            break;
        }
        sum();
        _end = _out.size();
        if (_at == At::Trailer && step == DecodeStep::Full) {
            br.align_byte();
            // Some servers omit the checksum or append bytes after it; the one of gzip is not looked at
            step = DecodeStep::End;
            const size_t left = br.len - br.pos;
            if (_strict) {
                const size_t size = _zlib ? 4 : _gzip ? 8 : 0;
                const uint8_t* const p = br.src + br.pos;
                if (left < size) step = DecodeStep::Input;
                else if (_zlib ? abi::rd_be32(p) != _sum : _gzip && (abi::rd_le32(p) != _sum || abi::rd_le32(p + 4) != _size)) step = DecodeStep::Bad;
                else br.pos += size;
            } else if (_zlib && left < 4 && !_last) step = DecodeStep::Input;
            else if (_zlib && left >= 4 && abi::rd_be32(br.src + br.pos) != _sum) step = DecodeStep::Bad;
        }
        const uint64_t bits = uint64_t{br.pos} * 8u - br.bitcnt;
        _pos = static_cast<size_t>(bits / 8u);
        _bit = static_cast<uint32_t>(bits % 8u);
        return step;
    }

private:
    enum class At : uint8_t { Head, Block, Stored, Codes, Trailer };

    bool fail() {
        _bad = true;
        return false;
    }

    // False if the input ends before, or with _bad
    bool read_wrapping() {
        const uint8_t* p = _src + _pos;
        const size_t n = _len - _pos;
        size_t size = 0;
        if (_bare) {
            _at = At::Block;
            return true;
        }
        if (n < 2) return false;
        if (!_gzip) { // some servers send the bare stream as "deflate"
            _zlib = (p[0] & 0x0Fu) == 8u && (p[0] >> 4) <= 7u && (uint32_t{p[0]} << 8 | p[1]) % 31u == 0u && (p[1] & 0x20u) == 0u;
            if (_strict && !_zlib) return fail();
            size = _zlib ? 2 : 0;
        } else {
            if (p[0] != 0x1F || p[1] != 0x8B || (n > 2 && p[2] != 8)) return fail();
            size = 10;
            if (n < size) return false;
            const uint8_t flags = p[3];
            if (_strict && (flags & 0xE0)) return fail();
            if (flags & 0x04) {
                if (n < size + 2) return false;
                size += 2u + abi::rd_le16(p + size);
            }
            for (const uint8_t text : {0x08, 0x10}) { // name, comment
                if (!(flags & text)) continue;
                while (size < n && p[size] != 0) ++size;
                ++size;
            }
            if (flags & 0x02) size += 2;
            if (size > n) return false;
            if (_strict && (flags & 0x02) && abi::rd_le16(p + size - 2) != (flate::crc32(0, p, size - 2) & 0xFFFFu)) return fail();
        }
        _pos += size;
        _at = At::Block;
        return true;
    }

    void end_block() { _at = _final ? At::Trailer : At::Block; }

    bool read_block_head(DeflateBitReader& br) {
        uint32_t final = 0u, type = 0u;
        if (!br.read_bits(1u, &final) || !br.read_bits(2u, &type)) return false;
        _final = final != 0u;
        if (type == 0u) {
            br.align_byte();
            if (br.len - br.pos < 4u) {
                br.pos = br.len;
                return false;
            }
            _stored = abi::rd_le16(br.src + br.pos);
            if ((_stored ^ 0xFFFFu) != abi::rd_le16(br.src + br.pos + 2u)) return fail();
            br.pos += 4u;
            _at = At::Stored;
            return true;
        }
        if (type == 3u) return fail();
        uint8_t lens[288u + 30u]{};
        uint32_t literals = 288u, distances = 30u;
        if (type == 1u) {
            for (uint32_t i = 0u; i < 288u; ++i) lens[i] = i < 144u ? 8u : i < 256u ? 9u : i < 280u ? 7u : 8u;
            std::fill_n(lens + 288u, 30u, uint8_t{5});
        } else if (!read_lengths(br, lens, literals, distances)) {
            return false;
        }
        if (!_literals.build(lens, literals) || !_distances.build(lens + literals, distances)) return fail();
        _at = At::Codes;
        return true;
    }

    bool read_lengths(DeflateBitReader& br, uint8_t* lens, uint32_t& literals, uint32_t& distances) {
        uint32_t codes = 0u;
        if (!br.read_bits(5u, &literals) || !br.read_bits(5u, &distances) || !br.read_bits(4u, &codes)) return false;
        literals += 257u, distances += 1u, codes += 4u;
        if (literals > 286u || distances > 30u) return fail();
        uint8_t code_lens[19]{};
        for (uint32_t i = 0u; i < codes; ++i) {
            uint32_t v = 0u;
            if (!br.read_bits(3u, &v)) return false;
            code_lens[flate::kLengthOrder[i]] = static_cast<uint8_t>(v);
        }
        DeflateHuffTable table{};
        if (!table.build(code_lens, 19u)) return fail();
        const uint32_t total = literals + distances;
        for (uint32_t i = 0u; i < total;) {
            uint16_t sym = 0u;
            if (!table.decode(br, &sym)) return false;
            if (sym < 16u) {
                lens[i++] = static_cast<uint8_t>(sym);
                continue;
            }
            if (sym == 16u && i == 0u) return fail();
            const uint8_t value = sym == 16u ? lens[i - 1u] : uint8_t{0};
            uint32_t times = 0u;
            if (!br.read_bits(sym == 16u ? 2u : sym == 17u ? 3u : 7u, &times)) return false;
            times += sym == 18u ? 11u : 3u;
            if (times > total - i) return fail();
            std::fill_n(lens + i, times, value);
            i += times;
        }
        return true;
    }

    bool copy_stored(DeflateBitReader& br, size_t max_out) {
        const size_t n = std::min<size_t>(_stored, br.len - br.pos);
        if (n > max_out - _out.size()) return fail();
        append_bytes(_out, br.src + br.pos, n);
        br.pos += n;
        _stored -= static_cast<uint32_t>(n);
        if (_stored > 0u) return false;
        end_block();
        return true;
    }

    bool read_codes(DeflateBitReader& reader, size_t full, size_t max_out) {
        DeflateBitReader br = reader, mark = reader;
        auto stop = [&](bool result) {
            reader = br;
            return result;
        };
        auto fall_short = [&] { // back to the start of the symbol if its end is missing
            if (br.pos < br.len) _bad = true;
            br = mark;
            return stop(false);
        };
        while (_out.size() < full) {
            if (br.len - br.pos < 8u) mark = br; // a symbol with its distance has at most 48 bits
            uint16_t sym = 0u;
            if (!_literals.decode(br, &sym)) return fall_short();
            if (sym < 256u) {
                if (_out.size() >= max_out) return fail();
                _out.push_back(static_cast<uint8_t>(sym));
                continue;
            }
            if (sym == 256u) {
                end_block();
                return stop(true);
            }
            if (sym > 285u) return fail();
            uint32_t extra = 0u, far = 0u;
            uint16_t code = 0u;
            if (!br.read_bits(flate::kLenExtra[sym - 257u], &extra) || !_distances.decode(br, &code)) return fall_short();
            if (code >= 30u) return fail();
            if (!br.read_bits(flate::kDistExtra[code], &far)) return fall_short();
            const size_t length = size_t{flate::kLenBase[sym - 257u]} + extra, distance = size_t{flate::kDistBase[code]} + far, at = _out.size();
            if (distance > at || length > max_out - at) return fail();
            _out.resize(at + length);
            uint8_t* dst = _out.data() + at;
            const uint8_t* src = dst - distance;
            if (distance == 1u) {
                std::memset(dst, *src, length);
                continue;
            }
            size_t done = std::min(distance, length);
            std::memcpy(dst, src, done);
            while (done < length) {
                const size_t chunk = std::min(done, length - done);
                std::memcpy(dst + done, dst, chunk);
                done += chunk;
            }
        }
        return stop(true);
    }

    bool _gzip, _strict = false, _bare = false, _zlib = false, _final = false, _bad = false;
    At _at = At::Head;
    uint32_t _stored = 0;
    uint32_t _sum = _gzip ? 0 : 1, _size = 0; // of what came out
    DeflateHuffTable _literals{}, _distances{};
};

class BrotliCoding final : public ContentCoding {
protected:
    size_t window() const override { return _decoder.window(); }
    void trimmed(size_t n) override { _decoder.trimmed(n); }

    DecodeStep run(size_t full, size_t max_out) override {
        brotli_detail::BitReader br(_src + _pos, _len - _pos);
        uint32_t skip = 0;
        if (_bit && !br.read_bits(static_cast<int>(_bit), skip)) return DecodeStep::Input;
        const DecodeStep step = _decoder.run(br, _out, full, max_out);
        _end = _out.size();
        const uint64_t bits = uint64_t{br.pos} * 8u - static_cast<uint64_t>(br.avail);
        _pos += static_cast<size_t>(bits / 8u);
        _bit = static_cast<uint32_t>(bits % 8u);
        return step;
    }

private:
    BrotliDecoder _decoder;
};

// XXH64 with seed 0 of data that comes in parts
class Xxh64 {
public:
    void add(const uint8_t* p, size_t n) {
        _total += n;
        if (_held > 0) {
            const size_t take = std::min(n, _block.size() - _held);
            std::memcpy(_block.data() + _held, p, take);
            _held += take, p += take, n -= take;
            if (_held < _block.size()) return;
            stripe(_block.data());
            _held = 0;
        }
        for (; n >= _block.size(); p += _block.size(), n -= _block.size()) stripe(p);
        if (n > 0) std::memcpy(_block.data(), p, n);
        _held = n;
    }
    uint64_t value() const {
        uint64_t h = kP5;
        if (_total >= _block.size()) {
            h = rotl(_v[0], 1) + rotl(_v[1], 7) + rotl(_v[2], 12) + rotl(_v[3], 18);
            for (const uint64_t v : _v) h = (h ^ round(0, v)) * kP1 + kP4;
        }
        h += _total;
        const uint8_t* p = _block.data();
        size_t n = _held;
        for (; n >= 8; p += 8, n -= 8) h = rotl(h ^ round(0, abi::rd_le64(p)), 27) * kP1 + kP4;
        if (n >= 4) {
            h = rotl(h ^ uint64_t{abi::rd_le32(p)} * kP1, 23) * kP2 + kP3;
            p += 4, n -= 4;
        }
        for (; n > 0; ++p, --n) h = rotl(h ^ *p * kP5, 11) * kP1;
        h = (h ^ h >> 33) * kP2;
        h = (h ^ h >> 29) * kP3;
        return h ^ h >> 32;
    }

private:
    static constexpr uint64_t kP1 = 0x9E3779B185EBCA87ULL, kP2 = 0xC2B2AE3D27D4EB4FULL, kP3 = 0x165667B19E3779F9ULL,
                              kP4 = 0x85EBCA77C2B2AE63ULL, kP5 = 0x27D4EB2F165667C5ULL;
    static uint64_t rotl(uint64_t x, unsigned r) { return usr::detail::rotl64(x, r); }
    static uint64_t round(uint64_t acc, uint64_t in) { return rotl(acc + in * kP2, 31) * kP1; }
    void stripe(const uint8_t* p) {
        for (size_t i = 0; i < 4; ++i) _v[i] = round(_v[i], abi::rd_le64(p + i * 8));
    }

    std::array<uint64_t, 4> _v{kP1 + kP2, kP2, 0, 0 - kP1};
    std::array<uint8_t, 32> _block{};
    size_t _held = 0;
    uint64_t _total = 0;
};

// RFC 8878, a block at a time
class ZstdCoding final : public ContentCoding {
protected:
    size_t window() const override { return _window; }
    void trimmed(size_t n) override { _frame_start = _frame_start > n ? _frame_start - n : 0; }

    DecodeStep run(size_t full, size_t max_out) override {
        DecodeStep step = DecodeStep::Full;
        while (step == DecodeStep::Full && _end < full) {
            switch (_at) {
            case At::Frame: step = read_frame_head(max_out); break;
            case At::Skip: {
                const size_t n = std::min<size_t>(_skip, _len - _pos);
                _pos += n, _skip -= static_cast<uint32_t>(n);
                if (_skip > 0) step = DecodeStep::Input;
                else _at = At::Frame;
                break;
            }
            case At::Block: step = read_block(max_out); break;
            case At::Checksum:
                if (_len - _pos < 4u) return DecodeStep::Input;
                if (abi::rd_le32(_src + _pos) != static_cast<uint32_t>(_sum.value())) return DecodeStep::Bad;
                _pos += 4u;
                _at = At::Frame;
                break;
            }
        }
        return step;
    }

private:
    enum class At : uint8_t { Frame, Skip, Block, Checksum };
    static constexpr size_t kMaxBlock = 131072u;
    static constexpr uint64_t kMaxWindow = 8u << 20; // RFC 9659

    // Any number of frames may follow: the coding has no end of its own
    DecodeStep read_frame_head(size_t max_out) {
        const uint8_t* p = _src + _pos;
        const size_t n = _len - _pos;
        if (n == 0) return _last && _frames > 0 ? DecodeStep::End : DecodeStep::Input;
        if (n < 4u) return DecodeStep::Input;
        const uint32_t magic = abi::rd_le32(p);
        if ((magic & 0xFFFFFFF0u) == 0x184D2A50u) {
            if (n < 8u) return DecodeStep::Input;
            _skip = abi::rd_le32(p + 4u);
            _pos += 8u;
            ++_frames;
            _at = At::Skip;
            return DecodeStep::Full;
        }
        if (magic != 0xFD2FB528u) return DecodeStep::Bad;
        if (n < 5u) return DecodeStep::Input;
        static constexpr uint8_t kIdBytes[4] = {0, 1, 2, 4}, kSizeBytes[4] = {0, 2, 4, 8};
        const uint8_t head = p[4];
        const bool single = (head >> 5) & 1u;
        const size_t id_len = kIdBytes[head & 3u], size_len = (head >> 6) == 0 && single ? 1u : kSizeBytes[head >> 6];
        const size_t total = 5u + (single ? 0u : 1u) + id_len + size_len;
        if (((head >> 3) & 3u) != 0u) return DecodeStep::Bad;
        if (n < total) return DecodeStep::Input;
        const uint8_t* at = p + 5u;
        uint64_t window = 0;
        if (!single) {
            window = uint64_t{1} << (10u + (*at >> 3));
            window += window / 8u * (*at & 7u);
            ++at;
        }
        for (size_t i = 0; i < id_len; ++i)
            if (*at++ != 0) return DecodeStep::Bad; // needs a dictionary
        _has_size = size_len > 0;
        _size = 0;
        for (size_t i = 0; i < size_len; ++i) _size |= uint64_t{at[i]} << (8u * i);
        if (size_len == 2u) _size += 256u;
        if (single) window = _size;
        if (window > kMaxWindow || (_has_size && _size > max_out - _end)) return DecodeStep::Bad;
        if (_has_size && max_out != std::numeric_limits<size_t>::max())
            _out.resize(std::max(_out.size(), _end + std::min(max_out - _end, static_cast<size_t>(_size) + 2u * kMaxBlock)));
        _window = static_cast<size_t>(window);
        _has_sum = (head >> 2) & 1u;
        _sum = {};
        _done = 0;
        _state.reset();
        _frame_start = _end;
        _pos += total;
        _at = At::Block;
        return DecodeStep::Full;
    }

    DecodeStep read_block(size_t max_out) {
        const uint8_t* p = _src + _pos;
        const size_t n = _len - _pos;
        if (n < 3u) return DecodeStep::Input;
        const uint32_t head = usr::detail::rd_le24(p), type = (head >> 1) & 3u, size = head >> 3;
        const size_t in_size = type == 1u ? 1u : size;
        if (type == 3u || size > kMaxBlock) return DecodeStep::Bad;
        if (n - 3u < in_size) return DecodeStep::Input;
        p += 3u;
        // The decoder of a block puts its literals behind the output
        const size_t room = std::min<size_t>(max_out - _end, type == 2u ? 2u * kMaxBlock : size), before = _end;
        if (type != 2u && room < size) return DecodeStep::Bad;
        if (_out.size() < _end + room) _out.resize(std::max(_end + room, std::min(max_out, _out.size() * 2u)));
        if (type == 0u) {
            if (size > 0u) std::memcpy(_out.data() + _end, p, size);
            _end += size;
        } else if (type == 1u) {
            std::memset(_out.data() + _end, *p, size);
            _end += size;
        } else if (!usr::detail::zstd_decode_compressed_block(p, size, _out.data(), _out.size(), _frame_start, &_end, _state)) {
            return DecodeStep::Bad;
        }
        _done += _end - before;
        if (_has_sum) _sum.add(_out.data() + before, _end - before);
        _pos += 3u + in_size;
        if (head & 1u) {
            if (_has_size && _done != _size) return DecodeStep::Bad;
            ++_frames;
            _at = _has_sum ? At::Checksum : At::Frame;
        }
        return DecodeStep::Full;
    }

    At _at = At::Frame;
    uint32_t _skip = 0;
    uint64_t _frames = 0, _size = 0, _done = 0;
    bool _has_size = false, _has_sum = false;
    size_t _window = 0, _frame_start = 0;
    Xxh64 _sum;
    usr::detail::ZstdFrameState _state{};
};

std::vector<std::string> parse_content_encodings(std::string_view content_encoding) {
    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < content_encoding.size()) {
        size_t comma = content_encoding.find(',', pos);
        if (comma == std::string_view::npos) comma = content_encoding.size();
        std::string tok = ascii_lower(trim_view(content_encoding.substr(pos, comma - pos)));
        if (!tok.empty() && tok != "identity") tokens.push_back(std::move(tok));
        pos = comma + 1;
    }
    return tokens;
}

std::unique_ptr<ContentCoding> make_coding(std::string_view name) {
    if (name == "br") return std::make_unique<BrotliCoding>();
    if (name == "zstd") return std::make_unique<ZstdCoding>();
    if (name == "gzip" || name == "x-gzip" || name == "deflate") return std::make_unique<DeflateCoding>(name != "deflate");
    return nullptr;
}

// The decoders of a body, the last applied coding first; none if one is unknown. False: too many
bool make_codings(std::string_view content_encoding, std::vector<std::unique_ptr<ContentCoding>>& out) {
    const auto tokens = parse_content_encodings(content_encoding);
    for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
        auto coding = make_coding(*it);
        if (!coding) {
            out.clear();
            return true;
        }
        out.push_back(std::move(coding));
    }
    return out.size() <= 4;
}

// What a body may have when it is decoded as a whole: 32 MiB or 256 times its size, within half of the memory
size_t max_decoded_size(size_t encoded) {
    constexpr size_t kLeast = 32u << 20, kMost = 512u << 20;
    size_t limit = std::min(std::max(kLeast, encoded <= kMost / 256u ? encoded * 256u : kMost), kMost);
    limit = std::max(limit, encoded);
    if (const uint64_t ram = MemoryProfile::detect_total_ram_bytes(); ram > 0)
        limit = static_cast<size_t>(std::min<uint64_t>(limit, std::max<uint64_t>(16u << 20, ram / 2u)));
    return limit;
}

} // namespace

ContentDecoder::ContentDecoder(std::string_view content_encoding) { _bad = !make_codings(content_encoding, _stages); }
ContentDecoder::~ContentDecoder() = default;

bool ContentDecoder::pass(size_t stage, const uint8_t* data, size_t len, bool last, const Sink& sink) {
    if (stage == _stages.size()) return len == 0 || sink(data, len);
    if (!_stages[stage]->feed(data, len, last, [&](const uint8_t* p, size_t n) { return pass(stage + 1, p, n, false, sink); })) return false;
    return !last || pass(stage + 1, nullptr, 0, true, sink);
}

bool ContentDecoder::feed(const uint8_t* data, size_t len, const Sink& sink) {
    _any = _any || len > 0;
    _bad = _bad || !pass(0, data, len, false, sink);
    return !_bad;
}

bool ContentDecoder::finish(const Sink& sink) {
    if (_any) _bad = _bad || !pass(0, nullptr, 0, true, sink);
    return !_bad;
}

InflateStream::InflateStream(Format format) : _coding(std::make_unique<DeflateCoding>(format)) {}
InflateStream::~InflateStream() = default;

InflateStream::Result InflateStream::feed(const uint8_t* data, size_t len, const ContentDecoder::Sink& sink) {
    if (!_coding->feed(data, len, false, sink)) return Result::Bad;
    return _coding->junk() ? Result::Junk : Result::Ok;
}

InflateStream::Result InflateStream::finish() const { return _coding->ended() ? Result::Ok : Result::Short; }

bool decompress_body(std::string_view content_encoding, std::vector<uint8_t>& body) {
    std::vector<std::unique_ptr<ContentCoding>> codings;
    if (content_encoding.empty() || body.empty()) return true;
    if (!make_codings(content_encoding, codings)) return false;
    for (const auto& coding : codings) {
        std::vector<uint8_t> out;
        if (!coding->whole(body.data(), body.size(), out, max_decoded_size(body.size()))) return false;
        body = std::move(out);
    }
    return true;
}

} // namespace brwsr
