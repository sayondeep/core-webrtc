// The KVS signaling channel (Step R4b): the presigned URL, the messages, and the
// whole stack (TlsStream + ws::Client + SignalingChannel) against a small fake
// of the service: a TLS server on a loopback socket that speaks WebSocket.

#include <sys/time.h>

#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/loop.h"
#include "core/tcp.h"
#include "http/http.h"
#include "kvs/messages.h"
#include "kvs/signaling_channel.h"
#include "test.h"
#include "tls/session.h"
#include "tls_test_ca.h"
#include "ws/websocket.h"

using namespace wr;
using namespace wr::kvs;

namespace {

const char* kArn = "arn:aws:kinesisvideo:us-east-1:123456789012:channel/cam/1700000000000";
const aws::Credentials kCredentials{"AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "tok/en+with=chars"};

// base64 of {"type":"offer","sdp":"v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\n"}
const char* kOfferPayload = "eyJ0eXBlIjoib2ZmZXIiLCJzZHAiOiJ2PTBcclxubz0tIDEgMiBJTiBJUDQgMTI3LjAuMC4xXHJcbnM9LVxyXG4ifQ==";
// base64 of {"candidate":"candidate:842163049 1 udp 1677729535 203.0.113.7 51472 typ srflx raddr 0.0.0.0 rport 0",
//            "sdpMid":"0","sdpMLineIndex":0}
const char* kCandidatePayload =
    "eyJjYW5kaWRhdGUiOiJjYW5kaWRhdGU6ODQyMTYzMDQ5IDEgdWRwIDE2Nzc3Mjk1MzUgMjAzLjAuMTEzLjcgNTE0NzIgdHlwIHNyZmx4IHJhZGRy"
    "IDAuMC4wLjAgcnBvcnQgMCIsInNkcE1pZCI6IjAiLCJzZHBNTGluZUluZGV4IjowfQ==";

std::string message(const char* type, const char* payload) {
  return std::string("{\"senderClientId\":\"viewer-1\",\"messageType\":\"") + type + "\",\"messagePayload\":\"" + payload +
         "\"}";
}

// Certificate dates are checked against the clock; a P4 in a unit test has no
// network time (the test certificates are valid 2025-2045).
void clock_for_tests() {
#ifdef ESP_PLATFORM
  if (std::time(nullptr) < 1577836800) {
    timeval tv{1765180800, 0};
    settimeofday(&tv, nullptr);
  }
#endif
}

}  // namespace

// Expected values from an independent implementation (Python's hmac and hashlib,
// 2026-12-09) for the same inputs: the query in canonical order, then the signature.
TEST(kvs_master_wss_target_matches_an_independent_signature) {
  const std::string target = master_wss_target("m-26d02974.kinesisvideo.us-east-1.amazonaws.com", kArn, kCredentials,
                                               "us-east-1", 1440938160);
  CHECK_EQ(target,
           std::string("/?X-Amz-Algorithm=AWS4-HMAC-SHA256"
                       "&X-Amz-ChannelARN=arn%3Aaws%3Akinesisvideo%3Aus-east-1%3A123456789012%3Achannel%2Fcam%2F1700000000000"
                       "&X-Amz-Credential=AKIDEXAMPLE%2F20150830%2Fus-east-1%2Fkinesisvideo%2Faws4_request"
                       "&X-Amz-Date=20150830T123600Z"
                       "&X-Amz-Expires=299"
                       "&X-Amz-Security-Token=tok%2Fen%2Bwith%3Dchars"
                       "&X-Amz-Signature=882d4d497f21f1fcb15bcd77cff2ec4d47a8970ebd2d9a41c371f2a63b4cbb0b"
                       "&X-Amz-SignedHeaders=host"));
}

TEST(kvs_parses_incoming_messages) {
  Incoming m;
  std::string error;
  CHECK(parse_incoming(message("SDP_OFFER", kOfferPayload), &m, &error));
  CHECK(m.type == Incoming::Type::offer);
  CHECK_EQ(m.sender, std::string("viewer-1"));
  CHECK_EQ(m.sdp, std::string("v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\n"));  // real CR LF again

  CHECK(parse_incoming(message("ICE_CANDIDATE", kCandidatePayload), &m, &error));
  CHECK(m.type == Incoming::Type::candidate);
  CHECK_EQ(m.candidate, std::string("candidate:842163049 1 udp 1677729535 203.0.113.7 51472 typ srflx raddr 0.0.0.0 rport 0"));
  CHECK_EQ(m.sdp_mid, std::string("0"));
  CHECK_EQ(m.sdp_mline_index, 0);

  // The service's own messages carry no payload.
  CHECK(parse_incoming("{\"messageType\":\"GO_AWAY\"}", &m, &error));
  CHECK(m.type == Incoming::Type::go_away);
  CHECK(parse_incoming("{\"messageType\":\"RECONNECT_ICE_SERVER\"}", &m, &error));
  CHECK(m.type == Incoming::Type::reconnect_ice_server);
  CHECK(parse_incoming("{\"messageType\":\"STATUS_RESPONSE\",\"statusResponse\":{\"correlationId\":\"c1\","
                       "\"errorType\":\"InvalidArgumentException\",\"statusCode\":\"400\",\"description\":\"bad\"}}",
                       &m, &error));
  CHECK(m.type == Incoming::Type::status);
  CHECK_EQ(m.correlation_id, std::string("c1"));
  CHECK_EQ(m.status_code, std::string("400"));
  // A type from the future is passed on by name, not refused.
  CHECK(parse_incoming("{\"messageType\":\"SOMETHING_NEW\"}", &m, &error));
  CHECK(m.type == Incoming::Type::unknown);
  CHECK_EQ(m.type_name, std::string("SOMETHING_NEW"));

  CHECK(!parse_incoming("not json", &m, &error));
  CHECK(!parse_incoming("{\"senderClientId\":\"v\"}", &m, &error));                       // no type
  CHECK(!parse_incoming(message("SDP_OFFER", "@@not base64@@"), &m, &error));
  CHECK(!parse_incoming(message("SDP_OFFER", "e30="), &m, &error));                       // {}: no sdp
}

namespace {

// A stand-in for the service: one TLS connection, the WebSocket upgrade, then a
// script: an offer at once; at the first ping a candidate, GO_AWAY, and a close.
struct FakeKvs {
  EventLoop& loop;
  TcpListener listener;
  std::optional<TcpConnection> conn;
  std::unique_ptr<tls::Session> tls;
  std::string plain;  // decrypted bytes not yet handled
  http::RequestParser upgrade;
  ws::FrameParser frames{true};  // a client's frames must be masked
  bool upgraded = false;
  std::string target;
  std::string host_header;
  int pings = 0;
  bool close_answered = false;

