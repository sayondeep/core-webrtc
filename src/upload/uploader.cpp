// uploader.cpp — Step C1.20a: ordered, resending uploads over one connection. See uploader.h.

#include "upload/uploader.h"

#include <algorithm>
#include <cstring>

namespace wr::upload {

namespace {

bool is_manifest_type(const std::string& t) { return t == "application/dash+xml" || t == "application/vnd.apple.mpegurl"; }

const char* method_name(ingest::Method m) { return m == ingest::Method::post ? "POST" : "PUT"; }

}  // namespace

const char* state_name(State s) {
  switch (s) {
    case State::idle: return "idle";
    case State::connecting: return "connecting";
    case State::connected: return "connected";
    case State::waiting: return "waiting";
    case State::failed: return "failed";
  }
  return "?";
}

bool parse_url(const std::string& url, Endpoint* out, std::string* error) {
  auto bad = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  Endpoint e;
  size_t at = 0;
  if (url.compare(0, 8, "https://") == 0) at = 8;
  else if (url.compare(0, 7, "http://") == 0) at = 7, e.tls = false, e.port = 80;
  else return bad("not an https:// URL");
  if (url.find('?') != std::string::npos || url.find('#') != std::string::npos)
    return bad("a publishing point has no '?' or '#'");
  const size_t slash = url.find('/', at);
  if (slash == std::string::npos) return bad("no path: a publishing point ends with '/'");
  std::string authority = url.substr(at, slash - at);
  e.path = url.substr(slash);
  if (e.path.back() != '/') return bad("a publishing point ends with '/'");
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(']') == std::string::npos) {
    const std::string port = authority.substr(colon + 1);
    if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return bad("a bad port");
    const unsigned long p = std::stoul(port);
    if (p == 0 || p > 65535) return bad("a bad port");
    e.port = uint16_t(p);
    authority = authority.substr(0, colon);
  }
  if (authority.empty()) return bad("no host");
  e.host = authority;
  *out = e;
  return true;
}

Uploader::Uploader(UploaderConfig config, UploaderEvents events) : config_(std::move(config)), ev_(std::move(events)) {
  config_.tls.role = tls::Role::client;
  if (config_.tls.server_name.empty()) config_.tls.server_name = config_.endpoint.host;
  config_.tls.alpn = {"h2"};
}

Uploader::~Uploader() = default;

std::string Uploader::folder_of(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == std::string::npos ? "" : path.substr(0, slash);
}

Uploader::Item* Uploader::find(uint64_t id) {
  for (Item& i : items_)
    if (i.id == id) return &i;
  return nullptr;
}

Uploader::Item* Uploader::by_stream(uint32_t stream) {
  for (Item& i : items_)
    if (i.stream == stream) return &i;
  return nullptr;
}

void Uploader::set_state(State s, const std::string& why) {
  if (state_ == s) return;
  state_ = s;
  if (ev_.on_state) ev_.on_state(s, why);
}

// ---------------------------------------------------------------------------
// What the session hands over
// ---------------------------------------------------------------------------

bool Uploader::upload(ingest::Upload&& u, std::string* error) {
  if (state_ == State::failed) {
    if (error) *error = "the upload has failed";
    return false;
  }
  Item item;
  item.id = next_id_++;
  item.copy = std::move(u.body);
  u.body.clear();
  item.kind = is_manifest_type(u.content_type) ? Kind::manifest
              : item.copy.size() >= 8 && std::memcmp(item.copy.data() + 4, "ftyp", 4) == 0 ? Kind::header
                                                                                            : Kind::segment;
  item.head = std::move(u);
  if (item.kind == Kind::header) {  // kept per track: "resend the CMAF header after any error response"
    ingest::Upload h = item.head;
    h.body = item.copy;
    headers_[folder_of(h.path)] = std::move(h);
  }
  trim(item.copy.size());
  kept_bytes_ += item.copy.size();
  items_.push_back(std::move(item));
  need_connection();
  pump();
  return true;
}

uint64_t Uploader::begin(ingest::Upload&& head, std::string* error) {
  if (state_ == State::failed) {
    if (error) *error = "the upload has failed";
    return 0;
  }
  Item item;
  item.id = next_id_++;
  item.head = std::move(head);
  item.streamed = true;
  item.ended = false;
  items_.push_back(std::move(item));
  need_connection();
  pump();
  return items_.back().id;
}

