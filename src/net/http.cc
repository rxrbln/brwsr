// HTTP/1.1, file://, data:, and about: resource loader with krnl decompressors & parallel batching
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/http.h"
#include "core/str.h"
#include "net/brotli.h"
#include "net/http2.h"
#include "net/security.h"
#include "net/tls.h"

#include "abi/endian.h"
#include "common/decompress.h"
#include "crypto/sha256.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <unordered_set>

#ifndef BRWSR_KRNL
#include <atomic>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#endif

namespace brwsr {

namespace {

bool decode_base64(std::string_view in, std::vector<uint8_t>& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || is_ascii_space(c)) continue;
        int v = val(c);
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return true;
}

bool gunzip(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    if (len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return false;
    uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 0x04) {
        if (pos + 2 > len) return false;
        pos += 2 + abi::rd_le16(src + pos);
    }
    if (flg & 0x08) { while (pos < len && src[pos] != 0) ++pos; ++pos; }
    if (flg & 0x10) { while (pos < len && src[pos] != 0) ++pos; ++pos; }
    if (flg & 0x02) pos += 2;
    if (pos + 8 > len) return false;

    uint32_t isize = abi::rd_le32(src + len - 4);
    // Clamp initial allocation hint so a tiny crafted gzip trailer cannot pre-allocate 4 GiB;
    // legitimate large payloads still grow dynamically on demand.
    size_t hint = std::min<size_t>(isize, len * 8 + 65536);
    size_t cap = hint > 0 ? hint : (len * 4 + 4096);
    for (int attempt = 0; attempt < 16; ++attempt) {
        out.resize(cap);
        size_t actual = 0;
        if (usr::inflate_raw(src + pos, len - pos - 8, out.data(), out.size(), &actual)) {
            out.resize(actual);
            return true;
        }
        if (cap > SIZE_MAX / 2) break;
        cap *= 2;
    }
    return false;
}

bool inflate_auto(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    size_t cap = len * 4 + 4096;
    for (int attempt = 0; attempt < 16; ++attempt) {
        out.resize(cap);
        size_t actual = 0;
        if (usr::inflate_zlib(src, len, out.data(), out.size(), &actual) ||
            usr::inflate_raw(src, len, out.data(), out.size(), &actual)) {
            out.resize(actual);
            return true;
        }
        if (cap > SIZE_MAX / 2) break;
        cap *= 2;
    }
    return false;
}

bool decode_zstd(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    size_t cap = len * 4 + 4096;
    for (int attempt = 0; attempt < 16; ++attempt) {
        out.resize(cap);
        size_t actual = 0;
        if (usr::decompress_zstd(src, len, out.data(), out.size(), &actual)) {
            out.resize(actual);
            return true;
        }
        if (cap > SIZE_MAX / 2) break;
        cap *= 2;
    }
    return false;
}

// RFC 9110 §8.4: decode single or comma-separated stacked Content-Encoding tokens in reverse order.
void decompress_body(std::string_view content_encoding, std::vector<uint8_t>& body) {
    if (content_encoding.empty() || body.empty()) return;
    std::vector<std::string> tokens;
    size_t pos = 0;
    while (pos < content_encoding.size()) {
        size_t comma = content_encoding.find(',', pos);
        if (comma == std::string_view::npos) comma = content_encoding.size();
        std::string tok = ascii_lower(trim_view(content_encoding.substr(pos, comma - pos)));
        if (!tok.empty() && tok != "identity") tokens.push_back(std::move(tok));
        pos = comma + 1;
    }
    for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
        if (tokens.size() > 4) break; // Reject pathological stacked Content-Encoding chains
        std::vector<uint8_t> uncomp;
        bool ok = false;
        if (*it == "br") {
            ok = decompress_brotli(body.data(), body.size(), uncomp);
        } else if (*it == "gzip" || *it == "x-gzip") {
            ok = gunzip(body.data(), body.size(), uncomp);
        } else if (*it == "deflate") {
            ok = inflate_auto(body.data(), body.size(), uncomp);
        } else if (*it == "zstd") {
            ok = decode_zstd(body.data(), body.size(), uncomp);
        }
        if (!ok) break;
        body = std::move(uncomp);
    }
}

bool decode_chunked(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    size_t pos = 0;
    while (pos < len) {
        size_t line_end = pos;
        while (line_end + 1 < len && !(src[line_end] == '\r' && src[line_end + 1] == '\n')) ++line_end;
        if (line_end + 1 >= len) break;
        size_t chunk_sz = 0;
        bool any = false;
        for (size_t i = pos; i < line_end && src[i] != ';'; ++i) {
            int hv = hex_val(static_cast<char>(src[i]));
            if (hv >= 0) {
                if (chunk_sz > (SIZE_MAX >> 4)) return false;
                chunk_sz = (chunk_sz << 4) | static_cast<size_t>(hv);
                any = true;
            }
        }
        pos = line_end + 2;
        if (!any || chunk_sz == 0) break;
        if (chunk_sz > len - pos) chunk_sz = len - pos;
        out.insert(out.end(), src + pos, src + pos + chunk_sz);
        pos += chunk_sz;
        if (pos + 2 <= len && src[pos] == '\r' && src[pos + 1] == '\n') pos += 2;
    }
    return true;
}

std::string guess_mime(std::string_view path) {
    auto ends = [&](std::string_view ext) {
        return path.size() >= ext.size() && ascii_ieq(path.substr(path.size() - ext.size()), ext);
    };
    if (ends(".html") || ends(".htm")) return "text/html; charset=utf-8";
    if (ends(".css")) return "text/css; charset=utf-8";
    if (ends(".js") || ends(".mjs")) return "application/javascript; charset=utf-8";
    if (ends(".png")) return "image/png";
    if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
    if (ends(".avif")) return "image/avif";
    if (ends(".jxl")) return "image/jxl";
    if (ends(".webp")) return "image/webp";
    if (ends(".gif")) return "image/gif";
    if (ends(".ico")) return "image/x-icon";
    if (ends(".bmp")) return "image/bmp";
    if (ends(".ppm")) return "image/x-portable-pixmap";
    if (ends(".svg")) return "image/svg+xml";
    if (ends(".json")) return "application/json";
    return "text/plain; charset=utf-8";
}

// Incremental O(N) chunked transfer-encoding completion checker with overflow guards.
struct ChunkScanState {
    size_t pos = 0;
    bool complete = false;
    bool error = false;
};

bool advance_chunked_complete(const uint8_t* src, size_t len, ChunkScanState& st) {
    while (!st.complete && !st.error && st.pos < len) {
        size_t line_end = st.pos;
        while (line_end + 1 < len && !(src[line_end] == '\r' && src[line_end + 1] == '\n')) ++line_end;
        if (line_end + 1 >= len) return false;
        size_t chunk_sz = 0;
        bool any = false;
        for (size_t i = st.pos; i < line_end && src[i] != ';'; ++i) {
            int hv = hex_val(static_cast<char>(src[i]));
            if (hv >= 0) {
                if (chunk_sz > (SIZE_MAX >> 4)) { st.error = true; return false; }
                chunk_sz = (chunk_sz << 4) | static_cast<size_t>(hv);
                any = true;
            }
        }
        if (!any) { st.error = true; return false; }
        size_t body_pos = line_end + 2;
        if (chunk_sz == 0) {
            if (body_pos + 2 <= len && src[body_pos] == '\r' && src[body_pos + 1] == '\n') {
                st.pos = body_pos + 2;
                st.complete = true;
                return true;
            }
            for (size_t i = body_pos; i + 3 < len; ++i) {
                if (src[i] == '\r' && src[i + 1] == '\n' && src[i + 2] == '\r' && src[i + 3] == '\n') {
                    st.pos = i + 4;
                    st.complete = true;
                    return true;
                }
            }
            return false;
        }
        if (chunk_sz > len - body_pos) return false;
        size_t after = body_pos + chunk_sz;
        if (after + 2 > len) return false;
        st.pos = after + 2;
    }
    return st.complete;
}

bool is_valid_http_token(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F) return false;
        if (c == '(' || c == ')' || c == '<' || c == '>' || c == '@' || c == ',' || c == ';' ||
            c == ':' || c == '\\' || c == '"' || c == '/' || c == '[' || c == ']' || c == '?' ||
            c == '=' || c == '{' || c == '}') return false;
    }
    return true;
}

bool has_ctl_chars(std::string_view s) {
    for (char c : s) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) return true;
    }
    return false;
}

int64_t monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

int64_t current_epoch_sec() {
    return static_cast<int64_t>(::time(nullptr));
}

// Howard Hinnant's civil-to-days algorithm (UTC, zero timezone/locale dependencies).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

int parse_month_name(std::string_view m) {
    if (m.size() < 3) return 0;
    std::string_view p = m.substr(0, 3);
    if (ascii_ieq(p, "jan")) return 1;
    if (ascii_ieq(p, "feb")) return 2;
    if (ascii_ieq(p, "mar")) return 3;
    if (ascii_ieq(p, "apr")) return 4;
    if (ascii_ieq(p, "may")) return 5;
    if (ascii_ieq(p, "jun")) return 6;
    if (ascii_ieq(p, "jul")) return 7;
    if (ascii_ieq(p, "aug")) return 8;
    if (ascii_ieq(p, "sep")) return 9;
    if (ascii_ieq(p, "oct")) return 10;
    if (ascii_ieq(p, "nov")) return 11;
    if (ascii_ieq(p, "dec")) return 12;
    return 0;
}

bool parse_i64(std::string_view s, int64_t& out) {
    s = trim_view(s);
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[i] == '-') { neg = true; ++i; }
    else if (s[i] == '+') { ++i; }
    if (i >= s.size() || !is_ascii_digit(s[i])) return false;
    uint64_t acc = 0;
    for (; i < s.size(); ++i) {
        if (!is_ascii_digit(s[i])) return false;
        uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (acc > (static_cast<uint64_t>(INT64_MAX) - d) / 10ULL) {
            acc = static_cast<uint64_t>(INT64_MAX);
        } else {
            acc = acc * 10ULL + d;
        }
    }
    out = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
    return true;
}

bool parse_hms(std::string_view s, int& h, int& m, int& sec) {
    size_t c1 = s.find(':');
    if (c1 == std::string_view::npos) return false;
    size_t c2 = s.find(':', c1 + 1);
    if (c2 == std::string_view::npos) return false;
    if (!parse_int(s.substr(0, c1), h) ||
        !parse_int(s.substr(c1 + 1, c2 - c1 - 1), m) ||
        !parse_int(s.substr(c2 + 1), sec)) return false;
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 60) return false;
    if (sec == 60) sec = 59;
    return true;
}

#ifndef BRWSR_KRNL
std::string sha256_hex(std::string_view key) {
    uint8_t digest[crypto::Sha256::kHash]{};
    const uint8_t empty = 0;
    crypto::Sha256().update(key.empty() ? static_cast<const void*>(&empty) : key.data(), key.size()).final(digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

void mkdir_p(const std::string& path) {
    if (path.empty()) return;
    std::string cur;
    cur.reserve(path.size());
    size_t i = 0;
    if (path[0] == '/') {
        cur.push_back('/');
        i = 1;
    }
    while (i < path.size()) {
        size_t sl = path.find('/', i);
        if (sl == std::string::npos) sl = path.size();
        if (sl > i) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur.append(path, i, sl - i);
            ::mkdir(cur.c_str(), 0700);
        }
        i = sl + 1;
    }
}

std::atomic<uint64_t> g_tmp_file_seq{1};

bool atomic_write_file(const std::string& path, const uint8_t* data, size_t len, mode_t mode) {
    const uint64_t seq = g_tmp_file_seq.fetch_add(1, std::memory_order_relaxed);
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq);
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t w = ::write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(w);
    }
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

void append_be32(std::vector<uint8_t>& buf, uint32_t v) {
    uint8_t b[4];
    abi::wr_be32(b, v);
    buf.insert(buf.end(), b, b + 4);
}

