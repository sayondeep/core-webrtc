// h2_receiver — Step C1.18c: a DASH-IF Live Media Ingest receiving entity
// over HTTP/2 (h2c, prior knowledge), on 127.0.0.1 only. Test tooling: it
// receives our uploads and answers what DASH-IF §5.3 says a receiver answers.
//
//   ./build-cmaf/h2_receiver [port] [--out DIR] [--point /ingest/] ...  (default 8080, ./received)
//   ./build-cmaf/h2_upload replay ... http://127.0.0.1:8080/ingest/cam1/
//
// The HTTP/2 handling is h2_server's (C1.16-C1.18a): every request is checked
// (message.h), its body collected and counted against content-length. A
// complete request goes to ingest::Receiver (src/ingest/receiver.h), which
// decides; this program does what it says — writes the body under DIR at the
// request's path, or removes a file — and answers its status, with the reason
// as a one-line text body. One line per request is printed:
//
//   PUT /ingest/cam1/video/segment-1.cmfv 201 a segment of 30 frames (12345 bytes)
//
// and a line "problem: ..." when the receiver accepts something that looks
// wrong (a jump in a track's decode times).

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "core/loop.h"
#include "core/tcp.h"
#include "http2/connection.h"
#include "http2/hpack.h"
#include "http2/message.h"
#include "ingest/receiver.h"

using namespace wr;
using namespace wr::http2;

