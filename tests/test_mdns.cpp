// Step 39: a browser's ".local" candidate, resolved with a one-shot mDNS query (ice/mdns.h).

#include <functional>
#include <string>
#include <vector>

#include "core/loop.h"
#include "core/socket.h"
#include "ice/agent.h"
#include "ice/mdns.h"
#include "test.h"

using namespace wr;
using namespace wr::ice;

namespace {

// A response: header, optional question (for compression), then the records given as raw bytes.
Bytes response(uint16_t id, const std::string& question, const std::vector<Bytes>& answers, uint16_t flags = 0x8400) {
  Bytes q = question.empty() ? Bytes{} : mdns::encode_query(0, question);
  ByteWriter w;
  w.u16(id);
  w.u16(flags);
  w.u16(question.empty() ? 0 : 1);
  w.u16(uint16_t(answers.size()));
  w.u16(0), w.u16(0);
  if (!q.empty()) w.bytes(q.data() + 12, q.size() - 12);  // the question part of a query
  for (const Bytes& a : answers) w.bytes(a.data(), a.size());
  return w.buffer();
}

// One record: `name` as labels (or the 2-byte pointer given), type, class, TTL, rdata.
Bytes record(const Bytes& name, uint16_t type, uint16_t cls, const Bytes& rdata) {
  ByteWriter w;
  w.bytes(name.data(), name.size());
  w.u16(type);
  w.u16(cls);
  w.u32(120);
  w.u16(uint16_t(rdata.size()));
  w.bytes(rdata.data(), rdata.size());
  return w.buffer();
}

// Runs the loop until `done` or `max_ms`; leaves no timer behind.
void run_until(EventLoop& loop, std::function<bool()> done, int64_t max_ms) {
  EventLoop::TimerId tick = 0, stop = 0;
  std::function<void()> check = [&] {
    tick = 0;
    if (done()) return loop.stop();
    tick = loop.add_timer(5, check);
  };
  tick = loop.add_timer(0, check);
  stop = loop.add_timer(max_ms, [&] {
    stop = 0;
    loop.stop();
  });
  loop.run();
  if (tick) loop.cancel_timer(tick);
  if (stop) loop.cancel_timer(stop);
}

Bytes labels(const std::string& name) {
  Bytes q = mdns::encode_query(0, name);
  return Bytes(q.begin() + 12, q.end() - 4);  // the name inside a query
}

}  // namespace

TEST(mdns_names_and_the_query) {
  CHECK(mdns::is_mdns_name("5859617d-2984-4dab-ab9c-3e9d786142cf.local"));
  CHECK(mdns::is_mdns_name("Camera.LOCAL."));
  CHECK(!mdns::is_mdns_name(".local"));
  CHECK(!mdns::is_mdns_name("192.168.0.9"));
  CHECK(!mdns::is_mdns_name("local.example.com"));
  // Exact bytes: id, flags 0, one question, "ab.local" as labels, type A, class IN.
  Bytes q = mdns::encode_query(0x1234, "ab.local");
  CHECK_EQ(to_hex(q.data(), q.size()),
           std::string("1234" "0000" "0001" "0000" "0000" "0000" "02" "6162" "05" "6c6f63616c" "00" "0001" "0001"));
}

