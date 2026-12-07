// ice/agent.h — the ICE agent: connectivity checks (RFC 8445 §6-7).
//
// After Step 15 each side knows a LIST of addresses of the other. Which of them
// actually work? Nobody knows — a NAT or firewall may drop any of them. So ICE
// simply TRIES: for every (local, remote) address PAIR it sends a STUN Binding
// Request and waits for the answer. A pair works when a check succeeded in
// BOTH directions.
//
//      camera (us)                                   viewer (Chrome)
//        | -- Binding Request ----------------------------> |   our check
//        |    USERNAME  "<their ufrag>:<our ufrag>"         |
//        |    PRIORITY, ICE-CONTROLLING or ICE-CONTROLLED   |
//        |    MESSAGE-INTEGRITY keyed with THEIR ice-pwd    |
//        | <------------------ Binding Success Response --- |
//        |    XOR-MAPPED-ADDRESS = where our request came from
//        |    MESSAGE-INTEGRITY keyed with THEIR ice-pwd    |
//        |                                                  |
//        | <---------------------------- Binding Request -- |   their check
//        |    USERNAME  "<our ufrag>:<their ufrag>", MI keyed with OUR ice-pwd
//        | -- Binding Success Response -------------------> |
//
// Why the password matters: the ufrag/pwd travelled in the SDP, through
// signaling. A check that carries a valid MESSAGE-INTEGRITY proves the sender
// saw that SDP — so it is the peer we negotiated with, not a stranger who
// found our port. (This is the STUN short-term credential of Step 7.)
//
// The pieces:
//
//   PAIR         (local base, remote candidate). Pair priority (§6.1.2.3) is
//                computed from both candidate priorities so that BOTH agents
//                sort their lists the same way and try the best path first.
//   STATE        Waiting -> In-Progress -> Succeeded | Failed.
//                (RFC 8445 also has "Frozen", used to avoid testing alike
//                pairs of several media streams at once. With BUNDLE there is
//                one stream and one component, so every pair starts Waiting.)
//   PACING       one new check every Ta = 50 ms (§14.2), never a burst.
//   RETRANSMIT   a request is re-sent after 500, 1000, 2000 ... ms; the pair
//                fails after 7 sends (39.5 s, RFC 8489 §6.2.1).
//   TRIGGERED    when a request ARRIVES on a pair, we immediately schedule our
//   CHECK        own check on that same pair (§7.3.1.4): the path evidently
//                works in one direction, so test the other at once.
//   PEER         a valid request from an address that is in no candidate list
//   REFLEXIVE    is a new remote candidate, type prflx (§7.3.1.3). This is how
//                we reach Chrome on a LAN at all: its host candidate is an
//                mDNS name we cannot resolve, but its checks come from the
//                real address.
//   ROLES        one agent is CONTROLLING (it will pick the final pair, Step
//                17), the other CONTROLLED. The offerer is controlling. If
//                both think the same (possible when both sides offer at once),
//                the 64-bit random tie-breaker in ICE-CONTROLLING/-CONTROLLED
//                decides, and the loser gets a 487 "Role Conflict" (§7.3.1.1).
//
// ---------------------------------------------------------------------------
// Step 17 — choosing ONE pair, and keeping it alive
// ---------------------------------------------------------------------------
//
//   NOMINATION   (§8.1.1) Several pairs may work. Media must flow on exactly
//                one, and both sides must agree which. The CONTROLLING agent
//                decides: it repeats its check on the pair it likes best, this
//                time with the USE-CANDIDATE attribute. When that request is
//                answered, the pair is NOMINATED on both sides -> SELECTED.
//                  - we controlling: wait a moment for better pairs to finish,
//                    then nominate the best succeeded pair
//                  - we controlled: a request with USE-CANDIDATE nominates the
//                    pair as soon as our own check on it has succeeded too
//                    (§7.3.1.5). Chrome puts USE-CANDIDATE on its checks from
//                    the start, and may nominate a better pair later: the
//                    nominated pair with the highest priority wins.
//
//   CONSENT      (RFC 7675) "Connected" is not forever: the viewer may close
//   FRESHNESS    the lid, change network, or never have wanted our video. An
//                agent may only send media while it holds CONSENT, and consent
//                is a recent, authenticated Binding Response from the peer:
//                  - every ~5 s (randomised 0.8-1.2x) send a Binding Request
//                    on the selected pair; no retransmissions
//                  - each valid response extends consent to now + 30 s
//                  - 30 s without one: consent expired -> stop sending, the
//                    session is over (state Failed)
//                Requests arriving FROM the peer do not count: only a signed
//                answer proves the peer still wants our packets. This is also
//                what stops a camera from being used to flood a victim's
//                address with video. The same packets keep the NAT binding open.
//
//   STATE        New -> Checking -> Connected -> Failed
//
// ---------------------------------------------------------------------------
// Step 18 — the pair carries everything else too
// ---------------------------------------------------------------------------
//
// ICE found a path. From now on DTLS, SRTP and SRTCP travel on the SAME
// sockets as the STUN checks (demux.h explains how they are told apart). The
// agent owns those sockets, so it is the door in both directions:
//
//   IN           every packet is classified by its first byte.
//                  STUN            -> the checks above
//                  DTLS/RTP/RTCP   -> on_data(kind, bytes), but ONLY from an
//                                     address that has proven it is the peer:
//                                     it sent a request signed with our
//                                     password, or it answered one of ours.
//                                     A stranger who found the port is dropped
//                                     before any later layer sees a byte.
//                  anything else   -> dropped
//                "Proven", not "selected": the browser may start DTLS the
//                moment ITS check succeeded, a few milliseconds before OUR
//                side has selected the pair. Dropping that first ClientHello
//                would cost a retransmission. RFC 8445 §12.2 says the same:
//                be prepared to receive on any candidate.
//
//   OUT          send(bytes) is the only way out for DTLS and media. It uses
//                the SELECTED pair and refuses when
//                  - no pair is selected yet                    (NoPair)
//                  - consent has expired (RFC 7675)             (NoConsent)
//                  - the bytes would not classify as DTLS, RTP
//                    or RTCP at the other end                   (NotAllowed)
//                So the consent rule is enforced in ONE place: no later layer
//                can keep sending video to a viewer that has gone away.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "core/loop.h"
#include "core/socket.h"
#include "ice/candidate.h"
#include "ice/credentials.h"
#include "ice/demux.h"
#include "ice/gatherer.h"
#include "ice/mdns.h"
#include "stun/message.h"

