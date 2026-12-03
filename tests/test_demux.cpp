// Step 18 — which protocol is this packet? (RFC 7983 §7, RFC 5761 §4)

#include <string>

#include "core/bytes.h"
#include "ice/demux.h"
#include "test.h"

using namespace wr;
using ice::classify;
using ice::PacketKind;

// A packet of `len` bytes that starts with b0, b1; the rest is zero.
static PacketKind kind_of(uint8_t b0, uint8_t b1 = 0, size_t len = 64) {
  Bytes p(len, 0);
  if (len > 0) p[0] = b0;
  if (len > 1) p[1] = b1;
  return classify(p.data(), p.size());
}

TEST(demux_first_byte_ranges_of_rfc7983) {
  // Every edge of every range in the table of RFC 7983 §7.
  CHECK(kind_of(0) == PacketKind::Stun);
  CHECK(kind_of(3) == PacketKind::Stun);
  CHECK(kind_of(4) == PacketKind::Unknown);
  CHECK(kind_of(16) == PacketKind::Unknown);  // ZRTP: not part of WebRTC
  CHECK(kind_of(19) == PacketKind::Unknown);
  CHECK(kind_of(20) == PacketKind::Dtls);     // change-cipher-spec
  CHECK(kind_of(22) == PacketKind::Dtls);     // handshake
  CHECK(kind_of(63) == PacketKind::Dtls);
  CHECK(kind_of(64) == PacketKind::Unknown);  // TURN channel data: only seen by a TURN client
  CHECK(kind_of(79) == PacketKind::Unknown);
  CHECK(kind_of(127) == PacketKind::Unknown);
  CHECK(kind_of(128) == PacketKind::Rtp);     // version 2, no padding, no extension, no CSRC
  CHECK(kind_of(191) == PacketKind::Rtp);
  CHECK(kind_of(192) == PacketKind::Unknown);
  CHECK(kind_of(255) == PacketKind::Unknown);
}

TEST(demux_rtp_and_rtcp_differ_in_the_second_byte) {
  // RFC 5761 §4: 192..223 in the second byte is an RTCP packet type.
  CHECK(kind_of(0x80, 96) == PacketKind::Rtp);    // payload type 96, no marker
  CHECK(kind_of(0x80, 191) == PacketKind::Rtp);   // marker + payload type 63
  CHECK(kind_of(0x80, 192) == PacketKind::Rtcp);
  CHECK(kind_of(0x80, 200) == PacketKind::Rtcp);  // sender report
  CHECK(kind_of(0x81, 206) == PacketKind::Rtcp);  // payload feedback (PLI), count 1
  CHECK(kind_of(0x80, 223) == PacketKind::Rtcp);
  CHECK(kind_of(0x80, 224) == PacketKind::Rtp);   // marker + payload type 96: last packet of a frame
  // The price of sharing: payload types 64..95 with the marker bit would look
  // like RTCP. That is why no SDP ever assigns them.
  CHECK(kind_of(0x80, 0x80 | 72) == PacketKind::Rtcp);
}

TEST(demux_too_short_for_its_protocol_is_unknown) {
  CHECK(classify(nullptr, 0) == PacketKind::Unknown);
  CHECK(kind_of(0, 1, 19) == PacketKind::Unknown);     // STUN header is 20 bytes
  CHECK(kind_of(0, 1, 20) == PacketKind::Stun);
  CHECK(kind_of(22, 0xfe, 12) == PacketKind::Unknown);  // DTLS record header is 13
  CHECK(kind_of(22, 0xfe, 13) == PacketKind::Dtls);
  CHECK(kind_of(0x80, 96, 11) == PacketKind::Unknown);  // RTP header is 12
  CHECK(kind_of(0x80, 96, 12) == PacketKind::Rtp);
  CHECK(kind_of(0x80, 201, 7) == PacketKind::Unknown);  // RTCP header + SSRC is 8
  CHECK(kind_of(0x80, 201, 8) == PacketKind::Rtcp);
  CHECK(kind_of(0x80, 0, 1) == PacketKind::Unknown);    // RTP or RTCP? one byte cannot say
}

TEST(demux_describes_real_headers) {
  // The start of a DTLS ClientHello as Chrome sends it: a handshake record
  // (22), record version DTLS 1.0 (feff), epoch 0, sequence 0, 157 bytes of
  // fragment; the fragment starts with message type 1 = ClientHello.
  Bytes hello = from_hex("16feff0000000000000000009d0100009100000000000000");
  CHECK_EQ(ice::describe_packet(hello.data(), hello.size()),
           std::string("DTLS handshake ClientHello, record version DTLS 1.0, epoch 0, 24 bytes"));
  // After the handshake the epoch is 1 and the content is encrypted: the
  // message type is no longer readable, so it is not printed.
  Bytes finished = from_hex("16fefd000100000000000000280102030405060708");
  CHECK_EQ(ice::describe_packet(finished.data(), finished.size()),
           std::string("DTLS handshake, record version DTLS 1.2, epoch 1, 21 bytes"));

  Bytes rtp = from_hex("80e0123412345678deadbeef");
  CHECK_EQ(ice::describe_packet(rtp.data(), rtp.size()),
           std::string("RTP pt=96 seq=4660 ts=305419896 ssrc=0xdeadbeef marker, 12 bytes"));
  Bytes rr = from_hex("80c90001deadbeef");
  CHECK_EQ(ice::describe_packet(rr.data(), rr.size()), std::string("RTCP RR (201), 8 bytes"));
  Bytes pli = from_hex("81ce0002deadbeef12345678");
  CHECK_EQ(ice::describe_packet(pli.data(), pli.size()), std::string("RTCP PSFB (206), 12 bytes"));
  Bytes junk = from_hex("4a00");
  CHECK_EQ(ice::describe_packet(junk.data(), junk.size()), std::string("unknown (first byte 74), 2 bytes"));
}
