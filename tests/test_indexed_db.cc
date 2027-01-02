// The store of IndexedDB without scripts: order of keys, its file, other processes and writes that were cut short
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/indexed_db.h"

#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

void record_test_result(bool condition, const char* file, int line, const char* expr);

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

namespace {

using namespace brwsr;
using idb::Area;
using idb::Event;
using Result = Area::Result;

std::string content(const std::string& name) {
    std::ifstream in(name, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void write_file(const std::string& name, std::string_view bytes) { std::ofstream(name, std::ios::binary) << bytes; }

struct Directory {
    std::string path = "test_indexed_db_" + std::to_string(::getpid());
    Directory() { std::filesystem::remove_all(path), std::filesystem::create_directories(path); }
    ~Directory() { std::filesystem::remove_all(path); }
    OriginPlace place(const char* group = "") const { return {path + "/idb_a" + group + ".dat", *group ? std::string(group) + ".dat" : std::string()}; }
};

idb::KeyWriter number(double n) {
    idb::KeyWriter k;
    k.number(n);
    return k;
}

// One process: an area of its own on the file, with one page
struct Process {
    idb::Client client; // after the area it would be too late
    std::shared_ptr<Area> area;
    uint64_t connection = 0, tx = 0;
    std::vector<Event> events;

    explicit Process(const OriginPlace& place) : area(std::make_shared<Area>(StorageKey{"https://a", ""}, place)) { client.areas.push_back(area); }

    bool take(Event::Type type, Event& out) {
        Event e;
        uint32_t n = 0;
        client.poll();
        while (client.take(e, n)) events.push_back(e);
        for (auto it = events.begin(); it != events.end(); ++it) {
            if (it->type != type) continue;
            out = *it;
            events.erase(it);
            return true;
        }
        return false;
    }
    bool took(Event::Type type) {
        Event e;
        return take(type, e);
    }
    // Opens the database; true if it has to be upgraded, in the transaction that is there then
    bool open(uint64_t version) {
        area->open(client, 1, "d", version);
        Event e;
        if (take(Event::Type::Upgrade, e)) {
            connection = static_cast<uint64_t>(e.args[1]);
            tx = static_cast<uint64_t>(e.args[2]);
            return true;
        }
        if (take(Event::Type::Opened, e)) connection = static_cast<uint64_t>(e.args[1]);
        return false;
    }
    bool begin(bool writes, std::vector<uint64_t> scope) {
        tx = area->begin(client, 1, connection, writes ? idb::Mode::ReadWrite : idb::Mode::ReadOnly, std::move(scope), false);
        return took(Event::Type::Started);
    }
    Result put(uint64_t store, double key, std::string_view value, const std::vector<Area::IndexKeys>& keys = {}, bool replace = true) {
        uint64_t clash = 0;
        return area->put(tx, store, number(key), value, keys, replace, clash);
    }
    // "key=value" of all, or what the index finds
    std::string all(uint64_t store, uint64_t index = 0, idb::Seek seek = {}) {
        std::string out;
        seek.with_value = true;
        idb::Found f;
        while (area->find(tx, store, index, seek, f) == Result::Ok && f.any) {
            double k = 0, p = 0;
            idb::is_number_key(f.key, k);
            idb::is_number_key(f.primary, p);
            out += std::to_string(static_cast<int>(k)) + (index ? "/" + std::to_string(static_cast<int>(p)) : "") + "=" + f.value.substr(0, 8) + " ";
            seek.has_from = true;
            seek.from = f.at;
            seek.from_primary = f.at_primary;
            seek.count = 1;
        }
        return out;
    }
    std::string read(uint64_t store, uint64_t index = 0) {
        if (!begin(false, {store})) return "not started";
        const std::string out = all(store, index);
        area->commit(tx);
        return out;
    }
    Result write(uint64_t store, double key, std::string_view value) {
        if (!begin(true, {store})) return Result::Gone;
        const Result r = put(store, key, value);
        if (r != Result::Ok) return area->abort(tx), r;
        return area->commit(tx);
    }
};

constexpr uint64_t kDb = 1, kStore = 2, kIndex = 3; // the numbers that a new file gives

void make_store(Process& p) {
    CHECK(p.open(1));
    const uint64_t store = p.area->new_id(), index = p.area->new_id();
    CHECK(store == kStore && index == kIndex);
    CHECK(p.area->create_store(p.tx, store, "s", {}, true) == Result::Ok);
    CHECK(p.area->create_index(p.tx, store, index, "i", {idb::KeyPath::Form::String, {"v"}}, false, true) == Result::Ok);
    CHECK(p.area->commit(p.tx) == Result::Ok);
    p.area->answered(p.tx);
}

void test_keys() {
    std::vector<idb::KeyWriter> keys;
    const auto add = [&](auto&& fn) { fn(keys.emplace_back()); };
    for (const double d : {-HUGE_VAL, -1e300, -1.0, -5e-324, 0.0, 5e-324, 1.0, 1.5, HUGE_VAL}) add([&](auto& k) { k.number(d); });
    for (const double d : {-8.64e15, 0.0, 8.64e15}) add([&](auto& k) { k.date(d); });
    for (const char* s : {"", "\x01", "a", "aa", "a\x7f", "b", "~", "\x7f", "\u0080", "\u00ff", "\u40ff", "\u4100", "\U00010000", "\U0010ffff", "\ue000", "\uffff"}) add([&](auto& k) { k.string(s); });
    for (const std::string_view s : {std::string_view(), std::string_view("\0", 1), std::string_view("\0\0", 2), std::string_view("\1"), std::string_view("\1\0", 2), std::string_view("\2"), std::string_view("\xff")})
        add([&](auto& k) { k.binary(s); });
    const auto list = [&](auto&&... items) {
        add([&](auto& k) {
            k.begin_array();
            (items(k), ...);
            k.end_array();
        });
    };
    const auto one = [](auto& k) { k.number(1); };
    const auto empty = [](auto& k) { k.begin_array(), k.end_array(); };
    list();
    list(one);
    list(one, one);
    list(one, empty);
    list(empty);
    list(empty, one);
    bool ordered = true, apart = true;
    for (size_t i = 1; i < keys.size(); ++i) {
        ordered = ordered && keys[i - 1].key < keys[i].key;
        apart = apart && !keys[i].key.starts_with(keys[i - 1].key);
    }
    CHECK(ordered);
    CHECK(apart);
    CHECK(number(0.0).key == number(-0.0).key && number(0.0).exact().empty() && !number(-0.0).exact().empty());
    const std::string minus = number(-0.0).exact();
    idb::KeyReader zero(minus);
    CHECK(zero.next() == idb::KeyReader::Kind::Number && zero.number == 0 && std::signbit(zero.number));
    // Also halves of surrogate pairs come back as they were
    for (const std::string_view s : {std::string_view("a\0\x7f\u0080\u40fe\uffff", 11), std::string_view("\U00010000x"), std::string_view("\xed\xa0\x80!\xed\xb0\x80")}) {
        idb::KeyWriter k;
        k.string(s);
        idb::KeyReader r(k.key);
        CHECK(r.next() == idb::KeyReader::Kind::String && r.text == s && r.next() == idb::KeyReader::Kind::End);
    }
}

void test_seeks() {
    Process p({});
    make_store(p);
    CHECK(p.begin(true, {kStore}));
    const auto at = [](std::initializer_list<double> keys) {
        Area::IndexKeys k{kIndex, {}};
        for (const double d : keys) k.keys.emplace_back(number(d).key, "");
        return std::vector<Area::IndexKeys>{k};
    };
    CHECK(p.put(kStore, 1, "a", at({5, 6})) == Result::Ok && p.put(kStore, 2, "b", at({5})) == Result::Ok && p.put(kStore, 3, "c", at({7})) == Result::Ok && p.put(kStore, 4, "d") == Result::Ok);
    using Way = idb::Seek::Direction;
    const auto way = [&](Way w, uint64_t index) {
        idb::Seek s;
        s.direction = w;
        return p.all(kStore, index, s);
    };
    CHECK(way(Way::Next, 0) == "1=a 2=b 3=c 4=d " && way(Way::Prev, 0) == "4=d 3=c 2=b 1=a ");
    CHECK(way(Way::Next, kIndex) == "5/1=a 5/2=b 6/1=a 7/3=c " && way(Way::Prev, kIndex) == "7/3=c 6/1=a 5/2=b 5/1=a ");
    CHECK(way(Way::NextUnique, kIndex) == "5/1=a 6/1=a 7/3=c " && way(Way::PrevUnique, kIndex) == "7/3=c 6/1=a 5/1=a ");
    idb::Seek s;
    s.range = {number(5).key, number(7).key, true, true, true, true};
    CHECK(p.all(kStore, kIndex, s) == "6/1=a ");
    s.range = {number(5).key, number(6).key, true, true, false, false};
    s.direction = Way::Prev;
    s.count = 2;
    CHECK(p.all(kStore, kIndex, s) == "5/2=b 5/1=a ");
    s = {};
    s.to = number(5).key;
    s.to_primary = number(2).key;
    CHECK(p.all(kStore, kIndex, s).starts_with("5/2=b "));
    uint64_t n = 0;
    CHECK(p.area->count(p.tx, kStore, kIndex, {number(5).key, "", true, false, false, false}, n) == Result::Ok && n == 4);
    // A record that changes or goes takes its entries along, and abort() brings all back
    CHECK(p.area->commit(p.tx) == Result::Ok && p.begin(true, {kStore}));
    CHECK(p.put(kStore, 1, "A", at({8})) == Result::Ok && p.area->erase(p.tx, kStore, {number(2).key, number(3).key, true, true, false, false}) == Result::Ok);
    CHECK(p.all(kStore, kIndex) == "8/1=A " && p.all(kStore) == "1=A 4=d ");
    CHECK(p.area->clear(p.tx, kStore) == Result::Ok && p.put(kStore, 9, "z", at({1})) == Result::Ok && p.all(kStore, kIndex) == "1/9=z ");
    p.area->abort(p.tx);
    CHECK(p.read(kStore) == "1=a 2=b 3=c 4=d " && p.read(kStore, kIndex) == "5/1=a 5/2=b 6/1=a 7/3=c ");
}

// What was written by the transactions that are complete is there, wherever the last write was cut short
void test_cut_short() {
    const Directory dir;
    const OriginPlace place = dir.place();
    size_t first = 0;
    {
        Process p(place);
        make_store(p);
        CHECK(p.write(kStore, 1, "one") == Result::Ok);
        first = content(place.path).size();
        CHECK(p.write(kStore, 2, std::string(300, 'b')) == Result::Ok && p.write(kStore, 1, "changed") == Result::Ok);
    }
    const std::string bytes = content(place.path);
    bool right = true;
    size_t second = 0;
    for (size_t n = first; n <= bytes.size(); ++n) {
        write_file(place.path, std::string_view(bytes).substr(0, n));
        Process p(place);
        right = right && !p.open(0);
        const std::string got = p.read(kStore);
        if (got == "1=one 2=bbbbbbbb " && !second) second = n;
        right = right && got == (n == bytes.size() ? "1=changed 2=bbbbbbbb " : second ? "1=one 2=bbbbbbbb " : "1=one ");
        if (n % 50 == 0) { // what comes next takes the place of the rest
            right = right && p.write(kStore, 7, "new") == Result::Ok;
            Process q(place);
            right = right && !q.open(0) && q.read(kStore) == got + "7=new ";
        }
    }
    CHECK(right);
    CHECK(second > first && second < bytes.size());
    // Written in full length, but not with its bytes: the machine lost its power
    std::string lost = bytes;
    for (size_t i = second + 8; i < lost.size(); ++i) lost[i] = 0;
    write_file(place.path, lost);
    {
        Process p(place);
        CHECK(!p.open(0) && p.read(kStore) == "1=one 2=bbbbbbbb ");
    }
    CHECK(!std::filesystem::exists(place.path + ".damaged"));
    // Something in the middle: what is before it is used, and the file is kept when the next one is written
    lost = bytes;
    lost[first + 20] ^= 1;
    write_file(place.path, lost);
    {
        Process p(place);
        CHECK(!p.open(0) && p.read(kStore) == "1=one " && content(place.path) == lost);
        CHECK(p.write(kStore, 3, "three") == Result::Ok);
        CHECK(content(place.path + ".damaged") == lost);
        Process q(place);
        CHECK(!q.open(0) && q.read(kStore) == "1=one 3=three ");
    }
}

// The file grows by what changes, and is written anew when most of it is of no use any more
void test_growth() {
    const Directory dir;
    const OriginPlace place = dir.place();
    Process p(place);
    make_store(p);
    CHECK(p.write(kStore, 1, std::string(500000, 'x')) == Result::Ok);
    const auto before = std::filesystem::file_size(place.path);
    CHECK(p.write(kStore, 2, "small") == Result::Ok);
    CHECK(std::filesystem::file_size(place.path) - before < 100);
    uintmax_t most = 0;
    for (int i = 0; i < 20; ++i) {
        CHECK(p.write(kStore, 1, std::string(500000, static_cast<char>('a' + i))) == Result::Ok);
        most = std::max(most, std::filesystem::file_size(place.path));
    }
    CHECK(most > 1500000 && most < 3000000);
    CHECK(p.read(kStore) == "1=tttttttt 2=small ");
    Process q(place);
    CHECK(!q.open(0) && q.read(kStore) == "1=tttttttt 2=small ");
    // The one that reads follows when the other one writes the file anew
    for (int i = 0; i < 5; ++i) CHECK(p.write(kStore, 1, std::string(500000, static_cast<char>('A' + i))) == Result::Ok);
    CHECK(q.read(kStore) == "1=EEEEEEEE 2=small ");
}

void test_processes() {
    const Directory dir;
    const OriginPlace place = dir.place();
    Process a(place), b(place);
    make_store(a);
    CHECK(!b.open(0) && b.read(kStore).empty());
    // A key that both would generate
    for (Process* p : {&a, &b, &a}) {
        uint64_t key = 0;
        CHECK(p->begin(true, {kStore}) && p->area->next_key(p->tx, kStore, key) == Result::Ok);
        CHECK(p->put(kStore, static_cast<double>(key), p == &a ? "a" : "b") == Result::Ok && p->area->commit(p->tx) == Result::Ok);
    }
    CHECK(a.read(kStore) == "1=a 2=b 3=a " && b.read(kStore) == "1=a 2=b 3=a ");
    // The second writer waits for the first one, a reader does not and sees nothing of it
    CHECK(a.begin(true, {kStore}) && a.put(kStore, 4, "late") == Result::Ok);
    CHECK(b.read(kStore) == "1=a 2=b 3=a ");
    CHECK(!b.begin(true, {kStore}) && b.client.retry_ms() > 0);
    CHECK(a.area->commit(a.tx) == Result::Ok);
    CHECK(b.took(Event::Type::Started) && b.client.retry_ms() == 0 && b.all(kStore) == "1=a 2=b 3=a 4=late ");
    b.area->abort(b.tx);
    // An upgrade there: the connection here is told, and its transactions end when the store is gone
    b.area->close(b.connection);
    CHECK(b.open(2) && b.area->drop_store(b.tx, kStore) == Result::Ok && b.area->commit(b.tx) == Result::Ok);
    CHECK(!a.begin(true, {kStore}) || a.put(kStore, 5, "x") == Result::Gone);
    a.area->abort(a.tx);
    Event e;
    CHECK(a.take(Event::Type::VersionChange, e) && e.args[0] == static_cast<double>(a.connection) && e.args[1] == 1 && e.args[2] == 2);
}

// Requests of two pages of one process
void test_connections() {
    Process a({});
    make_store(a);
    idb::Client other;
    other.areas.push_back(a.area);
    a.area->open(other, 2, "d", 2);
    Event e;
    uint32_t n = 0;
    CHECK(a.take(Event::Type::VersionChange, e) && !other.take(e, n));
    a.area->told(a.connection);
    CHECK(other.take(e, n) && e.type == Event::Type::Blocked && e.args[1] == 1 && e.args[2] == 2);
    CHECK(a.begin(false, {kStore}));
    a.area->close(a.connection);
    CHECK(!other.take(e, n)); // its transaction runs
    CHECK(a.area->commit(a.tx) == Result::Ok);
    CHECK(other.take(e, n) && e.type == Event::Type::Upgrade && e.args[3] == 1 && e.args[4] == 2);
    // The page goes away in the middle: as before
    other.leave(2);
    CHECK(other.take(e, n) && e.type == Event::Type::Ended);
    const std::vector<std::pair<std::string, uint64_t>> one = {{"d", 1}};
    CHECK(!a.open(0) && a.area->databases() == one);
    // The next one waits until the request of an upgrade has its answer, also if the page goes away before that
    for (const uint64_t version : {3, 4}) {
        a.area->close(a.connection);
        CHECK(a.open(version));
        a.area->open(other, 2, "d", 0);
        CHECK(a.area->commit(a.tx) == Result::Ok && !other.take(e, n));
        if (version == 3) a.area->answered(a.tx);
        else a.client.leave(1);
        CHECK(other.take(e, n) && e.type == Event::Type::Opened);
        a.area->close(static_cast<uint64_t>(e.args[1]));
    }
}

void test_quota() {
    const Directory dir;
    const OriginPlace place = dir.place();
    const uint64_t usual = std::exchange(Area::quota_bytes, 100000);
    Process p(place);
    make_store(p);
    CHECK(p.write(kStore, 1, std::string(60000, 'x')) == Result::Ok);
    const std::string before = content(place.path);
    CHECK(p.write(kStore, 2, std::string(60000, 'x')) == Result::Full);
    CHECK(content(place.path) == before && p.read(kStore) == "1=xxxxxxxx ");
    CHECK(p.write(kStore, 1, std::string(90000, 'y')) == Result::Ok);
    Area::quota_bytes = usual;
}

} // namespace

void run_indexed_db_tests() {
    test_keys();
    test_seeks();
    test_cut_short();
    test_growth();
    test_processes();
    test_connections();
    test_quota();
}
