// Step C1.18a — HTTP/2 streams and flow control (src/http2/connection.h) and
// well-formed messages (src/http2/message.h). A server Connection is driven
// with hand-made client frames; what it writes back is read frame by frame.

#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/connection.h"
#include "http2/frame.h"
#include "http2/message.h"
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

std::string described(const Bytes& bytes, uint8_t only = 0xff) {
  std::string s;
  for (const Frame& f : frames_of(bytes))
    if (only == 0xff || f.type == only) s += describe(f) + " | ";
  return s;
}

Bytes frame(uint8_t type, uint8_t flags, uint32_t stream, const Bytes& payload) {
  Bytes out;
  write_frame(out, type, flags, stream, payload.data(), payload.size());
  return out;
}
Bytes window_update(uint32_t stream, uint32_t inc) {
  Bytes out;
  write_window_update(out, stream, inc);
  return out;
}
Bytes settings(std::vector<std::pair<uint16_t, uint32_t>> v) {
  Bytes out;
  write_settings(out, v);
  return out;
}

// A server that has seen the preface and the client's SETTINGS (`client_settings`).
struct Server {
  Connection::Events ev;
  std::vector<uint32_t> requests, discarded;
  Connection c;
  explicit Server(std::vector<std::pair<uint16_t, uint32_t>> client_settings = {}, uint32_t max_streams = 100)
      : c(Role::server, events(), [max_streams] {
          Settings s;
          s.max_concurrent_streams = max_streams;
          return s;
        }()) {
    c.start();
    Bytes in(kPreface, kPreface + kPrefaceSize);
    write_settings(in, client_settings);
    c.receive(in.data(), in.size());
    c.take_output();
  }
  Connection::Events events() {
    Connection::Events e;
    e.on_headers = [this](uint32_t s, const Bytes&, bool) { requests.push_back(s); };
    e.on_discarded_headers = [this](uint32_t s, const Bytes&) { discarded.push_back(s); };
    return e;
  }
  Bytes feed(const Bytes& in) {
    c.receive(in.data(), in.size());
    return c.take_output();
  }
};

const Bytes kGet = {0x82, 0x86, 0x84};  // :method GET, :scheme http, :path /

}  // namespace

TEST(http2_flow_control_holds_data_until_the_window_opens) {
  // The client allows 1 byte per stream (SETTINGS_INITIAL_WINDOW_SIZE = 1).
  Server s({{kInitialWindowSize, 1}});
  s.feed(frame(kHeaders, kEndHeaders | kEndStream, 1, kGet));
  s.c.send_headers(1, Bytes{0x88}, false);
  const std::string body = "0123456789";
  s.c.send_data(1, reinterpret_cast<const uint8_t*>(body.data()), body.size(), true);
  CHECK_EQ(described(s.c.take_output(), kData), "DATA stream 1 len 1 | ");
  CHECK_EQ(s.c.buffered(1), size_t(9));
  CHECK_EQ(s.c.send_window(1), int64_t(0));
  // 4 more bytes of room: 4 bytes go out.
  CHECK_EQ(described(s.feed(window_update(1, 4)), kData), "DATA stream 1 len 4 | ");
  // The rest, with END_STREAM on the last byte; the stream is then closed.
  CHECK_EQ(described(s.feed(window_update(1, 100)), kData), "DATA stream 1 len 5 END_STREAM | ");
  CHECK(s.c.stream_state(1) == StreamState::closed);
  CHECK_EQ(s.c.connection_send_window(), int64_t(65535 - 10));
}

TEST(http2_initial_window_change_can_make_a_window_negative) {
  Server s;
  s.feed(frame(kHeaders, kEndHeaders | kEndStream, 1, kGet));
  s.c.send_headers(1, Bytes{0x88}, false);
  Bytes body(100, 'x');
  s.c.send_data(1, body.data(), 60, false);  // 60 of the 65535 used
  s.c.take_output();
  // The client shrinks the initial window to 20: the stream's window becomes 20 - 60 = -40.
  s.feed(settings({{kInitialWindowSize, 20}}));
  CHECK_EQ(s.c.send_window(1), int64_t(-40));
  s.c.send_data(1, body.data() + 60, 40, true);
  CHECK_EQ(described(s.c.take_output(), kData), "");  // nothing while the window is negative
  CHECK_EQ(described(s.feed(window_update(1, 40)), kData), "");  // back to 0: still nothing
  CHECK_EQ(described(s.feed(window_update(1, 40)), kData), "DATA stream 1 len 40 END_STREAM | ");
}

