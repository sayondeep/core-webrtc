// The WebSocket client side (Step R4a): in memory, then against our own
// Step 11 server over a loopback socket.

#include <string>
#include <vector>

#include "core/loop.h"
#include "core/socket.h"
#include "core/tcp.h"
#include "test.h"
#include "ws/client.h"
#include "ws/server.h"
#include "ws/websocket.h"

using namespace wr;

namespace {

// What a test wants to know afterwards.
struct Seen {
  bool open = false;
  std::vector<std::string> messages;
  std::vector<std::string> pongs;
  bool closed = false;
  uint16_t close_code = 0;
  std::string close_reason;
  std::string error;
  int error_status = 0;
};

ws::Client::Events record(Seen& s) {
  ws::Client::Events ev;
  ev.on_open = [&s] { s.open = true; };
  ev.on_message = [&s](bool, const std::string& p) { s.messages.push_back(p); };
  ev.on_pong = [&s](const std::string& p) { s.pongs.push_back(p); };
  ev.on_close = [&s](uint16_t code, const std::string& reason) {
    s.closed = true;
    s.close_code = code;
    s.close_reason = reason;
  };
  ev.on_error = [&s](const std::string& why, const http::Response& r) {
    s.error = why;
    s.error_status = r.status;
  };
  return ev;
}

void feed(ws::Client& c, const std::string& bytes) {
  c.receive(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

// The server's side of the handshake, made with Step 11's code from the client's own request.
std::string server_101(const std::string& upgrade_request) {
  http::RequestParser p;
  p.feed(reinterpret_cast<const uint8_t*>(upgrade_request.data()), upgrade_request.size());
  return ws::handshake_response(p.request()).serialize();
}

// One frame the client sent, as the server reads it (frames from a client must be masked).
ws::Frame server_reads(const std::string& bytes) {
  ws::FrameParser parser(true);
  parser.feed(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
  ws::Frame f;
  CHECK(parser.next(f) == ws::FrameParser::Status::Frame);
  return f;
}

}  // namespace

TEST(ws_client_upgrade_request) {
  Seen s;
  ws::Client c(record(s));
  c.start("m-1.kinesisvideo.us-east-1.amazonaws.com", "/?X-Amz-ChannelARN=arn&X-Amz-Signature=abc",
          {{"User-Agent", "corertc"}});
  const std::string req = c.take_output();
  http::RequestParser p;
  CHECK(p.feed(reinterpret_cast<const uint8_t*>(req.data()), req.size()) == http::ParseStatus::Complete);
  const http::Request& r = p.request();
  CHECK_EQ(r.method, std::string("GET"));
  CHECK_EQ(r.target, std::string("/?X-Amz-ChannelARN=arn&X-Amz-Signature=abc"));
  CHECK_EQ(*r.header("Host"), std::string("m-1.kinesisvideo.us-east-1.amazonaws.com"));
  CHECK_EQ(*r.header("Sec-WebSocket-Version"), std::string("13"));
  CHECK_EQ(*r.header("User-Agent"), std::string("corertc"));
  CHECK(ws::is_upgrade(r));  // Step 11's server accepts it
  // The key: 16 random bytes in base64 (24 characters), new for every connection.
  CHECK_EQ(c.key().size(), size_t(24));
  ws::Client other(record(s));
  other.start("h", "/");
  CHECK(other.key() != c.key());
  CHECK(!c.send_text("too early"));  // nothing before the 101
}

TEST(ws_client_opens_on_a_matching_101_and_reads_frames_that_came_with_it) {
  Seen s;
  ws::Client c(record(s));
  c.start("localhost", "/ws");
  // The 101 and the server's first frame in one read, as TCP may deliver them.
  feed(c, server_101(c.take_output()) + ws::encode_frame(ws::Opcode::Text, "hello camera"));
  CHECK(s.open);
  CHECK(c.open());
  CHECK_EQ(s.messages.size(), size_t(1));
  CHECK_EQ(s.messages[0], std::string("hello camera"));
}

TEST(ws_client_masks_every_frame_with_a_new_key) {
  Seen s;
  ws::Client c(record(s));
  c.start("localhost", "/ws");
  feed(c, server_101(c.take_output()));

  CHECK(c.send_text("offer"));
  const std::string first = c.take_output();
  CHECK(c.send_text("offer"));
  const std::string second = c.take_output();
  // 2 header bytes (FIN + text, MASK + length 5), 4 key bytes, 5 masked payload bytes.
  CHECK_EQ(first.size(), size_t(11));
  CHECK_EQ(uint8_t(first[0]), uint8_t(0x81));
  CHECK_EQ(uint8_t(first[1]), uint8_t(0x80 | 5));
  CHECK(first.substr(6) != "offer");                    // not in the clear
  CHECK(first.substr(2, 4) != second.substr(2, 4));     // a fresh key each time
  CHECK_EQ(server_reads(first).payload, std::string("offer"));
  CHECK_EQ(server_reads(second).payload, std::string("offer"));
  CHECK(server_reads(first).masked);
}

TEST(ws_client_answers_ping_joins_fragments_reports_pong) {
  Seen s;
  ws::Client c(record(s));
  c.start("localhost", "/ws");
  feed(c, server_101(c.take_output()));

  feed(c, ws::encode_frame(ws::Opcode::Ping, "are you there"));
  const ws::Frame pong = server_reads(c.take_output());
  CHECK(pong.opcode == ws::Opcode::Pong);
  CHECK_EQ(pong.payload, std::string("are you there"));

  // A message in three fragments, a ping in between (control frames may interleave).
  feed(c, ws::encode_frame(ws::Opcode::Text, "one ", false));
  feed(c, ws::encode_frame(ws::Opcode::Ping, ""));
  feed(c, ws::encode_frame(ws::Opcode::Continuation, "two ", false));
  CHECK(s.messages.empty());
  feed(c, ws::encode_frame(ws::Opcode::Continuation, "three", true));
  CHECK_EQ(s.messages.size(), size_t(1));
  CHECK_EQ(s.messages[0], std::string("one two three"));

  c.take_output();
  CHECK(c.send_ping("k"));
  CHECK(server_reads(c.take_output()).opcode == ws::Opcode::Ping);
  feed(c, ws::encode_frame(ws::Opcode::Pong, "k"));
  CHECK_EQ(s.pongs.size(), size_t(1));
  CHECK(!c.send_ping(std::string(126, 'x')));  // a control frame carries at most 125 bytes
}

TEST(ws_client_close_both_ways) {
  {  // the server closes (KVS: "going away" after its 2 h limit): we answer, then it is over
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    feed(c, server_101(c.take_output()));
    feed(c, ws::encode_frame(ws::Opcode::Close, ws::close_payload(1001, "going away")));
    CHECK(s.closed);
    CHECK_EQ(s.close_code, uint16_t(1001));
    CHECK_EQ(s.close_reason, std::string("going away"));
    const ws::Frame answer = server_reads(c.take_output());
    CHECK(answer.opcode == ws::Opcode::Close);
    CHECK(!c.send_text("late"));
  }
  {  // we close: our frame goes out, on_close waits for the server's
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    feed(c, server_101(c.take_output()));
    c.close(ws::kCloseNormal, "bye");
    CHECK(server_reads(c.take_output()).opcode == ws::Opcode::Close);
    CHECK(!s.closed);
    feed(c, ws::encode_frame(ws::Opcode::Close, ws::close_payload(ws::kCloseNormal)));
    CHECK(s.closed);
    CHECK_EQ(s.close_code, ws::kCloseNormal);
    CHECK(c.take_output().empty());  // no second close frame
  }
  {  // the connection just stops: 1006
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    feed(c, server_101(c.take_output()));
    c.connection_lost("the server closed the connection");
    CHECK(s.closed);
    CHECK_EQ(s.close_code, uint16_t(1006));
  }
}

TEST(ws_client_refuses_what_is_not_a_websocket) {
  {  // AWS's answer to a bad signature: an ordinary HTTP error, with a body
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    c.take_output();
    feed(c, "HTTP/1.1 403 Forbidden\r\nContent-Length: 9\r\n\r\nforbidden");
    CHECK(!s.open);
    CHECK(s.closed);
    CHECK_EQ(s.error_status, 403);
    CHECK(s.error.find("403") != std::string::npos);
  }
  {  // a 101 whose Accept was not made from OUR key (a replayed or cached answer)
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    c.take_output();
    feed(c, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n");
    CHECK(!s.open);
    CHECK(s.error.find("Accept") != std::string::npos);
  }
  {  // a masked frame from the server
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    feed(c, server_101(c.take_output()));
    const uint8_t mask[4] = {1, 2, 3, 4};
    feed(c, ws::encode_frame(ws::Opcode::Text, "masked", true, mask));
    CHECK(s.closed);
    CHECK_EQ(s.close_code, ws::kCloseProtocolError);
    CHECK(server_reads(c.take_output()).opcode == ws::Opcode::Close);  // we said why
  }
  {  // a continuation with nothing to continue
    Seen s;
    ws::Client c(record(s));
    c.start("localhost", "/ws");
    feed(c, server_101(c.take_output()));
    feed(c, ws::encode_frame(ws::Opcode::Continuation, "x"));
    CHECK(s.closed);
  }
}

// The real thing: our client and our Step 11 server, a TCP connection between them.
TEST(ws_client_talks_to_our_server_over_a_socket) {
  EventLoop loop;
  WebServer::ClientId viewer = -1;
  std::vector<std::string> server_got;
  WebServer* server_ptr = nullptr;
  WebServer::Handlers h;
  h.accept_ws = [](const http::Request& r) { return r.path() == "/signaling"; };
  h.on_ws_open = [&](WebServer::ClientId id, const http::Request&) {
    viewer = id;
    server_ptr->ws_send(id, "welcome");  // the server speaks first
  };
  h.on_ws_message = [&](WebServer::ClientId id, bool, const std::string& p) {
    server_got.push_back(p);
    server_ptr->ws_send(id, "echo: " + p);
    if (p == "last") server_ptr->ws_close(id, ws::kCloseNormal, "done");
  };
  WebServer server(loop, h);
  server_ptr = &server;
  CHECK(server.listen(0));
  const uint16_t port = server.port();
  CHECK(port != 0);

  auto addr = SocketAddr::from_ipv4("127.0.0.1", port);
  auto tcp = TcpConnection::connect(*addr);
  CHECK(tcp.has_value());
  if (!tcp) return;

  Seen s;
  ws::Client client(record(s));
  // send() takes what fits in the kernel's send buffer and queues the rest: on
  // the Mac's loopback 70 kB fits at once, on lwIP (5.7 kB buffer) it does not.
  // The rest goes when the socket is writable again.
  auto flush = [&] {
    if (client.has_output()) tcp->send(client.take_output());
    if (tcp->has_pending()) {
      loop.watch_writable(tcp->fd(), [&] {
        tcp->flush();
        if (!tcp->has_pending()) loop.unwatch_writable(tcp->fd());
      });
    }
  };
  // Events are recorded in `s`; the sends below happen from the loop's callback.
  loop.watch_readable(tcp->fd(), [&] {
    uint8_t buf[2048];
    for (;;) {
      const long n = tcp->recv(buf, sizeof buf);
      if (n == TcpConnection::kWouldBlock) break;
      if (n <= 0) {
        client.connection_lost("closed");
        loop.unwatch(tcp->fd());
        loop.stop();
        return;
      }
      client.receive(buf, size_t(n));
    }
    // Drive the conversation from what has arrived so far.
    if (s.messages.size() == 1 && server_got.empty()) client.send_text(std::string(70000, 'v'));  // a 64-bit length
    if (s.messages.size() == 2 && server_got.size() == 1) client.send_text("last");
    flush();
    if (s.closed) {
      loop.unwatch(tcp->fd());
      loop.stop();
    }
  });
  client.start("127.0.0.1:" + std::to_string(port), "/signaling");
  flush();
  const auto guard = loop.add_timer(5000, [&] { loop.stop(); });
  loop.run();
  loop.cancel_timer(guard);

  CHECK(s.open);
  CHECK(viewer >= 0);
  CHECK_EQ(server_got.size(), size_t(2));
  if (server_got.size() == 2) {
    CHECK_EQ(server_got[0].size(), size_t(70000));  // unmasked correctly by the server
    CHECK_EQ(server_got[1], std::string("last"));
  }
  CHECK_EQ(s.messages.size(), size_t(3));  // welcome, echo of 70000, echo of last
  if (s.messages.size() == 3) {
    CHECK_EQ(s.messages[0], std::string("welcome"));
    CHECK_EQ(s.messages[1].size(), size_t(70006));
    CHECK_EQ(s.messages[2], std::string("echo: last"));
  }
  CHECK(s.closed);
  CHECK_EQ(s.close_code, ws::kCloseNormal);
  CHECK_EQ(s.close_reason, std::string("done"));
}
