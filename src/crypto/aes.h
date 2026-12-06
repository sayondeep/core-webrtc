// aes.h — the AES-128 block cipher, from Mbed TLS (Step 22).
//
// AES turns 16 bytes into 16 other bytes under a 16-byte key, and back. That
// is ALL it does: one block. Everything around it — how a 1200-byte packet is
// encrypted with a 16-byte block function — is a "mode", and the mode is where
// protocols differ:
//
//   SRTP    AES-CM (counter mode, RFC 3711 §4.1.1) — written by hand in
//           srtp/session_keys.cpp on top of this class
//   DTLS    AES-GCM (counter mode + a polynomial MAC) — inside Mbed TLS
//   CMAF    AES-CTR / AES-CBC for encrypted segments ('cenc' / 'cbcs')
//
// Writing AES itself by hand would teach S-boxes and key schedules, not
// WebRTC, and a hand-written AES is slow and leaks timing. It comes from the
// library, which on the ESP32-P4 runs it on the chip's AES hardware.
//
// The key goes INTO the library (psa_import_key) and is used by its id; our
// copy can be wiped right after. ECB ("electronic code book") = each 16-byte
// block encrypted on its own: exactly the raw block function, many blocks per
// call. Never use ECB on data directly — equal blocks give equal output —
// only as the building block of a mode.
//
// Step 36 — COUNTER MODE FROM THE LIBRARY TOO (Aes128Ctr below). Counter mode
// is: keystream block i = AES(counter + i), XORed onto the data. Step 22
// built it by hand on encrypt_blocks(), 16 blocks per call. Measured on the
// P4, every call into the library costs ~23 us whatever it does (finding the
// key, setting up the hardware), so a 1200-byte packet paid for 5 calls:
// 236 us. The library's own CTR does the whole payload in one go: 90-107 us,
// the same bytes. The hand-built one stays in the tests, as the reference.

#pragma once

#include <cstddef>
#include <cstdint>

namespace wr {

class Aes128 {
 public:
  static constexpr size_t kKeySize = 16;
  static constexpr size_t kBlockSize = 16;

  Aes128() = default;
  ~Aes128() { clear(); }
  Aes128(const Aes128&) = delete;
  Aes128& operator=(const Aes128&) = delete;
  Aes128(Aes128&& o) noexcept : id_(o.id_) { o.id_ = 0; }
  Aes128& operator=(Aes128&& o) noexcept;

  // Load a key (replacing any earlier one). False if the crypto library is
  // not available or refuses the key.
  bool set_key(const uint8_t key[kKeySize]);
  bool has_key() const { return id_ != 0; }
  // The library destroys its copy of the key (and wipes it).
  void clear();

  // Encrypt len bytes = len / 16 independent blocks (len must be a multiple
  // of 16). in and out must not overlap unless they are the same buffer.
  bool encrypt_blocks(const uint8_t* in, uint8_t* out, size_t len) const;

 private:
  friend class Aes128Ctr;
  uint32_t id_ = 0;  // psa_key_id_t; 0 = no key
};

// One counter-mode keystream: starts at `counter` (a 128-bit big-endian
// number, + 1 per block) and continues across update() calls, so data may
// come in pieces of any length. One object per packet; it holds no key, only
// the library's cipher state (on the stack: no allocation per packet).
class Aes128Ctr {
 public:
  Aes128Ctr(const Aes128& key, const uint8_t counter[Aes128::kBlockSize]);
  ~Aes128Ctr();
  Aes128Ctr(const Aes128Ctr&) = delete;
  Aes128Ctr& operator=(const Aes128Ctr&) = delete;

  bool ok() const { return ok_; }
  // out = in XOR the next len keystream bytes (in == out is fine).
  bool update(const uint8_t* in, uint8_t* out, size_t len);

 private:
  // The library's psa_cipher_operation_t, kept out of this header (aes.cpp
  // checks that it fits).
  alignas(8) unsigned char op_[512];
  bool ok_ = false;
};

}  // namespace wr
