// srtp/srtp.h — SRTP and SRTCP: encrypt and sign every media packet (Step 22).
//
// RFC 3711, profile SRTP_AES128_CM_HMAC_SHA1_80 (the one every WebRTC stack
// has, RFC 5764 §4.1.2; we offer only that one in use_srtp).
//
// SRTP PACKET (RFC 3711 §3.1)
//
//     +-------------------------+
//     | RTP header (+ CSRCs,    |  in the clear: the network and the receiver
//     | + header extension)     |  need SSRC and SEQ before they can decrypt
//     +-------------------------+
//     | payload (+ padding)     |  ENCRYPTED: AES-CM, same length as before
//     +-------------------------+
//     | tag, 10 bytes           |  HMAC-SHA1(auth key, header + encrypted payload + ROC),
//     +-------------------------+  the first 80 bits
//
//   IV = (salt * 2^16) XOR (SSRC * 2^64) XOR (index * 2^16)        (§4.1.1)
//
//         byte   0 ............ 3 4 ...... 7 8 .............. 13 14 15
//                |       session salt (14 bytes)                 | 00 00 |
//          XOR                    |  SSRC   |                    |       |
//          XOR                              | index (48 bits)    |       |
//
//   SSRC in the IV: two streams under one key (audio, video, RTX) never share
//   a keystream. Index (ROC + SEQ, srtp/replay.h): no packet of one stream does.
//   The ROC is authenticated but not sent: a receiver with the wrong ROC
//   computes a wrong tag and drops the packet instead of decrypting nonsense.
//
// SRTCP PACKET (RFC 3711 §3.4)
//
//     | first 8 bytes of RTCP (V P RC PT length SSRC) |  in the clear
//     | rest of the compound RTCP packet              |  ENCRYPTED
//     | E (1 bit) + SRTCP index (31 bits)             |  sent: RTCP has no sequence number
//     | tag, 10 bytes                                 |  over everything before it
//
//   An SRTCP packet is 14 bytes longer than its RTCP packet. Chrome's empty
//   receiver report: 8 bytes of RTCP + 4 + 10 = the 22 bytes seen in Step 21.
//
// ORDER ON RECEIVE (§3.3): find the stream (SSRC) -> work out the index ->
// replay check -> CHECK THE TAG -> only then decrypt -> only then remember the
// index. A packet that fails its tag changes nothing at all. The tag is
// compared in constant time, so the time taken does not tell an attacker how
// many leading bytes of a forged tag were right.
//
// ONE KEY SET PER DIRECTION: a Sender with the outgoing master key and salt,
// a Receiver with the incoming ones (dtls::Transport::srtp_outgoing /
// srtp_incoming). Each keeps per-SSRC state, created only for packets that
// were protected (Sender) or authenticated (Receiver) — never for a stranger.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "srtp/replay.h"
#include "srtp/session_keys.h"

namespace wr::srtp {

constexpr uint16_t kProfileAes128CmSha1_80 = 0x0001;  // RFC 5764 §4.1.2
constexpr size_t kRtpOverhead = kAuthTagLen;           // 10
constexpr size_t kRtcpOverhead = 4 + kAuthTagLen;      // 14: E + index, tag
constexpr size_t kMaxStreams = 32;                     // SSRCs per direction (audio, video, RTX, ...)
constexpr uint64_t kMaxRtpIndex = (uint64_t(1) << 48) - 1;
constexpr uint32_t kMaxRtcpIndex = 0x7fffffff;         // 31 bits

enum class Status {
  Ok,
  NoKeys,          // set_keys() not called or failed
  TooShort,        // shorter than a header (+ tag)
  NotVersion2,     // the first two bits are not 10: not RTP/RTCP
  BadHeader,       // CSRCs or header extension run past the packet
  NoRoom,          // protect: the buffer has no room for the tag
  AuthFailed,      // the tag does not match: forged, damaged, or wrong keys / ROC
  Replayed,        // this index was accepted (receiver) or used (sender) already
  TooOld,          // older than the replay window, or from before the stream began
  TooManyStreams,  // a new SSRC, but kMaxStreams are in use
  IndexExhausted,  // 2^48 RTP / 2^31 RTCP packets under one key: new keys needed
  CryptoError,     // the crypto library failed
};
const char* status_name(Status s);

// What a packet turned out to be — for logs and tests.
struct PacketInfo {
  uint32_t ssrc = 0;
  uint64_t index = 0;      // RTP: ROC * 65536 + SEQ; RTCP: the SRTCP index
  bool encrypted = true;   // RTCP: the E flag (RTP payloads are always encrypted)
};

// Step 30b — one piece of an RTP payload, wherever it lies in memory.
struct Piece {
  const uint8_t* data;
  size_t size;
};

// The RTP header length (fixed 12 + CSRCs + extension), or 0 if the packet is
// too short for what its header claims.
size_t rtp_header_len(const uint8_t* p, size_t len);

class Sender {
 public:
  // The outgoing master key and salt from DTLS. False (and why) for another
  // profile, wrong sizes, or a crypto failure. New keys start every stream anew.
  bool set_keys(uint16_t profile, const uint8_t* master_key, size_t key_len, const uint8_t* master_salt,
                size_t salt_len, std::string* error = nullptr);
  bool ready() const { return keys_.ready(); }
  void clear();