void append_be64(std::vector<uint8_t>& buf, uint64_t v) {
    uint8_t b[8];
    abi::wr_be64(b, v);
    buf.insert(buf.end(), b, b + 8);
}

void append_lstr(std::vector<uint8_t>& buf, std::string_view s) {
    append_be32(buf, static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

bool read_be32(const uint8_t* p, size_t len, size_t& pos, uint32_t& out) {
    if (4 > len - pos) return false;
    out = abi::rd_be32(p + pos);
    pos += 4;
    return true;
}

bool read_be64(const uint8_t* p, size_t len, size_t& pos, uint64_t& out) {
    if (8 > len - pos) return false;
    out = abi::rd_be64(p + pos);
    pos += 8;
    return true;
}

bool read_lstr(const uint8_t* p, size_t len, size_t& pos, std::string& out) {
    uint32_t slen = 0;
    if (!read_be32(p, len, pos, slen)) return false;
    if (slen > len - pos) return false;
    out.assign(reinterpret_cast<const char*>(p + pos), slen);
    pos += slen;
    return true;
}

std::string escape_cookie_field(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out;
}

std::string unescape_cookie_field(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char nxt = s[++i];
            if (nxt == 't') out.push_back('\t');
            else if (nxt == 'n') out.push_back('\n');
            else if (nxt == 'r') out.push_back('\r');
            else out.push_back(nxt);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}
#endif

void analyze_cache_headers(const HttpResponse& r, int64_t now,
                           bool& out_cacheable, int64_t& out_expires_epoch, bool& out_must_revalidate) {
    out_cacheable = r.ok() && r.body.size() < (8u << 20);
    out_expires_epoch = 0;
    out_must_revalidate = false;
    if (!out_cacheable) return;

    bool has_max_age = false;
    auto cc = r.headers.find("cache-control");
    if (cc != r.headers.end()) {
        std::string_view val = cc->second;
        size_t pos = 0;
        while (pos < val.size()) {
            size_t comma = val.find(',', pos);
            if (comma == std::string_view::npos) comma = val.size();
            std::string_view dir = trim_view(val.substr(pos, comma - pos));
            pos = comma + 1;
            if (dir.empty()) continue;

            size_t eq = dir.find('=');
            std::string_view k = trim_view(eq == std::string_view::npos ? dir : dir.substr(0, eq));
            std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : trim_view(dir.substr(eq + 1));
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);

            if (ascii_ieq(k, "no-store") || ascii_ieq(k, "private")) {
                out_cacheable = false;
                return;
            } else if (ascii_ieq(k, "no-cache")) {
                out_must_revalidate = true;
            } else if (ascii_ieq(k, "max-age") && !v.empty()) {
                int64_t ma = 0;
                if (parse_i64(v, ma)) {
                    has_max_age = true;
                    out_expires_epoch = (ma <= 0) ? -1 : (now + ma);
                }
            }
        }
    }

    if (!has_max_age) {
        auto exp = r.headers.find("expires");
        if (exp != r.headers.end()) {
            int64_t ep = 0;
            if (parse_http_date(exp->second, ep)) {
                out_expires_epoch = (ep <= now) ? -1 : ep;
            } else {
                // RFC 9111 §5.3: invalid Expires value (e.g. "0") means already expired
                out_expires_epoch = -1;
            }
        }
    }
}

std::string registrable_site(std::string_view host) {
    std::string h = ascii_lower(host);
    size_t last_dot = h.rfind('.');
    if (last_dot == std::string::npos || last_dot == 0) return h;
    size_t prev_dot = h.rfind('.', last_dot - 1);
    if (prev_dot == std::string::npos) return h;
    return h.substr(prev_dot + 1);
}

bool urls_same_site(const Url& a, const Url& b) {
    if (!a.valid || !b.valid) return false;
    if (!ascii_ieq(a.scheme, b.scheme)) return false;
    if (ascii_ieq(a.host, b.host)) return true;
    return registrable_site(a.host) == registrable_site(b.host);
}

#ifndef BRWSR_KRNL
thread_local int64_t g_active_request_deadline_ms = 0;
#else
int64_t g_active_request_deadline_ms = 0;
#endif

struct ScopedRequestDeadline {
    int64_t prev = 0;
    explicit ScopedRequestDeadline(int64_t deadline_ms) {
        prev = g_active_request_deadline_ms;
        if (g_active_request_deadline_ms == 0 || (deadline_ms > 0 && deadline_ms < g_active_request_deadline_ms)) {
            g_active_request_deadline_ms = deadline_ms;
        }
    }
    ~ScopedRequestDeadline() {
        g_active_request_deadline_ms = prev;
    }
};

struct H2ConnState {
    uint32_t next_stream_id = 1;
    uint32_t pending_window_conn = 0;
    bool preface_sent = false;
    HpackCodec enc;
    HpackCodec dec;
};

bool read_exact_h2(const H2ReadFn& read_fn, uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read_fn(dst + got, n - got);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

H2ExchangeResult h2_perform_stream(H2ConnState& conn,
                                   const H2HeaderList& req_headers,
                                   const uint8_t* req_body, size_t req_body_len,
                                   const H2ReadFn& read_fn, const H2WriteFn& write_fn,
                                   bool& out_can_reuse) {
    out_can_reuse = false;
    H2ExchangeResult res;
    if (!read_fn || !write_fn) {
        res.error = "Invalid HTTP/2 transport";
        return res;
    }

    // 1. Send client connection preface + initial SETTINGS + connection WINDOW_UPDATE once per connection
    if (!conn.preface_sent) {
        if (!write_fn(reinterpret_cast<const uint8_t*>(kHttp2ClientPreface.data()), kHttp2ClientPreface.size())) {
            res.error = "Failed to send HTTP/2 preface";
            return res;
        }
        H2Frame cli_settings;
        cli_settings.type = H2FrameType::Settings;
        cli_settings.payload.resize(12);
        abi::wr_be16(cli_settings.payload.data() + 0, 0x0002u);
        abi::wr_be32(cli_settings.payload.data() + 2, 0u);
        abi::wr_be16(cli_settings.payload.data() + 6, 0x0004u);
        abi::wr_be32(cli_settings.payload.data() + 8, 1048576u);
        auto sf = h2_encode_frame(cli_settings);
        if (!write_fn(sf.data(), sf.size())) {
            res.error = "Failed to send HTTP/2 SETTINGS";
            return res;
        }
        H2Frame cwu;
        cwu.type = H2FrameType::WindowUpdate;
        cwu.stream_id = 0;
        cwu.payload.resize(4);
        abi::wr_be32(cwu.payload.data(), 1048576u - 65535u);
        auto cwuf = h2_encode_frame(cwu);
        if (!write_fn(cwuf.data(), cwuf.size())) {
            res.error = "Failed to send HTTP/2 WINDOW_UPDATE";
            return res;
        }
        conn.preface_sent = true;
    }

    // 2. Encode and send HEADERS on next odd client stream ID (+ optional DATA)
    const uint32_t sid = conn.next_stream_id;
    conn.next_stream_id += 2;

    H2Frame hdr_frame;
    hdr_frame.type = H2FrameType::Headers;
    hdr_frame.stream_id = sid;
    hdr_frame.flags = h2_flags::kEndHeaders | (req_body_len == 0 ? h2_flags::kEndStream : 0);
    conn.enc.encode(req_headers, hdr_frame.payload);
    auto hf = h2_encode_frame(hdr_frame);
    if (!write_fn(hf.data(), hf.size())) {
        res.error = "Failed to send HTTP/2 HEADERS";
        return res;
    }
    if (req_body && req_body_len > 0) {
        size_t off = 0;
        while (off < req_body_len) {
            size_t chunk = std::min<size_t>(req_body_len - off, 16384u);
            H2Frame df;
            df.type = H2FrameType::Data;
            df.stream_id = sid;
            df.flags = (off + chunk == req_body_len) ? h2_flags::kEndStream : 0;
            df.payload.assign(req_body + off, req_body + off + chunk);
            auto enc_df = h2_encode_frame(df);
            if (!write_fn(enc_df.data(), enc_df.size())) {
                res.error = "Failed to send HTTP/2 DATA";
                return res;
            }
            off += chunk;
        }
    }

    // 3. Receive frames until stream `sid` END_STREAM (or error / GOAWAY)
    std::vector<uint8_t> hdr_block;
    bool stream_ended = false;
    bool saw_goaway = false;
    uint32_t pending_window_stream = 0;

    while (!stream_ended) {
        uint8_t fh[9];
        if (!read_exact_h2(read_fn, fh, 9)) {
            if (res.status == 0) res.error = "Unexpected EOF in HTTP/2 stream";
            break;
        }
        const uint32_t plen = (static_cast<uint32_t>(fh[0]) << 16) |
                              (static_cast<uint32_t>(fh[1]) << 8) |
                              static_cast<uint32_t>(fh[2]);
        if (plen > (16u << 20)) {
            res.error = "HTTP/2 frame too large";
            break;
        }
        H2Frame f;
        f.type = static_cast<H2FrameType>(fh[3]);
        f.flags = fh[4];
        f.stream_id = abi::rd_be32(fh + 5) & 0x7FFFFFFFu;
        f.payload.resize(plen);
        if (plen > 0 && !read_exact_h2(read_fn, f.payload.data(), plen)) {
            res.error = "Truncated HTTP/2 frame payload";
            break;
        }

        if (f.type == H2FrameType::Settings) {
            if ((f.flags & h2_flags::kAck) == 0) {
                for (size_t off = 0; off + 6 <= f.payload.size(); off += 6) {
                    uint16_t set_id = abi::rd_be16(f.payload.data() + off);
                    uint32_t sval = abi::rd_be32(f.payload.data() + off + 2);
                    if (set_id == 0x0001u) conn.enc.set_max_table_size(std::min<size_t>(sval, 65536u));
                }
                H2Frame ack;
                ack.type = H2FrameType::Settings;
                ack.flags = h2_flags::kAck;
                auto af = h2_encode_frame(ack);
                if (!write_fn(af.data(), af.size())) { saw_goaway = true; break; }
            }
        } else if (f.type == H2FrameType::Ping) {
            if ((f.flags & h2_flags::kAck) == 0 && f.payload.size() == 8) {
                H2Frame pong = f;
                pong.flags = h2_flags::kAck;
                auto pf = h2_encode_frame(pong);
                if (!write_fn(pf.data(), pf.size())) { saw_goaway = true; break; }
            }
        } else if (f.type == H2FrameType::GoAway) {
            saw_goaway = true;
            if (res.status == 0) res.error = "HTTP/2 GOAWAY";
            break;
        } else if (f.stream_id == sid) {
            if (f.type == H2FrameType::RstStream) {
                res.error = "HTTP/2 RST_STREAM";
                break;
            } else if (f.type == H2FrameType::Headers || f.type == H2FrameType::Continuation) {
                size_t start = 0;
                size_t end = f.payload.size();
                if (f.type == H2FrameType::Headers) {
                    uint8_t pad = 0;
                    if (f.flags & h2_flags::kPadded) {
                        if (start < end) pad = f.payload[start++];
                    }
                    if (f.flags & h2_flags::kPriority) {
                        start = (start + 5 <= end) ? (start + 5) : end;
                    }
                    if (pad <= end - start) end -= pad;
                    else end = start;
                }
                if (start < end) {
                    hdr_block.insert(hdr_block.end(),
                                     f.payload.begin() + static_cast<ptrdiff_t>(start),
                                     f.payload.begin() + static_cast<ptrdiff_t>(end));
                }
                if (f.flags & h2_flags::kEndHeaders) {
                    H2HeaderList decoded;
                    if (!conn.dec.decode(hdr_block.data(), hdr_block.size(), decoded)) {
                        res.error = "HPACK decode failed";
                        break;
                    }
                    if (res.status >= 100 && res.status < 200) {
                        res.status = 0;
                        res.headers.clear();
                    }
                    for (auto& kv : decoded) {
                        if (kv.first == ":status") {
                            res.status = std::atoi(kv.second.c_str());
                        } else {
                            res.headers.push_back(std::move(kv));
                        }
                    }
                    hdr_block.clear();
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            } else if (f.type == H2FrameType::Data) {
                size_t start = 0;
                size_t end = f.payload.size();
                if (f.flags & h2_flags::kPadded) {
                    uint8_t pad = (start < end) ? f.payload[start++] : 0;
                    if (pad <= end - start) end -= pad;
                    else end = start;
                }
                if (start < end) {
                    res.body.insert(res.body.end(),
                                    f.payload.begin() + static_cast<ptrdiff_t>(start),
                                    f.payload.begin() + static_cast<ptrdiff_t>(end));
                }
                // RFC 9113 §6.9: flow control counts full DATA frame payload (including padding)
                if (plen > 0) {
                    conn.pending_window_conn += plen;
                    pending_window_stream += plen;
                    if (conn.pending_window_conn >= 65536u) {
                        H2Frame wu;
                        wu.type = H2FrameType::WindowUpdate;
                        wu.stream_id = 0;
                        wu.payload.resize(4);
                        abi::wr_be32(wu.payload.data(), conn.pending_window_conn);
                        auto w0 = h2_encode_frame(wu);
                        if (!write_fn(w0.data(), w0.size())) { saw_goaway = true; break; }
                        conn.pending_window_conn = 0;
                    }
                    if (pending_window_stream >= 65536u && (f.flags & h2_flags::kEndStream) == 0) {
                        H2Frame wu;
                        wu.type = H2FrameType::WindowUpdate;
                        wu.stream_id = sid;
                        wu.payload.resize(4);
                        abi::wr_be32(wu.payload.data(), pending_window_stream);
                        auto w1 = h2_encode_frame(wu);
                        if (!write_fn(w1.data(), w1.size())) { saw_goaway = true; break; }
                        pending_window_stream = 0;
                    }
                }
                if (f.flags & h2_flags::kEndStream) stream_ended = true;
            }
        } else if (f.type == H2FrameType::Headers || f.type == H2FrameType::Continuation || f.type == H2FrameType::PushPromise) {
            // Unexpected header block on another stream could desync HPACK state; do not reuse
            saw_goaway = true;
        }
    }

    out_can_reuse = stream_ended && res.error.empty() && !saw_goaway &&
                    hdr_block.empty() && conn.next_stream_id < 199u;
    return res;
}

void set_sock_timeout_ms(int fd, int ms) {
    if (fd < 0) return;
#if defined(SO_RCVTIMEO) && defined(SO_SNDTIMEO)
    int clamped = ms < 1 ? 1 : ms;
    struct timeval tv{};
    tv.tv_sec = clamped / 1000;
    tv.tv_usec = (clamped % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#else
    (void)ms;
#endif
}

int connect_tcp(const std::string& host, uint16_t port, std::string& error, int timeout_ms = 5000) {
#ifdef BRWSR_KRNL
    (void)timeout_ms;
    struct hostent* he = ::gethostbyname(host.c_str());
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
        error = "DNS resolution failed for " + host;
        return -1;
    }
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        error = "TCP socket creation failed";
        return -1;
    }
    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = abi::cpu_to_be16(port);
    std::memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&sa), sizeof(sa)) != 0) {
        ::close(fd);
        error = "TCP connect failed to " + host + ":" + std::to_string(port);
        return -1;
    }
    return fd;
