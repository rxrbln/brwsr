// Messages under way between JavaScript runtimes, and the ports they arrive at
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

// A value as bytes (realm_message.h) and the ports that move with it
struct RealmMessage {
    std::string bytes;
    std::vector<uint32_t> ports;
};

// postMessage() to a window or a BroadcastChannel of another runtime
struct WindowMessage {
    RealmMessage message;
    std::string origin;    // of the sender
    std::string wanted;    // the target origin, "*" for any
    uint32_t source = 0;   // window of the sender
    uint32_t document = 0; // the one shown when it was sent; the next one never gets the message
    std::string channel{}; // the name of a BroadcastChannel instead of a window
};

// Two ends for every channel between runtimes. An end belongs to one runtime, or to none while a message carries it.
// Channels within one runtime are not in here.
class RealmHub {
public:
    using Realm = uint32_t; // 0 = none

    std::pair<uint32_t, uint32_t> open(Realm a, Realm b) {
        const uint32_t first = add(a), second = add(b);
        _ends[first].peer = second;
        _ends[second].peer = first;
        return {first, second};
    }

    bool owns(Realm realm, uint32_t port) const {
        const auto it = _ends.find(port);
        return it != _ends.end() && realm != 0 && it->second.realm == realm;
    }

    // Queues a message at the other end. Its ports leave their runtime; if the other end is gone they close.
    // False without any effect if `realm` does not own the port or one of the ports in the message.
    bool send(Realm realm, uint32_t port, RealmMessage msg) {
        if (!owns(realm, port)) return false;
        for (size_t i = 0; i < msg.ports.size(); ++i) {
            if (msg.ports[i] == port || !owns(realm, msg.ports[i])) return false;
            for (size_t k = 0; k < i; ++k)
                if (msg.ports[k] == msg.ports[i]) return false;
        }
        const auto peer = _ends.find(_ends[port].peer);
        if (peer == _ends.end()) {
            close_all(std::move(msg.ports));
            return true;
        }
        for (uint32_t p : msg.ports) give(p, 0);
        peer->second.queue.push_back(std::move(msg));
        mark(peer->first);
        return true;
    }

    // The ports of a message that reaches a runtime some other way than through a port
    bool release(Realm realm, const std::vector<uint32_t>& ports) {
        for (uint32_t p : ports)
            if (!owns(realm, p)) return false;
        for (uint32_t p : ports) give(p, 0);
        return true;
    }

    // A message has arrived: its ports belong to the receiver. Those closed on the way stay closed.
    void claim(Realm realm, const std::vector<uint32_t>& ports) {
        for (uint32_t p : ports)
            if (const auto it = _ends.find(p); it != _ends.end() && it->second.realm == 0) give(p, realm);
    }

    // Messages wait until their port is started
    void start(Realm realm, uint32_t port) {
        if (!owns(realm, port)) return;
        _ends[port].started = true;
        mark(port);
    }

    bool receive(Realm realm, uint32_t port, RealmMessage& out) {
        if (!owns(realm, port)) return false;
        End& e = _ends[port];
        if (!e.started || e.queue.empty()) return false;
        out = std::move(e.queue.front());
        e.queue.pop_front();
        if (e.queue.empty()) {
            unmark(port);
            note_end(port);
        }
        claim(realm, out.ports);
        return true;
    }

    void close(Realm realm, uint32_t port) {
        if (owns(realm, port)) close_all({port});
    }

    // Removes the ports of the runtime which have nothing to receive any more, as their other ends are gone
    std::vector<uint32_t> take_ended(Realm realm) {
        const auto it = _ended.find(realm);
        if (it == _ended.end()) return {};
        std::vector<uint32_t> ports = std::move(it->second);
        _ended.erase(it);
        std::erase_if(ports, [&](uint32_t p) { return !owns(realm, p) || !_ends.erase(p); }); // it may have moved on
        return ports;
    }

