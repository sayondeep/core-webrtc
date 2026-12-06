// Step 22 — SRTP and SRTCP by hand (RFC 3711).
//
// Independent references, each sharing no code with ours:
//   - RFC 3711 Appendix B.2 (the AES-CM keystream) and B.3 (the key derivation)
//   - libsrtp's own validation packets (test/srtp_driver.c, srtp_validate()):
//     libsrtp is the SRTP library inside Chrome
//   - Mbed TLS's AES-CTR mode, against our hand-made counter mode
//   - real SRTCP packets from Chrome, captured in Step 21 with that session's keys
// The PeerConnection tests (media through a connected call) are in test_dtls.cpp.

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "crypto/psa_init.h"
#include "platform/platform.h"
#include "psa/crypto.h"
#include "srtp/replay.h"
#include "srtp/session_keys.h"
#include "srtp/srtp.h"
#include "test.h"

using namespace wr;
using namespace wr::srtp;

namespace {

Bytes hex(const std::string& h) {
  Bytes b;
  for (size_t i = 0; i + 1 < h.size(); i += 2) b.push_back(uint8_t(std::stoi(h.substr(i, 2), nullptr, 16)));
  return b;
}
std::string hx(const Bytes& b) { return to_hex(b.data(), b.size()); }
std::string hx(const uint8_t* p, size_t n) { return to_hex(p, n); }

// libsrtp's test_key (srtp_driver.c) = RFC 3711 B.3's master key and salt.
const Bytes kMasterKey = hex("e1f97a0d3e018be0d64fa32c06de4139");
const Bytes kMasterSalt = hex("0ec675ad498afeebb6960b3aabe6");

struct Pair {
  Sender tx;
  Receiver rx;
  Pair(const Bytes& key = kMasterKey, const Bytes& salt = kMasterSalt) {
    CHECK(tx.set_keys(kProfileAes128CmSha1_80, key.data(), key.size(), salt.data(), salt.size()));
    CHECK(rx.set_keys(kProfileAes128CmSha1_80, key.data(), key.size(), salt.data(), salt.size()));
  }
};

// A plain RTP packet: 12-byte header, then the payload.
Bytes rtp(uint16_t seq, uint32_t ssrc = 0x11223344, size_t payload = 20, uint8_t fill = 0xab) {
  Bytes p = {0x80, 96, uint8_t(seq >> 8), uint8_t(seq), 0, 0, 0x10, 0x00,
             uint8_t(ssrc >> 24), uint8_t(ssrc >> 16), uint8_t(ssrc >> 8), uint8_t(ssrc)};
  for (size_t i = 0; i < payload; i++) p.push_back(uint8_t(fill + i));
  return p;
}

// An RTCP receiver report with no report blocks (what Chrome sends when it receives nothing).
Bytes empty_rr(uint32_t ssrc = 1) {
  return {0x80, 201, 0, 1, uint8_t(ssrc >> 24), uint8_t(ssrc >> 16), uint8_t(ssrc >> 8), uint8_t(ssrc)};
}

}  // namespace

// ---- AES-CM ------------------------------------------------------------------------------------

TEST(srtp_aes_cm_rfc3711_b2_keystream) {
  // RFC 3711 B.2: key 2B7E..., IV F0F1...FCFD0000, a keystream "segment" of
  // 1044512 bytes = 65282 blocks. Its last blocks are counters ...FEFF, FF00,
  // FF01: the counter carries from byte 15 into byte 14 on the way.
  CHECK(crypto_init());
  Aes128 aes;
  CHECK(aes.set_key(hex("2b7e151628aed2a6abf7158809cf4f3c").data()));
  const Bytes iv = hex("f0f1f2f3f4f5f6f7f8f9fafbfcfd0000");
  Bytes ks(1044512, 0);  // keystream XOR zeros = keystream
  CHECK(aes_cm_xor(aes, iv.data(), ks.data(), ks.data(), ks.size()));
  CHECK_EQ(hx(ks.data(), 48), std::string("e03ead0935c95e80e166b16dd92b4eb4"
                                          "d23513162b02d0f72a43a2fe4a5f97ab"
                                          "41e95b3bb0a2e8dd477901e4fca894c0"));
  CHECK_EQ(hx(ks.data() + 16 * 0xfeff, 48), std::string("ec8cdf7398607cb0f2d21675ea9ea1e4"
                                                        "362b7c3c6773516318a077d7fc5073ae"
                                                        "6a2cc3787889374fbeb4c81b17ba6c44"));
  CHECK_EQ(ks.size(), size_t(65282 * 16));
}

