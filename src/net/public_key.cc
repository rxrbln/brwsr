// Public-key cryptography for the Web Cryptography API: ECDSA and ECDH, Ed25519, RSA
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/public_key.h"
#include "net/webcrypto.h"

#include "crypto/wipe.h"
#include "crypto/x25519.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace brwsr {

namespace {

#ifdef __SIZEOF_INT128__
using Limb = uint64_t;
using Wide = unsigned __int128;
#else
using Limb = uint32_t;
using Wide = uint64_t;
#endif
constexpr size_t kLimbBytes = sizeof(Limb), kLimbBits = kLimbBytes * 8;
using Number = std::vector<Limb>; // the least limb first

Limb all_ones_if(Limb bit) { return Limb(0) - bit; }
Limb is_zero_mask(Limb v) { return all_ones_if(((v | (Limb(0) - v)) >> (kLimbBits - 1)) ^ 1); }

Limb add_to(Limb* r, const Limb* a, const Limb* b, size_t n) {
    Limb carry = 0;
    for (size_t i = 0; i < n; ++i) {
        const Wide w = Wide(a[i]) + b[i] + carry;
        r[i] = static_cast<Limb>(w);
        carry = static_cast<Limb>(w >> kLimbBits);
    }
    return carry;
}

Limb sub_to(Limb* r, const Limb* a, const Limb* b, size_t n) {
    Limb borrow = 0;
    for (size_t i = 0; i < n; ++i) {
        const Wide w = Wide(a[i]) - b[i] - borrow;
        r[i] = static_cast<Limb>(w);
        borrow = static_cast<Limb>(w >> kLimbBits) & 1;
    }
    return borrow;
}

void select(Limb* r, const Limb* a, const Limb* b, Limb mask_b, size_t n) {
    for (size_t i = 0; i < n; ++i) r[i] = (a[i] & ~mask_b) | (b[i] & mask_b);
}

Limb zero_mask(const Limb* a, size_t n) {
    Limb any = 0;
    for (size_t i = 0; i < n; ++i) any |= a[i];
    return is_zero_mask(any);
}

bool is_less(const Limb* a, const Limb* b, size_t n) {
    Number unused(n);
    return sub_to(unused.data(), a, b, n);
}

// a * b / R modulo m (coarsely integrated operand scanning). One of a and b is below m; `t` has n + 2 limbs
void mont_mul(Limb* r, const Limb* a, const Limb* b, const Limb* m, Limb n0, size_t n, Limb* t) {
    std::fill_n(t, n + 2, Limb(0));
    for (size_t i = 0; i < n; ++i) {
        Limb carry = 0;
        for (size_t j = 0; j < n; ++j) {
            const Wide w = Wide(a[j]) * b[i] + t[j] + carry;
            t[j] = static_cast<Limb>(w);
            carry = static_cast<Limb>(w >> kLimbBits);
        }
        Wide w = Wide(t[n]) + carry;
        t[n] = static_cast<Limb>(w);
        t[n + 1] = static_cast<Limb>(w >> kLimbBits);
        const Limb q = t[0] * n0;
        carry = static_cast<Limb>((Wide(q) * m[0] + t[0]) >> kLimbBits);
        for (size_t j = 1; j < n; ++j) {
            w = Wide(q) * m[j] + t[j] + carry;
            t[j - 1] = static_cast<Limb>(w);
            carry = static_cast<Limb>(w >> kLimbBits);
        }
        w = Wide(t[n]) + carry;
        t[n - 1] = static_cast<Limb>(w);
        t[n] = t[n + 1] + static_cast<Limb>(w >> kLimbBits);
    }
    const Limb borrow = sub_to(r, t, m, n);
    select(r, r, t, all_ones_if(borrow & (t[n] ^ 1)), n); // it was below m
}

Number read_number(const uint8_t* p, size_t len, size_t limbs) {
    Number out(limbs);
    for (size_t i = 0; i < len; ++i) {
        const size_t at = len - 1 - i;
        if (at / kLimbBytes < limbs) out[at / kLimbBytes] |= Limb(p[i]) << (at % kLimbBytes * 8);
    }
    return out;
}
Number read_number(const Bytes& b) { return read_number(b.data(), b.size(), (b.size() + kLimbBytes - 1) / kLimbBytes); }

void write_number(const Limb* a, size_t n, uint8_t* out, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        const size_t at = len - 1 - i;
        out[i] = at / kLimbBytes < n ? static_cast<uint8_t>(a[at / kLimbBytes] >> (at % kLimbBytes * 8)) : 0;
    }
}

size_t bit_length(const Number& a) {
    for (size_t i = a.size(); i-- > 0;)
        if (a[i]) return i * kLimbBits + (kLimbBits - static_cast<size_t>(__builtin_clzll(a[i])) + (64 - kLimbBits));
    return 0;
}

void wipe(Number& n) { crypto::wipe(n.data(), n.size() * kLimbBytes); }
void wipe(Bytes& b) { crypto::wipe(b.data(), b.size()); }

// An odd modulus with what Montgomery multiplication needs of it
struct Modulus {
    Number m, one, r2; // R and R * R modulo m
    Limb n0 = 0;

    explicit Modulus(Number value) : m(std::move(value)), one(m.size()), r2(m.size()) {
        Limb inverse = 1;
        for (int i = 0; i < 6; ++i) inverse *= 2 - m[0] * inverse;
        n0 = Limb(0) - inverse;
        Number a(m.size());
        a[0] = 1;
        for (size_t i = 0; i < 2 * m.size() * kLimbBits; ++i) {
            if (i == m.size() * kLimbBits) one = a;
            add(a.data(), a.data(), a.data());
        }
        r2 = a;
    }
    size_t size() const { return m.size(); }

