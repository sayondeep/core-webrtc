// client.cpp — Step C1.18b: an HTTP/2 client for uploads. See client.h.

#include "http2/client.h"

#include "http2/message.h"

namespace wr::http2 {

Client::Client(Events events, size_t high_water)
    : ev_(std::move(events)), high_water_(high_water), h2_(Role::client, [this] {
        Connection::Events e;
        e.on_headers = [this](uint32_t stream, const Bytes& block, bool end_stream) {
          hpack::HeaderList headers;
          std::string why;
          if (!decoder_.decode(block, headers, &why)) {
            h2_.goaway(Error::compression_error, why);
            return;
          }
          auto it = requests_.find(stream);
          if (it == requests_.end() || it->second.failed) return;
          Request& r = it->second;
          if (!r.response_seen) {
            int status = 0;
            int64_t length = -1;
            if (!check_response(headers, &status, &length, &why)) {
              h2_.send_rst_stream(stream, Error::protocol_error);
              fail_request(stream, Error::protocol_error, false, "malformed response: " + why);
              return;
            }
            if (status < 200) return;  // 1xx: an interim answer, the real one follows
            r.response_seen = true;
            if (ev_.on_response) ev_.on_response(stream, status, headers);
          }  // else trailers: nothing to do with them
          if (end_stream && !r.done) {
            r.done = true;
            if (ev_.on_done) ev_.on_done(stream);
          }
        };
        e.on_discarded_headers = [this](uint32_t, const Bytes& block) {
          hpack::HeaderList unused;
          std::string why;
          if (!decoder_.decode(block, unused, &why)) h2_.goaway(Error::compression_error, why);
        };
        e.on_data = [this](uint32_t stream, const uint8_t* data, size_t size, bool end_stream) {
          auto it = requests_.find(stream);
          if (it == requests_.end() || it->second.failed) return;
          if (size && ev_.on_body) ev_.on_body(stream, data, size);
          if (end_stream && !it->second.done) {
            it->second.done = true;
            if (ev_.on_done) ev_.on_done(stream);
          }
        };
        e.on_rst_stream = [this](uint32_t stream, Error error) {
          auto it = requests_.find(stream);
          if (it == requests_.end()) return;
          // NO_ERROR after a complete response: "stop sending, I have what I need" (§8.1).
          if (error == Error::no_error && it->second.done) return;
          fail_request(stream, error, error == Error::refused_stream, std::string("reset by the server: ") + error_name(error));
        };
        e.on_goaway = [this](uint32_t last, Error, const std::string&) {
          // Streams above `last` were never processed: safe to retry on a new connection.
          for (auto& kv : requests_)
            if (kv.first > last && !kv.second.done && !kv.second.failed)
              fail_request(kv.first, Error::refused_stream, true, "not processed (GOAWAY)");
        };
        e.on_settings = [this](const Settings&) { start_waiting(); };
        e.on_ping_ack = [this](const std::array<uint8_t, 8>& d) {
          if (ev_.on_ping_ack) ev_.on_ping_ack(d);
        };
        return e;
      }()) {}

void Client::start() { h2_.start(); }

Bytes Client::take_output() { return h2_.take_output(); }

bool Client::receive(const uint8_t* data, size_t size) {
  const bool ok = h2_.receive(data, size);
  after_input();
  return ok;
}

void Client::fail_request(uint32_t stream, Error error, bool retry_safe, const std::string& why) {
  Request& r = requests_[stream];
  if (r.failed || r.done) return;
  r.failed = true;
  r.pending.clear();
  if (ev_.on_failed) ev_.on_failed(stream, error, retry_safe, why);
}

size_t Client::active() const {
  size_t n = 0;
  for (const auto& kv : requests_) n += kv.second.started && !kv.second.done && !kv.second.failed && !kv.second.cancelled;
  return n;
}

size_t Client::buffered(uint32_t stream) const {
  auto it = requests_.find(stream);
  if (it == requests_.end()) return 0;
  return it->second.started ? h2_.buffered(stream) : it->second.pending.size();
}

uint32_t Client::request(const hpack::HeaderList& headers, bool end_stream) {
  if (closed() || h2_.peer_going_away()) return 0;
  const uint32_t stream = h2_.open_stream();
  Request& r = requests_[stream];
  r.headers = headers;
  r.ended = end_stream;
  waiting_.push_back(stream);
  start_waiting();
  return stream;
}

// Start waiting requests while the server's concurrent-stream limit leaves room — in order,
// so stream ids rise in the order the streams open (§5.1.1).
void Client::start_waiting() {
  while (!waiting_.empty() && !closed() && active() < h2_.peer_settings().max_concurrent_streams) {
    const uint32_t stream = waiting_.front();
    waiting_.pop_front();
    Request& r = requests_[stream];
    if (r.failed || r.cancelled) continue;
    Bytes block;
    encoder_.encode(r.headers, block);
    r.headers.clear();
    r.started = true;
    const bool no_body = r.ended && r.pending.empty();
    h2_.send_headers(stream, block, no_body);
    if (!r.pending.empty() || (r.ended && !no_body)) h2_.send_data(stream, r.pending.data(), r.pending.size(), r.ended);
    r.pending.clear();
  }
}

bool Client::write(uint32_t stream, const uint8_t* data, size_t size) {
  auto it = requests_.find(stream);
  if (it == requests_.end() || it->second.ended || it->second.failed || it->second.cancelled || closed()) return false;
  Request& r = it->second;
  if (!r.started) r.pending.insert(r.pending.end(), data, data + size);
  else h2_.send_data(stream, data, size, false);
  if (!writable(stream)) r.was_full = true;
  return true;
}

void Client::end(uint32_t stream) {
  auto it = requests_.find(stream);
  if (it == requests_.end() || it->second.ended || it->second.failed || it->second.cancelled) return;
  it->second.ended = true;
  if (it->second.started) h2_.send_data(stream, nullptr, 0, true);
}

void Client::cancel(uint32_t stream) {
  auto it = requests_.find(stream);
  if (it == requests_.end() || it->second.done || it->second.failed || it->second.cancelled) return;
  it->second.cancelled = true;
  it->second.pending.clear();
  if (it->second.started) h2_.send_rst_stream(stream, Error::cancel);
  start_waiting();  // its place under the server's limit is free
}

void Client::close() {
  closed_ = true;
  h2_.goaway(Error::no_error);
}

void Client::after_input() {
  // Finished requests free places under the server's limit; drained queues become writable.
  start_waiting();
  for (auto& kv : requests_) {
    Request& r = kv.second;
    if (r.was_full && buffered(kv.first) < high_water_ / 2 && !r.failed && !r.cancelled) {
      r.was_full = false;
      if (ev_.on_writable) ev_.on_writable(kv.first);
    }
  }
  for (auto it = requests_.begin(); it != requests_.end();) {  // forget what is over
    const Request& r = it->second;
    const bool over = (r.done && (r.ended || r.cancelled)) || r.failed || (r.cancelled && !r.started);
    it = over && h2_.buffered(it->first) == 0 ? requests_.erase(it) : std::next(it);
  }
  if (h2_.closed() && !closed_reported_) {
    closed_reported_ = true;
    for (auto& kv : requests_)
      if (!kv.second.done && !kv.second.failed) fail_request(kv.first, h2_.error(), false, "the connection closed: " + h2_.error_text());
    if (ev_.on_closed) ev_.on_closed(h2_.error(), h2_.error_text());
  }
}

}  // namespace wr::http2
