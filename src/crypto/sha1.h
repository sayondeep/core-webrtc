// sha1.h — SHA-1 hash (RFC 3174 / FIPS 180-4).
//
// Where WebRTC uses SHA-1:
//   - STUN MESSAGE-INTEGRITY  = HMAC-SHA1  (RFC 8489 §14.5) -> every ICE check, TURN
//   - SRTP authentication tag = HMAC-SHA1  (RFC 3711 §4.2)  -> every media packet
//   - WebSocket handshake     = SHA1(key + GUID) (RFC 6455) -> signaling
//
// SHA-1 is broken for *collision resistance*, but HMAC-SHA1 is still secure as
// a message authentication code — which is why these protocols still use it.
//
// How it works, in one paragraph:
//   Pad the message to a multiple of 64 bytes (append 0x80, zeros, then the
//   message length in BITS as a 64-bit big-endian number). Mix each 64-byte
//   block into a 160-bit state (five 32-bit words) with 80 rounds of
//   rotate/add/xor. The final state is the 20-byte digest.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace wr {

class Sha1 {
 public:
  static constexpr size_t kDigestSize = 20;
  static constexpr size_t kBlockSize = 64;
  using Digest = std::array<uint8_t, kDigestSize>;

  Sha1();
  void update(const uint8_t* data, size_t len);  // feed data in any number of pieces
  Digest finish();                                // pad, process last block, return digest

  static Digest hash(const uint8_t* data, size_t len) {
    Sha1 s;
    s.update(data, len);
    return s.finish();
  }

 private:
  void process_block(const uint8_t* block);

  uint32_t h_[5];
  uint8_t buf_[kBlockSize];
  size_t buf_len_ = 0;
  uint64_t total_len_ = 0;  // bytes fed so far
};

}  // namespace wr