    void add(Limb* r, const Limb* a, const Limb* b) const {
        std::array<Limb, 96> fixed;
        Number more(size() > fixed.size() ? size() : 0);
        Limb* const t = more.empty() ? fixed.data() : more.data();
        const Limb carry = add_to(t, a, b, size()), borrow = sub_to(r, t, m.data(), size());
        select(r, r, t, all_ones_if(borrow & (carry ^ 1)), size());
    }
    void sub(Limb* r, const Limb* a, const Limb* b) const {
        const Limb mask = all_ones_if(sub_to(r, a, b, size()));
        Limb carry = 0;
        for (size_t i = 0; i < size(); ++i) {
            const Wide w = Wide(r[i]) + (m[i] & mask) + carry;
            r[i] = static_cast<Limb>(w);
            carry = static_cast<Limb>(w >> kLimbBits);
        }
    }
    void mul(Limb* r, const Limb* a, const Limb* b) const {
        std::array<Limb, 96> fixed;
        Number more(size() + 2 > fixed.size() ? size() + 2 : 0);
        mont_mul(r, a, b, m.data(), n0, size(), more.empty() ? fixed.data() : more.data());
    }
    Number mul(const Number& a, const Number& b) const {
        Number r(size());
        mul(r.data(), a.data(), b.data());
        return r;
    }
    // Into the form with the factor R, of a number of any length, and back
    Number enter(const Number& a) const {
        Number out(size()), part(size());
        for (size_t at = (a.size() + size() - 1) / size() * size(); at > 0;) {
            at -= size();
            std::fill(part.begin(), part.end(), Limb(0));
            std::copy(a.begin() + static_cast<ptrdiff_t>(at), a.begin() + static_cast<ptrdiff_t>(std::min(a.size(), at + size())), part.begin());
            out = mul(out, r2);
            part = mul(part, r2);
            add(out.data(), out.data(), part.data());
        }
        wipe(part);
        return out;
    }
    Number leave(const Number& a) const {
        Number unit(size());
        unit[0] = 1;
        return mul(a, unit);
    }
    // `base` and the result are in Montgomery form; only the length of the exponent shows in the time
    Number power(const Number& base, const Number& exponent) const {
        constexpr size_t kWindow = 4;
        const size_t n = size();
        Number table(n << kWindow), out = one, pick(n);
        std::copy(one.begin(), one.end(), table.begin());
        for (size_t i = 1; i < size_t(1) << kWindow; ++i) mul(&table[i * n], &table[(i - 1) * n], base.data());
        for (size_t at = exponent.size() * kLimbBits; at > 0;) {
            at -= kWindow;
            for (size_t i = 0; i < kWindow; ++i) mul(out.data(), out.data(), out.data());
            const Limb digit = exponent[at / kLimbBits] >> (at % kLimbBits) & ((1 << kWindow) - 1);
            for (size_t i = 0; i < size_t(1) << kWindow; ++i) select(pick.data(), pick.data(), &table[i * n], is_zero_mask(digit ^ i), n);
            mul(out.data(), out.data(), pick.data());
        }
        wipe(table);
        wipe(pick);
        return out;
    }
    Number public_power(const Number& base, const Number& exponent) const {
        Number out = one;
        for (size_t at = bit_length(exponent); at-- > 0;) {
            mul(out.data(), out.data(), out.data());
            if (exponent[at / kLimbBits] >> (at % kLimbBits) & 1) mul(out.data(), out.data(), base.data());
        }
        return out;
    }
    Number inverse(const Number& a) const { // of a prime modulus, in Montgomery form
        Number exponent = m;
        Limb borrow = 2;
        for (Limb& l : exponent) {
            const Limb before = l;
            l -= borrow;
            borrow = before < borrow;
        }
        return power(a, exponent);
    }
};

// --- y^2 = x^3 - 3x + b

Number from_hex(std::string_view hex, size_t limbs) {
    Number out(limbs);
    size_t at = 0;
    for (size_t i = hex.size(); i-- > 0;) {
        if (hex[i] == ' ') continue;
        const Limb digit = static_cast<Limb>(hex[i] <= '9' ? hex[i] - '0' : hex[i] - 'a' + 10);
        out[at / kLimbBits] |= digit << (at % kLimbBits);
        at += 4;
    }
    return out;
}

constexpr size_t kMostLimbs = (521 + kLimbBits - 1) / kLimbBits;
using Element = std::array<Limb, kMostLimbs>;
struct Point { Element x{}, y{}, z{}; }; // projective; (0, 1, 0) is the neutral one

struct Curve {
    size_t bytes;
    Modulus p, n;
    Number b;
    Point g;

    Curve(size_t size, std::string_view prime, std::string_view order, std::string_view b_hex, std::string_view gx, std::string_view gy)
        : bytes(size), p(from_hex(prime, limbs(size))), n(from_hex(order, limbs(size))), b(p.enter(from_hex(b_hex, limbs(size)))) {
        g = make(from_hex(gx, limbs(size)), from_hex(gy, limbs(size)));
    }
    static size_t limbs(size_t size) { return (size + kLimbBytes - 1) / kLimbBytes; }

    Point make(const Number& x, const Number& y) const {
        Point out;
        const Number mx = p.enter(x), my = p.enter(y);
        std::copy(mx.begin(), mx.end(), out.x.begin());
        std::copy(my.begin(), my.end(), out.y.begin());
        std::copy(p.one.begin(), p.one.end(), out.z.begin());
        return out;
    }
    Point neutral() const {
        Point out;
        std::copy(p.one.begin(), p.one.end(), out.y.begin());
        return out;
    }
    // Renes, Costello and Batina 2015, algorithm 4: right for every pair of points, also for twice the same
    Point add(const Point& l, const Point& r) const {
        Element t0, t1, t2, t3, t4;
        Point o;
        const auto mul = [&](Element& to, const Element& a, const Element& c) { p.mul(to.data(), a.data(), c.data()); };
        const auto plus = [&](Element& to, const Element& a, const Element& c) { p.add(to.data(), a.data(), c.data()); };
        const auto minus = [&](Element& to, const Element& a, const Element& c) { p.sub(to.data(), a.data(), c.data()); };
        mul(t0, l.x, r.x), mul(t1, l.y, r.y), mul(t2, l.z, r.z);
        plus(t3, l.x, l.y), plus(t4, r.x, r.y), mul(t3, t3, t4);
        plus(t4, t0, t1), minus(t3, t3, t4), plus(t4, l.y, l.z);
        plus(o.x, r.y, r.z), mul(t4, t4, o.x), plus(o.x, t1, t2);
        minus(t4, t4, o.x), plus(o.x, l.x, l.z), plus(o.y, r.x, r.z);
        mul(o.x, o.x, o.y), plus(o.y, t0, t2), minus(o.y, o.x, o.y);
        p.mul(o.z.data(), b.data(), t2.data()), minus(o.x, o.y, o.z), plus(o.z, o.x, o.x);
        plus(o.x, o.x, o.z), minus(o.z, t1, o.x), plus(o.x, t1, o.x);
        p.mul(o.y.data(), b.data(), o.y.data()), plus(t1, t2, t2), plus(t2, t1, t2);
        minus(o.y, o.y, t2), minus(o.y, o.y, t0), plus(t1, o.y, o.y);
        plus(o.y, t1, o.y), plus(t1, t0, t0), plus(t0, t1, t0);
        minus(t0, t0, t2), mul(t1, t4, o.y), mul(t2, t0, o.y);
        mul(o.y, o.x, o.z), plus(o.y, o.y, t2), mul(o.x, t3, o.x);
        minus(o.x, o.x, t1), mul(o.z, t4, o.z), mul(t1, t3, t0);
        plus(o.z, o.z, t1);
        return o;
    }
    Point times(const Point& base, const Number& k) const { return scaled(*this, base, k); }