    // The ports of the message were released before
    void post(Realm to, WindowMessage msg) {
        if (to == 0) discard(std::move(msg.message));
        else _mail[to].push_back(std::move(msg));
    }
    bool fetch(Realm realm, WindowMessage& out) {
        const auto it = _mail.find(realm);
        if (it == _mail.end()) return false;
        out = std::move(it->second.front());
        it->second.pop_front();
        if (it->second.empty()) _mail.erase(it);
        return true;
    }

    // A message is thrown away, with everything it carries
    void discard(RealmMessage msg) { close_all(std::move(msg.ports)); }

    // The runtime ends: so do its ports
    void drop(Realm realm) {
        std::vector<uint32_t> ports;
        for (const auto& kv : _ends)
            if (realm != 0 && kv.second.realm == realm) ports.push_back(kv.first);
        if (const auto it = _mail.find(realm); it != _mail.end()) {
            for (const WindowMessage& m : it->second) ports.insert(ports.end(), m.message.ports.begin(), m.message.ports.end());
            _mail.erase(it);
        }
        close_all(std::move(ports));
        _ready.erase(realm);
        _ended.erase(realm);
    }

    // Started ports with messages, in the order in which their runtime got them
    std::vector<uint32_t> ready(Realm realm) const {
        const auto it = _ready.find(realm);
        return it == _ready.end() ? std::vector<uint32_t>() : std::vector<uint32_t>(it->second.begin(), it->second.end());
    }
    size_t waiting(Realm realm) const {
        const auto it = _mail.find(realm);
        return it == _mail.end() ? 0 : it->second.size();
    }
    bool idle() const { return _ready.empty() && _mail.empty(); }
    bool idle(Realm realm) const { return !_ready.contains(realm) && !_mail.contains(realm); }
    size_t size() const { return _ends.size(); }

private:
    struct End {
        Realm realm = 0;
        uint32_t peer = 0;
        bool started = false;
        std::deque<RealmMessage> queue;
    };

    std::unordered_map<uint32_t, End> _ends;
    std::unordered_map<Realm, std::deque<uint32_t>> _ready;
    std::unordered_map<Realm, std::deque<WindowMessage>> _mail;
    std::unordered_map<Realm, std::vector<uint32_t>> _ended;
    uint32_t _next = 1;

    uint32_t add(Realm realm) {
        while (_next == 0 || _ends.count(_next)) ++_next;
        _ends[_next].realm = realm;
        return _next++;
    }

    void mark(uint32_t port) {
        const End& e = _ends[port];
        if (e.realm == 0 || !e.started || e.queue.empty()) return;
        std::deque<uint32_t>& list = _ready[e.realm];
        for (uint32_t p : list)
            if (p == port) return;
        list.push_back(port);
    }

    void unmark(uint32_t port) {
        const auto it = _ready.find(_ends[port].realm);
        if (it == _ready.end()) return;
        std::erase(it->second, port);
        if (it->second.empty()) _ready.erase(it);
    }

    // A port that moved has to be started again by its new owner
    void give(uint32_t port, Realm realm) {
        unmark(port);
        End& e = _ends[port];
        e.realm = realm;
        e.started = false;
        note_end(port);
    }

    void note_end(uint32_t port) {
        const auto it = _ends.find(port);
        if (it != _ends.end() && it->second.realm && it->second.queue.empty() && !_ends.count(it->second.peer)) _ended[it->second.realm].push_back(port);
    }

    // Queues may hold messages with ports, whose queues do as well
    void close_all(std::vector<uint32_t> ports) {
        while (!ports.empty()) {
            const uint32_t port = ports.back();
            ports.pop_back();
            const auto it = _ends.find(port);
            if (it == _ends.end()) continue;
            unmark(port);
            for (const RealmMessage& m : it->second.queue) ports.insert(ports.end(), m.ports.begin(), m.ports.end());
            const uint32_t peer = it->second.peer;
            _ends.erase(it);
            note_end(peer);
        }
    }
};

} // namespace brwsr
