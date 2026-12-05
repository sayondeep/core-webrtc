// rtp/pcap.h — write and read .pcap capture files (Step 30b).
//
// To see our RTP packets the way Wireshark sees network traffic, without
// sending anything: each packet is wrapped in a made-up IPv4 + UDP header and
// written to a classic pcap file (the format of tcpdump and Wireshark):
//
//   global header, 24 bytes   magic a1b2c3d4, version 2.4, link type 101 (raw IP:
//                             each record starts with an IPv4 header, no Ethernet)
//   per packet: 16 bytes      seconds, microseconds, captured length, original length
//               IPv4 header   20 bytes, protocol 17 (UDP), header checksum
//               UDP header    8 bytes, checksum 0 ("not computed", allowed for IPv4)
//               the RTP packet
//
// In Wireshark: Analyze → Decode As… → UDP port 5004 → RTP, and in
// Preferences → Protocols → H.264, "dynamic payload types" = 96. Then
// Telephony → RTP → RTP Streams shows the stream with loss and timing.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::rtp {

class PcapWriter {
 public:
  ~PcapWriter() { close(); }
  bool open(const std::string& path);
  void close();
  // One UDP datagram from src to dst (IPv4 as 4 bytes, ports), at time_us.
  bool write_udp(int64_t time_us, const uint8_t src_ip[4], uint16_t src_port, const uint8_t dst_ip[4],
                 uint16_t dst_port, const uint8_t* payload, size_t len);
  // The same, into memory instead of a file (tests; the ESP32 has no files here).
  static Bytes file_header();
  static Bytes record(int64_t time_us, const uint8_t src_ip[4], uint16_t src_port, const uint8_t dst_ip[4],
                      uint16_t dst_port, const uint8_t* payload, size_t len);

 private:
  FILE* f_ = nullptr;
};

struct PcapUdp {
  int64_t time_us = 0;
  uint16_t src_port = 0, dst_port = 0;
  Bytes payload;
};

// Reads a pcap file (link type 101 or 1 = Ethernet) and returns its IPv4 UDP
// datagrams. False (and why) if the file is not a pcap file we understand.
bool read_pcap_udp(const Bytes& file, std::vector<PcapUdp>& out, std::string* error = nullptr);

}  // namespace wr::rtp
