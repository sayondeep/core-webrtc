#include "srtp/srtp.h"

#include <cstring>

namespace wr::srtp {

const char* status_name(Status s) {
  switch (s) {
    case Status::Ok: return "ok";
    case Status::NoKeys: return "no keys";
    case Status::TooShort: return "too short";
    case Status::NotVersion2: return "not version 2";
    case Status::BadHeader: return "header runs past the packet";
    case Status::NoRoom: return "no room for the tag";
    case Status::AuthFailed: return "authentication failed";
    case Status::Replayed: return "replayed";
    case Status::TooOld: return "too old";
    case Status::TooManyStreams: return "too many streams";
    case Status::IndexExhausted: return "index exhausted";
    case Status::CryptoError: return "crypto error";
  }
  return "?";
}

namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void put_be32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

// RFC 3711 §4.1.1: IV = (salt * 2^16) XOR (SSRC * 2^64) XOR (index * 2^16).
void make_iv(const uint8_t salt[kSessionSaltLen], uint32_t ssrc, uint64_t index, uint8_t iv[16]) {
  std::memcpy(iv, salt, kSessionSaltLen);  // bytes 0..13
  iv[14] = iv[15] = 0;
  iv[4] ^= uint8_t(ssrc >> 24);  // bytes 4..7
  iv[5] ^= uint8_t(ssrc >> 16);
  iv[6] ^= uint8_t(ssrc >> 8);
  iv[7] ^= uint8_t(ssrc);
  for (int i = 0; i < 6; i++) iv[8 + i] ^= uint8_t(index >> (40 - 8 * i));  // bytes 8..13, 48 bits
}

// Equal in constant time: every byte is looked at, whatever the first difference.
bool tags_equal(const uint8_t* a, const uint8_t* b, size_t n) {
  uint8_t diff = 0;
  for (size_t i = 0; i < n; i++) diff |= uint8_t(a[i] ^ b[i]);
  return diff == 0;
}

template <class S>
S* find(std::vector<S>& v, uint32_t ssrc) {
  for (S& s : v)
    if (s.ssrc == ssrc) return &s;
  return nullptr;
}

bool keys_for(SessionKeys& keys, uint16_t profile, const uint8_t* key, size_t key_len, const uint8_t* salt,
              size_t salt_len, std::string* error) {
  auto fail = [&](const std::string& why) {
    keys.wipe();
    if (error) *error = why;
    return false;
  };
  if (profile != kProfileAes128CmSha1_80) return fail("SRTP profile " + std::to_string(profile) + " not supported");
  if (key_len != kMasterKeyLen || salt_len != kMasterSaltLen) return fail("master key must be 16 bytes, salt 14");
  if (!keys.derive_from(key, salt)) return fail("the key derivation failed (crypto library)");
  return true;
}

}  // namespace

size_t rtp_header_len(const uint8_t* p, size_t len) {
  if (len < 12) return 0;
  size_t n = 12 + 4 * size_t(p[0] & 0x0f);  // CC: number of CSRCs
  if (n > len) return 0;
  if (p[0] & 0x10) {  // X: a header extension follows (RFC 3550 §5.3.1)
    if (n + 4 > len) return 0;
    n += 4 + 4 * (size_t(p[n + 2]) << 8 | p[n + 3]);  // its length in 32-bit words
    if (n > len) return 0;
  }
  return n;
}

// ================================================================ Sender

bool Sender::set_keys(uint16_t profile, const uint8_t* key, size_t key_len, const uint8_t* salt, size_t salt_len,
                      std::string* error) {
  clear();
  return keys_for(keys_, profile, key, key_len, salt, salt_len, error);
}

void Sender::clear() {
  keys_.wipe();
  rtp_.clear();
  rtcp_.clear();
}

