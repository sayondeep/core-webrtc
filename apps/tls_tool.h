// tls_tool.h — Step C1.19a: PEM files into tls::Config, for the tools (h2_upload,
// h2_receiver). The library takes DER; tools and humans keep PEM. Tooling, not product.

#pragma once

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "tls/session.h"

namespace wr::tool {

inline std::string read_text(const std::string& path) {
  std::ifstream f(path);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

// --ca FILE (one or more roots), --cert FILE (our certificate, then its intermediates),
// --key FILE. False and a message if a file is missing or holds nothing usable.
inline bool load_pem(tls::Config& c, const std::string& ca, const std::string& cert, const std::string& key) {
  if (!ca.empty()) {
    c.trust_roots = tls::certificates_from_pem(read_text(ca));
    if (c.trust_roots.empty()) return std::fprintf(stderr, "no certificate in %s\n", ca.c_str()), false;
  }
  if (cert.empty() != key.empty()) return std::fprintf(stderr, "--cert and --key go together\n"), false;
  if (!cert.empty()) {
    auto chain = tls::certificates_from_pem(read_text(cert));
    if (chain.empty()) return std::fprintf(stderr, "no certificate in %s\n", cert.c_str()), false;
    tls::Identity id;
    id.certificate = chain[0];
    id.intermediates.assign(chain.begin() + 1, chain.end());
    id.key.der = tls::der_from_pem(read_text(key), "PRIVATE KEY");
    if (id.key.der.empty()) return std::fprintf(stderr, "no private key in %s\n", key.c_str()), false;
    c.identity = std::move(id);
  }
  return true;
}

inline std::string hex_fingerprint(const std::array<uint8_t, 32>& f, size_t bytes = 8) {
  std::string s;
  char b[4];
  for (size_t i = 0; i < bytes; i++) {
    std::snprintf(b, sizeof b, "%02x", f[i]);
    s += (i ? ":" : "") + std::string(b);
  }
  return s + ":...";
}

}  // namespace wr::tool
