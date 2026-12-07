// srtp_bench — Step 36: where SRTP's time goes on the P4, variant by variant.
//
// Step 30b measured ~480 us per 1200-byte packet (AES-CM 239 + HMAC-SHA1 238):
// ~20 % of a core for one 4 Mbit/s viewer (420 packets/s). Before sending the
// camera's real stream, find out WHY, by timing the alternatives:
//
//   AES-CM   the keystream is AES(counter), one block per 16 bytes: 75 blocks
//            per packet. We ask the library (PSA, the P4's AES hardware) for
//            some blocks per call: is the cost AES itself, or the calls?
//            Also the library's own counter mode over the whole packet at once.
//   HMAC     SHA-1 over the packet (inner) and over that digest (outer). Ours
//            is the SHA-1 written by hand in Step 22; the library's uses the
//            P4's SHA hardware.
//
// Run it in the debug build (-Og, what every board run used so far) and in
// the optimised one (-O2): see CMakeLists.txt.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "psa/crypto.h"
#include "sdkconfig.h"

#include "core/bytes.h"
#include "crypto/aes.h"
#include "crypto/psa_init.h"
#include "crypto/sha1.h"
#include "srtp/session_keys.h"
#include "srtp/srtp.h"

using namespace wr;

namespace {

constexpr size_t kPayload = 1200, kPacket = 1212;
uint8_t key[16] = {0xe1, 0xf9, 0x7a, 0x0d, 0x3e, 0x01, 0x8b, 0xe0, 0xd6, 0x4f, 0xa3, 0x2c, 0x06, 0xde, 0x41, 0x39};
uint8_t salt[14] = {0x0e, 0xc6, 0x75, 0xad, 0x49, 0x8a, 0xfe, 0xeb, 0xb6, 0x96, 0x0b, 0x3a, 0xab, 0xe6};

// Microseconds per call, the best of 5 rounds of 100 (interrupts disturb single runs).
double time_us(const std::function<void()>& fn) {
  double best = 1e12;
  for (int round = 0; round < 5; round++) {
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < 100; i++) fn();
    double us = double(esp_timer_get_time() - t0) / 100;
    if (us < best) best = us;
  }
  return best;
}

void line(const char* what, double us) { std::printf("  %-58s %7.1f us  (%6.0f packets/s)\n", what, us, 1e6 / us); }

}  // namespace

