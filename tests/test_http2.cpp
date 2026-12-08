// Step C1.16 — HTTP/2 framing (src/http2): frames byte for byte, two
// connections talking to each other in memory, and every connection rule that
// ends in a GOAWAY.

#include <array>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/connection.h"
#include "http2/frame.h"
#include "test.h"

using namespace wr;
using namespace wr::http2;

namespace {

std::vector<Frame> frames_of(const Bytes& bytes) {
  std::vector<Frame> out;
  FrameReader r(kLargestMaxFrameSize);
  r.feed(bytes.data(), bytes.size());
  Frame f;
  while (r.next(f) == FrameReader::Result::frame) out.push_back(f);
  return out;
}

// The GOAWAY error code in some output, or -1 when there is none.
int goaway_code(const Bytes& out) {
  for (const Frame& f : frames_of(out))
    if (f.type == kGoaway && f.payload.size() >= 8) return f.payload[7] | f.payload[6] << 8;
  return -1;
}

// A server that has seen a valid preface and an empty SETTINGS; then `frames`.
// Returns what it wrote, and whether it is still open.
std::pair<Bytes, bool> server_after(const Bytes& frames, Connection::Events ev = {}) {
  Connection s(Role::server, ev);
  s.start();
  Bytes in(kPreface, kPreface + kPrefaceSize);
  write_settings(in, {});
  in.insert(in.end(), frames.begin(), frames.end());
  bool open = s.receive(in.data(), in.size());
  return {s.take_output(), open};
}

Bytes frame(uint8_t type, uint8_t flags, uint32_t stream, const Bytes& payload) {
  Bytes out;
  write_frame(out, type, flags, stream, payload.data(), payload.size());
  return out;
}

}  // namespace

TEST(http2_frames_byte_for_byte) {
  Bytes out;
  write_settings(out, {{kMaxConcurrentStreams, 100}});
  CHECK_EQ(to_hex(out.data(), out.size()), "000006" "04" "00" "00000000" "0003" "00000064");
  out.clear();
  write_settings_ack(out);
  CHECK_EQ(to_hex(out.data(), out.size()), "000000" "04" "01" "00000000");
  out.clear();
  write_ping(out, {1, 2, 3, 4, 5, 6, 7, 8}, true);
  CHECK_EQ(to_hex(out.data(), out.size()), "000008" "06" "01" "00000000" "0102030405060708");
  out.clear();
  write_goaway(out, 3, Error::protocol_error, "x");
  CHECK_EQ(to_hex(out.data(), out.size()), "000009" "07" "00" "00000000" "00000003" "00000001" "78");
  out.clear();
  write_window_update(out, 1, 65535);
  CHECK_EQ(to_hex(out.data(), out.size()), "000004" "08" "00" "00000001" "0000ffff");
  out.clear();
  // :status 200 is entry 8 of HPACK's static table: a whole header block of one byte (0x88).
  write_headers(out, 1, Bytes{0x88}, false);
  CHECK_EQ(to_hex(out.data(), out.size()), "000001" "01" "04" "00000001" "88");

  // The preface is exactly 24 bytes.
  CHECK_EQ(std::string(kPreface).size(), kPrefaceSize);

  // Reading it back, in one go, one byte at a time, or as several frames at once.
  Bytes two;
  write_settings(two, {{kMaxConcurrentStreams, 100}});
  write_ping(two, {1, 2, 3, 4, 5, 6, 7, 8}, false);
  FrameReader r;
  Frame f;
  std::string seen;
  for (uint8_t b : two) {
    r.feed(&b, 1);
    while (r.next(f) == FrameReader::Result::frame) seen += describe(f) + " | ";
  }
  CHECK_EQ(seen, "SETTINGS stream 0 MAX_CONCURRENT_STREAMS=100 | PING stream 0 0102030405060708 | ");
  CHECK_EQ(r.buffered(), size_t(0));

  // A frame longer than the maximum is not read: FRAME_SIZE_ERROR for the caller.
  Bytes big;
  Bytes payload(16385, 0);
  write_frame(big, kData, 0, 1, payload.data(), payload.size());
  FrameReader small;
  small.feed(big.data(), big.size());
  CHECK(small.next(f) == FrameReader::Result::too_big);
}