bool Uploader::body(uint64_t id, const uint8_t* data, size_t size, std::string* error) {
  if (state_ == State::failed) {
    if (error) *error = "the upload has failed";
    return false;
  }
  Item* item = find(id);
  if (!item) return true;  // lost already: the session goes on, the bytes go nowhere
  if (item->kept) {
    trim(size);
    item = find(id);  // trim may have let this one go
    if (!item) return true;
    if (item->kept) {
      item->copy.insert(item->copy.end(), data, data + size);
      kept_bytes_ += size;
    }
  }
  if (item->stream && h2_) h2_->write(item->stream, data, size);  // live, chunk by chunk
  return true;
}

bool Uploader::end(uint64_t id, std::string* error) {
  if (state_ == State::failed) {
    if (error) *error = "the upload has failed";
    return false;
  }
  Item* item = find(id);
  if (!item) return true;
  item->ended = true;
  if (item->stream && h2_) h2_->end(item->stream);
  pump();
  return true;
}

// The resend budget: let the oldest segments' copies go until `incoming` more fits.
// Manifests and headers are never let go (small, and needed for order).
void Uploader::trim(size_t incoming) {
  while (kept_bytes_ + incoming > config_.resend_budget) {
    Item* oldest = nullptr;
    for (Item& i : items_)
      if (i.kind == Kind::segment && i.kept && !i.copy.empty()) {
        oldest = &i;
        break;
      }
    if (!oldest) return;
    kept_bytes_ -= oldest->copy.size();
    Bytes().swap(oldest->copy);
    oldest->kept = false;
    if (!oldest->stream) {  // never sent, and now it never can be
      lose(oldest->id, "let go before it could be sent (resend budget)");
    }
  }
}

// ---------------------------------------------------------------------------
// The connection
// ---------------------------------------------------------------------------

void Uploader::need_connection() {
  if (state_ != State::idle) return;  // connecting, connected, waiting (its deadline) or failed
  set_state(State::connecting);
  deadline_ = now_ms_ + config_.connect_timeout_ms;
}

void Uploader::tcp_connected() {
  bury();
  if (state_ != State::connecting) return;
  tcp_open_ = true;
  close_ = false;
  connections_++;
  start_connection_layers();
}

void Uploader::start_connection_layers() {
  http2::Client::Events he;
  auto status = std::make_shared<std::map<uint32_t, int>>();
  auto text = std::make_shared<std::map<uint32_t, std::string>>();
  he.on_response = [status](uint32_t s, int st, const http2::hpack::HeaderList&) { (*status)[s] = st; };
  he.on_body = [text](uint32_t s, const uint8_t* d, size_t n) {
    std::string& t = (*text)[s];
    if (t.size() < 200) t.append(reinterpret_cast<const char*>(d), std::min(n, size_t(200) - t.size()));
  };
  he.on_done = [this, status, text](uint32_t s) {
    const int st = (*status)[s];
    std::string why = (*text)[s];
    status->erase(s);
    text->erase(s);
    while (!why.empty() && (why.back() == '\n' || why.back() == '\r')) why.pop_back();
    Item* item = by_stream(s);
    if (!item) return;
    item->answer = why.empty() ? std::to_string(st) : std::to_string(st) + " " + why;
    answered(s, st);
  };
  he.on_failed = [this](uint32_t s, http2::Error, bool retry_safe, const std::string& why) { stream_failed(s, retry_safe, why); };
  he.on_closed = [this](http2::Error, const std::string& why) {
    connection_lost("the HTTP/2 connection closed" + (why.empty() ? std::string() : ": " + why));
  };
  h2_ = std::make_unique<http2::Client>(he, config_.high_water);
  h2_->start();
  if (!config_.endpoint.tls) return on_secure();
  tls::Session::Events te;
  te.on_connected = [this](const tls::Peer&) { on_secure(); };
  te.on_data = [this](const uint8_t* d, size_t n) {
    if (h2_) h2_->receive(d, n);
  };
  te.on_failed = [this](tls::Failure f, const std::string& why) {
    // A certificate the server refuses, or one we refuse: a setting, not an outage.
    if (f == tls::Failure::certificate || f == tls::Failure::no_certificate || f == tls::Failure::config ||
        f == tls::Failure::alpn || f == tls::Failure::version)
      return fail("TLS: " + why);
    connection_lost("TLS: " + why);
  };
  te.on_closed = [this] { connection_lost("the server closed TLS (close_notify)"); };
  tls_ = std::make_unique<tls::Session>(config_.tls, te);
  std::string why;
  if (!tls_->start(&why)) fail("TLS: " + why);
}