extern "C" void app_main() {
  std::printf("\n==== Step 36 SRTP bench: one 1200-byte payload, %s build ====\n",
#ifdef CONFIG_COMPILER_OPTIMIZATION_PERF
              "optimised (-O2)"
#else
              "debug (-Og)"
#endif
  );
  crypto_init();
  static uint8_t buf[kPacket + 64];
  std::memset(buf, 0x5a, sizeof buf);
  uint8_t iv[16] = {};

  std::printf("\nAES-128 counter mode over 1200 bytes (75 blocks)\n");
  Aes128 aes;
  aes.set_key(key);
  line("the stack's AES-CM (since Step 36: the library's CTR)", time_us([&] { srtp::aes_cm_xor(aes, iv, buf + 12, buf + 12, kPayload); }));
  line("Step 22's AES-CM, by hand (16 blocks per library call)", time_us([&] { srtp::aes_cm_xor_by_hand(aes, iv, buf + 12, buf + 12, kPayload); }));
  for (size_t per_call : {size_t(1), size_t(4), size_t(16), size_t(75)}) {
    char what[64];
    std::snprintf(what, sizeof what, "%zu block(s) per library call (%zu calls)", per_call, (75 + per_call - 1) / per_call);
    line(what, time_us([&] {
           static uint8_t counters[75 * 16], stream[75 * 16];
           uint8_t ctr[16];
           std::memcpy(ctr, iv, 16);
           for (size_t b = 0; b < 75; b++) {
             std::memcpy(counters + 16 * b, ctr, 16);
             for (int i = 15; i >= 0 && ++ctr[i] == 0; i--) {
             }
           }
           for (size_t b = 0; b < 75; b += per_call) {
             size_t n = (75 - b < per_call ? 75 - b : per_call) * 16;
             aes.encrypt_blocks(counters + 16 * b, stream + 16 * b, n);
           }
           for (size_t i = 0; i < kPayload; i++) buf[12 + i] ^= stream[i];
         }));
  }
  {
    // The library's own counter mode: SRTP's AES-CM IS standard CTR (the IV's
    // last 16 bits are zero and a packet has far fewer than 65536 blocks).
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_CTR);
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&attr, key, 16, &id);
    if (st != PSA_SUCCESS) {
      std::printf("  library CTR: cannot import the key (%d)\n", int(st));
    } else {
      bool ok = true;
      line("the library's CTR, whole payload in one update", time_us([&] {
             psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
             size_t n = 0, m = 0;
             ok = ok && psa_cipher_encrypt_setup(&op, id, PSA_ALG_CTR) == PSA_SUCCESS;
             ok = ok && psa_cipher_set_iv(&op, iv, 16) == PSA_SUCCESS;
             ok = ok && psa_cipher_update(&op, buf + 12, kPayload, buf + 12, kPayload, &n) == PSA_SUCCESS;
             ok = ok && psa_cipher_finish(&op, buf + 12 + n, sizeof buf - 12 - n, &m) == PSA_SUCCESS;
             if (!ok) psa_cipher_abort(&op);
           }));
      if (!ok) std::printf("  (the library's CTR FAILED: the number above is meaningless)\n");
      // The same keystream as ours? (zero input -> the keystream itself)
      static uint8_t a[64], b[64];
      std::memset(a, 0, sizeof a), std::memset(b, 0, sizeof b);
      srtp::aes_cm_xor(aes, iv, a, a, sizeof a);
      psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
      size_t n = 0, m = 0;
      psa_cipher_encrypt_setup(&op, id, PSA_ALG_CTR);
      psa_cipher_set_iv(&op, iv, 16);
      psa_cipher_update(&op, b, sizeof b, b, sizeof b, &n);
      psa_cipher_finish(&op, b + n, sizeof b - n, &m);
      std::printf("  the library's CTR gives the same keystream as our AES-CM: %s\n", std::memcmp(a, b, sizeof a) == 0 ? "yes" : "NO");
      psa_destroy_key(id);
    }
  }

  std::printf("\nHMAC-SHA1 over the 1212-byte packet + 4-byte ROC\n");
  srtp::HmacSha1 mac;
  mac.set_key(key, 16);
  uint8_t roc[4] = {};
  line("the stack's HMAC (since Step 36: the library's SHA-1)", time_us([&] { buf[0] = mac.mac(buf, kPacket, roc, 4)[0]; }));
  line("Step 22's HMAC, by hand (our SHA-1)", time_us([&] { buf[0] = mac.mac_by_hand(buf, kPacket, roc, 4)[0]; }));
  // Does it matter where the packet lies? (The SHA hardware is fed by DMA.)
  {
    static uint8_t aligned64[kPacket + 128] __attribute__((aligned(64)));
    uint8_t* heap = static_cast<uint8_t*>(malloc(kPacket + 8));
    uint8_t* psram = static_cast<uint8_t*>(heap_caps_malloc(kPacket + 8, MALLOC_CAP_SPIRAM));
    struct Where {
      const char* what;
      uint8_t* p;
    } where[] = {{"  ... packet in a static array, 64-byte aligned", aligned64},
                 {"  ... the same, 1 byte off", aligned64 + 1},
                 {"  ... the same, 4 bytes off", aligned64 + 4},
                 {"  ... packet from malloc (internal RAM)", heap},
                 {"  ... packet in PSRAM", psram}};
    for (const Where& w : where) {
      if (!w.p) continue;
      std::memset(w.p, 0x5a, kPacket);
      char label[80];
      std::snprintf(label, sizeof label, "%s (%p)", w.what, static_cast<void*>(w.p));
      line(label, time_us([&] { w.p[0] = mac.mac(w.p, kPacket, roc, 4)[0]; }));
    }
    free(heap);
    heap_caps_free(psram);
  }
  line("our SHA-1 alone, 1280 bytes (the inner hash's work)", time_us([&] { buf[0] = Sha1::hash(buf, 1280)[0]; }));
  {
    uint8_t d[32];
    size_t n = 0;
    bool ok = true;
    line("the library's SHA-1 (hardware), 1280 bytes", time_us([&] { ok = ok && psa_hash_compute(PSA_ALG_SHA_1, buf, 1280, d, sizeof d, &n) == PSA_SUCCESS; }));
    line("the library's SHA-1 (hardware), 84 bytes (the outer hash)", time_us([&] { ok = ok && psa_hash_compute(PSA_ALG_SHA_1, buf, 84, d, sizeof d, &n) == PSA_SUCCESS; }));
    if (!ok) std::printf("  (the library's SHA-1 FAILED)\n");
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&attr, 160);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_1));
    uint8_t auth_key[20] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    psa_key_id_t id = 0;
    if (psa_import_key(&attr, auth_key, sizeof auth_key, &id) == PSA_SUCCESS) {
      bool mok = true;
      line("the library's HMAC-SHA1, one call (packet + ROC, 1216 bytes)",
           time_us([&] { mok = mok && psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_1), buf, kPacket + 4, d, sizeof d, &n) == PSA_SUCCESS; }));
      if (!mok) std::printf("  (the library's HMAC FAILED)\n");
      psa_destroy_key(id);
    } else {
      std::printf("  the library's HMAC-SHA1: cannot import the key\n");
    }
  }

  // A real call holds several prepared HMAC states at once (RTP and RTCP, each
  // direction: 4 HmacSha1 = 8 SHA-1 states inside the library). Does the
  // hardware SHA slow down when other hash operations are alive?
  std::printf("\nThe stack's HMAC with other keyed HMACs alive (their SHA-1 states held by the library)\n");
  {
    static srtp::HmacSha1 others[8];
    for (int alive = 0; alive <= 8; alive++) {
      if (alive > 0) others[alive - 1].set_key(key, 16);
      if (alive == 0 || alive == 1 || alive == 3 || alive == 8) {
        char label[64];
        std::snprintf(label, sizeof label, "%d other HMAC(s) alive", alive);
        line(label, time_us([&] { buf[0] = mac.mac(buf, kPacket, roc, 4)[0]; }));
      }
    }
    line("... and one of the OTHERS used (not the last one keyed)", time_us([&] { buf[0] = others[2].mac(buf, kPacket, roc, 4)[0]; }));
    for (auto& o : others) o.wipe();
    line("all the others wiped again", time_us([&] { buf[0] = mac.mac(buf, kPacket, roc, 4)[0]; }));
  }

  std::printf("\nThe whole thing: srtp::Sender::protect_rtp on a 1212-byte packet\n");
  srtp::Sender tx;
  tx.set_keys(srtp::kProfileAes128CmSha1_80, key, 16, salt, 14);
  static uint8_t pkt[kPacket + 32];
  std::memset(pkt, 0, sizeof pkt);
  pkt[0] = 0x80, pkt[1] = 96;
  uint16_t seq = 0;
  line("protect_rtp (AES-CM + HMAC-SHA1-80)", time_us([&] {
         pkt[2] = uint8_t(seq >> 8), pkt[3] = uint8_t(seq), seq++;
         size_t n = kPacket;
         tx.protect_rtp(pkt, n, sizeof pkt);
       }));
  // Step 38b — the DTLS handshake's elliptic-curve work, which runs on the
  // event loop and stalls every other viewer when a new one joins (measured
  // in the peer: 71-169 ms per handshake datagram). Per operation, P-256:
  //   key pair   our ECDHE share (one per handshake)
  //   sign       our ServerKeyExchange / CertificateVerify signature
  //   verify     the peer's certificate (self-signed) and its signature
  //   agreement  the ECDHE shared secret
  std::printf("\nP-256, one operation each (ms), as in a DTLS 1.2 ECDHE-ECDSA handshake\n");
  auto ms_of = [](const std::function<void()>& fn) {
    double best = 1e12;
    for (int round = 0; round < 3; round++) {
      int64_t t0 = esp_timer_get_time();
      for (int i = 0; i < 5; i++) fn();
      double ms = double(esp_timer_get_time() - t0) / 5 / 1000.0;
      if (ms < best) best = ms;
    }
    return best;
  };
  psa_key_attributes_t ka = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&ka, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&ka, 256);
  psa_set_key_usage_flags(&ka, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_VERIFY_HASH | PSA_KEY_USAGE_DERIVE);
  psa_set_key_algorithm(&ka, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
  psa_set_key_enrollment_algorithm(&ka, PSA_ALG_ECDH);
  psa_key_id_t k1 = 0, k2 = 0;
  std::printf("  %-58s %7.1f ms\n", "key pair (generate)", ms_of([&] {
                psa_key_id_t k = 0;
                psa_generate_key(&ka, &k);
                psa_destroy_key(k);
              }));
  psa_generate_key(&ka, &k1);
  psa_generate_key(&ka, &k2);
  uint8_t hash[32], sig[64], pub[65], secret[32];
  std::memset(hash, 0x42, sizeof hash);
  size_t n = 0;
  psa_status_t st = psa_sign_hash(k1, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, 32, sig, sizeof sig, &n);
  std::printf("  (sign: status %d)\n", int(st));
  std::printf("  %-58s %7.1f ms\n", "ECDSA sign (deterministic, RFC 6979)", ms_of([&] {
                psa_sign_hash(k1, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, 32, sig, sizeof sig, &n);
              }));
  std::printf("  %-58s %7.1f ms\n", "ECDSA verify", ms_of([&] {
                psa_verify_hash(k1, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, 32, sig, 64);
              }));
  psa_export_public_key(k2, pub, sizeof pub, &n);
  st = psa_raw_key_agreement(PSA_ALG_ECDH, k1, pub, 65, secret, sizeof secret, &n);
  std::printf("  (agreement: status %d)\n", int(st));
  std::printf("  %-58s %7.1f ms\n", "ECDH agreement", ms_of([&] {
                psa_raw_key_agreement(PSA_ALG_ECDH, k1, pub, 65, secret, sizeof secret, &n);
              }));
  psa_destroy_key(k1);
  psa_destroy_key(k2);

  std::printf("\nSRTP_BENCH_DONE\n");
}
