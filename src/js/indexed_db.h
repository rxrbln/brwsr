// Indexed Database 3: the databases of an origin, their transactions and the file they are kept in
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Scripts are not in here: js_engine.cc turns keys and values into bytes, and evaluates key paths.

#pragma once

#include "js/origin_file.h"
#include "js/web_storage.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr::idb {

// Keys are bytes whose order is that of the keys (2.4 "compare two keys"), and no key is the start of another one.
// -0 is the same key as 0: `exact` has the key with it, and is empty for all others.
class KeyWriter {
public:
    void number(double v) { num(kNumber, v); }
    void date(double ms) { num(kDate, ms); }
    void string(std::string_view utf8);
    void binary(std::string_view bytes);
    void begin_array();
    void end_array();

    std::string key;
    std::string exact() const { return _minus_zero ? _exact : std::string(); }
    static KeyWriter of(std::string_view key, std::string_view exact); // as they were written before

private:
    friend class KeyReader;
    enum Tag : char { kEnd = 0, kNumber = 0x10, kDate = 0x20, kString = 0x30, kBinary = 0x40, kArray = 0x50 };
    std::string _exact;
    bool _minus_zero = false;
    void num(Tag tag, double v);
    void put(char c) { key.push_back(c), _exact.push_back(c); }
};

class KeyReader {
public:
    enum class Kind { Number, Date, String, Binary, Array, End, Bad };
    explicit KeyReader(std::string_view key) : _in(key) {}
    explicit KeyReader(std::string&&) = delete; // it only points to the key
    Kind next(); // End: of an array, or of the key

    double number = 0;
    std::string text; // UTF-8, or the bytes

private:
    std::string_view _in;
    size_t _at = 0;
};

bool is_number_key(std::string_view key, double& value);

struct KeyPath {
    enum class Form : uint8_t { None, String, List };
    Form form = Form::None;
    std::vector<std::string> paths;
};

struct Range {
    std::string lower, upper;
    bool has_lower = false, has_upper = false, lower_open = false, upper_open = false;
};

// Where the bytes of a value are: in the file, or in what a transaction has written so far
struct Place {
    uint64_t at = 0;
    uint32_t size = 0;
    const std::string* log = nullptr;
};

struct Record {
    Place value;
    std::string exact; // of the key, see KeyWriter
    std::string refs;  // the indexes and keys under which it is found there
};

struct IndexEntry {
    uint32_t split = 0; // the key starts with that of the index, and goes on with that of the record
    std::string exact;
};

struct Index {
    uint64_t id = 0;
    std::string name;
    KeyPath path;
    bool unique = false, multi = false;
    std::map<std::string, IndexEntry, std::less<>> entries;
};

// The numbers that a key generator makes end with 2^53
inline constexpr uint64_t kLastKey = uint64_t(1) << 53;

struct Store {
    uint64_t id = 0;
    std::string name;
    KeyPath path;
    bool generates = false;
    uint64_t next_key = 1; // kLastKey + 1: there are no more
    std::map<std::string, Record, std::less<>> records;
    std::vector<std::shared_ptr<Index>> indexes;

    Index* index(uint64_t wanted) const;
};

struct Database {
    uint64_t id = 0;
    std::string name;
    uint64_t version = 0;
    std::vector<std::shared_ptr<Store>> stores;

    Store* store(uint64_t wanted) const;
};

enum class Mode : uint8_t { ReadOnly, ReadWrite, VersionChange };

struct Event {
    enum class Type : uint8_t {
        Opened,        // request, connection
        Older,         // request, the version there is: it is higher than the wanted one
        Upgrade,       // request, connection, transaction, old version, new version
        Deleted,       // request, old version
        Listed,        // request: databases() can be asked
        Blocked,       // request, old version, new version or 0
        Failed,        // request: the file can not be used
        VersionChange, // connection, old version, new version or 0
        Started,       // transaction
        Refused,       // transaction: the file can not be used
        Import,        // the databases of an older file are to be taken over, see legacy()
        Ended,         // connection: its document is gone
    };
    Type type = Type::Started;
    double args[5] = {};
};

class Area;

