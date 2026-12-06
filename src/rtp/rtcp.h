// rtp/rtcp.h — RTCP, RTP's control protocol: the packets themselves (Step 32).
//
// RTP carries the media; RTCP carries REPORTS ABOUT the media (RFC 3550 §6).
// Both sides send them, about once a second, on the same port as RTP
// (rtcp-mux, RFC 5761: the second byte, 200-206, tells them apart) and
// encrypted as SRTCP (Step 22).
//
// EVERY RTCP PACKET starts with the same 4 bytes (RFC 3550 §6.4.1):
//
//    0                   1                   2                   3
//    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |V=2|P|  count  |      type     |            length             |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   count  : report blocks (SR, RR), chunks (SDES), sources (BYE),
//            or the feedback message type "FMT" (RTPFB, PSFB)
//   length : the packet's size in 32-bit words MINUS ONE (so 0 is legal: 4 bytes)
//
// and several of them travel together as one COMPOUND packet, one UDP
// datagram (RFC 3550 §6.1), which must begin with an SR or RR:
//
//   [ SR (or RR) ][ SDES CNAME ][ BYE, PLI, NACK ... ]
//
// THE TYPES we meet in WebRTC:
//
//   200 SR    Sender Report. "At wall-clock time T my RTP clock read X; I have
//             sent N packets, B payload bytes." T is an NTP timestamp:
//             64 bits, seconds since 1900 + a binary fraction (RFC 5905).
//             It ties the media's own clock to real time (lip sync: Step 40)
//             and is echoed back to measure the round trip (below).
//   201 RR    Receiver Report: only report blocks, from a source that sends nothing
//             (Chrome as a viewer sends RRs from SSRC 1).
//   202 SDES  Source description: CNAME, the name that groups an audio and a
//             video stream of the same sender (a=ssrc:... cname: in the SDP).
//   203 BYE   "This stream ends."
//   205 RTPFB transport feedback (RFC 4585): FMT 1 = NACK, resend these
//             packets (Step 34); FMT 15 = transport-wide congestion control
//             (TWCC, draft-holmer), bandwidth estimation (B1).
//   206 PSFB  payload-specific feedback: FMT 1 = PLI, "picture loss, send a
//             keyframe" (Step 33); FMT 4 = FIR (RFC 5104), a stronger
//             keyframe request; FMT 15 = application layer, REMB (old Chrome
//             bandwidth estimate).
//
// A REPORT BLOCK (24 bytes, in SR and RR) is a receiver's view of one stream:
//
//   | SSRC of the stream it is about                                    |
//   | fraction lost (8) | cumulative packets lost (24, signed)          |
//   | extended highest sequence number received (cycles << 16 | seq)    |
//   | interarrival jitter (in the stream's RTP clock units)             |
//   | LSR  last SR: the middle 32 bits of the NTP time in our last SR   |
//   | DLSR delay since that SR arrived, in 1/65536 s                    |
//
// ROUND-TRIP TIME without synchronised clocks (RFC 3550 §6.4.1): the
// receiver echoes our own clock (LSR) and says how long it held it (DLSR):
//
//     we:  SR, NTP time T1 ──────────►  viewer: arrived; waits DLSR
//     we:  RR arrives at A  ◄──────────         sends RR with LSR = T1, DLSR
//     RTT = A − LSR − DLSR       (all three in our clock: 1/65536 s units)
//
// Everything here is from the network, UNTRUSTED: lengths are checked
// against the datagram before anything is read.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::rtp::rtcp {

// Packet types (the second byte).
enum Type : uint8_t { kSR = 200, kRR = 201, kSDES = 202, kBYE = 203, kAPP = 204, kRTPFB = 205, kPSFB = 206, kXR = 207 };
// Feedback message types (the count field of RTPFB / PSFB).
constexpr uint8_t kFmtNack = 1, kFmtTwcc = 15;           // RTPFB
constexpr uint8_t kFmtPli = 1, kFmtFir = 4, kFmtAfb = 15;  // PSFB (AFB carries REMB)

// ---- NTP time -------------------------------------------------------------------------------------
// 64 bits: seconds since 1 January 1900 (upper 32), fraction of a second (lower 32).
constexpr uint64_t kNtpUnixOffset = 2208988800ULL;  // seconds from 1900 to 1970

