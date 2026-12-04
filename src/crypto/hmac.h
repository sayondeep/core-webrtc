// hmac.h — HMAC-SHA1 and HMAC-SHA256 (RFC 2104).
//
// A plain hash proves nothing about WHO made a message: anyone can compute
// SHA1(msg). HMAC mixes a SECRET KEY into the hash, so only someone who knows
// the key can produce a valid tag:
//
//   HMAC(K, m) = SHA1( (K' ^ opad) || SHA1( (K' ^ ipad) || m ) )
//
//   K'   = key zero-padded to the 64-byte block size
//          (a key longer than 64 bytes is hashed first)
//   ipad = 0x36 repeated, opad = 0x5c repeated
//
// Why hash twice? A single SHA1(K || m) is vulnerable to "length extension":
// knowing SHA1(K || m) lets an attacker compute SHA1(K || m || extra) without
// knowing K. The outer hash blocks that.
//
// In WebRTC:
//   ICE  : key = peer's ice-pwd from the SDP      -> "this check is from my peer"
//   TURN : key = MD5(username:realm:password)     -> "this client may use the relay"
//   SRTP : key = derived per session, tag truncated to 10 bytes -> per media packet
//
// HMAC-SHA256 is the same recipe with SHA-256 inside (block 64 bytes, tag 32):
//   DTLS : the TLS 1.2 PRF (dtls/prf.h) is a chain of HMAC-SHA256 -> the SRTP keys
//   TURN : MESSAGE-INTEGRITY-SHA256 (RFC 8489 §14.6), a later step

#pragma once

#include <cstddef>
#include <cstdint>

#include "crypto/sha1.h"
#include "crypto/sha256.h"

namespace wr {

Sha1::Digest hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len);

// False only if the crypto library is not available (SHA-256 comes from it, see sha256.h).
bool hmac_sha256(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len, Sha256::Digest& out);

}  // namespace wr
