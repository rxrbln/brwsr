// localStorage and sessionStorage: one area per origin
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "js/origin_file.h"

#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

class WebStorage;
class StorageArea;

// For a storage event. Without a key everything was removed, without a value the key had or has none.
struct StorageChange {
    std::optional<std::string> key, old_value, new_value;
    std::string url; // of the document that made the change, empty if another process did
};

// Who changes an area: the document is told about the changes of all others only
struct StorageWriter {
    const WebStorage* tab = nullptr;
    uint32_t document = 0;
    std::string_view url;
};

// Whose storage: an origin, for frames of another site together with the site of the page
struct StorageKey {
    std::string origin{}, site{};
    bool empty() const { return origin.empty(); } // an opaque origin has no storage
    auto operator<=>(const StorageKey&) const = default;
};

// Pairs in the order in which their keys were added. Every function may be called from any thread.
//
// File: le32 count, then le32 key size, le32 value size, key, value. Other processes may use the same file: flush()
// applies the changes made here to what the file holds by then.
class StorageArea {
public:
    static constexpr size_t kQuotaBytes = 5u << 20; // keys and values

    explicit StorageArea(OriginPlace place = {}); // without a file the area lives in memory only
    ~StorageArea();
    StorageArea(const StorageArea&) = delete;
    StorageArea& operator=(const StorageArea&) = delete;

    std::optional<std::string> get(std::string_view key) const;
    std::optional<std::string> key(size_t index) const;
    size_t size() const;
    bool set(std::string_view key, std::string_view value, const StorageWriter& by = {}); // false: over the quota, nothing has changed
    void remove(std::string_view key, const StorageWriter& by = {});
    void clear(const StorageWriter& by = {});
    // Writes what changed here, or takes over what others wrote. False: the file is in use, try again later.
    // last: see OriginFile::replace().
    bool flush(bool last = false);

    void subscribe(WebStorage& tab);
    void unsubscribe(const WebStorage& tab);

private:
    using Pair = std::pair<std::string, std::string>;
    using Pairs = std::map<uint64_t, Pair>;
    using Index = std::unordered_map<std::string_view, Pairs::iterator>;

    mutable std::mutex _lock;
    OriginFile _file;
    uint64_t _group = 0; // bytes in the other files of the group
    Pairs _pairs;  // by age
    Index _index;  // the views are of the keys in _pairs
    uint64_t _next = 0;
    size_t _bytes = 0;
    mutable size_t _at = 0; // key() with ascending numbers is linear
    mutable Pairs::const_iterator _at_pair;

    std::unordered_map<std::string, std::optional<std::string>> _pending; // not in the file yet; no value: removed
    bool _write = false;                                                  // _pending has changed since the last attempt
    std::chrono::steady_clock::time_point _looked;
    std::vector<WebStorage*> _tabs;

    void put(std::string_view key, std::string_view value);
    void erase(Index::iterator it);
    void changed(StorageChange change, const StorageWriter& by);
    bool read(std::vector<Pair>& out); // false: there is a file which cannot be read
    void merge(std::vector<Pair> pairs);
    void adopt(const std::vector<Pair>& pairs);
    std::string bytes() const;
};

// sessionStorage of one tab, for as long as the tab exists
class SessionAreas {
public:
    StorageArea& area(const StorageKey& key);

private:
    friend class WebStorage;
    std::map<StorageKey, std::unique_ptr<StorageArea>> _areas;
};

// The areas that the page of the engine and its frames use, and the changes they have not been told about yet
class WebStorage {
public:
    struct Event {
        StorageArea* area = nullptr;
        std::shared_ptr<const StorageChange> change;
        std::optional<uint32_t> source; // document of this tab that made the change
    };

    WebStorage();
    ~WebStorage();
    WebStorage(const WebStorage&) = delete;
    WebStorage& operator=(const WebStorage&) = delete;

    // Between the pages, events reach nobody: the next page reads the values as they are then
    void open(std::shared_ptr<SessionAreas> session); // of the tab of the page
    void close();

    // Pages of one process share the local area of an origin
    StorageArea& local(const StorageKey& key, const OriginPlace& place);
    StorageArea& session(const StorageKey& key);
    bool has(const StorageKey& key, const StorageArea& area) const; // whether it is one of that origin
    void flush();
    double retry_ms() const; // when flush() has to run again because a file is in use, 0 if none is

    void push(Event event); // from any thread
    bool has_events() const;
    std::vector<Event> take_events();

private:
    using LocalId = std::pair<StorageKey, std::string>; // with the file
    std::map<LocalId, std::shared_ptr<StorageArea>> _local;
    std::shared_ptr<SessionAreas> _session;
    std::map<StorageKey, StorageArea*> _session_used;
    std::chrono::steady_clock::time_point _busy_since{};
    mutable std::mutex _lock;
    std::vector<Event> _events;
    bool _open = true;
};

} // namespace brwsr
