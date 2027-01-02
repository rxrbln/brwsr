// Public-key cryptography for the Web Cryptography API: ECDSA and ECDH, Ed25519, RSA
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Numbers are big-endian. What depends on a private key takes neither branches nor table places from it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace brwsr {

using Bytes = std::vector<uint8_t>;

// `curve` is P-256, P-384 or P-521. Private keys and coordinates have ec_size() bytes, public keys are 04 X Y
size_t ec_size(std::string_view curve); // 0 for others
bool ec_public(std::string_view curve, const Bytes& secret, Bytes& out); // false: no private key
bool ec_is_point(std::string_view curve, const Bytes& point);
// 02 X or 03 X becomes 04 X Y
bool ec_expand(std::string_view curve, const Bytes& point, Bytes& out);
void ec_generate(std::string_view curve, Bytes& secret);
bool ec_shared(std::string_view curve, const Bytes& secret, const Bytes& point, Bytes& out);
bool ecdsa_sign(std::string_view curve, const Bytes& secret, const Bytes& digest, Bytes& out); // r s
bool ecdsa_verify(std::string_view curve, const Bytes& point, const Bytes& digest, const Bytes& signature);

// RFC 8032, without the cofactor; points of a small order are refused
bool ed25519_public(const Bytes& secret, Bytes& out);
bool ed25519_sign(const Bytes& secret, const Bytes& message, Bytes& out);
bool ed25519_verify(const Bytes& point, const Bytes& message, const Bytes& signature);
bool x25519_public(const Bytes& secret, Bytes& out);
bool x25519_shared(const Bytes& secret, const Bytes& point, Bytes& out); // false also if the secret is 0

// Keys are RSAPublicKey and RSAPrivateKey of RFC 8017 in DER. `hash` is a name as in Web Crypto
size_t rsa_bits(const Bytes& key, bool is_private); // 0: no such key
bool rsa_is_consistent(const Bytes& private_key); // all its numbers belong together
bool rsa_generate(size_t bits, uint32_t exponent, Bytes& out_private); // 3 or 65537
bool rsa_sign(const Bytes& key, std::string_view hash, bool pss, size_t salt_length, const Bytes& message, Bytes& out);
bool rsa_verify(const Bytes& key, std::string_view hash, bool pss, size_t salt_length, const Bytes& message, const Bytes& signature);
bool rsa_oaep_encrypt(const Bytes& key, std::string_view hash, const Bytes& label, const Bytes& message, Bytes& out);
bool rsa_oaep_decrypt(const Bytes& key, std::string_view hash, const Bytes& label, const Bytes& data, Bytes& out);

} // namespace brwsr