TEST(http2_header_block_bigger_than_a_frame_uses_continuation) {
  Bytes block(20000, 0x41), out;
  write_headers(out, 3, block, true);
  auto fs = frames_of(out);
  CHECK_EQ(fs.size(), size_t(2));
  if (fs.size() != 2) return;
  CHECK(fs[0].type == kHeaders && fs[0].payload.size() == 16384 && fs[0].has(kEndStream) && !fs[0].has(kEndHeaders));
  CHECK(fs[1].type == kContinuation && fs[1].payload.size() == 3616 && fs[1].has(kEndHeaders));

  // And the receiving side puts it back together.
  Bytes got;
  bool end = false;
  Connection::Events ev;
  ev.on_headers = [&](uint32_t, const Bytes& b, bool e) { got = b, end = e; };
  auto [written, open] = server_after(out, ev);
  CHECK(open && got == block && end);
}

TEST(http2_client_and_server_talk) {
  std::string log;
  Connection::Events cev, sev;
  cev.on_settings = [&](const Settings& s) { log += "client got settings, max streams " + std::to_string(s.max_concurrent_streams) + "; "; };
  cev.on_settings_ack = [&] { log += "client's settings acked; "; };
  cev.on_ping_ack = [&](const std::array<uint8_t, 8>& d) { log += "ping answered " + std::to_string(d[0]) + "; "; };
  cev.on_headers = [&](uint32_t s, const Bytes& b, bool e) {
    log += "client: headers on " + std::to_string(s) + " [" + to_hex(b.data(), b.size()) + "]" + (e ? " end" : "") + "; ";
  };
  cev.on_data = [&](uint32_t s, const uint8_t* d, size_t n, bool e) {
    log += "client: data on " + std::to_string(s) + " \"" + std::string(d, d + n) + "\"" + (e ? " end" : "") + "; ";
  };
  Connection client(Role::client, cev);
  Settings ss;
  ss.max_concurrent_streams = 100;
  Connection* server_ptr = nullptr;
  sev.on_settings = [&](const Settings& s) { log += std::string("server got settings, push ") + (s.enable_push ? "on" : "off") + "; "; };
  sev.on_headers = [&](uint32_t s, const Bytes& b, bool e) {
    log += "server: request on " + std::to_string(s) + (e ? " end" : "") + "; ";
    server_ptr->send_headers(s, Bytes{0x88}, false);  // :status 200
    const std::string body = "hello";
    server_ptr->send_data(s, reinterpret_cast<const uint8_t*>(body.data()), body.size(), true);
    (void)b;
  };
  sev.on_goaway = [&](uint32_t last, Error e, const std::string&) {
    log += "server: goaway, last " + std::to_string(last) + " " + error_name(e) + "; ";
  };
  Connection server(Role::server, sev, ss);
  server_ptr = &server;

  auto pump = [&] {
    for (int i = 0; i < 10 && (client.has_output() || server.has_output()); i++) {
      Bytes c = client.take_output(), s = server.take_output();
      if (!c.empty()) server.receive(c.data(), c.size());
      if (!s.empty()) client.receive(s.data(), s.size());
    }
  };
  client.start();
  server.start();
  client.ping({7, 0, 0, 0, 0, 0, 0, 0});
  const uint32_t stream = client.open_stream();
  // A GET: :method GET (static 2), :scheme http (6), :path / (4) — one byte each.
  client.send_headers(stream, Bytes{0x82, 0x86, 0x84}, true);
  pump();
  client.goaway(Error::no_error);
  pump();
  CHECK_EQ(stream, 1u);
  CHECK_EQ(client.open_stream(), 3u);
  CHECK(client.settings_acked() && server.settings_acked());
  CHECK_EQ(log,
           "server got settings, push off; server: request on 1 end; client got settings, max streams 100; "
           "client's settings acked; ping answered 7; client: headers on 1 [88]; client: data on 1 \"hello\" end; "
           "server: goaway, last 0 NO_ERROR; ");
  CHECK(client.closed() && !server.closed() && server.peer_going_away());
}

TEST(http2_server_checks_the_preface) {
  // Byte by byte is fine ...
  Connection s(Role::server, {});
  Bytes in(kPreface, kPreface + kPrefaceSize);
  write_settings(in, {});
  bool open = true;
  for (uint8_t b : in) open = open && s.receive(&b, 1);
  CHECK(open && s.peer_settings_received());
  // ... an HTTP/1.1 request is not.
  Connection h1(Role::server, {});
  const std::string get = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
  CHECK(!h1.receive(reinterpret_cast<const uint8_t*>(get.data()), get.size()));
  CHECK_EQ(goaway_code(h1.take_output()), int(Error::protocol_error));
}