Status Sender::rtp_index(const uint8_t* p, size_t header_len, size_t total_len, uint32_t& ssrc, uint64_t& index,
                         Stream*& s) {
  if (!ready()) return Status::NoKeys;
  if (header_len < 12) return Status::TooShort;
  if (p[0] >> 6 != 2) return Status::NotVersion2;
  if (rtp_header_len(p, header_len) != header_len) return Status::BadHeader;

  const uint16_t seq = uint16_t(p[2] << 8 | p[3]);
  ssrc = be32(p + 8);
  s = find(rtp_, ssrc);
  IndexWindow fresh;
  const IndexWindow& w = s ? s->window : fresh;
  if (!s && rtp_.size() >= kMaxStreams) return Status::TooManyStreams;
  (void)total_len;

  // The sender works out the index exactly like the receiver will: the
  // sequence number it chose, and its own count of wraps.
  if (!w.estimate(seq, index)) return Status::TooOld;
  if (index > kMaxRtpIndex) return Status::IndexExhausted;
  switch (w.check(index)) {
    case IndexWindow::Check::New: break;
    case IndexWindow::Check::Duplicate: return Status::Replayed;  // would reuse a keystream
    case IndexWindow::Check::TooOld: return Status::TooOld;
  }
  return Status::Ok;
}

void Sender::rtp_accept(Stream* s, uint32_t ssrc, uint64_t index) {
  if (!s) {
    rtp_.push_back({ssrc, IndexWindow()});
    s = &rtp_.back();
  }
  s->window.accept(index);
}

Status Sender::protect_rtp(uint8_t* p, size_t& len, size_t capacity, PacketInfo* info) {
  if (!ready()) return Status::NoKeys;
  if (len < 12) return Status::TooShort;
  if (p[0] >> 6 != 2) return Status::NotVersion2;
  size_t hdr = rtp_header_len(p, len);
  if (hdr == 0) return Status::BadHeader;
  if (capacity < len + kRtpOverhead) return Status::NoRoom;

  uint32_t ssrc;
  uint64_t index;
  Stream* s;
  Status st = rtp_index(p, hdr, len, ssrc, index, s);
  if (st != Status::Ok) return st;

  uint8_t iv[16];
  make_iv(keys_.rtp_salt, ssrc, index, iv);
  if (!aes_cm_xor(keys_.rtp_cipher, iv, p + hdr, p + hdr, len - hdr)) return Status::CryptoError;

  uint8_t roc[4];
  put_be32(roc, uint32_t(index >> 16));
  Sha1::Digest tag = keys_.rtp_auth.mac(p, len, roc, sizeof roc);  // header + ENCRYPTED payload + ROC
  std::memcpy(p + len, tag.data(), kAuthTagLen);
  len += kRtpOverhead;

  rtp_accept(s, ssrc, index);
  if (info) *info = {ssrc, index, true};
  return Status::Ok;
}

Status Sender::protect_rtp_gather(const uint8_t* header, size_t header_len, const Piece* pieces, size_t count,
                                  uint8_t* out, size_t capacity, size_t& out_len, PacketInfo* info) {
  size_t payload = 0;
  for (size_t i = 0; i < count; i++) payload += pieces[i].size;
  const size_t len = header_len + payload;
  if (capacity < len + kRtpOverhead) return Status::NoRoom;

  uint32_t ssrc;
  uint64_t index;
  Stream* s;
  Status st = rtp_index(header, header_len, len, ssrc, index, s);
  if (st != Status::Ok) return st;

  std::memcpy(out, header, header_len);  // the header travels in the clear
  uint8_t iv[16];
  make_iv(keys_.rtp_salt, ssrc, index, iv);
  AesCmStream ks(keys_.rtp_cipher, iv);
  size_t at = header_len;
  for (size_t i = 0; i < count; i++) {
    // Read from the piece, write ciphertext into the packet: one pass.
    if (!ks.xor_into(pieces[i].data, out + at, pieces[i].size)) return Status::CryptoError;
    at += pieces[i].size;
  }

  uint8_t roc[4];
  put_be32(roc, uint32_t(index >> 16));
  Sha1::Digest tag = keys_.rtp_auth.mac(out, len, roc, sizeof roc);
  std::memcpy(out + len, tag.data(), kAuthTagLen);
  out_len = len + kRtpOverhead;

  rtp_accept(s, ssrc, index);
  if (info) *info = {ssrc, index, true};
  return Status::Ok;
}