namespace wr::ice {

enum class Role { Controlling, Controlled };
enum class PairState { Waiting, InProgress, Succeeded, Failed };
// The agent as a whole (the browser's iceConnectionState, simplified).
enum class State { New, Checking, Connected, Failed };

const char* role_name(Role r);
const char* state_name(PairState s);
const char* state_name(State s);

// Step 18: the answer of Agent::send().
// Busy (Step 39): the socket could not take the packet NOW (its link is full);
// nothing was sent, the caller may try the same packet again shortly.
enum class SendResult { Ok, NoPair, NoConsent, NotAllowed, SocketError, Busy };
const char* result_name(SendResult r);

// RFC 8445 §6.1.2.3 — G = priority of the CONTROLLING agent's candidate,
// D = of the CONTROLLED agent's:
//
//   pair priority = 2^32 * MIN(G,D) + 2 * MAX(G,D) + (G > D ? 1 : 0)
//
// MIN first: a pair is only as good as its worse end. The formula uses G and
// D, not "local" and "remote", so both agents compute the SAME number.
constexpr uint64_t pair_priority(uint32_t g, uint32_t d) {
  return (uint64_t(g < d ? g : d) << 32) + 2 * uint64_t(g > d ? g : d) + (g > d ? 1 : 0);
}

class Agent {
 public:
  struct Config {
    Credentials local;  // our ufrag/pwd, the ones in our SDP
    Role role = Role::Controlled;  // offerer: Controlling, answerer: Controlled
    GatherConfig gather;
    // Step 17. The defaults are the RFC values; tests shorten them.
    int64_t nomination_delay_ms = 100;    // controlling: let better pairs finish first
    int64_t consent_interval_ms = 5000;   // RFC 7675 §5.1
    int64_t consent_timeout_ms = 30000;
  };

