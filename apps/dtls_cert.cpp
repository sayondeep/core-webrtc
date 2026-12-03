// dtls_cert — Step 19: make the device's DTLS certificate and show what is in it.
//
//   ./build/dtls_cert [out.pem]        (default: cert.pem in the current folder)
//
// Then let an INDEPENDENT implementation read the same file. Both must print
// the same fingerprint, and OpenSSL must accept the certificate's signature:
//
//   openssl x509 -in cert.pem -noout -fingerprint -sha256
//   openssl x509 -in cert.pem -noout -text            # every field, decoded
//   openssl verify -check_ss_sig -CAfile cert.pem cert.pem
//
// The fingerprint printed here is what a=fingerprint in our SDP carries from
// now on (run ./build/peer and look at the offer or answer).

#include <cstdio>
#include <string>

#include "dtls/certificate.h"

using namespace wr;

int main(int argc, char** argv) {
  std::string path = argc > 1 ? argv[1] : "cert.pem";

  std::string error;
  auto cert = dtls::Certificate::generate({}, &error);
  if (!cert) {
    std::printf("no certificate: %s\n", error.c_str());
    return 1;
  }
  auto info = dtls::inspect_certificate(cert->der().data(), cert->der().size(), &error);
  if (!info) {
    std::printf("cannot read our own certificate back: %s\n", error.c_str());
    return 1;
  }

  std::printf("made in %lld ms: key pair (ECDSA P-256) + self-signed certificate, %zu bytes of DER\n\n",
              static_cast<long long>(cert->generation_ms()), cert->der().size());
  std::printf("  version      %d\n", info->version);
  std::printf("  serial       %s\n", info->serial.c_str());
  std::printf("  issuer       %s\n", info->issuer.c_str());
  std::printf("  subject      %s\n", info->subject.c_str());
  std::printf("  not before   %s UTC\n", info->not_before.c_str());
  std::printf("  not after    %s UTC\n", info->not_after.c_str());
  std::printf("  public key   EC, %d bits\n", info->key_bits);
  std::printf("  signature    %s, %s\n", info->ecdsa_sha256 ? "ECDSA with SHA-256" : "another algorithm",
              info->self_signed ? "verifies with its own public key (self-signed)" : "DOES NOT VERIFY");
  std::printf("\nSDP line:\n  a=fingerprint:sha-256 %s\n\n", cert->fingerprint_text().c_str());

  std::FILE* f = std::fopen(path.c_str(), "w");
  if (!f) {
    std::printf("cannot write %s\n", path.c_str());
    return 1;
  }
  std::string pem = cert->pem();
  std::fwrite(pem.data(), 1, pem.size(), f);
  std::fclose(f);
  std::printf("wrote %s — compare:\n  openssl x509 -in %s -noout -fingerprint -sha256\n", path.c_str(), path.c_str());
  return 0;
}