  // In place: len grows by kRtpOverhead / kRtcpOverhead; capacity is the size
  // of the buffer. On failure the packet is unchanged unless encryption
  // itself failed (CryptoError) — then do not send it.
  Status protect_rtp(uint8_t* packet, size_t& len, size_t capacity, PacketInfo* info = nullptr);
  Status protect_rtcp(uint8_t* packet, size_t& len, size_t capacity, PacketInfo* info = nullptr);
  Status protect_rtp(Bytes& packet, PacketInfo* info = nullptr);
  Status protect_rtcp(Bytes& packet, PacketInfo* info = nullptr);

  // Step 30b — ENCRYPT WHILE COPYING: build the packet in `out` and protect
  // it in one pass. The header is copied in the clear; each payload piece is
  // read once from wherever it lies (the shared frame, the packetiser's own
  // FU-A / STAP-A bytes) and written encrypted; then the tag. The same bytes
  // as copying the payload into `out` first and calling protect_rtp() on it,
  // without the second pass over the payload. The frame is never written to.
  Status protect_rtp_gather(const uint8_t* header, size_t header_len, const Piece* pieces, size_t count,
                            uint8_t* out, size_t capacity, size_t& out_len, PacketInfo* info = nullptr);

  size_t stream_count() const { return rtp_.size() + rtcp_.size(); }

 private:
  struct Stream {
    uint32_t ssrc;
    IndexWindow window;
  };
  // The checks and the index of an RTP packet about to be protected (both
  // protect_rtp and protect_rtp_gather): the header is parsed, nothing changes yet.
  Status rtp_index(const uint8_t* header, size_t header_len, size_t total_len, uint32_t& ssrc, uint64_t& index,
                   Stream*& stream);
  void rtp_accept(Stream* s, uint32_t ssrc, uint64_t index);
  SessionKeys keys_;
  std::vector<Stream> rtp_, rtcp_;
};

class Receiver {
 public:
  bool set_keys(uint16_t profile, const uint8_t* master_key, size_t key_len, const uint8_t* master_salt,
                size_t salt_len, std::string* error = nullptr);
  bool ready() const { return keys_.ready(); }
  void clear();

  // In place: on Ok the tag (and SRTCP's E + index) is removed and the payload
  // decrypted; len shrinks. On any other status the packet must be dropped. It
  // is unchanged, except after CryptoError (the library failed halfway through
  // decrypting): then part of the payload may already be plaintext.
  Status unprotect_rtp(uint8_t* packet, size_t& len, PacketInfo* info = nullptr);
  Status unprotect_rtcp(uint8_t* packet, size_t& len, PacketInfo* info = nullptr);
  Status unprotect_rtp(Bytes& packet, PacketInfo* info = nullptr);
  Status unprotect_rtcp(Bytes& packet, PacketInfo* info = nullptr);

  size_t stream_count() const { return rtp_.size() + rtcp_.size(); }
  // The rollover counter we hold for an SSRC (tests and logs); 0 if unknown.
  uint32_t roc(uint32_t ssrc) const;

 private:
  struct Stream {
    uint32_t ssrc;
    IndexWindow window;
  };
  SessionKeys keys_;
  std::vector<Stream> rtp_, rtcp_;
};

}  // namespace wr::srtp
