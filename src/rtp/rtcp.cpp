// rtp/rtcp.cpp — see rtcp.h. Step 32.

#include "rtp/rtcp.h"

#include <chrono>
#include <cstdio>

#include "platform/platform.h"

namespace wr::rtp::rtcp {

namespace {

void put16(Bytes& o, uint16_t v) {
  o.push_back(uint8_t(v >> 8));
  o.push_back(uint8_t(v));
}
void put32(Bytes& o, uint32_t v) {
  put16(o, uint16_t(v >> 16));
  put16(o, uint16_t(v));
}
uint16_t get16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// The common header. `bytes` = the whole packet's size, a multiple of 4.
void put_header(Bytes& o, uint8_t count, uint8_t type, size_t bytes) {
  o.push_back(uint8_t(0x80 | (count & 0x1f)));  // V=2, P=0
  o.push_back(type);
  put16(o, uint16_t(bytes / 4 - 1));  // 32-bit words minus one
}

void put_block(Bytes& o, const ReportBlock& b) {
  put32(o, b.ssrc);
  // 24-bit two's complement, clamped (RFC 3550 §6.4.1: "clamped at 0x7fffff
  // for positive loss or 0x800000 for negative loss").
  int32_t lost = b.cumulative_lost > 0x7fffff ? 0x7fffff : b.cumulative_lost < -0x800000 ? -0x800000 : b.cumulative_lost;
  put32(o, uint32_t(b.fraction_lost) << 24 | (uint32_t(lost) & 0xffffff));
  put32(o, b.highest_seq);
  put32(o, b.jitter);
  put32(o, b.lsr);
  put32(o, b.dlsr);
}

ReportBlock get_block(const uint8_t* p) {
  ReportBlock b;
  b.ssrc = get32(p);
  b.fraction_lost = p[4];
  uint32_t lost = get32(p + 4) & 0xffffff;
  b.cumulative_lost = (lost & 0x800000) ? int32_t(lost) - 0x1000000 : int32_t(lost);  // sign-extend 24 bits
  b.highest_seq = get32(p + 8);
  b.jitter = get32(p + 12);
  b.lsr = get32(p + 16);
  b.dlsr = get32(p + 20);
  return b;
}

constexpr size_t kBlockLen = 24;
constexpr size_t kMaxBlocks = 31;  // the 5-bit count

bool fail(std::string* error, const std::string& why) {
  if (error) *error = why;
  return false;
}

}  // namespace

// ---- NTP ------------------------------------------------------------------------------------------

uint64_t ntp_from_unix_us(int64_t unix_us) {
  uint64_t us = uint64_t(unix_us);
  uint64_t seconds = us / 1000000 + kNtpUnixOffset;
  uint64_t fraction = ((us % 1000000) << 32) / 1000000;  // 1 µs ≈ 4295 fraction units
  return seconds << 32 | fraction;
}

int64_t unix_us_from_ntp(uint64_t ntp) {
  int64_t seconds = int64_t(ntp >> 32) - int64_t(kNtpUnixOffset);
  uint64_t fraction = ntp & 0xffffffffULL;
  return seconds * 1000000 + int64_t((fraction * 1000000 + 0x80000000ULL) >> 32);
}

uint64_t ntp_from_steady_us(int64_t steady_us) {
  // Measured once: how far the calendar is ahead of the steady clock.
  static const int64_t offset = [] {
    int64_t wall = std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
    return wall - platform::now_us();
  }();
  return ntp_from_unix_us(steady_us + offset);
}

int64_t rtt_us(uint32_t now_compact, uint32_t lsr, uint32_t dlsr) {
  if (lsr == 0) return -1;  // "If no SR has been received yet, the field is set to zero"
  // Unsigned 32-bit arithmetic: correct across the wrap (every 18.2 hours).
  int32_t d = int32_t(now_compact - lsr - dlsr);
  if (d < 0) {
    // The three are rounded to 1/65536 s (15 µs): on loopback the result can
    // land a tick or two below zero. More than 1 ms below: nonsense, dropped.
    return d > -66 ? 0 : -1;
  }
  return compact_to_us(uint32_t(d));
}

// ---- writers --------------------------------------------------------------------------------------

void write_sr(Bytes& out, uint32_t ssrc, const SenderInfo& info, const std::vector<ReportBlock>& blocks) {
  size_t n = blocks.size() < kMaxBlocks ? blocks.size() : kMaxBlocks;
  put_header(out, uint8_t(n), kSR, 4 + 4 + 20 + n * kBlockLen);
  put32(out, ssrc);
  put32(out, uint32_t(info.ntp >> 32));
  put32(out, uint32_t(info.ntp));
  put32(out, info.rtp_timestamp);
  put32(out, info.packets);
  put32(out, info.octets);
  for (size_t i = 0; i < n; i++) put_block(out, blocks[i]);
}

void write_rr(Bytes& out, uint32_t ssrc, const std::vector<ReportBlock>& blocks) {
  size_t n = blocks.size() < kMaxBlocks ? blocks.size() : kMaxBlocks;
  put_header(out, uint8_t(n), kRR, 4 + 4 + n * kBlockLen);
  put32(out, ssrc);
  for (size_t i = 0; i < n; i++) put_block(out, blocks[i]);
}

void write_sdes_cname(Bytes& out, uint32_t ssrc, const std::string& cname) {
  // One chunk: SSRC, item CNAME (type 1, length, text), then the END item (a
  // zero byte) and more zeros up to the next 32-bit boundary — at least one.
  size_t len = cname.size() < 255 ? cname.size() : 255;
  size_t chunk = 4 + 2 + len;
  size_t padded = (chunk + 1 + 3) / 4 * 4;
  put_header(out, 1, kSDES, 4 + padded);
  put32(out, ssrc);
  out.push_back(1);  // CNAME
  out.push_back(uint8_t(len));
  out.insert(out.end(), cname.begin(), cname.begin() + long(len));
  out.insert(out.end(), padded - chunk, 0);
}

void write_bye(Bytes& out, uint32_t ssrc) {
  put_header(out, 1, kBYE, 8);
  put32(out, ssrc);
}

void write_pli(Bytes& out, uint32_t sender_ssrc, uint32_t media_ssrc) {
  put_header(out, kFmtPli, kPSFB, 12);  // no FCI: the request is the whole message
  put32(out, sender_ssrc);
  put32(out, media_ssrc);
}

void write_fir(Bytes& out, uint32_t sender_ssrc, uint32_t media_ssrc, uint8_t seq) {
  // The header's media SSRC is 0: the streams asked are in the FCI entries.
  put_header(out, kFmtFir, kPSFB, 12 + 8);
  put32(out, sender_ssrc);
  put32(out, 0);
  put32(out, media_ssrc);
  out.push_back(seq);
  out.insert(out.end(), 3, 0);  // reserved
}

void write_nack(Bytes& out, uint32_t sender_ssrc, uint32_t media_ssrc, const std::vector<uint16_t>& seqs) {
  // Generic NACK (RFC 4585 §6.2.1): pairs of PID (a lost packet) and BLP (bit i
  // set = PID + i + 1 lost too). Ten lost in a row cost 4 bytes, not 20.
  std::vector<std::pair<uint16_t, uint16_t>> pairs;
  for (uint16_t s : seqs) {
    if (!pairs.empty()) {
      uint16_t d = uint16_t(s - pairs.back().first);
      if (d == 0) continue;
      if (d <= 16) {
        pairs.back().second = uint16_t(pairs.back().second | (1u << (d - 1)));
        continue;
      }
    }
    pairs.push_back({s, 0});
  }
  put_header(out, kFmtNack, kRTPFB, 12 + 4 * pairs.size());
  put32(out, sender_ssrc);
  put32(out, media_ssrc);
  for (auto& pr : pairs) {
    put16(out, pr.first);
    put16(out, pr.second);
  }
}

// ---- parser ---------------------------------------------------------------------------------------

bool parse(const uint8_t* p, size_t len, Compound& out, std::string* error) {
  out = Compound{};
  if (len == 0) return fail(error, "empty");
  size_t at = 0;
  while (at < len) {
    char where[48];
    std::snprintf(where, sizeof where, "packet %d at byte %zu: ", out.packets + 1, at);
    if (len - at < 4) return fail(error, std::string(where) + "fewer than 4 bytes left");
    const uint8_t* h = p + at;
    if ((h[0] >> 6) != 2) return fail(error, std::string(where) + "version is not 2");
    const bool padding = h[0] & 0x20;
    const uint8_t count = h[0] & 0x1f;
    const uint8_t type = h[1];
    const size_t n = 4 * (size_t(get16(h + 2)) + 1);
    if (n > len - at) return fail(error, std::string(where) + "its length runs past the datagram");
    size_t blen = n - 4;  // the body after the 4-byte header
    if (padding) {
      // Only the LAST packet of a compound may be padded (RFC 3550 §6.4.1);
      // its last byte says how many bytes of padding, itself included.
      if (at + n != len) return fail(error, std::string(where) + "padding on a packet that is not the last");
      uint8_t pad = h[n - 1];
      if (pad == 0 || pad > blen) return fail(error, std::string(where) + "bad padding length");
      blen -= pad;
    }
    const uint8_t* b = h + 4;

    if (type == kSR || type == kRR) {
      size_t need = 4 + (type == kSR ? 20 : 0) + count * kBlockLen;
      if (blen < need) return fail(error, std::string(where) + "too short for its report blocks");
      Report r;
      r.ssrc = get32(b);
      const uint8_t* q = b + 4;
      if (type == kSR) {
        r.has_sender_info = true;
        r.sender.ntp = uint64_t(get32(q)) << 32 | get32(q + 4);
        r.sender.rtp_timestamp = get32(q + 8);
        r.sender.packets = get32(q + 12);
        r.sender.octets = get32(q + 16);
        q += 20;
      }
      for (uint8_t i = 0; i < count; i++, q += kBlockLen) r.blocks.push_back(get_block(q));
      out.reports.push_back(std::move(r));  // anything after the blocks: profile extensions, ignored
    } else if (type == kSDES) {
      size_t pos = 0;
      for (uint8_t c = 0; c < count; c++) {
        if (blen - pos < 4) return fail(error, std::string(where) + "SDES chunk cut short");
        uint32_t ssrc = get32(b + pos);
        pos += 4;
        for (;;) {
          if (pos >= blen) return fail(error, std::string(where) + "SDES chunk without an END item");
          uint8_t item = b[pos];
          if (item == 0) {  // END, then zeros to the next 32-bit boundary
            pos = (pos + 1 + 3) / 4 * 4;
            if (pos > blen) return fail(error, std::string(where) + "SDES padding runs past the packet");
            break;
          }
          if (blen - pos < 2 || blen - pos - 2 < b[pos + 1]) return fail(error, std::string(where) + "SDES item runs past the packet");
          uint8_t ilen = b[pos + 1];
          if (item == 1) out.cnames.push_back({ssrc, std::string(reinterpret_cast<const char*>(b + pos + 2), ilen)});
          pos += 2 + ilen;  // NAME, EMAIL, TOOL ...: skipped
        }
      }
    } else if (type == kBYE) {
      if (blen < size_t(count) * 4) return fail(error, std::string(where) + "BYE too short for its sources");
      for (uint8_t i = 0; i < count; i++) out.byes.push_back(get32(b + 4 * i));  // a reason may follow: ignored
    } else if (type == kRTPFB || type == kPSFB) {
      if (blen < 8) return fail(error, std::string(where) + "feedback message shorter than its two SSRCs");
      Feedback f;
      f.type = type;
      f.fmt = count;
      f.sender_ssrc = get32(b);
      f.media_ssrc = get32(b + 4);
      if (type == kRTPFB && count == kFmtNack) {
        for (size_t q = 8; q + 4 <= blen; q += 4) {
          uint16_t pid = get16(b + q), blp = get16(b + q + 2);
          f.nack.push_back(pid);
          for (int i = 0; i < 16; i++)
            if (blp & (1u << i)) f.nack.push_back(uint16_t(pid + i + 1));
        }
      }
      if (type == kPSFB && count == kFmtFir)
        for (size_t q = 8; q + 8 <= blen; q += 8) f.fir.push_back({get32(b + q), b[q + 4]});
      out.feedback.push_back(std::move(f));
    } else {
      out.other++;  // APP, XR, a type from the future: its length lets us step over it
    }
    out.packets++;
    at += n;
  }
  return true;
}

std::string describe(const uint8_t* p, size_t len) {
  // A walk over the headers in order (parse() groups by type and loses it).
  std::string out;
  size_t at = 0;
  while (at + 4 <= len) {
    uint8_t count = p[at] & 0x1f, type = p[at + 1];
    size_t n = 4 * (size_t(get16(p + at + 2)) + 1);
    uint32_t ssrc = at + 8 <= len ? get32(p + at + 4) : 0;
    const char* name = type == kSR     ? "SR"
                       : type == kRR   ? "RR"
                       : type == kSDES ? "SDES"
                       : type == kBYE  ? "BYE"
                       : type == kXR   ? "XR"
                       : type == kRTPFB ? (count == kFmtNack ? "NACK" : count == kFmtTwcc ? "TWCC" : "RTPFB")
                       : type == kPSFB  ? (count == kFmtPli ? "PLI" : count == kFmtFir ? "FIR" : count == kFmtAfb ? "REMB/AFB" : "PSFB")
                                       : nullptr;
    char buf[80];
    if (name) std::snprintf(buf, sizeof buf, "%s from 0x%08x", name, unsigned(ssrc));
    else std::snprintf(buf, sizeof buf, "type %u from 0x%08x", unsigned(type), unsigned(ssrc));
    if (!out.empty()) out += " + ";
    out += buf;
    if (type == kSR || type == kRR) out += " (" + std::to_string(count) + (count == 1 ? " report)" : " reports)");
    if (n > len - at) {
      out += " [length runs past the packet]";
      break;
    }
    at += n;
  }
  return out.empty() ? "empty" : out;
}

}  // namespace wr::rtp::rtcp