#else
    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    std::string port_s = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        error = "DNS resolution failed for " + host;
        return -1;
    }
    const int64_t deadline_ms = monotonic_ms() + timeout_ms;
    int fd = -1;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        int rem_ms = static_cast<int>(deadline_ms - monotonic_ms());
        if (rem_ms <= 0) break;
        int attempt_ms = p->ai_next ? std::min(rem_ms, 2000) : rem_ms;

        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;

        set_sock_timeout_ms(fd, timeout_ms);

        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int cr = ::connect(fd, p->ai_addr, p->ai_addrlen);
        bool connected = (cr == 0);
        if (!connected && errno == EINPROGRESS) {
            struct pollfd pfd{fd, POLLOUT, 0};
            if (::poll(&pfd, 1, attempt_ms) > 0 && (pfd.revents & POLLOUT)) {
                int so_err = 0;
                socklen_t sl = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0)
                    connected = true;
            }
        }
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags);
        if (connected) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) error = "TCP connect failed to " + host + ":" + port_s;
    return fd;
#endif
}

} // namespace

struct HttpClient::ConnPool {
    struct Entry {
        std::string origin_key;
        int fd = -1;
        std::unique_ptr<TlsStream> tls;
        std::unique_ptr<H2ConnState> h2;
        int64_t last_used_ms = 0;
    };

    static constexpr size_t kMaxTotal = 24;
    static constexpr size_t kMaxPerOrigin = 8;
    static constexpr int64_t kIdleTtlMs = 25000;
    static constexpr int64_t kFailTtlMs = 15000;

    std::vector<Entry> conns;
    std::unordered_map<std::string, int64_t> failed_origins;
    std::unordered_set<std::string> known_good_origins;
#ifndef BRWSR_KRNL
    std::mutex mu;
#endif

    static bool is_local_host(std::string_view host) {
        return ascii_ieq(host, "localhost") || host == "127.0.0.1" || host == "::1" || host == "0.0.0.0";
    }

    static void close_entry(Entry& e) {
        if (e.fd >= 0) set_sock_timeout_ms(e.fd, 100);
        if (e.tls) { e.tls->close(); e.tls.reset(); }
        e.h2.reset();
        if (e.fd >= 0) { ::close(e.fd); e.fd = -1; }
    }

    ~ConnPool() {
        for (auto& e : conns) close_entry(e);
        conns.clear();
    }

    bool is_recently_failed(const std::string& origin) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        auto it = failed_origins.find(origin);
        if (it == failed_origins.end()) return false;
        if (monotonic_ms() >= it->second) {
            failed_origins.erase(it);
            return false;
        }
        return true;
    }

    void mark_succeeded(const std::string& origin) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        failed_origins.erase(origin);
        if (known_good_origins.size() > 512) known_good_origins.clear();
        known_good_origins.insert(origin);
    }

    void mark_failed(const std::string& origin, std::string_view host) {
        if (is_local_host(host)) return;
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        if (known_good_origins.count(origin)) return;
        if (failed_origins.size() > 256) failed_origins.clear();
        failed_origins[origin] = monotonic_ms() + kFailTtlMs;
    }

    void clear_failed() {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        failed_origins.clear();
        known_good_origins.clear();
    }

    bool acquire(const std::string& origin, int& out_fd, std::unique_ptr<TlsStream>& out_tls,
                 std::unique_ptr<H2ConnState>& out_h2) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        const int64_t now = monotonic_ms();
        // Evict expired idle entries
        for (size_t i = 0; i < conns.size();) {
            if ((now - conns[i].last_used_ms) > kIdleTtlMs || conns[i].fd < 0) {
                close_entry(conns[i]);
                conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
        // Prefer most recently used connection for this origin
        for (size_t i = conns.size(); i-- > 0;) {
            if (conns[i].origin_key != origin) continue;
            Entry e = std::move(conns[i]);
            conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
#ifndef BRWSR_KRNL
            struct pollfd pfd{e.fd, POLLIN | POLLERR | POLLHUP, 0};
            int pr = ::poll(&pfd, 1, 0);
            if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                close_entry(e);
                continue;
            }
            if (pr > 0 && (pfd.revents & POLLIN)) {
                if (!e.h2) {
                    // HTTP/1.1 keep-alive socket has unexpected readable data or EOF (FIN); discard
                    close_entry(e);
                    continue;
                }
                uint8_t peek_b = 0;
                ssize_t pk = ::recv(e.fd, &peek_b, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pk <= 0) {
                    close_entry(e);
                    continue;
                }
            }
#endif
            out_fd = e.fd;
            out_tls = std::move(e.tls);
            out_h2 = std::move(e.h2);
            e.fd = -1;
            return true;
        }
        return false;
    }

    void release(const std::string& origin, int fd, std::unique_ptr<TlsStream> tls,
                 std::unique_ptr<H2ConnState> h2 = nullptr) {
        if (fd < 0) {
            if (tls) tls->close();
            return;
        }
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(mu);
#endif
        size_t per_origin = 0;
        for (const auto& e : conns) {
            if (e.origin_key == origin) ++per_origin;
        }
        if (per_origin >= kMaxPerOrigin) {
            for (size_t i = 0; i < conns.size(); ++i) {
                if (conns[i].origin_key == origin) {
                    close_entry(conns[i]);
                    conns.erase(conns.begin() + static_cast<ptrdiff_t>(i));
                    break;
                }
            }
        }
        while (conns.size() >= kMaxTotal) {
            close_entry(conns.front());
            conns.erase(conns.begin());
        }
        Entry e;
        e.origin_key = origin;
        e.fd = fd;
        e.tls = std::move(tls);
        e.h2 = std::move(h2);
        e.last_used_ms = monotonic_ms();
        conns.push_back(std::move(e));
    }
};

bool parse_http_date(std::string_view date_str, int64_t& out_epoch) {
    std::string_view s = trim_view(date_str);
    if (s.empty()) return false;

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;

    size_t comma = s.find(',');
    if (comma != std::string_view::npos) {
        // IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT") or RFC 850 ("Sunday, 06-Nov-94 08:49:37 GMT")
        std::string_view rest = trim_view(s.substr(comma + 1));
        auto toks = split_ws(rest);
        if (toks.size() < 2) return false;

        if (toks[0].find('-') != std::string_view::npos) {
            // DD-Mon-YY or DD-Mon-YYYY
            std::string_view dpart = toks[0];
            size_t d1 = dpart.find('-');
            size_t d2 = (d1 == std::string_view::npos) ? std::string_view::npos : dpart.find('-', d1 + 1);
            if (d1 == std::string_view::npos || d2 == std::string_view::npos) return false;
            if (!parse_int(dpart.substr(0, d1), day)) return false;
            month = parse_month_name(dpart.substr(d1 + 1, d2 - d1 - 1));
            std::string_view ysv = dpart.substr(d2 + 1);
            if (!parse_int(ysv, year)) return false;
            if (ysv.size() == 2) year += (year >= 70) ? 1900 : 2000;
            if (!parse_hms(toks[1], hour, minute, second)) return false;
        } else {
            // DD Mon YYYY HH:MM:SS GMT
            if (toks.size() < 4) return false;
            if (!parse_int(toks[0], day)) return false;
            month = parse_month_name(toks[1]);
            if (!parse_int(toks[2], year)) return false;
            if (toks[2].size() == 2) year += (year >= 70) ? 1900 : 2000;
            if (!parse_hms(toks[3], hour, minute, second)) return false;
        }
    } else {
        // ANSI C asctime: "Sun Nov  6 08:49:37 1994"
        auto toks = split_ws(s);
        if (toks.size() < 5) return false;
        month = parse_month_name(toks[1]);
        if (!parse_int(toks[2], day)) return false;
        if (!parse_hms(toks[3], hour, minute, second)) return false;
        if (!parse_int(toks[4], year)) return false;
    }

    if (year < 1601 || month < 1 || month > 12 || day < 1 || day > 31) return false;
    const int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    out_epoch = days * 86400LL + static_cast<int64_t>(hour) * 3600LL +
                static_cast<int64_t>(minute) * 60LL + static_cast<int64_t>(second);
    return true;
}

std::string HttpClient::default_cache_dir() {
#ifndef BRWSR_KRNL
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0') {
        return std::string(xdg) + "/brwsr/http";
    }
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        return std::string(home) + "/.cache/brwsr/http";
    }
#endif
    return {};
}

void HttpClient::set_cache_dir(std::string dir) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
    _cache_dir = std::move(dir);
    if (!_cache_dir.empty()) mkdir_p(_cache_dir);
