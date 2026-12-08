// tls_test_ca.h — Step C1.19b: the small test CA of test_tls_keys.cpp, for other tests.
// The certificate set (tests/tls_test_certs.inc) stays in one test file.

#pragma once

#include <string>

#include "core/bytes.h"
#include "tls/session.h"

namespace wr::test_ca {

// A certificate for the key in `csr_der`, signed by the test intermediate (what a CA, or
// push_av_server's /certs/{name}/sign, does). Empty if the CSR is unreadable.
Bytes issue(const Bytes& csr_der, const char* subject = "O=wr test,CN=camera-psa");
// The intermediate that signed it (the chain a client sends after its certificate).
Bytes intermediate();
// A TLS handshake in memory with `identity` against a server requiring client certificates;
// true if both sides connected. `why`: the client's failure, if any.
bool handshake(const tls::Identity& identity, std::string* why = nullptr);
// The test root, and the test server's certificate and key ("ingest.test", "localhost", 127.0.0.1).
Bytes root();
tls::Identity server_identity();

}  // namespace wr::test_ca
