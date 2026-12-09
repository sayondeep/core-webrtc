// AWS Signature Version 4 (Step R2) against Amazon's own test suite.
//
// Every expected string here is copied from the AWS SigV4 test suite
// (awslabs/aws-c-auth, tests/aws-signing-test-suite/v4/<case>/) or from the
// IAM documentation's signing-key example. A pass means AWS would compute the
// same signature for the same request — the only way a 403 can be avoided.
//
// The suite's fixed context: credentials AKIDEXAMPLE /
// wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY, region us-east-1, service
// "service", time 2015-08-30T12:36:00Z, presigned URLs valid for 3600 s.

#include <string>

#include "aws/sigv4.h"
#include "core/bytes.h"
#include "test.h"

using namespace wr;
using namespace wr::aws;

namespace {

const Scope kScope{"us-east-1", "service"};
const char* kDate = "20150830T123600Z";
const char* kToken = "6e86291e8372ff2a2260956d9b8aae1d763fbf315fa00fa31553b73ebf194267";

Credentials suite_credentials(bool with_token = false) {
  return {"AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", with_token ? kToken : ""};
}

// The suite's requests all go to this host, GET /, no body.
Request suite_get(std::vector<Field> query = {}) {
  Request r;
  r.method = "GET";
  r.path = "/";
  r.query = std::move(query);
  r.headers = {{"Host", "example.amazonaws.com"}};
  return r;
}

std::string header(const Request& r, const std::string& name) {
  for (const auto& h : r.headers) {
    if (h.first == name) return h.second;
  }
  return "(missing)";
}

std::string query_value(const Request& r, const std::string& name) {
  for (const auto& q : r.query) {
    if (q.first == name) return q.second;
  }
  return "(missing)";
}

// The whole header form, as the suite's header-signature.txt has it.
std::string header_signature(Request r, bool with_token = false) {
  if (!sign_headers(r, suite_credentials(with_token), kScope, kDate)) return "failed";
  const std::string auth = header(r, "Authorization");
  const size_t at = auth.find("Signature=");
  return at == std::string::npos ? auth : auth.substr(at + 10);
}

// The whole query form, as the suite's query-signature.txt has it.
std::string query_signature(Request r, bool with_token = false) {
  if (!presign(r, suite_credentials(with_token), kScope, kDate, 3600)) return "failed";
  return query_value(r, "X-Amz-Signature");
}

}  // namespace

// ---- the small parts -------------------------------------------------------

TEST(sigv4_amz_date) {
  CHECK_EQ(amz_date(1440938160), std::string("20150830T123600Z"));  // the suite's time
  CHECK_EQ(amz_date(0), std::string("19700101T000000Z"));
  CHECK_EQ(amz_date(951868800), std::string("20000301T000000Z"));    // after 2000's leap day
  CHECK_EQ(amz_date(1709251199), std::string("20240229T235959Z"));   // a leap day itself
  CHECK_EQ(amz_date(1798761599), std::string("20261231T235959Z"));
}

TEST(sigv4_uri_encode) {
  CHECK_EQ(uri_encode("AZaz09-_.~"), std::string("AZaz09-_.~"));  // unreserved: as they are
  CHECK_EQ(uri_encode("a b/c=d&e+f"), std::string("a%20b%2Fc%3Dd%26e%2Bf"));
  CHECK_EQ(uri_encode("/a b/", true), std::string("/a%20b/"));     // a path keeps its '/'
  CHECK_EQ(uri_encode("\xE1\x88\xB4"), std::string("%E1%88%B4"));  // UTF-8, byte by byte, upper-case hex
}

// IAM documentation, "Examples of how to derive a signing key for Signature Version 4".
TEST(sigv4_signing_key_aws_documentation) {
  Sha256::Digest key{};
  CHECK(signing_key("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20120215", {"us-east-1", "iam"}, key));
  CHECK_EQ(to_hex(key.data(), key.size()),
           std::string("f4780e2d9f65fa895f9c67b32ce1baf0b0d8a43505a000a1a9e090d414db404d"));
}

// ---- get-vanilla: every stage ------------------------------------------------

