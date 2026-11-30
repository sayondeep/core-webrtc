// ice/gatherer.h — candidate gathering (RFC 8445 §5.1), trickled (RFC 8838).
//
// What happens when start() is called:
//
//   1. For every usable local IPv4 address, open a UDP socket on it (port chosen
//      by the OS). Each socket is a BASE, and each base is a HOST candidate —
//      reported at once, because it costs nothing to learn.
//
//   2. From every base, ask every STUN server "what address do you see?" (a
//      Binding Request, exactly as in Steps 2-3). Each answer is a SERVER
//      REFLEXIVE (srflx) candidate, reported the moment it arrives.
//        - new requests are paced, one every Ta = 50 ms (RFC 8445 §14.1), so a
//          host with many interfaces does not burst packets at once
//        - lost requests are re-sent after 500, 1000, 2000 ms (RFC 8489 §6.2.1
//          doubling), then given up after 4 sends. (RFC 8489's default is 7
//          sends over 39.5 s; ICE cannot wait that long, and host candidates
//          already work on a LAN)
//        - an answer equal to the base means "no NAT here": that srflx is
//          redundant (RFC 8445 §5.1.3) and is dropped. So is a second server
//          reporting the same mapped address.
//
//   3. When every request has been answered or given up: on_done(). The peer
//      signals "end of candidates" (a null candidate in the browser API).
//
// Trickle ICE (RFC 8838): instead of waiting for step 3 and putting every
// candidate into the SDP, each one is sent through signaling as soon as it is
// found. The viewer can start checking the host candidate while the STUN
// server has not even answered yet — this is what makes calls start fast.
//
// The sockets stay open after gathering: they are the sockets ICE checks
// (Step 16) and later DTLS and RTP use. Packets that are not answers to our
// gathering requests go to on_packet — from Step 16 on, Chrome's connectivity
// checks arrive there.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/loop.h"
#include "core/socket.h"
#include "ice/candidate.h"
#include "stun/message.h"

namespace wr::ice {

struct StunServer {
  std::string host;  // "stun.l.google.com"
  uint16_t port = 3478;
};

// RTCIceTransportPolicy: "all" (every candidate type) or "relay" (only TURN
// relays: hides the device's addresses from the viewer). Matter passes it per
// session along with the ICE servers.
enum class TransportPolicy { All, Relay };

struct GatherConfig {
  std::vector<StunServer> stun_servers;
  TransportPolicy policy = TransportPolicy::All;
  // Tests only: use 127.0.0.1 as the one and only interface, so two agents in
  // one process can talk without any network (also on the P4 before Wi-Fi is up).
  bool loopback_only = false;
};

class Gatherer {
 public:
  explicit Gatherer(EventLoop& loop) : loop_(loop) {}
  ~Gatherer();  // stops watching the sockets and cancels every timer
  Gatherer(const Gatherer&) = delete;
  Gatherer& operator=(const Gatherer&) = delete;

  // Called from inside the event loop, never from inside start().
  std::function<void(const Candidate&)> on_candidate;
  std::function<void()> on_done;
  std::function<void(const std::string&)> on_log;  // what happens, for learning
  // A packet that is not a reply to our gathering (base index, data, sender).
  std::function<void(size_t, const uint8_t*, size_t, const SocketAddr&)> on_packet;

  void start(const GatherConfig& config);

  struct Base {
    std::string interface;  // "en0"
    SocketAddr local;       // 192.168.0.105:50000
    UdpSocket socket;
  };
  const std::vector<std::unique_ptr<Base>>& bases() const { return bases_; }
  const std::vector<Candidate>& candidates() const { return candidates_; }
  bool done() const { return done_; }

  static constexpr int64_t kPacingMs = 50;      // Ta
  static constexpr int64_t kInitialRtoMs = 500; // RTO
  static constexpr int kMaxSends = 4;

 private:
  struct Transaction {
    size_t base;
    SocketAddr server;
    std::string server_name;  // "stun.l.google.com:19302", for the log and the foundation
    stun::TransactionId txid{};
    int sends = 0;
    int64_t rto_ms = kInitialRtoMs;
    int64_t first_sent_ms = 0;
    EventLoop::TimerId timer = 0;
    bool finished = false;
  };

  void read(size_t base);
  void send_request(size_t t);
  void handle_reply(Transaction& t, const stun::Message& m);
  void finish(Transaction& t);  // mark done, cancel its timer (the caller then calls check_done)
  void emit(const Candidate& c);
  void check_done();
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  std::vector<std::unique_ptr<Base>> bases_;
  std::vector<Transaction> transactions_;
  std::vector<Candidate> candidates_;
  std::vector<EventLoop::TimerId> timers_;  // pacing / start timers
  bool done_ = false;
};

}  // namespace wr::ice