    // The same steps for every scalar
    template <class C, class P> static P scaled_of(const C& c, const P& base, const Number& k) {
        std::array<P, 16> table;
        table[0] = c.neutral();
        for (size_t i = 1; i < table.size(); ++i) table[i] = c.add(table[i - 1], base);
        P out = c.neutral();
        for (size_t at = k.size() * kLimbBits; at > 0;) {
            at -= 4;
            for (int i = 0; i < 4; ++i) out = c.add(out, out);
            const Limb digit = k[at / kLimbBits] >> (at % kLimbBits) & 15;
            P pick = table[0];
            for (size_t i = 1; i < table.size(); ++i) {
                const Limb mask = is_zero_mask(digit ^ i);
                auto* const to = reinterpret_cast<Limb*>(&pick);
                select(to, to, reinterpret_cast<const Limb*>(&table[i]), mask, sizeof(P) / kLimbBytes);
            }
            out = c.add(out, pick);
        }
        crypto::wipe(table.data(), sizeof(table));
        return out;
    }
    static Point scaled(const Curve& c, const Point& base, const Number& k) { return scaled_of(c, base, k); }

    // false for the neutral one
    bool affine(const Point& a, Number& x, Number& y) const {
        const size_t s = p.size();
        if (zero_mask(a.z.data(), s)) return false;
        const Number z = p.inverse(Number(a.z.begin(), a.z.begin() + static_cast<ptrdiff_t>(s)));
        x = p.leave(p.mul(Number(a.x.begin(), a.x.begin() + static_cast<ptrdiff_t>(s)), z));
        y = p.leave(p.mul(Number(a.y.begin(), a.y.begin() + static_cast<ptrdiff_t>(s)), z));
        return true;
    }
    Number right_side(const Number& x) const { // of the equation, all in Montgomery form
        Number out = p.mul(p.mul(x, x), x);
        for (int i = 0; i < 3; ++i) p.sub(out.data(), out.data(), x.data());
        p.add(out.data(), out.data(), b.data());
        return out;
    }
    bool read(const Bytes& from, Point& out) const {
        if (from.size() != 1 + 2 * bytes || from[0] != 4) return false;
        const Number x = read_number(from.data() + 1, bytes, p.size()), y = read_number(from.data() + 1 + bytes, bytes, p.size());
        if (!is_less(x.data(), p.m.data(), p.size()) || !is_less(y.data(), p.m.data(), p.size())) return false;
        const Number my = p.enter(y);
        if (p.mul(my, my) != right_side(p.enter(x))) return false;
        out = make(x, y);
        return true;
    }
    bool write(const Point& a, Bytes& out) const {
        Number x, y;
        if (!affine(a, x, y)) return false;
        out.assign(1 + 2 * bytes, 4);
        write_number(x.data(), x.size(), out.data() + 1, bytes);
        write_number(y.data(), y.size(), out.data() + 1 + bytes, bytes);
        return true;
    }
    bool scalar(const Bytes& from, Number& out) const { // 1 to n - 1
        if (from.size() != bytes) return false;
        out = read_number(from.data(), bytes, n.size());
        return is_less(out.data(), n.m.data(), n.size()) && !zero_mask(out.data(), n.size());
    }
    Bytes random_scalar() const {
        Bytes out(bytes);
        Number k;
        do {
            webcrypto_random(out.data(), out.size());
            if (bytes == 66) out[0] &= 1;
        } while (!scalar(out, k));
        wipe(k);
        return out;
    }
    Number digest(const Bytes& hash) const { return read_number(hash.data(), std::min(hash.size(), bytes), n.size()); }
};

const Curve* curve_of(std::string_view name) {
    if (name == "P-256") {
        static const Curve c(32, "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff", "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551",
                             "5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b", "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296",
                             "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5");
        return &c;
    }
    if (name == "P-384") {
        static const Curve c(48, "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff",
                             "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973",
                             "b3312fa7e23ee7e4988e056be3f82d19181d9c6efe8141120314088f5013875ac656398d8a2ed19d2a85c8edd3ec2aef",
                             "aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542a385502f25dbf55296c3a545e3872760ab7",
                             "3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0b8c00a60b1ce1d7e819d7a431d7c90ea0e5f");
        return &c;
    }
    if (name == "P-521") {
        static const Curve c(66, "01ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
                             "01fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffa51868783bf2f966b7fcc0148f709a5d03bb5c9b8899c47aebb6fb71e91386409",
                             "0051953eb9618e1c9a1f929a21a0b68540eea2da725b99b315f3b8b489918ef109e156193951ec7e937b1652c0bd3bb1bf073573df883d2c34f1ef451fd46b503f00",
                             "00c6858e06b70404e9cd9e3ecb662395b4429c648139053fb521f828af606b4d3dbaa14b5e77efe75928fe1dc127a2ffa8de3348b3c1856a429bf97e7e31c2e5bd66",
                             "011839296a789a3bc0045c8a5fb42c7d1bd998f54449579b446817afbd17273e662c97ee72995ef42640c550b9013fad0761353c7086a272c24088be94769fd16650");
        return &c;
    }
    return nullptr;
}

// --- -x^2 + y^2 = 1 + d x^2 y^2 over 2^255 - 19

struct EdPoint { std::array<Limb, 32 / kLimbBytes> x{}, y{}, z{}, t{}; }; // extended coordinates

struct Edwards {
    static constexpr size_t kLimbs = 32 / kLimbBytes;
    Modulus p{from_hex("7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffed", kLimbs)};
    Modulus order{from_hex("1000000000000000000000000000000014def9dea2f79cd65812631a5cf5d3ed", kLimbs)};
    Number d = p.enter(from_hex("52036cee2b6ffe738cc740797779e89800700a4d4141d8ab75eb4dca135978a3", kLimbs)), d2 = d;
    Number root = p.enter(from_hex("2b8324804fc1df0b2b4d00993dfbd7a72f431806ad2fe478c4ee1b274a0ea0b0", kLimbs)); // of -1
    EdPoint g;

