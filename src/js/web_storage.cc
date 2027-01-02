// localStorage and sessionStorage: one area per origin
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/web_storage.h"

#include "abi/endian.h"

#include <algorithm>
#include <thread>
#include <unordered_set>

namespace brwsr {

StorageArea::StorageArea(OriginPlace place) : _file(std::move(place)), _at_pair(_pairs.cend()) {
    if (!_file) return;
    std::vector<Pair> pairs;
    if (!read(pairs)) _file = OriginFile(); // never replace what could not be read
    for (const Pair& p : pairs) put(p.first, p.second);
}

StorageArea::~StorageArea() {
    _write = !_pending.empty();
    if (_write) flush(true); // ~WebStorage() has waited for the lock
}

std::optional<std::string> StorageArea::get(std::string_view key) const {
    const std::lock_guard<std::mutex> hold(_lock);
    const auto it = _index.find(key);
    if (it == _index.end()) return std::nullopt;
    return it->second->second.second;
}

std::optional<std::string> StorageArea::key(size_t index) const {
    const std::lock_guard<std::mutex> hold(_lock);
    if (index >= _pairs.size()) return std::nullopt;
    if (_at_pair == _pairs.cend() || index < _at) {
        _at = 0;
        _at_pair = _pairs.cbegin();
    }
    for (; _at < index; ++_at) ++_at_pair;
    return _at_pair->second.first;
}

size_t StorageArea::size() const {
    const std::lock_guard<std::mutex> hold(_lock);
    return _pairs.size();
}

void StorageArea::put(std::string_view key, std::string_view value) {
    if (const auto it = _index.find(key); it != _index.end()) {
        std::string& old = it->second->second.second;
        _bytes += value.size() - old.size();
        old = value;
        return;
    }
    const auto added = _pairs.emplace(_next++, Pair(key, value)).first;
    _index.emplace(added->second.first, added);
    _bytes += key.size() + value.size();
}

void StorageArea::erase(Index::iterator it) {
    const auto pair = it->second;
    _bytes -= pair->second.first.size() + pair->second.second.size();
    _index.erase(it);
    _pairs.erase(pair);
    _at_pair = _pairs.cend();
}

void StorageArea::changed(StorageChange change, const StorageWriter& by) {
    if (_tabs.empty()) return;
    const auto shared = std::make_shared<const StorageChange>(std::move(change));
    for (WebStorage* tab : _tabs) tab->push({this, shared, tab == by.tab ? std::optional<uint32_t>(by.document) : std::nullopt});
}

size_t StorageArea::bytes_used() const {
    const std::lock_guard<std::mutex> hold(_lock);
    return _bytes;
}

bool StorageArea::set(std::string_view key, std::string_view value, const StorageWriter& by) {
    const std::lock_guard<std::mutex> hold(_lock);
    const auto it = _index.find(key);
    std::optional<std::string> old;
    if (it != _index.end()) old = it->second->second.second;
    if (old == value) return true;
    const size_t after = _bytes - (old ? old->size() : 0) + (old ? 0 : key.size()) + value.size();
    if (after > _bytes && (after > kQuotaBytes || (_group && _group + after > OriginFile::kGroupBytes))) return false;
    put(key, value);
    if (_file) _pending[std::string(key)] = std::string(value);
    _write = true;
    changed({std::string(key), std::move(old), std::string(value), std::string(by.url)}, by);
    return true;
}

void StorageArea::remove(std::string_view key, const StorageWriter& by) {
    const std::lock_guard<std::mutex> hold(_lock);
    const auto it = _index.find(key);
    if (it == _index.end()) return;
    std::string name(key), old = it->second->second.second;
    erase(it);
    if (_file) _pending[name] = std::nullopt;
    _write = true;
    changed({std::move(name), std::move(old), std::nullopt, std::string(by.url)}, by);
}

void StorageArea::clear(const StorageWriter& by) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (_pairs.empty()) return;
    if (_file)
        for (const auto& [age, pair] : _pairs) _pending[pair.first] = std::nullopt;
    _index.clear();
    _pairs.clear();
    _bytes = 0;
    _at_pair = _pairs.cend();
    _write = true;
    changed({std::nullopt, std::nullopt, std::nullopt, std::string(by.url)}, by);
}

