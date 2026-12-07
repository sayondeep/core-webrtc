#include "ice/mdns.h"

#include <cctype>

#include "platform/platform.h"

namespace wr::ice::mdns {

static std::string lower_without_dot(std::string s) {
  if (!s.empty() && s.back() == '.') s.pop_back();
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool is_mdns_name(const std::string& host) {
  std::string h = lower_without_dot(host);
  const std::string suffix = ".local";
  return h.size() > suffix.size() && h.compare(h.size() - suffix.size(), suffix.size(), suffix) == 0;
}

Bytes encode_query(uint16_t id, const std::string& name) {
  ByteWriter w;
  w.u16(id);
  w.u16(0);  // flags: a standard query
  w.u16(1);  // one question
  w.u16(0), w.u16(0), w.u16(0);
  // The name as labels: "abc.local" -> 3 'abc' 5 'local' 0
  std::string n = name;
  if (!n.empty() && n.back() == '.') n.pop_back();
  size_t start = 0;
  while (start <= n.size()) {
    size_t dot = n.find('.', start);
    if (dot == std::string::npos) dot = n.size();
    size_t len = dot - start;
    if (len > 63) len = 63;  // the longest label DNS allows
    w.u8(uint8_t(len));
    w.bytes(reinterpret_cast<const uint8_t*>(n.data() + start), len);
    start = dot + 1;
  }
  w.u8(0);
  w.u16(1);  // type A
  w.u16(1);  // class IN
  return w.buffer();
}

// Read the (possibly compressed) name at `at`, lower case, dotted. `at` moves
// past the name as it appears in place (a pointer counts 2 bytes).
static bool read_name(const uint8_t* p, size_t len, size_t& at, std::string& out) {
  out.clear();
  size_t pos = at;
  bool jumped = false;
  int jumps = 0;
  for (;;) {
    if (pos >= len) return false;
    uint8_t l = p[pos];
    if ((l & 0xc0) == 0xc0) {  // a pointer to a name earlier in the message
      if (pos + 1 >= len || ++jumps > 16) return false;
      size_t target = size_t(l & 0x3f) << 8 | p[pos + 1];
      if (!jumped) at = pos + 2;
      jumped = true;
      pos = target;
      continue;
    }
    if (l & 0xc0) return false;  // 01 / 10: reserved label types
    pos++;
    if (l == 0) break;
    if (pos + l > len || out.size() + l + 1 > 255) return false;
    if (!out.empty()) out += '.';
    for (size_t i = 0; i < l; i++) out += char(std::tolower(p[pos + i]));
    pos += l;
  }
  if (!jumped) at = pos;
  return true;
}

std::optional<std::string> find_a_record(const uint8_t* p, size_t len, uint16_t id, const std::string& name) {
  if (len < 12) return std::nullopt;
  const uint16_t got_id = uint16_t(p[0] << 8 | p[1]);
  const uint16_t flags = uint16_t(p[2] << 8 | p[3]);
  if (!(flags & 0x8000)) return std::nullopt;  // not a response
  if (got_id != id && got_id != 0) return std::nullopt;
  const unsigned questions = unsigned(p[4] << 8 | p[5]);
  const unsigned records = unsigned(p[6] << 8 | p[7]) + unsigned(p[8] << 8 | p[9]) + unsigned(p[10] << 8 | p[11]);
  const std::string want = lower_without_dot(name);
  size_t at = 12;
  std::string n;
  for (unsigned i = 0; i < questions; i++) {
    if (!read_name(p, len, at, n) || at + 4 > len) return std::nullopt;
    at += 4;
  }
  for (unsigned i = 0; i < records && i < 64; i++) {
    if (!read_name(p, len, at, n) || at + 10 > len) return std::nullopt;
    const uint16_t type = uint16_t(p[at] << 8 | p[at + 1]);
    const uint16_t cls = uint16_t((p[at + 2] << 8 | p[at + 3]) & 0x7fff);  // top bit: mDNS "cache flush"
    const size_t rdlength = size_t(p[at + 8] << 8 | p[at + 9]);
    at += 10;
    if (at + rdlength > len) return std::nullopt;
    if (type == 1 && cls == 1 && rdlength == 4 && n == want)
      return std::to_string(p[at]) + "." + std::to_string(p[at + 1]) + "." + std::to_string(p[at + 2]) + "." +
             std::to_string(p[at + 3]);
    at += rdlength;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------- the resolver

Resolver::Resolver(EventLoop& loop, std::optional<SocketAddr> target)
    : loop_(loop), target_(target ? *target : *SocketAddr::from_ipv4("224.0.0.251", 5353)), group_(!target) {}

Resolver::~Resolver() {
  if (later_timer_) loop_.cancel_timer(later_timer_);
  for (auto& entry : queries_)
    if (entry.second.timer) loop_.cancel_timer(entry.second.timer);
  if (open_) loop_.unwatch(socket_.fd());
}

bool Resolver::open() {
  if (open_) return true;
  if (group_) {
    // Port 5353, in the group, on our interface: what answers a browser.
    const std::string iface = interface_.empty() ? "0.0.0.0" : interface_;
    if (!socket_.bind_shared(5353) || !socket_.join_multicast("224.0.0.251", iface)) {
      log("mDNS: cannot join the group on port 5353 (" + iface + "): asking as a legacy unicast querier instead");
      group_ = false;
    }
  }
  if (!group_ && !socket_.bind(0)) return false;  // our own port: legacy unicast (RFC 6762 §6.7)
  loop_.watch_readable(socket_.fd(), [this] { on_readable(); });
  open_ = true;
  return true;
}

void Resolver::resolve(const std::string& name, Done done) {
  const std::string key = lower_without_dot(name);
  auto known = resolved_.find(key);
  if (known != resolved_.end()) {
    std::string ip = known->second;
    later([done, name, ip] { done(name, ip); });  // always later, never inside the caller
    return;
  }
  auto it = queries_.find(key);
  if (it != queries_.end()) {
    it->second.waiting.push_back(std::move(done));
    return;
  }
  if (!open()) {
    log("mDNS: no socket for queries");
    later([done, name] { done(name, std::nullopt); });
    return;
  }
  Query& q = queries_[key];
  q.name = name;
  if (group_) {
    q.id = 0;  // a multicast query: answers come to the group with ID 0 (RFC 6762 §18.1)
  } else {
    uint8_t r[2];
    platform::fill_random(r, sizeof r);
    q.id = uint16_t(r[0] << 8 | r[1]);
    if (q.id == 0) q.id = 1;  // a legacy unicast query: the answer repeats this ID
  }
  q.waiting.push_back(std::move(done));
  send(q);
  q.timer = loop_.add_timer(kSendAtMs[1] - kSendAtMs[0], [this, key] { step(key); });
}

void Resolver::send(Query& q) {
  Bytes query = encode_query(q.id, q.name);
  socket_.send_to(query.data(), query.size(), target_);
  q.sent++;
}

void Resolver::step(const std::string& key) {
  auto it = queries_.find(key);
  if (it == queries_.end()) return;
  Query& q = it->second;
  q.timer = 0;
  if (q.sent < kSends) {
    send(q);
    const int64_t next_at = q.sent < kSends ? kSendAtMs[q.sent] : kGiveUpMs;
    q.timer = loop_.add_timer(next_at - kSendAtMs[q.sent - 1], [this, key] { step(key); });
    return;
  }
  log("mDNS: no answer for " + q.name + " after " + std::to_string(q.sent) + " queries");
  finish(key, std::nullopt);
}

void Resolver::on_readable() {
  uint8_t buf[1500];
  SocketAddr from;
  for (;;) {
    long n = socket_.recv_from(buf, sizeof buf, from);
    if (n <= 0) return;
    for (auto& entry : queries_) {
      auto ip = find_a_record(buf, size_t(n), entry.second.id, entry.second.name);
      if (!ip) continue;
      log("mDNS: " + entry.second.name + " is " + *ip + " (answered by " + from.to_string() + ")");
      resolved_[entry.first] = *ip;
      finish(entry.first, ip);
      break;  // finish() changed queries_
    }
  }
}

void Resolver::later(std::function<void()> fn) {
  later_.push_back(std::move(fn));
  if (later_timer_) return;
  later_timer_ = loop_.add_timer(0, [this] {
    later_timer_ = 0;
    std::vector<std::function<void()>> due;
    due.swap(later_);
    for (auto& f : due) f();
  });
}

void Resolver::finish(const std::string& key, const std::optional<std::string>& ipv4) {
  auto it = queries_.find(key);
  if (it == queries_.end()) return;
  if (it->second.timer) loop_.cancel_timer(it->second.timer);
  std::vector<Done> waiting = std::move(it->second.waiting);
  std::string name = it->second.name;
  queries_.erase(it);
  for (Done& d : waiting) d(name, ipv4);
}

}  // namespace wr::ice::mdns
