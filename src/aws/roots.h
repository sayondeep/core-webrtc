// roots.h — the root certificate AWS endpoints chain to (Step R3b).
//
// TLS checks the server's certificate chain up to a root WE trust (see
// tls/session.h: there is no switch to skip it). A device has no operating
// system root store, so it carries the roots it needs. For the KVS signaling
// service (kinesisvideo.<region>.amazonaws.com, its WebSocket endpoint) and
// RainMaker's own AWS IoT endpoints, the chain ends at
//
//   kinesisvideo.us-east-1.amazonaws.com
//     <- Amazon RSA 2048 M04      (an intermediate; the server sends it)
//     <- Amazon Root CA 1         (this file; valid until 2038-01-17)
//
// The server also sends Amazon Root CA 1 cross-signed by Starfield's older
// root, for clients that only know Starfield; we stop at the one we trust.
//
// Checked 2026-12-09: SHA-256 fingerprint 8ECDE688...AE98196E, the same in
// esp-rainmaker's server_certs/rmaker_mqtt_server.crt and macOS's system roots.

#pragma once

#include "core/bytes.h"

namespace wr::aws {

// Amazon Root CA 1, DER (what tls::Config::trust_roots takes).
Bytes amazon_root_ca1();

}  // namespace wr::aws
