// signaling_channel.cpp — the camera's open line to its KVS signaling channel (Step R4b).
// See signaling_channel.h.

#include "kvs/signaling_channel.h"

#include <ctime>

#include "kvs/control_plane.h"  // host_of()

namespace wr::kvs {

SignalingChannel::SignalingChannel(EventLoop& loop, Config config, Events events)
    : loop_(loop),
      config_(std::move(config)),
      ev_(std::move(events)),
      ws_([this] {
        ws::Client::Events e;
        e.on_open = [this] {
          schedule_ping();
          if (ev_.on_open) ev_.on_open();
        };
        e.on_message = [this](bool, const std::string& text) {
          // An EMPTY text is the service's acknowledgement of a message we sent
          // (one per SDP_ANSWER / ICE_CANDIDATE, ~400 ms later from us-east-1;
          // a refusal comes as a STATUS_RESPONSE instead). Counted, not parsed.
          if (text.empty()) {
            acks_++;
            return;
          }
          Incoming message;
          std::string error;
          if (parse_incoming(text, &message, &error)) {
            if (ev_.on_message) ev_.on_message(message);
          } else if (ev_.on_bad_message) {
            ev_.on_bad_message(error);
          }
        };
        // A refused upgrade: the service's own words are in the response body
        // (e.g. a 403 with a JSON "message"). Not a secret; kept short.
        e.on_error = [this](const std::string& why, const http::Response& response) {
          std::string detail = why;
          if (!response.body.empty()) detail += " (" + response.body.substr(0, 200) + ")";
          closed(detail);
        };
        e.on_close = [this](uint16_t code, const std::string& reason) {
          if (stream_) {
            flush();  // our answer to the service's close frame
            stream_->close();
          }
          closed(code == 1006 ? reason : "closed by the service: " + std::to_string(code) + " " + reason);
        };
        return e;
      }()) {
  if (!config_.clock) config_.clock = [] { return int64_t(std::time(nullptr)); };
}

SignalingChannel::~SignalingChannel() {
  if (ping_timer_) loop_.cancel_timer(ping_timer_);
}

void SignalingChannel::open() {
  host_ = host_of(config_.wss_endpoint);
  net::TlsStream::Events e;
  e.on_open = [this](const tls::Peer&) {
    // Signed now, used now: the URL is valid for 299 s from this moment.
    const std::string target =
        master_wss_target(host_, config_.channel_arn, config_.credentials, config_.region, config_.clock());
    if (target.empty()) {
      stream_->close();
      return closed("cannot sign the WebSocket URL");
    }
    ws_.start(host_, target);
    flush();
  };
  e.on_data = [this](const uint8_t* data, size_t size) {
    ws_.receive(data, size);
    flush();  // pongs, a close answer
  };
  e.on_closed = [this](const std::string& why) {
    ws_.connection_lost(why);  // -> on_close(1006, why) -> closed(why)
    closed(why);               // (if the WebSocket had already ended: no-op)
  };
  stream_ = std::make_unique<net::TlsStream>(loop_, net::TlsStream::Config{host_, config_.port, config_.trust_roots},
                                             std::move(e));
  stream_->open();
}

bool SignalingChannel::send(const std::string& text) {
  if (!ws_.send_text(text)) return false;
  flush();
  return true;
}

void SignalingChannel::close() {
  closed_reported_ = true;  // our own end: no on_closed
  if (ping_timer_) {
    loop_.cancel_timer(ping_timer_);
    ping_timer_ = 0;
  }
  ws_.close();
  if (stream_) {
    flush();
    stream_->close();
  }
}

void SignalingChannel::flush() {
  if (stream_ && ws_.has_output()) stream_->write(ws_.take_output());
}

void SignalingChannel::closed(const std::string& why) {
  if (closed_reported_) return;
  closed_reported_ = true;
  if (ping_timer_) {
    loop_.cancel_timer(ping_timer_);
    ping_timer_ = 0;
  }
  if (ev_.on_closed) ev_.on_closed(why);
}

void SignalingChannel::schedule_ping() {
  ping_timer_ = loop_.add_timer(config_.ping_interval_ms, [this] {
    ping_timer_ = 0;
    if (!ws_.open()) return;
    ws_.send_ping();
    flush();
    schedule_ping();
  });
}

}  // namespace wr::kvs
