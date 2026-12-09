// https_request — Step R3b: one HTTPS request through OUR stack (DNS, TCP,
// our TLS client, our HTTP/1.1 client), printed.
//
//   ./build/https_request kinesisvideo.us-east-1.amazonaws.com /describeSignalingChannel '{"ChannelName":"x"}'
//
// With a body it POSTs JSON, without one it GETs. The server must chain to
// Amazon Root CA 1 (src/aws/roots.h), unless --ca <file.der> names another root.
// Unsigned, AWS answers 403 "Missing Authentication Token": that answer, read
// through our TLS, is this step's result. R3c signs the request (src/aws/sigv4.h).

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "aws/roots.h"
#include "core/loop.h"
#include "http/https_client.h"

using namespace wr;

int main(int argc, char** argv) {
  std::string ca_file;
  std::vector<std::string> args;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--ca") == 0 && i + 1 < argc) {
      ca_file = argv[++i];
    } else {
      args.push_back(argv[i]);
    }
  }
  if (args.size() < 2) {
    std::fprintf(stderr, "usage: https_request [--ca root.der] <host> <path> [json body]\n");
    return 2;
  }

  http::HttpsConfig config;
  config.host = args[0];
  if (ca_file.empty()) {
    config.trust_roots.push_back(aws::amazon_root_ca1());
  } else {
    std::ifstream f(ca_file, std::ios::binary);
    config.trust_roots.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }

  http::Request req;
  req.target = args[1];
  if (args.size() > 2) {
    req.method = "POST";
    req.headers.emplace_back("Content-Type", "application/json");
    req.body = args[2];
  } else {
    req.method = "GET";
  }

  EventLoop loop;
  http::HttpsClient client(loop, config);
  const int64_t t0 = EventLoop::now_ms();
  int rc = 1;
  client.request(req, [&](bool ok, const http::Response& r, const std::string& error) {
    const int64_t ms = EventLoop::now_ms() - t0;
    if (!ok) {
      std::printf("failed after %lld ms: %s\n", (long long)ms, error.c_str());
    } else {
      std::printf("TLS: %s, %s (%lld ms in all)\n", client.peer().version.c_str(), client.peer().cipher_suite.c_str(),
                  (long long)ms);
      std::printf("HTTP/1.1 %d %s\n", r.status, r.reason.c_str());
      for (const auto& h : r.headers) std::printf("%s: %s\n", h.first.c_str(), h.second.c_str());
      std::printf("\n%s\n", r.body.c_str());
      rc = 0;
    }
    loop.stop();
  });
  loop.run();
  return rc;
}