  struct RemoteCandidate {
    Candidate candidate;
    SocketAddr addr;
  };

  struct Pair {
    size_t base = 0;    // index into bases(): the local socket
    size_t remote = 0;  // index into remote_candidates()
    uint64_t priority = 0;
    PairState state = PairState::Waiting;
    int requests_received = 0;  // their checks on this pair that we answered
    int64_t rtt_ms = -1;        // of our successful check
    // The check in flight (state InProgress).
    stun::TransactionId txid{};
    Role sent_as = Role::Controlled;
    int sends = 0;
    int64_t first_sent_ms = 0;
    EventLoop::TimerId timer = 0;
    bool trigger_queued = false;
    // Step 17
    bool in_flight = false;            // a request of ours is waiting for its answer
    bool tx_use_candidate = false;     // ... and it carries USE-CANDIDATE
    bool nominate_on_success = false;  // controlled: they sent USE-CANDIDATE before our check finished
    bool nominated = false;
    // Step 18: has the other end of this pair proven that it is the peer?
    // (It sent a request signed with our password, or it answered our check.)
    bool proven() const { return requests_received > 0 || state == PairState::Succeeded; }
  };

  // Step 18: what crossed the door, for logs and tests.
  struct DataStats {
    uint32_t received[kPacketKinds] = {};  // delivered to on_data, by PacketKind (STUN stays 0)
    uint32_t sent[kPacketKinds] = {};
    uint32_t dropped_unknown = 0;    // not STUN, DTLS, RTP or RTCP
    uint32_t dropped_unproven = 0;   // right shape, but from an address that proved nothing
    uint32_t dropped_closed = 0;     // arrived after the session had failed
    uint32_t refused = 0;            // send() said no
    uint32_t busy = 0;               // Step 39: send() found the link full (not in `refused`)
  };

  Agent(EventLoop& loop, Config config);
  ~Agent();
  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  // Called from inside the event loop.
  std::function<void(const Candidate&)> on_candidate;  // a local candidate to trickle
  std::function<void()> on_gathering_done;
  std::function<void(const std::string&)> on_log;
  std::function<void(const Pair&)> on_pair_succeeded;  // OUR check on this pair got its answer
  std::function<void(const Pair&)> on_first_request;   // THEIR first valid check on this pair was answered
  std::function<void(State)> on_state;                 // Step 17
  std::function<void(const Pair&)> on_selected;        // the pair media will use (may change to a better one)
  // Step 18: a DTLS, RTP or RTCP packet from the peer. The bytes are only valid during the call.
  std::function<void(PacketKind, const uint8_t*, size_t)> on_data;

  void start();  // open the sockets and gather (Step 15). Call first.

  // From the remote SDP. Checks can only be SENT once these are known; requests
  // that arrive earlier are answered already (they need only our own password).
  void set_remote_credentials(const std::string& ufrag, const std::string& pwd);

  // A trickled remote candidate. Returns false when it cannot be used (not UDP,
  // not an IPv4 literal — e.g. an mDNS name — or too many); *why says which.
  bool add_remote_candidate(const Candidate& c, std::string* why = nullptr);

  // Step 18: send a DTLS, SRTP or SRTCP packet to the peer, on the selected pair.
  SendResult send(const uint8_t* data, size_t len);
  bool can_send() const;  // a pair is selected and consent is fresh
  const DataStats& data_stats() const { return data_stats_; }

