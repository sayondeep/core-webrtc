// ice/candidate.h — an ICE candidate: one address where a peer MIGHT be reachable.
//
// RFC 8445 §5.1 (gathering) and RFC 8839 §5.1 (how a candidate is written in SDP).
//
// A camera behind a home router has several possible addresses, and it cannot
// know which one the viewer can reach. So it lists them all, and ICE tries them:
//
//   host   192.168.0.105:50000   the address of its own network interface
//                                 (works when the viewer is on the same LAN —
//                                  the Matter in-home case)
//   srflx  49.36.12.7:61234       "server reflexive": the same socket as the
//                                 router's NAT shows it to the internet, learned
//                                 from a STUN server (Steps 2-3!)
//   relay  (TURN, Step 32+)       an address borrowed on a relay server, the last
//                                 resort when no direct path works
//   prflx  (Step 16)              "peer reflexive": an address we only discover
//                                 when a connectivity check arrives from it
//
// Every candidate has a BASE: the local socket it really sends from. A host
// candidate is its own base; a srflx candidate's base is the host candidate
// whose packet the NAT rewrote. ICE always sends from the base.
//
// One line in SDP / signaling (RFC 8839 §5.1):
//
//   candidate:3482939010 1 udp 2130706431 192.168.0.105 50000 typ host
//   candidate:1204556143 1 udp 1694498815 49.36.12.7 61234 typ srflx raddr 192.168.0.105 rport 50000
//             ^foundation ^component  ^priority  ^address ^port  ^type  ^related address (the base)
//
//   foundation  equal for candidates that are "alike" (same type, same base IP,
//               same STUN server) — ICE uses it to avoid testing alike pairs twice
//   component   1 = RTP. (2 = RTCP once, but WebRTC multiplexes RTCP on the same
//               port — rtcp-mux — so it is always 1)
//   priority    which candidate to prefer, see priority() below

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace wr::ice {

enum class CandidateType { Host, Srflx, Prflx, Relay };

const char* type_name(CandidateType t);  // "host", "srflx", "prflx", "relay"

// RFC 8445 §5.1.2.2 recommended type preferences (0..126, higher = better).
// Host first: a direct LAN path has the lowest delay and costs nobody a relay.
constexpr uint32_t type_preference(CandidateType t) {
  return t == CandidateType::Host ? 126 : t == CandidateType::Prflx ? 110 : t == CandidateType::Srflx ? 100 : 0;
}

// RFC 8445 §5.1.2.1:
//
//   priority = 2^24 * type_preference + 2^8 * local_preference + (256 - component)
//
//   |  type pref (8 bits) |    local pref (16 bits)    | 256-component (8) |
//
// local_preference (0..65535) ranks this machine's interfaces/addresses when it
// has several (Wi-Fi vs Ethernet, IPv4 vs IPv6). One interface: 65535.
// Host, local pref 65535, component 1 -> 2130706431 = 0x7EFFFFFF, the number you
// see in every browser's first candidate.
constexpr uint32_t priority(CandidateType t, uint16_t local_preference, int component = 1) {
  return (type_preference(t) << 24) + (uint32_t(local_preference) << 8) + uint32_t(256 - component);
}

struct Candidate {
  std::string foundation;
  int component = 1;
  std::string transport = "udp";
  uint32_t priority = 0;
  std::string address;  // an IP, or an mDNS name "<uuid>.local" (browsers hide their LAN IP)
  uint16_t port = 0;
  CandidateType type = CandidateType::Host;
  std::string related_address;  // srflx/relay: the base (empty for host)
  uint16_t related_port = 0;

  // "candidate:... typ host"  (no "a=" prefix: the form trickled in signaling)
  std::string to_sdp() const;
  std::string to_string() const;  // short, for logs: "host 192.168.0.105:50000"
};

// Foundation (RFC 8445 §5.1.1.3): any string of 1..32 ice-chars that is the same
// exactly when type, base IP, STUN/TURN server and transport are the same. We
// hash those into a number, like the browsers do.
std::string make_foundation(CandidateType t, const std::string& base_ip, const std::string& server,
                            const std::string& transport = "udp");

// Parse what the other side trickles: "candidate:..." (with or without "a=").
// Unknown extensions ("generation 0 ufrag X network-cost 999") are skipped.
// Returns nullopt for anything malformed; *error says why.
std::optional<Candidate> parse_candidate(const std::string& line, std::string* error = nullptr);

}  // namespace wr::ice
