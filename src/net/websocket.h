// RFC 6455 WebSocket client & WHATWG Server-Sent Events (EventSource) parser
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/url.h"
#include "net/tls.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

// RFC 6455 opcodes
enum class WsOpcode : uint8_t {
    Continuation = 0x0,
    Text         = 0x1,
    Binary       = 0x2,
    Close        = 0x8,
    Ping         = 0x9,
    Pong         = 0xA,
};

struct WsFrame {
    bool fin = true;
    WsOpcode opcode = WsOpcode::Text;
    std::vector<uint8_t> payload;
};

struct WsEvent {
    enum class Type { Open, MessageText, MessageBinary, Close, Error };
    Type type = Type::MessageText;
    std::string text;
    std::vector<uint8_t> binary;
    uint16_t close_code = 1000;
    std::string close_reason;
};

// RFC 6455 Sec-WebSocket-Accept = Base64(SHA-1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))
std::string ws_compute_accept_key(std::string_view client_key);

// RFC 6455 wire frame encoder (client->server frames MUST have mask=true)
std::vector<uint8_t> ws_encode_frame(WsOpcode opcode, const uint8_t* payload, size_t len,
                                     bool mask, uint32_t mask_key, bool fin = true);

// Incremental RFC 6455 streaming frame parser (reassembles fragmented messages)
class WsFrameParser {
public:
    void feed(const uint8_t* data, size_t len);
    bool next_frame(WsFrame& out);
    bool protocol_error() const { return _error; }

private:
    std::vector<uint8_t> _buf;
    size_t _pos = 0;
    bool _in_frag = false;
    WsOpcode _frag_op = WsOpcode::Text;
    std::vector<uint8_t> _frag_payload;
    bool _error = false;
};

// Live RFC 6455 WebSocket client over TCP / TLS (non-blocking poll after handshake)
class WebSocketClient {
public:
    enum class State { Connecting = 0, Open = 1, Closing = 2, Closed = 3 };

    WebSocketClient() = default;
    ~WebSocketClient();

    WebSocketClient(const WebSocketClient&) = delete;
    WebSocketClient& operator=(const WebSocketClient&) = delete;

    bool connect(const Url& url, const std::string& origin = {}, const std::string& protocols = {});
    bool send_text(std::string_view msg);
    bool send_binary(const uint8_t* data, size_t len);
    void close(uint16_t code = 1000, std::string_view reason = {});

    // Non-blocking poll of incoming wire frames; emits events and auto-replies to Ping.
    void poll(std::vector<WsEvent>& out_events);

    State state() const { return _state; }
    const std::string& url() const { return _url; }
    const std::string& protocol() const { return _protocol; }

private:
    bool write_raw(const uint8_t* data, size_t len);
    ssize_t read_raw_nonblock(uint8_t* buf, size_t len);
    void close_socket();

    State _state = State::Closed;
    int _fd = -1;
    bool _use_tls = false;
    std::unique_ptr<TlsStream> _tls;
    WsFrameParser _parser;
    std::string _url;
    std::string _protocol;
    uint32_t _mask_rng = 0x5A17C3E9u;
};

// WHATWG Server-Sent Events (text/event-stream) incremental parser
struct SseEvent {
    std::string event_type = "message";
    std::string data;
    std::string last_event_id;
    int retry_ms = -1;
};

class SseParser {
public:
    void feed(std::string_view chunk, std::vector<SseEvent>& out_events);
    void flush(std::vector<SseEvent>& out_events);
    void reset(); // for a new connection: what was not complete is lost
    const std::string& last_event_id() const { return _event_id; } // of the last complete block
    int reconnect_ms() const { return _reconnect_ms; } // -1 if the server did not say it

private:
    void process_line(std::string_view line, std::vector<SseEvent>& out_events);
    void dispatch_if_pending(std::vector<SseEvent>& out_events);

    std::string _pending_line;
    std::string _event_type;
    std::string _data;
    std::string _last_id, _event_id;
    int _retry_ms = -1, _reconnect_ms = -1;
    bool _has_data = false;
    bool _bom_checked = false;
    bool _prev_cr = false;
};

} // namespace brwsr
