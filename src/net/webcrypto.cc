// W3C Web Cryptography API primitives built on krnl/include/crypto (zero external deps)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/webcrypto.h"
#include "net/public_key.h"

#include "abi/endian.h"
#include "core/str.h"
#include "crypto/aes_modes.h"
#include "crypto/gcm.h"
#include "crypto/hmac.h"
#include "crypto/sha1.h"
#include "crypto/sha256.h"
#include "crypto/sha512.h"
#include "crypto/wipe.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <cstdlib>
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#ifndef BRWSR_KRNL
#ifndef __APPLE__
#include <sys/random.h>
#else
#include <stdlib.h>
#endif
#endif
#endif

namespace brwsr {

namespace {

std::string norm_hash(std::string_view alg) {
    std::string s = ascii_lower(alg);
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '-' && c != '_' && c != ' ') out.push_back(c);
    }
    return out;
}

// Calls `f` with the hash of that name; false when there is none.
template <class F> bool with_hash(std::string_view alg, F&& f) {
    const std::string a = norm_hash(alg);
    if (a == "sha1") return f(crypto::Sha1()), true;
    if (a == "sha256") return f(crypto::Sha256()), true;
    if (a == "sha384") return f(crypto::Sha384()), true;
    if (a == "sha512") return f(crypto::Sha512()), true;
    return false;
}

bool aes_key(size_t len) { return len == 16 || len == 24 || len == 32; }

// Only the last `bits` bits count.
void next_counter(uint8_t ctr[16], size_t bits) {
    for (size_t i = 16; bits && i--;) {
        const uint8_t mask = bits < 8 ? static_cast<uint8_t>((1u << bits) - 1u) : 0xFF, sum = static_cast<uint8_t>((ctr[i] + 1u) & mask);
        ctr[i] = static_cast<uint8_t>((ctr[i] & ~mask) | sum);
        if (sum) return;
        bits -= bits < 8 ? bits : 8;
    }
}

} // namespace

bool try_webcrypto_random(uint8_t* dst, size_t len) {
    if (!dst || len == 0) return true;
#ifdef _WIN32
    while (len > 0) {
        ULONG n = len > ULONG_MAX ? ULONG_MAX : static_cast<ULONG>(len);
        if (BCryptGenRandom(nullptr, dst, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        dst += n;
        len -= n;
    }
    return true;
#else
    size_t got = 0;
#if defined(__APPLE__)
    arc4random_buf(dst, len); // no getrandom() on macOS; kernel CSPRNG, cannot fail
    return true;
#elif !defined(BRWSR_KRNL)
    while (got < len) {
        ssize_t r = ::getrandom(dst + got, len - got, 0);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == ENOSYS) break; // fallback to /dev/urandom below
        return false;
    }
    if (got == len) return true;
#endif
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    while (got < len) {
        ssize_t r = ::read(fd, dst + got, len - got);
        if (r > 0) {
            got += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fd);
    return got == len;
#endif
}

void webcrypto_random(uint8_t* dst, size_t len) {
    if (!try_webcrypto_random(dst, len)) {
        // Fail closed: never emit deterministic fallback PRNG bytes.
        crypto::wipe(dst, len);
        __builtin_trap();
    }
}

std::string webcrypto_random_uuid() {
    uint8_t b[16]{};
    webcrypto_random(b, sizeof(b));
    b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u); // version 4
    b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u); // RFC 4122 variant
    char buf[40];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                  b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return std::string(buf);
}

bool webcrypto_digest(std::string_view hash_alg, const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
    return with_hash(hash_alg, [&]<class H>(H hash) {
        out.resize(H::kHash);
        hash.update(data, len).final(out.data());
    });
}

bool webcrypto_hmac_sign(std::string_view hash_alg, const uint8_t* key, size_t key_len,
                         const uint8_t* data, size_t len, std::vector<uint8_t>& out_sig) {
    return with_hash(hash_alg, [&]<class H>(H) {
        out_sig.resize(H::kHash);
        crypto::hmac<H>(out_sig.data(), key, key_len, data, len);
    });
}

bool webcrypto_hmac_verify(std::string_view hash_alg, const uint8_t* key, size_t key_len,
                           const uint8_t* sig, size_t sig_len, const uint8_t* data, size_t len) {
    std::vector<uint8_t> expected;
    return webcrypto_hmac_sign(hash_alg, key, key_len, data, len, expected) && expected.size() == sig_len &&
           crypto::equal(expected.data(), sig, sig_len);
}

bool webcrypto_aes_gcm_encrypt(const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len,
                               const uint8_t* aad, size_t aad_len, const uint8_t* plain, size_t plain_len,
                               std::vector<uint8_t>& out_ct_and_tag, size_t tag_len) {
    if (!aes_key(key_len) || !iv_len || tag_len > crypto::kGcmTag) return false;
    uint8_t tag[crypto::kGcmTag];
    out_ct_and_tag.resize(plain_len + tag_len);
    crypto::AesGcm(key, key_len).seal(out_ct_and_tag.data(), tag, iv, aad, aad_len, plain, plain_len, iv_len);
    if (tag_len) std::memcpy(out_ct_and_tag.data() + plain_len, tag, tag_len);
    return true;
}