bool StorageArea::read(std::vector<Pair>& out) {
    std::string buf;
    const OriginFile::Read state = _file.read(buf);
    _group = _file.group_bytes();
    if (state != OriginFile::Read::Ok) return state == OriginFile::Read::None;
    const auto damaged = [&] {
        _file.damaged();
        out.clear();
        return true;
    };
    const auto num = [&](size_t at) { return size_t{abi::rd_le32(reinterpret_cast<const uint8_t*>(buf.data()) + at)}; };
    if (buf.size() < 4) return damaged();
    size_t pos = 4;
    for (size_t left = num(0); left; --left) {
        const size_t rest = buf.size() - pos;
        if (rest < 8 || num(pos) > rest - 8 || num(pos + 4) > rest - 8 - num(pos)) return damaged();
        const size_t kl = num(pos), vl = num(pos + 4);
        out.emplace_back(buf.substr(pos + 8, kl), buf.substr(pos + 8 + kl, vl));
        pos += 8 + kl + vl;
    }
    return true;
}

// What another process wrote replaces the pairs; the tabs hear about the difference
void StorageArea::adopt(const std::vector<Pair>& pairs) {
    const Pairs before = std::move(_pairs);
    _pairs.clear();
    _index.clear();
    _bytes = 0;
    _at_pair = _pairs.cend();
    for (const Pair& p : pairs) put(p.first, p.second);
    std::unordered_set<std::string_view> known;
    for (const auto& [age, old] : before) {
        known.insert(old.first);
        const auto it = _index.find(old.first);
        if (it == _index.end()) changed({old.first, old.second, std::nullopt, {}}, {});
        else if (it->second->second.second != old.second) changed({old.first, old.second, it->second->second.second, {}}, {});
    }
    for (const auto& [age, now] : _pairs)
        if (!known.count(now.first)) changed({now.first, std::nullopt, now.second, {}}, {});
}

std::string StorageArea::bytes() const {
    std::string out;
    out.reserve(4 + _pairs.size() * 8 + _bytes);
    const auto num = [&out](size_t n) {
        uint8_t le[4];
        abi::wr_le32(le, static_cast<uint32_t>(n));
        out.append(reinterpret_cast<const char*>(le), sizeof le);
    };
    num(_pairs.size());
    for (const auto& [age, pair] : _pairs) {
        num(pair.first.size());
        num(pair.second.size());
        out += pair.first;
        out += pair.second;
    }
    return out;
}

// The changes made here are the later ones
void StorageArea::merge(std::vector<Pair> pairs) {
    auto mine = _pending;
    pairs.erase(std::remove_if(pairs.begin(), pairs.end(), [&](Pair& p) {
        const auto it = mine.find(p.first);
        if (it == mine.end()) return false;
        const bool gone = !it->second;
        if (!gone) p.second = *it->second;
        mine.erase(it);
        return gone;
    }), pairs.end());
    for (const auto& [age, pair] : _pairs) // in the order in which they were added
        if (mine.count(pair.first)) pairs.push_back(pair);
    adopt(pairs);
}

bool StorageArea::flush(bool last) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (!_file) return true;
    if (!_write) {
        const auto now = std::chrono::steady_clock::now();
        if (now - _looked < std::chrono::milliseconds(200)) return true;
        _looked = now;
    }
    for (;;) {
        if (_file.changed()) {
            std::vector<Pair> pairs;
            if (!read(pairs)) return true;
            merge(std::move(pairs));
        }
        if (!_write) return true;
        const OriginFile::Write done = _pending.empty() ? OriginFile::Write::Ok : _file.replace(bytes(), last);
        if (done == OriginFile::Write::Changed) continue;
        if (done == OriginFile::Write::Busy) return false;
        if (done == OriginFile::Write::Ok) {
            _pending.clear();
            _group = _file.group_bytes();
        }
        _write = false; // after a failure the next change tries again
        return true;
    }
}

void StorageArea::subscribe(WebStorage& tab) {
    const std::lock_guard<std::mutex> hold(_lock);
    _tabs.push_back(&tab);
}