    Edwards() {
        p.add(d2.data(), d.data(), d.data());
        g = make(p.enter(from_hex("216936d3cd6e53fec0a4e231fdd6dc5c692cc7609525a7b2c9562d608f25d51a", kLimbs)),
                 p.enter(from_hex("6666666666666666666666666666666666666666666666666666666666666658", kLimbs)));
    }
    EdPoint make(const Number& x, const Number& y) const {
        EdPoint out = neutral();
        const Number t = p.mul(x, y);
        std::copy(x.begin(), x.end(), out.x.begin());
        std::copy(y.begin(), y.end(), out.y.begin());
        std::copy(t.begin(), t.end(), out.t.begin());
        return out;
    }
    EdPoint neutral() const {
        EdPoint out;
        std::copy(p.one.begin(), p.one.end(), out.y.begin());
        std::copy(p.one.begin(), p.one.end(), out.z.begin());
        return out;
    }
    EdPoint add(const EdPoint& l, const EdPoint& r) const { // RFC 8032, 5.1.4; complete
        using E = decltype(l.x);
        std::remove_const_t<E> a, b, c, e, f, g_, h, u;
        p.sub(a.data(), l.y.data(), l.x.data()), p.sub(u.data(), r.y.data(), r.x.data()), p.mul(a.data(), a.data(), u.data());
        p.add(b.data(), l.y.data(), l.x.data()), p.add(u.data(), r.y.data(), r.x.data()), p.mul(b.data(), b.data(), u.data());
        p.mul(c.data(), l.t.data(), d2.data()), p.mul(c.data(), c.data(), r.t.data());
        p.mul(u.data(), l.z.data(), r.z.data()), p.add(u.data(), u.data(), u.data());
        p.sub(e.data(), b.data(), a.data()), p.sub(f.data(), u.data(), c.data());
        p.add(g_.data(), u.data(), c.data()), p.add(h.data(), b.data(), a.data());
        EdPoint o;
        p.mul(o.x.data(), e.data(), f.data()), p.mul(o.y.data(), g_.data(), h.data());
        p.mul(o.t.data(), e.data(), h.data()), p.mul(o.z.data(), f.data(), g_.data());
        return o;
    }
    EdPoint times(const EdPoint& base, const Number& k) const { return Curve::scaled_of(*this, base, k); }
    static Number number(const std::array<Limb, kLimbs>& a) { return Number(a.begin(), a.end()); }

    Bytes write(const EdPoint& a) const {
        const Number z = p.inverse(number(a.z)), x = p.leave(p.mul(number(a.x), z)), y = p.leave(p.mul(number(a.y), z));
        Bytes out(32);
        write_number(y.data(), y.size(), out.data(), 32);
        std::reverse(out.begin(), out.end());
        out[31] |= static_cast<uint8_t>((x[0] & 1) << 7);
        return out;
    }
    bool read(const uint8_t* from, EdPoint& out) const {
        Bytes b(from, from + 32);
        std::reverse(b.begin(), b.end());
        const Limb sign = b[0] >> 7;
        b[0] &= 127;
        const Number plain = read_number(b.data(), 32, kLimbs);
        if (!is_less(plain.data(), p.m.data(), kLimbs)) return false;
        const Number y = p.enter(plain), y2 = p.mul(y, y);
        Number u = y2, v = p.mul(d, y2);
        p.sub(u.data(), u.data(), p.one.data());
        p.add(v.data(), v.data(), p.one.data());
        // x = u v^3 (u v^7)^((p - 5) / 8)
        const Number v3 = p.mul(p.mul(v, v), v), v7 = p.mul(p.mul(v3, v3), v);
        Number x = p.mul(p.mul(u, v3), p.power(p.mul(u, v7), from_hex("0ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffd", kLimbs)));
        if (Number check = p.mul(v, p.mul(x, x)); check != u) {
            Number minus(kLimbs);
            p.sub(minus.data(), minus.data(), u.data());
            if (check != minus) return false;
            x = p.mul(x, root);
        }
        const Number shown = p.leave(x);
        if ((shown[0] & 1) != sign) {
            if (zero_mask(shown.data(), kLimbs)) return false;
            Number minus(kLimbs);
            p.sub(minus.data(), minus.data(), x.data());
            x = minus;
        }
        out = make(x, y);
        return true;
    }
    bool is_small(EdPoint a) const { // its order divides 8
        for (int i = 0; i < 3; ++i) a = add(a, a);
        return zero_mask(a.x.data(), kLimbs) && a.y == a.z;
    }
    Number scalar(Bytes little_endian) const { // modulo the order, in Montgomery form
        std::reverse(little_endian.begin(), little_endian.end());
        const Number out = order.enter(read_number(little_endian));
        wipe(little_endian);
        return out;
    }
};
const Edwards& edwards() {
    static const Edwards e;
    return e;
}

Bytes digest(std::string_view hash, const Bytes& data) {
    Bytes out;
    webcrypto_digest(hash, data.data(), data.size(), out);
    return out;
}

Bytes joined(std::initializer_list<const Bytes*> parts) {
    Bytes out;
    for (const Bytes* p : parts) out.insert(out.end(), p->begin(), p->end());
    return out;
}

// The scalar and the prefix of RFC 8032, 5.1.5
bool ed_expand(const Bytes& secret, Bytes& scalar, Bytes& prefix) {
    if (secret.size() != 32) return false;
    Bytes h = digest("SHA-512", secret);
    h[0] &= 248;
    h[31] = static_cast<uint8_t>((h[31] & 127) | 64);
    scalar.assign(h.begin(), h.begin() + 32);
    prefix.assign(h.begin() + 32, h.end());
    wipe(h);
    return true;
}

Number little_number(Bytes b) {
    std::reverse(b.begin(), b.end());
    Number out = read_number(b);
    wipe(b);
    return out;
}

// --- RSA

struct RsaKey {
    Bytes n, e, d, p, q, dp, dq, qi; // without zeros in front

    ~RsaKey() {
        for (Bytes* b : {&d, &p, &q, &dp, &dq, &qi}) wipe(*b);
    }
};

bool read_der(const uint8_t*& at, const uint8_t* end, uint8_t tag, const uint8_t*& body, size_t& len) {
    if (end - at < 2 || *at++ != tag) return false;
    len = *at++;
    if (len & 0x80) {
        size_t count = len & 0x7F;
        if (count == 0 || count > 4 || static_cast<size_t>(end - at) < count) return false;
        for (len = 0; count > 0; --count) len = len << 8 | *at++;
    }
    if (static_cast<size_t>(end - at) < len) return false;
    body = at;
    at += len;
    return true;
}

