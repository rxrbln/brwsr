// Indexed Database 3: the databases of an origin, their transactions and the file they are kept in
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/indexed_db.h"

#include "abi/endian.h"
#include "unicode/utf8.h"

#ifdef _WIN32
#include <io.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

namespace brwsr::idb {

namespace {

constexpr char kHigh = '\xFF'; // behind every key that starts with what is before it: no tag is as high

// --- Numbers and texts in the file ---

void put_num(std::string& out, uint64_t n) {
    for (; n >= 0x80; n >>= 7) out.push_back(static_cast<char>(n | 0x80));
    out.push_back(static_cast<char>(n));
}

void put_text(std::string& out, std::string_view s) {
    put_num(out, s.size());
    out.append(s);
}

struct Input { // what put_num() and put_text() have written
    std::string_view in;
    size_t at = 0;
    bool ok = true;

    bool done() const { return !ok || at == in.size(); }
    uint64_t num() {
        uint64_t n = 0;
        for (unsigned shift = 0; ok; shift += 7) {
            if (at == in.size() || shift > 63) {
                ok = false;
                break;
            }
            const auto c = static_cast<uint8_t>(in[at++]);
            n |= static_cast<uint64_t>(c & 0x7F) << shift;
            if (!(c & 0x80)) return n;
        }
        return 0;
    }
    std::string_view text() {
        const uint64_t n = num();
        if (!ok || in.size() - at < n) {
            ok = false;
            return {};
        }
        at += static_cast<size_t>(n);
        return in.substr(at - static_cast<size_t>(n), static_cast<size_t>(n));
    }
};

void put_path(std::string& out, const KeyPath& path) {
    put_num(out, static_cast<uint64_t>(path.form));
    put_num(out, path.paths.size());
    for (const std::string& p : path.paths) put_text(out, p);
}

KeyPath take_path(Input& in) {
    KeyPath path;
    const uint64_t form = in.num(), n = in.num();
    if (form > static_cast<uint64_t>(KeyPath::Form::List)) in.ok = false;
    path.form = static_cast<KeyPath::Form>(form);
    for (uint64_t i = 0; i < n && in.ok; ++i) path.paths.emplace_back(in.text());
    return path;
}

// CRC-32 of ISO 3309, as in PNG and ZIP
uint32_t checksum(std::string_view bytes) {
    static constexpr auto kTable = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = ~0u;
    for (const char c : bytes) crc = kTable[(crc ^ static_cast<uint8_t>(c)) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// What a transaction changed, in its order; the numbers are in files
enum class Op : uint8_t {
    Database = 1, // id, name, version
    DropDatabase, // id
    Store,        // database, id, name, path, generates, next key
    DropStore,    // database, id
    Clear,        // database, id
    Index,        // database, store, id, name, path, unique | multi << 1
    DropIndex,    // database, store, id
    Put,          // database, store, key, exact key, refs, value
    Remove,       // database, store, key
    NextKey,      // database, store, next key
    Refs,         // database, store, key, more refs
};

void put_op(std::string& out, Op op, std::initializer_list<uint64_t> ids) {
    out.push_back(static_cast<char>(op));
    for (const uint64_t id : ids) put_num(out, id);
}

// Calls fn(index id, key, exact key) for each
template <typename F> bool each_ref(std::string_view refs, F&& fn) {
    Input in{refs};
    while (!in.done()) {
        const uint64_t id = in.num();
        const std::string_view key = in.text(), exact = in.text();
        if (in.ok) fn(id, key, exact);
    }
    return in.ok;
}

void put_ref(std::string& refs, uint64_t index, std::string_view key, std::string_view exact) {
    put_num(refs, index);
    put_text(refs, key);
    put_text(refs, exact);
}

constexpr size_t kHeader = 8, kFrame = 8; // of the file; of each transaction

std::string file_header() {
    std::string h = "IDB2";
    const uint16_t one = 1;
    h.push_back(static_cast<char>(*reinterpret_cast<const uint8_t*>(&one))); // values have the bytes of this machine
    h.append(3, '\0');
    return h;
}

std::string frame(std::string_view batch) {
    uint8_t le[kFrame];
    abi::wr_le32(le, static_cast<uint32_t>(batch.size()));
    abi::wr_le32(le + 4, checksum(batch));
    return std::string(reinterpret_cast<const char*>(le), sizeof le);
}

bool write_at(int fd, uint64_t at, std::string_view bytes) {
#ifdef _WIN32
    if (::_lseeki64(fd, static_cast<__int64>(at), SEEK_SET) < 0) return false;
#endif
    while (!bytes.empty()) {
        const size_t most = std::min<size_t>(bytes.size(), 1u << 30);
#ifdef _WIN32
        const auto n = ::_write(fd, bytes.data(), static_cast<unsigned>(most));
#else
        const auto n = ::pwrite(fd, bytes.data(), most, static_cast<off_t>(at));
#endif
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(static_cast<size_t>(n));
        at += static_cast<uint64_t>(n);
    }
    return true;
}

bool cut_file(int fd, uint64_t size) {
#ifdef _WIN32
    return ::_chsize_s(fd, static_cast<__int64>(size)) == 0;
#else
    return ::ftruncate(fd, static_cast<off_t>(size)) == 0;
#endif
}

bool disk_is_full() {
#ifdef EDQUOT
    if (errno == EDQUOT) return true;
#endif
    return errno == ENOSPC;
}

bool flush_file(int fd) {
#ifdef _WIN32
    return ::_commit(fd) == 0;
#else
    return ::fsync(fd) == 0;
#endif
}

} // namespace

// --- Keys ---

void KeyWriter::num(Tag tag, double v) {
    const auto bytes = [&](std::string& out, double d) {
        uint64_t bits;
        std::memcpy(&bits, &d, sizeof bits);
        bits = bits >> 63 ? ~bits : bits | uint64_t(1) << 63;
        for (int i = 56; i >= 0; i -= 8) out.push_back(static_cast<char>(bits >> i));
    };
    put(tag);
    bytes(key, v == 0 ? 0.0 : v);
    bytes(_exact, v);
    _minus_zero = _minus_zero || (v == 0 && 1 / v < 0);
}

// By units of UTF-16: 1 to 3 bytes for each, of which the first is not 0
void KeyWriter::string(std::string_view utf8) {
    const auto unit = [&](uint32_t u) {
        if (u < 0x7F) return put(static_cast<char>(u + 1));
        const uint32_t v = u - 0x7F;
        if (v < 0x4000) {
            put(static_cast<char>(0x80 | v >> 8));
        } else {
            put(static_cast<char>(0xC0));
            put(static_cast<char>(v >> 8));
        }
        put(static_cast<char>(v));
    };
    put(kString);
    const char* p = utf8.data();
    for (const char* const end = p + utf8.size(); p != end;) {
        uint32_t c = utf8::take_wtf(p, end);
        if (c == utf8::kInvalid) c = utf8::kReplacement;
        if (c > 0xFFFF) {
            unit(0xD800 + ((c - 0x10000) >> 10));
            unit(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            unit(c);
        }
    }
    put(kEnd);
}

void KeyWriter::binary(std::string_view bytes) {
    put(kBinary);
    for (const char c : bytes) {
        if (static_cast<uint8_t>(c) < 2) put(1), put(static_cast<char>(c + 1));
        else put(c);
    }
    put(kEnd);
}

KeyWriter KeyWriter::of(std::string_view key, std::string_view exact) {
    KeyWriter w;
    w.key = key;
    w._exact = exact;
    w._minus_zero = !exact.empty();
    return w;
}

void KeyWriter::begin_array() { put(kArray); }
void KeyWriter::end_array() { put(kEnd); }

KeyReader::Kind KeyReader::next() {
    if (_at == _in.size()) return Kind::End;
    const auto byte = [&] { return _at < _in.size() ? static_cast<uint8_t>(_in[_at++]) : 0u; };
    const auto tag = static_cast<KeyWriter::Tag>(_in[_at++]);
    switch (tag) {
    case KeyWriter::kEnd: return Kind::End;
    case KeyWriter::kArray: return Kind::Array;
    case KeyWriter::kNumber:
    case KeyWriter::kDate: {
        if (_in.size() - _at < 8) return Kind::Bad;
        uint64_t bits = 0;
        for (int i = 0; i < 8; ++i) bits = bits << 8 | byte();
        bits = bits >> 63 ? bits & ~(uint64_t(1) << 63) : ~bits;
        std::memcpy(&number, &bits, sizeof number);
        return tag == KeyWriter::kDate ? Kind::Date : Kind::Number;
    }
    case KeyWriter::kString: {
        std::vector<uint16_t> units;
        for (uint32_t c; (c = byte()) != 0;) {
            if (c < 0x80) units.push_back(static_cast<uint16_t>(c - 1));
            else {
                const uint32_t high = c == 0xC0 ? byte() : c & 0x3F;
                units.push_back(static_cast<uint16_t>((high << 8 | byte()) + 0x7F));
            }
        }
        text.clear();
        for (size_t i = 0; i < units.size(); ++i) {
            uint32_t c = units[i];
            if (c >> 10 == 0x36 && i + 1 < units.size() && units[i + 1] >> 10 == 0x37) c = 0x10000 + ((c & 0x3FF) << 10 | (units[++i] & 0x3FF));
            char out[utf8::kMostBytes];
            text.append(out, utf8::encode(c, out));
        }
        return Kind::String;
    }
    case KeyWriter::kBinary:
        text.clear();
        for (uint32_t c; (c = byte()) != 0;) text.push_back(static_cast<char>(c == 1 ? byte() - 1 : c));
        return Kind::Binary;
    }
    return Kind::Bad;
}

bool is_number_key(std::string_view key, double& value) {
    KeyReader r(key);
    if (r.next() != KeyReader::Kind::Number) return false;
    value = r.number;
    return true;
}

Index* Store::index(uint64_t wanted) const {
    for (const auto& i : indexes)
        if (i->id == wanted) return i.get();
    return nullptr;
}

Store* Database::store(uint64_t wanted) const {
    for (const auto& s : stores)
        if (s->id == wanted) return s.get();
    return nullptr;
}

// --- The bytes ---

class Area::Log {
public:
    explicit Log(std::string path) : _path(std::move(path)) { forget(); }
    ~Log() { close(); }
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;

    bool in_file() const { return !_path.empty(); }
    uint64_t size() const { return _end; }
    // What is there makes no sense from size() on, or as a whole: nothing can be appended
    bool is_damaged() const { return _damaged; }
    void set_damaged() { _damaged = true; }

    // The file as it is now, from its start; false if it cannot be used
    bool open() {
        forget();
        if (!in_file()) return true;
        _fd = open_shared(_path, false);
        if (_fd < 0) return errno == ENOENT;
        _stamp = FileStamp::of(_fd);
        return _stamp.present;
    }
    void leave_file() { // memory from now on
        close();
        _path.clear();
        forget();
    }

    bool replaced() const { // another file has the name now, or there is none any more, or it was written from the start
        if (!in_file()) return false;
        const FileStamp now = FileStamp::at(_path);
        return (_fd >= 0 && now.size < _end) || now.present != _stamp.present || now.index != _stamp.index || now.volume != _stamp.volume;
    }
    bool changed() const { return in_file() && FileStamp::at(_path) != _stamp; }
    void note() { // all that is there now has been read
        if (_fd >= 0) _stamp = FileStamp::of(_fd);
    }

    std::string all() const {
        std::string out;
        if (_fd >= 0) read_raw(0, FileStamp::of(_fd).size, out);
        return out;
    }

    // The next transaction; false if there is none that is complete
    bool next(std::string& batch, uint64_t& at) {
        const uint64_t size = _fd < 0 ? 0 : FileStamp::of(_fd).size;
        std::string head;
        if (_damaged || size < _end || size - _end < kFrame || !read_raw(_end, kFrame, head)) return false;
        const auto* p = reinterpret_cast<const uint8_t*>(head.data());
        const uint64_t n = abi::rd_le32(p), room = size - _end - kFrame;
        if (n > room) return false; // cut short
        if (!read_raw(_end + kFrame, n, batch) || checksum(batch) != abi::rd_le32(p + 4)) {
            _damaged = n < room; // the last one may have been cut short when the machine lost its power
            return false;
        }
        at = _end + kFrame;
        _end = at + n;
        return true;
    }

    // Returns where the transaction is, 0 if it was not written
    uint64_t append(std::string_view batch, bool strict) {
        const std::string head = frame(batch);
        const uint64_t at = _end + kFrame;
        if (!in_file()) {
            _memory.append(head).append(batch);
        } else {
            if (_fd < 0) {
                _fd = open_shared(_path, true);
                if (_fd < 0) return 0;
            }
            // Nothing of a transaction that was cut short stays behind this one
            const bool ok = (_end > kHeader || write_at(_fd, 0, file_header())) && cut_file(_fd, _end) && write_at(_fd, _end, head) && write_at(_fd, at, batch) &&
                            (!strict || flush_file(_fd));
            if (!ok) {
                const int why = errno;
                (void)cut_file(_fd, _end);
                note();
                errno = why;
                return 0;
            }
        }
        _end = at + batch.size();
        note();
        return at;
    }

    std::string read(uint64_t at, uint64_t size) const {
        std::string out;
        if (!read_raw(at, size, out)) out.clear();
        return out;
    }

    // A new file, or new memory; take_new() puts it in the place of this one
    bool begin_new() {
        _new_end = kHeader;
        _new_memory = file_header();
        if (!in_file()) return true;
        _new_fd = open_shared(_path + ".new", true, true);
        return _new_fd >= 0 && write_at(_new_fd, 0, _new_memory);
    }
    uint64_t append_new(std::string_view batch) {
        const std::string head = frame(batch);
        const uint64_t at = _new_end + kFrame;
        if (!in_file()) _new_memory.append(head).append(batch);
        else if (!write_at(_new_fd, _new_end, head) || !write_at(_new_fd, at, batch)) return 0;
        _new_end = at + batch.size();
        return at;
    }
    bool take_new(const OriginFile& file) {
        if (in_file()) {
            if (!flush_file(_new_fd) || (_damaged && !file.set_aside()) || !put_in_place(_path + ".new", _path)) return false;
            if (_fd >= 0) ::close(_fd);
            _fd = std::exchange(_new_fd, -1);
        } else {
            _memory = std::move(_new_memory);
        }
        _new_memory.clear();
        _damaged = false;
        _end = _new_end;
        note();
        return true;
    }
    void drop_new() {
        if (_new_fd >= 0) {
            ::close(std::exchange(_new_fd, -1));
            std::remove((_path + ".new").c_str());
        }
        _new_memory.clear();
    }

private:
    std::string _path, _memory, _new_memory;
    int _fd = -1, _new_fd = -1;
    uint64_t _end = 0, _new_end = 0;
    bool _damaged = false;
    FileStamp _stamp;

    void close() {
        drop_new();
        if (_fd >= 0) ::close(std::exchange(_fd, -1));
    }
    void forget() {
        close();
        _memory = in_file() ? std::string() : file_header();
        _end = kHeader;
        _damaged = false;
        _stamp = {};
    }
    bool read_raw(uint64_t at, uint64_t size, std::string& out) const {
        if (!in_file()) {
            if (at > _memory.size() || _memory.size() - at < size) return false;
            out.assign(_memory.data() + at, static_cast<size_t>(size));
            return true;
        }
        if (_fd < 0) return false;
        out.resize(static_cast<size_t>(size));
#ifdef _WIN32
        if (::_lseeki64(_fd, static_cast<__int64>(at), SEEK_SET) < 0) return false;
#endif
        for (size_t got = 0; got < out.size();) {
            const size_t want = std::min<size_t>(out.size() - got, 1u << 30);
#ifdef _WIN32
            const auto n = ::_read(_fd, out.data() + got, static_cast<unsigned>(want));
#else
            const auto n = ::pread(_fd, out.data() + got, want, static_cast<off_t>(at + got));
#endif
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return true;
    }
};

// --- Clients ---

Client::~Client() {
    for (const auto& a : areas) a->forget(*this, 0, true);
}

Area& Client::area(const StorageKey& key, const OriginPlace& place) {
    const auto wanted = area_of(key, place);
    const auto it = std::find(areas.begin(), areas.end(), wanted);
    if (it == areas.end()) areas.push_back(wanted);
    return *wanted;
}

void Client::leave(uint32_t document) {
    for (const auto& a : areas) a->forget(*this, document, false);
}

void Client::push(const Area* area, const Event& event) {
    const std::lock_guard<std::mutex> hold(_lock);
    _events.emplace_back(event, area);
    _count.store(_events.size(), std::memory_order_release);
}

bool Client::take(Event& event, uint32_t& area) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (_events.empty()) return false;
    event = _events.front().first;
    const Area* const from = _events.front().second;
    _events.erase(_events.begin());
    _count.store(_events.size(), std::memory_order_release);
    area = 0;
    while (area < areas.size() && areas[area].get() != from) ++area;
    return area < areas.size();
}

void Client::poll() {
    for (const auto& a : areas) {
        const std::lock_guard<std::mutex> hold(a->_lock);
        if (a->_waits_for_lock) a->schedule();
    }
}

double Client::retry_ms() const {
    for (const auto& a : areas) {
        const std::lock_guard<std::mutex> hold(a->_lock);
        if (a->_waits_for_lock) return 10.0;
    }
    return 0.0;
}

std::shared_ptr<Area> area_of(const StorageKey& key, const OriginPlace& place) {
    static std::mutex lock;
    static std::map<std::pair<StorageKey, std::string>, std::weak_ptr<Area>> areas;
    const std::lock_guard<std::mutex> hold(lock);
    for (auto it = areas.begin(); it != areas.end();) it = it->second.expired() ? areas.erase(it) : std::next(it);
    std::weak_ptr<Area>& known = areas[{key, place.path}];
    std::shared_ptr<Area> area = known.lock();
    if (!area) known = area = std::make_shared<Area>(key, place);
    return area;
}

// --- The area: what it has ---

uint64_t Area::quota_bytes = uint64_t(1) << 30;

Area::Area(const StorageKey&, const OriginPlace& place) : _log(std::make_unique<Log>(place.path)), _file(place), _file_lock(place) {}
Area::~Area() = default;

uint64_t Area::weight(std::string_view key, const Record& r) { return 24 + key.size() + r.exact.size() + r.refs.size() + r.value.size; }

Database* Area::database_named(std::string_view name) const {
    for (const auto& d : _databases)
        if (d->name == name) return d.get();
    return nullptr;
}

std::shared_ptr<Database> Area::database_with(uint64_t id) const {
    for (const auto& d : _databases)
        if (d->id == id) return d;
    return nullptr;
}

const Area::Connection* Area::connection(uint64_t id) const {
    for (const Connection& c : _connections)
        if (c.id == id) return &c;
    return nullptr;
}
Area::Connection* Area::connection(uint64_t id) { return const_cast<Connection*>(std::as_const(*this).connection(id)); }

Area::Transaction* Area::running(uint64_t id, bool writes) const {
    for (const auto& t : _transactions)
        if (t->id == id) return t->started && t->db && (!writes || t->mode != Mode::ReadOnly) ? t.get() : nullptr;
    return nullptr;
}

std::string Area::read(const Place& place) const {
    return place.log ? place.log->substr(static_cast<size_t>(place.at), place.size) : _log->read(place.at, place.size);
}

void Area::insert(Store& store, const std::string& key, Record record) {
    each_ref(record.refs, [&](uint64_t id, std::string_view k, std::string_view exact) {
        if (Index* i = store.index(id)) i->entries[std::string(k) + key] = {static_cast<uint32_t>(k.size()), std::string(exact)};
    });
    _live += weight(key, record);
    store.records[key] = std::move(record);
}

bool Area::take_out(Store& store, std::string_view key, Record& out) {
    const auto it = store.records.find(std::string(key));
    if (it == store.records.end()) return false;
    out = std::move(it->second);
    _live -= weight(key, out);
    store.records.erase(it);
    each_ref(out.refs, [&](uint64_t id, std::string_view k, std::string_view) {
        Index* i = store.index(id);
        if (!i) return;
        if (const auto at = i->entries.find(std::string(k).append(key)); at != i->entries.end()) i->entries.erase(at);
    });
    return true;
}

// --- The area: reading its file ---

bool Area::replay(std::string_view batch, uint64_t at) {
    Input in{batch};
    const auto known_store = [&]() -> Store* {
        const auto db = database_with(in.num());
        Store* s = db ? db->store(in.num()) : nullptr;
        if (!s) in.ok = false;
        return s;
    };
    while (!in.done()) {
        const auto op = static_cast<Op>(in.in[in.at++]);
        switch (op) {
        case Op::Database: {
            const uint64_t id = in.num();
            const std::string_view name = in.text();
            const uint64_t version = in.num();
            auto db = database_with(id);
            if (!db) _databases.push_back(db = std::make_shared<Database>());
            db->id = id;
            db->name = name;
            db->version = version;
            _last_id = std::max(_last_id, id);
            break;
        }
        case Op::DropDatabase: {
            const uint64_t id = in.num();
            if (const auto db = database_with(id)) {
                for (const auto& s : db->stores)
                    for (const auto& [key, r] : s->records) _live -= weight(key, r);
            }
            std::erase_if(_databases, [&](const auto& d) { return d->id == id; });
            break;
        }
        case Op::Store: {
            const auto db = database_with(in.num());
            const uint64_t id = in.num();
            const std::string_view name = in.text();
            KeyPath path = take_path(in);
            const bool generates = in.num() != 0;
            const uint64_t next = in.num();
            if (!db || !in.ok) return false;
            Store* s = db->store(id);
            if (!s) {
                db->stores.push_back(std::make_shared<Store>());
                s = db->stores.back().get();
            }
            s->id = id;
            s->name = name;
            s->path = std::move(path);
            s->generates = generates;
            s->next_key = next;
            _last_id = std::max(_last_id, id);
            break;
        }
        case Op::DropStore:
        case Op::Clear: {
            const auto db = database_with(in.num());
            const uint64_t id = in.num();
            Store* s = db ? db->store(id) : nullptr;
            if (!s) return false;
            for (const auto& [key, r] : s->records) _live -= weight(key, r);
            s->records.clear();
            for (const auto& i : s->indexes) i->entries.clear();
            if (op == Op::DropStore) std::erase_if(db->stores, [&](const auto& x) { return x->id == id; });
            break;
        }
        case Op::Index: {
            Store* s = known_store();
            const uint64_t id = in.num();
            const std::string_view name = in.text();
            KeyPath path = take_path(in);
            const uint64_t flags = in.num();
            if (!s || !in.ok) return false;
            Index* i = s->index(id);
            if (!i) {
                s->indexes.push_back(std::make_shared<Index>());
                i = s->indexes.back().get();
            }
            i->id = id;
            i->name = name;
            i->path = std::move(path);
            i->unique = flags & 1;
            i->multi = flags & 2;
            _last_id = std::max(_last_id, id);
            break;
        }
        case Op::DropIndex: {
            Store* s = known_store();
            const uint64_t id = in.num();
            if (s) std::erase_if(s->indexes, [&](const auto& x) { return x->id == id; });
            break;
        }
        case Op::Put: {
            Store* s = known_store();
            const std::string key(in.text());
            Record r;
            r.exact = in.text();
            r.refs = in.text();
            const std::string_view value = in.text();
            if (!s || !in.ok) return false;
            r.value.size = static_cast<uint32_t>(value.size());
            r.value.at = at + in.at - value.size();
            Record before;
            take_out(*s, key, before);
            insert(*s, key, std::move(r));
            break;
        }
        case Op::Remove: {
            Store* s = known_store();
            const std::string_view key = in.text();
            Record before;
            if (s && in.ok) take_out(*s, key, before);
            break;
        }
        case Op::NextKey: {
            Store* s = known_store();
            const uint64_t next = in.num();
            if (s && in.ok) s->next_key = next;
            break;
        }
        case Op::Refs: {
            Store* s = known_store();
            const std::string key(in.text());
            const std::string_view refs = in.text();
            if (!s || !in.ok) return false;
            Record r;
            if (!take_out(*s, key, r)) return false;
            r.refs += refs;
            insert(*s, key, std::move(r));
            break;
        }
        default: return false;
        }
    }
    return in.ok;
}

// Reads the file from the start
void Area::load() {
    _databases.clear();
    _live = 0;
    _loaded = true;
    _legacy.clear();
    if (!_log->open()) {
        std::fprintf(stderr, "[indexeddb] cannot read the file, the databases are in memory: %s\n", std::strerror(errno));
        _log->leave_file();
        return;
    }
    const std::string head = _log->read(0, kHeader);
    if (head == file_header()) return;
    std::string text = _log->all();
    if (text.empty()) return;
    // "IDB1", le32 version, le32 size, JSON. The first files had the JSON alone.
    if (text.starts_with("IDB1")) {
        const auto* p = reinterpret_cast<const uint8_t*>(text.data());
        const bool ok = text.size() >= 12 && abi::rd_le32(p + 4) == 1 && abi::rd_le32(p + 8) <= text.size() - 12;
        text = ok ? text.substr(12, abi::rd_le32(p + 8)) : std::string();
    }
    if (text.starts_with("{") && text.find('\0') == std::string::npos) {
        _legacy = std::move(text);
        _importing = true;
    } else {
        _log->set_damaged();
    }
}

// Takes over what other processes have written. Later: not while transactions read what was there before.
Area::Sync Area::sync() {
    if (_importing) return Sync::Later;
    if (_loaded && !_log->changed()) return Sync::Ok;
    if (std::any_of(_transactions.begin(), _transactions.end(), [](const auto& t) { return t->started; })) return Sync::Later;
    if (!_loaded || _log->replaced()) load();
    if (_importing) return Sync::Later;
    std::string batch;
    uint64_t at = 0;
    while (_log->next(batch, at)) {
        if (!replay(batch, at)) _log->set_damaged();
    }
    if (_log->is_damaged()) std::fprintf(stderr, "[indexeddb] the file is damaged, what is before that is used\n");
    _log->note();
    // Another database can have the number now, or its stores have changed: nothing goes on with the old ones
    for (Connection& c : _connections) {
        const auto db = database_with(c.database);
        if (c.closing || (db && db->version == c.version)) continue;
        c.client->push(this, {Event::Type::VersionChange, {double(c.id), double(c.version), db ? double(db->version) : 0.0}});
    }
    return Sync::Ok;
}

// --- The area: writing its file ---

namespace {

void put_database(std::string& out, const Database& db) {
    put_op(out, Op::Database, {db.id});
    put_text(out, db.name);
    put_num(out, db.version);
}

void put_store(std::string& out, const Database& db, const Store& s) {
    put_op(out, Op::Store, {db.id, s.id});
    put_text(out, s.name);
    put_path(out, s.path);
    put_num(out, s.generates);
    put_num(out, s.next_key);
}

void put_index(std::string& out, const Database& db, const Store& s, const Index& i) {
    put_op(out, Op::Index, {db.id, s.id, i.id});
    put_text(out, i.name);
    put_path(out, i.path);
    put_num(out, (i.unique ? 1u : 0u) | (i.multi ? 2u : 0u));
}

} // namespace

// A new file with what there is, in transactions of a few megabytes. Not while a transaction has uncommitted changes.
bool Area::compact() {
    struct Moved {
        Record* record;
        uint64_t at;
    };
    constexpr size_t kPart = 8u << 20;
    std::vector<Moved> moved;
    size_t placed = 0;
    std::string part;
    bool ok = _log->begin_new();
    const auto flush = [&] {
        const uint64_t at = ok && !part.empty() ? _log->append_new(part) : 0;
        ok = ok && (at || part.empty());
        for (; placed < moved.size(); ++placed) moved[placed].at += at;
        part.clear();
    };
    for (const auto& db : _databases) {
        put_database(part, *db);
        for (const auto& s : db->stores) {
            put_store(part, *db, *s);
            for (const auto& i : s->indexes) put_index(part, *db, *s, *i);
            for (auto& [key, r] : s->records) {
                std::string refs; // without those of deleted indexes
                each_ref(r.refs, [&](uint64_t id, std::string_view k, std::string_view exact) {
                    if (s->index(id)) put_ref(refs, id, k, exact);
                });
                const std::string value = read(r.value);
                ok = ok && value.size() == r.value.size;
                if (!ok) break;
                put_op(part, Op::Put, {db->id, s->id});
                put_text(part, key);
                put_text(part, r.exact);
                put_text(part, refs);
                put_text(part, value);
                moved.push_back({&r, part.size() - value.size()});
                if (part.size() >= kPart) flush();
            }
        }
    }
    flush();
    if (!ok || !_log->take_new(_file)) {
        _log->drop_new(); // the file stays as it is
        return false;
    }
    for (const Moved& m : moved) m.record->value = {m.at, m.record->value.size, nullptr};
    return true;
}

// --- The area: who may do what ---

bool Area::writer_runs(const Transaction* but) const {
    return std::any_of(_transactions.begin(), _transactions.end(), [&](const auto& t) { return t.get() != but && t->started && t->mode != Mode::ReadOnly; });
}

Area::Lock Area::lock_file() {
    if (_log->in_file() && !_file_lock.held()) {
        switch (_file_lock.acquire()) {
        case OriginLock::State::Held: break;
        case OriginLock::State::Busy: _waits_for_lock = true; return Lock::Later;
        case OriginLock::State::Failed: return Lock::Failed;
        }
    }
    if (sync() == Sync::Ok) return !_log->is_damaged() || compact() ? Lock::Held : Lock::Failed;
    if (!writer_runs()) _file_lock.release(); // when the transactions that read have ended
    return Lock::Later;
}

// The file stays as it is until all of it has been taken over
void Area::import_file() {
    if (_importer) return;
    if (!_file_lock.held()) {
        const OriginLock::State state = _file_lock.acquire();
        if (state == OriginLock::State::Busy) {
            _waits_for_lock = true;
            return;
        }
        if (_log->changed()) { // somebody else did it
            _importing = false;
            _loaded = false;
            if (sync() == Sync::Ok || !_importing) return;
        }
    }
    Client* client = !_requests.empty() ? _requests.front().client : nullptr;
    if (!client) return;
    _importer = client;
    client->push(this, {Event::Type::Import, {}});
}

// Starts what can start, in the order in which it was asked for
void Area::schedule() {
    _waits_for_lock = false;
    if (!_requests.empty() || !_transactions.empty()) (void)sync();
    if (_importing) import_file();
    if (_importing) return;
    for (size_t i = 0; i < _requests.size();) {
        bool first = true; // of those for its database
        for (size_t k = 0; k < i && first; ++k) first = _requests[k].name != _requests[i].name || _requests[k].what == Request::What::List;
        if ((first || _requests[i].what == Request::What::List) && advance(_requests[i])) _requests.erase(_requests.begin() + static_cast<ptrdiff_t>(i));
        else ++i;
    }
    for (size_t i = 0; i < _transactions.size(); ++i) {
        Transaction& t = *_transactions[i];
        if (t.started || !may_start(i)) continue;
        if (t.mode != Mode::ReadOnly) {
            const Lock lock = lock_file();
            if (lock == Lock::Later) break; // those after it would keep the file from being read
            if (lock == Lock::Failed) {
                t.client->push(this, {Event::Type::Refused, {double(t.id)}});
                _transactions.erase(_transactions.begin() + static_cast<ptrdiff_t>(i--));
                continue;
            }
        }
        const Connection* c = connection(t.connection);
        t.db = c ? database_with(c->database) : nullptr;
        if (!t.db) { // another process has deleted it
            t.client->push(this, {Event::Type::Refused, {double(t.id)}});
            _transactions.erase(_transactions.begin() + static_cast<ptrdiff_t>(i--));
            continue;
        }
        t.started = true;
        t.client->push(this, {Event::Type::Started, {double(t.id)}});
    }
    if (!writer_runs()) _file_lock.release();
}

bool Area::may_start(size_t n) const {
    const Transaction& t = *_transactions[n];
    const Connection* const own = connection(t.connection);
    for (size_t i = 0; i < n; ++i) {
        const Transaction& o = *_transactions[i];
        if (o.mode == Mode::ReadOnly && t.mode == Mode::ReadOnly) continue;
        const Connection* const c = connection(o.connection);
        if (own && c && own->database != c->database) continue;
        if (o.mode == Mode::VersionChange || t.mode == Mode::VersionChange) return false;
        for (const uint64_t id : t.scope)
            if (std::find(o.scope.begin(), o.scope.end(), id) != o.scope.end()) return false;
    }
    return true;
}

// A connection is closed when its transactions are through, too
bool Area::all_closed(uint64_t database) const {
    return std::all_of(_connections.begin(), _connections.end(), [&](const Connection& c) {
        return c.database != database || (c.closing && std::none_of(_transactions.begin(), _transactions.end(), [&](const auto& t) { return t->connection == c.id; }));
    });
}

bool Area::advance(Request& r) {
    const auto tell = [&](Event::Type type, std::initializer_list<double> args) {
        Event e{type, {double(r.id)}};
        std::copy(args.begin(), args.end(), e.args + 1);
        r.client->push(this, e);
        return true;
    };
    if (r.what == Request::What::List) return tell(Event::Type::Listed, {});
    if (r.state == Request::State::Running) return false;
    const bool removes = r.what == Request::What::Remove;
    for (;;) {
        Database* const db = database_named(r.name);
        const uint64_t old = db ? db->version : 0, wanted = removes ? 0 : r.version ? r.version : std::max<uint64_t>(old, 1);
        if (removes ? !db : old >= wanted) {
            if (removes) return tell(Event::Type::Deleted, {0});
            if (old > wanted) return tell(Event::Type::Older, {double(old)});
            _connections.push_back({++_last_handle, db->id, old, r.client, r.document});
            return tell(Event::Type::Opened, {double(_connections.back().id)});
        }
        const auto others = [&](auto&& fn) {
            for (Connection& c : _connections)
                if (db && c.database == db->id) fn(c);
        };
        if (r.state == Request::State::Waiting) {
            r.state = Request::State::Telling;
            others([&](Connection& c) {
                if (c.closing) return;
                c.told = false;
                c.client->push(this, {Event::Type::VersionChange, {double(c.id), double(old), double(wanted)}});
            });
        }
        if (r.state == Request::State::Telling) {
            bool told = true, closed = true;
            others([&](const Connection& c) {
                told = told && (c.told || c.closing);
                closed = closed && c.closing;
            });
            if (!told) return false;
            if (!closed) tell(Event::Type::Blocked, {double(old), double(wanted)});
            r.state = Request::State::Blocked;
        }
        if (db && !all_closed(db->id)) return false;
        switch (lock_file()) {
        case Lock::Later: return false;
        case Lock::Failed: return tell(Event::Type::Failed, {});
        case Lock::Held: break;
        }
        // Another process can have changed it before we had the lock
        if (const Database* now = database_named(r.name); now != db || (now && now->version != old)) continue;
        if (removes) {
            std::string log;
            put_op(log, Op::DropDatabase, {db->id});
            if (!_log->append(log, false)) return tell(Event::Type::Failed, {});
            replay(log, 0);
            return tell(Event::Type::Deleted, {double(old)});
        }
        auto t = std::make_unique<Transaction>();
        t->id = ++_last_handle;
        t->client = r.client;
        t->document = r.document;
        t->mode = Mode::VersionChange;
        t->started = true;
        if (db) {
            t->db = database_with(db->id);
            t->undo.push_back({nullptr, {}, {}, false, [d = t->db, old] { d->version = old; }});
        } else {
            t->db = std::make_shared<Database>();
            t->db->id = ++_last_id;
            t->db->name = r.name;
            _databases.push_back(t->db);
            t->undo.push_back({nullptr, {}, {}, false, [this, id = t->db->id] { std::erase_if(_databases, [&](const auto& d) { return d->id == id; }); }});
        }
        t->db->version = wanted;
        put_database(t->log, *t->db);
        _connections.push_back({++_last_handle, t->db->id, wanted, r.client, r.document});
        t->connection = r.connection = _connections.back().id;
        r.tx = t->id;
        r.state = Request::State::Running;
        tell(Event::Type::Upgrade, {double(r.connection), double(r.tx), double(old), double(wanted)});
        _transactions.push_back(std::move(t));
        return false;
    }
}

void Area::undo(Transaction& t) {
    for (auto u = t.undo.rbegin(); u != t.undo.rend(); ++u) {
        if (u->other) {
            u->other();
            continue;
        }
        Record gone;
        take_out(*u->store, u->key, gone);
        if (u->had) insert(*u->store, u->key, std::move(u->before));
    }
    t.undo.clear();
}

void Area::finish(uint64_t tx) {
    std::erase_if(_transactions, [&](const auto& t) { return t->id == tx; });
    std::erase_if(_connections, [&](const Connection& c) {
        return c.closing && std::none_of(_transactions.begin(), _transactions.end(), [&](const auto& t) { return t->connection == c.id; });
    });
    if (!writer_runs()) _file_lock.release();
    schedule();
}

void Area::forget(Client& client, uint32_t document, bool all) {
    const std::lock_guard<std::mutex> hold(_lock);
    const auto gone = [&](const auto& x) { return x.client == &client && (all || x.document == document); };
    std::erase_if(_requests, gone);
    std::vector<uint64_t> ended;
    for (const auto& t : _transactions)
        if (gone(*t)) ended.push_back(t->id);
    for (Connection& c : _connections) {
        if (!gone(c)) continue;
        c.closing = true;
        if (!all) client.push(this, {Event::Type::Ended, {double(c.id)}});
    }
    if (_importer == &client && all) { // from the start, by another one
        _importer = nullptr;
        _importing = _loaded = false;
        std::erase_if(_transactions, [](const auto& t) { return !t->client; });
        _databases.clear();
    }
    for (const uint64_t id : ended) {
        const auto t = std::find_if(_transactions.begin(), _transactions.end(), [&](const auto& x) { return x->id == id; });
        if (t != _transactions.end()) undo(**t);
    }
    std::erase_if(_transactions, [&](const auto& t) { return gone(*t); });
    finish(0);
}

uint64_t Area::open(Client& client, uint32_t document, std::string_view name, uint64_t version) {
    const std::lock_guard<std::mutex> hold(_lock);
    const uint64_t id = ++_last_handle;
    _requests.push_back({id, &client, document, Request::What::Open, std::string(name), version});
    schedule();
    return id;
}

uint64_t Area::remove(Client& client, uint32_t document, std::string_view name) {
    const std::lock_guard<std::mutex> hold(_lock);
    const uint64_t id = ++_last_handle;
    _requests.push_back({id, &client, document, Request::What::Remove, std::string(name)});
    schedule();
    return id;
}

uint64_t Area::list(Client& client, uint32_t document) {
    const std::lock_guard<std::mutex> hold(_lock);
    const uint64_t id = ++_last_handle;
    _requests.push_back({id, &client, document, Request::What::List, {}});
    schedule();
    return id;
}

void Area::told(uint64_t id) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (Connection* c = connection(id)) c->told = true;
    schedule();
}

void Area::answered(uint64_t tx) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (std::erase_if(_requests, [&](const Request& r) { return r.state == Request::State::Running && r.tx == tx; })) schedule();
}

void Area::close(uint64_t id) {
    const std::lock_guard<std::mutex> hold(_lock);
    Connection* c = connection(id);
    if (!c || c->closing) return;
    c->closing = true;
    finish(0);
}

bool Area::is_closed(uint64_t id) const {
    const std::lock_guard<std::mutex> hold(_lock);
    const Connection* c = connection(id);
    return !c || c->closing;
}

std::vector<std::pair<std::string, uint64_t>> Area::databases() const {
    const std::lock_guard<std::mutex> hold(_lock);
    std::vector<std::pair<std::string, uint64_t>> out;
    for (const auto& db : _databases) out.emplace_back(db->name, db->version);
    std::sort(out.begin(), out.end());
    return out;
}

uint64_t Area::begin(Client& client, uint32_t document, uint64_t id, Mode mode, std::vector<uint64_t> scope, bool strict) {
    const std::lock_guard<std::mutex> hold(_lock);
    auto t = std::make_unique<Transaction>();
    const uint64_t handle = t->id = ++_last_handle;
    t->client = &client;
    t->document = document;
    t->connection = id;
    t->mode = mode;
    t->scope = std::move(scope);
    t->strict = strict;
    _transactions.push_back(std::move(t));
    schedule();
    return handle;
}

Area::Result Area::commit(uint64_t tx) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx);
    if (!t) return Result::Gone;
    Result result = Result::Ok;
    for (const auto& s : t->generated)
        if (t->db->store(s->id) == s.get()) put_op(t->log, Op::NextKey, {t->db->id, s->id, s->next_key});
    if (!t->log.empty()) {
        const uint64_t others = _file.has_group() ? _file.group_bytes() : 0, most = _file.has_group() ? OriginFile::kGroupBytes : UINT64_MAX;
        const bool shrink = _log->size() > 2 * _live + (1u << 20) || others + _log->size() + t->log.size() > most;
        uint64_t at = 0;
        errno = 0;
        if (_live > quota_bytes || others + _live > most) {
            result = Result::Full;
        } else if (shrink && !writer_runs(t) && compact()) {
            // The new file has this transaction already
        } else if (!(at = _log->append(t->log, t->strict))) {
            result = disk_is_full() ? Result::Full : Result::Failed;
        } else {
            for (const Undo& u : t->undo) {
                if (!u.store) continue;
                const auto r = u.store->records.find(u.key);
                if (r != u.store->records.end() && r->second.value.log == &t->log) r->second.value = {at + r->second.value.at, r->second.value.size, nullptr};
            }
        }
        if (result != Result::Ok) undo(*t);
    }
    const uint64_t c = t->mode == Mode::VersionChange ? t->connection : 0;
    if (c && result != Result::Ok) connection(c)->closing = true;
    finish(tx);
    return result;
}

