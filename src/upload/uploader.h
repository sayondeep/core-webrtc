// uploader.h — Step C1.20a: the uploads of an ingest session, over one HTTPS
// connection to the publishing point — kept in order, and sent again when the
// connection fails. Sans I/O: the socket is the driver's (socket_driver.h).
//
// What it is: an ingest::StreamingUploadSink. IngestSession (or Matter's
// Transport) hands it every request; it runs them over TCP → TLS 1.3 → HTTP/2
// (tls::Session, http2::Client) and keeps the rules of DASH-IF Live Media
// Ingest §5.3 and §6.2:
//
// ORDER. Segments overlap (each track streams its own). A MANIFEST or a CMAF
// HEADER waits until every earlier request is answered: a manifest must not
// name a segment the receiver does not have yet, and a header must be there
// before its segments (412 otherwise).
//
// CONNECTION. One at a time, opened when there is something to send. Connect
// (TCP + TLS) within `connect_timeout_ms` (DASH-IF: about one segment
// duration, 1-6 s). After a loss: a new connection to the same URL, after 1,
// 2, 4 ... 30 s; the first success resets the wait.
//
// RESEND. "Resend objects that were cut short ... if the outage was shorter
// than about 3 average segment durations; for longer outages, resume at the
// live edge." A streamed segment leaves chunk by chunk — and a COPY stays
// until the receiver answers, within `resend_budget` bytes (default: about
// three segments). When the budget is full, the oldest segments' copies are
// let go: those cannot be resent — if they are cut short, they are LOST
// (on_lost), and the recording goes on with the next ones. Manifests and
// headers are small and always kept.
//
// ANSWERS. 2xx: done. "Resend the CMAF header after any error response": on
// any non-2xx, the track's header goes again first. Then 5xx, REFUSED_STREAM
// and GOAWAY: resent (up to `max_attempts`); 412: resent after the header;
// 400 and 403: resent once ("objects that got 400 or 403" may be), then the
// recording fails; 404 (no publishing point) and 415 (wrong type): it fails
// at once — those are settings, not outages.
//
// THE DRIVER. Asks wants_connection(); opens TCP and calls tcp_connected() or
// tcp_failed(); moves bytes with receive() / take_output(); calls tick(now)
// when next_deadline() comes, and closes TCP when wants_close() says so.
// Every call takes the time from now_ms — the uploader has no clock of its own.

#pragma once

#include <climits>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/client.h"
#include "ingest/ingest.h"
#include "tls/session.h"

namespace wr::upload {

// https://host[:port]/path/ — the publishing point. http:// only for tests and tools (h2c).
struct Endpoint {
  bool tls = true;
  std::string host;
  uint16_t port = 443;
  std::string path = "/";  // ends with '/'
};
// False and why for a URL that is not a publishing point: not http(s), no host, a
// '?' or '#' (Matter forbids both), no '/' at the end.
bool parse_url(const std::string& url, Endpoint* out, std::string* error = nullptr);

struct UploaderConfig {
  Endpoint endpoint;
  tls::Config tls;  // roots, identity; role, server_name and ALPN are filled in
  int64_t connect_timeout_ms = 4000;
  int64_t backoff_first_ms = 1000, backoff_max_ms = 30000;
  size_t resend_budget = 3u << 20;  // bytes of unanswered uploads kept for resending
  int max_attempts = 4;             // sends of one upload, before it counts as lost
  // C1.23a: per HTTP/2 stream, what may wait inside HTTP/2 for window; the rest stays in the
  // uploader's copy (one budget) and follows as the window opens (on_writable).
  size_t high_water = 64 * 1024;
  // What may be sent again (ingest::UploadRules): the profile decides (Producer::upload_rules()).
  ingest::UploadRules rules;
  // C1.23b: a silent connection. With requests open and nothing received for this long, a PING;
  // no answer within as long again after it LEFT (it may wait behind a rate limit) — the
  // connection is dead: closed, reconnected, resent from the copies. TCP alone takes minutes to
  // give up on a peer that vanished. 0: off.
  int64_t stall_ms = 5000;
};

enum class State { idle, connecting, connected, waiting, failed };
const char* state_name(State s);

struct UploaderEvents {
  std::function<void(State, const std::string& why)> on_state;
  std::function<void(const std::string& path, int status, int attempt)> on_answer;  // every answer
  std::function<void(const std::string& path, const std::string& why)> on_lost;    // given up, recording goes on
  std::function<void(const std::string& why)> on_failed;                            // the recording cannot go on
};

class Uploader : public ingest::StreamingUploadSink {
 public:
  Uploader(UploaderConfig config, UploaderEvents events);
  ~Uploader() override;

  // ---- ingest::StreamingUploadSink: what the session hands over ----
  bool upload(ingest::Upload&& upload, std::string* error) override;
  uint64_t begin(ingest::Upload&& head, std::string* error) override;
  bool body(uint64_t id, const uint8_t* data, size_t size, std::string* error) override;
  bool end(uint64_t id, std::string* error) override;

