// Step C1.17 — HPACK (src/http2/hpack.h). The expected bytes, headers and
// tables are RFC 7541's own Appendix C, extracted from the RFC text by
// apps/gen_hpack_tables.py (tests/hpack_rfc7541_examples.inc) — nothing typed.

#include <cstdio>
#include <string>
#include <vector>

#include "core/bytes.h"
#include "http2/hpack.h"
#include "test.h"

using namespace wr;
using namespace wr::http2;
using hpack::Header;
using hpack::HeaderList;

namespace {

struct Rfc7541Example {
  const char* id;
  const char* title;
  const char* hex;
  std::vector<std::pair<const char*, const char*>> headers;
  std::vector<std::pair<const char*, const char*>> table;  // newest first
  uint32_t table_size;
};
#include "hpack_rfc7541_examples.inc"

const Rfc7541Example& example(const char* id) {
  for (const auto& e : kRfc7541Examples)
    if (std::string(e.id) == id) return e;
  return kRfc7541Examples[0];
}

std::string show(const HeaderList& h) {
  std::string s;
  for (const auto& x : h) s += x.name + ": " + x.value + "\n";
  return s;
}

// Decodes one example with `d`; checks the headers, the table after, its size.
bool decodes(hpack::Decoder& d, const Rfc7541Example& e) {
  Bytes block = from_hex(e.hex);
  HeaderList got;
  std::string error;
  if (!d.decode(block, got, &error)) {
    std::printf("      %s: %s\n", e.id, error.c_str());
    return false;
  }
  bool ok = got.size() == e.headers.size() && d.table().count() == e.table.size() && d.table().size() == e.table_size;
  for (size_t i = 0; ok && i < got.size(); i++) ok = got[i].name == e.headers[i].first && got[i].value == e.headers[i].second;
  for (size_t i = 0; ok && i < e.table.size(); i++)
    ok = d.table().at(i + 1).name == e.table[i].first && d.table().at(i + 1).value == e.table[i].second;
  if (!ok) std::printf("      %s %s: got\n%s      table %zu entries, %u bytes\n", e.id, e.title, show(got).c_str(), d.table().count(), unsigned(d.table().size()));
  return ok;
}

}  // namespace

TEST(hpack_integers_as_rfc7541_c1) {
  // C.1.1: 10 with a 5-bit prefix; C.1.2: 1337 with a 5-bit prefix; C.1.3: 42 with an 8-bit prefix.
  Bytes out;
  hpack::encode_integer(out, 10, 5, 0);
  CHECK_EQ(to_hex(out.data(), out.size()), "0a");
  out.clear();
  hpack::encode_integer(out, 1337, 5, 0);
  CHECK_EQ(to_hex(out.data(), out.size()), "1f9a0a");
  out.clear();
  hpack::encode_integer(out, 42, 8, 0);
  CHECK_EQ(to_hex(out.data(), out.size()), "2a");
  Bytes in = from_hex("1f9a0a");
  const uint8_t* p = in.data();
  uint64_t v = 0;
  CHECK(hpack::decode_integer(p, in.data() + in.size(), 5, v) && v == 1337 && p == in.data() + 3);
  // Cut short, and too big (more than 2^32 - 1).
  in = from_hex("1f9a");
  p = in.data();
  CHECK(!hpack::decode_integer(p, in.data() + in.size(), 5, v));
  in = from_hex("1fffffffffff0f");
  p = in.data();
  CHECK(!hpack::decode_integer(p, in.data() + in.size(), 5, v));
}

TEST(hpack_decodes_every_rfc7541_example) {
  // C.2: each on its own (a fresh decoder). C.3 .. C.6: three blocks in a row on ONE decoder —
  // the dynamic table carries over, as on a connection. C.5 and C.6 use a 256-byte table, so
  // entries are evicted.
  int done = 0;
  for (const char* id : {"C.2.1", "C.2.2", "C.2.3", "C.2.4"}) {
    hpack::Decoder d;
    CHECK(decodes(d, example(id)));
    done++;
  }
  for (const char* series : {"C.3", "C.4", "C.5", "C.6"}) {
    const bool small = series[2] == '5' || series[2] == '6';
    hpack::Decoder d(small ? 256 : 4096);
    for (int n = 1; n <= 3; n++) {
      const std::string id = std::string(series) + "." + std::to_string(n);
      CHECK(decodes(d, example(id.c_str())));
      done++;
    }
  }
  CHECK_EQ(done, 16);
  // C.2.3's value is sensitive: "never indexed" is kept, so a proxy would keep it out of tables too.
  hpack::Decoder d;
  HeaderList h;
  CHECK(d.decode(from_hex(example("C.2.3").hex), h) && h.size() == 1 && h[0].sensitive);
}