// A JavaScript runtime with what it has open. Events come from any thread, all other calls from its own.
class Client {
public:
    Client() = default;
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    Area& area(const StorageKey& key, const OriginPlace& place);
    void leave(uint32_t document); // it is not shown any more: what it has open ends
    bool has_events() const { return _count.load(std::memory_order_acquire) != 0; }
    bool take(Event& event, uint32_t& area);
    void poll();             // what waits for the lock of another process
    double retry_ms() const; // when poll() has to run again, 0 if nothing waits

    std::vector<std::shared_ptr<Area>> areas; // by the number that the prelude has

private:
    friend class Area;
    mutable std::mutex _lock;
    std::vector<std::pair<Event, const Area*>> _events;
    std::atomic<size_t> _count{0};
    void push(const Area* area, const Event& event);
};

struct Found {
    bool any = false;
    std::string key, primary;   // exact ones
    std::string at, at_primary; // to go on from, as in Seek
    std::string value;
};

struct Seek {
    enum class Direction : uint8_t { Next, NextUnique, Prev, PrevUnique };
    Range range;
    Direction direction = Direction::Next;
    bool has_from = false;        // go on behind this entry
    std::string from, from_primary;
    std::string to, to_primary;   // not before this key
    uint32_t count = 1;
    bool with_value = false;
};

// The databases of an origin. All pages of a process share them; other processes may use the same file.
//
// File: "IDB2", the order of the bytes, three zeros; then for each transaction le32 size, le32 CRC-32 and that many bytes
// of changes. A transaction whose write was cut short has no right sum: it and what follows are not there.
class Area {
public:
    static uint64_t quota_bytes; // a transaction that would need more fails; tests set less

    Area(const StorageKey& key, const OriginPlace& place);
    ~Area();
    Area(const Area&) = delete;
    Area& operator=(const Area&) = delete;

    // --- Requests for a database: those with the same name one after the other (4.3) ---
    uint64_t open(Client& client, uint32_t document, std::string_view name, uint64_t version); // version 0: the one there is
    uint64_t remove(Client& client, uint32_t document, std::string_view name);
    uint64_t list(Client& client, uint32_t document);
    void told(uint64_t connection); // the event for a VersionChange has run
    void answered(uint64_t tx);      // of an upgrade: the request that opens the database has its answer, the next one for it may run
    void close(uint64_t connection);
    bool is_closed(uint64_t connection) const;
    std::vector<std::pair<std::string, uint64_t>> databases() const; // names and versions

    // --- Transactions, in the order in which they begin where their stores overlap ---
    uint64_t begin(Client& client, uint32_t document, uint64_t connection, Mode mode, std::vector<uint64_t> scope, bool strict);
    enum class Result { Ok, Exists, NotUnique, NoKeys, Gone, Full, Failed };
    Result commit(uint64_t tx);
    void abort(uint64_t tx);

    // --- Within a transaction that has started ---
    std::shared_ptr<const Database> database(uint64_t connection) const;
    struct IndexKeys {
        uint64_t index = 0;
        std::vector<std::pair<std::string, std::string>> keys; // and the exact ones
    };
    Result put(uint64_t tx, uint64_t store, const KeyWriter& key, std::string_view value, const std::vector<IndexKeys>& keys, bool replace, uint64_t& clash); // clash: the index that is not unique then
    Result next_key(uint64_t tx, uint64_t store, uint64_t& key);
    Result erase(uint64_t tx, uint64_t store, const Range& range);
    Result clear(uint64_t tx, uint64_t store);
    // index 0: the store itself
    Result find(uint64_t tx, uint64_t store, uint64_t index, const Seek& seek, Found& out);
    Result count(uint64_t tx, uint64_t store, uint64_t index, const Range& range, uint64_t& out);

    uint64_t new_id(); // for a store or an index that is to be made
    Result create_store(uint64_t tx, uint64_t id, std::string_view name, const KeyPath& path, bool generates, uint64_t next_key = 1);
    Result drop_store(uint64_t tx, uint64_t store);
    Result rename_store(uint64_t tx, uint64_t store, std::string_view name);
    Result create_index(uint64_t tx, uint64_t store, uint64_t id, std::string_view name, const KeyPath& path, bool unique, bool multi);
    Result index_record(uint64_t tx, uint64_t store, std::string_view key, const IndexKeys& keys); // of a record that is there
    Result drop_index(uint64_t tx, uint64_t store, uint64_t index);
    Result rename_index(uint64_t tx, uint64_t store, uint64_t index, std::string_view name);

