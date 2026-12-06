// srtp/session_keys.h — from the master key to the keys SRTP really uses (Step 22).
//
// DTLS hands over a master key (16 bytes) and a master salt (14 bytes) per
// direction (dtls/srtp_keys.h). SRTP never encrypts with them. It DERIVES six
// session values from them, three for RTP and three for RTCP (RFC 3711 §4.3):
//
//     label  what                      size   used for
//     0      SRTP  encryption key      16     AES-CM over the RTP payload
//     1      SRTP  authentication key  20     HMAC-SHA1 tag of each RTP packet
//     2      SRTP  salt                14     part of every packet's counter
//     3      SRTCP encryption key      16     the same three for RTCP
//     4      SRTCP authentication key  20
//     5      SRTCP salt                14
//
// THE KEY DERIVATION FUNCTION (KDF), RFC 3711 §4.3.1, with key_derivation_rate 0
// (WebRTC never re-derives; a new DTLS handshake makes new master keys):
//
//     x   = master salt XOR (label in byte 7)        14 bytes
//     IV  = x * 2^16  (= x followed by 00 00)         16 bytes
//     key = the first N bytes of AES-CM(master key, IV)
//
// So the KDF is AES counter mode encrypting nothing: its keystream IS the key.
// Different labels give different IVs, so the six values are unrelated, and
// one leaked session key tells nothing about the master key or the others.
//
// AES COUNTER MODE (AES-CM, "segmented integer counter", RFC 3711 §4.1.1):
//
//     keystream = AES(k, IV) || AES(k, IV + 1) || AES(k, IV + 2) || ...
//     output    = input XOR keystream
//
// The block cipher only ever ENCRYPTS counters; the data never goes through
// AES. Consequences:
//   - decrypting is the same operation as encrypting (XOR twice = nothing)
//   - no padding: the output is as long as the input, byte for byte
//   - ONE IV MUST NEVER BE USED TWICE WITH ONE KEY. Same keystream on two
//     packets: c1 XOR c2 = p1 XOR p2, and the keystream cancels out. SRTP
//     makes the IV from the packet index (srtp/srtp.h), which never repeats.
//   - the IV's low 16 bits are always zero (everything is "* 2^16"): that is
//     the room for the block counter, 65536 blocks = 1 MiB per packet.

#pragma once

#include <cstddef>
#include <cstdint>

#include "crypto/aes.h"
#include "crypto/sha1.h"

namespace wr::srtp {

constexpr size_t kMasterKeyLen = 16;   // AES-128
constexpr size_t kMasterSaltLen = 14;  // 112 bits
constexpr size_t kSessionKeyLen = 16;
constexpr size_t kSessionSaltLen = 14;
constexpr size_t kAuthKeyLen = 20;     // HMAC-SHA1 key (RFC 3711 §8.2: 160 bits)
constexpr size_t kAuthTagLen = 10;     // HMAC-SHA1 cut to 80 bits: the "_80" of the profile name

enum Label : uint8_t {
  kSrtpEncryption = 0,
  kSrtpAuth = 1,
  kSrtpSalt = 2,
  kSrtcpEncryption = 3,
  kSrtcpAuth = 4,
  kSrtcpSalt = 5,
};

// AES-CM: XOR len bytes of data with the keystream that starts at iv (16
// bytes, its last two bytes zero). In place is fine (data_out == data_in).
// False if the cipher has no key, or len is over 65536 blocks.
bool aes_cm_xor(const Aes128& cipher, const uint8_t iv[16], const uint8_t* data_in, uint8_t* data_out, size_t len);

// Step 30b — the same keystream, used in pieces. An RTP payload is often not
// one block of memory: a FU-A is 2 header bytes the packetiser made + a slice
// of the frame; a STAP-A is sizes and NAL units in turn. Each piece is XORed
// with the next bytes of ONE keystream, from wherever it lies, straight into
// the packet buffer: encrypting while copying, one pass over the bytes.
//   AesCmStream ks(cipher, iv);
//   ks.xor_into(fu_header, out, 2);  ks.xor_into(frame + off, out + 2, n);
// gives exactly what aes_cm_xor would give for the joined bytes.
//
// Step 36: the keystream itself now comes from the library's counter mode
// (crypto/aes.h, Aes128Ctr): one cipher operation per packet instead of one
// library call per 16 blocks — 236 us -> ~100 us per 1200 bytes on the P4,
// identical bytes. SRTP's AES-CM IS standard counter mode: the IV's last 16
// bits are zero and a packet is far below 65536 blocks, so "IV + block
// number" never carries past them. aes_cm_xor_by_hand() below is Step 22's
// own construction, kept as the reference the tests compare against.
class AesCmStream {
 public:
  AesCmStream(const Aes128& cipher, const uint8_t iv[16]) : ctr_(cipher, iv) {}
  AesCmStream(const AesCmStream&) = delete;
  AesCmStream& operator=(const AesCmStream&) = delete;
  // XOR the next len bytes of keystream into in -> out (in == out is fine).
  // False if the cipher has no key, the 65536-block limit is passed, or AES fails.
  bool xor_into(const uint8_t* in, uint8_t* out, size_t len);

