// dtls/srtp_keys.h — DTLS-SRTP: the media keys out of the DTLS handshake (Step 21).
//
// DTLS gives both ends the same 48-byte master secret (ECDHE + the PRF,
// dtls/prf.h); nobody else has it. The video does NOT travel inside DTLS: a
// DTLS record per packet would cost header bytes and its record layer would
// have to know about media. Instead DTLS only HANDS OVER keys, and SRTP
// (Step 22) encrypts each RTP packet itself. RFC 5764 §4.2:
//
//   bytes = PRF(master secret, "EXTRACTOR-dtls_srtp", client_random + server_random)
//
//   profile AES128_CM_HMAC_SHA1_80 (the one we offer): 2 x (16 + 14) = 60 bytes
//
//     0          16          32            46            60
//     | client key | server key | client salt | server salt |
//
// - client_random / server_random: 32 bytes each, sent in the clear in
//   ClientHello / ServerHello. They make the keys new for every handshake.
// - The label is the exporter label of RFC 5705, registered for DTLS-SRTP.
//   No context value (RFC 5764 §4.2), so the seed is just the two randoms.
//
// ONE KEY PER DIRECTION, BOTH ENDS HOLD ALL FOUR. "client" and "server" are the
// DTLS roles (a=setup), not who sends the video:
//
//     DTLS client sends   -> encrypts with client key + salt -> DTLS server decrypts with the same
//     DTLS server sends   -> encrypts with server key + salt -> DTLS client decrypts with the same
//
// Two directions with two keys: the same key with the same packet counter
// would encrypt two different packets with the same key stream.
//
// These are SRTP MASTER keys. SRTP derives the keys it encrypts with from them
// (its own KDF, RFC 3711 §4.3) — Step 22.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "core/bytes.h"

namespace wr::dtls {

// An SRTP protection profile from use_srtp, and the key sizes it needs.
struct SrtpProfile {
  uint16_t id;       // as on the wire in use_srtp, e.g. 0x0001
  const char* name;  // "SRTP_AES128_CM_HMAC_SHA1_80"
  size_t key_len;    // master key, bytes
  size_t salt_len;   // master salt, bytes
};

// The profiles we know the sizes of (RFC 5764 §4.1.2, RFC 7714 §14.2); nullptr
// for others. We offer only 0x0001, the one every WebRTC stack must have.
const SrtpProfile* find_srtp_profile(uint16_t id);

struct SrtpKeys {
  struct Direction {
    Bytes key;   // SRTP master key
    Bytes salt;  // SRTP master salt
  };
  uint16_t profile = 0;  // 0 = no keys
  Direction client;      // packets from the DTLS client to the DTLS server
  Direction server;      // packets from the DTLS server to the DTLS client

  bool empty() const { return profile == 0; }
  void wipe();  // overwrite with zeros and forget

  // For logs: the first 4 bytes of SHA-256 over all four values, in hex. Two
  // ends that print the same check value hold the same keys; 4 bytes of a hash
  // tell nothing about the keys themselves. "" when empty.
  std::string check_value() const;
};

// RFC 5764 §4.2: derive and split. master: the 48-byte master secret; the
// randoms as sent in ClientHello and ServerHello. False (and why) for an
// unknown profile, or if the crypto library is not available.
bool export_srtp_keys(uint16_t profile, const uint8_t* master, size_t master_len, const uint8_t client_random[32],
                      const uint8_t server_random[32], SrtpKeys& out, std::string* error = nullptr);

}  // namespace wr::dtls
