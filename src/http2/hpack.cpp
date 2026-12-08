// hpack.cpp — Step C1.17: HPACK (RFC 7541). See hpack.h.

#include "http2/hpack.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace wr::http2::hpack {

#include "http2/hpack_tables.inc"

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// Huffman decoding without a big table. The code is CANONICAL: sorted by
// (length, symbol), each code is the previous one + 1, shifted left when the
// length grows. So the codes of length L are the consecutive numbers
// first[L] .. first[L] + count[L] - 1: read bit by bit, and after each bit ask
// "is the value so far a code of this length?" — one comparison per bit.
struct Canonical {
  std::array<uint32_t, 31> first{}, count{}, offset{};
  std::array<uint16_t, 257> symbols{};  // sorted by (length, symbol)
  Canonical() {
    for (int s = 0; s < 257; s++) count[kHuffmanCodes[s].bits]++;
    uint32_t pos = 0;
    for (int len = 1; len <= 30; len++) {
      offset[len] = pos;
      pos += count[len];
    }
    std::array<uint32_t, 31> fill = offset;
    for (int len = 1; len <= 30; len++)
      for (int s = 0; s < 257; s++)
        if (kHuffmanCodes[s].bits == len) symbols[fill[len]++] = uint16_t(s);
    for (int len = 1; len <= 30; len++)
      first[len] = count[len] ? kHuffmanCodes[symbols[offset[len]]].code : 0xffffffff;
  }
};

const Canonical& canonical() {
  static const Canonical c;
  return c;
}

void encode_string(Bytes& out, const std::string& s, bool huffman) {
  if (huffman) {
    const size_t n = huffman_length(s);
    if (n < s.size()) {
      encode_integer(out, n, 7, 0x80);
      huffman_encode(out, s);
      return;
    }
  }
  encode_integer(out, s.size(), 7, 0x00);
  out.insert(out.end(), s.begin(), s.end());
}

bool decode_string(const uint8_t*& p, const uint8_t* end, std::string& out, std::string* error) {
  if (p >= end) return fail(error, "a string is missing");
  const bool huffman = (*p & 0x80) != 0;
  uint64_t length;
  if (!decode_integer(p, end, 7, length)) return fail(error, "a string length is cut short or too big");
  if (length > uint64_t(end - p)) return fail(error, "a string is longer than the header block");
  out.clear();
  if (huffman) {
    if (!huffman_decode(p, size_t(length), out)) return fail(error, "bad Huffman code (EOS, or wrong padding)");
  } else {
    out.assign(p, p + length);
  }
  p += length;
  return true;
}

}  // namespace

void encode_integer(Bytes& out, uint64_t value, int prefix_bits, uint8_t flags) {
  const uint64_t max = (1u << prefix_bits) - 1;
  if (value < max) {
    out.push_back(uint8_t(flags | value));
    return;
  }
  out.push_back(uint8_t(flags | max));
  value -= max;
  while (value >= 128) {
    out.push_back(uint8_t(value % 128 + 128));
    value /= 128;
  }
  out.push_back(uint8_t(value));
}

bool decode_integer(const uint8_t*& p, const uint8_t* end, int prefix_bits, uint64_t& value) {
  if (p >= end) return false;
  const uint64_t max = (1u << prefix_bits) - 1;
  value = *p++ & max;
  if (value < max) return true;
  for (int shift = 0; shift <= 28; shift += 7) {  // at most 5 more bytes: enough for 2^32 - 1
    if (p >= end) return false;
    const uint8_t b = *p++;
    value += uint64_t(b & 0x7f) << shift;
    if (!(b & 0x80)) return value <= 0xffffffff;
  }
  return false;
}

void huffman_encode(Bytes& out, const std::string& s) {
  uint64_t acc = 0;
  int bits = 0;
  for (unsigned char c : s) {
    acc = acc << kHuffmanCodes[c].bits | kHuffmanCodes[c].code;
    bits += kHuffmanCodes[c].bits;
    while (bits >= 8) {
      bits -= 8;
      out.push_back(uint8_t(acc >> bits));
    }
  }
  if (bits > 0) out.push_back(uint8_t(acc << (8 - bits) | (0xff >> bits)));  // pad with 1 bits (EOS's prefix)
}

size_t huffman_length(const std::string& s) {
  size_t bits = 0;
  for (unsigned char c : s) bits += kHuffmanCodes[c].bits;
  return (bits + 7) / 8;
}

