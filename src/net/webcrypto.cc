// W3C Web Cryptography API primitives built on krnl/include/crypto (zero external deps)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "net/webcrypto.h"

#include "abi/endian.h"
#include "core/str.h"
#include "crypto/aes.h"
#include "crypto/gcm.h"
#include "crypto/hmac.h"
#include "crypto/sha1.h"
#include "crypto/sha256.h"
#include "crypto/sha512.h"
#include "crypto/wipe.h"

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

// FIPS 180-4 SHA-384 shares SHA-512's compression function with distinct IV and 48-byte output.
struct Sha384Core {
    static constexpr uint64_t kIv[8] = {
        0xcbbb9d5dc1059ed8u, 0x629a292a367cd507u, 0x9159015a3070dd17u, 0x152fecd8f70e5939u,
        0x67332667ffc00b31u, 0x8eb44a8768581511u, 0xdb0c2e0d64f98fa7u, 0x47b5481dbefa4fa4u,
    };
    static constexpr bool kBigEndian = true;
    static void block(uint64_t h[8], const uint8_t* p) { crypto::Sha512Core::block(h, p); }
};
using Sha384Full = crypto::BlockHash<Sha384Core>;

struct Sha384 {
    static constexpr size_t kHash  = 48;
    static constexpr size_t kBlock = 128;
    Sha384Full inner_;
    Sha384& update(const void* data, size_t len) { inner_.update(data, len); return *this; }
    void final(uint8_t out[48]) {
        uint8_t tmp[64];
        inner_.final(tmp);
        std::memcpy(out, tmp, 48);
        crypto::wipe(tmp, sizeof(tmp));
    }
};

std::string norm_hash(std::string_view alg) {
    std::string s = ascii_lower(alg);
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '-' && c != '_' && c != ' ') out.push_back(c);
    }
    return out;
}