TEST(srtp_aes_cm_same_as_the_library_ctr_mode) {
  // Mbed TLS's own AES-CTR (a full 128-bit counter, like ours) must give the
  // same bytes for any length — partial last blocks, chunk edges, and an IV
  // whose counter carries across bytes 15 -> 14 -> 13.
  CHECK(crypto_init());
  const Bytes key = hex("000102030405060708090a0b0c0d0e0f");
  Aes128 aes;
  CHECK(aes.set_key(key.data()));
  psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&a, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&a, 128);
  psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT);
  psa_set_key_algorithm(&a, PSA_ALG_CTR);
  psa_key_id_t id = 0;
  CHECK_EQ(int(psa_import_key(&a, key.data(), key.size(), &id)), int(PSA_SUCCESS));

  int compared = 0;
  for (const char* iv_hex : {"f0f1f2f3f4f5f6f7f8f9fafbfcfd0000", "00000000000000000000000000fffffe"}) {
    Bytes iv = hex(iv_hex);
    for (size_t len : {0, 1, 15, 16, 17, 255, 256, 257, 1200, 1500, 4096 + 3}) {
      Bytes data(len);
      for (size_t i = 0; i < len; i++) data[i] = uint8_t(i * 7);
      Bytes ours(len);
      CHECK(aes_cm_xor(aes, iv.data(), data.data(), ours.data(), len));

      Bytes lib(len + 16);
      size_t n1 = 0, n2 = 0;
      psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
      CHECK_EQ(int(psa_cipher_encrypt_setup(&op, id, PSA_ALG_CTR)), int(PSA_SUCCESS));
      CHECK_EQ(int(psa_cipher_set_iv(&op, iv.data(), iv.size())), int(PSA_SUCCESS));
      if (len) CHECK_EQ(int(psa_cipher_update(&op, data.data(), len, lib.data(), lib.size(), &n1)), int(PSA_SUCCESS));
      CHECK_EQ(int(psa_cipher_finish(&op, lib.data() + n1, lib.size() - n1, &n2)), int(PSA_SUCCESS));
      lib.resize(n1 + n2);
      CHECK(ours == lib);
      // and XOR twice = the data again: decrypting is encrypting
      CHECK(aes_cm_xor(aes, iv.data(), ours.data(), ours.data(), len));
      CHECK(ours == data);
      compared++;
    }
  }
  psa_destroy_key(id);
  CHECK_EQ(compared, 22);
}

// ---- the key derivation ----------------------------------------------------------------------

TEST(srtp_kdf_rfc3711_b3) {
  uint8_t enc[16], salt[14], auth[94];
  CHECK(derive(kMasterKey.data(), kMasterSalt.data(), kSrtpEncryption, enc, sizeof enc));
  CHECK(derive(kMasterKey.data(), kMasterSalt.data(), kSrtpSalt, salt, sizeof salt));
  CHECK(derive(kMasterKey.data(), kMasterSalt.data(), kSrtpAuth, auth, sizeof auth));
  CHECK_EQ(hx(enc, 16), std::string("c61e7a93744f39ee10734afe3ff7a087"));
  CHECK_EQ(hx(salt, 14), std::string("30cbbc08863d8c85d49db34a9ae1"));
  // B.3 derives 94 bytes of auth key (for a hypothetical MAC); HMAC-SHA1 uses the first 20.
  CHECK_EQ(hx(auth, 94), std::string("cebe321f6ff7716b6fd4ab49af256a156d38baa48f0a0acf3c34e2359e6cdbce"
                                     "e049646c43d9327ad175578ef72270986371c10c9a369ac2f94a8c5fbcdddc25"
                                     "6d6e919a48b610ef17c2041e474035766b68642c59bbfc2f34db60dbdfb2"));
  // A shorter request is the start of a longer one (the same keystream).
  uint8_t auth20[20];
  CHECK(derive(kMasterKey.data(), kMasterSalt.data(), kSrtpAuth, auth20, sizeof auth20));
  CHECK(std::memcmp(auth, auth20, 20) == 0);
  // Every label gives an unrelated value.
  uint8_t l3[16], l0[16];
  CHECK(derive(kMasterKey.data(), kMasterSalt.data(), kSrtcpEncryption, l3, 16));
  CHECK(derive(kMasterKey.data(), kMasterSalt.data(), kSrtpEncryption, l0, 16));
  CHECK(std::memcmp(l3, l0, 16) != 0);
}

// ---- whole packets: libsrtp's reference values ----------------------------------------------------

TEST(srtp_libsrtp_rtp_packet) {
  // srtp_validate(): SSRC cafebabe, SEQ 0x1234, 16 bytes of payload 0xab.
  // 28 bytes in, 38 out: header unchanged, payload encrypted, 10-byte tag.
  const Bytes plain = hex("800f1234decafbadcafebabeabababababababababababababababab");
  const Bytes want = hex("800f1234decafbadcafebabe4e55dc4ce79978d88ca4d215949d2402b78d6acc99ea179b8dbb");
  Pair s;
  Bytes p = plain;
  PacketInfo info;
  CHECK(s.tx.protect_rtp(p, &info) == Status::Ok);
  CHECK_EQ(hx(p), hx(want));
  CHECK_EQ(int(info.index), 0x1234);  // ROC 0, SEQ 0x1234

  Bytes q = want;
  CHECK(s.rx.unprotect_rtp(q, &info) == Status::Ok);
  CHECK_EQ(hx(q), hx(plain));
  CHECK_EQ(unsigned(info.ssrc), 0xcafebabeu);
}

