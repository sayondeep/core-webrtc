#include "ice/candidate.h"

#include <cstdlib>
#include <vector>

#include "crypto/crc32.h"

namespace wr::ice {

const char* type_name(CandidateType t) {
  switch (t) {
    case CandidateType::Host: return "host";
    case CandidateType::Srflx: return "srflx";
    case CandidateType::Prflx: return "prflx";
    case CandidateType::Relay: return "relay";
  }
  return "?";
}

std::string Candidate::to_sdp() const {
  // RFC 8839 §5.1:
  //   candidate:<foundation> <component-id> <transport> <priority> <address> <port>
  //             typ <cand-type> [raddr <address> rport <port>]
  std::string s = "candidate:" + foundation + " " + std::to_string(component) + " " + transport + " " +
                  std::to_string(priority) + " " + address + " " + std::to_string(port) + " typ " +
                  type_name(type);
  if (type != CandidateType::Host)
    s += " raddr " + related_address + " rport " + std::to_string(related_port);
  return s;
}

std::string Candidate::to_string() const {
  std::string s = std::string(type_name(type)) + " " + address + ":" + std::to_string(port);
  if (type != CandidateType::Host) s += " (base " + related_address + ":" + std::to_string(related_port) + ")";
  return s;
}

std::string make_foundation(CandidateType t, const std::string& base_ip, const std::string& server,
                            const std::string& transport) {
  std::string key = std::string(type_name(t)) + "|" + base_ip + "|" + server + "|" + transport;
  return std::to_string(crc32(reinterpret_cast<const uint8_t*>(key.data()), key.size()));
}

// ---------------------------------------------------------------- parsing

static std::vector<std::string> split_spaces(const std::string& s) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos < s.size()) {
    while (pos < s.size() && s[pos] == ' ') pos++;
    size_t end = s.find(' ', pos);
    if (end == std::string::npos) end = s.size();
    if (end > pos) out.push_back(s.substr(pos, end - pos));
    pos = end;
  }
  return out;
}

// Digits only, at most `max` — never trust a number from the network.
static bool parse_uint(const std::string& s, uint64_t max, uint64_t& out) {
  if (s.empty() || s.size() > 10) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  out = std::strtoull(s.c_str(), nullptr, 10);
  return out <= max;
}

static std::optional<Candidate> fail(std::string* error, const char* why) {
  if (error) *error = why;
  return std::nullopt;
}

std::optional<Candidate> parse_candidate(const std::string& line_in, std::string* error) {
  std::string line = line_in;
  if (line.compare(0, 2, "a=") == 0) line.erase(0, 2);
  if (line.compare(0, 10, "candidate:") != 0) return fail(error, "does not start with candidate:");
  if (line.size() > 512) return fail(error, "too long");
  std::vector<std::string> f = split_spaces(line.substr(10));
  // foundation component transport priority address port "typ" type = 8 fields minimum
  if (f.size() < 8) return fail(error, "too few fields");

  Candidate c;
  uint64_t n;
  c.foundation = f[0];
  if (c.foundation.empty() || c.foundation.size() > 32) return fail(error, "bad foundation");
  if (!parse_uint(f[1], 256, n) || n < 1) return fail(error, "bad component");
  c.component = int(n);
  c.transport = f[2];
  for (char& ch : c.transport) ch = char(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);  // "UDP" is legal too
  if (!parse_uint(f[3], 0xFFFFFFFFu, n) || n == 0) return fail(error, "bad priority");
  c.priority = uint32_t(n);
  c.address = f[4];
  if (c.address.empty() || c.address.size() > 253) return fail(error, "bad address");
  if (!parse_uint(f[5], 65535, n)) return fail(error, "bad port");
  c.port = uint16_t(n);
  if (f[6] != "typ") return fail(error, "missing typ");
  if (f[7] == "host") c.type = CandidateType::Host;
  else if (f[7] == "srflx") c.type = CandidateType::Srflx;
  else if (f[7] == "prflx") c.type = CandidateType::Prflx;
  else if (f[7] == "relay") c.type = CandidateType::Relay;
  else return fail(error, "unknown candidate type");

  // The rest are name/value pairs: raddr, rport, and extensions we skip
  // (Chrome: generation, ufrag, network-id, network-cost; TCP: tcptype).
  for (size_t i = 8; i + 1 < f.size(); i += 2) {
    if (f[i] == "raddr") {
      c.related_address = f[i + 1];
    } else if (f[i] == "rport") {
      if (!parse_uint(f[i + 1], 65535, n)) return fail(error, "bad rport");
      c.related_port = uint16_t(n);
    }
  }
  return c;
}

}  // namespace wr::ice
