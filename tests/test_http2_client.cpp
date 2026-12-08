// Step C1.18b — the HTTP/2 upload client (src/http2/client.h) against a server
// Connection in memory: responses, backpressure, the server's stream limit,
// cancel, GOAWAY, malformed answers.

#include <algorithm>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/client.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "test.h"

using namespace wr;
using namespace wr::http2;

namespace {

// A small server: records requests and body bytes; answers when asked to.
struct TestServer {
  std::string log;
  std::map<uint32_t, size_t> body;
  hpack::Decoder decoder;
  Connection c;
  explicit TestServer(Settings s = Settings()) : c(Role::server, events(), s) { c.start(); }
  Connection::Events events() {
    Connection::Events e;
    e.on_headers = [this](uint32_t stream, const Bytes& block, bool end) {
      hpack::HeaderList h;
      decoder.decode(block, h);
      std::string path;
      for (const auto& x : h)
        if (x.name == ":path") path = x.value;
      log += "request " + std::to_string(stream) + " " + path + (end ? " (no body)" : "") + " | ";
    };
    e.on_data = [this](uint32_t stream, const uint8_t*, size_t n, bool end) {
      body[stream] += n;
      if (end) log += "body " + std::to_string(stream) + " " + std::to_string(body[stream]) + " | ";
    };
    e.on_rst_stream = [this](uint32_t stream, Error err) { log += "reset " + std::to_string(stream) + " " + error_name(err) + " | "; };
    return e;
  }
  void answer(uint32_t stream, const hpack::HeaderList& headers, const std::string& text = "") {
    Bytes block;
    hpack::Encoder().encode(headers, block);
    c.send_headers(stream, block, text.empty());
    if (!text.empty()) c.send_data(stream, reinterpret_cast<const uint8_t*>(text.data()), text.size(), true);
  }
};

struct Pair {
  std::string log;
  TestServer server;
  Client client;
  explicit Pair(Settings s = Settings(), size_t high_water = 64 * 1024)
      : server(s), client(events(), high_water) {
    client.start();
    pump();
  }
  Client::Events events() {
    Client::Events e;
    e.on_response = [this](uint32_t s, int status, const hpack::HeaderList&) { log += "response " + std::to_string(s) + " " + std::to_string(status) + " | "; };
    e.on_body = [this](uint32_t s, const uint8_t* d, size_t n) { log += "body " + std::to_string(s) + " \"" + std::string(d, d + n) + "\" | "; };
    e.on_done = [this](uint32_t s) { log += "done " + std::to_string(s) + " | "; };
    e.on_failed = [this](uint32_t s, Error err, bool retry, const std::string&) {
      log += "failed " + std::to_string(s) + " " + error_name(err) + (retry ? " retry" : "") + " | ";
    };
    e.on_writable = [this](uint32_t s) { log += "writable " + std::to_string(s) + " | "; };
    return e;
  }
  void pump() {
    for (int i = 0; i < 50 && (client.has_output() || server.c.has_output()); i++) {
      Bytes a = client.take_output(), b = server.c.take_output();
      if (!a.empty()) server.c.receive(a.data(), a.size());
      if (!b.empty()) client.receive(b.data(), b.size());
    }
  }
};

const hpack::HeaderList put(const std::string& path) {
  return {{":method", "PUT"}, {":scheme", "https"}, {":authority", "ingest.example.com"}, {":path", path}, {"content-type", "video/mp4"}};
}

}  // namespace

TEST(http2_client_uploads_and_reads_the_answer) {
  Pair p;
  const uint32_t s = p.client.request(put("/video/segment-1.cmfv"), false);
  Bytes body(30000, 7);
  CHECK(p.client.write(s, body.data(), 20000));
  CHECK(p.client.write(s, body.data() + 20000, 10000));
  p.client.end(s);
  p.pump();
  p.server.answer(s, {{":status", "201"}, {"content-type", "text/plain"}}, "stored");
  p.pump();
  CHECK_EQ(s, 1u);
  CHECK_EQ(p.server.log, "request 1 /video/segment-1.cmfv | body 1 30000 | ");
  CHECK_EQ(p.log, "response 1 201 | body 1 \"stored\" | done 1 | ");
  CHECK_EQ(p.client.active(), size_t(0));
}