bool read_rsa(const Bytes& der, bool is_private, RsaKey& key) {
    const uint8_t *at = der.data(), *end = at + der.size(), *body = nullptr;
    size_t len = 0;
    if (!read_der(at, end, 0x30, body, len) || at != end) return false;
    at = body;
    end = body + len;
    if (is_private && (!read_der(at, end, 2, body, len) || len != 1 || *body != 0)) return false; // two primes
    for (Bytes* to : {&key.n, &key.e, &key.d, &key.p, &key.q, &key.dp, &key.dq, &key.qi}) {
        if (!is_private && to == &key.d) break;
        if (!read_der(at, end, 2, body, len) || len == 0 || (*body & 0x80)) return false;
        while (len > 0 && *body == 0) ++body, --len;
        if (len == 0) return false;
        to->assign(body, body + len);
    }
    if (at != end) return false;
    const size_t bits = bit_length(read_number(key.n));
    if (bits < 256 || bits > 16384 || !(key.n.back() & 1) || !(key.e.back() & 1) || key.e.size() > key.n.size() || (key.e.size() == 1 && key.e[0] == 1)) return false;
    return !is_private || ((key.p.back() & 1) && (key.q.back() & 1) && key.p.size() > 1 && key.q.size() > 1);
}

void put_der(Bytes& out, uint8_t tag, const Bytes& body) {
    out.push_back(tag);
    if (body.size() < 128) out.push_back(static_cast<uint8_t>(body.size()));
    else {
        int count = 1;
        while (body.size() >> (8 * count)) ++count;
        out.push_back(static_cast<uint8_t>(0x80 | count));
        while (count-- > 0) out.push_back(static_cast<uint8_t>(body.size() >> (8 * count)));
    }
    out.insert(out.end(), body.begin(), body.end());
}

// of n.size() bytes
Bytes rsa_public_step(const RsaKey& key, const Bytes& in) {
    const Number a = read_number(in.data(), in.size(), (key.n.size() + kLimbBytes - 1) / kLimbBytes);
    const Modulus m(read_number(key.n));
    if (in.size() != key.n.size() || !is_less(a.data(), m.m.data(), m.size())) return {};
    const Number out = m.leave(m.public_power(m.enter(a), read_number(key.e)));
    Bytes r(key.n.size());
    write_number(out.data(), out.size(), r.data(), r.size());
    return r;
}

Number product(const Number& a, const Number& b) {
    Number out(a.size() + b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        Limb carry = 0;
        for (size_t j = 0; j < b.size(); ++j) {
            const Wide w = Wide(a[i]) * b[j] + out[i + j] + carry;
            out[i + j] = static_cast<Limb>(w);
            carry = static_cast<Limb>(w >> kLimbBits);
        }
        out[i + b.size()] = carry;
    }
    return out;
}

// By the two primes. The result is checked, as one wrong step would give the primes away
Bytes rsa_private_step(const RsaKey& key, const Bytes& in) {
    if (in.size() != key.n.size()) return {};
    const Number a = read_number(in);
    const Modulus p(read_number(key.p)), q(read_number(key.q));
    Number m1 = p.power(p.enter(a), read_number(key.dp)), m2 = q.leave(q.power(q.enter(a), read_number(key.dq)));
    const Number m2p = p.enter(m2);
    p.sub(m1.data(), m1.data(), m2p.data());
    Number h = p.leave(p.mul(m1, p.enter(read_number(key.qi))));
    Number sum = product(h, q.m);
    Limb carry = 0;
    for (size_t i = 0; i < sum.size(); ++i) {
        const Wide w = Wide(sum[i]) + (i < m2.size() ? m2[i] : 0) + carry;
        sum[i] = static_cast<Limb>(w);
        carry = static_cast<Limb>(w >> kLimbBits);
    }
    Bytes out(key.n.size());
    write_number(sum.data(), sum.size(), out.data(), out.size());
    for (Number* n : {&m1, &m2, &h, &sum}) wipe(*n);
    if (rsa_public_step(key, out) != in) return {};
    return out;
}

void mask_with(std::string_view hash, const uint8_t* seed, size_t seed_len, uint8_t* to, size_t len) { // MGF1
    Bytes block(seed, seed + seed_len);
    block.resize(seed_len + 4);
    for (uint32_t i = 0; len > 0; ++i) {
        for (size_t k = 0; k < 4; ++k) block[seed_len + k] = static_cast<uint8_t>(i >> (24 - 8 * k));
        const Bytes h = digest(hash, block);
        const size_t n = std::min(len, h.size());
        for (size_t k = 0; k < n; ++k) to[k] ^= h[k];
        to += n;
        len -= n;
    }
}

// EMSA-PKCS1-v1_5; empty if the key is too short
Bytes pkcs1_block(std::string_view hash, const Bytes& message, size_t size) {
    static constexpr uint8_t kSha1[] = {0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e, 0x03, 0x02, 0x1a, 0x05, 0x00, 0x04, 0x14};
    const Bytes h = digest(hash, message);
    Bytes info(kSha1, kSha1 + sizeof(kSha1));
    if (hash != "SHA-1") {
        const uint8_t which = h.size() == 32 ? 1 : h.size() == 48 ? 2 : 3, length = static_cast<uint8_t>(h.size());
        info = {0x30, static_cast<uint8_t>(17 + length), 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, which, 0x05, 0x00, 0x04, length};
    }
    if (size < info.size() + h.size() + 11) return {};
    Bytes out(size, 0xFF);
    out[0] = 0;
    out[1] = 1;
    out[size - h.size() - info.size() - 1] = 0;
    std::copy(info.begin(), info.end(), out.end() - static_cast<ptrdiff_t>(h.size() + info.size()));
    std::copy(h.begin(), h.end(), out.end() - static_cast<ptrdiff_t>(h.size()));
    return out;
}

// The hash of EMSA-PSS
Bytes pss_hash(std::string_view hash, const Bytes& message, const uint8_t* salt, size_t salt_len) {
    Bytes all(8);
    const Bytes h = digest(hash, message);
    all.insert(all.end(), h.begin(), h.end());
    all.insert(all.end(), salt, salt + salt_len);
    return digest(hash, all);
}