#else
    _cache_dir = std::move(dir);
#endif
}

bool HttpClient::load_disk_cache(const std::string& key, CacheEntry& out) const {
#ifndef BRWSR_KRNL
    if (_cache_dir.empty()) return false;
    std::string fpath = _cache_dir + "/" + sha256_hex(key) + ".cache";
    FILE* fp = std::fopen(fpath.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 29 || sz > static_cast<long>(16u << 20)) {
        std::fclose(fp);
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    size_t got = std::fread(buf.data(), 1, buf.size(), fp);
    std::fclose(fp);
    if (got != buf.size()) return false;
    if (std::memcmp(buf.data(), "BHC1", 4) != 0) return false;

    size_t pos = 4;
    uint32_t st = 0, hcount = 0;
    uint64_t stored_u = 0, expires_u = 0, body_len = 0;
    if (!read_be32(buf.data(), buf.size(), pos, st) ||
        !read_be64(buf.data(), buf.size(), pos, stored_u) ||
        !read_be64(buf.data(), buf.size(), pos, expires_u) ||
        pos >= buf.size()) {
        return false;
    }
    uint8_t flags = buf[pos++];
    std::string final_url_s, content_type;
    if (!read_lstr(buf.data(), buf.size(), pos, final_url_s) ||
        !read_lstr(buf.data(), buf.size(), pos, content_type) ||
        !read_be32(buf.data(), buf.size(), pos, hcount) || hcount > 64) {
        return false;
    }
    auto resp = std::make_shared<HttpResponse>();
    resp->status = static_cast<int>(st);
    resp->final_url = Url::parse(final_url_s);
    resp->content_type = std::move(content_type);
    for (uint32_t i = 0; i < hcount; ++i) {
        std::string hk, hv;
        if (!read_lstr(buf.data(), buf.size(), pos, hk) ||
            !read_lstr(buf.data(), buf.size(), pos, hv)) {
            return false;
        }
        resp->headers[std::move(hk)] = std::move(hv);
    }
    if (!read_be64(buf.data(), buf.size(), pos, body_len) || body_len > buf.size() - pos) {
        return false;
    }
    resp->body.assign(buf.begin() + static_cast<ptrdiff_t>(pos),
                      buf.begin() + static_cast<ptrdiff_t>(pos + body_len));

    out.response = std::move(resp);
    out.stored_epoch = static_cast<int64_t>(stored_u);
    out.expires_epoch = static_cast<int64_t>(expires_u);
    out.must_revalidate = (flags & 1u) != 0;
    return true;
#else
    (void)key;
    (void)out;
    return false;
#endif
}

void HttpClient::save_disk_cache(const std::string& key, const CacheEntry& entry) const {
#ifndef BRWSR_KRNL
    if (_cache_dir.empty() || !entry.response) return;
    const HttpResponse& r = *entry.response;
    if (!r.ok() || r.body.size() >= (8u << 20)) return;

    static constexpr const char* kPersistHeaders[] = {
        "etag", "last-modified", "cache-control", "content-type", "expires", "date", "vary", "alt-svc"
    };
    std::vector<std::pair<std::string, std::string>> hdrs;
    for (const char* hk : kPersistHeaders) {
        auto it = r.headers.find(hk);
        if (it != r.headers.end()) hdrs.emplace_back(it->first, it->second);
    }

    std::vector<uint8_t> buf;
    buf.reserve(128 + r.body.size());
    buf.insert(buf.end(), {'B', 'H', 'C', '1'});
    append_be32(buf, static_cast<uint32_t>(r.status));
    append_be64(buf, static_cast<uint64_t>(entry.stored_epoch));
    append_be64(buf, static_cast<uint64_t>(entry.expires_epoch));
    buf.push_back(entry.must_revalidate ? 1u : 0u);
    append_lstr(buf, r.final_url.str());
    append_lstr(buf, r.content_type);
    append_be32(buf, static_cast<uint32_t>(hdrs.size()));
    for (const auto& kv : hdrs) {
        append_lstr(buf, kv.first);
        append_lstr(buf, kv.second);
    }
    append_be64(buf, static_cast<uint64_t>(r.body.size()));
    buf.insert(buf.end(), r.body.begin(), r.body.end());

    std::string fpath = _cache_dir + "/" + sha256_hex(key) + ".cache";
    atomic_write_file(fpath, buf.data(), buf.size(), 0600);
#else
    (void)key;
    (void)entry;
#endif
}

void HttpClient::record_alt_svc(const Url& url, std::string_view alt_svc_hdr) {
    if (!url.valid || (url.scheme != "http" && url.scheme != "https")) return;
    AltSvcEndpoint ep;
    bool ok = parse_alt_svc_h3(alt_svc_hdr, ep);
    std::string origin = url.origin();
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
    if (ep.clear) {
        _alt_svc_h3.erase(origin);
    } else if (ok) {
        if (ep.host.empty()) ep.host = ascii_lower(url.host);
        if (_alt_svc_h3.size() > 256) _alt_svc_h3.clear();
        _alt_svc_h3[origin] = std::move(ep);
    }
}

bool HttpClient::get_alt_svc_h3(const Url& url, AltSvcEndpoint& out) const {
    if (!url.valid) return false;
    std::string origin = url.origin();
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
    auto it = _alt_svc_h3.find(origin);
    if (it == _alt_svc_h3.end()) return false;
    out = it->second;
    return true;
}

HttpClient::HttpClient() : _pool(std::make_unique<ConnPool>()) {}

HttpClient::~HttpClient() {
#ifndef BRWSR_KRNL
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        _async_stop = true;
        _async_queue.clear();
    }
    _async_cv.notify_all();
    for (auto& th : _async_workers) {
        if (th.joinable()) th.join();
    }
    _async_workers.clear();
#endif
    _pool.reset();
}

void HttpClient::clear_cache() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
    _cache.clear();
    if (_pool) _pool->clear_failed();
}

#ifndef BRWSR_KRNL
void HttpClient::ensure_async_workers_locked() {
    if (!_async_workers.empty()) return;
    constexpr int kAsyncWorkers = 4;
    _async_workers.reserve(kAsyncWorkers);
    for (int i = 0; i < kAsyncWorkers; ++i) {
        _async_workers.emplace_back([this]() { async_worker_loop(); });
    }
}

void HttpClient::async_worker_loop() {
    for (;;) {
        PendingAsync job;
        {
            std::unique_lock<std::mutex> lk(_async_mu);
            _async_cv.wait(lk, [this]() { return _async_stop || !_async_queue.empty(); });
            if (_async_stop && _async_queue.empty()) return;
            job = std::move(_async_queue.front());
            _async_queue.pop_front();
        }
        HttpResponse resp = send(job.req, job.max_redirects);
        {
            std::lock_guard<std::mutex> lk(_async_mu);
            if (!_async_stop) {
                _async_done.push_back(CompletedFetch{job.id, std::move(job.req), std::move(resp)});
            }
        }
        _async_inflight.fetch_sub(1, std::memory_order_release);
    }
}
#endif

uint64_t HttpClient::enqueue_async(const HttpRequest& req, int max_redirects) {
#ifndef BRWSR_KRNL
    const uint64_t id = _next_async_id.fetch_add(1, std::memory_order_relaxed);
    _async_inflight.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(_async_mu);
        ensure_async_workers_locked();
        _async_queue.push_back(PendingAsync{id, req, max_redirects});
    }
    _async_cv.notify_one();
    return id;
#else
    const uint64_t id = _next_async_id++;
    HttpResponse resp = send(req, max_redirects);
    _async_done.push_back(CompletedFetch{id, req, std::move(resp)});
    return id;
#endif
}

uint64_t HttpClient::fetch_async(const Url& url, int max_redirects, bool xhr) {
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.xhr = xhr;
    return enqueue_async(req, max_redirects);
}

size_t HttpClient::poll_completed(std::vector<CompletedFetch>& out) {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_async_mu);
#endif
    const size_t n = _async_done.size();
    if (n == 0) return 0;
    out.reserve(out.size() + n);
    for (auto& item : _async_done) out.push_back(std::move(item));
    _async_done.clear();
    return n;
}

bool HttpClient::has_pending_async() const {
#ifndef BRWSR_KRNL
    if (_async_inflight.load(std::memory_order_acquire) > 0) return true;
    std::lock_guard<std::mutex> lk(_async_mu);
    return !_async_done.empty();
#else
    return !_async_done.empty();
#endif
}

void HttpClient::cancel_pending_async() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_async_mu);
    const size_t dropped = _async_queue.size();
    _async_queue.clear();
    _async_done.clear();
    if (dropped > 0) _async_inflight.fetch_sub(dropped, std::memory_order_acq_rel);
#else
    _async_queue.clear();
    _async_done.clear();
#endif
}

HttpResponse HttpClient::fetch(std::string_view url_str, int max_redirects) {
    return fetch(Url::parse(url_str), max_redirects, false);
}

HttpResponse HttpClient::fetch(const Url& url, int max_redirects, bool xhr) {
    if (!url.valid) {
        HttpResponse r;
        r.error = "Invalid URL";
        return r;
    }
    const std::string key = xhr ? ("xhr:" + url.str()) : url.str();
    const bool is_http = (url.scheme == "http" || url.scheme == "https");

    CacheEntry cached;
    bool has_cached = false;
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        auto it = _cache.find(key);
        if (it != _cache.end() && it->second.response) {
            cached = it->second;
            has_cached = true;
        }
    }
    if (!has_cached && is_http) {
        CacheEntry disk_entry;
        bool loaded = false;
        {
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> lk(_cache_mu);
#endif
            loaded = load_disk_cache(key, disk_entry);
            if (loaded) {
                if (_cache.size() >= 256) _cache.clear();
                _cache[key] = disk_entry;
            }
        }
        if (loaded && disk_entry.response) {
            cached = std::move(disk_entry);
            has_cached = true;
        }
    }

    const int64_t now = current_epoch_sec();
    if (has_cached && cached.response) {
        const bool fresh = !cached.must_revalidate &&
                           (cached.expires_epoch == 0 || (cached.expires_epoch > 0 && now < cached.expires_epoch));
        if (fresh) return *cached.response;

        // Conditional revalidation using ETag / Last-Modified if present
        std::vector<std::pair<std::string, std::string>> cond_hdrs;
        if (auto et = cached.response->headers.find("etag"); et != cached.response->headers.end() && !et->second.empty()) {
            cond_hdrs.emplace_back("If-None-Match", et->second);
        }
        if (auto lm = cached.response->headers.find("last-modified"); lm != cached.response->headers.end() && !lm->second.empty()) {
            cond_hdrs.emplace_back("If-Modified-Since", lm->second);
        }
        if (is_http && !cond_hdrs.empty()) {
            HttpResponse reval = fetch_uncached(url, max_redirects, xhr, "GET", &cond_hdrs, {});
            if (reval.status == 304 && reval.error.empty()) {
                HttpResponse merged = *cached.response;
                for (const auto& kv : reval.headers) {
                    merged.headers[kv.first] = kv.second;
                }
                if (auto ct = merged.headers.find("content-type"); ct != merged.headers.end() && !ct->second.empty()) {
                    merged.content_type = ct->second;
                }
                const int64_t now2 = current_epoch_sec();
                bool cacheable = false;
                int64_t exp_ep = 0;
                bool must_reval = false;
                analyze_cache_headers(merged, now2, cacheable, exp_ep, must_reval);
                if (cacheable) {
                    CacheEntry refreshed;
                    refreshed.response = std::make_shared<HttpResponse>(merged);
                    refreshed.stored_epoch = now2;
                    refreshed.expires_epoch = exp_ep;
                    refreshed.must_revalidate = must_reval;
#ifndef BRWSR_KRNL
                    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
                    if (_cache.size() >= 256) _cache.clear();
                    _cache[key] = refreshed;
                    save_disk_cache(key, refreshed);
                }
                return merged;
            }
            // Fall through to store/return full response from revalidation attempt
            if (url.scheme != "about") {
                const int64_t now2 = current_epoch_sec();
                bool cacheable = false;
                int64_t exp_ep = 0;
                bool must_reval = false;
                analyze_cache_headers(reval, now2, cacheable, exp_ep, must_reval);
                if (cacheable) {
                    CacheEntry entry;
                    entry.response = std::make_shared<HttpResponse>(reval);
                    entry.stored_epoch = now2;
                    entry.expires_epoch = exp_ep;
                    entry.must_revalidate = must_reval;
#ifndef BRWSR_KRNL
                    std::lock_guard<std::mutex> lk(_cache_mu);
#endif
                    if (_cache.size() >= 256) _cache.clear();
                    _cache[key] = entry;
                    save_disk_cache(key, entry);
                }
            }
            return reval;
        }
    }

    HttpResponse r = fetch_uncached(url, max_redirects, xhr);
    if (url.scheme != "about") {
        const int64_t now2 = current_epoch_sec();
        bool cacheable = false;
        int64_t exp_ep = 0;
        bool must_reval = false;
        analyze_cache_headers(r, now2, cacheable, exp_ep, must_reval);
        if (cacheable) {
            CacheEntry entry;
            entry.response = std::make_shared<HttpResponse>(r);
            entry.stored_epoch = now2;
            entry.expires_epoch = exp_ep;
            entry.must_revalidate = must_reval;
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> lk(_cache_mu);
#endif
            if (_cache.size() >= 256) _cache.clear();
            _cache[key] = entry;
            if (is_http) save_disk_cache(key, entry);
        }
    }
    return r;
}

