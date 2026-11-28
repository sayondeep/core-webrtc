#include "ws/server.h"

#include <cstdio>

namespace wr {

static const char* opcode_name(ws::Opcode op) {
  switch (op) {
    case ws::Opcode::Continuation: return "continuation";
    case ws::Opcode::Text: return "text";
    case ws::Opcode::Binary: return "binary";
    case ws::Opcode::Close: return "close";
    case ws::Opcode::Ping: return "ping";
    case ws::Opcode::Pong: return "pong";
  }
  return "?";
}

bool WebServer::listen(uint16_t port) {
  if (!listener_.listen(port)) return false;
  loop_.watch_readable(listener_.fd(), [this] { on_accept(); });
  return true;
}

void WebServer::on_accept() {
  while (auto conn = listener_.accept()) {
    ClientId id = conn->fd();
    if (verbose) std::printf("[%d] accepted from %s\n", id, conn->peer().to_string().c_str());
    clients_[id].conn = std::move(*conn);
    loop_.watch_readable(id, [this, id] { on_readable(id); });
  }
}

void WebServer::drop(ClientId id, const char* why) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  bool was_ws = it->second.is_ws;
  if (verbose) std::printf("[%d] closed (%s)\n", id, why);
  loop_.unwatch(id);
  clients_.erase(it);  // closes the socket
  if (was_ws && h_.on_ws_close) h_.on_ws_close(id);
}

// Queue bytes; if the kernel can't take them all now, finish when writable.
void WebServer::send_raw(ClientId id, Client& c, const std::string& bytes, bool close_after) {
  if (close_after) c.close_after_flush = true;
  if (!c.conn.send(bytes)) return drop(id, "send failed");
  if (!c.conn.has_pending()) {
    if (c.close_after_flush) drop(id, "done");
    return;
  }
  loop_.watch_writable(id, [this, id] {
    auto it = clients_.find(id);
    if (it == clients_.end()) return;
    if (!it->second.conn.flush()) return drop(id, "send failed");
    if (it->second.conn.has_pending()) return;  // still more to push
    loop_.unwatch_writable(id);
    if (it->second.close_after_flush) drop(id, "done");
  });
}

void WebServer::on_readable(ClientId id) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;

  uint8_t buf[4096];
  for (;;) {
    it = clients_.find(id);  // a handler may have dropped this client
    if (it == clients_.end()) return;
    Client& c = it->second;

    long n = c.conn.recv(buf, sizeof buf);
    if (n == TcpConnection::kWouldBlock) return;
    if (n == TcpConnection::kClosed) return drop(id, "peer closed");
    if (n == TcpConnection::kError) return drop(id, "error");

    if (c.is_ws) {
      c.frames.feed(buf, size_t(n));
      handle_ws_bytes(id, c);
    } else {
      http::ParseStatus st = c.http.feed(buf, size_t(n));
      if (st == http::ParseStatus::NeedMore) continue;
      if (st == http::ParseStatus::Error) {
        send_raw(id, c, http::text_response(400, "Bad Request", "malformed request\n").serialize(), true);
        return;
      }
      handle_http(id, c);
    }
  }
}

void WebServer::handle_http(ClientId id, Client& c) {
  const http::Request& req = c.http.request();
  if (verbose) std::printf("[%d] %s %s\n", id, req.method.c_str(), req.target.c_str());

  // ---- WebSocket upgrade: answer 101 and KEEP the connection ----------------
  if (req.header("Upgrade")) {
    bool wanted = h_.accept_ws && h_.accept_ws(req);
    http::Response resp = wanted ? ws::handshake_response(req)
                                 : http::text_response(404, "Not Found", "no WebSocket here\n");
    if (resp.status != 101) {
      resp.headers.emplace_back("Connection", "close");
      return send_raw(id, c, resp.serialize(), true);
    }
    if (verbose)
      std::printf("[%d] upgrade: key %s -> accept %s\n", id, req.header("Sec-WebSocket-Key")->c_str(),
                  resp.headers.back().second.c_str());
    c.is_ws = true;
    send_raw(id, c, resp.serialize(), false);
    if (clients_.find(id) == clients_.end()) return;
    if (h_.on_ws_open) h_.on_ws_open(id, req);
    if (clients_.find(id) == clients_.end()) return;

    // Bytes that arrived right behind the HTTP request are already WebSocket frames.
    std::string rest = c.http.take_leftover();
    if (!rest.empty()) {
      c.frames.feed(reinterpret_cast<const uint8_t*>(rest.data()), rest.size());
      handle_ws_bytes(id, c);
    }
    return;
  }

  // ---- Ordinary request: respond and close -----------------------------------
  http::Response resp = h_.on_http ? h_.on_http(req, c.conn.peer())
                                   : http::text_response(404, "Not Found", "not found\n");
  resp.headers.emplace_back("Connection", "close");
  send_raw(id, c, resp.serialize(), true);
}

