// Base64 and WebSocket tests, using the examples from RFC 4648 and RFC 6455.

#include <string>

#include "core/base64.h"
#include "core/bytes.h"
#include "test.h"
#include "ws/websocket.h"

using namespace wr;
using Status = ws::FrameParser::Status;

static std::string b64(const std::string& s) {
  return base64_encode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

static std::string hex_to_str(const std::string& hex) {
  Bytes b = from_hex(hex);
  return std::string(b.begin(), b.end());
}

static void feed(ws::FrameParser& p, const std::string& s) {
  p.feed(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

// ---- Base64: RFC 4648 §10 ------------------------------------------------------

TEST(base64_rfc4648_vectors) {
  CHECK_EQ(b64(""), std::string(""));
  CHECK_EQ(b64("f"), std::string("Zg=="));
  CHECK_EQ(b64("fo"), std::string("Zm8="));
  CHECK_EQ(b64("foo"), std::string("Zm9v"));
  CHECK_EQ(b64("foob"), std::string("Zm9vYg=="));
  CHECK_EQ(b64("fooba"), std::string("Zm9vYmE="));
  CHECK_EQ(b64("foobar"), std::string("Zm9vYmFy"));
}

TEST(base64_decode_roundtrip_and_rejects_garbage) {
  auto d = base64_decode("Zm9vYmE=");
  CHECK(d.has_value());
  CHECK_EQ(std::string(d->begin(), d->end()), std::string("fooba"));
  CHECK(!base64_decode("Zm9").has_value());       // length not a multiple of 4
  CHECK(!base64_decode("Zm9*").has_value());      // illegal character
  CHECK(!base64_decode("Zg==Zm9v").has_value());  // padding in the middle
  CHECK(!base64_decode("=m9v").has_value());      // padding at the start of a group
}

// ---- Handshake: RFC 6455 §1.3 ----------------------------------------------------

TEST(ws_accept_key_rfc6455_example) {
  CHECK_EQ(ws::accept_key("dGhlIHNhbXBsZSBub25jZQ=="), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
}

static http::Request upgrade_request() {
  http::Request r;
  r.method = "GET";
  r.target = "/ws";
  r.version = "HTTP/1.1";
  r.headers = {{"Host", "x"},
               {"Upgrade", "websocket"},
               {"Connection", "keep-alive, Upgrade"},  // what Firefox really sends
               {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="},
               {"Sec-WebSocket-Version", "13"}};
  return r;
}

TEST(ws_handshake_response) {
  http::Response resp = ws::handshake_response(upgrade_request());
  CHECK_EQ(resp.status, 101);
  CHECK_EQ(resp.serialize(), std::string("HTTP/1.1 101 Switching Protocols\r\n"
                                         "Upgrade: websocket\r\n"
                                         "Connection: Upgrade\r\n"
                                         "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                                         "\r\n"));
}

TEST(ws_handshake_rejects_bad_upgrades) {
  auto r = upgrade_request();
  r.headers[4].second = "8";  // old protocol version
  CHECK(!ws::is_upgrade(r));

  r = upgrade_request();
  r.headers[3].second = "c2hvcnQ=";  // key is not 16 bytes
  CHECK(!ws::is_upgrade(r));

  r = upgrade_request();
  r.headers[2].second = "keep-alive";  // no "Upgrade" token in Connection
  CHECK(!ws::is_upgrade(r));
  CHECK_EQ(ws::handshake_response(r).status, 400);
}

// ---- Frames: the examples of RFC 6455 §5.7 -----------------------------------------

TEST(ws_encode_unmasked_text_hello) {
  CHECK_EQ(to_hex(reinterpret_cast<const uint8_t*>(ws::encode_frame(ws::Opcode::Text, "Hello").data()), 7),
           std::string("810548656c6c6f"));
}

TEST(ws_parse_masked_text_hello) {
  ws::FrameParser p;  // server side: requires masking
  feed(p, hex_to_str("818537fa213d7f9f4d5158"));
  ws::Frame f;
  CHECK(p.next(f) == Status::Frame);
  CHECK(f.fin);
  CHECK(f.opcode == ws::Opcode::Text);
  CHECK(f.masked);
  CHECK_EQ(f.payload, std::string("Hello"));
  CHECK(p.next(f) == Status::NeedMore);
}

TEST(ws_encode_masked_matches_rfc_example) {
  const uint8_t key[4] = {0x37, 0xfa, 0x21, 0x3d};
  std::string f = ws::encode_frame(ws::Opcode::Text, "Hello", true, key);
  CHECK_EQ(to_hex(reinterpret_cast<const uint8_t*>(f.data()), f.size()), std::string("818537fa213d7f9f4d5158"));
}

TEST(ws_fragmented_message_frames) {
  // "Hel" (FIN=0, text) + "lo" (FIN=1, continuation) — unmasked, as a client parser sees it.
  ws::FrameParser p(false);
  feed(p, hex_to_str("010348656c" "80026c6f"));
  ws::Frame a, b;
  CHECK(p.next(a) == Status::Frame);
  CHECK(!a.fin);
  CHECK(a.opcode == ws::Opcode::Text);
  CHECK_EQ(a.payload, std::string("Hel"));
  CHECK(p.next(b) == Status::Frame);
  CHECK(b.fin);
  CHECK(b.opcode == ws::Opcode::Continuation);
  CHECK_EQ(b.payload, std::string("lo"));
}

TEST(ws_length_encodings_7_16_64_bit) {
  // 125 bytes: 7-bit length. 126..65535: 0x7E + 16 bits. Larger: 0x7F + 64 bits.
  std::string f125 = ws::encode_frame(ws::Opcode::Binary, std::string(125, 'a'));
  CHECK_EQ(f125.size(), size_t(2 + 125));
  CHECK_EQ(int(uint8_t(f125[1])), 125);

  std::string f256 = ws::encode_frame(ws::Opcode::Binary, std::string(256, 'a'));
  CHECK_EQ(to_hex(reinterpret_cast<const uint8_t*>(f256.data()), 4), std::string("827e0100"));  // RFC example

  std::string f64k = ws::encode_frame(ws::Opcode::Binary, std::string(65536, 'a'));
  CHECK_EQ(to_hex(reinterpret_cast<const uint8_t*>(f64k.data()), 10), std::string("827f0000000000010000"));  // RFC example

  // And each one parses back.
  for (const std::string* f : {&f125, &f256, &f64k}) {
    ws::FrameParser p(false);
    feed(p, *f);
    ws::Frame out;
    CHECK(p.next(out) == Status::Frame);
    CHECK_EQ(out.payload.size(), f->size() - (f == &f125 ? 2 : f == &f256 ? 4 : 10));
  }
}

TEST(ws_frame_arriving_one_byte_at_a_time_then_two_in_one_chunk) {
  const uint8_t key[4] = {1, 2, 3, 4};
  std::string one = ws::encode_frame(ws::Opcode::Text, "first", true, key);
  std::string two = ws::encode_frame(ws::Opcode::Text, "second", true, key);

  ws::FrameParser p;
  ws::Frame f;
  for (size_t i = 0; i + 1 < one.size(); i++) {
    feed(p, one.substr(i, 1));
    CHECK(p.next(f) == Status::NeedMore);
  }
  feed(p, one.substr(one.size() - 1) + two + two);  // end of #1 plus two whole frames
  CHECK(p.next(f) == Status::Frame);
  CHECK_EQ(f.payload, std::string("first"));
  CHECK(p.next(f) == Status::Frame);
  CHECK_EQ(f.payload, std::string("second"));
  CHECK(p.next(f) == Status::Frame);
  CHECK(p.next(f) == Status::NeedMore);
}

TEST(ws_server_rejects_protocol_violations) {
  ws::Frame f;
  {  // unmasked frame from a "client"
    ws::FrameParser p;
    feed(p, hex_to_str("810548656c6c6f"));
    CHECK(p.next(f) == Status::Error);
    CHECK_EQ(int(p.error_code()), int(ws::kCloseProtocolError));
  }
  {  // reserved bit set
    ws::FrameParser p;
    feed(p, hex_to_str("c18537fa213d7f9f4d5158"));
    CHECK(p.next(f) == Status::Error);
  }
  {  // unknown opcode 0x3
    ws::FrameParser p;
    feed(p, hex_to_str("838037fa213d"));
    CHECK(p.next(f) == Status::Error);
  }
  {  // fragmented ping (control frames must have FIN=1)
    ws::FrameParser p;
    feed(p, hex_to_str("098037fa213d"));
    CHECK(p.next(f) == Status::Error);
  }
  {  // claims 4 GB: rejected from the header alone, before any payload arrives
    ws::FrameParser p;
    feed(p, hex_to_str("82ff0000000100000000"));
    CHECK(p.next(f) == Status::Error);
    CHECK_EQ(int(p.error_code()), int(ws::kCloseTooBig));
  }
}

TEST(ws_close_payload) {
  std::string p = ws::close_payload(1000, "bye");
  CHECK_EQ(to_hex(reinterpret_cast<const uint8_t*>(p.data()), p.size()), std::string("03e8627965"));
}
