// credentials.h — the ICE username fragment and password (RFC 8445 §5.3), Step 14.
//
// Every peer invents a fresh pair for each session and writes it into its SDP
// (a=ice-ufrag / a=ice-pwd). The connectivity checks of Step 16 then use them
// exactly like Step 7's stun_server: USERNAME = "theirUfrag:ourUfrag", and the
// MESSAGE-INTEGRITY key is the password of whoever RECEIVES the request.
//
// They must be unpredictable: at least 24 random bits for the ufrag and 128
// for the password. Each character below carries 6 bits.

#pragma once

#include <string>

namespace wr::ice {

struct Credentials {
  std::string ufrag;  // 4 characters  = 24 bits
  std::string pwd;    // 24 characters = 144 bits
};

Credentials random_credentials();

}  // namespace wr::ice
