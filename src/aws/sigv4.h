// sigv4.h — AWS Signature Version 4: how a request proves who sent it (Step R2).
//
// Every call to the KVS signaling service (R3: HTTPS, R4: the WebSocket) must
// carry a signature made with the camera's temporary AWS credentials (R1).
// AWS never sees the secret key: it recomputes the same signature from the
// same request and compares. If one byte of what was signed differs (a header,
// a query parameter, the body, the clock) the signatures differ: 403.
//
// The recipe has four stages; each one is a function here, so the tests can
// compare every stage with Amazon's own test suite:
//
//   1. canonical request   the request rewritten in one exact form: method,
//                          path, sorted and encoded query, lowercased sorted
//                          headers, the list of signed headers, SHA-256 of the body
//   2. string to sign      "AWS4-HMAC-SHA256", the time, the scope
//                          (date/region/service/aws4_request), SHA-256 of stage 1
//   3. signing key         four HMAC-SHA256s: the secret key, then the date,
//                          the region, the service, "aws4_request" — a key good
//                          for one day, one region, one service only
//   4. signature           HMAC-SHA256(signing key, string to sign), in hex
//
// The signature travels in one of two forms; KVS needs both:
//
//   header form   "Authorization: AWS4-HMAC-SHA256 Credential=..., SignedHeaders=...,
//                 Signature=..." plus X-Amz-Date (+ X-Amz-Security-Token).
//                 For the HTTPS calls (R3).
//   query form    a PRESIGNED URL: the same facts as query parameters X-Amz-*,
//                 the signature last. For the WebSocket (R4): the URL alone
//                 opens the connection, valid until X-Amz-Expires runs out.
//
// Temporary credentials (ours, from RainMaker) come with a session token. It is
// signed too: as the header x-amz-security-token, or the query parameter
// X-Amz-Security-Token.
//
// Not done here: path normalisation ("/a/../b") and S3's rules (single-encoded
// paths, UNSIGNED-PAYLOAD). KVS paths are plain ("/", "/describeSignalingChannel").
//
// Reference: AWS "Signature Version 4 signing process" (IAM user guide), and
// the AWS SigV4 test suite (awslabs/aws-c-auth tests/aws-signing-test-suite/v4).

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "crypto/sha256.h"

namespace wr::aws {

// From RainMaker (R1): access key id (20 characters), secret access key (40),
// session token (~1 kB). Never logged.
struct Credentials {
  std::string access_key_id;
  std::string secret_access_key;
  std::string session_token;  // empty for permanent credentials
};

// Which service the signature is for: a signing key works for this pair only.
struct Scope {
  std::string region;   // "us-east-1"
  std::string service;  // "kinesisvideo"
};

// One name/value pair, kept in the order it was added (the order on the wire).
using Field = std::pair<std::string, std::string>;

struct Request {
  std::string method;          // "GET", "POST"
  std::string path;            // as on the wire: "/", "/describeSignalingChannel"
  std::vector<Field> query;    // NOT encoded: names and values as they mean
  std::vector<Field> headers;  // as sent; must include Host
  std::string body;
};

// "20150830T123600Z" from seconds since 1970 (UTC). The date (first 8
// characters) is part of the scope.
std::string amz_date(int64_t unix_seconds);

// RFC 3986 percent-encoding as SigV4 wants it: every byte except A-Z a-z 0-9
// - _ . ~ becomes %XX (upper-case hex). With keep_slash, '/' stays (paths).
std::string uri_encode(const std::string& s, bool keep_slash = false);

// "a=1&b=2": the encoded query, sorted by encoded name, then value. Both the
// canonical request and the URL use this string (one encoding, no surprises).
std::string canonical_query(const std::vector<Field>& query);

// Stage 1. Also returns the signed headers ("host;x-amz-date") through
// signed_headers: every header in the request is signed.
std::string canonical_request(const Request& r, std::string* signed_headers);

// Stage 2. credential_scope = "20150830/us-east-1/service/aws4_request".
std::string string_to_sign(const std::string& amz_date, const std::string& credential_scope,
                           const std::string& canonical_request);

// Stage 3. date = "20150830". False only without the crypto library.
bool signing_key(const std::string& secret_access_key, const std::string& date, const Scope& scope,
                 Sha256::Digest& out);

// Stage 4: hex HMAC-SHA256(key, string_to_sign); empty on failure.
std::string signature(const Sha256::Digest& signing_key, const std::string& string_to_sign);

// The whole recipe, header form: adds X-Amz-Date, X-Amz-Security-Token (when
// there is a token) and Authorization to r.headers. False on failure.
bool sign_headers(Request& r, const Credentials& c, const Scope& scope, const std::string& amz_date);

// The whole recipe, query form: adds the X-Amz-* parameters and, last,
// X-Amz-Signature to r.query. The URL is then path + "?" + canonical_query(r.query)
// (the signature's position in it does not matter). The headers in r are
// signed, as in sign_headers; for a URL that is normally Host alone.
bool presign(Request& r, const Credentials& c, const Scope& scope, const std::string& amz_date,
             int expires_seconds);

}  // namespace wr::aws