TEST(hpack_huffman_both_ways) {
  // From C.4.1: "www.example.com" Huffman-coded, 12 bytes instead of 15.
  Bytes out;
  hpack::huffman_encode(out, "www.example.com");
  CHECK_EQ(to_hex(out.data(), out.size()), "f1e3c2e5f23a6ba0ab90f4ff");
  CHECK_EQ(hpack::huffman_length("www.example.com"), size_t(12));
  std::string back;
  CHECK(hpack::huffman_decode(out.data(), out.size(), back) && back == "www.example.com");
  // Every byte value, there and back.
  std::string all;
  for (int c = 0; c < 256; c++) all.push_back(char(c));
  out.clear();
  hpack::huffman_encode(out, all);
  back.clear();
  CHECK(hpack::huffman_decode(out.data(), out.size(), back) && back == all);
  // Refused: padding of 8 or more bits (a whole byte of 1s), padding that is not all 1s, EOS.
  back.clear();
  Bytes bad = from_hex("f1e3c2e5f23a6ba0ab90f4ffff");
  CHECK(!hpack::huffman_decode(bad.data(), bad.size(), back));
  bad = from_hex("1e");  // '0' (00000) then 110: padding with a 0 bit
  back.clear();
  CHECK(!hpack::huffman_decode(bad.data(), bad.size(), back));
  bad = from_hex("fffffffc");  // EOS: 30 ones
  back.clear();
  CHECK(!hpack::huffman_decode(bad.data(), bad.size(), back));
}

TEST(hpack_encoder_is_small_and_decodable) {
  hpack::Encoder enc;
  Bytes out;
  // Exact static entries are one byte each: :method GET 82, :scheme https 87, :path / 84, :status 200 88.
  enc.encode({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":status", "200"}}, out);
  CHECK_EQ(to_hex(out.data(), out.size()), "82878488");
  // A name from the table, our value: literal without indexing (0000 + name index 2). Huffman only
  // when shorter: "PUT" takes 3 x 7 = 21 bits = 3 bytes, no gain, so it goes raw (H bit 0, length 3).
  out.clear();
  enc.encode({{":method", "PUT"}}, out);
  CHECK_EQ(to_hex(out.data(), out.size()), "0203505554");
  out.clear();
  enc.encode({{":path", "/streams/1/session_1/video/segment_1001.m4s"}}, out);
  CHECK_EQ(out[0], 0x04);          // :path (4), literal without indexing
  CHECK_EQ(out[1] & 0x80, 0x80);   // the value Huffman-coded: shorter here
  // Names are lowercased (HTTP/2), a name not in the table is written out, a secret is never indexed.
  out.clear();
  enc.encode({{"X-EXTINF-duration", "2.00000"}, {"authorization", "Bearer x", true}}, out);
  hpack::Decoder dec;
  HeaderList back;
  CHECK(dec.decode(out, back) && back.size() == 2);
  if (back.size() == 2) {
    CHECK_EQ(back[0].name, "x-extinf-duration");
    CHECK_EQ(back[0].value, "2.00000");
    CHECK(back[1].sensitive && back[1].name == "authorization");
  }
  CHECK_EQ(out[0], 0x00);   // literal without indexing, new name
  CHECK_EQ(dec.table().count(), size_t(0));  // nothing added: the encoder never asks for indexing

  // A typical Matter upload's request headers, there and back.
  const HeaderList put = {{":method", "PUT"},
                          {":scheme", "https"},
                          {":authority", "ingest.example.com"},
                          {":path", "/streams/1/session_1/video/segment_1001.m4s"},
                          {"content-type", "video/iso.segment"},
                          {"content-length", "729169"},
                          {"x-extinf-duration", "2.00000"}};
  out.clear();
  enc.encode(put, out);
  CHECK(dec.decode(out, back) && back == put);
  enc.huffman = false;
  Bytes plain;
  enc.encode(put, plain);
  CHECK(out.size() < plain.size());
  std::printf("      a Matter segment upload's headers: %zu bytes (%zu without Huffman)\n", out.size(), plain.size());
}

TEST(hpack_refuses_malformed_blocks) {
  auto refused = [](const char* hex, const char* expected, uint32_t limit = 4096) {
    hpack::Decoder d(limit);
    HeaderList h;
    std::string error;
    const bool ok = d.decode(from_hex(hex), h, &error);
    if (ok || error.find(expected) == std::string::npos) std::printf("      %s: %s\n", hex, ok ? "accepted" : error.c_str());
    return !ok && error.find(expected) != std::string::npos;
  };
  CHECK(refused("80", "in no table"));                  // index 0
  CHECK(refused("be", "in no table"));                  // 62: the dynamic table is empty
  CHECK(refused("7f00", "in no table"));                // literal, name index 63
  CHECK(refused("0003616263", "missing"));              // a new name "abc", and no value
  CHECK(refused("000a61", "longer than the header block"));
  CHECK(refused("3fe21f", "above the 4096"));           // table size update to 4097 (3fe11f is 4096: allowed)
  CHECK(refused("823f00", "after a header field"));     // size update after a field
  CHECK(refused("008161", "Huffman"));                  // a name in Huffman: 1 byte 0x61 is not valid code+padding
  // A size update at the start, down to 0, is fine — and empties the table.
  hpack::Decoder d;
  HeaderList h;
  CHECK(d.decode(from_hex(example("C.3.1").hex), h) && d.table().count() == 1);
  CHECK(d.decode(from_hex("20"), h) && d.table().count() == 0);
}