bool webcrypto_aes_gcm_decrypt(const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len,
                               const uint8_t* aad, size_t aad_len, const uint8_t* ct_and_tag, size_t ct_and_tag_len,
                               std::vector<uint8_t>& out_plain, size_t tag_len) {
    if (!aes_key(key_len) || !iv_len || tag_len < 4 || tag_len > crypto::kGcmTag || ct_and_tag_len < tag_len) return false;
    const size_t len = ct_and_tag_len - tag_len;
    out_plain.resize(len);
    if (crypto::AesGcm(key, key_len).open(out_plain.data(), ct_and_tag + len, iv, aad, aad_len, ct_and_tag, len, iv_len, tag_len)) return true;
    out_plain.clear();
    return false;
}

bool webcrypto_aes_ctr_crypt(const uint8_t* key, size_t key_len, const uint8_t* counter16, size_t counter_bits,
                             const uint8_t* in, size_t len, std::vector<uint8_t>& out) {
    if (!aes_key(key_len) || !counter16 || !counter_bits || counter_bits > 128 || (len && !in)) return false;
    constexpr size_t kMany = 4;
    const crypto::Aes aes(key, key_len);
    uint8_t at[16], ctr[kMany * 16], ks[kMany * 16];
    std::memcpy(at, counter16, 16);
    out.resize(len);
    for (size_t pos = 0; pos < len; pos += sizeof(ks)) {
        for (size_t i = 0; i < sizeof(ctr); i += 16) {
            std::memcpy(ctr + i, at, 16);
            next_counter(at, counter_bits);
        }
        aes.crypt<kMany>(ctr, ks);
        const size_t part = std::min(len - pos, sizeof(ks));
        for (size_t i = 0; i < part; ++i) out[pos + i] = in[pos + i] ^ ks[i];
    }
    crypto::wipe(ks, sizeof(ks));
    return true;
}

bool webcrypto_aes_cbc_encrypt(const uint8_t* key, size_t key_len, const uint8_t iv[16],
                               const uint8_t* plain, size_t len, std::vector<uint8_t>& out) {
    if (!aes_key(key_len)) return false;
    uint8_t at[16];
    std::memcpy(at, iv, 16);
    out.resize(len / 16 * 16 + 16);
    crypto::aes_cbc_seal(out.data(), crypto::Aes(key, key_len), at, plain, len);
    return true;
}

bool webcrypto_aes_cbc_decrypt(const uint8_t* key, size_t key_len, const uint8_t iv[16],
                               const uint8_t* in, size_t len, std::vector<uint8_t>& out) {
    if (!aes_key(key_len)) return false;
    uint8_t at[16];
    std::memcpy(at, iv, 16);
    out.resize(len);
    const bool ok = crypto::aes_cbc_open(out.data(), crypto::AesDecrypt(key, key_len), at, in, len);
    out.resize(ok ? len : 0);
    return ok;
}

bool webcrypto_aes_wrap(const uint8_t* key, size_t key_len, const uint8_t* in, size_t len, std::vector<uint8_t>& out) {
    if (!aes_key(key_len) || len < 16 || len % 8) return false;
    out.resize(len + 8);
    return crypto::aes_key_wrap(out.data(), key, in, len / 8, key_len);
}

bool webcrypto_aes_unwrap(const uint8_t* key, size_t key_len, const uint8_t* in, size_t len, std::vector<uint8_t>& out) {
    if (!aes_key(key_len) || len < 24 || len % 8) return false;
    out.resize(len - 8);
    if (crypto::aes_key_unwrap(out.data(), key, in, len / 8 - 1, key_len)) return true;
    out.clear();
    return false;
}

bool webcrypto_hkdf(std::string_view hash_alg, const uint8_t* key, size_t key_len, const uint8_t* salt, size_t salt_len,
                    const uint8_t* info, size_t info_len, size_t out_len, std::vector<uint8_t>& out) {
    bool ok = false;
    with_hash(hash_alg, [&]<class H>(H) {
        if (out_len > 255 * H::kHash) return;
        uint8_t prk[H::kHash];
        out.resize(out_len);
        crypto::hkdf_extract<H>(prk, salt, salt_len, key, key_len);
        ok = crypto::hkdf_expand<H>(out.data(), out_len, prk, info, info_len);
        crypto::wipe(prk, sizeof(prk));
    });
    return ok;
}