void WebServer::handle_ws_bytes(ClientId id, Client& c) {
  ws::Frame f;
  for (;;) {
    ws::FrameParser::Status st = c.frames.next(f);
    if (st == ws::FrameParser::Status::NeedMore) return;
    if (st == ws::FrameParser::Status::Error) {
      // Tell the client why, then hang up.
      uint16_t code = c.frames.error_code();
      if (verbose) std::printf("[%d] protocol error, closing with %u\n", id, code);
      send_raw(id, c, ws::encode_frame(ws::Opcode::Close, ws::close_payload(code)), true);
      return;
    }
    if (!handle_frame(id, c, f)) return;  // client is gone; `c` is dangling
  }
}

bool WebServer::handle_frame(ClientId id, Client& c, const ws::Frame& f) {
  if (verbose)
    std::printf("[%d] <- frame %-12s fin=%d masked=%d len=%zu\n", id, opcode_name(f.opcode), f.fin, f.masked,
                f.payload.size());

  switch (f.opcode) {
    case ws::Opcode::Ping:
      // Keep-alive / liveness probe: answer with a pong carrying the same payload.
      send_raw(id, c, ws::encode_frame(ws::Opcode::Pong, f.payload), false);
      return clients_.count(id) != 0;

    case ws::Opcode::Pong:
      return true;  // an answer to a ping of ours; nothing to do

    case ws::Opcode::Close:
      // Closing handshake (§7): echo a close frame, then close the TCP connection.
      send_raw(id, c, ws::encode_frame(ws::Opcode::Close, f.payload.substr(0, 2)), true);
      return false;

    case ws::Opcode::Text:
    case ws::Opcode::Binary:
      if (c.assembling) {  // a new message may not start inside another one
        send_raw(id, c, ws::encode_frame(ws::Opcode::Close, ws::close_payload(ws::kCloseProtocolError)), true);
        return false;
      }
      c.assembling = true;
      c.assembling_text = f.opcode == ws::Opcode::Text;
      c.partial = f.payload;
      break;

    case ws::Opcode::Continuation:
      if (!c.assembling) {  // continuation of nothing
        send_raw(id, c, ws::encode_frame(ws::Opcode::Close, ws::close_payload(ws::kCloseProtocolError)), true);
        return false;
      }
      c.partial += f.payload;
      if (c.partial.size() > ws::FrameParser::kMaxPayload) {
        send_raw(id, c, ws::encode_frame(ws::Opcode::Close, ws::close_payload(ws::kCloseTooBig)), true);
        return false;
      }
      break;
  }

  if (!f.fin) return true;  // more fragments to come

  // FIN = 1: the message is complete. Hand it to the application.
  std::string message = std::move(c.partial);
  bool is_text = c.assembling_text;
  c.assembling = false;
  c.partial.clear();
  if (h_.on_ws_message) h_.on_ws_message(id, is_text, message);
  return clients_.count(id) != 0;  // the handler may have closed this client
}

bool WebServer::ws_send(ClientId id, const std::string& payload, bool is_text) {
  auto it = clients_.find(id);
  if (it == clients_.end() || !it->second.is_ws) return false;
  if (verbose) std::printf("[%d] -> frame %-12s len=%zu\n", id, is_text ? "text" : "binary", payload.size());
  // Server -> client frames are never masked.
  send_raw(id, it->second, ws::encode_frame(is_text ? ws::Opcode::Text : ws::Opcode::Binary, payload), false);
  return clients_.count(id) != 0;
}

void WebServer::ws_close(ClientId id, uint16_t code, const std::string& reason) {
  auto it = clients_.find(id);
  if (it == clients_.end() || !it->second.is_ws) return;
  send_raw(id, it->second, ws::encode_frame(ws::Opcode::Close, ws::close_payload(code, reason)), true);
}

}  // namespace wr
