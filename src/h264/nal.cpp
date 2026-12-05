#include "h264/nal.h"

namespace wr::h264 {

const char* nal_type_name(int type) {
  switch (type) {
    case 1: return "slice";
    case 2: return "slice-A";
    case 3: return "slice-B";
    case 4: return "slice-C";
    case 5: return "IDR";
    case 6: return "SEI";
    case 7: return "SPS";
    case 8: return "PPS";
    case 9: return "AUD";
    case 10: return "end-of-seq";
    case 11: return "end-of-stream";
    case 12: return "filler";
    case 13: return "SPS-ext";
    case 14: return "prefix";
    case 15: return "subset-SPS";
    case 19: return "aux-slice";
    case 20: return "ext-slice";
    default: return type == 0 || type >= 24 ? "unspecified" : "reserved";
  }
}

std::vector<NalUnit> split_annex_b(const uint8_t* data, size_t size) {
  std::vector<NalUnit> out;
  if (!data) return out;
  // Every position where a payload starts: right after 00 00 01.
  size_t i = 0, begin = 0;
  int code = 0;
  bool in_unit = false;
  auto close = [&](size_t end) {  // end = first byte of the next start code (or size)
    // Zero bytes before the next 00 00 01 are trailing_zero_8bits or the
    // first byte of a 4-byte start code: not part of this unit.
    while (end > begin && data[end - 1] == 0) end--;
    if (end > begin) out.push_back({data + begin, end - begin, begin, code});
  };
  while (i + 3 <= size) {
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
      if (in_unit) close(i);
      code = i > 0 && data[i - 1] == 0 ? 4 : 3;
      begin = i + 3;
      in_unit = true;
      i += 3;
    } else {
      i++;
    }
  }
  if (in_unit) close(size);
  return out;
}

Bytes unescape_rbsp(const uint8_t* data, size_t size, size_t* removed) {
  Bytes out;
  out.reserve(size);
  size_t zeros = 0, dropped = 0;
  for (size_t i = 0; i < size; i++) {
    if (zeros >= 2 && data[i] == 3) {  // emulation_prevention_three_byte
      zeros = 0;
      dropped++;
      continue;
    }
    zeros = data[i] == 0 ? zeros + 1 : 0;
    out.push_back(data[i]);
  }
  if (removed) *removed = dropped;
  return out;
}

Bytes escape_rbsp(const uint8_t* data, size_t size) {
  Bytes out;
  out.reserve(size + size / 64 + 1);
  size_t zeros = 0;
  for (size_t i = 0; i < size; i++) {
    if (zeros >= 2 && data[i] <= 3) {
      out.push_back(3);
      zeros = 0;
    }
    zeros = data[i] == 0 ? zeros + 1 : 0;
    out.push_back(data[i]);
  }
  if (!out.empty() && out.back() == 0) out.push_back(3);
  return out;
}

}  // namespace wr::h264