bool huffman_decode(const uint8_t* p, size_t n, std::string& out) {
  const Canonical& c = canonical();
  uint32_t code = 0;
  int len = 0;
  for (size_t i = 0; i < n; i++) {
    for (int b = 7; b >= 0; b--) {
      code = code << 1 | ((p[i] >> b) & 1);
      len++;
      if (len > 30) return false;  // no code is longer
      if (c.count[len] && code >= c.first[len] && code - c.first[len] < c.count[len]) {
        const uint16_t sym = c.symbols[c.offset[len] + (code - c.first[len])];
        if (sym == 256) return false;  // EOS inside a string is an error (§5.2)
        out.push_back(char(sym));
        code = 0;
        len = 0;
      }
    }
  }
  // What is left must be padding: at most 7 bits, all ones (the start of EOS).
  return len <= 7 && code == (1u << len) - 1;
}

void DynamicTable::evict_to(uint32_t limit) {
  while (size_ > limit && !entries_.empty()) {
    size_ -= uint32_t(entries_.back().name.size() + entries_.back().value.size() + 32);
    entries_.pop_back();
  }
}

void DynamicTable::add(const std::string& name, const std::string& value) {
  const uint64_t need = name.size() + value.size() + 32;
  if (need > max_) {  // §4.4: an entry bigger than the table empties it, and is not added
    evict_to(0);
    return;
  }
  evict_to(uint32_t(max_ - need));
  entries_.push_front({name, value});
  size_ += uint32_t(need);
}

void DynamicTable::set_max_size(uint32_t max_size) {
  max_ = max_size;
  evict_to(max_);
}

bool Decoder::lookup(uint64_t index, Header& out) const {
  if (index == 0) return false;
  if (index <= 61) {
    out.name = kStaticTable[index].name;
    out.value = kStaticTable[index].value;
    return true;
  }
  if (index - 61 > table_.count()) return false;
  out = table_.at(size_t(index - 61));
  out.sensitive = false;
  return true;
}

bool Decoder::decode(const uint8_t* data, size_t size, HeaderList& out, std::string* error) {
  out.clear();
  const uint8_t* p = data;
  const uint8_t* end = data + size;
  bool fields_seen = false;
  while (p < end) {
    const uint8_t b = *p;
    if (b & 0x80) {  // 1xxxxxxx: indexed
      uint64_t index;
      Header h;
      if (!decode_integer(p, end, 7, index)) return fail(error, "an index is cut short or too big");
      if (!lookup(index, h)) return fail(error, "index " + std::to_string(index) + " is in no table");
      out.push_back(h);
      fields_seen = true;
    } else if ((b & 0xe0) == 0x20) {  // 001xxxxx: dynamic table size update
      if (fields_seen) return fail(error, "a table size update after a header field (§4.2)");
      uint64_t max;
      if (!decode_integer(p, end, 5, max)) return fail(error, "a table size is cut short or too big");
      if (max > limit_) return fail(error, "a table size of " + std::to_string(max) + ", above the " + std::to_string(limit_) + " we allow");
      table_.set_max_size(uint32_t(max));
    } else {  // a literal: 01xxxxxx (indexed), 0000xxxx (not), 0001xxxx (never)
      const bool add = (b & 0xc0) == 0x40;
      const bool never = (b & 0xf0) == 0x10;
      uint64_t index;
      if (!decode_integer(p, end, add ? 6 : 4, index)) return fail(error, "a name index is cut short or too big");
      Header h;
      if (index == 0) {
        if (!decode_string(p, end, h.name, error)) return false;
      } else if (!lookup(index, h)) {
        return fail(error, "name index " + std::to_string(index) + " is in no table");
      }
      if (!decode_string(p, end, h.value, error)) return false;
      h.sensitive = never;
      if (add) table_.add(h.name, h.value);
      out.push_back(h);
      fields_seen = true;
    }
  }
  return true;
}

void Encoder::encode(const HeaderList& headers, Bytes& out) const {
  for (const Header& in : headers) {
    std::string name = in.name;
    for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    int whole = 0, name_only = 0;
    for (int i = 1; i <= 61; i++) {
      if (name != kStaticTable[i].name) continue;
      if (!name_only) name_only = i;
      if (in.value == kStaticTable[i].value && !in.sensitive) {
        whole = i;
        break;
      }
    }
    if (whole) {
      encode_integer(out, uint64_t(whole), 7, 0x80);
      continue;
    }
    encode_integer(out, uint64_t(name_only), 4, in.sensitive ? 0x10 : 0x00);
    if (!name_only) encode_string(out, name, huffman);
    encode_string(out, in.value, huffman);
  }
}

}  // namespace wr::http2::hpack