TEST(srtp_libsrtp_rtcp_packet) {
  // srtp_validate(): an SR from cafebabe, 24 bytes in, 38 out (+ E|index + tag).
  // libsrtp 2.x (and the Chrome captured in Step 21) numbers its first SRTCP
  // packet 1; newer libsrtp starts at 0 and sets index 1 explicitly to keep
  // this vector. RFC 3711 and we start at 0, so OUR SECOND packet must be,
  // byte for byte, this packet.
  const Bytes plain = hex("81c8000bcafebabeabababababababababababababababab");
  const Bytes want = hex("81c8000bcafebabe7128035be487b9bdbef89041f977a5a880000001993e08cd54d6c1230798");
  Pair s;
  Bytes first = plain, second = plain;
  PacketInfo i0, i1;
  CHECK(s.tx.protect_rtcp(first, &i0) == Status::Ok);
  CHECK(s.tx.protect_rtcp(second, &i1) == Status::Ok);
  CHECK_EQ(int(i0.index), 0);
  CHECK_EQ(int(i1.index), 1);
  CHECK_EQ(hx(second), hx(want));
  CHECK_EQ(hx(first.data() + 24, 4), std::string("80000000"));  // E = 1, index 0

  Bytes q = want;
  CHECK(s.rx.unprotect_rtcp(q) == Status::Ok);
  CHECK_EQ(hx(q), hx(plain));
}

// ---- real packets from Chrome -------------------------------------------------------------------

TEST(srtp_chrome_srtcp_packets_from_step21) {
  // Step 21's probe printed, per call, the keys we RECEIVE with (Chrome's
  // sending keys) and Chrome's first SRTCP packets: empty receiver reports
  // from SSRC 1, indices 1, 2, 3. Those calls are long over; their keys
  // protect nothing any more.
  struct Call {
    const char* key;
    const char* salt;
    const char* packets[3];
  };
  const Call calls[] = {
      {"cbd0ee4dd0ab5bda7f7b58166ca121d2", "ee25f0ee45b1e3f5af9f40acc8ee",
       {"80c9000100000001800000018328c8e5423277cfe315", "80c90001000000018000000231ca95d1f392dc433566",
        "80c90001000000018000000396403cdd57db07ac45c4"}},
      {"a28883127d61d8b2880ab60aa0f9497f", "9430ceedf38159c799ded00f6c5a",
       {"80c90001000000018000000152f20635d2a137c65fe2", "80c9000100000001800000021630099d2c9047702a42",
        "80c90001000000018000000366d2f851f21dfda038de"}},
  };
  for (const Call& c : calls) {
    Bytes key = hex(c.key), salt = hex(c.salt);
    Receiver rx;
    CHECK(rx.set_keys(kProfileAes128CmSha1_80, key.data(), 16, salt.data(), 14));
    uint64_t want_index = 1;
    for (const char* pkt : c.packets) {
      Bytes p = hex(pkt);
      CHECK_EQ(p.size(), size_t(22));
      PacketInfo info;
      CHECK(rx.unprotect_rtcp(p, &info) == Status::Ok);
      CHECK_EQ(hx(p), std::string("80c9000100000001"));  // RR, no report blocks, from SSRC 1
      CHECK_EQ(int(info.index), int(want_index++));
      CHECK(info.encrypted);  // E = 1, though nothing after byte 8 is left to encrypt
    }
  }
  // The other call's keys: every tag is wrong.
  Bytes key = hex(calls[1].key), salt = hex(calls[1].salt);
  Receiver other;
  CHECK(other.set_keys(kProfileAes128CmSha1_80, key.data(), 16, salt.data(), 14));
  Bytes p = hex(calls[0].packets[0]);
  CHECK(other.unprotect_rtcp(p) == Status::AuthFailed);
  CHECK_EQ(p.size(), size_t(22));  // left as it was
}

// ---- RTP: shapes, tampering, replay ----------------------------------------------------------------

TEST(srtp_round_trip_every_header_shape) {
  // Header = 12 bytes + 4 per CSRC + (extension: 4 + 4 per word). Only what
  // follows is encrypted; the header must arrive exactly as sent.
  Pair s;
  uint16_t seq = 100;
  int tried = 0;
  for (int csrcs : {0, 1, 15}) {
    for (int ext_words : {-1, 0, 3}) {  // -1: no extension
      for (size_t payload : {0, 1, 16, 17, 1200}) {
        Bytes p = rtp(seq++, 0x5eed, 0);
        p[0] |= uint8_t(csrcs);
        for (int i = 0; i < 4 * csrcs; i++) p.push_back(uint8_t(0xc0 + i));
        if (ext_words >= 0) {
          p[0] |= 0x10;
          p.insert(p.end(), {0xbe, 0xde, 0, uint8_t(ext_words)});
          for (int i = 0; i < 4 * ext_words; i++) p.push_back(uint8_t(0xe0 + i));
        }
        const size_t hdr = p.size();
        CHECK_EQ(rtp_header_len(p.data(), p.size()), hdr);
        for (size_t i = 0; i < payload; i++) p.push_back(uint8_t(i));
        const Bytes plain = p;
        CHECK(s.tx.protect_rtp(p) == Status::Ok);
        CHECK_EQ(p.size(), plain.size() + 10);
        CHECK(std::equal(plain.begin(), plain.begin() + long(hdr), p.begin()));  // header in the clear
        if (payload >= 16) CHECK(!std::equal(plain.begin() + long(hdr), plain.end(), p.begin() + long(hdr)));
        CHECK(s.rx.unprotect_rtp(p) == Status::Ok);
        CHECK(p == plain);
        tried++;
      }
    }
  }
  CHECK_EQ(tried, 45);
}