namespace {

struct Request {
  RequestInfo info;
  std::string content_type;
  Bytes body;
};

struct Client {
  TcpConnection tcp;
  std::unique_ptr<Connection> h2;
  hpack::Decoder decoder;
  std::map<uint32_t, Request> requests;
};

// mkdir -p for the folders of `file`.
bool make_folders(const std::string& file) {
  for (size_t at = file.find('/', 1); at != std::string::npos; at = file.find('/', at + 1)) {
    const std::string dir = file.substr(0, at);
    if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return false;
  }
  return true;
}

bool write_file(const std::string& file, const Bytes& body) {
  if (!make_folders(file)) return false;
  FILE* f = std::fopen(file.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(body.data(), 1, body.size(), f) == body.size();
  return std::fclose(f) == 0 && ok;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  uint16_t port = 8080;
  std::string out = "received";
  ingest::ReceiverConfig config;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out = argv[++i];
    else if (std::strcmp(argv[i], "--point") == 0 && i + 1 < argc) {
      std::string p = argv[++i];
      if (p.empty() || p[0] != '/') p = "/" + p;
      if (p.back() != '/') p += '/';
      config.publishing_points.push_back(p);
    } else port = uint16_t(std::atoi(argv[i]));
  }
  ingest::Receiver receiver(config);
  size_t problems_seen = 0;

  EventLoop loop;
  TcpListener listener;
  if (!listener.listen(port, "127.0.0.1")) {
    std::fprintf(stderr, "cannot listen on 127.0.0.1:%u\n", port);
    return 1;
  }
  std::printf("DASH-IF ingest receiver (HTTP/2, h2c) on http://127.0.0.1:%u/, storing into %s/\n", port, out.c_str());
  for (const std::string& p : config.publishing_points) std::printf("  publishing point %s\n", p.c_str());
  std::map<int, std::unique_ptr<Client>> clients;

  auto drop = [&](int fd) {
    loop.unwatch(fd);
    clients.erase(fd);
  };
  auto flush = [&](Client& c) {
    Bytes bytes = c.h2->take_output();
    if (!bytes.empty()) c.tcp.send(bytes.data(), bytes.size());
    if (c.tcp.has_pending()) loop.watch_writable(c.tcp.fd(), [&c] { c.tcp.flush(); });
  };

  loop.watch_readable(listener.fd(), [&] {
    while (auto tcp = listener.accept()) {
      auto c = std::make_unique<Client>();
      c->tcp = std::move(*tcp);
      Client* cp = c.get();
      Connection::Events ev;
      // A complete request: the receiver decides, we store and answer.
      auto complete = [&, cp](uint32_t stream) {
        Request& r = cp->requests[stream];
        if (r.info.content_length >= 0 && r.info.content_length != int64_t(r.body.size())) {
          cp->h2->send_rst_stream(stream, Error::protocol_error);
          cp->requests.erase(stream);
          return;
        }
        ingest::Verdict v = receiver.handle(r.info.method, r.info.path, r.content_type, r.body);
        const std::string file = out + "/" + v.path;
        if (v.action == ingest::Verdict::Action::store && !write_file(file, r.body)) v.status = 500, v.reason = "cannot write " + file;
        if (v.action == ingest::Verdict::Action::remove) {
          if (::unlink(file.c_str()) != 0) v.status = 404, v.reason = "nothing stored there";
        }
        std::printf("%s %s %d %s (%zu bytes)\n", r.info.method.c_str(), r.info.path.c_str(), v.status, v.reason.c_str(), r.body.size());
        for (; problems_seen < receiver.problems().size(); problems_seen++)
          std::printf("problem: %s\n", receiver.problems()[problems_seen].c_str());
        Bytes block;
        hpack::Encoder().encode({{":status", std::to_string(v.status)}, {"content-type", "text/plain"}, {"server", "wr-ingest"}}, block);
        const std::string text = v.reason + "\n";
        cp->h2->send_headers(stream, block, false);
        cp->h2->send_data(stream, reinterpret_cast<const uint8_t*>(text.data()), text.size(), true);
        cp->requests.erase(stream);
      };
      auto decode = [cp](const Bytes& block, hpack::HeaderList& headers) {
        std::string why;
        if (cp->decoder.decode(block, headers, &why)) return true;
        cp->h2->goaway(Error::compression_error, why);
        return false;
      };
      ev.on_discarded_headers = [decode](uint32_t, const Bytes& block) {
        hpack::HeaderList unused;
        decode(block, unused);
      };
      ev.on_headers = [cp, decode, complete](uint32_t stream, const Bytes& block, bool end_stream) {
        hpack::HeaderList headers;
        if (!decode(block, headers)) return;
        std::string why;
        const bool trailers = cp->requests.count(stream) != 0;
        const bool ok = trailers ? check_trailers(headers, &why) : check_request(headers, &cp->requests[stream].info, &why);
        if (!ok) {
          std::printf("stream %u malformed: %s\n", stream, why.c_str());
          cp->h2->send_rst_stream(stream, Error::protocol_error);
          cp->requests.erase(stream);
          return;
        }
        if (!trailers)
          for (const auto& h : headers)
            if (h.name == "content-type") cp->requests[stream].content_type = h.value;
        if (end_stream) complete(stream);
      };
      ev.on_data = [cp, complete](uint32_t stream, const uint8_t* data, size_t n, bool end_stream) {
        auto it = cp->requests.find(stream);
        if (it == cp->requests.end()) return;
        it->second.body.insert(it->second.body.end(), data, data + n);
        if (it->second.info.content_length >= 0 && int64_t(it->second.body.size()) > it->second.info.content_length) {
          cp->h2->send_rst_stream(stream, Error::protocol_error);
          cp->requests.erase(it);
          return;
        }
        if (end_stream) complete(stream);
      };
      ev.on_rst_stream = [cp](uint32_t stream, Error err) {
        if (cp->requests.erase(stream)) std::printf("stream %u reset by the client (%s): nothing stored\n", stream, error_name(err));
      };
      c->h2 = std::make_unique<Connection>(Role::server, ev, [] {
        Settings s;
        s.max_concurrent_streams = 100;
        return s;
      }());
      c->h2->start();
      const int fd = c->tcp.fd();
      clients[fd] = std::move(c);
      flush(*cp);
      loop.watch_readable(fd, [&, fd] {
        Client& cl = *clients[fd];
        uint8_t buf[16384];
        for (;;) {
          long n = cl.tcp.recv(buf, sizeof buf);
          if (n == TcpConnection::kWouldBlock) break;
          if (n <= 0) return drop(fd);
          cl.h2->receive(buf, size_t(n));
          flush(cl);
          if (cl.h2->closed()) {
            while (cl.tcp.has_pending() && cl.tcp.flush()) {
            }
            return drop(fd);
          }
        }
      });
    }
  });
  loop.run();
  return 0;
}
