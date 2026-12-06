#include "crypto/aes.h"

#include <new>

#include "crypto/psa_init.h"
#include "psa/crypto.h"

namespace wr {

Aes128& Aes128::operator=(Aes128&& o) noexcept {
  if (this != &o) {
    clear();
    id_ = o.id_;
    o.id_ = 0;
  }
  return *this;
}

bool Aes128::set_key(const uint8_t key[kKeySize]) {
  clear();
  if (!crypto_init()) return false;
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attr, 128);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);  // counter mode only ever encrypts
  psa_set_key_algorithm(&attr, PSA_ALG_ECB_NO_PADDING);   // the raw block function ...
  psa_set_key_enrollment_algorithm(&attr, PSA_ALG_CTR);   // ... and the library's counter mode (Step 36)
  psa_key_id_t id = 0;
  psa_status_t st = psa_import_key(&attr, key, kKeySize, &id);
  psa_reset_key_attributes(&attr);
  if (st != PSA_SUCCESS) return false;
  id_ = id;
  return true;
}

void Aes128::clear() {
  if (id_ != 0) psa_destroy_key(id_);
  id_ = 0;
}

bool Aes128::encrypt_blocks(const uint8_t* in, uint8_t* out, size_t len) const {
  if (id_ == 0 || len % kBlockSize != 0) return false;
  if (len == 0) return true;
  size_t written = 0;
  psa_status_t st = psa_cipher_encrypt(id_, PSA_ALG_ECB_NO_PADDING, in, len, out, len, &written);
  return st == PSA_SUCCESS && written == len;
}

// ---------------------------------------------------------------- counter mode (Step 36)

static_assert(sizeof(psa_cipher_operation_t) <= 512, "Aes128Ctr::op_ is too small for the library's cipher state");
static_assert(alignof(psa_cipher_operation_t) <= 8, "Aes128Ctr::op_ is not aligned for the library's cipher state");

static psa_cipher_operation_t* op_of(unsigned char* storage) { return reinterpret_cast<psa_cipher_operation_t*>(storage); }

Aes128Ctr::Aes128Ctr(const Aes128& key, const uint8_t counter[Aes128::kBlockSize]) {
  psa_cipher_operation_t* op = new (op_) psa_cipher_operation_t(psa_cipher_operation_init());
  if (!key.has_key()) return;
  if (psa_cipher_encrypt_setup(op, key.id_, PSA_ALG_CTR) != PSA_SUCCESS) return;
  // For CTR the "IV" is the first counter block.
  if (psa_cipher_set_iv(op, counter, Aes128::kBlockSize) != PSA_SUCCESS) {
    psa_cipher_abort(op);
    return;
  }
  ok_ = true;
}

Aes128Ctr::~Aes128Ctr() { psa_cipher_abort(op_of(op_)); }  // frees and wipes the library's state

bool Aes128Ctr::update(const uint8_t* in, uint8_t* out, size_t len) {
  if (!ok_) return false;
  if (len == 0) return true;
  size_t written = 0;
  // A stream cipher: every byte in gives a byte out at once, nothing is held back.
  if (psa_cipher_update(op_of(op_), in, len, out, len, &written) != PSA_SUCCESS || written != len) ok_ = false;
  return ok_;
}

}  // namespace wr