bool webcrypto_pbkdf2(std::string_view hash_alg, const uint8_t* pass, size_t pass_len, const uint8_t* salt, size_t salt_len,
                      uint32_t iterations, size_t out_len, std::vector<uint8_t>& out) {
    return iterations && with_hash(hash_alg, [&]<class H>(H) {
        out.resize(out_len);
        crypto::pbkdf2<H>(out.data(), out_len, pass, pass_len, salt, salt_len, iterations);
    });
}

CryptoWork::~CryptoWork() { crypto::wipe(key.data(), key.size()); }

bool CryptoWork::run() {
    const uint8_t *k = key.data(), *d = data.data(), *p = param.data();
    const size_t kn = key.size(), dn = data.size(), pn = param.size();
    if (op == "digest") return webcrypto_digest(hash, d, dn, out);
    if (op == "hmac") return webcrypto_hmac_sign(hash, k, kn, d, dn, out);
    if (op == "verify") return out.assign(1, webcrypto_hmac_verify(hash, k, kn, p, pn, d, dn)), true;
    if (op == "gcm") return webcrypto_aes_gcm_encrypt(k, kn, p, pn, extra.data(), extra.size(), d, dn, out, number / 8);
    if (op == "ungcm") return webcrypto_aes_gcm_decrypt(k, kn, p, pn, extra.data(), extra.size(), d, dn, out, number / 8);
    if (op == "ctr") return pn == 16 && webcrypto_aes_ctr_crypt(k, kn, p, number, d, dn, out);
    if (op == "cbc") return pn == 16 && webcrypto_aes_cbc_encrypt(k, kn, p, d, dn, out);
    if (op == "uncbc") return pn == 16 && webcrypto_aes_cbc_decrypt(k, kn, p, d, dn, out);
    if (op == "wrap") return webcrypto_aes_wrap(k, kn, d, dn, out);
    if (op == "unwrap") return webcrypto_aes_unwrap(k, kn, d, dn, out);
    if (op == "hkdf") return webcrypto_hkdf(hash, k, kn, p, pn, extra.data(), extra.size(), length, out);
    if (op != "pbkdf2") return run_public_key();
    return webcrypto_pbkdf2(hash, k, kn, p, pn, number, length, out);
}

// Operations on curves have the name of the curve behind them
bool CryptoWork::run_public_key() {
    const size_t space = op.find(' ');
    const std::string_view what = std::string_view(op).substr(0, space), curve = space == std::string::npos ? std::string_view() : std::string_view(op).substr(space + 1);
    const auto answer = [&](bool yes) { return out.assign(1, yes), true; };
    const auto bits = [&](size_t n) { return n && (out = {static_cast<uint8_t>(n >> 8), static_cast<uint8_t>(n)}, true); };
    std::vector<uint8_t> digest;
    if (what == "ec-public") return ec_public(curve, key, out);
    if (what == "ec-expand") return ec_expand(curve, key, out);
    if (what == "ec-is-point") return ec_is_point(curve, key) && answer(true);
    if (what == "ec-generate") return ec_generate(curve, out), !out.empty();
    if (what == "ec-shared") return ec_shared(curve, key, param, out);
    if (what == "ec-sign") return webcrypto_digest(hash, data.data(), data.size(), digest) && ecdsa_sign(curve, key, digest, out);
    if (what == "ec-verify") return webcrypto_digest(hash, data.data(), data.size(), digest) && answer(ecdsa_verify(curve, key, digest, param));
    if (what == "ed-public") return ed25519_public(key, out);
    if (what == "ed-sign") return ed25519_sign(key, data, out);
    if (what == "ed-verify") return answer(ed25519_verify(key, data, param));
    if (what == "x-public") return x25519_public(key, out);
    if (what == "x-shared") return x25519_shared(key, param, out);
    if (what == "rsa-generate") return rsa_generate(number, static_cast<uint32_t>(length), out);
    if (what == "rsa-bits") return bits(rsa_bits(key, false));
    if (what == "rsa-check") return rsa_is_consistent(key) && bits(rsa_bits(key, true));
    if (what == "rsa-sign" || what == "pss-sign") return rsa_sign(key, hash, what == "pss-sign", length, data, out);
    if (what == "rsa-verify" || what == "pss-verify") return answer(rsa_verify(key, hash, what == "pss-verify", length, data, param));
    if (what == "oaep") return rsa_oaep_encrypt(key, hash, extra, data, out);
    return what == "unoaep" && rsa_oaep_decrypt(key, hash, extra, data, out);
}

// Worth a thread of its own: some milliseconds and more
bool CryptoWork::is_long() const {
    constexpr size_t kBytes = 1u << 20, kRounds = 4096;
    constexpr size_t kRsaKey = 1024; // with a private key of 2048 bits or so
    if (op == "rsa-generate" || (key.size() >= kRsaKey && (op == "rsa-check" || op == "rsa-sign" || op == "pss-sign" || op == "unoaep"))) return true;
    return data.size() + extra.size() >= kBytes || (op == "pbkdf2" && (length / 20.0 + 1) * number >= kRounds);
}

} // namespace brwsr
