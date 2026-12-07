// avc.cpp — Step C1.2: avcC and length-prefixed H.264. See avc.h.

#include "mp4/avc.h"

#include "h264/nal.h"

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

  // The High-profile tail (see avc.h). Absent: allowed, old writers skip it.
  if (avc_profile_has_high_fields(c.profile) && r.remaining() >= 4) {
    c.chroma_format = r.u8() & 0x03;
    c.bit_depth_luma = uint8_t((r.u8() & 0x07) + 8);
    c.bit_depth_chroma = uint8_t((r.u8() & 0x07) + 8);
    c.high_fields = true;
    // numOfSequenceParameterSetExt and the units after it: read past, not kept.
  }
  return c;
}

std::string codec_string(const AvcConfig& c, bool avc3) {
  uint8_t three[3] = {c.profile, c.compatibility, c.level};
  std::string hex = to_hex(three, 3);
  for (char& ch : hex)
    if (ch >= 'a' && ch <= 'f') ch = char(ch - 'a' + 'A');  // written upper case by convention
  return (avc3 ? "avc3." : "avc1.") + hex;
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
  // One scanner in the project (C1.15a): Track A's, which also gives each
  // unit's offset and start-code length — the recorder needs neither.
  std::vector<Nal> out;
  if (!data) return out;
  for (const h264::NalUnit& n : h264::split_annex_b(data, size)) out.push_back({n.data, n.size});
  return out;
}

bool annex_b_to_sample(const uint8_t* data, size_t size, Bytes& sample, FrameNals* found, bool keep_parameter_sets) {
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
    if ((type == 7 || type == 8) && !keep_parameter_sets) continue;  // parameter sets: avcC only (avc1)
    sample.push_back(uint8_t(n.size >> 24));
    sample.push_back(uint8_t(n.size >> 16));
    sample.push_back(uint8_t(n.size >> 8));
    sample.push_back(uint8_t(n.size));
    sample.insert(sample.end(), n.data, n.data + n.size);
  }
  return true;
}

bool prepend_parameter_sets(const Bytes& sps, const Bytes& pps, const uint8_t* sample, size_t size, Bytes& out) {
  out.clear();
  bool has_sps = false;
  for (size_t pos = 0; pos < size;) {  // walk the length-prefixed units, looking for an SPS
    if (size - pos < 4) return false;
    const uint32_t len = uint32_t(sample[pos]) << 24 | uint32_t(sample[pos + 1]) << 16 | uint32_t(sample[pos + 2]) << 8 | sample[pos + 3];
    pos += 4;
    if (len == 0 || len > size - pos) return false;
    if ((sample[pos] & 0x1f) == 7) has_sps = true;
    pos += len;
  }
  if (!has_sps) {
    for (const Bytes* ps : {&sps, &pps}) {
      for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(ps->size() >> shift));
      out.insert(out.end(), ps->begin(), ps->end());
    }
  }
  out.insert(out.end(), sample, sample + size);
  return true;
}

}  // namespace wr::mp4
