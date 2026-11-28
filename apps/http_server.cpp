// http_server — Step 10: a minimal HTTP server on TCP, built on the same event loop.
//
//   ./build/http_server              (port 8080, serves the ./web directory)
//   ./build/http_server 9000 web
//
// then open  http://localhost:8080/  in Chrome.
//
// What to watch in this terminal:
//   - "accepted"   : one TCP connection per client socket (browsers open several)
//   - "recv N bytes": how TCP delivered the request — usually one piece on
//                     localhost, but never guaranteed
//   - the request line and headers Chrome really sends
//   - "closed"     : recv() returning 0 = the peer closed its side
//
// Routes:
//   GET /            -> web/index.html
//   GET /<file>      -> web/<file>
//   GET /whoami      -> the client's IP:port as this server sees it
//                       (the same idea as a STUN Binding response, over HTTP)
//
// Each response says "Connection: close" and the server closes the socket after
// sending it. Simple and correct; Step 11 keeps the socket open for WebSocket.

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

#include "core/loop.h"
#include "core/tcp.h"
#include "http/http.h"

using namespace wr;

struct Client {
  TcpConnection conn;
  http::RequestParser parser;
  bool close_after_flush = false;
};

static bool read_file(const std::string& path, std::string& out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return true;
}

static http::Response handle(const http::Request& req, const SocketAddr& peer, const std::string& root) {
  if (req.method != "GET") return http::text_response(405, "Method Not Allowed", "only GET here\n");

  std::string path = req.path();
  if (path == "/whoami") return http::text_response(200, "OK", peer.to_string() + "\n");

  // Never let a request climb out of the web root ("/../../etc/passwd").
  if (path.find("..") != std::string::npos) return http::text_response(400, "Bad Request", "bad path\n");
  if (path == "/") path = "/index.html";

  http::Response r;
  if (!read_file(root + path, r.body)) return http::text_response(404, "Not Found", "no such file\n");
  r.headers.emplace_back("Content-Type", http::mime_type(path));
  return r;
}

int main(int argc, char** argv) {
  uint16_t port = argc > 1 ? uint16_t(std::atoi(argv[1])) : 8080;
  std::string root = argc > 2 ? argv[2] : "web";
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  TcpListener listener;
  if (!listener.listen(port)) return 1;
  std::printf("HTTP server on http://localhost:%u/  (serving ./%s)\n", port, root.c_str());

  EventLoop loop;
  std::map<int, Client> clients;  // keyed by socket fd

  auto drop = [&](int fd, const char* why) {
    std::printf("[fd %d] closed (%s)\n", fd, why);
    loop.unwatch(fd);
    clients.erase(fd);  // TcpConnection destructor closes the socket
  };

  // Called when a client socket has data — or when the peer closed it.
  auto on_readable = [&](int fd) {
    auto it = clients.find(fd);
    if (it == clients.end()) return;
    Client& c = it->second;

    uint8_t buf[2048];
    for (;;) {
      long n = c.conn.recv(buf, sizeof buf);
      if (n == TcpConnection::kWouldBlock) return;  // drained; wait for more
      if (n == TcpConnection::kClosed) return drop(fd, "peer closed");
      if (n == TcpConnection::kError) return drop(fd, "error");
      std::printf("[fd %d] recv %ld bytes\n", fd, n);

      http::ParseStatus st = c.parser.feed(buf, size_t(n));
      if (st == http::ParseStatus::NeedMore) continue;  // request not complete yet

      http::Response resp;
      if (st == http::ParseStatus::Error) {
        resp = http::text_response(400, "Bad Request", "malformed request\n");
      } else {
        const http::Request& req = c.parser.request();
        std::printf("[fd %d] %s %s %s\n", fd, req.method.c_str(), req.target.c_str(), req.version.c_str());
        for (auto& h : req.headers) std::printf("[fd %d]    %s: %s\n", fd, h.first.c_str(), h.second.c_str());
        resp = handle(req, c.conn.peer(), root);
      }
      resp.headers.emplace_back("Connection", "close");
      std::printf("[fd %d] -> %d %s (%zu body bytes)\n", fd, resp.status, resp.reason.c_str(), resp.body.size());

      if (!c.conn.send(resp.serialize())) return drop(fd, "send failed");
      if (!c.conn.has_pending()) return drop(fd, "response sent");

      // The kernel took only part of the response. Wait until the socket is
      // writable again, then push the rest.
      c.close_after_flush = true;
      loop.watch_writable(fd, [&, fd] {
        auto it2 = clients.find(fd);
        if (it2 == clients.end()) return;
        if (!it2->second.conn.flush()) return drop(fd, "send failed");
        if (!it2->second.conn.has_pending()) drop(fd, "response sent");
      });
      return;
    }
  };

  // The listening socket becomes "readable" when a client has connected.
  loop.watch_readable(listener.fd(), [&] {
    while (auto conn = listener.accept()) {
      int fd = conn->fd();
      std::printf("[fd %d] accepted from %s\n", fd, conn->peer().to_string().c_str());
      clients[fd].conn = std::move(*conn);
      loop.watch_readable(fd, [&, fd] { on_readable(fd); });
    }
  });

  loop.run();
  return 0;
}