TEST(srtp_one_changed_bit_anywhere_is_refused) {
  // Header, payload or tag: any change fails the tag, and a refused packet
  // changes nothing — the genuine one is still accepted afterwards.
  Pair s;
  Bytes p = rtp(7, 0x1234, 30);
  CHECK(s.tx.protect_rtp(p) == Status::Ok);
  for (size_t i = 0; i < p.size(); i++) {
    for (uint8_t bit : {0x01, 0x80}) {
      Bytes bad = p;
      bad[i] ^= bit;
      Status st = s.rx.unprotect_rtp(bad);
      // Flipping the top bits of byte 0 breaks the version: refused before the tag.
      CHECK(st == Status::AuthFailed || (i == 0 && st == Status::NotVersion2) ||
            (i == 0 && bit == 0x01 && st == Status::BadHeader));
      CHECK_EQ(bad.size(), p.size());
    }
  }
  CHECK_EQ(s.rx.stream_count(), size_t(0));  // no forged packet made a stream
  Bytes good = p;
  CHECK(s.rx.unprotect_rtp(good) == Status::Ok);
}

TEST(srtp_replay_window) {
  Pair s;
  std::vector<Bytes> sent;
  for (uint16_t seq = 1000; seq < 3100; seq++) {
    Bytes p = rtp(seq);
    CHECK(s.tx.protect_rtp(p) == Status::Ok);
    sent.push_back(p);
  }
  auto deliver = [&](size_t i) {
    Bytes q = sent[i];
    return s.rx.unprotect_rtp(q);
  };
  // In order up to seq 3000, skipping 2990 and 2995 (lost or late).
  for (size_t i = 0; i <= 2000; i++)
    if (i != 1990 && i != 1995) CHECK(deliver(i) == Status::Ok);
  CHECK(deliver(2000) == Status::Replayed);  // the same packet again
  CHECK(deliver(1500) == Status::Replayed);
  CHECK(deliver(1995) == Status::Ok);        // late, but inside the window: fine
  CHECK(deliver(1995) == Status::Replayed);  // ... once
  // The window is 1024 indices behind the highest (3000).
  CHECK(deliver(2000 - 1023) == Status::Replayed);  // inside, and seen
  CHECK(deliver(2000 - 1024) == Status::TooOld);    // outside: cannot tell, so refused
  CHECK(deliver(0) == Status::TooOld);
  // A jump forward (2001..2098 lost), then a late packet from before it.
  CHECK(deliver(2099) == Status::Ok);
  CHECK(deliver(1990) == Status::Ok);  // 2099 - 1990 < 1024: still remembered as unseen
}

TEST(srtp_index_estimate_rfc3711_appendix_a) {
  // (highest index so far, SEQ) -> the index the receiver works out.
  struct Case {
    uint64_t highest;
    uint16_t seq;
    int64_t want;  // -1: refused (from before ROC 0)
  };
  const Case cases[] = {
      {100, 101, 101},                                // next
      {100, 50, 50},                                  // a bit late
      {100, 32868, 32868},                            // SEQ - s_l = 32768: not yet "late"
      {100, 32869, -1},                               // SEQ - s_l > 32768: from ROC - 1 = -1
      {65535, 0, 65536},                              // the wrap: ROC + 1
      {65535, 32766, 65536 + 32766},                  // s_l - 32768 = 32767 > 32766: wrapped
      {65535, 32767, 32767},                          // not more than 32768 behind: same ROC
      {65536 + 5, 65530, 65530},                      // just after the wrap, a late one: ROC - 1
      {(uint64_t(7) << 16) | 40000, 3, (uint64_t(8) << 16) | 3},
      {(uint64_t(7) << 16) | 10, 60000, (uint64_t(6) << 16) | 60000},
  };
  for (const Case& c : cases) {
    IndexWindow w;
    w.accept(c.highest);
    uint64_t got = 0;
    bool ok = w.estimate(c.seq, got);
    if (c.want < 0) {
      CHECK(!ok);
    } else {
      CHECK(ok);
      CHECK_EQ(got, uint64_t(c.want));
    }
  }
}

TEST(srtp_rollover_in_order_and_reordered_across_the_wrap) {
  Pair s;
  std::vector<Bytes> sent;
  for (uint32_t i = 0; i < 12; i++) {  // SEQ 65530 .. 65535, 0 .. 5
    Bytes p = rtp(uint16_t(65530 + i));
    PacketInfo info;
    CHECK(s.tx.protect_rtp(p, &info) == Status::Ok);
    CHECK_EQ(info.index, uint64_t(65530 + i));  // after the wrap the index goes on: 65536, 65537 ...
    sent.push_back(p);
  }
  // Received: 65530..65533, then 0, 1 (ROC moves to 1), then the late 65534,
  // 65535 (ROC - 1 for them), then the rest.
  const int order[] = {0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11};
  for (int i : order) {
    Bytes q = sent[size_t(i)];
    PacketInfo info;
    CHECK(s.rx.unprotect_rtp(q, &info) == Status::Ok);
    CHECK_EQ(info.index, uint64_t(65530 + i));
    CHECK(q == rtp(uint16_t(65530 + i)));
  }
  CHECK_EQ(int(s.rx.roc(0x11223344)), 1);
}