TEST(http2_connection_errors_end_in_goaway) {
  auto code = [](const Bytes& frames) { return goaway_code(server_after(frames).first); };
  auto settings = [](uint16_t id, uint32_t v) {
    Bytes out;
    write_settings(out, {{id, v}});
    return out;
  };
  CHECK_EQ(code(settings(kEnablePush, 2)), int(Error::protocol_error));
  CHECK_EQ(code(settings(kInitialWindowSize, 0x80000000)), int(Error::flow_control_error));
  CHECK_EQ(code(settings(kMaxFrameSize, 100)), int(Error::protocol_error));
  CHECK_EQ(code(settings(kMaxFrameSize, 16384)), -1);  // the smallest allowed
  CHECK_EQ(code(settings(0x7777, 1)), -1);             // an unknown setting is ignored
  CHECK_EQ(code(frame(kSettings, 0, 0, Bytes(5, 0))), int(Error::frame_size_error));
  CHECK_EQ(code(frame(kSettings, 0, 1, {})), int(Error::protocol_error));
  CHECK_EQ(code(frame(kSettings, kAck, 0, Bytes(6, 0))), int(Error::frame_size_error));
  CHECK_EQ(code(frame(kPing, 0, 0, Bytes(7, 0))), int(Error::frame_size_error));
  CHECK_EQ(code(frame(kPing, 0, 1, Bytes(8, 0))), int(Error::protocol_error));
  CHECK_EQ(code(frame(kWindowUpdate, 0, 0, Bytes(4, 0))), int(Error::protocol_error));
  CHECK_EQ(code(frame(kHeaders, kEndHeaders, 2, {0x82})), int(Error::protocol_error));  // a client opens odd streams
  CHECK_EQ(code(frame(kHeaders, kEndHeaders, 0, {0x82})), int(Error::protocol_error));
  CHECK_EQ(code(frame(kContinuation, kEndHeaders, 1, {0x82})), int(Error::protocol_error));
  CHECK_EQ(code(frame(kPushPromise, 0, 1, Bytes(4, 0))), int(Error::protocol_error));
  Bytes big(16385, 0);
  CHECK_EQ(code(frame(kData, 0, 1, big)), int(Error::frame_size_error));
  // A header block interrupted by another frame.
  Bytes cut = frame(kHeaders, 0, 1, {0x82});
  write_ping(cut, {}, false);
  CHECK_EQ(code(cut), int(Error::protocol_error));
  // An unknown frame type is ignored (§5.5) — but not in the middle of a header block.
  CHECK_EQ(code(frame(0x42, 0, 0, Bytes(3, 9))), -1);

  // The first frame must be SETTINGS.
  Connection s(Role::server, {});
  Bytes in(kPreface, kPreface + kPrefaceSize);
  write_ping(in, {}, false);
  CHECK(!s.receive(in.data(), in.size()));
  CHECK_EQ(goaway_code(s.take_output()), int(Error::protocol_error));
  // A client refuses a server that turns push on.
  Connection c(Role::client, {});
  Bytes push;
  write_settings(push, {{kEnablePush, 1}});
  CHECK(!c.receive(push.data(), push.size()));
  CHECK_EQ(goaway_code(c.take_output()), int(Error::protocol_error));
}

TEST(http2_padding_and_flow_control_on_receipt) {
  // HEADERS with PADDED and PRIORITY: pad length 2, 5 bytes of priority, the block, 2 bytes of padding.
  Bytes got;
  std::string body;
  Connection::Events ev;
  ev.on_headers = [&](uint32_t, const Bytes& b, bool) { got = b; };
  ev.on_data = [&](uint32_t, const uint8_t* d, size_t n, bool) { body.append(d, d + n); };
  Bytes frames = frame(kHeaders, kEndHeaders | kPadded | kPriorityFlag, 1, {2, 0, 0, 0, 0, 16, 0x82, 0x84, 0, 0});
  // DATA "abc" padded with 4 bytes: flow control counts all 8 payload bytes.
  Bytes data = frame(kData, kPadded, 1, {4, 'a', 'b', 'c', 0, 0, 0, 0});
  frames.insert(frames.end(), data.begin(), data.end());
  auto [out, open] = server_after(frames, ev);
  CHECK(open);
  CHECK_EQ(to_hex(got.data(), got.size()), "8284");
  CHECK_EQ(body, "abc");
  std::string updates;
  for (const Frame& f : frames_of(out))
    if (f.type == kWindowUpdate) updates += describe(f) + " | ";
  CHECK_EQ(updates, "WINDOW_UPDATE stream 0 +8 | WINDOW_UPDATE stream 1 +8 | ");
}