HttpResponse HttpClient::send(const HttpRequest& req, int max_redirects) {
    if (!req.url.valid) {
        HttpResponse r;
        r.error = "Invalid URL";
        return r;
    }
    std::string meth = req.method.empty() ? std::string("GET") : req.method;
    for (char& c : meth) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    if (meth == "GET" && req.headers.empty() && req.body.empty()) {
        return fetch(req.url, max_redirects, req.xhr);
    }
    return fetch_uncached(req.url, max_redirects, req.xhr, meth, &req.headers, req.body);
}

HttpResponse HttpClient::send_cors(const HttpRequest& req, std::string_view page_origin,
                                   bool credentials, int max_redirects) {
    if (!req.url.valid) {
        HttpResponse r;
        r.error = "Invalid URL";
        return r;
    }
    std::string target_origin = req.url.origin();
    std::string_view orig = trim_view(page_origin);
    if (!orig.empty() && ascii_ieq(target_origin, orig)) {
        return send(req, max_redirects);
    }

    std::string meth = req.method.empty() ? std::string("GET") : req.method;
    for (char& c : meth) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));

    // Collect non-simple request header names for preflight
    std::vector<std::string> non_simple_hdrs;
    for (const auto& kv : req.headers) {
        if (!cors_is_simple_header(kv.first, kv.second)) {
            std::string lh = ascii_lower(trim_view(kv.first));
            if (std::find(non_simple_hdrs.begin(), non_simple_hdrs.end(), lh) == non_simple_hdrs.end()) {
                non_simple_hdrs.push_back(std::move(lh));
            }
        }
    }
    std::sort(non_simple_hdrs.begin(), non_simple_hdrs.end());

    // Fetch Standard: issue OPTIONS preflight for non-simple cross-origin requests
    if (!cors_is_simple_request(meth, req.headers)) {
        std::vector<std::pair<std::string, std::string>> pre_hdrs;
        pre_hdrs.emplace_back("Origin", std::string(orig));
        pre_hdrs.emplace_back("Access-Control-Request-Method", meth);
        if (!non_simple_hdrs.empty()) {
            std::string joined;
            for (size_t i = 0; i < non_simple_hdrs.size(); ++i) {
                if (i) joined += ", ";
                joined += non_simple_hdrs[i];
            }
            pre_hdrs.emplace_back("Access-Control-Request-Headers", std::move(joined));
        }
        // Preflight never sends cookies and never follows redirects (Fetch §4.9)
        HttpResponse pre_res = fetch_uncached(req.url, 0, true, "OPTIONS", &pre_hdrs, {}, false, false);
        if (!cors_check_preflight(pre_res, orig, meth, non_simple_hdrs, credentials)) {
            HttpResponse blocked;
            blocked.final_url = req.url;
            blocked.error = "CORS preflight rejected";
            return blocked;
        }
    }

    std::vector<std::pair<std::string, std::string>> actual_hdrs = req.headers;
    bool has_origin = false;
    for (const auto& kv : actual_hdrs) {
        if (ascii_ieq(kv.first, "origin")) { has_origin = true; break; }
    }
    if (!has_origin && !orig.empty()) {
        actual_hdrs.emplace_back("Origin", std::string(orig));
    }

    Url orig_url = Url::parse(orig);
    const bool same_site = urls_same_site(orig_url, req.url);
    HttpResponse res = fetch_uncached(req.url, max_redirects, true, meth, &actual_hdrs, req.body,
                                      credentials, same_site);
    if (!cors_check_response(res, orig, credentials)) {
        HttpResponse blocked;
        blocked.final_url = res.final_url.valid ? res.final_url : req.url;
        blocked.error = "CORS blocked: Access-Control-Allow-Origin check failed";
        return blocked;
    }
    return res;
}

HttpResponse HttpClient::follow_redirect(const Url& from_url, int status, std::string_view location,
                                         int redirects_left, bool xhr, std::string_view method,
                                         const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                         std::string_view req_body,
                                         bool send_cookies,
                                         bool is_same_site) {
    Url next = Url::resolve(from_url, location);
    if (!next.valid) return HttpResponse{};
    // Security: never allow http(s) redirects to transition into file:// or other non-HTTP schemes
    if ((from_url.scheme == "http" || from_url.scheme == "https") &&
        next.scheme != "http" && next.scheme != "https") {
        HttpResponse blocked;
        blocked.final_url = from_url;
        blocked.error = "Blocked cross-scheme redirect";
        return blocked;
    }

    // RFC 9110 §15.4.8 (307) & §15.4.9 (308): preserve exact method and request body.
    // RFC 9110 §15.4.4 (303): change to GET unless HEAD, dropping body.
    // RFC 9110 §15.4.2/3 (301/302): change POST to GET, dropping body; preserve other methods.
    std::string next_meth(method.empty() ? std::string_view("GET") : method);
    bool drop_body = false;
    if (status == 307 || status == 308) {
        drop_body = false;
    } else if (status == 303) {
        if (!ascii_ieq(next_meth, "HEAD")) next_meth = "GET";
        drop_body = true;
    } else if (status == 301 || status == 302) {
        if (ascii_ieq(next_meth, "POST")) {
            next_meth = "GET";
            drop_body = true;
        }
    }

    const bool cross_origin = !ascii_ieq(from_url.scheme, next.scheme) ||
                              !ascii_ieq(from_url.host, next.host) ||
                              from_url.effective_port() != next.effective_port();

    std::vector<std::pair<std::string, std::string>> filtered_hdrs;
    const std::vector<std::pair<std::string, std::string>>* fwd_hdrs = extra_headers;
    if (extra_headers && (drop_body || cross_origin)) {
        filtered_hdrs.reserve(extra_headers->size());
        for (const auto& kv : *extra_headers) {
            std::string lk = ascii_lower(kv.first);
            if (drop_body && (lk == "content-type" || lk == "content-length" || lk == "content-encoding")) continue;
            if (cross_origin && (lk == "authorization" || lk == "cookie")) continue;
            filtered_hdrs.push_back(kv);
        }
        fwd_hdrs = &filtered_hdrs;
    }

    const bool next_same_site = is_same_site && urls_same_site(from_url, next);
    return fetch_uncached(next, redirects_left - 1, xhr, next_meth, fwd_hdrs,
                          drop_body ? std::string_view{} : req_body, send_cookies, next_same_site);
}

HttpResponse HttpClient::fetch_uncached(const Url& url, int max_redirects, bool xhr,
                                        std::string_view method,
                                        const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                        std::string_view req_body,
                                        bool send_cookies,
                                        bool is_same_site) {
    if (url.scheme == "about") return fetch_about(url);
    if (url.scheme == "data") return fetch_data(url);
    if (url.scheme == "file") return fetch_file(url);
    if (url.scheme == "http" || url.scheme == "https")
        return fetch_http(url, max_redirects, xhr, method, extra_headers, req_body, send_cookies, is_same_site);

    HttpResponse r;
    r.final_url = url;
    r.error = "Unsupported URL scheme: " + url.scheme;
    return r;
}

std::unordered_map<std::string, HttpResponse> HttpClient::fetch_batch(const std::vector<Url>& urls, int max_concurrency, bool xhr) {
    std::unordered_map<std::string, HttpResponse> out;
    std::vector<std::pair<std::string, std::shared_ptr<const HttpResponse>>> hits;
    std::vector<Url> todo;
    const int64_t now = current_epoch_sec();
    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_cache_mu);
#endif
        for (const auto& u : urls) {
            if (!u.valid) continue;
            std::string key = u.str();
            std::string ckey = xhr ? ("xhr:" + key) : key;
            if (out.find(key) != out.end()) continue;
            auto cit = _cache.find(ckey);
            if (cit != _cache.end() && cit->second.response) {
                const bool fresh = !cit->second.must_revalidate &&
                                   (cit->second.expires_epoch == 0 || (cit->second.expires_epoch > 0 && now < cit->second.expires_epoch));
                if (fresh) {
                    out.emplace(key, HttpResponse{});
                    hits.emplace_back(std::move(key), cit->second.response);
                    continue;
                }
            }
            out.emplace(key, HttpResponse{});
            todo.push_back(u);
        }
    }
    for (auto& h : hits) {
        if (h.second) out[h.first] = *h.second;
    }
    if (todo.empty()) return out;

    const int64_t batch_deadline_ms = monotonic_ms() + 8000;
#ifndef BRWSR_KRNL
    int nthreads = std::min(std::max(1, max_concurrency), static_cast<int>(todo.size()));
    if (nthreads > 1) {
        std::atomic<size_t> next_idx{0};
        std::mutex out_mu;
        auto worker = [&]() {
            for (;;) {
                const int64_t now_ms = monotonic_ms();
                if (now_ms >= batch_deadline_ms) break;
                size_t i = next_idx.fetch_add(1);
                if (i >= todo.size()) break;
                ScopedRequestDeadline dg(std::min(now_ms + 7000, batch_deadline_ms));
                HttpResponse r = fetch(todo[i], 6, xhr);
                std::string key = todo[i].str();
                std::lock_guard<std::mutex> lk(out_mu);
                out[key] = std::move(r);
            }
        };
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(nthreads));
        for (int t = 0; t < nthreads; ++t) pool.emplace_back(worker);
        for (auto& th : pool) th.join();
        return out;
    }
#else
    (void)max_concurrency;
#endif
    for (const auto& u : todo) {
        const int64_t now_ms = monotonic_ms();
        if (now_ms >= batch_deadline_ms) break;
        ScopedRequestDeadline dg(std::min(now_ms + 7000, batch_deadline_ms));
        HttpResponse r = fetch(u, 6, xhr);
        out[u.str()] = std::move(r);
    }
    return out;
}