void StorageArea::unsubscribe(const WebStorage& tab) {
    const std::lock_guard<std::mutex> hold(_lock);
    _tabs.erase(std::remove(_tabs.begin(), _tabs.end(), &tab), _tabs.end());
}

StorageArea& SessionAreas::area(const StorageKey& key) {
    std::unique_ptr<StorageArea>& area = _areas[key];
    if (!area) area = std::make_unique<StorageArea>();
    return *area;
}

// Of an area that nobody else has yet
void StorageArea::copy_from(const StorageArea& other) {
    const std::lock_guard<std::mutex> hold(other._lock);
    for (const auto& [age, pair] : other._pairs) put(pair.first, pair.second);
}

std::shared_ptr<SessionAreas> SessionAreas::copy() const {
    auto out = std::make_shared<SessionAreas>();
    for (const auto& [key, area] : _areas) out->area(key).copy_from(*area);
    return out;
}

WebStorage::WebStorage() : _session(std::make_shared<SessionAreas>()) {}

WebStorage::~WebStorage() {
    flush(); // before another tab can read the file again
    // One second for all areas that end now
    for (const auto start = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - start < OriginFile::kPatience;) {
        bool busy = false;
        for (const auto& kv : _local) busy = (kv.second.use_count() == 1 && !kv.second->flush()) || busy;
        if (!busy) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (const auto& kv : _local) kv.second->unsubscribe(*this);
    for (const auto& kv : _session_used) kv.second->unsubscribe(*this);
}

void WebStorage::open(std::shared_ptr<SessionAreas> session) {
    if (session && session != _session) {
        for (const auto& kv : _session_used) kv.second->unsubscribe(*this);
        _session_used.clear();
        _session = std::move(session);
    }
    const std::lock_guard<std::mutex> hold(_lock);
    _events.clear();
    _open = true;
}

void WebStorage::close() {
    const std::lock_guard<std::mutex> hold(_lock);
    _events.clear();
    _open = false;
}

StorageArea& WebStorage::local(const StorageKey& key, const OriginPlace& place) {
    static std::mutex lock;
    static std::map<LocalId, std::weak_ptr<StorageArea>> all;
    const LocalId name(key, place.path);
    std::shared_ptr<StorageArea>& mine = _local[name];
    if (!mine) {
        const std::lock_guard<std::mutex> hold(lock);
        for (auto it = all.begin(); it != all.end(); )
            it = it->second.expired() ? all.erase(it) : std::next(it);
        std::weak_ptr<StorageArea>& shared = all[name];
        mine = shared.lock();
        if (!mine) shared = mine = std::make_shared<StorageArea>(place);
        mine->subscribe(*this);
    }
    return *mine;
}

StorageArea& WebStorage::session(const StorageKey& key) {
    StorageArea*& area = _session_used[key];
    if (!area) {
        area = &_session->area(key);
        area->subscribe(*this);
    }
    return *area;
}

bool WebStorage::has(const StorageKey& key, const StorageArea& area) const {
    if (const auto it = _session_used.find(key); it != _session_used.end() && it->second == &area) return true;
    for (const auto& [name, local] : _local)
        if (local.get() == &area && name.first == key) return true;
    return false;
}

void WebStorage::flush() {
    bool busy = false;
    for (const auto& kv : _local) busy = !kv.second->flush() || busy;
    if (!busy) _busy_since = {};
    else if (!retry_ms()) _busy_since = std::chrono::steady_clock::now();
}

double WebStorage::retry_ms() const {
    if (_busy_since == std::chrono::steady_clock::time_point{}) return 0.0;
    return std::chrono::steady_clock::now() - _busy_since < OriginFile::kPatience ? 20.0 : 500.0;
}

void WebStorage::push(Event event) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (_open) _events.push_back(std::move(event));
}

bool WebStorage::has_events() const {
    const std::lock_guard<std::mutex> hold(_lock);
    return !_events.empty();
}

std::vector<WebStorage::Event> WebStorage::take_events() {
    const std::lock_guard<std::mutex> hold(_lock);
    return std::exchange(_events, {});
}

} // namespace brwsr
