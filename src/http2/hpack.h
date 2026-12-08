// hpack.h — Step C1.17: HPACK, HTTP/2's header compression (RFC 7541).
//
// HTTP/1.1 repeats "user-agent: curl/8.7.1" as text in every request. HPACK
// sends headers as a HEADER BLOCK of binary representations, three ways smaller:
//
//   STATIC TABLE   61 common headers (Appendix A): ":method GET" is entry 2 -> one byte 82
//   DYNAMIC TABLE  headers both sides have seen, newest first, entries 62, 63, ...;
//                  an entry costs name + value + 32 bytes; old ones are dropped
//                  when the size limit (SETTINGS_HEADER_TABLE_SIZE) is reached
//   HUFFMAN        a fixed code for text (Appendix B): common letters in 5 bits,
//                  so "www.example.com" takes 12 bytes, not 15
//
// Every representation starts with a byte whose first bits say what it is:
//
//   1xxxxxxx  indexed: the whole header from a table (7-bit index)
//   01xxxxxx  literal, ADDED to the dynamic table (6-bit name index, 0 = name follows)
//   0000xxxx  literal, not added (4-bit name index)
//   0001xxxx  literal, NEVER added — not by any proxy either (for secrets)
//   001xxxxx  dynamic table size update (at the start of a block only)
//
// Numbers are PREFIX INTEGERS (§5.1): the low N bits of the first byte, and if
// they are all ones, 7 more bits per byte follow (high bit = "more"). 1337 with a
// 5-bit prefix: 1f (31, all ones) 9a (1306 % 128 + 128) 0a (1306 / 128).
// Strings: one bit "Huffman or not", a 7-bit-prefix length, the bytes.
//
// The dynamic table lives as long as the CONNECTION, on both sides: header
// blocks must be decoded in the order they were sent, and a decoder that
// misses one is out of step for good. Input is untrusted: anything malformed is
// a COMPRESSION_ERROR, a connection error.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::http2::hpack {

struct Header {
  std::string name, value;
  bool sensitive = false;  // encode as "never indexed" (0001), e.g. authorization
  bool operator==(const Header& o) const { return name == o.name && value == o.value; }
};
using HeaderList = std::vector<Header>;

struct StaticEntry {
  const char* name;
  const char* value;
};
struct HuffmanCode {
  uint32_t code;
  uint8_t bits;
};
extern const StaticEntry kStaticTable[62];   // [1] .. [61]; generated from RFC 7541 (hpack_tables.inc)
extern const HuffmanCode kHuffmanCodes[257]; // symbol 0 .. 255, 256 = EOS

// Prefix integers (§5.1). `flags`: the bits above the prefix in the first byte.
void encode_integer(Bytes& out, uint64_t value, int prefix_bits, uint8_t flags);
// Advances `p`. False for a truncated or overlong number (above 2^32 - 1).
bool decode_integer(const uint8_t*& p, const uint8_t* end, int prefix_bits, uint64_t& value);

// Huffman (§5.2, Appendix B). The encoding is padded with 1 bits (EOS's prefix)
// to a whole byte. Decoding refuses EOS inside the string, and padding that is
// longer than 7 bits or not all ones.
void huffman_encode(Bytes& out, const std::string& s);
size_t huffman_length(const std::string& s);  // in bytes, padding included
bool huffman_decode(const uint8_t* p, size_t n, std::string& out);

// The dynamic table: entries numbered 1 (newest) to count() here; in a header
// block they are 62, 63, ... after the static table.
class DynamicTable {
 public:
  explicit DynamicTable(uint32_t max_size) : max_(max_size) {}
  void add(const std::string& name, const std::string& value);  // evicts the oldest to make room
  void set_max_size(uint32_t max_size);                          // evicts down to it
  uint32_t max_size() const { return max_; }
  uint32_t size() const { return size_; }                        // sum of (name + value + 32)
  size_t count() const { return entries_.size(); }
  const Header& at(size_t i) const { return entries_[i - 1]; }   // 1 = newest

 private:
  void evict_to(uint32_t limit);
  std::deque<Header> entries_;
  uint32_t size_ = 0, max_;
};

class Decoder {
 public:
  // `max_table_size`: what we announced as SETTINGS_HEADER_TABLE_SIZE (default 4096);
  // the peer's encoder may use up to that.
  explicit Decoder(uint32_t max_table_size = 4096) : table_(max_table_size), limit_(max_table_size) {}

  // One whole header block (from HEADERS + CONTINUATION). False (and why) for
  // anything malformed: the caller ends the connection with COMPRESSION_ERROR.
  bool decode(const uint8_t* data, size_t size, HeaderList& out, std::string* error = nullptr);
  bool decode(const Bytes& block, HeaderList& out, std::string* error = nullptr) {
    return decode(block.data(), block.size(), out, error);
  }
  const DynamicTable& table() const { return table_; }

 private:
  bool lookup(uint64_t index, Header& out) const;
  DynamicTable table_;
  uint32_t limit_;
};

// Deliberately simple: a header that is exactly in the static table becomes one
// byte; everything else a literal WITHOUT indexing (never indexed when sensitive),
// with the static table's name index when there is one; strings Huffman-coded
// when that is shorter. No dynamic table on our side — nothing to keep in step,
// and the output is the same for the same headers. Names are lowercased (HTTP/2
// requires lowercase names, RFC 9113 §8.2.1).
class Encoder {
 public:
  void encode(const HeaderList& headers, Bytes& out) const;
  bool huffman = true;
};

}  // namespace wr::http2::hpack