TEST(http2_waiting_streams_share_the_window_in_turns) {
  // The client starts every stream with a window of 0: two 40 000-byte responses wait, whole.
  Server s({{kInitialWindowSize, 0}});
  s.feed(frame(kHeaders, kEndHeaders | kEndStream, 1, kGet));
  s.feed(frame(kHeaders, kEndHeaders | kEndStream, 3, kGet));
  Bytes body(40000, 'x');
  for (uint32_t id : {1u, 3u}) {
    s.c.send_headers(id, Bytes{0x88}, false);
    s.c.send_data(id, body.data(), body.size(), true);
  }
  CHECK_EQ(described(s.c.take_output(), kData), "");
  // Now 65535 per stream: the connection's 65535 is shared frame by frame, in turns — not all
  // of stream 1 first. 16384 x 3 + 16383 = 65535.
  std::string order;
  for (const Frame& f : frames_of(s.feed(settings({{kInitialWindowSize, 65535}}))))
    if (f.type == kData) order += std::to_string(f.stream) + ":" + std::to_string(f.payload.size()) + " ";
  CHECK_EQ(order, "1:16384 3:16384 1:16384 3:16383 ");
  CHECK_EQ(s.c.connection_send_window(), int64_t(0));
  // More connection window: the rest, still in turns, each ending its stream.
  order.clear();
  for (const Frame& f : frames_of(s.feed(window_update(0, 1 << 20))))
    if (f.type == kData) order += std::to_string(f.stream) + ":" + std::to_string(f.payload.size()) + (f.has(kEndStream) ? "E " : " ");
  CHECK_EQ(order, "1:7232E 3:7233E ");
  CHECK(s.c.stream_state(1) == StreamState::closed && s.c.stream_state(3) == StreamState::closed);
}

TEST(http2_stream_states_decide_what_a_frame_may_do) {
  // DATA, WINDOW_UPDATE or RST_STREAM on an idle stream: connection errors.
  for (const Bytes& bad : {frame(kData, 0, 1, {1}), window_update(1, 1), frame(kRstStream, 0, 1, {0, 0, 0, 8})}) {
    Server s;
    s.feed(bad);
    CHECK(s.c.closed() && s.c.error() == Error::protocol_error);
  }
  // A request is half-closed (remote) after END_STREAM: more DATA is a STREAM error.
  {
    Server s;
    s.feed(frame(kHeaders, kEndHeaders | kEndStream, 1, kGet));
    CHECK(s.c.stream_state(1) == StreamState::half_closed_remote);
    CHECK_EQ(described(s.feed(frame(kData, 0, 1, {1})), kRstStream), "RST_STREAM stream 1 STREAM_CLOSED | ");
    CHECK(!s.c.closed());
  }
  // After the PEER reset a stream: frames on it are stream errors; after OUR reset: ignored.
  {
    Server s;
    s.feed(frame(kHeaders, kEndHeaders, 1, kGet));
    s.feed(frame(kRstStream, 0, 1, {0, 0, 0, 8}));
    CHECK_EQ(described(s.feed(frame(kData, 0, 1, {1})), kRstStream), "RST_STREAM stream 1 STREAM_CLOSED | ");
    s.feed(frame(kHeaders, kEndHeaders, 3, kGet));
    s.c.send_rst_stream(3, Error::cancel);
    s.c.take_output();
    CHECK_EQ(described(s.feed(frame(kData, 0, 3, {1})), kRstStream), "");
    CHECK(!s.c.closed());
  }
  // A stream closed normally (both END_STREAMs): DATA on it is a connection error.
  {
    Server s;
    s.feed(frame(kHeaders, kEndHeaders | kEndStream, 1, kGet));
    s.c.send_headers(1, Bytes{0x88}, true);
    CHECK(s.c.stream_state(1) == StreamState::closed);
    s.feed(frame(kData, 0, 1, {1}));
    CHECK(s.c.closed() && s.c.error() == Error::stream_closed);
  }
  // Trailers (HEADERS with END_STREAM after DATA) are fine; a second block without END_STREAM is not.
  {
    Server s;
    s.feed(frame(kHeaders, kEndHeaders, 1, kGet));
    s.feed(frame(kData, 0, 1, {1, 2}));
    s.feed(frame(kHeaders, kEndHeaders | kEndStream, 1, {0x40, 1, 'x', 1, 'y'}));
    CHECK(s.c.stream_state(1) == StreamState::half_closed_remote && s.requests.size() == 2);
    s.feed(frame(kHeaders, kEndHeaders, 3, kGet));
    CHECK_EQ(described(s.feed(frame(kHeaders, kEndHeaders, 3, kGet)), kRstStream), "RST_STREAM stream 3 PROTOCOL_ERROR | ");
  }
}

