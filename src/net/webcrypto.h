// W3C Web Cryptography API primitives built on krnl/include/crypto (zero external deps)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace brwsr {

// OS randomness for callers that can abort a request if the provider fails.
bool try_webcrypto_random(uint8_t* dst, size_t len);

// Web Crypto cannot return partial or predictable bytes on failure.
void webcrypto_random(uint8_t* dst, size_t len);

// RFC 4122 v4 UUID string (xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx)
std::string webcrypto_random_uuid();

// SHA-1, SHA-256, SHA-384, SHA-512
bool webcrypto_digest(std::string_view hash_alg, const uint8_t* data, size_t len,
                      std::vector<uint8_t>& out);

// HMAC-SHA-1 / SHA-256 / SHA-384 / SHA-512
bool webcrypto_hmac_sign(std::string_view hash_alg,
                         const uint8_t* key, size_t key_len,
                         const uint8_t* data, size_t len,
                         std::vector<uint8_t>& out_sig);

bool webcrypto_hmac_verify(std::string_view hash_alg,
                           const uint8_t* key, size_t key_len,
                           const uint8_t* sig, size_t sig_len,
                           const uint8_t* data, size_t len);

// AES keys have 16, 24 or 32 bytes. GCM gives the ciphertext and behind it the tag of `tag_len` bytes.
bool webcrypto_aes_gcm_encrypt(const uint8_t* key, size_t key_len,
                               const uint8_t* iv, size_t iv_len,
                               const uint8_t* aad, size_t aad_len,
                               const uint8_t* plain, size_t plain_len,
                               std::vector<uint8_t>& out_ct_and_tag, size_t tag_len = 16);

bool webcrypto_aes_gcm_decrypt(const uint8_t* key, size_t key_len,
                               const uint8_t* iv, size_t iv_len,
                               const uint8_t* aad, size_t aad_len,
                               const uint8_t* ct_and_tag, size_t ct_and_tag_len,
                               std::vector<uint8_t>& out_plain, size_t tag_len = 16);

// NIST SP 800-38A; the same in both directions. The last `counter_bits` bits count.
bool webcrypto_aes_ctr_crypt(const uint8_t* key, size_t key_len,
                             const uint8_t* counter16, size_t counter_bits,
                             const uint8_t* in, size_t len,
                             std::vector<uint8_t>& out);

// CBC with the padding of PKCS #7
bool webcrypto_aes_cbc_encrypt(const uint8_t* key, size_t key_len, const uint8_t iv[16],
                               const uint8_t* plain, size_t len, std::vector<uint8_t>& out);
bool webcrypto_aes_cbc_decrypt(const uint8_t* key, size_t key_len, const uint8_t iv[16],
                               const uint8_t* in, size_t len, std::vector<uint8_t>& out);

// AES-KW (RFC 3394)
bool webcrypto_aes_wrap(const uint8_t* key, size_t key_len, const uint8_t* in, size_t len, std::vector<uint8_t>& out);
bool webcrypto_aes_unwrap(const uint8_t* key, size_t key_len, const uint8_t* in, size_t len, std::vector<uint8_t>& out);

bool webcrypto_hkdf(std::string_view hash_alg,
                    const uint8_t* key, size_t key_len,
                    const uint8_t* salt, size_t salt_len,
                    const uint8_t* info, size_t info_len,
                    size_t out_len, std::vector<uint8_t>& out);

bool webcrypto_pbkdf2(std::string_view hash_alg,
                      const uint8_t* pass, size_t pass_len,
                      const uint8_t* salt, size_t salt_len,
                      uint32_t iterations, size_t out_len,
                      std::vector<uint8_t>& out);

// One operation of crypto.subtle, with copies of all it needs so that any thread can do it
struct CryptoWork {
    std::string op, hash;
    uint32_t number = 0;                    // bits of the tag or the counter, or rounds
    size_t length = 0;                      // of a derived key, in bytes
    std::vector<uint8_t> key, param, extra; // `param`: iv, counter, salt or signature; `extra`: additional data or info
    std::vector<uint8_t> data, out;
    bool ok = false;

    ~CryptoWork();
    bool run();
    bool is_long() const;

private:
    bool run_public_key();
};

} // namespace brwsr