    // --- A file of an older version: JSON, which the prelude reads. One transaction takes all of it over. ---
    std::string legacy();                                                // its text, once
    uint64_t import_database(std::string_view name, uint64_t version);   // the transaction, for what follows
    void end_import(bool damaged);

    uint64_t bytes_used(); // of quota_bytes

private:
    friend class Client;

    struct Connection {
        uint64_t id = 0, database = 0, version = 0;
        Client* client = nullptr;
        uint32_t document = 0;
        bool closing = false, told = true;
    };
    struct Request {
        uint64_t id = 0;
        Client* client = nullptr;
        uint32_t document = 0;
        enum class What : uint8_t { Open, Remove, List } what = What::Open;
        std::string name;
        uint64_t version = 0;
        enum class State : uint8_t { Waiting, Telling, Blocked, Running } state = State::Waiting;
        uint64_t connection = 0, tx = 0;
    };
    struct Undo {
        std::shared_ptr<Store> store; // that had `before` for the key, or nothing
        std::string key;
        Record before;
        bool had = false;
        std::function<void()> other; // for changes of another kind
    };
    struct Transaction {
        uint64_t id = 0;
        Client* client = nullptr;
        uint32_t document = 0;
        uint64_t connection = 0;
        std::shared_ptr<Database> db;
        Mode mode = Mode::ReadOnly;
        std::vector<uint64_t> scope; // ids of stores
        bool started = false, strict = false;
        std::string log;
        std::vector<Undo> undo;
        std::vector<std::shared_ptr<Store>> generated; // whose next_key has changed
    };

    // The bytes: a file, or memory for an area that has none
    class Log;

    mutable std::mutex _lock;
    std::unique_ptr<Log> _log;
    OriginFile _file;
    OriginLock _file_lock;
    bool _loaded = false, _waits_for_lock = false;
    bool _importing = false; // the file is an older one, which is not taken over yet
    const Client* _importer = nullptr;
    std::string _legacy;
    std::vector<std::shared_ptr<Database>> _databases;
    uint64_t _last_id = 0; // of databases, stores and indexes, in the file
    uint64_t _last_handle = 0;
    uint64_t _live = 0; // bytes that a new file would need
    std::vector<Connection> _connections;
    std::vector<Request> _requests;
    std::vector<std::unique_ptr<Transaction>> _transactions;

    static uint64_t weight(std::string_view key, const Record& record);

    Database* database_named(std::string_view name) const;
    std::shared_ptr<Database> database_with(uint64_t id) const;
    Connection* connection(uint64_t id);
    const Connection* connection(uint64_t id) const;
    Transaction* running(uint64_t id, bool writes = false) const;

    enum class Sync { Ok, Later };
    Sync sync();
    void load();
    bool replay(std::string_view batch, uint64_t at);
    bool compact();
    std::string read(const Place& place) const;

    void schedule();
    enum class Lock { Held, Later, Failed };
    Lock lock_file(); // and what other processes have written by then is known
    void import_file();
    bool advance(Request& request); // true: it is through
    bool all_closed(uint64_t database) const;
    bool may_start(size_t n) const;
    bool writer_runs(const Transaction* but = nullptr) const;
    void finish(uint64_t tx);
    void undo(Transaction& tx);
    void forget(Client& client, uint32_t document, bool all);

    static std::shared_ptr<Store> shared_store(const Transaction& tx, uint64_t id);
    void insert(Store& store, const std::string& key, Record record);
    bool take_out(Store& store, std::string_view key, Record& out);
    static void note_generated(Transaction& tx, const std::shared_ptr<Store>& store);
    static bool conflicts(const Store& store, std::string_view primary, const IndexKeys& keys);
};

// The area of an origin, shared by the process
std::shared_ptr<Area> area_of(const StorageKey& key, const OriginPlace& place);

} // namespace brwsr::idb