TEST(srtp_a_long_stream_with_loss_and_reordering) {
  // 140000 packets from SEQ 30000: the sequence number wraps twice. Every
  // 7th packet is lost, neighbours are sometimes swapped. Each packet must
  // decrypt to what was sent, and the receiver must end at ROC 2.
  Pair s;
  Bytes held;  // a packet kept back to arrive after the next one
  int received = 0;
  auto receive = [&](Bytes q, uint16_t seq) {
    CHECK(s.rx.unprotect_rtp(q) == Status::Ok);
    CHECK(q.size() == 16 && q[2] == uint8_t(seq >> 8) && q[3] == uint8_t(seq) && q[12] == uint8_t(seq * 3));
    received++;
  };
  uint16_t held_seq = 0;
  for (uint32_t n = 0; n < 140000; n++) {
    uint16_t seq = uint16_t(30000 + n);
    Bytes p = rtp(seq, 0xabcdef01, 4, uint8_t(seq * 3));
    CHECK(s.tx.protect_rtp(p) == Status::Ok);
    if (n % 7 == 3) continue;  // lost
    if (n % 11 == 5 && held.empty()) {
      held = p;
      held_seq = seq;
      continue;
    }
    receive(p, seq);
    if (!held.empty()) {
      receive(held, held_seq);
      held.clear();
    }
  }
  CHECK_EQ(int(s.rx.roc(0xabcdef01)), 2);
  CHECK(received > 119000);
}

TEST(srtp_why_senders_start_below_32768) {
  // A sender that starts at SEQ 65535 wraps on its second packet. If that
  // first packet is lost, the receiver's first packet is SEQ 0 — sent with
  // ROC 1 — and it assumes ROC 0: wrong IV, wrong tag, the stream is lost.
  // Starting below 32768 makes that impossible.
  Pair s;
  Bytes p0 = rtp(65535), p1 = rtp(0), p2 = rtp(1);
  CHECK(s.tx.protect_rtp(p0) == Status::Ok);
  CHECK(s.tx.protect_rtp(p1) == Status::Ok);
  CHECK(s.tx.protect_rtp(p2) == Status::Ok);
  CHECK(s.rx.unprotect_rtp(p1) == Status::AuthFailed);  // p0 was lost
  CHECK(s.rx.unprotect_rtp(p2) == Status::AuthFailed);
  CHECK(s.rx.unprotect_rtp(p0) == Status::Ok);          // only the first one helps
  CHECK(s.rx.unprotect_rtp(p1) == Status::Ok);
}

TEST(srtp_the_sender_never_reuses_an_index) {
  // The same SEQ twice would mean the same keystream for two payloads.
  Pair s;
  Bytes a = rtp(42, 0x77, 20, 0x00), b = rtp(42, 0x77, 20, 0x55);
  CHECK(s.tx.protect_rtp(a) == Status::Ok);
  const Bytes before = b;
  CHECK(s.tx.protect_rtp(b) == Status::Replayed);
  CHECK(b == before);  // untouched
  // Why it matters: ciphertext XOR ciphertext = plaintext XOR plaintext.
  Bytes c1 = rtp(42, 0x77, 20, 0x00), c2 = rtp(42, 0x77, 20, 0x55);
  Sender s1, s2;  // two senders with the same keys: exactly the mistake
  CHECK(s1.set_keys(1, kMasterKey.data(), 16, kMasterSalt.data(), 14));
  CHECK(s2.set_keys(1, kMasterKey.data(), 16, kMasterSalt.data(), 14));
  CHECK(s1.protect_rtp(c1) == Status::Ok);
  CHECK(s2.protect_rtp(c2) == Status::Ok);
  for (size_t i = 12; i < 32; i++) CHECK_EQ(int(c1[i] ^ c2[i]), int(uint8_t(0x00 + i - 12) ^ uint8_t(0x55 + i - 12)));
}

TEST(srtp_ssrc_is_part_of_the_iv) {
  // Two streams under one key (video and its RTX, say) with the same SEQ and
  // payload: different keystreams, both accepted, each with its own state.
  Pair s;
  Bytes a = rtp(5, 0x0000aaaa), b = rtp(5, 0x0000bbbb);
  CHECK(s.tx.protect_rtp(a) == Status::Ok);
  CHECK(s.tx.protect_rtp(b) == Status::Ok);
  CHECK(!std::equal(a.begin() + 12, a.begin() + 32, b.begin() + 12));
  CHECK(s.rx.unprotect_rtp(a) == Status::Ok);
  CHECK(s.rx.unprotect_rtp(b) == Status::Ok);
  CHECK_EQ(s.rx.stream_count(), size_t(2));
}