HttpResponse HttpClient::fetch_about(const Url& url) {
    HttpResponse r;
    r.status = 200;
    r.final_url = url;
    r.content_type = "text/html; charset=utf-8";
    std::string html;
    if (url.path == "blank") {
        html = "<!doctype html><html><head><title>about:blank</title></head><body></body></html>";
    } else {
        html =
            "<!doctype html><html><head><title>brwsr</title><style>"
            "body{margin:0;padding:32px;font-family:sans-serif;background:#0f172a;color:#e2e8f0;}"
            ".hero{max-width:760px;margin:0 auto;padding:28px;background:#1e293b;border-radius:14px;border:1px solid #334155;}"
            "h1{margin:0 0 8px 0;font-size:32px;color:#38bdf8;}"
            "p{line-height:1.5;color:#cbd5e1;}"
            ".grid{display:grid;grid-template-columns:1fr 1fr 1fr;gap:14px;margin-top:20px;}"
            ".card{padding:16px;background:#0f172a;border:1px solid #334155;border-radius:10px;}"
            ".card h3{margin:0 0 6px 0;color:#7dd3fc;font-size:16px;}"
            ".badge{display:inline-block;padding:4px 10px;border-radius:999px;background:#0369a1;color:#fff;font-size:12px;}"
            "#js-status{margin-top:16px;padding:10px 14px;background:#064e3b;border-radius:8px;color:#a7f3d0;}"
            "</style></head><body>"
            "<div class=\"hero\">"
            "<span class=\"badge\">brwsr 0.1</span>"
            "<h1>brwsr — Minimal Modern Web Browser</h1>"
            "<p>Built in C++20 for Linux and krnl with HTML5, CSS3 Flexbox &amp; Grid, GPU OpenGL + Software rendering, and embedded rivr ES6+ SSA JIT.</p>"
            "<div class=\"grid\">"
            "<div class=\"card\"><h3>Layout</h3><p>Block, Inline, Flexbox, Grid, Tables, and Positioning.</p></div>"
            "<div class=\"card\"><h3>Graphics</h3><p>OpenGL batched compositor with deterministic software fallback.</p></div>"
            "<div class=\"card\"><h3>Scripting</h3><p>rivr SSA JIT engine with live DOM bindings.</p></div>"
            "</div>"
            "<div id=\"js-status\">JavaScript initializing...</div>"
            "</div>"
            "<script>"
            "var el = document.getElementById('js-status');"
            "if (el) { el.textContent = 'rivr ES6+ JIT active — DOM ready (2 + 2 = ' + (2 + 2) + ')'; }"
            "</script>"
            "</body></html>";
    }
    r.body.assign(html.begin(), html.end());
    return r;
}

HttpResponse HttpClient::fetch_data(const Url& url) {
    HttpResponse r;
    r.final_url = url;
    size_t comma = url.path.find(',');
    if (comma == std::string::npos) {
        r.error = "Malformed data: URL";
        return r;
    }
    std::string_view meta = std::string_view(url.path).substr(0, comma);
    std::string_view data = std::string_view(url.path).substr(comma + 1);
    bool is_b64 = meta.size() >= 7 && ascii_ieq(meta.substr(meta.size() - 7), ";base64");
    if (is_b64) meta.remove_suffix(7);
    r.content_type = meta.empty() ? "text/plain; charset=utf-8" : std::string(meta);
    if (is_b64) {
        decode_base64(data, r.body);
    } else {
        std::string dec = Url::percent_decode(data);
        r.body.assign(dec.begin(), dec.end());
    }
    r.status = 200;
    return r;
}

HttpResponse HttpClient::fetch_file(const Url& url) {
    HttpResponse r;
    r.final_url = url;
    std::string fpath = Url::percent_decode(url.path);
    FILE* fp = std::fopen(fpath.c_str(), "rb");
    if (!fp) {
        r.status = 404;
        r.error = "Cannot open file: " + fpath;
        return r;
    }
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz > 0) {
        r.body.resize(static_cast<size_t>(sz));
        size_t got = std::fread(r.body.data(), 1, r.body.size(), fp);
        r.body.resize(got);
    }
    std::fclose(fp);
    r.status = 200;
    r.content_type = guess_mime(fpath);
    return r;
}

void HttpClient::store_set_cookie(const Url& url, std::string_view set_cookie_header) {
    // RFC 6265bis §5.2/§5.6: parse name=value, Domain, Path, Max-Age, Expires, Secure, HttpOnly, SameSite, and prefixes.
    size_t semi = set_cookie_header.find(';');
    std::string_view pair = trim_view(semi == std::string_view::npos ? set_cookie_header
                                                                      : set_cookie_header.substr(0, semi));
    size_t eq = pair.find('=');
    if (eq == std::string_view::npos || eq == 0) return;

    StoredCookie c;
    c.name = trim(pair.substr(0, eq));
    c.value = trim(pair.substr(eq + 1));
    if (c.name.empty() || has_ctl_chars(c.name) || has_ctl_chars(c.value)) return;

    std::string req_host = ascii_lower(url.host);
    const bool req_secure = (url.scheme == "https" || url.scheme == "wss");
    c.domain = req_host;
    c.host_only = true;
    // RFC 6265 §5.1.4 default-path
    if (!url.path.empty() && url.path[0] == '/') {
        size_t last_sl = url.path.rfind('/');
        c.path = (last_sl > 0) ? url.path.substr(0, last_sl) : "/";
    } else {
        c.path = "/";
    }

    bool has_domain_attr = false;
    bool has_path_attr = false;
    bool has_max_age = false;
    int64_t max_age_val = 0;
    bool has_expires = false;
    int64_t expires_val = 0;

    size_t pos = (semi == std::string_view::npos) ? set_cookie_header.size() : semi + 1;
    while (pos < set_cookie_header.size()) {
        size_t next = set_cookie_header.find(';', pos);
        std::string_view attr = trim_view(next == std::string_view::npos
                                              ? set_cookie_header.substr(pos)
                                              : set_cookie_header.substr(pos, next - pos));
        pos = (next == std::string_view::npos) ? set_cookie_header.size() : next + 1;
        if (attr.empty()) continue;

        size_t aeq = attr.find('=');
        std::string_view aname = trim_view(aeq == std::string_view::npos ? attr : attr.substr(0, aeq));
        std::string_view aval = (aeq == std::string_view::npos) ? std::string_view{} : trim_view(attr.substr(aeq + 1));

        if (ascii_ieq(aname, "domain") && !aval.empty()) {
            has_domain_attr = true;
            if (aval.front() == '.') aval.remove_prefix(1);
            std::string d = ascii_lower(aval);
            if (!d.empty()) {
                // Reject TLD/public-suffix poisoning (e.g. Domain=com)
                size_t dot = d.find('.');
                if (dot == std::string::npos || dot == 0 || dot + 1 >= d.size()) return;
                // RFC 6265 §5.1.3 domain-match check: request host must equal d or end with "." + d
                bool ok = (req_host == d) ||
                          (req_host.size() > d.size() &&
                           req_host[req_host.size() - d.size() - 1] == '.' &&
                           req_host.compare(req_host.size() - d.size(), d.size(), d) == 0);
                if (!ok) return; // Reject cross-domain Set-Cookie
                c.domain = std::move(d);
                c.host_only = false;
            }
        } else if (ascii_ieq(aname, "path") && !aval.empty() && aval.front() == '/') {
            has_path_attr = true;
            c.path = std::string(aval);
        } else if (ascii_ieq(aname, "max-age") && !aval.empty()) {
            int64_t ma = 0;
            if (parse_i64(aval, ma)) {
                has_max_age = true;
                max_age_val = ma;
            }
        } else if (ascii_ieq(aname, "expires") && !aval.empty()) {
            int64_t ep = 0;
            if (parse_http_date(aval, ep)) {
                has_expires = true;
                expires_val = ep;
            }
        } else if (ascii_ieq(aname, "secure")) {
            c.secure = true;
        } else if (ascii_ieq(aname, "httponly")) {
            c.http_only = true;
        } else if (ascii_ieq(aname, "samesite") && !aval.empty()) {
            if (ascii_ieq(aval, "strict")) c.same_site = CookieSameSite::Strict;
            else if (ascii_ieq(aval, "lax")) c.same_site = CookieSameSite::Lax;
            else if (ascii_ieq(aval, "none")) c.same_site = CookieSameSite::None;
        }
    }

    // RFC 6265bis: insecure origins cannot set Secure cookies
    if (c.secure && !req_secure) return;
    // RFC 6265bis: SameSite=None requires Secure
    if (c.same_site == CookieSameSite::None && !c.secure) return;
    // RFC 6265bis §4.1.3: __Secure- prefix requires Secure attribute + secure origin
    if (ascii_istarts_with(c.name, "__secure-")) {
        if (!c.secure || !req_secure) return;
    }
    // RFC 6265bis §4.1.3: __Host- prefix requires Secure + secure origin + no Domain attr + Path=/
    if (ascii_istarts_with(c.name, "__host-")) {
        if (!c.secure || !req_secure || has_domain_attr || !has_path_attr || c.path != "/") return;
    }

    const int64_t now = current_epoch_sec();
    bool expired = false;
    if (has_max_age) {
        if (max_age_val <= 0) {
            expired = true;
        } else {
            c.persistent = true;
            c.expires_epoch = (max_age_val > INT64_MAX - now) ? INT64_MAX : (now + max_age_val);
        }
    } else if (has_expires) {
        if (expires_val <= now) {
            expired = true;
        } else {
            c.persistent = true;
            c.expires_epoch = expires_val;
        }
    }

#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    for (auto it = _cookies.begin(); it != _cookies.end(); ++it) {
        if (it->name == c.name && it->domain == c.domain && it->path == c.path) {
            // Insecure origins cannot overwrite or delete an existing Secure cookie
            if (it->secure && !req_secure) return;
            if (expired) _cookies.erase(it);
            else *it = std::move(c);
            return;
        }
    }
    if (!expired) _cookies.push_back(std::move(c));
}

std::string HttpClient::build_cookie_header(const Url& url, bool for_js,
                                            bool is_same_site, bool is_top_level_nav) {
    std::string req_host = ascii_lower(url.host);
    std::string_view req_path = url.path.empty() ? std::string_view("/") : std::string_view(url.path);
    const bool is_secure = (url.scheme == "https" || url.scheme == "wss");
    const int64_t now = current_epoch_sec();

    std::string cookie_hdr;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    for (size_t i = 0; i < _cookies.size();) {
        const auto& c = _cookies[i];
        if (c.persistent && c.expires_epoch <= now) {
            _cookies.erase(_cookies.begin() + static_cast<ptrdiff_t>(i));
            continue;
        }
        ++i;
        if (for_js && c.http_only) continue;
        if (c.secure && !is_secure) continue;
        // RFC 6265bis SameSite enforcement
        if (!for_js && !is_same_site) {
            if (c.same_site == CookieSameSite::Strict) continue;
            if (c.same_site == CookieSameSite::Lax && !is_top_level_nav) continue;
        }
        // RFC 6265 §5.1.3 domain-matching
        bool dom_ok = false;
        if (c.host_only) {
            dom_ok = (req_host == c.domain);
        } else {
            dom_ok = (req_host == c.domain) ||
                     (req_host.size() > c.domain.size() &&
                      req_host[req_host.size() - c.domain.size() - 1] == '.' &&
                      req_host.compare(req_host.size() - c.domain.size(), c.domain.size(), c.domain) == 0);
        }
        if (!dom_ok) continue;
        // RFC 6265 §5.1.4 path-matching
        bool path_ok = (req_path == c.path) ||
                       (req_path.size() > c.path.size() &&
                        req_path.substr(0, c.path.size()) == c.path &&
                        (c.path.back() == '/' || req_path[c.path.size()] == '/'));
        if (!path_ok) continue;
        if (!cookie_hdr.empty()) cookie_hdr += "; ";
        cookie_hdr += c.name + "=" + c.value;
    }
    return cookie_hdr;
}