// Primes below 2^14, to sort out most numbers quickly
const std::vector<uint16_t>& small_primes() {
    static const std::vector<uint16_t> primes = [] {
        std::vector<uint16_t> out;
        std::vector<bool> no(1 << 14);
        for (uint32_t i = 3; i < no.size(); i += 2) {
            if (no[i]) continue;
            out.push_back(static_cast<uint16_t>(i));
            for (uint32_t k = i * i; k < no.size(); k += 2 * i) no[k] = true;
        }
        return out;
    }();
    return primes;
}

uint32_t remainder(const Number& a, uint32_t by) {
    uint64_t r = 0;
    for (size_t i = a.size(); i-- > 0;)
        for (size_t part = kLimbBits / 32; part-- > 0;) r = (r << 32 | static_cast<uint32_t>(a[i] >> (32 * part))) % by;
    return static_cast<uint32_t>(r);
}

bool is_probably_prime(const Number& a, int rounds) { // Miller and Rabin
    const Modulus m(a);
    Number minus_one(a.size()), odd = a;
    m.sub(minus_one.data(), minus_one.data(), m.one.data());
    odd[0] -= 1;
    size_t twos = 0;
    while (!(odd[twos / kLimbBits] >> (twos % kLimbBits) & 1)) ++twos;
    Number exponent(a.size());
    for (size_t i = 0; i < exponent.size(); ++i) {
        const size_t from = i + twos / kLimbBits, by = twos % kLimbBits;
        if (from < odd.size()) exponent[i] = odd[from] >> by;
        if (by && from + 1 < odd.size()) exponent[i] |= odd[from + 1] << (kLimbBits - by);
    }
    for (int i = 0; i < rounds; ++i) {
        Number base(a.size());
        webcrypto_random(reinterpret_cast<uint8_t*>(base.data()), base.size() * kLimbBytes);
        Number x = m.power(m.enter(base), exponent);
        bool passed = x == m.one || x == minus_one;
        for (size_t k = 1; k < twos && !passed; ++k) {
            x = m.mul(x, x);
            passed = x == minus_one;
        }
        if (!passed) return false;
    }
    return true;
}

// Its two highest bits are set, so that the product of two has all its bits; p - 1 has no factor `e`
Number new_prime(size_t bits, uint32_t e) {
    const size_t limbs = (bits + kLimbBits - 1) / kLimbBits;
    const std::vector<uint16_t>& primes = small_primes();
    std::vector<uint32_t> rest(primes.size());
    for (;;) {
        Number start(limbs);
        webcrypto_random(reinterpret_cast<uint8_t*>(start.data()), limbs * kLimbBytes);
        if (bits % kLimbBits) start.back() &= (Limb(1) << (bits % kLimbBits)) - 1;
        for (const size_t at : {bits - 1, bits - 2}) start[at / kLimbBits] |= Limb(1) << (at % kLimbBits);
        start[0] |= 1;
        for (size_t i = 0; i < primes.size(); ++i) rest[i] = remainder(start, primes[i]);
        const uint32_t e_rest = remainder(start, e);
        for (uint32_t step = 0; step < 8192; step += 2) {
            bool ok = (e_rest + step) % e != 1;
            for (size_t i = 0; ok && i < primes.size(); ++i) ok = (rest[i] + step) % primes[i] != 0;
            if (!ok) continue;
            Number a = start;
            Limb carry = step;
            for (Limb& l : a) {
                l += carry;
                carry = l < carry;
            }
            if (carry || bit_length(a) != bits) break;
            if (is_probably_prime(a, 1) && is_probably_prime(a, 8)) return a;
        }
    }
}

// 1 / e modulo `m`, for a prime e that does not divide m: (1 + k m) / e
Number small_inverse(const Number& m, uint32_t e) {
    const uint64_t r = remainder(m, e);
    uint64_t k = 0;
    while ((1 + k * r) % e != 0) ++k;
    Number out(m.size() + 1);
    Limb carry = 1;
    for (size_t i = 0; i < m.size(); ++i) {
        const Wide w = Wide(m[i]) * static_cast<Limb>(k) + carry;
        out[i] = static_cast<Limb>(w);
        carry = static_cast<Limb>(w >> kLimbBits);
    }
    out.back() = carry;
    uint64_t left = 0;
    for (size_t i = out.size(); i-- > 0;) {
        Limb quotient = 0;
        for (size_t part = kLimbBits / 32; part-- > 0;) {
            const uint64_t v = left << 32 | static_cast<uint32_t>(out[i] >> (32 * part));
            quotient |= static_cast<Limb>(v / e) << (32 * part);
            left = v % e;
        }
        out[i] = quotient;
    }
    return out;
}

} // namespace

size_t ec_size(std::string_view curve) { return curve == "P-256" ? 32 : curve == "P-384" ? 48 : curve == "P-521" ? 66 : 0; }

bool ec_public(std::string_view curve, const Bytes& secret, Bytes& out) {
    const Curve* const c = curve_of(curve);
    Number k;
    const bool ok = c && c->scalar(secret, k) && c->write(c->times(c->g, k), out);
    wipe(k);
    return ok;
}

bool ec_is_point(std::string_view curve, const Bytes& point) {
    const Curve* const c = curve_of(curve);
    Point p;
    return c && c->read(point, p);
}

bool ec_expand(std::string_view curve, const Bytes& point, Bytes& out) {
    const Curve* const c = curve_of(curve);
    if (!c || point.size() != 1 + c->bytes || (point[0] & 0xFE) != 2) return false;
    const Number x = read_number(point.data() + 1, c->bytes, c->p.size());
    if (!is_less(x.data(), c->p.m.data(), c->p.size())) return false;
    // All three primes are 3 modulo 4: the root is the power (p + 1) / 4
    Number exponent = c->p.m;
    Limb carry = 1;
    for (Limb& l : exponent) {
        l += carry;
        carry = l < carry;
    }
    for (size_t i = 0; i < exponent.size(); ++i) exponent[i] = exponent[i] >> 2 | (i + 1 < exponent.size() ? exponent[i + 1] : carry) << (kLimbBits - 2);
    const Number square = c->right_side(c->p.enter(x));
    const Number root = c->p.power(square, exponent);
    if (c->p.mul(root, root) != square) return false;
    Number y = c->p.leave(root);
    if ((y[0] & 1) != (point[0] & 1)) {
        const Number zero(y.size());
        c->p.sub(y.data(), zero.data(), y.data());
    }
    out.assign(1 + 2 * c->bytes, 4);
    std::copy(point.begin() + 1, point.end(), out.begin() + 1);
    write_number(y.data(), y.size(), out.data() + 1 + c->bytes, c->bytes);
    return true;
}

