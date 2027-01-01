// RFC 6455 WebSocket client & WHATWG Server-Sent Events (EventSource) parser
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/websocket.h"

#include "abi/endian.h"
#include "net/socket.h"
#include "net/webcrypto.h"
#include "core/str.h"
#include "crypto/sha1.h"
#include "net/security.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#ifndef _WIN32
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifndef BRWSR_KRNL
#ifndef __APPLE__
#include <sys/random.h>
#else
#include <stdlib.h>
#endif
#endif
#else
#include <time.h>
#endif

namespace brwsr {

namespace {

std::string base64_encode(const uint8_t* data, size_t len) {
    static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTab[(v >> 18) & 0x3Fu]);
        out.push_back(kTab[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTab[(v >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < len) ? kTab[v & 0x3Fu] : '=');
    }
    return out;
}

constexpr uint64_t kMaxWsFrameBytes = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxWsMessageBytes = 64ULL * 1024ULL * 1024ULL;
constexpr int64_t  kWsHandshakeDeadlineMs = 15000;

int64_t ws_monotonic_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec / 1000000);
}

bool fill_ws_random(uint8_t* out, size_t n) {
#ifdef _WIN32
    return try_webcrypto_random(out, n);
#else
    if (!out || n == 0) return true;
    size_t got = 0;
#if defined(__APPLE__)
    arc4random_buf(out, n); // no getrandom() on macOS; kernel CSPRNG, cannot fail
    return true;
#elif !defined(BRWSR_KRNL)
    while (got < n) {
        ssize_t r = ::getrandom(out + got, n - got, 0);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == ENOSYS) break;
        return false;
    }
    if (got == n) return true;
#endif
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    while (got < n) {
        ssize_t r = ::read(fd, out + got, n - got);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);
    return got == n;
#endif
}

int connect_tcp_timeout(const std::string& host, uint16_t port, int timeout_sec) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_s[16];
    std::snprintf(port_s, sizeof(port_s), "%u", static_cast<unsigned>(port));
    struct addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), port_s, &hints, &res) != 0 || !res) return -1;
    int fd = -1;
    for (struct addrinfo* p = res; p; p = p->ai_next) {
        int s = sockets::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s < 0) continue;
        sockets::set_timeout(s, timeout_sec * 1000);
#ifdef _WIN32
        if (sockets::connect_timeout(s, *p, timeout_sec * 1000)) {
#else
        if (::connect(s, p->ai_addr, p->ai_addrlen) == 0) {
#endif
            fd = s;
            break;
        }
        sockets::close(s);
    }
    ::freeaddrinfo(res);
    return fd;
}

} // namespace

std::string ws_compute_accept_key(std::string_view client_key) {
    static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    crypto::Sha1 sha;
    sha.update(client_key.data(), client_key.size());
    sha.update(kGuid.data(), kGuid.size());
    uint8_t digest[crypto::Sha1::kHash]{};
    sha.final(digest);
    return base64_encode(digest, sizeof(digest));
}

std::vector<uint8_t> ws_encode_frame(WsOpcode opcode, const uint8_t* payload, size_t len,
                                     bool mask, uint32_t mask_key, bool fin) {
    std::vector<uint8_t> out;
    out.reserve(14 + len);
    out.push_back(static_cast<uint8_t>((fin ? 0x80u : 0x00u) | (static_cast<uint8_t>(opcode) & 0x0Fu)));
    uint8_t mbit = mask ? 0x80u : 0x00u;
    if (len < 126) {
        out.push_back(static_cast<uint8_t>(mbit | len));
    } else if (len <= 0xFFFFu) {
        out.push_back(static_cast<uint8_t>(mbit | 126u));
        uint8_t b2[2];
        abi::wr_be16(b2, static_cast<uint16_t>(len));
        out.insert(out.end(), b2, b2 + 2);
    } else {
        out.push_back(static_cast<uint8_t>(mbit | 127u));
        uint8_t b8[8];
        abi::wr_be64(b8, static_cast<uint64_t>(len));
        out.insert(out.end(), b8, b8 + 8);
    }

    uint8_t mk[4]{};
    if (mask) {
        abi::wr_be32(mk, mask_key);
        out.insert(out.end(), mk, mk + 4);
    }

    size_t start = out.size();
    out.resize(start + len);
    if (len > 0 && payload) {
        if (mask) {
            for (size_t i = 0; i < len; ++i) out[start + i] = payload[i] ^ mk[i & 3u];
        } else {
            std::memcpy(out.data() + start, payload, len);
        }
    }
    return out;
}