void Area::abort(uint64_t tx) {
    const std::lock_guard<std::mutex> hold(_lock);
    const auto t = std::find_if(_transactions.begin(), _transactions.end(), [&](const auto& x) { return x->id == tx; });
    if (t == _transactions.end()) return;
    undo(**t);
    if ((*t)->mode == Mode::VersionChange)
        if (Connection* c = connection((*t)->connection)) c->closing = true;
    finish(tx);
}

// --- Records ---

std::shared_ptr<const Database> Area::database(uint64_t id) const {
    const std::lock_guard<std::mutex> hold(_lock);
    const Connection* c = connection(id);
    return c ? database_with(c->database) : nullptr;
}

std::shared_ptr<Store> Area::shared_store(const Transaction& tx, uint64_t id) {
    for (const auto& s : tx.db->stores)
        if (s->id == id) return s;
    return nullptr;
}

bool Area::conflicts(const Store& store, std::string_view primary, const IndexKeys& keys) {
    const Index* const index = store.index(keys.index);
    if (!index || !index->unique) return false;
    for (const auto& [key, exact] : keys.keys) {
        for (auto it = index->entries.lower_bound(key); it != index->entries.end() && it->first.starts_with(key); ++it)
            if (std::string_view(it->first).substr(key.size()) != primary) return true;
    }
    return false;
}