void ec_generate(std::string_view curve, Bytes& secret) {
    if (const Curve* const c = curve_of(curve)) secret = c->random_scalar();
}

bool ec_shared(std::string_view curve, const Bytes& secret, const Bytes& point, Bytes& out) {
    const Curve* const c = curve_of(curve);
    Number k, x, y;
    Point p;
    if (!c || !c->scalar(secret, k) || !c->read(point, p) || !c->affine(c->times(p, k), x, y)) return false;
    out.resize(c->bytes);
    write_number(x.data(), x.size(), out.data(), out.size());
    for (Number* n : {&k, &x, &y}) wipe(*n);
    return true;
}

bool ecdsa_sign(std::string_view curve, const Bytes& secret, const Bytes& digest, Bytes& out) {
    const Curve* const c = curve_of(curve);
    Number d, k, x, y;
    if (!c || !c->scalar(secret, d)) return false;
    const Modulus& n = c->n;
    for (;;) {
        Bytes random = c->random_scalar();
        c->scalar(random, k);
        wipe(random);
        if (!c->affine(c->times(c->g, k), x, y)) continue;
        const Number r = n.enter(x);
        // s = (z + r d) / k
        Number s = n.mul(r, n.enter(d));
        const Number z = n.enter(c->digest(digest));
        n.add(s.data(), s.data(), z.data());
        s = n.leave(n.mul(s, n.inverse(n.enter(k))));
        const Number shown = n.leave(r);
        if (zero_mask(shown.data(), n.size()) || zero_mask(s.data(), n.size())) continue;
        out.resize(2 * c->bytes);
        write_number(shown.data(), shown.size(), out.data(), c->bytes);
        write_number(s.data(), s.size(), out.data() + c->bytes, c->bytes);
        break;
    }
    wipe(d);
    wipe(k);
    return true;
}

bool ecdsa_verify(std::string_view curve, const Bytes& point, const Bytes& digest, const Bytes& signature) {
    const Curve* const c = curve_of(curve);
    Point q;
    Number r, s, x, y;
    if (!c || signature.size() != 2 * c->bytes || !c->read(point, q)) return false;
    const auto middle = signature.begin() + static_cast<ptrdiff_t>(c->bytes);
    if (!c->scalar(Bytes(signature.begin(), middle), r) || !c->scalar(Bytes(middle, signature.end()), s)) return false;
    const Modulus& n = c->n;
    const Number w = n.inverse(n.enter(s));
    const Number u1 = n.leave(n.mul(n.enter(c->digest(digest)), w)), u2 = n.leave(n.mul(n.enter(r), w));
    return c->affine(c->add(c->times(c->g, u1), c->times(q, u2)), x, y) && n.leave(n.enter(x)) == r;
}

bool ed25519_public(const Bytes& secret, Bytes& out) {
    Bytes scalar, prefix;
    if (!ed_expand(secret, scalar, prefix)) return false;
    Number k = little_number(scalar);
    out = edwards().write(edwards().times(edwards().g, k));
    wipe(k);
    wipe(scalar);
    wipe(prefix);
    return true;
}

bool ed25519_sign(const Bytes& secret, const Bytes& message, Bytes& out) {
    const Edwards& e = edwards();
    Bytes scalar, prefix, point;
    if (!ed_expand(secret, scalar, prefix) || !ed25519_public(secret, point)) return false;
    const Number r = e.scalar(digest("SHA-512", joined({&prefix, &message})));
    out = e.write(e.times(e.g, e.order.leave(r)));
    Number s = e.order.mul(e.scalar(digest("SHA-512", joined({&out, &point, &message}))), e.scalar(scalar));
    e.order.add(s.data(), s.data(), r.data());
    s = e.order.leave(s);
    Bytes tail(32);
    write_number(s.data(), s.size(), tail.data(), 32);
    out.insert(out.end(), tail.rbegin(), tail.rend());
    wipe(scalar);
    wipe(prefix);
    return true;
}

bool ed25519_verify(const Bytes& point, const Bytes& message, const Bytes& signature) {
    const Edwards& e = edwards();
    EdPoint a, r;
    if (point.size() != 32 || signature.size() != 64 || !e.read(point.data(), a) || !e.read(signature.data(), r) || e.is_small(a) || e.is_small(r)) return false;
    const Number s = little_number(Bytes(signature.begin() + 32, signature.end()));
    if (!is_less(s.data(), e.order.m.data(), s.size())) return false;
    const Bytes shown(signature.begin(), signature.begin() + 32);
    const Number k = e.order.leave(e.scalar(digest("SHA-512", joined({&shown, &point, &message}))));
    const std::array<Limb, Edwards::kLimbs> zero{};
    e.p.sub(a.x.data(), zero.data(), a.x.data()); // -A
    e.p.sub(a.t.data(), zero.data(), a.t.data());
    return e.write(e.add(e.times(e.g, s), e.times(a, k))) == shown;
}

bool x25519_public(const Bytes& secret, Bytes& out) {
    Bytes base(32);
    base[0] = 9;
    return x25519_shared(secret, base, out);
}

bool x25519_shared(const Bytes& secret, const Bytes& point, Bytes& out) {
    if (secret.size() != 32 || point.size() != 32) return false;
    out.resize(32);
    return crypto::x25519(out.data(), secret.data(), point.data());
}

size_t rsa_bits(const Bytes& key, bool is_private) {
    RsaKey k;
    return read_rsa(key, is_private, k) ? bit_length(read_number(k.n)) : 0;
}

bool rsa_is_consistent(const Bytes& key) {
    RsaKey k;
    if (!read_rsa(key, true, k)) return false;
    Number n = product(read_number(k.p), read_number(k.q));
    Bytes whole((n.size()) * kLimbBytes);
    write_number(n.data(), n.size(), whole.data(), whole.size());
    whole.erase(whole.begin(), std::find_if(whole.begin(), whole.end(), [](uint8_t b) { return b != 0; }));
    if (whole != k.n) return false;
    // The steps by the two primes check themselves; the same has to come from d
    Bytes in(k.n.size());
    webcrypto_random(in.data(), in.size());
    in[0] = 0;
    const Bytes out = rsa_private_step(k, in);
    if (out.empty()) return false;
    const Modulus m(read_number(k.n));
    Number by_d = m.leave(m.power(m.enter(read_number(in)), read_number(k.d)));
    Bytes same(k.n.size());
    write_number(by_d.data(), by_d.size(), same.data(), same.size());
    return same == out;
}

