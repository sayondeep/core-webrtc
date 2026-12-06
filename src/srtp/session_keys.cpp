#include "srtp/session_keys.h"

#include <cstring>

#include "crypto/psa_init.h"
#include "psa/crypto.h"

namespace wr::srtp {

void secure_wipe(void* p, size_t n) {
  volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
  for (size_t i = 0; i < n; i++) v[i] = 0;
}

// ---------------------------------------------------------------- AES-CM

bool AesCmStream::xor_into(const uint8_t* in, uint8_t* out, size_t len) {
  if (len > kMaxBytes - bytes_) return false;  // past block 65535 the counter would run into the IV's index bits
  bytes_ += len;
  return ctr_.update(in, out, len);
}

bool aes_cm_xor(const Aes128& cipher, const uint8_t iv[16], const uint8_t* data_in, uint8_t* data_out, size_t len) {
  if (!cipher.has_key()) return false;
  AesCmStream ks(cipher, iv);
  return ks.xor_into(data_in, data_out, len);
}

// Step 22's construction, by hand (the reference; see session_keys.h).
bool aes_cm_xor_by_hand(const Aes128& cipher, const uint8_t iv[16], const uint8_t* data_in, uint8_t* data_out, size_t len) {
  constexpr size_t kChunkBlocks = 16, kMaxBlocks = 65536;
  if (!cipher.has_key() || len > kMaxBlocks * Aes128::kBlockSize) return false;
  uint8_t counter[16], counters[kChunkBlocks * 16], stream[kChunkBlocks * 16];
  std::memcpy(counter, iv, 16);  // the counter: IV, IV + 1, IV + 2 ... as a 128-bit big-endian number
  bool ok = true;
  while (ok && len > 0) {
    for (size_t b = 0; b < kChunkBlocks; b++) {
      std::memcpy(counters + 16 * b, counter, 16);
      for (int i = 15; i >= 0 && ++counter[i] == 0; i--) {
      }  // + 1, carrying into the next byte up
    }
    ok = cipher.encrypt_blocks(counters, stream, sizeof stream);
    size_t n = len < sizeof stream ? len : sizeof stream;
    for (size_t i = 0; ok && i < n; i++) data_out[i] = uint8_t(data_in[i] ^ stream[i]);
    data_in += n, data_out += n, len -= n;
  }
  secure_wipe(stream, sizeof stream);  // keystream = plaintext XOR ciphertext
  return ok;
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

// The library's two prepared SHA-1 states (Step 36).
struct HmacSha1::LibraryStates {
  psa_hash_operation_t inner = PSA_HASH_OPERATION_INIT, outer = PSA_HASH_OPERATION_INIT;
};

HmacSha1::HmacSha1() = default;
HmacSha1::~HmacSha1() { wipe(); }

void HmacSha1::set_key(const uint8_t* key, size_t len) {
  wipe();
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
  uint8_t ipad[Sha1::kBlockSize], opad[Sha1::kBlockSize];
  for (size_t i = 0; i < sizeof ipad; i++) ipad[i] = k0[i] ^ 0x36, opad[i] = k0[i] ^ 0x5c;
  inner_ = Sha1();
  inner_.update(ipad, sizeof ipad);  // exactly one block: the state is ready to go on
  outer_ = Sha1();
  outer_.update(opad, sizeof opad);
  // The same two states in the library's SHA-1, if it has one.
  if (crypto_init()) {
    LibraryStates* lib = new LibraryStates;
    bool ok = psa_hash_setup(&lib->inner, PSA_ALG_SHA_1) == PSA_SUCCESS &&
              psa_hash_update(&lib->inner, ipad, sizeof ipad) == PSA_SUCCESS &&
              psa_hash_setup(&lib->outer, PSA_ALG_SHA_1) == PSA_SUCCESS &&
              psa_hash_update(&lib->outer, opad, sizeof opad) == PSA_SUCCESS;
    if (ok) {
      lib_ = lib;
    } else {
      psa_hash_abort(&lib->inner);
      psa_hash_abort(&lib->outer);
      delete lib;
    }
  }
  secure_wipe(k0, sizeof k0);
  secure_wipe(ipad, sizeof ipad);
  secure_wipe(opad, sizeof opad);
  keyed_ = true;
}

void HmacSha1::wipe() {
  // Sha1 is plain data (arrays and integers), so overwriting its bytes is safe.
  secure_wipe(&inner_, sizeof inner_);
  secure_wipe(&outer_, sizeof outer_);
  if (lib_) {
    psa_hash_abort(&lib_->inner);  // the library wipes its own state
    psa_hash_abort(&lib_->outer);
    delete lib_;
    lib_ = nullptr;
  }
  keyed_ = false;
}

Sha1::Digest HmacSha1::mac_by_hand(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) const {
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

Sha1::Digest HmacSha1::mac(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len) const {
  if (lib_) {
    // The same steps as mac_by_hand, in the library: clone the prepared
    // state, feed the message, finish; then the outer hash over that digest.
    Sha1::Digest inner_hash, tag;
    size_t n = 0;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    bool ok = psa_hash_clone(&lib_->inner, &op) == PSA_SUCCESS && psa_hash_update(&op, a, a_len) == PSA_SUCCESS &&
              (b_len == 0 || psa_hash_update(&op, b, b_len) == PSA_SUCCESS) &&
              psa_hash_finish(&op, inner_hash.data(), inner_hash.size(), &n) == PSA_SUCCESS && n == inner_hash.size();
    if (!ok) psa_hash_abort(&op);
    psa_hash_operation_t op2 = PSA_HASH_OPERATION_INIT;
    ok = ok && psa_hash_clone(&lib_->outer, &op2) == PSA_SUCCESS &&
         psa_hash_update(&op2, inner_hash.data(), inner_hash.size()) == PSA_SUCCESS &&
         psa_hash_finish(&op2, tag.data(), tag.size(), &n) == PSA_SUCCESS && n == tag.size();
    if (!ok) psa_hash_abort(&op2);
    if (ok) return tag;
    // Any failure: our own SHA-1 gives the same tag.
  }
  return mac_by_hand(a, a_len, b, b_len);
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