void WsFrameParser::feed(const uint8_t* data, size_t len) {
    if (!data || len == 0 || _error) return;
    if (_pos > 0 && _pos == _buf.size()) {
        _buf.clear();
        _pos = 0;
    } else if (_pos > 4096) {
        _buf.erase(_buf.begin(), _buf.begin() + static_cast<ptrdiff_t>(_pos));
        _pos = 0;
    }
    _buf.insert(_buf.end(), data, data + len);
}

bool WsFrameParser::next_frame(WsFrame& out) {
    while (!_error) {
        const size_t avail = _buf.size() - _pos;
        if (avail < 2) return false;
        const uint8_t* p = _buf.data() + _pos;
        const bool fin = (p[0] & 0x80u) != 0;
        const uint8_t rsv = p[0] & 0x70u;
        const auto op = static_cast<WsOpcode>(p[0] & 0x0Fu);
        const bool masked = (p[1] & 0x80u) != 0;
        uint64_t plen = p[1] & 0x7Fu;
        size_t hdr = 2;

        if (rsv != 0) {
            _error = true;
            return false;
        }
        if (plen == 126) {
            if (avail < hdr + 2) return false;
            plen = abi::rd_be16(p + hdr);
            hdr += 2;
        } else if (plen == 127) {
            if (avail < hdr + 8) return false;
            plen = abi::rd_be64(p + hdr);
            if ((plen >> 63) != 0) {
                _error = true;
                return false;
            }
            hdr += 8;
        }
        uint8_t mk[4]{};
        if (masked) {
            if (avail < hdr + 4) return false;
            std::memcpy(mk, p + hdr, 4);
            hdr += 4;
        }
        // Reject oversized frames before length math so 32-bit platforms cannot wrap hdr + plen.
        if (plen > kMaxWsFrameBytes || plen > static_cast<uint64_t>(SIZE_MAX) - static_cast<uint64_t>(hdr)) {
            _error = true;
            return false;
        }
        const size_t payload_len = static_cast<size_t>(plen);
        if (avail < hdr || avail - hdr < payload_len) return false;

        std::vector<uint8_t> payload(payload_len);
        if (payload_len > 0) {
            const uint8_t* src = p + hdr;
            if (masked) {
                for (size_t i = 0; i < payload_len; ++i) payload[i] = src[i] ^ mk[i & 3u];
            } else {
                std::memcpy(payload.data(), src, payload_len);
            }
        }
        _pos += hdr + payload_len;

        const bool is_control = (static_cast<uint8_t>(op) & 0x08u) != 0;
        if (is_control) {
            if (!fin || payload_len > 125) {
                _error = true;
                return false;
            }
            out.fin = true;
            out.opcode = op;
            out.payload = std::move(payload);
            return true;
        }

        if (op == WsOpcode::Continuation) {
            if (!_in_frag) {
                _error = true;
                return false;
            }
            const size_t max_msg = static_cast<size_t>(std::min<uint64_t>(kMaxWsMessageBytes, SIZE_MAX));
            if (payload.size() > max_msg - _frag_payload.size()) {
                _error = true;
                _frag_payload.clear();
                return false;
            }
            _frag_payload.insert(_frag_payload.end(), payload.begin(), payload.end());
            if (fin) {
                out.fin = true;
                out.opcode = _frag_op;
                out.payload = std::move(_frag_payload);
                _frag_payload.clear();
                _in_frag = false;
                return true;
            }
            continue;
        }

        if (_in_frag) {
            _error = true;
            return false;
        }
        if (!fin) {
            if (static_cast<uint64_t>(payload.size()) > kMaxWsMessageBytes) {
                _error = true;
                return false;
            }
            _in_frag = true;
            _frag_op = op;
            _frag_payload = std::move(payload);
            continue;
        }

        out.fin = true;
        out.opcode = op;
        out.payload = std::move(payload);
        return true;
    }
    return false;
}

WebSocketClient::~WebSocketClient() {
    close_socket();
}

void WebSocketClient::close_socket() {
    if (_tls) {
        _tls->close();
        _tls.reset();
    }
    if (_fd >= 0) {
        sockets::close(_fd);
        _fd = -1;
    }
    _state = State::Closed;
}

bool WebSocketClient::write_raw(const uint8_t* data, size_t len) {
    if (_fd < 0) return false;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = _use_tls ? _tls->write(data + sent, len - sent)
                             : sockets::send(_fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (w <= 0) return false;
        sent += static_cast<size_t>(w);
    }
    return true;
}

