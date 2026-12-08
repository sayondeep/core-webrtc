// message.h — Step C1.18a: what makes an HTTP/2 request or response well formed
// (RFC 9113 §8.2, §8.3). The connection (connection.h) moves frames; this checks
// what the decoded header list SAYS. A malformed message is a STREAM error
// (PROTOCOL_ERROR): only that request fails, the connection lives on.
//
//   - field names are lowercase (HTTP/2 has no case: §8.2.1);
//   - PSEUDO-HEADERS (":method", ":path" ...) come first, once each, only the
//     ones defined for the kind of message (a request has no ":status");
//   - a request has :method, :scheme and a non-empty :path (CONNECT aside);
//     a response has :status;
//   - no connection-specific fields (connection, keep-alive, proxy-connection,
//     transfer-encoding, upgrade): HTTP/2 does that itself; "te" only "trailers";
//   - trailers carry no pseudo-headers;
//   - "content-length", when given, must equal the DATA that follows (the caller
//     counts: check_content_length()).

#pragma once

#include <cstdint>
#include <string>

#include "http2/hpack.h"

namespace wr::http2 {

struct RequestInfo {
  std::string method, scheme, authority, path;
  int64_t content_length = -1;  // -1: not given
};

// False (and why) for a request header list that breaks §8.2–8.3.
bool check_request(const hpack::HeaderList& headers, RequestInfo* info, std::string* why = nullptr);
// Trailers: a header block that ends a stream after its DATA.
bool check_trailers(const hpack::HeaderList& headers, std::string* why = nullptr);
// A response header list; `status` gets ":status" (e.g. 200).
bool check_response(const hpack::HeaderList& headers, int* status, int64_t* content_length, std::string* why = nullptr);

}  // namespace wr::http2