void Uploader::on_secure() {
  secure_ = true;
  deadline_ = -1;
  backoff_ms_ = 0;
  set_state(State::connected);
  pump();
}

void Uploader::tcp_failed(const std::string& why) {
  bury();
  tcp_open_ = false;
  close_ = false;
  if (state_ == State::connecting || state_ == State::connected) connection_lost(why);
}

void Uploader::connection_lost(const std::string& why) {
  if (state_ != State::connecting && state_ != State::connected) return;
  secure_ = false;
  close_ = tcp_open_;  // the driver closes the socket
  // Whatever was on the wire is cut short: from its copy, or lost.
  std::vector<std::string> folders;
  for (size_t i = 0; i < items_.size();) {
    Item& item = items_[i];
    if (!item.stream) {
      i++;
      continue;
    }
    item.stream = 0;
    if (!item.kept) {
      const uint64_t id = item.id;
      lose(id, "cut short by a lost connection, and its copy was let go (resend budget)");
      continue;  // erased: same index
    }
    if (item.kind == Kind::segment) folders.push_back(folder_of(item.head.path));
    i++;
  }
  for (const std::string& f : folders) resend_header_before(f);
  // The layers go once their callbacks have returned (bury, at the driver's next call).
  old_tls_ = std::move(tls_);
  old_h2_ = std::move(h2_);
  if (items_.empty()) {
    set_state(State::idle, why);
    deadline_ = -1;
    return;
  }
  backoff_ms_ = backoff_ms_ ? std::min(backoff_ms_ * 2, config_.backoff_max_ms) : config_.backoff_first_ms;
  deadline_ = now_ms_ + backoff_ms_;
  set_state(State::waiting, why + " — again in " + std::to_string(backoff_ms_) + " ms");
}

void Uploader::tick(int64_t now_ms) {
  bury();
  now_ms_ = now_ms;
  if (deadline_ < 0 || now_ms < deadline_) return;
  deadline_ = -1;
  if (state_ == State::connecting) return connection_lost("no connection within " + std::to_string(config_.connect_timeout_ms) + " ms");
  if (state_ == State::waiting) {
    set_state(State::idle);
    if (!items_.empty()) need_connection();
  }
}

int64_t Uploader::next_deadline() const { return deadline_; }

void Uploader::receive(const uint8_t* data, size_t size) {
  bury();
  if (tls_) tls_->receive(data, size);
  else if (h2_) h2_->receive(data, size);
  pump();
}

Bytes Uploader::take_output() {
  bury();
  Bytes out = h2_ ? h2_->take_output() : Bytes();
  if (tls_) {
    if (!out.empty()) tls_->write(out.data(), out.size());
    out = tls_->take_output();
  }
  return out;
}

bool Uploader::has_output() const { return (h2_ && h2_->has_output()) || (tls_ && tls_->has_output()); }

// ---------------------------------------------------------------------------
// Order and sending
// ---------------------------------------------------------------------------

// A manifest or header starts only when everything before it is answered (it is first);
// a segment when no manifest or header before it is still unanswered.
bool Uploader::may_start(size_t index) const {
  const Item& item = items_[index];
  if (item.kind != Kind::segment) return index == 0;
  for (size_t i = 0; i < index; i++)
    if (items_[i].kind != Kind::segment) return false;
  return true;
}

void Uploader::pump() {
  if (state_ != State::connected || !secure_ || !h2_) return;
  for (size_t i = 0; i < items_.size();) {
    Item& item = items_[i];
    if (item.stream) {
      i++;
      continue;
    }
    if (!item.kept) {  // waiting, but its copy is gone: it can never be sent whole
      lose(item.id, "let go before it could be sent (resend budget)");
      continue;
    }
    if (!may_start(i)) break;  // everything after it waits too
    send(item);
    if (state_ != State::connected) return;
    i++;
  }
}

void Uploader::send(Item& item) {
  const Endpoint& ep = config_.endpoint;
  const bool default_port = ep.port == (ep.tls ? 443 : 80);
  http2::hpack::HeaderList h = {{":method", method_name(item.head.method)},
                         {":scheme", ep.tls ? "https" : "http"},
                         {":authority", default_port ? ep.host : ep.host + ":" + std::to_string(ep.port)},
                         {":path", ep.path + item.head.path}};
  if (!item.head.content_type.empty()) h.push_back({"content-type", item.head.content_type});
  for (const auto& x : item.head.headers) h.push_back({x.first, x.second});
  const bool no_body = item.ended && item.copy.empty();
  const uint32_t stream = h2_->request(h, no_body);
  if (!stream) return connection_lost("the server is going away (GOAWAY): a new connection");
  item.stream = stream;
  item.attempts++;
  if (!item.copy.empty()) h2_->write(stream, item.copy.data(), item.copy.size());
  if (item.ended && !no_body) h2_->end(stream);
}