Status Sender::protect_rtcp(uint8_t* p, size_t& len, size_t capacity, PacketInfo* info) {
  if (!ready()) return Status::NoKeys;
  if (len < 8) return Status::TooShort;
  if (p[0] >> 6 != 2) return Status::NotVersion2;
  if (capacity < len + kRtcpOverhead) return Status::NoRoom;

  const uint32_t ssrc = be32(p + 4);  // the sender of the first RTCP packet of the compound
  Stream* s = find(rtcp_, ssrc);
  if (!s && rtcp_.size() >= kMaxStreams) return Status::TooManyStreams;
  // RFC 3711 §3.4: the first SRTCP index is 0, then + 1 per packet. (libsrtp
  // 2.x, and the Chrome we captured, starts at 1; a receiver takes either.)
  uint64_t index = s && s->window.started() ? s->window.highest() + 1 : 0;
  if (index > kMaxRtcpIndex) return Status::IndexExhausted;

  uint8_t iv[16];
  make_iv(keys_.rtcp_salt, ssrc, index, iv);
  if (!aes_cm_xor(keys_.rtcp_cipher, iv, p + 8, p + 8, len - 8)) return Status::CryptoError;
  put_be32(p + len, 0x80000000u | uint32_t(index));  // E = 1: encrypted
  len += 4;
  Sha1::Digest tag = keys_.rtcp_auth.mac(p, len, nullptr, 0);  // everything so far, E + index included
  std::memcpy(p + len, tag.data(), kAuthTagLen);
  len += kAuthTagLen;

  if (!s) {
    rtcp_.push_back({ssrc, IndexWindow()});
    s = &rtcp_.back();
  }
  s->window.accept(index);
  if (info) *info = {ssrc, index, true};
  return Status::Ok;
}

Status Sender::protect_rtp(Bytes& packet, PacketInfo* info) {
  size_t len = packet.size();
  packet.resize(len + kRtpOverhead);
  Status st = protect_rtp(packet.data(), len, packet.size(), info);
  packet.resize(len);  // unchanged size on failure
  return st;
}

Status Sender::protect_rtcp(Bytes& packet, PacketInfo* info) {
  size_t len = packet.size();
  packet.resize(len + kRtcpOverhead);
  Status st = protect_rtcp(packet.data(), len, packet.size(), info);
  packet.resize(len);
  return st;
}

// ================================================================ Receiver

bool Receiver::set_keys(uint16_t profile, const uint8_t* key, size_t key_len, const uint8_t* salt, size_t salt_len,
                        std::string* error) {
  clear();
  return keys_for(keys_, profile, key, key_len, salt, salt_len, error);
}

void Receiver::clear() {
  keys_.wipe();
  rtp_.clear();
  rtcp_.clear();
}

uint32_t Receiver::roc(uint32_t ssrc) const {
  for (const Stream& s : rtp_)
    if (s.ssrc == ssrc) return s.window.roc();
  return 0;
}