ssize_t WebSocketClient::read_raw_nonblock(uint8_t* buf, size_t len) {
    if (_fd < 0) return -1;
    if (_use_tls && _tls && _tls->pending() > 0) {
        ssize_t r = _tls->read(buf, len);
        return r > 0 ? r : -1;
    }
    auto pfd = sockets::poll_fd(_fd, POLLIN);
    int pr = sockets::poll(&pfd, 1, 0);
    if (pr == 0) return 0; // no data ready
    if (pr < 0) return -1;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        if (!(pfd.revents & POLLIN)) return -1;
    }
    if (_use_tls) {
        ssize_t r = _tls->read(buf, len);
        return r > 0 ? r : -1;
    }
    ssize_t r = sockets::recv_nowait(_fd, buf, len, 0);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return r == 0 ? -1 : r;
}

bool WebSocketClient::connect(const Url& url, const std::string& origin, const std::string& protocols) {
    close_socket();
    if (!url.valid || (url.scheme != "ws" && url.scheme != "wss")) return false;
    auto has_ctl = [](std::string_view s) {
        for (char c : s) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20 || uc == 0x7F) return true;
        }
        return false;
    };
    if (has_ctl(origin) || has_ctl(protocols) || has_ctl(url.host) || has_ctl(url.path) || has_ctl(url.query))
        return false;

    // Mixed Content & Private Network Access (PNA): block insecure ws:// from https:// origins
    // (except loopback) and block public origins from connecting to loopback/private addresses.
    if (!origin.empty()) {
        const Url orig_u = Url::parse(origin);
        if (orig_u.valid) {
            if (ascii_ieq(orig_u.scheme, "https") && url.scheme == "ws" &&
                classify_host_address_space(url.host) != IpAddressSpace::Local) {
                return false;
            }
            if (!is_pna_allowed(orig_u, url)) {
                return false;
            }
        }
    }

    _url = url.str();
    _use_tls = (url.scheme == "wss");
    const uint16_t port = url.port ? url.port : (_use_tls ? 443 : 80);
    if (is_bad_port(port, url.scheme)) {
        _state = State::Closed;
        return false;
    }
    _state = State::Connecting;

    const int64_t handshake_deadline_ms = ws_monotonic_ms() + kWsHandshakeDeadlineMs;
    _fd = connect_tcp_timeout(url.host, port, 5);
    if (_fd < 0) {
        _state = State::Closed;
        return false;
    }

    if (_use_tls) {
        const int64_t rem_tls = handshake_deadline_ms - ws_monotonic_ms();
        if (rem_tls <= 0) {
            close_socket();
            return false;
        }
        _tls = std::make_unique<TlsStream>();
        std::string err;
        if (!_tls->connect(_fd, url.host, err, false, port, CancelToken{}, static_cast<int>(rem_tls))) {
            close_socket();
            return false;
        }
    }

    uint8_t nonce[16]{};
    if (!fill_ws_random(nonce, sizeof(nonce))) {
        close_socket();
        return false;
    }
    const std::string ws_key = base64_encode(nonce, sizeof(nonce));
    const std::string expected_accept = ws_compute_accept_key(ws_key);

    std::string target = url.path.empty() ? "/" : url.path;
    if (!url.query.empty()) {
        target += '?';
        target += url.query;
    }
    std::string host_hdr = url.host;
    if ((_use_tls && port != 443) || (!_use_tls && port != 80)) {
        host_hdr += ':';
        host_hdr += std::to_string(port);
    }

    std::string req = "GET " + target + " HTTP/1.1\r\n"
                      "Host: " + host_hdr + "\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: " + ws_key + "\r\n"
                      "Sec-WebSocket-Version: 13\r\n";
    if (!origin.empty()) req += "Origin: " + origin + "\r\n";
    if (!protocols.empty()) req += "Sec-WebSocket-Protocol: " + protocols + "\r\n";
    req += "\r\n";

    if (!write_raw(reinterpret_cast<const uint8_t*>(req.data()), req.size())) {
        close_socket();
        return false;
    }

    // Read HTTP 101 Switching Protocols response headers with total wall-clock handshake deadline
    std::string hdr_buf;
    size_t hdr_end = std::string::npos;
    uint8_t tmp[1024];
    while (hdr_buf.size() < 16384) {
        const int64_t rem_ms = handshake_deadline_ms - ws_monotonic_ms();
        if (rem_ms <= 0) {
            close_socket();
            return false;
        }
        if (!_use_tls || !_tls || _tls->pending() == 0) {
            auto pfd = sockets::poll_fd(_fd, POLLIN);
            int pr = sockets::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem_ms, 1000)));
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                close_socket();
                return false;
            }
        }
        ssize_t r = _use_tls ? _tls->read(tmp, sizeof(tmp)) : sockets::recv(_fd, tmp, sizeof(tmp), 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            close_socket();
            return false;
        }
        hdr_buf.append(reinterpret_cast<const char*>(tmp), static_cast<size_t>(r));
        hdr_end = hdr_buf.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
    }
    if (hdr_end == std::string::npos) {
        close_socket();
        return false;
    }

    std::string_view hdr_view(hdr_buf.data(), hdr_end);
    size_t nl = hdr_view.find("\r\n");
    std::string_view status_line = (nl == std::string_view::npos) ? hdr_view : hdr_view.substr(0, nl);
    if (!ascii_istarts_with(status_line, "http/1.1 101 ") && status_line != "HTTP/1.1 101") {
        close_socket();
        return false;
    }

    std::string got_accept;
    size_t pos = (nl == std::string_view::npos) ? hdr_view.size() : nl + 2;
    while (pos < hdr_view.size()) {
        size_t eol = hdr_view.find("\r\n", pos);
        if (eol == std::string_view::npos) eol = hdr_view.size();
        std::string_view line = hdr_view.substr(pos, eol - pos);
        pos = eol + 2;
        size_t col = line.find(':');
        if (col == std::string_view::npos) continue;
        std::string name = ascii_lower(trim(line.substr(0, col)));
        std::string val(trim(line.substr(col + 1)));
        if (name == "sec-websocket-accept") got_accept = val;
        else if (name == "sec-websocket-protocol") _protocol = val;
    }

    if (got_accept != expected_accept) {
        close_socket();
        return false;
    }

    // Feed any leftover bytes after \r\n\r\n straight into the frame parser
    const size_t extra_off = hdr_end + 4;
    if (extra_off < hdr_buf.size()) {
        _parser.feed(reinterpret_cast<const uint8_t*>(hdr_buf.data() + extra_off),
                     hdr_buf.size() - extra_off);
    }

    _state = State::Open;
    return true;
}