TEST(srtp_strangers_leave_no_state_and_streams_are_bounded) {
  Pair s;
  for (uint32_t i = 0; i < 100; i++) {  // forged: right shape, made-up tag
    Bytes p = rtp(uint16_t(i), 0xf0000000 + i, 30);
    p.resize(p.size() + 10, 0x42);
    CHECK(s.rx.unprotect_rtp(p) == Status::AuthFailed);
  }
  CHECK_EQ(s.rx.stream_count(), size_t(0));
  for (uint32_t i = 0; i < kMaxStreams; i++) {
    Bytes p = rtp(1, 1000 + i);
    CHECK(s.tx.protect_rtp(p) == Status::Ok);
    CHECK(s.rx.unprotect_rtp(p) == Status::Ok);
  }
  Bytes extra = rtp(1, 999);
  CHECK(s.tx.protect_rtp(extra) == Status::TooManyStreams);  // the sender's table is full
  // The receiver's bound, with a GENUINE packet (a second sender, same keys):
  // authentic or not, a 33rd SSRC gets no state.
  Sender other;
  CHECK(other.set_keys(1, kMasterKey.data(), 16, kMasterSalt.data(), 14));
  CHECK(other.protect_rtp(extra) == Status::Ok);
  CHECK(s.rx.unprotect_rtp(extra) == Status::TooManyStreams);
  CHECK_EQ(s.rx.stream_count(), size_t(kMaxStreams));
  // The same for SRTCP (its own table of SSRCs).
  for (uint32_t i = 0; i < kMaxStreams; i++) {
    Bytes r = empty_rr(2000 + i);
    CHECK(s.tx.protect_rtcp(r) == Status::Ok);
    CHECK(s.rx.unprotect_rtcp(r) == Status::Ok);
  }
  Bytes rr = empty_rr(999);
  CHECK(s.tx.protect_rtcp(rr) == Status::TooManyStreams);
  CHECK(other.protect_rtcp(rr) == Status::Ok);
  CHECK(s.rx.unprotect_rtcp(rr) == Status::TooManyStreams);
  CHECK_EQ(s.rx.stream_count(), size_t(2 * kMaxStreams));
}

TEST(srtp_malformed_packets_and_missing_keys) {
  Pair s;
  Bytes p = rtp(1);
  Bytes short_rtp(p.begin(), p.begin() + 11);
  CHECK(s.tx.protect_rtp(short_rtp) == Status::TooShort);
  Bytes v1 = p;
  v1[0] = 0x40;  // version 1
  CHECK(s.tx.protect_rtp(v1) == Status::NotVersion2);
  Bytes csrc = p;
  csrc[0] |= 0x0f;  // 15 CSRCs = 60 bytes, but only 20 bytes follow the header
  CHECK(s.tx.protect_rtp(csrc) == Status::BadHeader);
  Bytes ext = rtp(1, 1, 8);
  ext[0] |= 0x10;
  ext[14] = 0x00, ext[15] = 0x09;  // extension of 9 words, 4 bytes there
  CHECK(s.tx.protect_rtp(ext) == Status::BadHeader);
  size_t len = p.size();
  CHECK(s.tx.protect_rtp(p.data(), len, p.size() + 9, nullptr) == Status::NoRoom);
  CHECK_EQ(len, p.size());
  Bytes rr = empty_rr();
  len = rr.size();
  rr.resize(len + 13);
  CHECK(s.tx.protect_rtcp(rr.data(), len, rr.size(), nullptr) == Status::NoRoom);

  Bytes tiny(21, 0x80);  // a receiver needs at least 12 + 10
  CHECK(s.rx.unprotect_rtp(tiny) == Status::TooShort);
  Bytes tiny_rtcp(21, 0x80);  // 8 + 4 + 10
  CHECK(s.rx.unprotect_rtcp(tiny_rtcp) == Status::TooShort);

  Sender none;
  Receiver none_rx;
  Bytes q = rtp(1);
  CHECK(none.protect_rtp(q) == Status::NoKeys);
  CHECK(none_rx.unprotect_rtp(q) == Status::NoKeys);
  std::string why;
  CHECK(!none.set_keys(0x0007, kMasterKey.data(), 16, kMasterSalt.data(), 14, &why));
  CHECK(why.find("not supported") != std::string::npos);
  CHECK(!none.set_keys(1, kMasterKey.data(), 15, kMasterSalt.data(), 14, &why));
  CHECK(!none.ready());
  s.tx.clear();
  CHECK(!s.tx.ready());
  CHECK(s.tx.protect_rtp(q) == Status::NoKeys);
}

// ---- SRTCP -----------------------------------------------------------------------------------------

