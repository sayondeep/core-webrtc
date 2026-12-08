// tls_device — Step C1.19b: the device side of a certificate request, from the
// command line: a persistent P-256 key in PSA, its CSR, a nonce signature.
//
//   ./build-cmaf/tls_device csr <dir> <id> <out.csr.pem> [--subject S] [--nonce HEX]
//       makes the key <id> in <dir> (PSA keeps persistent keys as files in the
//       current folder: this tool works in <dir>) unless it is there already,
//       writes its CSR as PEM, prints the public key — and with --nonce the
//       nonce signature (r ‖ s, hex), as Matter's ClientCSR returns it
//   ./build-cmaf/tls_device destroy <dir> <id>
//
// The key never leaves PSA: h2_upload --psa-key <id> --psa-dir <dir> signs with
// it in the TLS handshake. Then e.g.  openssl req -in out.csr.pem -verify -noout
// Tooling, not product.

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "core/base64.h"
#include "tls/keys.h"

using namespace wr;

namespace {

std::string hex(const Bytes& b) {
  std::string s;
  char x[3];
  for (uint8_t v : b) {
    std::snprintf(x, sizeof x, "%02x", v);
    s += x;
  }
  return s;
}

Bytes from_hex_string(const std::string& h) {
  Bytes out;
  for (size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(uint8_t(std::strtoul(h.substr(i, 2).c_str(), nullptr, 16)));
  return out;
}

std::string pem(const Bytes& der, const char* label) {
  const std::string b64 = base64_encode(der.data(), der.size());
  std::string s = std::string("-----BEGIN ") + label + "-----\n";
  for (size_t at = 0; at < b64.size(); at += 64) s += b64.substr(at, 64) + "\n";
  return s + "-----END " + label + "-----\n";
}

int usage() {
  std::fprintf(stderr,
               "usage: tls_device csr <dir> <id> <out.csr.pem> [--subject S] [--nonce HEX]\n"
               "       tls_device destroy <dir> <id>\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) return usage();
  const std::string mode = argv[1], dir = argv[2];
  const uint32_t id = uint32_t(std::strtoul(argv[3], nullptr, 0));
  if (!id) return usage();
  std::string out, subject = "O=wr test,CN=camera", nonce_hex;
  if (mode == "csr") {
    if (argc < 5) return usage();
    out = argv[4];
    for (int i = 5; i + 1 < argc; i += 2) {
      if (std::strcmp(argv[i], "--subject") == 0) subject = argv[i + 1];
      else if (std::strcmp(argv[i], "--nonce") == 0) nonce_hex = argv[i + 1];
      else return usage();
    }
    if (out[0] != '/') {  // relative to where we were started, not to <dir>
      char cwd[1024];
      if (getcwd(cwd, sizeof cwd)) out = std::string(cwd) + "/" + out;
    }
  }
  if (chdir(dir.c_str()) != 0) return std::fprintf(stderr, "cannot enter %s\n", dir.c_str()), 1;

  if (mode == "destroy") {
    if (!tls::destroy_key(id)) return std::fprintf(stderr, "no key %u in %s\n", id, dir.c_str()), 1;
    std::printf("key %u destroyed\n", id);
    return 0;
  }
  if (mode != "csr") return usage();
  std::string error;
  if (!tls::key_exists(id)) {
    if (!tls::generate_p256({id}, &error)) return std::fprintf(stderr, "key: %s\n", error.c_str()), 1;
    std::printf("key %u: a new P-256 key in PSA (persistent, in %s)\n", id, dir.c_str());
  } else {
    std::printf("key %u: the existing key\n", id);
  }
  const Bytes pub = tls::public_key(id);
  std::printf("public key: %s\n", hex(pub).c_str());
  const Bytes csr = tls::make_csr(id, subject, &error);
  if (csr.empty()) return std::fprintf(stderr, "CSR: %s\n", error.c_str()), 1;
  std::ofstream(out) << pem(csr, "CERTIFICATE REQUEST");
  std::printf("CSR: %zu bytes, subject %s -> %s\n", csr.size(), subject.c_str(), out.c_str());
  if (!nonce_hex.empty()) {
    const Bytes nonce = from_hex_string(nonce_hex);
    const Bytes sig = tls::sign_raw(id, nonce.data(), nonce.size());
    std::printf("nonce signature (r||s, %zu bytes): %s\n", sig.size(), hex(sig).c_str());
    std::printf("verifies under the CSR's key: %s\n", tls::verify_raw(*tls::read_csr(csr), nonce.data(), nonce.size(), sig) ? "yes" : "NO");
  }
  return 0;
}