void Area::note_generated(Transaction& t, const std::shared_ptr<Store>& s) {
    if (std::find(t.generated.begin(), t.generated.end(), s) == t.generated.end()) t.generated.push_back(s);
}

Area::Result Area::put(uint64_t tx, uint64_t store, const KeyWriter& key, std::string_view value, const std::vector<IndexKeys>& keys, bool replace, uint64_t& clash) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s) return Result::Gone;
    if (t->log.size() + value.size() > quota_bytes) return Result::Full;
    double number = 0;
    if (s->generates && is_number_key(key.key, number) && number >= static_cast<double>(s->next_key)) {
        const uint64_t before = s->next_key;
        s->next_key = static_cast<uint64_t>(std::min(number, static_cast<double>(kLastKey))) + 1;
        t->undo.push_back({nullptr, {}, {}, false, [s, before] { s->next_key = before; }});
        note_generated(*t, s);
    }
    if (!replace && s->records.contains(key.key)) return Result::Exists;
    for (const IndexKeys& k : keys)
        if (conflicts(*s, key.key, k)) return clash = k.index, Result::NotUnique;
    Undo u{s, key.key, {}, false, nullptr};
    u.had = take_out(*s, key.key, u.before);
    t->undo.push_back(std::move(u));
    Record r;
    r.exact = key.exact();
    for (const IndexKeys& k : keys)
        for (const auto& [ikey, exact] : k.keys) put_ref(r.refs, k.index, ikey, exact);
    put_op(t->log, Op::Put, {t->db->id, s->id});
    put_text(t->log, key.key);
    put_text(t->log, r.exact);
    put_text(t->log, r.refs);
    put_text(t->log, value);
    r.value = {t->log.size() - value.size(), static_cast<uint32_t>(value.size()), &t->log};
    insert(*s, key.key, std::move(r));
    return Result::Ok;
}

