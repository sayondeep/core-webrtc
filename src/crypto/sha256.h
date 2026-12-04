// sha256.h — SHA-256 (FIPS 180-4), from Mbed TLS.
//
// Where WebRTC uses SHA-256:
//   - a=fingerprint:sha-256 ...   the hash of the DTLS certificate in the SDP
//                                 (RFC 8122) — Step 19
//   - inside the DTLS handshake   signatures and key derivation — Step 20
//   - HMAC-SHA256 (hmac.h)        the TLS PRF that makes the SRTP keys — Step 21
//
// SHA-1 was written by hand in Step 7 (sha1.h). SHA-256 is the same
// construction with more state (eight 32-bit words, 64 rounds, a 32-byte
// digest), so writing it again would teach nothing new. It comes from the
// library, which on the ESP32 can use the chip's SHA hardware.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace wr {

struct Sha256 {
  static constexpr size_t kDigestSize = 32;
  static constexpr size_t kBlockSize = 64;  // what HMAC pads its key to (Step 21)
  using Digest = std::array<uint8_t, kDigestSize>;

  // False only if the crypto library is not available (see psa_init.h).
  static bool hash(const uint8_t* data, size_t len, Digest& out);
};

}  // namespace wr