bool WebSocketClient::send_text(std::string_view msg) {
    if (_state != State::Open) return false;
    uint32_t mask = 0;
    if (!fill_ws_random(reinterpret_cast<uint8_t*>(&mask), sizeof(mask))) return false;
    auto frame = ws_encode_frame(WsOpcode::Text, reinterpret_cast<const uint8_t*>(msg.data()),
                                 msg.size(), true, mask, true);
    return write_raw(frame.data(), frame.size());
}

bool WebSocketClient::send_binary(const uint8_t* data, size_t len) {
    if (_state != State::Open) return false;
    uint32_t mask = 0;
    if (!fill_ws_random(reinterpret_cast<uint8_t*>(&mask), sizeof(mask))) return false;
    auto frame = ws_encode_frame(WsOpcode::Binary, data, len, true, mask, true);
    return write_raw(frame.data(), frame.size());
}

void WebSocketClient::close(uint16_t code, std::string_view reason) {
    if (_state == State::Closed) return;
    if (_state == State::Open) {
        _state = State::Closing;
        std::vector<uint8_t> payload(2 + std::min<size_t>(reason.size(), 123));
        abi::wr_be16(payload.data(), code);
        if (payload.size() > 2) std::memcpy(payload.data() + 2, reason.data(), payload.size() - 2);
        uint32_t mask = 0;
        if (fill_ws_random(reinterpret_cast<uint8_t*>(&mask), sizeof(mask))) {
            auto frame = ws_encode_frame(WsOpcode::Close, payload.data(), payload.size(),
                                         true, mask, true);
            write_raw(frame.data(), frame.size());
        }
    }
    close_socket();
}