Area::Result Area::next_key(uint64_t tx, uint64_t store, uint64_t& key) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s) return Result::Gone;
    if (s->next_key > kLastKey) return Result::NoKeys;
    key = s->next_key++;
    t->undo.push_back({nullptr, {}, {}, false, [s, key] { s->next_key = key; }});
    note_generated(*t, s);
    return Result::Ok;
}

namespace {

// From lo to before hi, in the order of the bytes. What is behind all keys that start with k is from k + kHigh on.
struct Limits {
    std::string lo, hi;
    bool ends = false; // there is a hi

    void from(std::string at) { lo = std::max(lo, at); }
    void before(std::string at) {
        hi = ends ? std::min(hi, at) : std::move(at);
        ends = true;
    }
    explicit Limits(const Range& r) {
        if (r.has_lower) from(r.lower_open ? r.lower + kHigh : r.lower);
        if (r.has_upper) before(r.upper_open ? r.upper : r.upper + kHigh);
    }
};

size_t split_of(const std::pair<const std::string, Record>& e) { return e.first.size(); }
size_t split_of(const std::pair<const std::string, IndexEntry>& e) { return e.second.split; }

// The entry that the seek ends at, or end()
template <typename Map> typename Map::const_iterator seek_in(const Map& map, const Seek& seek) {
    Limits l(seek.range);
    const bool back = seek.direction == Seek::Direction::Prev || seek.direction == Seek::Direction::PrevUnique;
    const bool unique = seek.direction == Seek::Direction::NextUnique || seek.direction == Seek::Direction::PrevUnique;
    const auto next = [](std::string key) { return key.append(1, '\0'); };
    if (seek.has_from) {
        if (back) l.before(unique ? seek.from : seek.from + seek.from_primary);
        else l.from(unique ? seek.from + kHigh : next(seek.from + seek.from_primary));
    }
    if (!seek.to.empty()) {
        if (back) l.before(seek.to_primary.empty() ? seek.to + kHigh : next(seek.to + seek.to_primary));
        else l.from(seek.to + seek.to_primary);
    }
    const auto key_of = [](const auto& it) { return it->first.substr(0, split_of(*it)); };
    if (back) {
        auto it = l.ends ? map.lower_bound(l.hi) : map.end();
        for (uint32_t n = seek.count; n; --n) {
            if (it == map.begin() || (--it)->first < l.lo) return map.end();
            if (unique) it = map.lower_bound(key_of(it));
        }
        return it;
    }
    auto it = map.lower_bound(l.lo);
    for (uint32_t n = seek.count; it != map.end() && (!l.ends || it->first < l.hi); it = unique ? map.lower_bound(key_of(it) + kHigh) : std::next(it))
        if (!--n) return it;
    return map.end();
}

template <typename Map> uint64_t count_in(const Map& map, const Range& range) {
    const Limits l(range);
    uint64_t n = 0;
    for (auto it = map.lower_bound(l.lo); it != map.end() && (!l.ends || it->first < l.hi); ++it) ++n;
    return n;
}

} // namespace