// ---------------------------------------------------------------------------
// Answers
// ---------------------------------------------------------------------------

void Uploader::answered(uint32_t stream, int status) {
  Item* item = by_stream(stream);
  if (!item) return;
  if (ev_.on_answer) ev_.on_answer(item->head.path, status, item->attempts);
  if (status >= 200 && status <= 299) {
    kept_bytes_ -= item->copy.size();
    const uint64_t id = item->id;
    items_.erase(std::find_if(items_.begin(), items_.end(), [id](const Item& i) { return i.id == id; }));
    pump();
    return;
  }
  const std::string what = item->head.path + ": " + (item->answer.empty() ? std::to_string(status) : item->answer);
  if (status == 404 || status == 415) return fail(what);  // no publishing point, a type it does not take: settings
  // "Resend the CMAF header after any error response" — before this one goes again: it is off
  // the wire first, so the header lands in front of it.
  item->stream = 0;
  if (item->kind != Kind::header) {
    const std::string folder = folder_of(item->head.path);
    const uint64_t id = item->id;
    resend_header_before(folder);
    item = find(id);
    if (!item) return;
  }
  if (status == 400 || status == 403) {
    if (item->resent_after_4xx || !config_.rules.resend_after_400_403) return fail(what);
    item->resent_after_4xx = true;
  } else if (status != 412 && status < 500) {
    return fail(what + " (an answer the uploader does not handle)");
  }
  again(*item, what, true);
  pump();
}

void Uploader::stream_failed(uint32_t stream, bool retry_safe, const std::string& why) {
  Item* item = by_stream(stream);
  if (!item) return;
  again(*item, item->head.path + ": " + why, !retry_safe);
  pump();
}

void Uploader::again(Item& item, const std::string& why, bool counts) {
  item.stream = 0;
  if (!counts) item.attempts = std::max(0, item.attempts - 1);
  if (!item.kept) return lose(item.id, why + " — cut short, and its copy was let go (resend budget)");
  if (item.attempts >= config_.max_attempts) {
    if (item.kind != Kind::segment) return fail(why + " — after " + std::to_string(item.attempts) + " attempts");
    return lose(item.id, why + " — after " + std::to_string(item.attempts) + " attempts");
  }
}

void Uploader::resend_header_before(const std::string& folder) {
  if (!config_.rules.resend_header_after_error) return;
  auto h = headers_.find(folder);
  if (h == headers_.end()) return;
  // Already waiting to go? Nothing to add.
  size_t first = items_.size();
  for (size_t i = 0; i < items_.size(); i++) {
    const Item& it = items_[i];
    if (folder_of(it.head.path) != folder) continue;
    if (it.kind == Kind::header && !it.stream) return;
    if (first == items_.size() && !it.stream) first = i;
  }
  Item item;
  item.id = next_id_++;
  item.kind = Kind::header;
  item.head = h->second;  // the original request: path, type, method, headers
  item.copy = item.head.body;
  item.head.body.clear();
  kept_bytes_ += item.copy.size();
  items_.insert(items_.begin() + long(first), std::move(item));
}

void Uploader::lose(uint64_t id, const std::string& why) {
  auto it = std::find_if(items_.begin(), items_.end(), [id](const Item& i) { return i.id == id; });
  if (it == items_.end()) return;
  kept_bytes_ -= it->copy.size();
  const std::string path = it->head.path;
  items_.erase(it);
  lost_++;
  if (ev_.on_lost) ev_.on_lost(path, why);
}

void Uploader::bury() {
  old_tls_.reset();
  old_h2_.reset();
}

void Uploader::fail(const std::string& why) {
  if (state_ == State::failed) return;
  secure_ = false;
  old_tls_ = std::move(tls_);
  old_h2_ = std::move(h2_);
  close_ = tcp_open_;
  deadline_ = -1;
  set_state(State::failed, why);
  if (ev_.on_failed) ev_.on_failed(why);
}

}  // namespace wr::upload