TEST(mdns_finds_the_a_record) {
  const Bytes ip = {192, 168, 0, 42};
  // Mixed case and the mDNS cache-flush bit on the class: still the answer.
  Bytes r = response(0x1234, "", {record(labels("AB.Local"), 1, 0x8001, ip)});
  auto got = mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local");
  CHECK(got && *got == "192.168.0.42");
  // A compressed name: a pointer back to the question (offset 12).
  r = response(0x1234, "ab.local", {record({0xc0, 0x0c}, 1, 1, ip)});
  got = mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local");
  CHECK(got && *got == "192.168.0.42");
  // An AAAA record first (skipped), the A record after it.
  r = response(0x1234, "", {record(labels("ab.local"), 28, 1, Bytes(16, 0xfe)), record(labels("ab.local"), 1, 1, ip)});
  got = mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local");
  CHECK(got && *got == "192.168.0.42");
  // ID 0: a multicast answer, accepted. Another ID: someone else's answer.
  r = response(0, "", {record(labels("ab.local"), 1, 1, ip)});
  CHECK(mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local").has_value());
  r = response(0x9999, "", {record(labels("ab.local"), 1, 1, ip)});
  CHECK(!mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local").has_value());
  // Another name, a query (not a response): nothing.
  r = response(0x1234, "", {record(labels("cd.local"), 1, 1, ip)});
  CHECK(!mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local").has_value());
  r = response(0x1234, "", {record(labels("ab.local"), 1, 1, ip)}, 0x0000);
  CHECK(!mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local").has_value());
}

TEST(mdns_rejects_broken_answers) {
  const Bytes ip = {192, 168, 0, 42};
  Bytes good = response(0x1234, "ab.local", {record({0xc0, 0x0c}, 1, 1, ip)});
  // Every truncation: no answer, no crash (untrusted input).
  for (size_t n = 0; n < good.size(); n++)
    CHECK(!mdns::find_a_record(good.data(), n, 0x1234, "ab.local").has_value());
  // A pointer to itself: a loop, refused.
  Bytes loop = response(0x1234, "", {record({0xc0, 0x0c}, 1, 1, ip)});
  CHECK(!mdns::find_a_record(loop.data(), loop.size(), 0x1234, "ab.local").has_value());
  // rdlength beyond the message.
  Bytes r = response(0x1234, "", {record(labels("ab.local"), 1, 1, ip)});
  r[r.size() - 5] = 0x40;
  CHECK(!mdns::find_a_record(r.data(), r.size(), 0x1234, "ab.local").has_value());
}

// A fake responder on 127.0.0.1 in place of the mDNS group.
struct Responder {
  UdpSocket socket;
  int queries = 0;
  bool silent = false;
  EventLoop& loop;
  explicit Responder(EventLoop& l) : loop(l) {
    socket.bind(0, "127.0.0.1");
    loop.watch_readable(socket.fd(), [this] {
      uint8_t buf[512];
      SocketAddr from;
      long n = socket.recv_from(buf, sizeof buf, from);
      if (n < 12) return;
      queries++;
      if (silent) return;
      const uint16_t id = uint16_t(buf[0] << 8 | buf[1]);
      // Answer as a legacy-unicast responder: same ID, the name compressed back to the question.
      Bytes question(buf + 12, buf + n);
      ByteWriter w;
      w.u16(id), w.u16(0x8400), w.u16(1), w.u16(1), w.u16(0), w.u16(0);
      w.bytes(question.data(), question.size());
      Bytes rec = record({0xc0, 0x0c}, 1, 1, {10, 1, 2, 3});
      w.bytes(rec.data(), rec.size());
      socket.send_to(w.buffer().data(), w.buffer().size(), from);
    });
  }
  ~Responder() { loop.unwatch(socket.fd()); }
};

TEST(mdns_resolver_asks_once_and_remembers) {
  EventLoop loop;
  Responder responder(loop);
  mdns::Resolver resolver(loop, responder.socket.local_addr());
  std::vector<std::string> answers;
  auto done = [&](const std::string&, const std::optional<std::string>& ip) { answers.push_back(ip ? *ip : "none"); };
  resolver.resolve("browser.local", done);
  resolver.resolve("BROWSER.local", done);  // the same name, asked again while the first query runs: joins it
  run_until(loop, [&] { return answers.size() >= 2; }, 2000);
  CHECK_EQ(answers.size(), size_t(2));
  if (answers.size() == 2) CHECK(answers[0] == "10.1.2.3" && answers[1] == "10.1.2.3");
  CHECK_EQ(responder.queries, 1);
  resolver.resolve("browser.local", done);  // known now: answered without a query
  run_until(loop, [&] { return answers.size() >= 3; }, 500);
  CHECK_EQ(answers.size(), size_t(3));
  CHECK_EQ(responder.queries, 1);
}

TEST(mdns_resolver_repeats_then_gives_up) {
  EventLoop loop;
  Responder responder(loop);
  responder.silent = true;
  mdns::Resolver resolver(loop, responder.socket.local_addr());
  bool called = false;
  std::optional<std::string> result = std::string("unset");
  resolver.resolve("gone.local", [&](const std::string&, const std::optional<std::string>& ip) {
    called = true;
    result = ip;
  });
  const int64_t start = EventLoop::now_ms();
  run_until(loop, [&] { return called; }, 5000);
  const int64_t took = EventLoop::now_ms() - start;
  CHECK(called && !result.has_value());
  CHECK_EQ(responder.queries, int(mdns::Resolver::kSends));  // at 0, 250, 750, 1750 ms
  CHECK(took >= mdns::Resolver::kGiveUpMs - 50 && took < mdns::Resolver::kGiveUpMs + 500);
}