Area::Result Area::find(uint64_t tx, uint64_t store, uint64_t index, const Seek& seek, Found& out) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx);
    const Store* const s = t ? t->db->store(store) : nullptr;
    const Index* const i = s && index ? s->index(index) : nullptr;
    if (!s || (index && !i)) return Result::Gone;
    out = {};
    auto r = s->records.end();
    if (i) {
        const auto it = seek_in(i->entries, seek);
        if (it == i->entries.end()) return Result::Ok;
        out.at = it->first.substr(0, it->second.split);
        out.at_primary = it->first.substr(it->second.split);
        out.key = it->second.exact.empty() ? out.at : it->second.exact;
        r = s->records.find(out.at_primary);
    } else {
        r = seek_in(s->records, seek);
        if (r != s->records.end()) out.at = r->first;
    }
    if (r == s->records.end()) return Result::Ok;
    out.any = true;
    out.primary = r->second.exact.empty() ? r->first : r->second.exact;
    if (!i) out.key = out.primary;
    if (seek.with_value) {
        out.value = read(r->second.value);
        if (out.value.size() != r->second.value.size) return Result::Failed;
    }
    return Result::Ok;
}

Area::Result Area::count(uint64_t tx, uint64_t store, uint64_t index, const Range& range, uint64_t& out) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx);
    const Store* const s = t ? t->db->store(store) : nullptr;
    const Index* const i = s && index ? s->index(index) : nullptr;
    if (!s || (index && !i)) return Result::Gone;
    const bool every = !range.has_lower && !range.has_upper;
    out = i ? every ? i->entries.size() : count_in(i->entries, range) : every ? s->records.size() : count_in(s->records, range);
    return Result::Ok;
}