TEST(http2_refused_streams_still_hand_over_their_header_block) {
  // A limit of 1 concurrent stream: the second request is refused — but its header block is
  // still given out (on_discarded_headers): HPACK's dynamic table must see every block.
  Server s({}, 1);
  s.feed(frame(kHeaders, kEndHeaders, 1, kGet));
  CHECK_EQ(described(s.feed(frame(kHeaders, kEndHeaders, 3, kGet)), kRstStream), "RST_STREAM stream 3 REFUSED_STREAM | ");
  CHECK(s.requests == std::vector<uint32_t>{1} && s.discarded == std::vector<uint32_t>{3});
  // A stream that depends on itself (priority): a stream error, block handed over too.
  Server t;
  Bytes self = {0, 0, 0, 1, 16};  // depends on stream 1, weight 16
  self.insert(self.end(), kGet.begin(), kGet.end());
  CHECK_EQ(described(t.feed(frame(kHeaders, kEndHeaders | kPriorityFlag, 1, self)), kRstStream), "RST_STREAM stream 1 PROTOCOL_ERROR | ");
  CHECK(t.discarded == std::vector<uint32_t>{1});
  // Windows above 2^31 - 1: on a stream a stream error, on the connection a connection error.
  Server u;
  u.feed(frame(kHeaders, kEndHeaders, 1, kGet));
  CHECK_EQ(described(u.feed(window_update(1, 0x7fffffff)), kRstStream), "RST_STREAM stream 1 FLOW_CONTROL_ERROR | ");
  u.feed(window_update(0, 0x7fffffff));
  CHECK(u.c.closed() && u.c.error() == Error::flow_control_error);
}

TEST(http2_well_formed_messages) {
  using H = hpack::HeaderList;
  RequestInfo info;
  std::string why;
  CHECK(check_request({{":method", "PUT"}, {":scheme", "https"}, {":path", "/a"}, {":authority", "x"}, {"content-length", "12"}}, &info, &why));
  CHECK(info.method == "PUT" && info.path == "/a" && info.content_length == 12);
  auto bad = [&](const H& h, const char* expected) {
    const bool ok = check_request(h, &info, &why);
    return !ok && why.find(expected) != std::string::npos;
  };
  CHECK(bad({{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"Host", "x"}}, "uppercase"));
  CHECK(bad({{":method", "GET"}, {":scheme", "http"}, {"accept", "*"}, {":path", "/"}}, "after a regular"));
  CHECK(bad({{":method", "GET"}, {":method", "GET"}, {":scheme", "http"}, {":path", "/"}}, "twice"));
  CHECK(bad({{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":status", "200"}}, "not allowed"));
  CHECK(bad({{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"connection", "keep-alive"}}, "connection-specific"));
  CHECK(bad({{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"te", "gzip"}}, "te"));
  CHECK(bad({{":method", "GET"}, {":scheme", "http"}, {":path", ""}}, "empty :path"));
  CHECK(bad({{":scheme", "http"}, {":path", "/"}}, "no :method"));
  CHECK(check_request({{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {"te", "trailers"}}, &info, &why));
  CHECK(check_request({{":method", "CONNECT"}, {":authority", "x:443"}}, &info, &why));
  CHECK(!check_trailers({{":path", "/"}}, &why));
  int status = 0;
  int64_t length = 0;
  CHECK(check_response({{":status", "201"}, {"content-length", "0"}}, &status, &length, &why) && status == 201 && length == 0);
  CHECK(!check_response({{"content-type", "text/plain"}}, &status, &length, &why));
}