bool HttpClient::save_cookies(const std::string& path) const {
#ifndef BRWSR_KRNL
    if (path.empty()) return false;
    const int64_t now = current_epoch_sec();
    std::string out = "# brwsr-cookies-v1\n";
    {
        std::lock_guard<std::mutex> lk(_cookie_mu);
        for (const auto& c : _cookies) {
            if (!c.persistent || c.expires_epoch <= now) continue;
            out += escape_cookie_field(c.domain);
            out.push_back('\t');
            out.push_back(c.host_only ? '1' : '0');
            out.push_back('\t');
            out += escape_cookie_field(c.path);
            out.push_back('\t');
            out.push_back(c.secure ? '1' : '0');
            out.push_back('\t');
            out.push_back(c.http_only ? '1' : '0');
            out.push_back('\t');
            out += std::to_string(static_cast<unsigned>(c.same_site));
            out.push_back('\t');
            out += std::to_string(c.expires_epoch);
            out.push_back('\t');
            out += escape_cookie_field(c.name);
            out.push_back('\t');
            out += escape_cookie_field(c.value);
            out.push_back('\n');
        }
    }
    size_t sl = path.rfind('/');
    if (sl != std::string::npos && sl > 0) mkdir_p(path.substr(0, sl));
    return atomic_write_file(path, reinterpret_cast<const uint8_t*>(out.data()), out.size(), 0600);
#else
    (void)path;
    return false;
#endif
}

bool HttpClient::load_cookies(const std::string& path) {
#ifndef BRWSR_KRNL
    if (path.empty()) return false;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 0 || sz > static_cast<long>(8u << 20)) {
        std::fclose(fp);
        return false;
    }
    std::string content(static_cast<size_t>(sz), '\0');
    if (sz > 0) {
        size_t got = std::fread(content.data(), 1, content.size(), fp);
        content.resize(got);
    }
    std::fclose(fp);

    const int64_t now = current_epoch_sec();
    std::vector<StoredCookie> loaded;
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) nl = content.size();
        std::string_view line(content.data() + pos, nl - pos);
        pos = (nl < content.size()) ? (nl + 1) : content.size();
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line[0] == '#') continue;

        std::vector<std::string_view> cols;
        size_t fpos = 0;
        while (fpos <= line.size()) {
            size_t tab = line.find('\t', fpos);
            if (tab == std::string_view::npos) {
                cols.push_back(line.substr(fpos));
                break;
            }
            cols.push_back(line.substr(fpos, tab - fpos));
            fpos = tab + 1;
        }
        if (cols.size() != 9) continue;

        int64_t exp = 0;
        int ss_int = 0;
        if (!parse_i64(cols[6], exp) || exp <= now) continue;
        if (!parse_int(cols[5], ss_int) || ss_int < 0 || ss_int > 2) ss_int = 0;

        StoredCookie c;
        c.domain = unescape_cookie_field(cols[0]);
        c.host_only = (cols[1] == "1");
        c.path = unescape_cookie_field(cols[2]);
        c.secure = (cols[3] == "1");
        c.http_only = (cols[4] == "1");
        c.same_site = static_cast<CookieSameSite>(ss_int);
        c.expires_epoch = exp;
        c.persistent = true;
        c.name = unescape_cookie_field(cols[7]);
        c.value = unescape_cookie_field(cols[8]);
        if (c.name.empty() || c.domain.empty() || c.path.empty()) continue;
        loaded.push_back(std::move(c));
    }

    std::lock_guard<std::mutex> lk(_cookie_mu);
    for (auto& c : loaded) {
        bool updated = false;
        for (auto& ex : _cookies) {
            if (ex.name == c.name && ex.domain == c.domain && ex.path == c.path) {
                ex = std::move(c);
                updated = true;
                break;
            }
        }
        if (!updated) _cookies.push_back(std::move(c));
    }
    return true;
#else
    (void)path;
    return false;
#endif
}

void HttpClient::clear_cookies() {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    _cookies.clear();
}

size_t HttpClient::cookie_count() const {
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_cookie_mu);
#endif
    return _cookies.size();
}

