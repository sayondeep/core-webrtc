// rtp/rtp.h — the RTP header (RFC 3550 §5.1), Step 30b.
//
// Every media packet starts with 12 bytes:
//
//    0                   1                   2                   3
//    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |V=2|P|X|  CC   |M|     PT      |       sequence number         |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |                           timestamp                           |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |           synchronization source (SSRC) identifier            |
//   +=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+
//   |            contributing sources (CSRC), CC x 4 bytes          |   (CC = 0 for us)
//   |            header extension, if X                             |   (B1: mid, TWCC ...)
//
//   V   version, always 2
//   P   padding at the end (we never pad; B1 uses it for bandwidth probes)
//   M   MARKER: for video, the last packet of a frame — "you have it all, decode"
//   PT  payload type: the number the SDP gave the codec (a=rtpmap:96 H264/90000)
//   sequence number  + 1 per packet, wraps at 65535. Loss and reordering show
//                    here; NACK (Step 34) names packets by it; SRTP's index
//                    is built from it (Step 22). Starts at a RANDOM value
//                    (RFC 3550 §5.1: makes known-plaintext attacks harder).
//   timestamp  WHEN the content was sampled, on the codec's clock: 90 kHz for
//              video (RFC 6184 §5.1), 48 kHz for Opus. The same for every
//              packet of one frame. Random start too.
//   SSRC       a random 32-bit name for this stream; all packets of one
//              stream carry it. SRTP keeps its state per SSRC.

#pragma once

#include <cstddef>
#include <cstdint>

namespace wr::rtp {

constexpr size_t kHeaderLen = 12;  // without CSRCs and extension

struct Header {
  bool marker = false;
  uint8_t payload_type = 0;  // 7 bits
  uint16_t sequence = 0;
  uint32_t timestamp = 0;
  uint32_t ssrc = 0;
};

// Writes the 12-byte header (V=2, no padding, no extension, no CSRCs).
void write_header(const Header& h, uint8_t out[kHeaderLen]);

// Reads a header. `payload_offset` is where the payload starts (after CSRCs
// and any extension); `payload_len` excludes padding. False if this is not a
// well-formed RTP packet.
bool parse_header(const uint8_t* p, size_t len, Header& h, size_t& payload_offset, size_t& payload_len);

// 32-bit and 16-bit counters wrap; "is a newer than b?" (RFC 1982 serial
// number arithmetic): a is newer if it is less than half the range ahead.
inline bool seq_newer(uint16_t a, uint16_t b) { return a != b && uint16_t(a - b) < 0x8000; }

}  // namespace wr::rtp