bool rsa_generate(size_t bits, uint32_t exponent, Bytes& out) {
    if (bits < 256 || bits > 16384 || bits % 8 || (exponent != 3 && exponent != 65537)) return false;
    Number p, q, n;
    do {
        p = new_prime(bits - bits / 2, exponent);
        q = new_prime(bits / 2, exponent);
        q.resize(p.size());
        if (is_less(p.data(), q.data(), p.size())) std::swap(p, q);
        n = product(p, q);
        Number apart(p.size());
        sub_to(apart.data(), p.data(), q.data(), p.size());
        if (bit_length(apart) + 100 < bits / 2) n.clear(); // too near to each other
    } while (bit_length(n) != bits);
    Number p1 = p, q1 = q;
    p1[0] -= 1;
    q1[0] -= 1;
    const Modulus mp(p);
    Number d = small_inverse(product(p1, q1), exponent), dp = small_inverse(p1, exponent), dq = small_inverse(q1, exponent), qi = mp.leave(mp.inverse(mp.enter(q)));
    Bytes body;
    put_der(body, 2, {0});
    const Number e{exponent};
    for (const Number* v : std::initializer_list<const Number*>{&n, &e, &d, &p, &q, &dp, &dq, &qi}) {
        Bytes one(bit_length(*v) / 8 + 1); // the highest bit is the sign
        write_number(v->data(), v->size(), one.data(), one.size());
        put_der(body, 2, one);
        wipe(one);
    }
    out.clear();
    put_der(out, 0x30, body);
    wipe(body);
    for (Number* v : {&p, &q, &p1, &q1, &d, &dp, &dq, &qi}) wipe(*v);
    return true;
}

bool rsa_sign(const Bytes& key, std::string_view hash, bool pss, size_t salt_length, const Bytes& message, Bytes& out) {
    RsaKey k;
    if (!read_rsa(key, true, k)) return false;
    Bytes block;
    if (pss) {
        const size_t bits = bit_length(read_number(k.n)) - 1, size = (bits + 7) / 8, length = digest(hash, {}).size();
        if (size < length + salt_length + 2) return false;
        Bytes salt(salt_length);
        webcrypto_random(salt.data(), salt.size());
        const Bytes h = pss_hash(hash, message, salt.data(), salt.size());
        block.assign(size, 0);
        block[size - length - salt_length - 2] = 1;
        std::copy(salt.begin(), salt.end(), block.end() - static_cast<ptrdiff_t>(length + 1 + salt_length));
        mask_with(hash, h.data(), h.size(), block.data(), size - length - 1);
        block[0] &= static_cast<uint8_t>(0xFF >> (8 * size - bits));
        std::copy(h.begin(), h.end(), block.end() - static_cast<ptrdiff_t>(length + 1));
        block.back() = 0xBC;
        block.insert(block.begin(), k.n.size() - size, 0);
    } else block = pkcs1_block(hash, message, k.n.size());
    if (block.empty()) return false;
    out = rsa_private_step(k, block);
    return !out.empty();
}

bool rsa_verify(const Bytes& key, std::string_view hash, bool pss, size_t salt_length, const Bytes& message, const Bytes& signature) {
    RsaKey k;
    if (!read_rsa(key, false, k)) return false;
    Bytes block = rsa_public_step(k, signature);
    if (block.empty()) return false;
    if (!pss) return block == pkcs1_block(hash, message, k.n.size());
    const size_t bits = bit_length(read_number(k.n)) - 1, size = (bits + 7) / 8, length = digest(hash, {}).size();
    if (block.size() > size) {
        if (block[0]) return false;
        block.erase(block.begin());
    }
    if (size < length + salt_length + 2 || block.back() != 0xBC) return false;
    const size_t db = size - length - 1, from = db - salt_length;
    const uint8_t top = static_cast<uint8_t>(0xFF >> (8 * size - bits));
    if (block[0] & ~top) return false;
    const Bytes h(block.begin() + static_cast<ptrdiff_t>(db), block.end() - 1);
    mask_with(hash, h.data(), h.size(), block.data(), db);
    block[0] &= top;
    for (size_t i = 0; i + 1 < from; ++i) if (block[i]) return false;
    return block[from - 1] == 1 && pss_hash(hash, message, block.data() + from, salt_length) == h;
}

bool rsa_oaep_encrypt(const Bytes& key, std::string_view hash, const Bytes& label, const Bytes& message, Bytes& out) {
    RsaKey k;
    if (!read_rsa(key, false, k)) return false;
    const Bytes l = digest(hash, label);
    const size_t size = k.n.size(), h = l.size();
    if (size < 2 * h + 2 || message.size() > size - 2 * h - 2) return false;
    Bytes block(size);
    uint8_t *const seed = block.data() + 1, *const db = seed + h;
    webcrypto_random(seed, h);
    std::copy(l.begin(), l.end(), db);
    block[size - message.size() - 1] = 1;
    std::copy(message.begin(), message.end(), block.end() - static_cast<ptrdiff_t>(message.size()));
    mask_with(hash, seed, h, db, size - h - 1);
    mask_with(hash, db, size - h - 1, seed, h);
    out = rsa_public_step(k, block);
    return !out.empty();
}

bool rsa_oaep_decrypt(const Bytes& key, std::string_view hash, const Bytes& label, const Bytes& data, Bytes& out) {
    RsaKey k;
    if (!read_rsa(key, true, k)) return false;
    const Bytes l = digest(hash, label);
    const size_t size = k.n.size(), h = l.size();
    Bytes block = size < 2 * h + 2 ? Bytes() : rsa_private_step(k, data);
    if (block.empty()) return false;
    uint8_t *const seed = block.data() + 1, *const db = seed + h;
    mask_with(hash, db, size - h - 1, seed, h);
    mask_with(hash, seed, h, db, size - h - 1);
    // What is wrong must not show in the time
    Limb bad = block[0], found = 0, place = 0;
    for (size_t i = 0; i < h; ++i) bad |= db[i] ^ l[i];
    for (size_t i = 2 * h + 1; i < size; ++i) {
        const Limb one = is_zero_mask(block[i] ^ 1u), zero = is_zero_mask(block[i]);
        place |= i & one & ~found;
        bad |= ~found & ~one & ~zero & 1;
        found |= one;
    }
    bad |= ~found & 1;
    const bool ok = bad == 0;
    if (ok) out.assign(block.begin() + static_cast<ptrdiff_t>(place) + 1, block.end());
    wipe(block);
    return ok;
}

} // namespace brwsr