Area::Result Area::erase(uint64_t tx, uint64_t store, const Range& range) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s) return Result::Gone;
    const Limits l(range);
    for (auto it = s->records.lower_bound(l.lo); it != s->records.end() && (!l.ends || it->first < l.hi);) {
        Undo u{s, it->first, {}, true, nullptr};
        ++it; // the map keeps it valid
        take_out(*s, u.key, u.before);
        put_op(t->log, Op::Remove, {t->db->id, s->id});
        put_text(t->log, u.key);
        t->undo.push_back(std::move(u));
    }
    return Result::Ok;
}

Area::Result Area::clear(uint64_t tx, uint64_t store) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s) return Result::Gone;
    if (s->records.empty()) return Result::Ok;
    struct Before {
        std::map<std::string, Record, std::less<>> records;
        std::vector<std::pair<std::shared_ptr<Index>, std::map<std::string, IndexEntry, std::less<>>>> entries;
        uint64_t bytes = 0;
    };
    const auto before = std::make_shared<Before>();
    for (const auto& [key, r] : s->records) before->bytes += weight(key, r);
    _live -= before->bytes;
    before->records.swap(s->records);
    for (const auto& i : s->indexes) before->entries.emplace_back(i, std::exchange(i->entries, {}));
    put_op(t->log, Op::Clear, {t->db->id, s->id});
    t->undo.push_back({nullptr, {}, {}, false, [this, s, before] {
        _live += before->bytes;
        s->records.swap(before->records);
        for (auto& [i, entries] : before->entries) i->entries.swap(entries);
    }});
    return Result::Ok;
}

