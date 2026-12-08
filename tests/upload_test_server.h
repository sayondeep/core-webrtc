// upload_test_server.h — Steps C1.20a/b: a receiving entity in memory for the uploader and
// recorder tests — TLS (optional) → HTTP/2 → ingest::Receiver → a stored tree. It can be told to
// answer with errors first. Bytes in through give(), out through take(); connect() = a new connection.

#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "http2/message.h"
#include "ingest/receiver.h"
#include "tls/session.h"
#include "tls_test_ca.h"

namespace wr::test_server {

// A receiving entity in memory: TLS (optional) → HTTP/2 → ingest::Receiver → a stored tree.
struct Server {
  ingest::Receiver receiver{ingest::ReceiverConfig{{"/up/"}}};
  std::map<std::string, Bytes> store;
  std::map<std::string, std::vector<int>> answer_first;  // path below /up/ → statuses to answer before the real one
  std::vector<std::string> log;                           // "PUT path 201"
  int open = 0;
  bool manifest_while_open = false;  // a manifest arrived while another request was still unanswered
  bool use_tls;
  http2::Settings settings;  // C1.23a: e.g. initial_window_size 0 — a server that takes no data
  bool issue_tickets = false;  // C1.25: a TLS 1.3 session ticket after the handshake (push_av_server's Python ssl does)
  std::unique_ptr<tls::Session> tls;
  std::unique_ptr<http2::Connection> h2;
  http2::hpack::Decoder decoder;
  struct Request {
    http2::RequestInfo info;
    std::string type;
    Bytes body;
  };
  std::map<uint32_t, Request> requests;

  explicit Server(bool tls_on = true) : use_tls(tls_on) {}

  void connect() {
    requests.clear();
    open = 0;
    decoder = http2::hpack::Decoder();
    http2::Connection::Events e;
    e.on_headers = [this](uint32_t s, const Bytes& block, bool end) {
      http2::hpack::HeaderList h;
      decoder.decode(block, h);
      Request& r = requests[s];
      http2::check_request(h, &r.info);
      for (const auto& x : h)
        if (x.name == "content-type") r.type = x.value;
      open++;
      if ((r.type == "application/dash+xml" || r.type == "application/vnd.apple.mpegurl") && open > 1) manifest_while_open = true;
      if (end) complete(s);
    };
    e.on_data = [this](uint32_t s, const uint8_t* d, size_t n, bool end) {
      auto it = requests.find(s);
      if (it == requests.end()) return;
      it->second.body.insert(it->second.body.end(), d, d + n);
      if (end) complete(s);
    };
    e.on_rst_stream = [this](uint32_t s, http2::Error) {
      if (requests.erase(s)) open--;
    };
    h2 = std::make_unique<http2::Connection>(http2::Role::server, e, settings);
    h2->start();
    tls.reset();
    if (!use_tls) return;
    tls::Config c;
    c.role = tls::Role::server;
    c.identity = test_ca::server_identity();
    c.alpn = {"h2"};
    c.issue_tickets = issue_tickets;
    tls::Session::Events te;
    te.on_data = [this](const uint8_t* d, size_t n) { h2->receive(d, n); };
    tls = std::make_unique<tls::Session>(c, te);
    tls->start();
  }
  void complete(uint32_t s) {
    Request r = std::move(requests[s]);
    requests.erase(s);
    open--;
    const std::string rel = r.info.path.size() > 4 ? r.info.path.substr(4) : r.info.path;
    int status;
    std::string reason = "stored";
    auto f = answer_first.find(rel);
    if (f != answer_first.end() && !f->second.empty()) {
      status = f->second.front();
      reason = "told to";
      f->second.erase(f->second.begin());
    } else {
      ingest::Verdict v = receiver.handle(r.info.method, r.info.path, r.type, r.body);
      status = v.status;
      reason = v.reason;
      if (v.action == ingest::Verdict::Action::store) store[rel] = r.body;
    }
    log.push_back(r.info.method + " " + rel + " " + std::to_string(status));
    Bytes block;
    http2::hpack::Encoder().encode({{":status", std::to_string(status)}, {"content-type", "text/plain"}}, block);
    h2->send_headers(s, block, false);
    h2->send_data(s, reinterpret_cast<const uint8_t*>(reason.data()), reason.size(), true);
  }
  Bytes take() {
    Bytes out = h2 ? h2->take_output() : Bytes();
    if (tls) {
      if (!out.empty()) tls->write(out.data(), out.size());
      out = tls->take_output();
    }
    return out;
  }
  void give(const Bytes& b) {
    if (tls) tls->receive(b.data(), b.size());
    else if (h2) h2->receive(b.data(), b.size());
  }
};


}  // namespace wr::test_server