void inc_ctr_bits(uint8_t ctr[16], size_t bits) {
    if (bits == 0) return;
    if (bits > 128) bits = 128;
    size_t full_bytes = bits / 8;
    size_t rem_bits = bits % 8;
    uint16_t carry = 1;
    for (size_t i = 0; i < full_bytes && carry; ++i) {
        size_t idx = 15 - i;
        uint16_t sum = static_cast<uint16_t>(ctr[idx]) + carry;
        ctr[idx] = static_cast<uint8_t>(sum & 0xFFu);
        carry = sum >> 8;
    }
    if (carry && rem_bits > 0 && full_bytes < 16) {
        size_t idx = 15 - full_bytes;
        uint8_t mask = static_cast<uint8_t>((1u << rem_bits) - 1u);
        uint8_t low = static_cast<uint8_t>((ctr[idx] + 1u) & mask);
        ctr[idx] = static_cast<uint8_t>((ctr[idx] & ~mask) | low);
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

bool webcrypto_digest(std::string_view hash_alg, const uint8_t* data, size_t len,
                      std::vector<uint8_t>& out) {
    const std::string a = norm_hash(hash_alg);
    const uint8_t empty = 0;
    const void* ptr = (len > 0 && data) ? static_cast<const void*>(data) : static_cast<const void*>(&empty);
    if (a == "sha1") {
        out.resize(crypto::Sha1::kHash);
        crypto::Sha1().update(ptr, len).final(out.data());
        return true;
    }
    if (a == "sha256") {
        out.resize(crypto::Sha256::kHash);
        crypto::Sha256().update(ptr, len).final(out.data());
        return true;
    }
    if (a == "sha384") {
        out.resize(Sha384::kHash);
        Sha384().update(ptr, len).final(out.data());
        return true;
    }
    if (a == "sha512") {
        out.resize(crypto::Sha512::kHash);
        crypto::Sha512().update(ptr, len).final(out.data());
        return true;
    }
    return false;
}

bool webcrypto_hmac_sign(std::string_view hash_alg,
                         const uint8_t* key, size_t key_len,
                         const uint8_t* data, size_t len,
                         std::vector<uint8_t>& out_sig) {
    const std::string a = norm_hash(hash_alg);
    const uint8_t empty = 0;
    const void* kp = (key_len > 0 && key) ? static_cast<const void*>(key) : static_cast<const void*>(&empty);
    const void* dp = (len > 0 && data) ? static_cast<const void*>(data) : static_cast<const void*>(&empty);
    if (a == "sha1") {
        out_sig.resize(crypto::Sha1::kHash);
        crypto::hmac<crypto::Sha1>(out_sig.data(), kp, key_len, dp, len);
        return true;
    }
    if (a == "sha256") {
        out_sig.resize(crypto::Sha256::kHash);
        crypto::hmac<crypto::Sha256>(out_sig.data(), kp, key_len, dp, len);
        return true;
    }
    if (a == "sha384") {
        out_sig.resize(Sha384::kHash);
        crypto::hmac<Sha384>(out_sig.data(), kp, key_len, dp, len);
        return true;
    }
    if (a == "sha512") {
        out_sig.resize(crypto::Sha512::kHash);
        crypto::hmac<crypto::Sha512>(out_sig.data(), kp, key_len, dp, len);
        return true;
    }
    return false;
}

bool webcrypto_hmac_verify(std::string_view hash_alg,
                           const uint8_t* key, size_t key_len,
                           const uint8_t* sig, size_t sig_len,
                           const uint8_t* data, size_t len) {
    std::vector<uint8_t> expected;
    if (!webcrypto_hmac_sign(hash_alg, key, key_len, data, len, expected)) return false;
    if (expected.size() != sig_len || !sig) return false;
    return crypto::equal(expected.data(), sig, sig_len);
}

bool webcrypto_aes_gcm_encrypt(const uint8_t* key, size_t key_len,
                               const uint8_t* iv, size_t iv_len,
                               const uint8_t* aad, size_t aad_len,
                               const uint8_t* plain, size_t plain_len,
                               std::vector<uint8_t>& out_ct_and_tag) {
    if (!key || (key_len != 16 && key_len != 32) || !iv || iv_len != 12) return false;
    crypto::AesGcm gcm(key, key_len);
    out_ct_and_tag.resize(plain_len + crypto::kGcmTag);
    uint8_t tag[crypto::kGcmTag]{};
    const uint8_t empty = 0;
    gcm.seal(out_ct_and_tag.data(), tag, iv,
             (aad && aad_len) ? aad : &empty, aad_len,
             (plain && plain_len) ? plain : &empty, plain_len);
    std::memcpy(out_ct_and_tag.data() + plain_len, tag, crypto::kGcmTag);
    crypto::wipe(tag, sizeof(tag));
    return true;
}

bool webcrypto_aes_gcm_decrypt(const uint8_t* key, size_t key_len,
                               const uint8_t* iv, size_t iv_len,
                               const uint8_t* aad, size_t aad_len,
                               const uint8_t* ct_and_tag, size_t ct_and_tag_len,
                               std::vector<uint8_t>& out_plain) {
    if (!key || (key_len != 16 && key_len != 32) || !iv || iv_len != 12) return false;
    if (!ct_and_tag || ct_and_tag_len < crypto::kGcmTag) return false;
    const size_t ct_len = ct_and_tag_len - crypto::kGcmTag;
    const uint8_t* tag = ct_and_tag + ct_len;
    crypto::AesGcm gcm(key, key_len);
    out_plain.resize(ct_len);
    const uint8_t empty = 0;
    bool ok = gcm.open(out_plain.empty() ? nullptr : out_plain.data(), tag, iv,
                       (aad && aad_len) ? aad : &empty, aad_len,
                       ct_len ? ct_and_tag : &empty, ct_len);
    if (!ok) out_plain.clear();
    return ok;
}

bool webcrypto_aes_ctr_crypt(const uint8_t* key, size_t key_len,
                             const uint8_t* counter16, size_t counter_bits,
                             const uint8_t* in, size_t len,
                             std::vector<uint8_t>& out) {
    if (!key || (key_len != 16 && key_len != 32) || !counter16) return false;
    if (counter_bits == 0 || counter_bits > 128) return false;
    if (len > 0 && !in) return false;
    crypto::Aes aes(key, key_len);
    uint8_t ctr[16];
    std::memcpy(ctr, counter16, 16);
    out.resize(len);
    uint8_t ks[16];
    size_t pos = 0;
    while (pos < len) {
        aes.encrypt(ctr, ks);
        inc_ctr_bits(ctr, counter_bits);
        size_t take = (len - pos < 16) ? (len - pos) : 16;
        for (size_t i = 0; i < take; ++i) out[pos + i] = in[pos + i] ^ ks[i];
        pos += take;
    }
    crypto::wipe(ks, sizeof(ks));
    crypto::wipe(ctr, sizeof(ctr));
    return true;
}

bool webcrypto_pbkdf2(std::string_view hash_alg,
                      const uint8_t* pass, size_t pass_len,
                      const uint8_t* salt, size_t salt_len,
                      uint32_t iterations, size_t out_len,
                      std::vector<uint8_t>& out) {
    if (iterations == 0 || out_len == 0 || out_len > 4096) return false;
    const std::string a = norm_hash(hash_alg);
    const uint8_t empty = 0;
    const void* pp = (pass_len && pass) ? static_cast<const void*>(pass) : static_cast<const void*>(&empty);
    const void* sp = (salt_len && salt) ? static_cast<const void*>(salt) : static_cast<const void*>(&empty);
    out.resize(out_len);
    if (a == "sha256") {
        crypto::pbkdf2<crypto::Sha256>(out.data(), out_len, pp, pass_len, sp, salt_len, iterations);
        return true;
    }
    if (a == "sha512") {
        crypto::pbkdf2<crypto::Sha512>(out.data(), out_len, pp, pass_len, sp, salt_len, iterations);
        return true;
    }
    if (a == "sha384") {
        crypto::pbkdf2<Sha384>(out.data(), out_len, pp, pass_len, sp, salt_len, iterations);
        return true;
    }
    if (a == "sha1") {
        crypto::pbkdf2<crypto::Sha1>(out.data(), out_len, pp, pass_len, sp, salt_len, iterations);
        return true;
    }
    out.clear();
    return false;
}

} // namespace brwsr