Status Receiver::unprotect_rtp(uint8_t* p, size_t& len, PacketInfo* info) {
  if (!ready()) return Status::NoKeys;
  if (len < 12 + kRtpOverhead) return Status::TooShort;
  if (p[0] >> 6 != 2) return Status::NotVersion2;
  const size_t body = len - kRtpOverhead;  // header + encrypted payload
  size_t hdr = rtp_header_len(p, body);
  if (hdr == 0) return Status::BadHeader;

  // 1. the stream, 2. the index
  const uint16_t seq = uint16_t(p[2] << 8 | p[3]);
  const uint32_t ssrc = be32(p + 8);
  Stream* s = find(rtp_, ssrc);
  if (!s && rtp_.size() >= kMaxStreams) return Status::TooManyStreams;
  IndexWindow fresh;
  const IndexWindow& w = s ? s->window : fresh;
  uint64_t index;
  if (!w.estimate(seq, index)) return Status::TooOld;
  if (index > kMaxRtpIndex) return Status::IndexExhausted;

  // 3. replay check — cheap, before any crypto
  switch (w.check(index)) {
    case IndexWindow::Check::New: break;
    case IndexWindow::Check::Duplicate: return Status::Replayed;
    case IndexWindow::Check::TooOld: return Status::TooOld;
  }

  // 4. the tag, over header + encrypted payload + the ROC we guessed
  uint8_t roc[4];
  put_be32(roc, uint32_t(index >> 16));
  Sha1::Digest want = keys_.rtp_auth.mac(p, body, roc, sizeof roc);
  if (!tags_equal(want.data(), p + body, kAuthTagLen)) return Status::AuthFailed;

  // 5. decrypt
  uint8_t iv[16];
  make_iv(keys_.rtp_salt, ssrc, index, iv);
  if (!aes_cm_xor(keys_.rtp_cipher, iv, p + hdr, p + hdr, body - hdr)) return Status::CryptoError;

  // 6. remember: a new stream only now, for an authentic packet
  if (!s) {
    rtp_.push_back({ssrc, IndexWindow()});
    s = &rtp_.back();
  }
  s->window.accept(index);
  len = body;
  if (info) *info = {ssrc, index, true};
  return Status::Ok;
}

Status Receiver::unprotect_rtcp(uint8_t* p, size_t& len, PacketInfo* info) {
  if (!ready()) return Status::NoKeys;
  if (len < 8 + kRtcpOverhead) return Status::TooShort;
  if (p[0] >> 6 != 2) return Status::NotVersion2;
  const size_t signed_len = len - kAuthTagLen;  // RTCP + E + index
  const size_t rtcp_len = signed_len - 4;
  const uint32_t e_index = be32(p + rtcp_len);
  const bool encrypted = e_index >> 31;
  const uint64_t index = e_index & kMaxRtcpIndex;
  const uint32_t ssrc = be32(p + 4);

  Stream* s = find(rtcp_, ssrc);
  if (!s && rtcp_.size() >= kMaxStreams) return Status::TooManyStreams;
  if (s) {
    switch (s->window.check(index)) {
      case IndexWindow::Check::New: break;
      case IndexWindow::Check::Duplicate: return Status::Replayed;
      case IndexWindow::Check::TooOld: return Status::TooOld;
    }
  }

  Sha1::Digest want = keys_.rtcp_auth.mac(p, signed_len, nullptr, 0);
  if (!tags_equal(want.data(), p + signed_len, kAuthTagLen)) return Status::AuthFailed;

  if (encrypted) {  // E = 0 is allowed by RFC 3711 (authenticated only); WebRTC always encrypts
    uint8_t iv[16];
    make_iv(keys_.rtcp_salt, ssrc, index, iv);
    if (!aes_cm_xor(keys_.rtcp_cipher, iv, p + 8, p + 8, rtcp_len - 8)) return Status::CryptoError;
  }
  if (!s) {
    rtcp_.push_back({ssrc, IndexWindow()});
    s = &rtcp_.back();
  }
  s->window.accept(index);
  len = rtcp_len;
  if (info) *info = {ssrc, index, encrypted};
  return Status::Ok;
}

Status Receiver::unprotect_rtp(Bytes& packet, PacketInfo* info) {
  size_t len = packet.size();
  Status st = unprotect_rtp(packet.data(), len, info);
  packet.resize(len);
  return st;
}

Status Receiver::unprotect_rtcp(Bytes& packet, PacketInfo* info) {
  size_t len = packet.size();
  Status st = unprotect_rtcp(packet.data(), len, info);
  packet.resize(len);
  return st;
}

}  // namespace wr::srtp