TEST(srtcp_index_e_flag_and_replay) {
  Pair s;
  std::vector<Bytes> sent;
  for (int i = 0; i < 3; i++) {
    Bytes p = empty_rr(0x0bad);
    PacketInfo info;
    CHECK(s.tx.protect_rtcp(p, &info) == Status::Ok);
    CHECK_EQ(int(info.index), i);  // RFC 3711: 0, 1, 2 ...
    CHECK_EQ(p.size(), size_t(8 + 14));
    CHECK_EQ(hx(p.data() + 8, 4), std::string("8000000") + char('0' + i));
    sent.push_back(p);
  }
  for (int i : {0, 2, 1}) {  // out of order is fine
    Bytes q = sent[size_t(i)];
    PacketInfo info;
    CHECK(s.rx.unprotect_rtcp(q, &info) == Status::Ok);
    CHECK_EQ(int(info.index), i);
    CHECK(q == empty_rr(0x0bad));
  }
  Bytes again = sent[1];
  CHECK(s.rx.unprotect_rtcp(again) == Status::Replayed);
  Bytes e_off = empty_rr(0x0bad);
  CHECK(s.tx.protect_rtcp(e_off) == Status::Ok);  // index 3, not seen yet
  e_off[8] &= 0x7f;  // claim "not encrypted": the E flag is under the tag
  CHECK(s.rx.unprotect_rtcp(e_off) == Status::AuthFailed);
}

TEST(srtcp_compound_packet_is_encrypted_after_8_bytes) {
  // RR + SDES with a CNAME: only the first 8 bytes stay readable.
  Bytes p = empty_rr(0x1234);
  const Bytes sdes = {0x81, 202, 0, 3, 0, 0, 0x12, 0x34, 1, 4, 'c', 'a', 'm', '1', 0, 0};
  p.insert(p.end(), sdes.begin(), sdes.end());
  const Bytes plain = p;
  Pair s;
  CHECK(s.tx.protect_rtcp(p) == Status::Ok);
  CHECK(std::equal(plain.begin(), plain.begin() + 8, p.begin()));
  CHECK(!std::equal(plain.begin() + 8, plain.end(), p.begin() + 8));
  std::string text(p.begin(), p.end());
  CHECK(text.find("cam1") == std::string::npos);  // the CNAME is not readable on the wire
  CHECK(s.rx.unprotect_rtcp(p) == Status::Ok);
  CHECK(p == plain);
}

TEST(srtp_new_keys_start_every_stream_anew) {
  Pair s;
  Bytes p = rtp(9);
  CHECK(s.tx.protect_rtp(p) == Status::Ok);
  CHECK(s.rx.unprotect_rtp(p) == Status::Ok);
  // New master keys (a new DTLS handshake): old packets no longer authenticate.
  Bytes key2 = kMasterKey;
  key2[0] ^= 1;
  Bytes old = rtp(10);
  CHECK(s.tx.protect_rtp(old) == Status::Ok);
  CHECK(s.rx.set_keys(1, key2.data(), 16, kMasterSalt.data(), 14));
  CHECK_EQ(s.rx.stream_count(), size_t(0));
  CHECK(s.rx.unprotect_rtp(old) == Status::AuthFailed);
  // The sender too: with new keys, SEQ 9 is a fresh index again (it was used
  // under the old keys), and SRTCP numbering restarts at 0.
  Bytes r = empty_rr();
  CHECK(s.tx.protect_rtcp(r) == Status::Ok);  // index 0 under the old keys
  CHECK(s.tx.set_keys(1, key2.data(), 16, kMasterSalt.data(), 14));
  CHECK_EQ(s.tx.stream_count(), size_t(0));
  Bytes again = rtp(9);
  CHECK(s.tx.protect_rtp(again) == Status::Ok);
  Bytes r2 = empty_rr();
  PacketInfo info;
  CHECK(s.tx.protect_rtcp(r2, &info) == Status::Ok);
  CHECK_EQ(int(info.index), 0);
  CHECK(s.rx.unprotect_rtp(again) == Status::Ok);
  CHECK(s.rx.unprotect_rtcp(r2) == Status::Ok);
}

// ---- how fast -----------------------------------------------------------------------------------

// ---- Step 36: the library's counter mode and SHA-1 give what the hand-built ones give ----------------

TEST(srtp_library_counter_mode_equals_the_one_built_by_hand) {
  Aes128 aes;
  CHECK(aes.set_key(kMasterKey.data()));
  // An IV whose low bytes are about to carry: 00 .. ff ff 00 00 (the last 16 bits are always zero).
  uint8_t iv[16] = {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, 0x01, 0x02, 0x03, 0xff, 0xff, 0xff, 0x00, 0x00};
  Bytes plain(1500);
  for (size_t i = 0; i < plain.size(); i++) plain[i] = uint8_t(i * 7 + 3);
  // Every length from nothing to a few blocks, then typical packet sizes.
  for (size_t len : {size_t(0), size_t(1), size_t(15), size_t(16), size_t(17), size_t(31), size_t(32), size_t(33),
                     size_t(255), size_t(256), size_t(257), size_t(1178), size_t(1200), size_t(1500)}) {
    Bytes a(len), b(len);
    CHECK(aes_cm_xor(aes, iv, plain.data(), a.data(), len));
    CHECK(aes_cm_xor_by_hand(aes, iv, plain.data(), b.data(), len));
    CHECK(a == b);
  }
  // In pieces of odd sizes (encrypt-while-copying, Step 30b): one stream.
  Bytes whole(1200), pieces(1200);
  CHECK(aes_cm_xor_by_hand(aes, iv, plain.data(), whole.data(), 1200));
  {
    AesCmStream ks(aes, iv);
    size_t at = 0;
    for (size_t n : {size_t(2), size_t(1), size_t(13), size_t(16), size_t(300), size_t(7), size_t(861)}) {
      CHECK(ks.xor_into(plain.data() + at, pieces.data() + at, n));
      at += n;
    }
    CHECK_EQ(at, size_t(1200));
  }
  CHECK(pieces == whole);
  // In place, and twice gives the plaintext back.
  Bytes buf(plain.begin(), plain.begin() + 1200);
  CHECK(aes_cm_xor(aes, iv, buf.data(), buf.data(), buf.size()));
  CHECK(buf == whole);
  CHECK(aes_cm_xor(aes, iv, buf.data(), buf.data(), buf.size()));
  CHECK(std::equal(buf.begin(), buf.end(), plain.begin()));
  // No key: refused.
  Aes128 none;
  CHECK(!aes_cm_xor(none, iv, buf.data(), buf.data(), 16));
}

