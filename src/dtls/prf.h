// dtls/prf.h — the TLS 1.2 pseudo-random function (RFC 5246 §5), by hand (Step 21).
//
// ONE SECRET IN, AS MANY KEY BYTES AS NEEDED OUT. TLS 1.2 uses this one
// function for every key it makes:
//
//   master secret (48) = PRF(pre-master,    "extended master secret", session hash)   RFC 7627
//   record keys        = PRF(master secret, "key expansion",          server_random + client_random)
//   Finished (12)      = PRF(master secret, "client finished",        hash of the handshake)
//   SRTP keys (60)     = PRF(master secret, "EXTRACTOR-dtls_srtp",    client_random + server_random)  RFC 5764
//
// The first three happen inside Mbed TLS during the handshake. The last one is
// ours (dtls/srtp_keys.h).
//
// HOW (P_SHA256, for every suite that ends in _SHA256 — ours does):
//
//   seed' = label + seed                    (the label's ASCII bytes, no terminating zero)
//   A(0)  = seed'
//   A(i)  = HMAC(secret, A(i-1))            a chain: each link is the HMAC of the one before
//
//   output = HMAC(secret, A(1) + seed')     32 bytes
//          + HMAC(secret, A(2) + seed')     32 bytes
//          + ...                            until there are enough; the rest of the last piece is cut off
//
// - The secret is the HMAC KEY: its length has nothing to do with the output
//   length. 48 bytes in, 60 out = two 32-byte pieces, 4 bytes cut off.
// - Without the A(i) chain every piece would be the same 32 bytes; the chain
//   makes each one different.
// - Deterministic: both ends put in the same secret, label and seed, and get
//   the same bytes without sending them. One different bit anywhere in the
//   input changes every output byte.
//
// TLS 1.0/1.1 had a different PRF (MD5 and SHA-1 mixed); DTLS 1.0 used it.
// DTLS 1.2, the only version we speak, always uses this one with our suite.

#pragma once

#include <cstddef>
#include <cstdint>

namespace wr::dtls {

// Fills out[0 .. out_len) with PRF(secret, label, seed). label is plain ASCII,
// e.g. "EXTRACTOR-dtls_srtp". False only if the crypto library is not available.
bool tls12_prf_sha256(const uint8_t* secret, size_t secret_len, const char* label, const uint8_t* seed,
                      size_t seed_len, uint8_t* out, size_t out_len);

}  // namespace wr::dtls