uint64_t ntp_from_unix_us(int64_t unix_us);
int64_t unix_us_from_ntp(uint64_t ntp);
// The "compact" form used by LSR/DLSR: the middle 32 bits, 16.16 seconds.
inline uint32_t ntp_compact(uint64_t ntp) { return uint32_t(ntp >> 16); }
inline int64_t compact_to_us(uint32_t c) { return int64_t((uint64_t(c) * 1000000 + 32768) >> 16); }
inline uint32_t us_to_compact(int64_t us) { return uint32_t((uint64_t(us) << 16) / 1000000); }

// Our NTP clock: the steady platform clock (platform::now_us, the same one
// frames are stamped with), shifted ONCE to the calendar. It never jumps, so
// RTP and NTP times in our SRs stay in step even if the wall clock is set
// later (SNTP). On a board with no SNTP it reads 1970 + uptime: fine for RTT
// and lip sync, which only compare our own times.
uint64_t ntp_from_steady_us(int64_t steady_us);

// RTT from a report block: now, LSR, DLSR all compact. -1: no SR echoed yet
// (LSR = 0) or the result makes no sense (a report from the future).
int64_t rtt_us(uint32_t now_compact, uint32_t lsr, uint32_t dlsr);

// ---- the contents ---------------------------------------------------------------------------------
struct SenderInfo {
  uint64_t ntp = 0;
  uint32_t rtp_timestamp = 0;
  uint32_t packets = 0;  // RTP packets sent since the start (wraps)
  uint32_t octets = 0;   // RTP PAYLOAD bytes sent: no headers, no padding (wraps)
};

struct ReportBlock {
  uint32_t ssrc = 0;
  uint8_t fraction_lost = 0;    // lost / expected since the last report, × 256
  int32_t cumulative_lost = 0;  // 24 bits signed: duplicates can make it negative
  uint32_t highest_seq = 0;     // extended: wrap count << 16 | sequence
  uint32_t jitter = 0;          // RTP clock units (90 kHz for video: /90 = ms)
  uint32_t lsr = 0;
  uint32_t dlsr = 0;
};

struct Report {  // one SR or RR
  uint32_t ssrc = 0;  // the reporter
  bool has_sender_info = false;  // SR
  SenderInfo sender;
  std::vector<ReportBlock> blocks;
};

struct Feedback {  // one RTPFB or PSFB
  uint8_t type = 0;  // kRTPFB or kPSFB
  uint8_t fmt = 0;
  uint32_t sender_ssrc = 0;
  uint32_t media_ssrc = 0;     // the stream it is about (0 in a FIR: see `fir`)
  std::vector<uint16_t> nack;  // NACK: every sequence number asked for
  // FIR (RFC 5104 §4.3.1): one entry per stream asked, (its SSRC, a sequence
  // number). The number goes up by one per NEW request; a repeat of the same
  // number (RTCP may be resent) must not cause a second keyframe.
  std::vector<std::pair<uint32_t, uint8_t>> fir;
};

struct Compound {
  std::vector<Report> reports;
  std::vector<std::pair<uint32_t, std::string>> cnames;  // SDES: (SSRC, CNAME)
  std::vector<uint32_t> byes;
  std::vector<Feedback> feedback;
  int other = 0;    // APP, XR, unknown types: skipped by their length
  int packets = 0;  // how many RTCP packets the datagram held
};

// The whole datagram, or false (and *error says where it went wrong). A
// datagram that is not a valid sequence of RTCP packets is dropped as a whole
// (RFC 3550 A.2): one bad length means the rest cannot be trusted either.
bool parse(const uint8_t* p, size_t len, Compound& out, std::string* error = nullptr);

// "SR from 0x1234 (1 report) + SDES + BYE", for logs. Never fails.
std::string describe(const uint8_t* p, size_t len);

// ---- writers: each APPENDS one RTCP packet to `out` ------------------------------------------------
void write_sr(Bytes& out, uint32_t ssrc, const SenderInfo& info, const std::vector<ReportBlock>& blocks = {});
void write_rr(Bytes& out, uint32_t ssrc, const std::vector<ReportBlock>& blocks = {});
void write_sdes_cname(Bytes& out, uint32_t ssrc, const std::string& cname);  // cname: at most 255 bytes
void write_bye(Bytes& out, uint32_t ssrc);
void write_pli(Bytes& out, uint32_t sender_ssrc, uint32_t media_ssrc);
void write_fir(Bytes& out, uint32_t sender_ssrc, uint32_t media_ssrc, uint8_t seq);  // Step 33
// Packs the sequence numbers into (PID, BLP) pairs: PID + a bitmask of the 16 after it.
void write_nack(Bytes& out, uint32_t sender_ssrc, uint32_t media_ssrc, const std::vector<uint16_t>& seqs);

}  // namespace wr::rtp::rtcp
