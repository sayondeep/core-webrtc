// ice/mdns.h — a browser's ".local" candidate, resolved (Step 39).
//
// Browsers do not put their host addresses into candidates any more: Chrome,
// Safari and Firefox write a random name instead (RFC 8835's privacy rule,
// draft-ietf-mmusic-mdns-ice-candidates), e.g.
//     candidate:3166638071 1 udp 2113937151 5859617d-2984-4dab-ab9c-3e9d786142cf.local 58682 typ host
// and answer for that name on the local network with multicast DNS (RFC 6762).
//
// Until Step 39 we skipped such candidates and waited for the browser's
// checks to reach OUR candidate (we then learn its address as peer-
// reflexive). That only works when our candidate reaches the browser. A
// Matter camera's candidates pass through the controller, and the first
// controller we met dropped them (no SDPMid / SDPMLineIndex): no checks came,
// and nothing connected. Resolving the name lets us send checks first.
//
// The smallest mDNS that does this (RFC 6762):
//   - ask for the name's A record (IPv4), to 224.0.0.251:5353
//   - FROM port 5353, as a member of that group, with message ID 0: a
//     normal mDNS query, answered to the group. Measured with Chrome on a
//     Mac: it ignores a "legacy unicast" query (§6.7, from another port,
//     answered straight back) and answers this one at once. Port 5353 is
//     held by the system's responder (macOS) or Matter's (the camera):
//     shared (SO_REUSEPORT / lwIP SO_REUSE, which hands multicast to every
//     socket on the port)
//   - joined and sent on ONE interface: the one our ICE checks leave from
//   - ask again at 250, 750 and 1750 ms (UDP is lossy, Wi-Fi more so);
//     give up after 3 s
//   - the answer is untrusted input: every length is checked, compressed
//     names (RFC 1035 §4.1.4) are followed at most 16 times
//
//   DNS message:  id(2) flags(2) qdcount(2) ancount(2) nscount(2) arcount(2)
//                 questions: name type(2) class(2)
//                 answers:   name type(2) class(2) ttl(4) rdlength(2) rdata
//   name:         labels, each length(1) + bytes, ending with 0; or a 2-byte
//                 pointer (top bits 11) to a name earlier in the message

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"

namespace wr::ice::mdns {

// "....local" (any case, a trailing dot allowed): a name only mDNS can resolve.
bool is_mdns_name(const std::string& host);

// The query for `name`'s A record, with message ID `id`.
Bytes encode_query(uint16_t id, const std::string& name);

// The IPv4 address ("192.168.0.42") that `response` gives for `name`, if any.
// `id`: the query's ID; a legacy unicast answer repeats it (0 is accepted
// too: a responder may answer by multicast, with ID 0).
std::optional<std::string> find_a_record(const uint8_t* response, size_t len, uint16_t id, const std::string& name);

class Resolver {
 public:
  // The name and its IPv4 address, or nullopt when nobody answered in time.
  using Done = std::function<void(const std::string& name, const std::optional<std::string>& ipv4)>;

  // `target`: only for tests: queries go there from our own port, as legacy
  // unicast queries (a fake responder on 127.0.0.1). Default: the mDNS group.
  explicit Resolver(EventLoop& loop, std::optional<SocketAddr> target = std::nullopt);

  // The interface (its IPv4 address) to query on. Before the first resolve().
  void set_interface(const std::string& ipv4) { interface_ = ipv4; }
  ~Resolver();
  Resolver(const Resolver&) = delete;
  Resolver& operator=(const Resolver&) = delete;

  // Resolve `name`; `done` runs later, from the loop. Asking for a name that
  // is being resolved joins that query; a name resolved before is answered
  // from what we learned (a browser repeats its one name for every candidate).
  void resolve(const std::string& name, Done done);

  std::function<void(const std::string&)> on_log;

  static constexpr int64_t kSendAtMs[] = {0, 250, 750, 1750};  // the query and its repeats
  static constexpr size_t kSends = sizeof kSendAtMs / sizeof kSendAtMs[0];
  static constexpr int64_t kGiveUpMs = 3000;

 private:
  struct Query {
    std::string name;
    uint16_t id = 0;
    std::vector<Done> waiting;
    size_t sent = 0;
    EventLoop::TimerId timer = 0;
  };
  bool open();
  void send(Query& q);
  void step(const std::string& key);  // a retry, or giving up
  void on_readable();
  void finish(const std::string& key, const std::optional<std::string>& ipv4);
  void later(std::function<void()> fn);  // from the loop, soon; cancelled with the resolver
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  SocketAddr target_;
  bool group_ = true;      // a member of the mDNS group on 5353 (false: legacy unicast from our own port)
  std::string interface_;
  UdpSocket socket_;
  bool open_ = false;
  std::map<std::string, Query> queries_;               // by lower-case name
  std::map<std::string, std::string> resolved_;        // name -> IPv4, for this resolver's life
  std::vector<std::function<void()>> later_;
  EventLoop::TimerId later_timer_ = 0;
};

}  // namespace wr::ice::mdns