TEST(sigv4_suite_get_vanilla_header_stages) {
  Request r = suite_get();
  r.headers.emplace_back("X-Amz-Date", kDate);  // what sign_headers adds first

  std::string names;
  const std::string canonical = canonical_request(r, &names);
  CHECK_EQ(canonical, std::string("GET\n"
                                  "/\n"
                                  "\n"
                                  "host:example.amazonaws.com\n"
                                  "x-amz-date:20150830T123600Z\n"
                                  "\n"
                                  "host;x-amz-date\n"
                                  "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  CHECK_EQ(names, std::string("host;x-amz-date"));

  const std::string to_sign = string_to_sign(kDate, "20150830/us-east-1/service/aws4_request", canonical);
  CHECK_EQ(to_sign, std::string("AWS4-HMAC-SHA256\n"
                                "20150830T123600Z\n"
                                "20150830/us-east-1/service/aws4_request\n"
                                "bb579772317eb040ac9ed261061d46c1f17a8133879d6129b6e1c25292927e63"));

  Sha256::Digest key{};
  CHECK(signing_key(suite_credentials().secret_access_key, "20150830", kScope, key));
  CHECK_EQ(signature(key, to_sign),
           std::string("5fa00fa31553b73ebf1942676e86291e8372ff2a2260956d9b8aae1d763fbf31"));
}

TEST(sigv4_suite_get_vanilla_header_form) {
  Request r = suite_get();
  CHECK(sign_headers(r, suite_credentials(), kScope, kDate));
  CHECK_EQ(header(r, "X-Amz-Date"), std::string(kDate));
  CHECK_EQ(header(r, "Authorization"),
           std::string("AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
                       "SignedHeaders=host;x-amz-date, "
                       "Signature=5fa00fa31553b73ebf1942676e86291e8372ff2a2260956d9b8aae1d763fbf31"));
}

TEST(sigv4_suite_get_vanilla_query_form) {
  Request r = suite_get();
  CHECK(presign(r, suite_credentials(), kScope, kDate, 3600));
  // The canonical request of a presigned URL: the X-Amz-* parameters (all but
  // the signature) are in the query, only Host is a header.
  Request unsigned_url = r;
  unsigned_url.query.pop_back();  // X-Amz-Signature
  CHECK_EQ(canonical_request(unsigned_url, nullptr),
           std::string("GET\n"
                       "/\n"
                       "X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=AKIDEXAMPLE%2F20150830%2Fus-east-1%2F"
                       "service%2Faws4_request&X-Amz-Date=20150830T123600Z&X-Amz-Expires=3600&"
                       "X-Amz-SignedHeaders=host\n"
                       "host:example.amazonaws.com\n"
                       "\n"
                       "host\n"
                       "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  CHECK_EQ(query_value(r, "X-Amz-Signature"),
           std::string("e93c787ed7f371d5c6b165c1b38ede9550f4dce4144713e844b25b7192d3865d"));
}

// ---- temporary credentials: the session token is signed --------------------

TEST(sigv4_suite_get_vanilla_with_session_token) {
  Request r = suite_get();
  CHECK(sign_headers(r, suite_credentials(true), kScope, kDate));
  CHECK_EQ(header(r, "X-Amz-Security-Token"), std::string(kToken));
  CHECK_EQ(header(r, "Authorization"),
           std::string("AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
                       "SignedHeaders=host;x-amz-date;x-amz-security-token, "
                       "Signature=07ec1639c89043aa0e3e2de82b96708f198cceab042d4a97044c66dd9f74e7f8"));

  CHECK_EQ(query_signature(suite_get(), true),
           std::string("7ff2b50b376cb4d151970630573d6291dc128cc5c2a12ffb237f73cc53f67b6c"));
}

// ---- the query: sorted by encoded name, then value ---------------------------

// GET /?Param2=value2&Param1=value1
TEST(sigv4_suite_get_vanilla_query_order_key_case) {
  const std::vector<Field> query = {{"Param2", "value2"}, {"Param1", "value1"}};
  CHECK_EQ(canonical_query(query), std::string("Param1=value1&Param2=value2"));
  CHECK_EQ(header_signature(suite_get(query)),
           std::string("b97d918cfa904a5beff61c982a1b6f458b799221646efd99d3219ec94cdf2500"));
  CHECK_EQ(query_signature(suite_get(query)),
           std::string("86012e2c9ad4d77369f5d81c11f75158aae4f895a085212cc6d3f923d300bed5"));
}

// GET /?Param-3=Value3&Param=Value2&%E1%88%B4=Value1: "Param" sorts before
// "Param-3" (a name, then its value — not the whole "name=value" string, where
// '-' < '=' would put Param-3 first), and the encoded "%E1..." before both.
TEST(sigv4_suite_get_vanilla_query_order_encoded) {
  const std::vector<Field> query = {{"Param-3", "Value3"}, {"Param", "Value2"}, {"\xE1\x88\xB4", "Value1"}};
  CHECK_EQ(canonical_query(query), std::string("%E1%88%B4=Value1&Param=Value2&Param-3=Value3"));
  CHECK_EQ(header_signature(suite_get(query)),
           std::string("371d3713e185cc334048618a97f809c9ffe339c62934c032af5a0e595648fcac"));
  CHECK_EQ(query_signature(suite_get(query)),
           std::string("c5f1848ceec943ac2ca68ee720460c23aaae30a2300586597ada94c4a65e4787"));
}
