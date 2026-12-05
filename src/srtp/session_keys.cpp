#include "srtp/session_keys.h"

#include <cstring>

namespace wr::srtp {

void secure_wipe(void* p, size_t n) {
  volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
  for (size_t i = 0; i < n; i++) v[i] = 0;
}

// ---------------------------------------------------------------- AES-CM

// Step 22 made the keystream in chunks for one buffer; Step 30b keeps the
// chunk between calls, so a payload can arrive in pieces.
AesCmStream::AesCmStream(const Aes128& cipher, const uint8_t iv[16]) : cipher_(cipher) {
  std::memcpy(counter_, iv, 16);  // the counter: IV, IV + 1, IV + 2 ... as a 128-bit big-endian number
  if (!cipher_.has_key()) ok_ = false;
}

AesCmStream::~AesCmStream() { secure_wipe(stream_, sizeof stream_); }  // keystream = plaintext XOR ciphertext

bool AesCmStream::refill() {
  // A few blocks per library call: one call per block would spend more time
  // in the call than in AES. 16 blocks = 256 bytes of counters + 256 of
  // keystream on the stack (task stacks on the ESP32 are a few kB).
  constexpr size_t kMaxBlocks = 65536;  // the 16 zero bits at the end of the IV
  if (blocks_made_ + kChunkBlocks > kMaxBlocks) return ok_ = false;
  uint8_t counters[kChunkBlocks * 16];
  for (size_t b = 0; b < kChunkBlocks; b++) {
    std::memcpy(counters + 16 * b, counter_, 16);
    for (int i = 15; i >= 0 && ++counter_[i] == 0; i--) {
    }  // + 1, carrying into the next byte up
  }
  if (!cipher_.encrypt_blocks(counters, stream_, sizeof stream_)) return ok_ = false;
  blocks_made_ += kChunkBlocks;
  used_ = 0;
  return true;
}

bool AesCmStream::xor_into(const uint8_t* in, uint8_t* out, size_t len) {
  while (ok_ && len > 0) {
    if (used_ == sizeof stream_ && !refill()) break;
    size_t n = sizeof stream_ - used_;
    if (n > len) n = len;
    for (size_t i = 0; i < n; i++) out[i] = uint8_t(in[i] ^ stream_[used_ + i]);
    used_ += n;  // what is left of the chunk serves the next piece
    in += n;
    out += n;
    len -= n;
  }
  return ok_;
}

bool aes_cm_xor(const Aes128& cipher, const uint8_t iv[16], const uint8_t* data_in, uint8_t* data_out, size_t len) {
  constexpr size_t kMaxBlocks = 65536;
  if (!cipher.has_key() || len > kMaxBlocks * Aes128::kBlockSize) return false;
  AesCmStream ks(cipher, iv);
  return ks.xor_into(data_in, data_out, len);
}

// ---------------------------------------------------------------- KDF (RFC 3711 §4.3.1)

bool derive(const uint8_t master_key[kMasterKeyLen], const uint8_t master_salt[kMasterSaltLen], uint8_t label,
            uint8_t* out, size_t out_len) {
  // key_id = label || (index DIV key_derivation_rate). With rate 0 the second
  // part is 48 zero bits, so key_id is the label followed by six zero bytes:
  // 7 bytes, lined up with the RIGHT end of the 14-byte salt. The label
  // therefore lands on salt byte 14 - 7 = 7.
  uint8_t iv[16] = {};
  std::memcpy(iv, master_salt, kMasterSaltLen);
  iv[7] ^= label;
  // iv[14], iv[15] stay 0: "x * 2^16"

  Aes128 cipher;
  if (!cipher.set_key(master_key)) return false;
  std::memset(out, 0, out_len);
  bool ok = aes_cm_xor(cipher, iv, out, out, out_len);  // keystream XOR zeros = keystream
  if (!ok) secure_wipe(out, out_len);
  return ok;
}

// ---------------------------------------------------------------- HMAC-SHA1, prepared

void HmacSha1::set_key(const uint8_t* key, size_t len) {
  // RFC 2104: K' = the key zero-padded to 64 bytes (a longer key is hashed
  // first; SRTP's are 20 bytes, but stay general).
  uint8_t k0[Sha1::kBlockSize] = {};
  if (len > Sha1::kBlockSize) {
    Sha1::Digest kh = Sha1::hash(key, len);
    std::memcpy(k0, kh.data(), kh.size());
    secure_wipe(kh.data(), kh.size());
  } else if (len > 0) {
    std::memcpy(k0, key, len);
  }
  uint8_t pad[Sha1::kBlockSize];
  inner_ = Sha1();
  for (size_t i = 0; i < sizeof pad; i++) pad[i] = k0[i] ^ 0x36;
  inner_.update(pad, sizeof pad);  // exactly one block: the state is ready to go on
  outer_ = Sha1();
  for (size_t i = 0; i < sizeof pad; i++) pad[i] = k0[i] ^ 0x5c;
  outer_.update(pad, sizeof pad);
  secure_wipe(k0, sizeof k0);
  secure_wipe(pad, sizeof pad);
  keyed_ = true;
}

void HmacSha1::wipe() {
  // Sha1 is plain data (arrays and integers), so overwriting its bytes is safe.
  secure_wipe(&inner_, sizeof inner_);
  secure_wipe(&outer_, sizeof outer_);
  keyed_ = false;
}

Sha1::Digest HmacSha1::mac(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) const {
  Sha1 in = inner_;  // a copy: the prepared state stays as it is for the next packet
  in.update(a, a_len);
  if (b_len > 0) in.update(b, b_len);
  Sha1::Digest inner_hash = in.finish();
  Sha1 out = outer_;
  out.update(inner_hash.data(), inner_hash.size());
  Sha1::Digest tag = out.finish();
  secure_wipe(&in, sizeof in);  // the copies held the keyed state too
  secure_wipe(&out, sizeof out);
  return tag;
}

// ---------------------------------------------------------------- the six values

bool SessionKeys::derive_from(const uint8_t master_key[kMasterKeyLen], const uint8_t master_salt[kMasterSaltLen]) {
  wipe();
  uint8_t enc[kSessionKeyLen], auth[kAuthKeyLen];
  bool ok = derive(master_key, master_salt, kSrtpEncryption, enc, sizeof enc) && rtp_cipher.set_key(enc) &&
            derive(master_key, master_salt, kSrtpAuth, auth, sizeof auth) &&
            derive(master_key, master_salt, kSrtpSalt, rtp_salt, sizeof rtp_salt);
  if (ok) rtp_auth.set_key(auth, sizeof auth);
  ok = ok && derive(master_key, master_salt, kSrtcpEncryption, enc, sizeof enc) && rtcp_cipher.set_key(enc) &&
       derive(master_key, master_salt, kSrtcpAuth, auth, sizeof auth) &&
       derive(master_key, master_salt, kSrtcpSalt, rtcp_salt, sizeof rtcp_salt);
  if (ok) rtcp_auth.set_key(auth, sizeof auth);
  secure_wipe(enc, sizeof enc);  // now inside the library (ciphers) or folded into SHA-1 states (auth)
  secure_wipe(auth, sizeof auth);
  if (!ok) wipe();
  return ok;
}

void SessionKeys::wipe() {
  rtp_cipher.clear();
  rtcp_cipher.clear();
  rtp_auth.wipe();
  rtcp_auth.wipe();
  secure_wipe(rtp_salt, sizeof rtp_salt);
  secure_wipe(rtcp_salt, sizeof rtcp_salt);
}

}  // namespace wr::srtp