// --- Stores and indexes ---

uint64_t Area::new_id() {
    const std::lock_guard<std::mutex> hold(_lock);
    return ++_last_id;
}

Area::Result Area::create_store(uint64_t tx, uint64_t id, std::string_view name, const KeyPath& path, bool generates, uint64_t next_key) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    if (!t) return Result::Gone;
    const auto s = std::make_shared<Store>();
    s->id = id;
    s->name = name;
    s->path = path;
    s->generates = generates;
    s->next_key = next_key;
    t->db->stores.push_back(s);
    put_store(t->log, *t->db, *s);
    t->undo.push_back({nullptr, {}, {}, false, [db = t->db, s] { std::erase(db->stores, s); }});
    return Result::Ok;
}

Area::Result Area::drop_store(uint64_t tx, uint64_t store) {
    if (const Result r = clear(tx, store); r != Result::Ok) return r;
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = shared_store(*t, store);
    std::erase(t->db->stores, s);
    put_op(t->log, Op::DropStore, {t->db->id, s->id});
    t->undo.push_back({nullptr, {}, {}, false, [db = t->db, s] { db->stores.push_back(s); }});
    return Result::Ok;
}

Area::Result Area::rename_store(uint64_t tx, uint64_t store, std::string_view name) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s) return Result::Gone;
    t->undo.push_back({nullptr, {}, {}, false, [s, old = s->name] { s->name = old; }});
    s->name = name;
    put_store(t->log, *t->db, *s);
    return Result::Ok;
}