TEST(srtp_library_sha1_hmac_equals_ours) {
  HmacSha1 mac;
  mac.set_key(kMasterKey.data(), 16);
  CHECK(mac.uses_library_sha1());  // Mbed TLS has SHA-1 on the desktop and on the P4 (hardware)
  Bytes msg(1300);
  for (size_t i = 0; i < msg.size(); i++) msg[i] = uint8_t(i * 11 + 5);
  uint8_t roc[4] = {0, 0, 0, 7};
  for (size_t len : {size_t(0), size_t(1), size_t(55), size_t(56), size_t(63), size_t(64), size_t(65), size_t(119),
                     size_t(120), size_t(1212), size_t(1300)}) {
    CHECK(mac.mac(msg.data(), len, roc, 4) == mac.mac_by_hand(msg.data(), len, roc, 4));
    CHECK(mac.mac(msg.data(), len, nullptr, 0) == mac.mac_by_hand(msg.data(), len, nullptr, 0));
  }
  // A new key replaces both sets of states; a long key is hashed first.
  Bytes long_key(100, 0x42);
  mac.set_key(long_key.data(), long_key.size());
  CHECK(mac.mac(msg.data(), 200, roc, 4) == mac.mac_by_hand(msg.data(), 200, roc, 4));
  mac.wipe();
  CHECK(!mac.has_key() && !mac.uses_library_sha1());
}

TEST(srtp_speed) {
  // Not a pass/fail limit: a number to watch (Step 37 needs ~4 Mbit/s of
  // 1200-byte packets, about 400 a second, plus RTCP).
  Pair s;
  Bytes p = rtp(1, 0x5, 1200);
  int64_t t0 = platform::now_ms();
  int n = 0;
  uint16_t seq = 1;
  while (platform::now_ms() - t0 < 300) {
    for (int i = 0; i < 20; i++) {
      Bytes q = rtp(seq++, 0x5, 1200);
      CHECK(s.tx.protect_rtp(q) == Status::Ok);
      CHECK(s.rx.unprotect_rtp(q) == Status::Ok);
      n++;
    }
  }
  int64_t ms = platform::now_ms() - t0;
  if (ms <= 0) ms = 1;
  double per_s = n * 1000.0 / double(ms);
  std::printf("      srtp: %d packets of 1212 bytes protected + unprotected in %lld ms = %.0f packets/s, %.1f Mbit/s each way\n",
              n, (long long)ms, per_s, per_s * 1212 * 8 / 1e6);
  CHECK(n > 0);

  // Where the time goes, per 1200-byte payload: the AES-CM part (AES from the
  // library: the P4's AES hardware) and the HMAC-SHA1 part (our SHA-1, by hand).
  Aes128 aes;
  CHECK(aes.set_key(kMasterKey.data()));
  HmacSha1 mac;
  mac.set_key(kMasterKey.data(), 16);
  uint8_t iv[16] = {};
  Bytes buf(1212, 0x5a);
  auto rate = [](int count, int64_t took) { return count * 1000.0 / double(took > 0 ? took : 1); };
  int na = 0, nm = 0;
  t0 = platform::now_ms();
  while (platform::now_ms() - t0 < 150)
    for (int i = 0; i < 20; i++, na++) CHECK(aes_cm_xor(aes, iv, buf.data() + 12, buf.data() + 12, 1200));
  double aes_per_s = rate(na, platform::now_ms() - t0);
  t0 = platform::now_ms();
  uint8_t roc[4] = {};
  while (platform::now_ms() - t0 < 150)
    for (int i = 0; i < 20; i++, nm++) buf[0] = mac.mac(buf.data(), buf.size(), roc, 4)[0];
  double mac_per_s = rate(nm, platform::now_ms() - t0);
  std::printf("      srtp: per packet, AES-CM %.0f us (%.0f/s), HMAC-SHA1 %.0f us (%.0f/s)\n", 1e6 / aes_per_s,
              aes_per_s, 1e6 / mac_per_s, mac_per_s);
}
