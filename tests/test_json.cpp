// JSON reader tests.

#include <string>

#include "core/json.h"
#include "test.h"

using namespace wr;

TEST(json_parses_a_signaling_offer) {
  // Inside JSON, the SDP's line endings are the escapes \r \n (written \\r\\n in C++).
  auto v = json::parse("{\"type\":\"offer\",\"sdp\":\"v=0\\r\\no=- 1 2 IN IP4 127.0.0.1\\r\\n\"}");
  CHECK(v.has_value());
  CHECK(v->is_object());
  CHECK_EQ(v->str("type"), std::string("offer"));
  CHECK_EQ(v->str("sdp"), std::string("v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\n"));  // real CR LF now
  CHECK_EQ(v->str("missing", "fallback"), std::string("fallback"));
  CHECK(v->get("missing") == nullptr);
}

TEST(json_parses_a_candidate_message) {
  auto v = json::parse(
      " { \"type\" : \"candidate\", \"candidate\" : { \"candidate\":\"candidate:1 1 udp 2113937151 a.local 5 typ host\","
      " \"sdpMid\":\"0\", \"sdpMLineIndex\":0, \"usernameFragment\":null } } ");
  CHECK(v.has_value());
  const json::Value* c = v->get("candidate");
  CHECK(c != nullptr && c->is_object());
  CHECK_EQ(c->str("sdpMid"), std::string("0"));
  CHECK(c->get("sdpMLineIndex")->type == json::Value::Type::Number);
  CHECK(c->get("sdpMLineIndex")->number == 0);
  CHECK(c->get("usernameFragment")->is_null());

  auto end = json::parse("{\"type\":\"candidate\",\"candidate\":null}");
  CHECK(end.has_value());
  CHECK(end->get("candidate")->is_null());
}

TEST(json_values_of_every_type) {
  auto v = json::parse("[true, false, null, -12.5e1, \"x\", [], {}, [1,[2,[3]]]]");
  CHECK(v.has_value());
  CHECK_EQ(int(v->array.size()), 8);
  CHECK(v->array[0].boolean);
  CHECK(!v->array[1].boolean);
  CHECK(v->array[2].is_null());
  CHECK(v->array[3].number == -125.0);
  CHECK_EQ(v->array[4].string, std::string("x"));
  CHECK(v->array[7].array[1].array[1].array[0].number == 3);
}

TEST(json_string_escapes) {
  auto v = json::parse("\"a\\\"b\\\\c\\/d\\n\\t\\u0041\\u00e9\\u20ac\\ud83d\\ude00\"");
  CHECK(v.has_value());
  // \u0041 = A, \u00e9 = é (2 UTF-8 bytes), \u20ac = € (3 bytes), surrogate pair = 😀 (4 bytes)
  CHECK_EQ(v->string, std::string("a\"b\\c/d\n\tA\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80"));
}

TEST(json_rejects_malformed_input) {
  for (const char* bad : {"", "{", "{\"a\":}", "{\"a\" 1}", "{a:1}", "[1,]", "[1 2]", "\"open", "tru", "01x", "1.", "-",
                          "{\"a\":1} extra", "\"bad \\x escape\"", "\"\\ud83d alone\"", "\"\\u12\"", "nul", "\"tab\there\""})
    CHECK(!json::parse(bad).has_value());

  // Deep nesting must be refused, not crash the stack.
  CHECK(!json::parse(std::string(1000, '[') + std::string(1000, ']')).has_value());
  CHECK(json::parse(std::string(json::kMaxDepth, '[') + std::string(json::kMaxDepth, ']')).has_value());
}

TEST(json_quote_and_back) {
  std::string sdp = "v=0\r\na=x:\"quoted\" back\\slash\ttab\x01\r\n";
  std::string q = json::quote(sdp);
  CHECK_EQ(q, std::string("\"v=0\\r\\na=x:\\\"quoted\\\" back\\\\slash\\ttab\\u0001\\r\\n\""));
  auto back = json::parse(q);
  CHECK(back.has_value());
  CHECK_EQ(back->string, sdp);
}
