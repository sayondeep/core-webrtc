#include "crypto/aes.h"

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
  psa_set_key_algorithm(&attr, PSA_ALG_ECB_NO_PADDING);   // the raw block function, nothing else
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

}  // namespace wr
