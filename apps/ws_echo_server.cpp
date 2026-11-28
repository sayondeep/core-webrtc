// ws_echo_server — Step 11: HTTP + WebSocket on one port; echoes every message.
//
//   ./build/ws_echo_server            (port 8080, serves ./web)
//   open http://localhost:8080/ws.html
//
// What to watch in this terminal:
//   - "upgrade: key ... -> accept ..."  the handshake (SHA-1 + Base64 of the key)
//   - "<- frame text fin=1 masked=1"    every frame the browser sends is masked
//   - "-> frame text"                   our replies are not
//   - a 100 kB message arrives as ONE frame with a 64-bit length field
//   - closing the tab sends a close frame (or just drops TCP)
//
// The connection stays open: unlike HTTP, the server can send at any time.
// That property is what signaling needs in Step 12.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/loop.h"
#include "ws/server.h"

using namespace wr;

int main(int argc, char** argv) {
  uint16_t port = argc > 1 ? uint16_t(std::atoi(argv[1])) : 8080;
  std::string root = argc > 2 ? argv[2] : "web";
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  EventLoop loop;
  WebServer* self = nullptr;

  WebServer::Handlers h;
  h.on_http = [&](const http::Request& req, const SocketAddr&) {
    if (req.method != "GET") return http::text_response(405, "Method Not Allowed", "only GET here\n");
    return http::file_response(root, req.path());
  };
  h.accept_ws = [](const http::Request& req) { return req.path() == "/ws"; };
  h.on_ws_open = [&](WebServer::ClientId id, const http::Request&) {
    std::printf("[%d] WebSocket open\n", id);
    self->ws_send(id, "hello from your C++ WebSocket server");  // the server speaks first
  };
  h.on_ws_message = [&](WebServer::ClientId id, bool is_text, const std::string& msg) {
    if (is_text && msg.size() <= 80)
      std::printf("[%d] message: \"%s\"\n", id, msg.c_str());
    else
      std::printf("[%d] message: %zu bytes (%s)\n", id, msg.size(), is_text ? "text" : "binary");
    self->ws_send(id, msg, is_text);  // echo
  };
  h.on_ws_close = [](WebServer::ClientId id) { std::printf("[%d] WebSocket closed\n", id); };

  WebServer server(loop, h);
  self = &server;
  server.verbose = true;
  if (!server.listen(port)) return 1;
  std::printf("HTTP + WebSocket on http://localhost:%u/ws.html  (echo at ws://localhost:%u/ws)\n", port, port);

  loop.run();
  return 0;
}