  // ---- the driver ----
  void set_time(int64_t now_ms) { now_ms_ = now_ms; }
  bool wants_connection() const { return state_ == State::connecting && !tcp_open_; }
  void tcp_connected();                       // TCP is up: TLS, then HTTP/2
  void tcp_failed(const std::string& why);    // could not connect, or the connection broke
  void receive(const uint8_t* data, size_t size);
  Bytes take_output(size_t max = SIZE_MAX);  // at most `max` bytes (a rate limit); the rest waits
  bool has_output() const;
  bool wants_close() const { return close_; }  // the driver closes TCP, then calls tcp_failed
  int64_t next_deadline() const;               // -1: none
  void tick(int64_t now_ms);

  // C1.23b: stop now (Matter: Inactive) — every queued upload goes, and those on the wire are
  // cancelled (RST_STREAM CANCEL: the receiver drops them). Not losses: nothing is replaced, no
  // on_lost. The connection stays, for what comes next (closing manifests). Returns the paths
  // that were dropped or cancelled (they did not arrive).
  std::vector<std::string> cancel_all();

  State state() const { return state_; }
  void set_rules(const ingest::UploadRules& rules) { config_.rules = rules; }
  const Endpoint& endpoint() const { return config_.endpoint; }
  bool idle() const { return items_.empty(); }  // everything answered
  size_t pending() const { return items_.size(); }
  size_t kept_bytes() const { return kept_bytes_; }
  // All this uploader holds: the copies, plus what waits inside HTTP/2 (C1.23a: bounded).
  size_t memory_bytes() const { return kept_bytes_ + held_.size() + (h2_ ? h2_->queued_capacity() : 0); }
  uint64_t lost() const { return lost_; }
  uint64_t connections() const { return connections_; }

 private:
  enum class Kind { manifest, header, segment };
  struct Item {
    uint64_t id = 0;
    ingest::Upload head;    // method, path, type, headers (body: in `copy`)
    Kind kind = Kind::segment;
    bool streamed = false;  // begin/body/end
    bool ended = true;      // the whole body is here (always, for upload())
    bool kept = true;       // `copy` holds every byte so far: it can be (re)sent from the start
    Bytes copy;
    uint32_t stream = 0;    // its HTTP/2 stream on the current connection (0: not sent)
    size_t sent = 0;        // bytes of `copy` handed to HTTP/2 on this stream (C1.23a)
    bool end_sent = false;  // END_STREAM handed over
    int attempts = 0;
    bool resent_after_4xx = false;
    std::string answer;     // the last error answer's text ("403 no client certificate")
  };

  void set_state(State s, const std::string& why = "");
  void need_connection();
  void start_connection_layers();
  void on_secure();                 // TLS (or h2c) ready: HTTP/2 may send
  void connection_lost(const std::string& why);
  void pump();                      // start what may start
  bool may_start(size_t index) const;
  void send(Item& item);
  void feed(Item& item);  // as much of the copy as the stream may take now (high water), then the end
  void answered(uint32_t stream, int status);
  void stream_failed(uint32_t stream, bool retry_safe, const std::string& why);
  void again(Item& item, const std::string& why, bool counts);
  void resend_header_before(const std::string& folder);
  void lose(uint64_t id, const std::string& why);
  void fail(const std::string& why);
  // Lets copies go until `incoming` more bytes of `owner` fit. False: `owner` itself was let go.
  bool trim(size_t incoming, uint64_t owner);
  void place(Item&& item);  // at the end — a substitute where its lost segment was
  void pull();              // HTTP/2 (and TLS) output into held_
  bool any_open() const;    // a request on the wire, not answered yet
  void check_stall();
  Item* find(uint64_t id);
  Item* by_stream(uint32_t stream);
  static std::string folder_of(const std::string& path);

  UploaderConfig config_;
  UploaderEvents ev_;
  State state_ = State::idle;
  int64_t now_ms_ = 0;
  int64_t deadline_ = -1;
  int64_t backoff_ms_ = 0;
  bool tcp_open_ = false, close_ = false, secure_ = false;
  std::unique_ptr<tls::Session> tls_;
  std::unique_ptr<http2::Client> h2_;
  // A lost connection's layers, kept until the next call from the driver: the loss is
  // often noticed INSIDE one of their callbacks, which must not destroy its own object.
  std::unique_ptr<tls::Session> old_tls_;
  std::unique_ptr<http2::Client> old_h2_;
  void bury();
  std::deque<Item> items_;
  std::map<std::string, ingest::Upload> headers_;  // the last CMAF header per track folder, whole (for resending)
  uint64_t next_id_ = 1;
  size_t kept_bytes_ = 0;
  uint64_t lost_ = 0, connections_ = 0;
  // C1.23a: a lost segment's path, and the item that followed it: its substitute goes there.
  std::deque<std::pair<std::string, uint64_t>> lost_next_;
  Bytes held_;         // output past the rate limit, sent next (C1.23a)
  size_t held_at_ = 0;  // ... from here on
  // C1.23b: stall detection.
  enum class Ping { none, queued, out };  // queued: made, still behind other output; out: it left
  Ping ping_ = Ping::none;
  int64_t last_rx_ms_ = 0;    // bytes came in (or the waiting began)
  int64_t ping_out_ms_ = 0;   // when the PING left
  uint64_t taken_ = 0;        // bytes the driver has taken, ever
  uint64_t ping_mark_ = 0;    // ... once this many, the PING is out
  uint64_t pings_ = 0;
};

}  // namespace wr::upload