  Role role() const { return role_; }
  State state() const { return state_; }
  const Pair* selected() const { return selected_ < pairs_.size() ? &pairs_[selected_] : nullptr; }
  int consent_checks_sent() const { return consent_sent_; }
  int consent_checks_answered() const { return consent_answered_; }
  const std::vector<Pair>& pairs() const { return pairs_; }
  const std::vector<RemoteCandidate>& remote_candidates() const { return remotes_; }
  const Gatherer& gatherer() const { return gatherer_; }
  size_t succeeded_pairs() const;
  std::string describe(const Pair& p) const;  // "192.168.0.105:50000 -> 192.168.0.137:58590 (prflx)"

  static constexpr int64_t kPacingMs = 50;       // Ta
  static constexpr int64_t kInitialRtoMs = 500;  // RTO
  static constexpr int kMaxSends = 7;            // Rc
  static constexpr size_t kMaxRemoteCandidates = 20;  // untrusted input: bound the work
  static constexpr size_t kMaxPairs = 100;            // RFC 8445 §6.1.2.5
  static constexpr int kLogFirst = 3;                 // Step 18: data packets logged per kind

 private:
  void on_packet(size_t base, const uint8_t* data, size_t len, const SocketAddr& from);
  void handle_request(size_t base, const stun::Message& m, const uint8_t* data, size_t len, const SocketAddr& from);
  void handle_stun(size_t base, const uint8_t* data, size_t len, const SocketAddr& from);
  void handle_data(size_t base, PacketKind kind, const uint8_t* data, size_t len, const SocketAddr& from);
  void handle_response(size_t base, const stun::Message& m, const uint8_t* data, size_t len, const SocketAddr& from);
  void reply_error(size_t base, const stun::Message& req, const SocketAddr& to, int code, const char* reason, bool sign);

  size_t add_remote(const Candidate& c, const SocketAddr& addr);  // returns its index; forms pairs
  Pair* find_pair(size_t base, size_t remote);
  uint64_t priority_of(const Pair& p) const;
  uint32_t local_priority(size_t base, CandidateType t) const { return ice::priority(t, uint16_t(65535 - base)); }

  void trigger(Pair& p);  // schedule a check on p as soon as pacing allows
  void arm_ticker();      // make sure the pacing timer runs while there is work
  void tick();            // every Ta: one triggered check, else the best Waiting pair
  void send_check(size_t pair_index, bool retransmit, bool use_candidate = false);
  Bytes build_request(const Pair& p, const stun::TransactionId& txid, Role as, bool use_candidate) const;
  void switch_role(Role r, const char* why);
  // Step 17
  void set_state(State s);
  void update_state();             // Checking <-> Failed, from the pair states
  void maybe_nominate();           // controlling: schedule the USE-CANDIDATE request
  void nominate();
  void select_best_nominated();
  void consent_tick();
  void log(const std::string& s) {
    if (on_log) on_log(s);
  }

  EventLoop& loop_;
  Config config_;
  Role role_;
  uint64_t tie_breaker_ = 0;
  Bytes local_key_;   // our ice-pwd: verifies THEIR requests, signs OUR responses
  std::string remote_ufrag_;
  Bytes remote_key_;  // their ice-pwd: signs OUR requests, verifies THEIR responses
  Gatherer gatherer_;
  std::unique_ptr<mdns::Resolver> mdns_;  // Step 39: made on the first ".local" candidate
  std::vector<RemoteCandidate> remotes_;
  std::vector<Pair> pairs_;
  std::vector<size_t> triggered_;  // pair indexes, first in first out
  EventLoop::TimerId ticker_ = 0;
  // Step 18
  DataStats data_stats_;
  int data_logged_[kPacketKinds] = {};  // the first few of each kind are logged, the rest only counted
  int drops_logged_ = 0;
  // Step 17
  State state_ = State::New;
  size_t selected_ = SIZE_MAX;     // index into pairs_
  bool nominating_ = false;        // controlling: nomination scheduled or in flight
  EventLoop::TimerId nominate_timer_ = 0;
  EventLoop::TimerId consent_timer_ = 0;
  int64_t consent_expires_ms_ = 0;
  std::vector<stun::TransactionId> consent_txids_;  // the last few consent requests
  int consent_sent_ = 0, consent_answered_ = 0;
};

}  // namespace wr::ice
