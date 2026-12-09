// server.h — a small HTTP + WebSocket server on the event loop (Step 11).
//
// This is the loop from apps/http_server.cpp (Step 10) turned into a reusable
// class, with one addition: a connection can SWITCH PROTOCOLS.
//
//   accept ──► HTTP mode: parse request
//                 │  ordinary request  ──► respond, close
//                 │  WebSocket upgrade ──► respond 101, stay open
//                 ▼
//              WebSocket mode: parse frames, assemble messages,
//              answer ping with pong, handle close — for as long as both
//              sides keep the TCP connection open.
//
// The application only supplies callbacks. Step 12's signaling server is this
// class plus ~100 lines of room logic.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "core/loop.h"
#include "core/tcp.h"
#include "http/http.h"
#include "ws/websocket.h"

namespace wr {

class WebServer {
 public:
  using ClientId = int;  // the socket fd — unique while the connection is open

  struct Handlers {
    // Answer an ordinary HTTP request.
    std::function<http::Response(const http::Request&, const SocketAddr& peer)> on_http;
    // May this upgrade request become a WebSocket? (e.g. check the path). Default: no.
    std::function<bool(const http::Request&)> accept_ws;
    std::function<void(ClientId, const http::Request&)> on_ws_open;
    // A complete message (fragments already joined). is_text: text vs binary.
    std::function<void(ClientId, bool is_text, const std::string& payload)> on_ws_message;
    std::function<void(ClientId)> on_ws_close;
  };

  WebServer(EventLoop& loop, Handlers handlers) : loop_(loop), h_(std::move(handlers)) {}

  bool listen(uint16_t port);
  // The port actually listened on: after listen(0), the one the OS picked
  // (Step R4a: tests use it, so parallel test runs never fight over a port).
  uint16_t port() const { return listener_.local_addr().port(); }

  // Send one WebSocket message to a client. False if the client is gone.
  bool ws_send(ClientId id, const std::string& payload, bool is_text = true);
  // Start the closing handshake: send a close frame, then drop the connection.
  void ws_close(ClientId id, uint16_t code = ws::kCloseNormal, const std::string& reason = "");

  bool verbose = false;  // print every frame — useful while learning the protocol

 private:
  struct Client {
    TcpConnection conn;
    http::RequestParser http;
    bool is_ws = false;
    ws::FrameParser frames;
    // A message being assembled from fragments (FIN = 0 ... FIN = 1).
    bool assembling = false;
    bool assembling_text = false;
    std::string partial;
    bool close_after_flush = false;
  };

  void on_accept();
  void on_readable(ClientId id);
  void handle_http(ClientId id, Client& c);
  void handle_ws_bytes(ClientId id, Client& c);
  bool handle_frame(ClientId id, Client& c, const ws::Frame& f);  // false = connection dropped
  void send_raw(ClientId id, Client& c, const std::string& bytes, bool close_after);
  void drop(ClientId id, const char* why);

  EventLoop& loop_;
  Handlers h_;
  TcpListener listener_;
  std::map<ClientId, Client> clients_;
};

}  // namespace wr
