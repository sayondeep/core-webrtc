// rtp/pcap.cpp — see pcap.h. Step 30b.

#include "rtp/pcap.h"

namespace wr::rtp {

namespace {

void put16be(Bytes& b, uint16_t v) {
  b.push_back(uint8_t(v >> 8));
  b.push_back(uint8_t(v));
}
// The pcap headers are in the WRITER's byte order (the magic number tells the
// reader which); we always write little-endian. The IP and UDP headers inside
// are network byte order (big-endian), as on the wire.
void put32le(Bytes& b, uint32_t v) {
  for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void put16le(Bytes& b, uint16_t v) {
  b.push_back(uint8_t(v));
  b.push_back(uint8_t(v >> 8));
}
uint32_t get32(const uint8_t* p, bool swap) {
  return swap ? uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]
              : uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0];
}

constexpr uint32_t kLinkRaw = 101, kLinkEthernet = 1;

}  // namespace

Bytes PcapWriter::file_header() {
  Bytes b;
  put32le(b, 0xa1b2c3d4);  // magic: microsecond timestamps
  put16le(b, 2);           // version 2.4
  put16le(b, 4);
  put32le(b, 0);           // time zone (unused)
  put32le(b, 0);           // timestamp accuracy (unused)
  put32le(b, 65535);       // snapshot length
  put32le(b, kLinkRaw);
  return b;
}

Bytes PcapWriter::record(int64_t time_us, const uint8_t src_ip[4], uint16_t src_port, const uint8_t dst_ip[4],
                         uint16_t dst_port, const uint8_t* payload, size_t len) {
  const size_t ip_len = 20 + 8 + len;
  Bytes b;
  b.reserve(16 + ip_len);
  put32le(b, uint32_t(time_us / 1000000));
  put32le(b, uint32_t(time_us % 1000000));
  put32le(b, uint32_t(ip_len));  // bytes captured
  put32le(b, uint32_t(ip_len));  // bytes on the wire

  // IPv4 header (RFC 791), 20 bytes, no options.
  size_t ip = b.size();
  b.push_back(0x45);  // version 4, header length 5 words
  b.push_back(0);     // DSCP / ECN
  put16be(b, uint16_t(ip_len));
  put16be(b, 0);       // identification
  put16be(b, 0x4000);  // don't fragment
  b.push_back(64);     // TTL
  b.push_back(17);     // protocol: UDP
  put16be(b, 0);       // header checksum, filled in below
  b.insert(b.end(), src_ip, src_ip + 4);
  b.insert(b.end(), dst_ip, dst_ip + 4);
  // The checksum: one's complement of the one's-complement sum of the header's 16-bit words.
  uint32_t sum = 0;
  for (size_t i = 0; i < 20; i += 2) sum += uint32_t(b[ip + i] << 8 | b[ip + i + 1]);
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  uint16_t check = uint16_t(~sum);
  b[ip + 10] = uint8_t(check >> 8);
  b[ip + 11] = uint8_t(check);

  // UDP header (RFC 768).
  put16be(b, src_port);
  put16be(b, dst_port);
  put16be(b, uint16_t(8 + len));
  put16be(b, 0);  // checksum 0: not computed (allowed over IPv4)
  b.insert(b.end(), payload, payload + len);
  return b;
}

bool PcapWriter::open(const std::string& path) {
  close();
  f_ = std::fopen(path.c_str(), "wb");
  if (!f_) return false;
  Bytes h = file_header();
  return std::fwrite(h.data(), 1, h.size(), f_) == h.size();
}

void PcapWriter::close() {
  if (f_) std::fclose(f_);
  f_ = nullptr;
}

bool PcapWriter::write_udp(int64_t time_us, const uint8_t src_ip[4], uint16_t src_port, const uint8_t dst_ip[4],
                           uint16_t dst_port, const uint8_t* payload, size_t len) {
  if (!f_) return false;
  Bytes r = record(time_us, src_ip, src_port, dst_ip, dst_port, payload, len);
  return std::fwrite(r.data(), 1, r.size(), f_) == r.size();
}

bool read_pcap_udp(const Bytes& file, std::vector<PcapUdp>& out, std::string* error) {
  auto fail = [&](const char* why) {
    if (error) *error = why;
    return false;
  };
  if (file.size() < 24) return fail("shorter than a pcap header");
  bool swap;  // false: little-endian file
  if (get32(file.data(), false) == 0xa1b2c3d4) swap = false;
  else if (get32(file.data(), true) == 0xa1b2c3d4) swap = true;
  else return fail("not a pcap file (or a nanosecond / pcapng one)");
  const uint32_t link = get32(file.data() + 20, swap);
  if (link != kLinkRaw && link != kLinkEthernet) return fail("link type is neither raw IP nor Ethernet");

  size_t at = 24;
  while (at + 16 <= file.size()) {
    const uint8_t* rec = file.data() + at;
    uint32_t sec = get32(rec, swap), usec = get32(rec + 4, swap), caplen = get32(rec + 8, swap);
    at += 16;
    if (caplen > file.size() - at) return fail("record runs past the end of the file");
    const uint8_t* p = file.data() + at;
    size_t n = caplen;
    at += caplen;
    if (link == kLinkEthernet) {
      if (n < 14 || p[12] != 0x08 || p[13] != 0x00) continue;  // not IPv4
      p += 14;
      n -= 14;
    }
    if (n < 20 || (p[0] >> 4) != 4) continue;
    size_t ihl = size_t(p[0] & 0x0f) * 4;
    if (ihl < 20 || n < ihl + 8 || p[9] != 17) continue;  // not UDP
    const uint8_t* u = p + ihl;
    size_t ulen = size_t(u[4] << 8 | u[5]);
    if (ulen < 8 || ulen > n - ihl) continue;
    PcapUdp d;
    d.time_us = int64_t(sec) * 1000000 + usec;
    d.src_port = uint16_t(u[0] << 8 | u[1]);
    d.dst_port = uint16_t(u[2] << 8 | u[3]);
    d.payload.assign(u + 8, u + ulen);
    out.push_back(std::move(d));
  }
  return true;
}

}  // namespace wr::rtp