  explicit FakeKvs(EventLoop& l) : loop(l) {}

  uint16_t start() {
    if (!listener.listen(0, "127.0.0.1")) return 0;
    loop.watch_readable(listener.fd(), [this] {
      auto c = listener.accept();
      if (!c) return;
      conn = std::move(*c);
      tls::Config tc;
      tc.role = tls::Role::server;
      tc.identity = test_ca::server_identity();  // valid for 127.0.0.1
      tls::Session::Events ev;
      ev.on_data = [this](const uint8_t* d, size_t n) { plain.append(reinterpret_cast<const char*>(d), n); };
      tls = std::make_unique<tls::Session>(tc, ev);
      tls->start();
      loop.watch_readable(conn->fd(), [this] { readable(); });
    });
    return listener.local_addr().port();
  }

  void send_plain(const std::string& s) { tls->write(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }

  void flush() {
    if (tls->has_output()) {
      const Bytes out = tls->take_output();
      conn->send(out.data(), out.size());
    }
    if (conn->has_pending()) {
      loop.watch_writable(conn->fd(), [this] {
        conn->flush();
        if (!conn->has_pending()) loop.unwatch_writable(conn->fd());
      });
    }
  }

  void readable() {
    uint8_t buf[2048];
    for (;;) {
      const long n = conn->recv(buf, sizeof buf);
      if (n == TcpConnection::kWouldBlock) break;
      if (n <= 0) {
        loop.unwatch(conn->fd());
        return;
      }
      tls->receive(buf, size_t(n));
      handle();
      flush();
    }
  }

  void handle() {
    if (plain.empty()) return;
    const std::string data = std::move(plain);
    plain.clear();
    if (!upgraded) {
      if (upgrade.feed(reinterpret_cast<const uint8_t*>(data.data()), data.size()) != http::ParseStatus::Complete) return;
      const http::Request& r = upgrade.request();
      target = r.target;
      if (const std::string* h = r.header("Host")) host_header = *h;
      send_plain(ws::handshake_response(r).serialize());
      upgraded = true;
      send_plain(ws::encode_frame(ws::Opcode::Text, message("SDP_OFFER", kOfferPayload)));
    } else {
      frames.feed(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }
    ws::Frame f;
    while (frames.next(f) == ws::FrameParser::Status::Frame) {
      if (f.opcode == ws::Opcode::Ping && ++pings == 1) {
        send_plain(ws::encode_frame(ws::Opcode::Pong, f.payload));
        send_plain(ws::encode_frame(ws::Opcode::Text, message("ICE_CANDIDATE", kCandidatePayload)));
        send_plain(ws::encode_frame(ws::Opcode::Text, "this is not JSON"));
        send_plain(ws::encode_frame(ws::Opcode::Text, ""));  // the service's ack of a message of ours
        send_plain(ws::encode_frame(ws::Opcode::Text, "{\"messageType\":\"GO_AWAY\"}"));
        send_plain(ws::encode_frame(ws::Opcode::Close, ws::close_payload(1001, "going away")));
      } else if (f.opcode == ws::Opcode::Close) {
        close_answered = true;
      }
    }
  }
};

}  // namespace

TEST(kvs_signaling_channel_over_tls_against_a_local_service) {
  clock_for_tests();
  EventLoop loop;
  FakeKvs service(loop);
  const uint16_t port = service.start();
  CHECK(port != 0);

  SignalingChannel::Config config;
  config.wss_endpoint = "wss://127.0.0.1";
  config.port = port;
  config.channel_arn = kArn;
  config.region = "us-east-1";
  config.credentials = kCredentials;
  config.trust_roots = {test_ca::root()};
  config.ping_interval_ms = 50;

  bool opened = false;
  std::vector<Incoming> got;
  std::vector<std::string> bad;
  std::string closed_why;
  SignalingChannel::Events ev;
  ev.on_open = [&] { opened = true; };
  ev.on_message = [&](const Incoming& m) { got.push_back(m); };
  ev.on_bad_message = [&](const std::string& why) { bad.push_back(why); };
  ev.on_closed = [&](const std::string& why) {
    closed_why = why;
    // Let the service read our close answer, then end.
    loop.add_timer(100, [&] { loop.stop(); });
  };
  SignalingChannel channel(loop, config, ev);
  channel.open();
  const auto guard = loop.add_timer(10000, [&] { loop.stop(); });
  loop.run();
  loop.cancel_timer(guard);

  // The service saw a master's presigned URL, and our host.
  CHECK(service.upgraded);
  CHECK_EQ(service.target.substr(0, 34), std::string("/?X-Amz-Algorithm=AWS4-HMAC-SHA256"));
  CHECK(service.target.find("&X-Amz-ChannelARN=arn%3Aaws%3Akinesisvideo") != std::string::npos);
  CHECK(service.target.find("&X-Amz-Signature=") != std::string::npos);
  CHECK(service.target.find("X-Amz-ClientId") == std::string::npos);  // master: no client id
  CHECK_EQ(service.host_header, std::string("127.0.0.1"));
  CHECK(service.pings >= 1);        // our keep-alive
  CHECK(service.close_answered);    // we answered its close frame, masked, through TLS

  CHECK(opened);
  CHECK_EQ(got.size(), size_t(3));
  if (got.size() == 3) {
    CHECK(got[0].type == Incoming::Type::offer);
    CHECK_EQ(got[0].sender, std::string("viewer-1"));
    CHECK_EQ(got[0].sdp.substr(0, 5), std::string("v=0\r\n"));
    CHECK(got[1].type == Incoming::Type::candidate);
    CHECK(got[2].type == Incoming::Type::go_away);
  }
  CHECK_EQ(bad.size(), size_t(1));  // reported, and the connection stayed
  CHECK_EQ(channel.acks(), uint64_t(1));  // the empty text: an acknowledgement, not a bad message
  CHECK_EQ(closed_why, std::string("closed by the service: 1001 going away"));
  CHECK(!channel.is_open());
}

// Nobody listens, and a server whose certificate we do not trust: one on_closed each, with the reason.
TEST(kvs_signaling_channel_reports_why_it_could_not_open) {
  clock_for_tests();
  {
    EventLoop loop;
    uint16_t port = 0;
    {
      TcpListener unused;
      CHECK(unused.listen(0, "127.0.0.1"));
      port = unused.local_addr().port();
    }  // closed again: the port refuses connections
    SignalingChannel::Config config;
    config.wss_endpoint = "wss://127.0.0.1";
    config.port = port;
    config.trust_roots = {test_ca::root()};
    std::string why;
    SignalingChannel::Events ev;
    ev.on_closed = [&](const std::string& w) {
      why = w;
      loop.stop();
    };
    SignalingChannel channel(loop, config, ev);
    channel.open();
    const auto guard = loop.add_timer(5000, [&] { loop.stop(); });
    loop.run();
    loop.cancel_timer(guard);
    CHECK(why.find("connect") != std::string::npos);
  }
  {
    EventLoop loop;
    FakeKvs service(loop);
    SignalingChannel::Config config;
    config.wss_endpoint = "wss://127.0.0.1";
    config.port = service.start();
    config.trust_roots = {test_ca::intermediate()};  // not the root that signed the server
    std::string why;
    bool opened = false;
    SignalingChannel::Events ev;
    ev.on_open = [&] { opened = true; };
    ev.on_closed = [&](const std::string& w) {
      why = w;
      loop.stop();
    };
    SignalingChannel channel(loop, config, ev);
    channel.open();
    const auto guard = loop.add_timer(5000, [&] { loop.stop(); });
    loop.run();
    loop.cancel_timer(guard);
    CHECK(!opened);
    CHECK(why.find("TLS certificate") != std::string::npos);
    CHECK(!service.upgraded);  // not one byte of the URL was sent
  }
}