TEST(http2_client_backpressure_follows_the_server_windows) {
  // The server lets nothing through at first (INITIAL_WINDOW_SIZE 0). With a high-water mark
  // of 32 KB the stream stops being writable; as the server opens its window, it drains, and
  // below 16 KB it is writable again — once.
  Settings closed;
  closed.initial_window_size = 0;
  Pair p(closed, 32 * 1024);
  const uint32_t s = p.client.request(put("/x"), false);
  Bytes body(40000, 1);
  p.client.write(s, body.data(), body.size());
  p.pump();
  CHECK(!p.client.writable(s));
  CHECK_EQ(p.client.buffered(s), size_t(40000));
  Bytes update;
  write_window_update(update, s, 20000);
  p.client.receive(update.data(), update.size());
  CHECK_EQ(p.client.buffered(s), size_t(20000));
  CHECK_EQ(p.log, "");                 // 20000 is not below 16384 yet
  update.clear();
  write_window_update(update, s, 10000);
  p.client.receive(update.data(), update.size());
  CHECK_EQ(p.client.buffered(s), size_t(10000));
  CHECK_EQ(p.log, "writable 1 | ");
  CHECK(p.client.writable(s));
}

TEST(http2_client_waits_for_the_server_stream_limit) {
  Settings one;
  one.max_concurrent_streams = 1;
  Pair p(one);
  const uint32_t a = p.client.request(put("/a"), true);
  const uint32_t b = p.client.request(put("/b"), true);
  p.pump();
  CHECK_EQ(p.server.log, "request 1 /a (no body) | ");  // b waits
  CHECK_EQ(p.client.waiting(), size_t(1));
  p.server.answer(a, {{":status", "200"}});
  p.pump();
  CHECK_EQ(p.server.log, "request 1 /a (no body) | request 3 /b (no body) | ");
  CHECK_EQ(b, 3u);
  CHECK_EQ(p.client.waiting(), size_t(0));
}

TEST(http2_client_cancel_goaway_and_bad_answers) {
  // Cancel: the server sees RST_STREAM CANCEL.
  {
    Pair p;
    const uint32_t s = p.client.request(put("/live"), false);
    Bytes chunk(1000, 2);
    p.client.write(s, chunk.data(), chunk.size());
    p.client.cancel(s);
    p.pump();
    CHECK_EQ(p.server.log, "request 1 /live | reset 1 CANCEL | ");
    CHECK(!p.client.write(s, chunk.data(), chunk.size()));
  }
  // GOAWAY saying "the last stream I processed is 1": stream 3 was not — safe to retry.
  {
    Pair p;
    p.client.request(put("/a"), true);
    p.client.request(put("/b"), true);
    p.pump();
    p.server.c.goaway(Error::no_error);  // last stream = the highest it saw: 3
    Bytes g;
    write_goaway(g, 1, Error::no_error);
    p.client.receive(g.data(), g.size());
    CHECK_EQ(p.log, "failed 3 REFUSED_STREAM retry | ");
    CHECK_EQ(p.client.request(put("/c"), true), 0u);  // no new requests on a connection going away
  }
  // A response without :status is malformed: the stream is reset and the request failed.
  {
    Pair p;
    const uint32_t s = p.client.request(put("/a"), true);
    p.pump();
    p.server.answer(s, {{"content-type", "text/plain"}});
    p.pump();
    CHECK_EQ(p.log, "failed 1 PROTOCOL_ERROR | ");
    CHECK_EQ(p.server.log, "request 1 /a (no body) | reset 1 PROTOCOL_ERROR | ");
  }
  // REFUSED_STREAM: the server did not process it — safe to retry.
  {
    Pair p;
    const uint32_t s = p.client.request(put("/a"), true);
    p.pump();
    p.server.c.send_rst_stream(s, Error::refused_stream);
    p.pump();
    CHECK_EQ(p.log, "failed 1 REFUSED_STREAM retry | ");
  }
}

// C1.24a: the P4 ran out of PSRAM after ~50 s of recording — every finished stream kept its
// send buffer's capacity (erase() keeps it; 128 closed streams are remembered). After many
// uploads that each waited for window, the connection must hold no buffer at all.
TEST(http2_client_finished_uploads_keep_no_memory) {
  Settings small;
  small.initial_window_size = 16384;  // every 50 KB body has to wait for WINDOW_UPDATEs
  Pair p(small, 1 << 20);
  Bytes body(50000, 9);
  size_t peak = 0;
  for (int i = 0; i < 200; i++) {
    const uint32_t s = p.client.request(put("/video/segment-" + std::to_string(i) + ".cmfv"), false);
    p.client.write(s, body.data(), body.size());
    p.client.end(s);
    peak = std::max(peak, p.client.queued_capacity());
    p.pump();
    p.server.answer(s, {{":status", "201"}});
    p.pump();
  }
  CHECK(peak >= 30000);                              // the bodies did wait
  CHECK_EQ(p.client.queued_capacity(), size_t(0));   // and nothing is held afterwards
  CHECK_EQ(p.client.active(), size_t(0));
}
