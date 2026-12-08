// client.h — Step C1.18b: an HTTP/2 client for uploads (sans I/O).
//
// On top of the connection (frames, streams, flow control) and HPACK:
//
//   request(headers)  opens a stream: HEADERS now — or later, when the server's
//                     SETTINGS_MAX_CONCURRENT_STREAMS leaves room (waiting
//                     requests keep their order, and their stream ids rise)
//   write(bytes)      body bytes, sent as the windows allow, queued meanwhile
//   end()             the body is complete (END_STREAM)
//   cancel()          RST_STREAM CANCEL: the server drops the request
//
// BACKPRESSURE. write() always takes the bytes, but a stream whose queue grows
// past `high_water` is no longer writable(); when it drains below half of that,
// on_writable() says so. A producer that waits for it never holds more than
// about high_water per stream — the memory a recorder can plan with.
//
// What the server answers: on_response (status and headers, checked as
// RFC 9113 §8.3 says), on_body, on_done. Failures — the server reset the
// stream, refused it, never processed it (GOAWAY), or answered malformed —
// come as on_failed, with whether retrying elsewhere is safe (the server did
// not process the request: REFUSED_STREAM, or above the GOAWAY's last stream).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>

#include "core/bytes.h"
#include "http2/connection.h"
#include "http2/hpack.h"

namespace wr::http2 {

class Client {
 public:
  struct Events {
    std::function<void(uint32_t stream, int status, const hpack::HeaderList& headers)> on_response;
    std::function<void(uint32_t stream, const uint8_t* data, size_t size)> on_body;
    std::function<void(uint32_t stream)> on_done;  // the response is complete
    // The request failed. `retry_safe`: the server never processed it.
    std::function<void(uint32_t stream, Error error, bool retry_safe, const std::string& why)> on_failed;
    std::function<void(uint32_t stream)> on_writable;  // drained below high_water / 2
    std::function<void(Error error, const std::string& why)> on_closed;  // the connection ended
    std::function<void(const std::array<uint8_t, 8>& data)> on_ping_ack;  // C1.23b: our PING came back
  };

  explicit Client(Events events, size_t high_water = 64 * 1024);

  void start();  // the preface and our SETTINGS
  // Bytes from the server. False once the connection is closed.
  bool receive(const uint8_t* data, size_t size);
  Bytes take_output();
  bool has_output() const { return h2_.has_output(); }

  // A request; `end_stream`: no body follows. Returns its stream id (0 when the
  // connection is going away or closed).
  uint32_t request(const hpack::HeaderList& headers, bool end_stream);
  // Body bytes. False once the stream has ended, failed or been cancelled.
  bool write(uint32_t stream, const uint8_t* data, size_t size);
  void end(uint32_t stream);
  void cancel(uint32_t stream);
  void close();  // a clean GOAWAY
  // C1.23b: a PING (answered by the server's HTTP/2 layer at once, whatever its application does).
  void ping(const std::array<uint8_t, 8>& data) { h2_.ping(data); }

  bool writable(uint32_t stream) const { return buffered(stream) < high_water_; }
  size_t buffered(uint32_t stream) const;  // body bytes not sent yet
  size_t active() const;
  size_t queued_capacity() const { return h2_.queued_capacity(); }  // memory held for waiting DATA                   // requests started and not finished
  size_t waiting() const { return waiting_.size(); }
  bool closed() const { return h2_.closed() || closed_; }
  const Connection& connection() const { return h2_; }

 private:
  struct Request {
    hpack::HeaderList headers;  // until started
    bool started = false, ended = false, done = false, failed = false, cancelled = false;
    bool response_seen = false, was_full = false;
    Bytes pending;             // body written before the stream started
  };
  void start_waiting();
  void after_input();
  void fail_request(uint32_t stream, Error error, bool retry_safe, const std::string& why);

  Events ev_;
  size_t high_water_;
  Connection h2_;
  hpack::Encoder encoder_;
  hpack::Decoder decoder_;
  std::map<uint32_t, Request> requests_;
  std::deque<uint32_t> waiting_;  // requests not started yet (the server's stream limit)
  bool closed_ = false, closed_reported_ = false;
};

}  // namespace wr::http2