void WebSocketClient::poll(std::vector<WsEvent>& out_events) {
    if (_state != State::Open && _state != State::Closing) return;
    uint8_t buf[4096];
    for (int iter = 0; iter < 8; ++iter) {
        ssize_t r = read_raw_nonblock(buf, sizeof(buf));
        if (r > 0) {
            _parser.feed(buf, static_cast<size_t>(r));
        } else if (r < 0) {
            WsEvent ev;
            ev.type = WsEvent::Type::Close;
            ev.close_code = 1006;
            out_events.push_back(std::move(ev));
            close_socket();
            return;
        } else {
            break;
        }
    }

    WsFrame f;
    while (_parser.next_frame(f)) {
        if (f.opcode == WsOpcode::Text) {
            WsEvent ev;
            ev.type = WsEvent::Type::MessageText;
            ev.text.assign(reinterpret_cast<const char*>(f.payload.data()), f.payload.size());
            out_events.push_back(std::move(ev));
        } else if (f.opcode == WsOpcode::Binary) {
            WsEvent ev;
            ev.type = WsEvent::Type::MessageBinary;
            ev.binary = std::move(f.payload);
            out_events.push_back(std::move(ev));
        } else if (f.opcode == WsOpcode::Ping) {
            uint32_t pong_mask = 0;
            if (fill_ws_random(reinterpret_cast<uint8_t*>(&pong_mask), sizeof(pong_mask))) {
                _mask_rng = pong_mask;
                auto pong = ws_encode_frame(WsOpcode::Pong, f.payload.data(), f.payload.size(),
                                            true, pong_mask, true);
                write_raw(pong.data(), pong.size());
            }
        } else if (f.opcode == WsOpcode::Close) {
            WsEvent ev;
            ev.type = WsEvent::Type::Close;
            ev.close_code = (f.payload.size() >= 2) ? abi::rd_be16(f.payload.data()) : 1005;
            if (f.payload.size() > 2) {
                ev.close_reason.assign(reinterpret_cast<const char*>(f.payload.data() + 2),
                                       f.payload.size() - 2);
            }
            out_events.push_back(std::move(ev));
            close(ev.close_code);
            return;
        }
    }

    if (_parser.protocol_error()) {
        WsEvent err;
        err.type = WsEvent::Type::Error;
        out_events.push_back(std::move(err));
        close(1002);
    }
}

// ============================================================================
// WHATWG Server-Sent Events (text/event-stream) parser
// ============================================================================

void SseParser::reset() {
    _pending_line.clear();
    _event_type.clear();
    _data.clear();
    _last_id = _event_id;
    _retry_ms = -1;
    _has_data = _bom_checked = _prev_cr = false;
}

void SseParser::dispatch_if_pending(std::vector<SseEvent>& out_events) {
    _event_id = _last_id;
    if (_has_data) {
        if (!_data.empty() && _data.back() == '\n') _data.pop_back();
        SseEvent ev;
        ev.event_type = _event_type.empty() ? "message" : _event_type;
        ev.data = std::move(_data);
        ev.last_event_id = _last_id;
        ev.retry_ms = _retry_ms;
        out_events.push_back(std::move(ev));
    }
    _data.clear();
    _event_type.clear();
    _has_data = false;
    _retry_ms = -1;
}

void SseParser::process_line(std::string_view line, std::vector<SseEvent>& out_events) {
    if (line.empty()) {
        dispatch_if_pending(out_events);
        return;
    }
    if (line[0] == ':') return; // comment line

    std::string_view field = line;
    std::string_view value;
    size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
        field = line.substr(0, colon);
        value = line.substr(colon + 1);
        if (!value.empty() && value[0] == ' ') value.remove_prefix(1);
    }

    if (field == "event") {
        _event_type.assign(value);
    } else if (field == "data") {
        _data.append(value);
        _data.push_back('\n');
        _has_data = true;
    } else if (field == "id") {
        if (value.find('\0') == std::string_view::npos) _last_id.assign(value);
    } else if (field == "retry") {
        if (!value.empty()) {
            int ms = 0;
            bool ok = true;
            for (char c : value) {
                if (c < '0' || c > '9') { ok = false; break; }
                ms = ms * 10 + (c - '0');
                if (ms > 3600000) { ms = 3600000; break; }
            }
            if (ok) _retry_ms = _reconnect_ms = ms;
        }
    }
}

void SseParser::feed(std::string_view chunk, std::vector<SseEvent>& out_events) {
    if (!_bom_checked && !chunk.empty()) {
        _bom_checked = true;
        if (chunk.size() >= 3 &&
            static_cast<uint8_t>(chunk[0]) == 0xEF &&
            static_cast<uint8_t>(chunk[1]) == 0xBB &&
            static_cast<uint8_t>(chunk[2]) == 0xBF) {
            chunk.remove_prefix(3);
        }
    }

    for (char c : chunk) {
        if (_prev_cr) {
            _prev_cr = false;
            if (c == '\n') continue; // CRLF
        }
        if (c == '\r' || c == '\n') {
            if (c == '\r') _prev_cr = true;
            process_line(_pending_line, out_events);
            _pending_line.clear();
        } else {
            _pending_line.push_back(c);
        }
    }
}

void SseParser::flush(std::vector<SseEvent>& out_events) {
    if (!_pending_line.empty()) {
        process_line(_pending_line, out_events);
        _pending_line.clear();
    }
    dispatch_if_pending(out_events);
}

} // namespace brwsr