HttpResponse HttpClient::fetch_http(const Url& url, int redirects_left, bool xhr,
                                    std::string_view method,
                                    const std::vector<std::pair<std::string, std::string>>* extra_headers,
                                    std::string_view req_body,
                                    bool send_cookies,
                                    bool is_same_site) {
    HttpResponse r;
    r.final_url = url;

    ScopedRequestDeadline req_guard(monotonic_ms() + 9000);
    const int64_t req_deadline_ms = g_active_request_deadline_ms;
    auto remaining_ms = [&]() -> int {
        return static_cast<int>(req_deadline_ms - monotonic_ms());
    };
    int last_sock_to = -1;
    auto sync_sock_timeout = [&](int sock_fd, int cap_ms) {
        int rem = remaining_ms();
        int want = std::max(1, std::min(rem, cap_ms));
        if (last_sock_to < 0 || want < last_sock_to - 200 || want > last_sock_to + 500) {
            set_sock_timeout_ms(sock_fd, want);
            last_sock_to = want;
        }
    };

    const bool use_tls = (url.scheme == "https");
    const uint16_t port = url.effective_port();
    const std::string origin_key = url.scheme + "://" + ascii_lower(url.host) + ":" + std::to_string(port);
    std::string authority = url.host;
    if ((!use_tls && port != 80) || (use_tls && port != 443)) {
        authority += ":" + std::to_string(port);
    }

    std::string meth = method.empty() ? std::string("GET") : std::string(method);
    const bool idempotent = ascii_ieq(meth, "GET") || ascii_ieq(meth, "HEAD");

    int fd = -1;
    std::unique_ptr<TlsStream> tls;
    std::unique_ptr<H2ConnState> h2;
    bool reused_conn = false;

    auto close_conn = [&]() {
        if (fd >= 0) set_sock_timeout_ms(fd, 100);
        if (tls) { tls->close(); tls.reset(); }
        h2.reset();
        if (fd >= 0) { ::close(fd); fd = -1; }
        last_sock_to = -1;
    };

    auto open_fresh = [&](bool allow_h2 = true) -> bool {
        close_conn();
        reused_conn = false;
        r.error.clear();
        if (_pool && _pool->is_recently_failed(origin_key)) {
            r.error = "Origin recently unreachable: " + origin_key;
            return false;
        }
        int rem = remaining_ms();
        if (rem <= 0) { r.error = "HTTP request timed out"; return false; }
        const int conn_to = std::min(rem, 5000);
        fd = connect_tcp(url.host, port, r.error, conn_to);
        if (fd < 0) {
            if (_pool && (conn_to >= 2000 || r.error.find("DNS") != std::string::npos))
                _pool->mark_failed(origin_key, url.host);
            return false;
        }
        if (use_tls) {
            rem = remaining_ms();
            if (rem <= 0) { r.error = "HTTP request timed out"; close_conn(); return false; }
            const int tls_to = std::min(rem, 4500);
            set_sock_timeout_ms(fd, tls_to);
            last_sock_to = tls_to;
            tls = std::make_unique<TlsStream>();
            if (!tls->connect(fd, url.host, r.error, allow_h2)) {
                if (_pool && tls_to >= 2000) _pool->mark_failed(origin_key, url.host);
                close_conn();
                return false;
            }
            if (tls->negotiated_alpn() == "h2") {
                h2 = std::make_unique<H2ConnState>();
            }
        }
        if (_pool) _pool->mark_succeeded(origin_key);
        return true;
    };

    if (_pool && _pool->acquire(origin_key, fd, tls, h2)) {
        reused_conn = true;
        int rem = remaining_ms();
        if (rem <= 0) {
            close_conn();
            r.error = "HTTP request timed out";
            return r;
        }
        sync_sock_timeout(fd, 5000);
    } else if (!open_fresh()) {
        return r;
    }

    if (use_tls && tls && tls->negotiated_alpn() == "h2") {
        H2HeaderList h2hdrs;
        h2hdrs.emplace_back(":method", meth);
        h2hdrs.emplace_back(":scheme", "https");
        h2hdrs.emplace_back(":authority", authority);
        h2hdrs.emplace_back(":path", url.request_target());
        bool has_accept = false, has_ct = false, has_cookie = false, has_ua = false, has_xrw = false;
        if (extra_headers) {
            for (const auto& kv : *extra_headers) {
                std::string lk = ascii_lower(kv.first);
                if (lk == "host" || lk == "content-length" || lk == "connection" || lk == "accept-encoding" || lk == "transfer-encoding") continue;
                if (lk == "accept") has_accept = true;
                else if (lk == "content-type") has_ct = true;
                else if (lk == "cookie") has_cookie = true;
                else if (lk == "user-agent") has_ua = true;
                else if (lk == "x-requested-with") has_xrw = true;
                h2hdrs.emplace_back(std::move(lk), kv.second);
            }
        }
        if (!has_ua) h2hdrs.emplace_back("user-agent", _user_agent);
        if (!has_accept) {
            h2hdrs.emplace_back("accept", xhr
                ? "application/json, text/plain, */*"
                : "text/html,application/xhtml+xml,text/css,image/avif,image/webp,image/jxl,image/png,image/jpeg,image/gif,image/svg+xml,*/*;q=0.8");
        }
        h2hdrs.emplace_back("accept-language", "en-US,en;q=0.9");
        h2hdrs.emplace_back("accept-encoding", "gzip, deflate, zstd, br");
        if (xhr) {
            if (!has_xrw) h2hdrs.emplace_back("x-requested-with", "XMLHttpRequest");
            h2hdrs.emplace_back("sec-fetch-dest", "empty");
            h2hdrs.emplace_back("sec-fetch-mode", "cors");
            h2hdrs.emplace_back("sec-fetch-site", is_same_site ? "same-origin" : "cross-site");
        } else {
            h2hdrs.emplace_back("sec-fetch-dest", "document");
            h2hdrs.emplace_back("sec-fetch-mode", "navigate");
            h2hdrs.emplace_back("sec-fetch-site", "none");
            h2hdrs.emplace_back("upgrade-insecure-requests", "1");
        }
        if (send_cookies && !has_cookie) {
            std::string cookie_hdr = build_cookie_header(url, false, is_same_site, !xhr && idempotent);
            if (!cookie_hdr.empty()) h2hdrs.emplace_back("cookie", std::move(cookie_hdr));
        }
        if (!req_body.empty() && !has_ct) h2hdrs.emplace_back("content-type", "text/plain;charset=UTF-8");

        H2ExchangeResult h2res;
        bool can_reuse_h2 = false;
        bool completed_as_h2 = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!h2) h2 = std::make_unique<H2ConnState>();
            can_reuse_h2 = false;
            h2res = h2_perform_stream(
                *h2, h2hdrs,
                reinterpret_cast<const uint8_t*>(req_body.data()), req_body.size(),
                [&](uint8_t* dst, size_t n) -> ssize_t {
                    if (remaining_ms() <= 0) return -1;
                    sync_sock_timeout(fd, 5000);
                    return tls->read(dst, n);
                },
                [&](const uint8_t* src, size_t n) -> bool {
                    size_t sent = 0;
                    while (sent < n) {
                        if (remaining_ms() <= 0) return false;
                        sync_sock_timeout(fd, 4500);
                        ssize_t w = tls->write(src + sent, n - sent);
                        if (w <= 0) return false;
                        sent += static_cast<size_t>(w);
                    }
                    return true;
                },
                can_reuse_h2);
            if (!h2res.error.empty() && h2res.status == 0 && reused_conn && idempotent && attempt == 0 && open_fresh()) {
                if (use_tls && tls && tls->negotiated_alpn() == "h2") continue;
                // Fresh connection fell back to HTTP/1.1; proceed to HTTP/1.1 path below
                break;
            }
            completed_as_h2 = true;
            break;
        }
        if (completed_as_h2) {
            if (can_reuse_h2 && _pool) {
                _pool->release(origin_key, fd, std::move(tls), std::move(h2));
                fd = -1;
            } else {
                close_conn();
            }
            if (!h2res.error.empty()) { r.error = std::move(h2res.error); return r; }
            r.status = h2res.status;
            for (const auto& kv : h2res.headers) {
                std::string key = ascii_lower(kv.first);
                if (key == "set-cookie" && send_cookies) {
                    store_set_cookie(url, kv.second);
                } else if (key == "alt-svc") {
                    record_alt_svc(url, kv.second);
                }
                r.headers[key] = kv.second;
            }
            if ((r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308) &&
                redirects_left > 0) {
                auto it = r.headers.find("location");
                if (it != r.headers.end() && !it->second.empty()) {
                    Url next = Url::resolve(url, it->second);
                    if (next.valid) {
                        return follow_redirect(url, r.status, it->second, redirects_left, xhr, meth, extra_headers, req_body, send_cookies, is_same_site);
                    }
                }
            }
            auto ct = r.headers.find("content-type");
            if (ct != r.headers.end()) r.content_type = ct->second;
            std::vector<uint8_t> decoded = std::move(h2res.body);
            auto ce = r.headers.find("content-encoding");
            if (ce != r.headers.end()) {
                decompress_body(ce->second, decoded);
            }
            r.body = std::move(decoded);
            return r;
        }
    }

    if (!is_valid_http_token(meth) || has_ctl_chars(url.request_target()) || has_ctl_chars(authority)) {
        close_conn();
        r.error = "Invalid HTTP request";
        return r;
    }

    bool has_accept = false, has_ct = false, has_cookie = false, has_ua = false;
    std::string custom_hdrs;
    if (extra_headers) {
        for (const auto& kv : *extra_headers) {
            if (!is_valid_http_token(kv.first) || has_ctl_chars(kv.second)) continue;
            std::string lk = ascii_lower(kv.first);
            if (lk == "host" || lk == "content-length" || lk == "connection" || lk == "accept-encoding" ||
                lk == "transfer-encoding" || lk == "upgrade" || lk == "te" ||
                ascii_istarts_with(lk, "proxy-")) continue;
            if (lk == "accept") has_accept = true;
            else if (lk == "content-type") has_ct = true;
            else if (lk == "cookie") has_cookie = true;
            else if (lk == "user-agent") has_ua = true;
            custom_hdrs += kv.first + ": " + kv.second + "\r\n";
        }
    }

    std::string req = meth + " " + url.request_target() + " HTTP/1.1\r\n"
                      "Host: " + authority + "\r\n";
    if (!has_ua) req += "User-Agent: " + _user_agent + "\r\n";
    if (!has_accept) {
        req += xhr
            ? "Accept: application/json, text/plain, */*\r\n"
            : "Accept: text/html,application/xhtml+xml,text/css,image/avif,image/webp,image/jxl,image/png,image/jpeg,image/gif,image/svg+xml,*/*;q=0.8\r\n";
    }
    req += "Accept-Language: en-US,en;q=0.9\r\n"
           "Accept-Encoding: gzip, deflate, zstd, br\r\n";
    if (xhr) {
        req += "X-Requested-With: XMLHttpRequest\r\n"
               "Sec-Fetch-Dest: empty\r\n"
               "Sec-Fetch-Mode: cors\r\n";
        req += is_same_site ? "Sec-Fetch-Site: same-origin\r\n" : "Sec-Fetch-Site: cross-site\r\n";
    } else {
        req += "Sec-Fetch-Dest: document\r\n"
               "Sec-Fetch-Mode: navigate\r\n"
               "Sec-Fetch-Site: none\r\n"
               "Upgrade-Insecure-Requests: 1\r\n";
    }
    if (send_cookies && !has_cookie) {
        std::string cookie_hdr = build_cookie_header(url, false, is_same_site, !xhr && idempotent);
        if (!cookie_hdr.empty()) req += "Cookie: " + cookie_hdr + "\r\n";
    }
    req += custom_hdrs;
    if (!req_body.empty() || meth == "POST" || meth == "PUT" || meth == "PATCH") {
        if (!has_ct) req += "Content-Type: text/plain;charset=UTF-8\r\n";
        req += "Content-Length: " + std::to_string(req_body.size()) + "\r\n";
    }
    req += "Connection: keep-alive\r\n\r\n";
    if (!req_body.empty()) req.append(req_body.data(), req_body.size());

    std::vector<uint8_t> raw;
    size_t hdr_end = std::string::npos;
    bool hdrs_inspected = false;
    bool bodyless_resp = false;
    bool is_chunked_resp = false;
    bool has_content_len = false;
    bool server_close = false;
    bool saw_eof = false;
    bool conflicting_cl = false;
    size_t expected_content_len = 0;
    ChunkScanState chunk_scan;

    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t sent = 0;
        bool send_ok = true;
        while (sent < req.size()) {
            if (remaining_ms() <= 0) { send_ok = false; break; }
            sync_sock_timeout(fd, 4500);
            ssize_t w = (use_tls && tls)
                ? tls->write(reinterpret_cast<const uint8_t*>(req.data() + sent), req.size() - sent)
                : ::send(fd, req.data() + sent, req.size() - sent, 0);
            if (w <= 0) {
                send_ok = false;
                break;
            }
            sent += static_cast<size_t>(w);
        }
        if (!send_ok) {
            if (reused_conn && idempotent && attempt == 0 && open_fresh(false)) continue;
            r.error = (remaining_ms() <= 0) ? "HTTP request timed out" : "HTTP send failed";
            close_conn();
            return r;
        }

        raw.clear();
        uint8_t buf[16384];
        hdr_end = std::string::npos;
        hdrs_inspected = false;
        bodyless_resp = false;
        is_chunked_resp = false;
        has_content_len = false;
        server_close = false;
        saw_eof = false;
        conflicting_cl = false;
        expected_content_len = 0;
        chunk_scan = {};
        size_t hdr_scan_from = 0;

        for (;;) {
            if (remaining_ms() <= 0) { saw_eof = true; break; }
            sync_sock_timeout(fd, 5000);
            ssize_t n = (use_tls && tls) ? tls->read(buf, sizeof(buf)) : ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) { saw_eof = true; break; }
            raw.insert(raw.end(), buf, buf + n);

            if (hdr_end == std::string::npos && raw.size() >= 4) {
                size_t start = hdr_scan_from > 3 ? (hdr_scan_from - 3) : 0;
                for (size_t i = start; i + 3 < raw.size(); ++i) {
                    if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                        hdr_end = i;
                        break;
                    }
                }
                hdr_scan_from = raw.size();
            }
            if (hdr_end != std::string::npos && !hdrs_inspected) {
                hdrs_inspected = true;
                std::string_view ht(reinterpret_cast<const char*>(raw.data()), hdr_end);
                int st_code = 0;
                size_t ls = 0;
                bool fl = true;
                while (ls < ht.size()) {
                    size_t eol = ht.find("\r\n", ls);
                    if (eol == std::string_view::npos) eol = ht.size();
                    std::string_view ln = ht.substr(ls, eol - ls);
                    ls = (eol + 2 <= ht.size()) ? (eol + 2) : ht.size();
                    if (fl) {
                        fl = false;
                        size_t sp1 = ln.find(' ');
                        if (sp1 != std::string_view::npos) {
                            size_t sp2 = ln.find(' ', sp1 + 1);
                            parse_int(sp2 == std::string_view::npos ? ln.substr(sp1 + 1) : ln.substr(sp1 + 1, sp2 - sp1 - 1), st_code);
                        }
                        continue;
                    }
                    size_t col = ln.find(':');
                    if (col == std::string_view::npos) continue;
                    std::string k = ascii_lower(trim_view(ln.substr(0, col)));
                    std::string_view v = trim_view(ln.substr(col + 1));
                    if (k == "transfer-encoding" && ascii_lower(v).find("chunked") != std::string::npos) {
                        is_chunked_resp = true;
                    } else if (k == "content-length") {
                        int cl_int = -1;
                        if (parse_int(v, cl_int) && cl_int >= 0) {
                            size_t cl_sz = static_cast<size_t>(cl_int);
                            if (has_content_len && expected_content_len != cl_sz) {
                                conflicting_cl = true;
                                server_close = true;
                            }
                            has_content_len = true;
                            expected_content_len = cl_sz;
                        }
                    } else if (k == "connection" && ascii_lower(v).find("close") != std::string::npos) {
                        server_close = true;
                    }
                }
                // RFC 9112 §6.3: HEAD, 1xx, 204, and 304 responses never carry a message body
                if (ascii_ieq(meth, "HEAD") || (st_code >= 100 && st_code < 200) || st_code == 204 || st_code == 304)
                    bodyless_resp = true;
            }
            if (hdrs_inspected) {
                if (conflicting_cl) { saw_eof = true; break; }
                const size_t body_got = raw.size() - (hdr_end + 4);
                if (bodyless_resp) break;
                if (is_chunked_resp) {
                    if (advance_chunked_complete(raw.data() + hdr_end + 4, body_got, chunk_scan) || chunk_scan.error) break;
                } else if (has_content_len && body_got >= expected_content_len) {
                    break;
                }
            }
        }

        // Transparently retry once if a pooled keep-alive socket closed cleanly before any response bytes
        if (raw.empty() && reused_conn && idempotent && attempt == 0 && open_fresh(false)) {
            continue;
        }
        break;
    }

    const size_t body_avail = (hdr_end != std::string::npos) ? (raw.size() - (hdr_end + 4)) : 0;
    const bool can_keep_alive =
        _pool && !server_close && !saw_eof && !conflicting_cl && hdr_end != std::string::npos &&
        ((bodyless_resp && body_avail == 0) ||
         (is_chunked_resp && chunk_scan.complete && !chunk_scan.error && chunk_scan.pos == body_avail) ||
         (!is_chunked_resp && has_content_len && body_avail == expected_content_len));
    if (can_keep_alive) {
        _pool->release(origin_key, fd, std::move(tls));
        fd = -1;
    } else {
        close_conn();
    }

    if (hdr_end == std::string::npos) {
        r.error = (remaining_ms() <= 0) ? "HTTP request timed out" : "Malformed HTTP response";
        return r;
    }

    std::string_view hdr_text(reinterpret_cast<const char*>(raw.data()), hdr_end);
    size_t line_start = 0;
    bool first_line = true;
    while (line_start < hdr_text.size()) {
        size_t eol = hdr_text.find("\r\n", line_start);
        if (eol == std::string_view::npos) eol = hdr_text.size();
        std::string_view line = hdr_text.substr(line_start, eol - line_start);
        line_start = (eol + 2 <= hdr_text.size()) ? (eol + 2) : hdr_text.size();
        if (first_line) {
            first_line = false;
            size_t sp1 = line.find(' ');
            if (sp1 != std::string_view::npos) {
                size_t sp2 = line.find(' ', sp1 + 1);
                std::string_view code = (sp2 == std::string_view::npos)
                    ? line.substr(sp1 + 1)
                    : line.substr(sp1 + 1, sp2 - sp1 - 1);
                parse_int(code, r.status);
            }
            continue;
        }
        size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string key = ascii_lower(trim_view(line.substr(0, colon)));
            std::string val = trim(line.substr(colon + 1));
            if (key == "set-cookie" && send_cookies) {
                store_set_cookie(url, val);
            } else if (key == "alt-svc") {
                record_alt_svc(url, val);
            }
            r.headers[key] = val;
        }
    }

    if ((r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308) &&
        redirects_left > 0) {
        auto it = r.headers.find("location");
        if (it != r.headers.end() && !it->second.empty()) {
            Url next = Url::resolve(url, it->second);
            if (next.valid) {
                return follow_redirect(url, r.status, it->second, redirects_left, xhr, meth, extra_headers, req_body, send_cookies, is_same_site);
            }
        }
    }

    auto ct = r.headers.find("content-type");
    if (ct != r.headers.end()) r.content_type = ct->second;

    const uint8_t* body_ptr = raw.data() + hdr_end + 4;
    size_t body_len = raw.size() - (hdr_end + 4);
    if (bodyless_resp) body_len = 0;
    else if (!is_chunked_resp && has_content_len && body_len > expected_content_len)
        body_len = expected_content_len;

    std::vector<uint8_t> decoded;
    if (is_chunked_resp) {
        decode_chunked(body_ptr, body_len, decoded);
    } else {
        decoded.assign(body_ptr, body_ptr + body_len);
    }

    auto ce = r.headers.find("content-encoding");
    if (ce != r.headers.end()) {
        decompress_body(ce->second, decoded);
    }

    r.body = std::move(decoded);
    return r;
}

} // namespace brwsr
