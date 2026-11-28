// hmac.h — HMAC-SHA1 (RFC 2104).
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

#pragma once

#include <cstddef>
#include <cstdint>

#include "crypto/sha1.h"

namespace wr {

Sha1::Digest hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* msg, size_t msg_len);

}  // namespace wr
