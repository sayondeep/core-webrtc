// avc.cpp — Step C1.2: avcC and length-prefixed H.264. See avc.h.

#include "mp4/avc.h"

namespace wr::mp4 {

namespace {

const uint8_t kStartCode[4] = {0, 0, 0, 1};

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// { u16 length, bytes } * count  ->  list
bool read_parameter_sets(ByteReader& r, size_t count, std::vector<Bytes>& out) {
  for (size_t i = 0; i < count; i++) {
    uint16_t len = r.u16();
    const uint8_t* p = r.ptr(len);
    if (!r.ok() || len == 0) return false;
    out.emplace_back(p, p + len);
  }
  return true;
}

}  // namespace

std::optional<AvcConfig> read_avc_config(const uint8_t* data, size_t size, std::string* error) {
  ByteReader r(data, size);
  AvcConfig c;
  uint8_t version = r.u8();
  c.profile = r.u8();
  c.compatibility = r.u8();
  c.level = r.u8();
  uint8_t length_byte = r.u8();
  uint8_t sps_byte = r.u8();
  if (!r.ok()) return fail(error, "avcC too short"), std::nullopt;
  if (version != 1) return fail(error, "avcC version " + std::to_string(version) + ", expected 1"), std::nullopt;

  c.length_size = uint8_t((length_byte & 0x03) + 1);  // the top six bits are reserved (all ones)
  if (c.length_size == 3) return fail(error, "avcC length size 3 is not allowed"), std::nullopt;

  if (!read_parameter_sets(r, sps_byte & 0x1f, c.sps)) return fail(error, "avcC: SPS list cut short"), std::nullopt;
  uint8_t pps_count = r.u8();
  if (!r.ok() || !read_parameter_sets(r, pps_count, c.pps))
    return fail(error, "avcC: PPS list cut short"), std::nullopt;
  if (c.sps.empty() || c.pps.empty()) return fail(error, "avcC holds no SPS or no PPS"), std::nullopt;
  // Bytes may follow (High profile extensions): fine, we stop here.
  return c;
}

std::string codec_string(const AvcConfig& c) {
  uint8_t three[3] = {c.profile, c.compatibility, c.level};
  std::string hex = to_hex(three, 3);
  for (char& ch : hex)
    if (ch >= 'a' && ch <= 'f') ch = char(ch - 'a' + 'A');  // written upper case by convention
  return "avc1." + hex;
}

bool append_annex_b(const AvcConfig& c, const uint8_t* sample, size_t size, bool parameter_sets, Bytes& out,
                    std::vector<uint8_t>* nal_types) {
  auto put = [&](const uint8_t* nal, size_t n) {
    out.insert(out.end(), kStartCode, kStartCode + 4);
    out.insert(out.end(), nal, nal + n);
    if (nal_types) nal_types->push_back(nal[0] & 0x1f);  // NAL header: low 5 bits = type
  };
  if (parameter_sets) {
    for (const Bytes& s : c.sps) put(s.data(), s.size());
    for (const Bytes& p : c.pps) put(p.data(), p.size());
  }

  // <length><NAL> <length><NAL> ... until the sample is used up exactly.
  size_t pos = 0;
  while (pos < size) {
    if (size - pos < c.length_size) return false;
    uint32_t len = 0;
    for (int i = 0; i < c.length_size; i++) len = len << 8 | sample[pos++];
    if (len == 0 || len > size - pos) return false;
    put(sample + pos, len);
    pos += len;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Annex B -> length-prefixed (Step C1.9)
// ---------------------------------------------------------------------------
std::vector<Nal> split_annex_b(const uint8_t* data, size_t size) {
  std::vector<Nal> out;
  size_t i = 0;
  size_t start = size;  // first byte of the unit being read; `size` = none yet
  auto close = [&](size_t end) {
    if (start >= end) return;
    // A NAL unit never ends in a zero byte (its last byte holds the stop bit),
    // so zeros here are padding or the extra zero of a 4-byte start code.
    while (end > start && data[end - 1] == 0) end--;
    if (end > start) out.push_back({data + start, end - start});
  };
  while (i + 3 <= size) {
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
      close(i);
      start = i + 3;
      i += 3;
    } else {
      i++;
    }
  }
  close(size);
  return out;
}

bool annex_b_to_sample(const uint8_t* data, size_t size, Bytes& sample, FrameNals* found) {
  std::vector<Nal> nals = split_annex_b(data, size);
  if (nals.empty()) return false;
  for (const Nal& n : nals) {
    uint8_t type = n.type();
    if (found) {
      if (type == 5) found->keyframe = true;
      if (type == 1 || type == 5) found->picture = true;
      if (type == 7) found->sps.assign(n.data, n.data + n.size);
      if (type == 8) found->pps.assign(n.data, n.data + n.size);
    }
    if (type == 7 || type == 8) continue;  // parameter sets: avcC only
    sample.push_back(uint8_t(n.size >> 24));
    sample.push_back(uint8_t(n.size >> 16));
    sample.push_back(uint8_t(n.size >> 8));
    sample.push_back(uint8_t(n.size));
    sample.insert(sample.end(), n.data, n.data + n.size);
  }
  return true;
}

}  // namespace wr::mp4