Area::Result Area::create_index(uint64_t tx, uint64_t store, uint64_t id, std::string_view name, const KeyPath& path, bool unique, bool multi) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s) return Result::Gone;
    const auto i = std::make_shared<Index>();
    i->id = id;
    i->name = name;
    i->path = path;
    i->unique = unique;
    i->multi = multi;
    s->indexes.push_back(i);
    put_index(t->log, *t->db, *s, *i);
    t->undo.push_back({nullptr, {}, {}, false, [s, i] { std::erase(s->indexes, i); }});
    return Result::Ok;
}

Area::Result Area::index_record(uint64_t tx, uint64_t store, std::string_view key, const IndexKeys& keys) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    if (!s || !s->records.contains(std::string(key))) return Result::Gone;
    if (keys.keys.empty()) return Result::Ok;
    if (conflicts(*s, key, keys)) return Result::NotUnique;
    Undo u{s, std::string(key), {}, true, nullptr};
    Record r;
    take_out(*s, key, r);
    u.before = r;
    std::string refs;
    for (const auto& [ikey, exact] : keys.keys) put_ref(refs, keys.index, ikey, exact);
    put_op(t->log, Op::Refs, {t->db->id, s->id});
    put_text(t->log, key);
    put_text(t->log, refs);
    r.refs += refs;
    insert(*s, u.key, std::move(r));
    t->undo.push_back(std::move(u));
    return Result::Ok;
}

// The records keep what they know of the index; its number is not used again
Area::Result Area::drop_index(uint64_t tx, uint64_t store, uint64_t index) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    const auto it = s ? std::find_if(s->indexes.begin(), s->indexes.end(), [&](const auto& x) { return x->id == index; }) : std::vector<std::shared_ptr<Index>>::iterator();
    if (!s || it == s->indexes.end()) return Result::Gone;
    const std::shared_ptr<Index> i = *it;
    s->indexes.erase(it);
    put_op(t->log, Op::DropIndex, {t->db->id, s->id, i->id});
    t->undo.push_back({nullptr, {}, {}, false, [s, i] {
        // Undoing later changes of records came first, without this index
        i->entries.clear();
        for (const auto& [key, r] : s->records) {
            each_ref(r.refs, [&, &k = key](uint64_t id, std::string_view ikey, std::string_view exact) {
                if (id == i->id) i->entries[std::string(ikey) + k] = {static_cast<uint32_t>(ikey.size()), std::string(exact)};
            });
        }
        s->indexes.push_back(i);
    }});
    return Result::Ok;
}

Area::Result Area::rename_index(uint64_t tx, uint64_t store, uint64_t index, std::string_view name) {
    const std::lock_guard<std::mutex> hold(_lock);
    Transaction* const t = running(tx, true);
    const auto s = t ? shared_store(*t, store) : nullptr;
    const auto it = s ? std::find_if(s->indexes.begin(), s->indexes.end(), [&](const auto& x) { return x->id == index; }) : std::vector<std::shared_ptr<Index>>::iterator();
    if (!s || it == s->indexes.end()) return Result::Gone;
    const std::shared_ptr<Index> i = *it;
    t->undo.push_back({nullptr, {}, {}, false, [i, old = i->name] { i->name = old; }});
    i->name = name;
    put_index(t->log, *t->db, *s, *i);
    return Result::Ok;
}

// --- Files of older versions ---

std::string Area::legacy() {
    const std::lock_guard<std::mutex> hold(_lock);
    return std::exchange(_legacy, {});
}

uint64_t Area::import_database(std::string_view name, uint64_t version) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (!_importer) return 0;
    if (_transactions.empty() || _transactions.front()->client) {
        auto t = std::make_unique<Transaction>();
        t->id = ++_last_handle;
        t->mode = Mode::VersionChange;
        t->started = true;
        _transactions.insert(_transactions.begin(), std::move(t));
    }
    Transaction& t = *_transactions.front();
    t.db = std::make_shared<Database>();
    t.db->id = ++_last_id;
    t.db->name = name;
    t.db->version = version;
    _databases.push_back(t.db);
    return t.id;
}

void Area::end_import(bool damaged) {
    const std::lock_guard<std::mutex> hold(_lock);
    if (!_importer) return;
    _importer = nullptr;
    _importing = false;
    if (damaged) {
        _databases.clear();
        _live = 0;
        _log->set_damaged(); // kept until something is written
    } else if (!compact()) {
        std::fprintf(stderr, "[indexeddb] cannot write the file, the databases are in memory: %s\n", std::strerror(errno));
        _log->leave_file();
        compact();
    }
    if (!_transactions.empty() && !_transactions.front()->client) finish(_transactions.front()->id);
    else finish(0);
}

uint64_t Area::bytes_used() {
    const std::lock_guard<std::mutex> hold(_lock);
    if (!_loaded) {
        const int64_t n = _file.size();
        return n > 0 ? static_cast<uint64_t>(n) : 0;
    }
    return _databases.empty() ? 0 : _live;
}

} // namespace brwsr::idb