 private:
  static constexpr size_t kMaxBytes = 65536 * 16;  // the 16 zero bits at the end of the IV
  Aes128Ctr ctr_;
  size_t bytes_ = 0;
};

// Step 22's AES-CM, built by hand on the raw block function: counters IV,
// IV + 1, ... encrypted 16 blocks per library call, XORed onto the data.
// Slower (see above); the tests check the library's counter mode against it.
bool aes_cm_xor_by_hand(const Aes128& cipher, const uint8_t iv[16], const uint8_t* data_in, uint8_t* data_out, size_t len);

// The KDF above: out_len bytes of the session value with this label.
bool derive(const uint8_t master_key[kMasterKeyLen], const uint8_t master_salt[kMasterSaltLen], uint8_t label,
            uint8_t* out, size_t out_len);

// HMAC-SHA1 with a fixed key, prepared once (RFC 2104 §4, "implementation note").
// HMAC hashes (key XOR ipad) and (key XOR opad) — one 64-byte block each —
// in front of every message. With the key fixed for the whole session, those
// two blocks give the same SHA-1 state every time: hash them ONCE, keep the
// two states, and start each packet's HMAC from copies. Saves two of the four
// SHA-1 blocks of a small packet.
class HmacSha1 {
 public:
  HmacSha1();
  ~HmacSha1();
  HmacSha1(const HmacSha1&) = delete;
  HmacSha1& operator=(const HmacSha1&) = delete;

  void set_key(const uint8_t* key, size_t len);
  void wipe();  // the two states are as secret as the key: they make valid tags
  bool has_key() const { return keyed_; }

  // HMAC over a || b (b may be empty): the packet, then the 4-byte ROC that
  // SRTP authenticates but never sends.
  Sha1::Digest mac(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) const;
  // The same with our own SHA-1 (Step 22's), whatever the library offers:
  // the reference for the tests, and the fallback inside mac().
  Sha1::Digest mac_by_hand(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) const;
  bool uses_library_sha1() const { return lib_ != nullptr; }

 private:
  Sha1 inner_, outer_;  // after (key ^ ipad) and (key ^ opad): our SHA-1
  // Step 36: the same two prepared states inside the LIBRARY's SHA-1, which
  // on the P4 runs on the chip's SHA hardware: 1280 bytes in 33 us against
  // 227 us for ours. Each packet's HMAC starts from clones of them. Null if
  // the library has no SHA-1: mac() then uses ours.
  struct LibraryStates;
  LibraryStates* lib_ = nullptr;
  bool keyed_ = false;
};

// One direction's six session values, ready to use: the two ciphers with their
// keys loaded, the two HMACs prepared, and the two salts.
struct SessionKeys {
  Aes128 rtp_cipher, rtcp_cipher;
  HmacSha1 rtp_auth, rtcp_auth;
  uint8_t rtp_salt[kSessionSaltLen] = {};
  uint8_t rtcp_salt[kSessionSaltLen] = {};

  SessionKeys() = default;
  ~SessionKeys() { wipe(); }
  SessionKeys(const SessionKeys&) = delete;
  SessionKeys& operator=(const SessionKeys&) = delete;

  // Run the KDF six times. The raw session keys exist only for a moment on
  // the stack and are wiped once loaded. False if the crypto library fails.
  bool derive_from(const uint8_t master_key[kMasterKeyLen], const uint8_t master_salt[kMasterSaltLen]);
  bool ready() const { return rtp_cipher.has_key(); }
  void wipe();
};

// Overwrite memory with zeros in a way the compiler may not remove (a plain
// memset before free or return is "dead" to the optimiser).
void secure_wipe(void* p, size_t n);

}  // namespace wr::srtp
