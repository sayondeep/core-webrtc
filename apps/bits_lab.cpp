// bits_lab — Step 26: H.264's bit-level syntax, one bit at a time.
//
//   ./build/bits_lab ue 0 1 2 3 7 255          the Exp-Golomb code of each value
//   ./build/bits_lab se 0 1 -1 2 -2 100        signed Exp-Golomb
//   ./build/bits_lab read d900a0 ue ue ue ue u1 ue ue
//                                              read fields from hex bytes, showing their bits
//   ./build/bits_lab sps clip.h264             the first fields of a real SPS, bit by bit
//
// A real file to try (ffmpeg with x264):
//   ffmpeg -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 3 -pix_fmt yuv420p \
//          -c:v libx264 -profile:v baseline -level 3.0 clip.h264

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/bytes.h"
#include "h264/bits.h"

using namespace wr;
using namespace wr::h264;

namespace {

// The bits [from, to) of the data as "0101...".
std::string bit_string(const uint8_t* d, size_t from, size_t to) {
  std::string s;
  for (size_t i = from; i < to; i++) s += char('0' + (d[i / 8] >> (7 - i % 8) & 1));
  return s;
}

bool parse_hex(const std::string& text, Bytes& out) {
  std::string digits;
  for (char c : text)
    if (std::isxdigit(static_cast<unsigned char>(c))) digits += c;
  if (digits.empty() || digits.size() % 2) return false;
  for (size_t i = 0; i < digits.size(); i += 2) out.push_back(uint8_t(std::stoi(digits.substr(i, 2), nullptr, 16)));
  return true;
}

// Reads fields and prints each one with the bits it used.
struct Tracer {
  BitReader& r;
  const uint8_t* data;
  long long field(const char* name, const std::string& kind) {
    size_t before = r.position();
    long long v = 0;
    if (kind == "ue") v = r.ue();
    else if (kind == "se") v = r.se();
    else if (kind[0] == 'u') v = r.u(std::atoi(kind.c_str() + 1));
    std::printf("  %-36s %-4s %-24s = %lld\n", name, kind.c_str(), bit_string(data, before, r.position()).c_str(), v);
    return v;
  }
};

int usage() {
  std::printf("usage: bits_lab ue <values...> | se <values...> | read <hex> <u1..u32|ue|se ...> | sps <file.h264>\n");
  return 1;
}

int encode(bool sign, int argc, char** argv) {
  std::printf("  %12s   %-40s bits\n", "value", "code");
  for (int i = 2; i < argc; i++) {
    BitWriter w;
    long long v = std::atoll(argv[i]);
    if (sign) w.se(int32_t(v));
    else w.ue(uint32_t(v));
    if (!w.ok()) {
      std::printf("  %12lld   %s\n", v, w.error());
      continue;
    }
    std::string bits = bit_string(w.bytes().data(), 0, w.bit_count());
    // Show the structure: leading zeros | the 1 | the rest.
    size_t zeros = bits.find('1');
    std::string shown = bits.substr(0, zeros) + " 1 " + bits.substr(zeros + 1);
    std::printf("  %12lld   %-40s %zu\n", v, shown.c_str(), w.bit_count());
  }
  return 0;
}

int read_fields(int argc, char** argv) {
  Bytes data;
  if (argc < 4 || !parse_hex(argv[2], data)) return usage();
  std::printf("%zu bytes: %s\n", data.size(), bit_string(data.data(), 0, data.size() * 8).c_str());
  BitReader r(data);
  Tracer t{r, data.data()};
  for (int i = 3; i < argc; i++) t.field(("field " + std::to_string(i - 2)).c_str(), argv[i]);
  std::printf("%s; %zu bits left\n", r.ok() ? "ok" : r.error(), r.bits_left());
  return r.ok() ? 0 : 1;
}

int sps(const char* path) {
  FILE* f = std::fopen(path, "rb");
  if (!f) return std::printf("cannot open %s\n", path), 1;
  Bytes file;
  uint8_t buf[4096];
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) file.insert(file.end(), buf, buf + n);
  std::fclose(f);

  // Find the first SPS: a start code 00 00 01, then a NAL header whose low 5
  // bits are 7. (Step 27 scans NAL units properly.)
  size_t start = 0;
  for (size_t i = 0; i + 3 < file.size(); i++)
    if (file[i] == 0 && file[i + 1] == 0 && file[i + 2] == 1 && (file[i + 3] & 0x1f) == 7) {
      start = i + 4;
      break;
    }
  if (!start) return std::printf("no SPS (NAL type 7) in %s\n", path), 1;
  // Its payload ends at the next start code. Stop earlier at the first
  // emulation-prevention byte (00 00 03): removing those is Step 27's job, and
  // the fields up to the picture size come before any in practice.
  size_t end = start;
  bool epb = false;
  while (end + 2 < file.size() && !(file[end] == 0 && file[end + 1] == 0 && file[end + 2] <= 3)) end++;
  if (end + 2 < file.size() && file[end + 2] == 3) epb = true, end += 2;  // keep the two zeros
  Bytes rbsp(file.begin() + long(start), file.begin() + long(end));
  std::printf("SPS at byte %zu, NAL header 0x%02x; reading %zu bytes%s\n\n", start - 1, file[start - 1], rbsp.size(),
              epb ? " (up to the first emulation-prevention byte: Step 27 removes those)" : "");

  BitReader r(rbsp);
  Tracer t{r, rbsp.data()};
  // H.264 §7.3.2.1.1, seq_parameter_set_data(), in order.
  long long profile = t.field("profile_idc", "u8");
  for (int i = 0; i < 6; i++) t.field(("constraint_set" + std::to_string(i) + "_flag").c_str(), "u1");
  t.field("reserved_zero_2bits", "u2");
  long long level = t.field("level_idc", "u8");
  t.field("seq_parameter_set_id", "ue");
  const bool high = profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
                    profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
                    profile == 139 || profile == 134 || profile == 135;
  if (high) {
    std::printf("  (High-family profile: chroma format, bit depth and scaling lists come next; Step 27 reads them)\n");
    return 0;
  }
  t.field("log2_max_frame_num_minus4", "ue");
  long long poc = t.field("pic_order_cnt_type", "ue");
  if (poc == 0) t.field("log2_max_pic_order_cnt_lsb_minus4", "ue");
  if (poc == 1) {
    std::printf("  (pic_order_cnt_type 1: a list of offsets follows; Step 27 reads it)\n");
    return 0;
  }
  t.field("max_num_ref_frames", "ue");
  t.field("gaps_in_frame_num_value_allowed_flag", "u1");
  long long wmb = t.field("pic_width_in_mbs_minus1", "ue");
  long long hmu = t.field("pic_height_in_map_units_minus1", "ue");
  long long frame_mbs_only = t.field("frame_mbs_only_flag", "u1");
  if (!frame_mbs_only) t.field("mb_adaptive_frame_field_flag", "u1");
  t.field("direct_8x8_inference_flag", "u1");
  long long crop[4] = {0, 0, 0, 0};
  if (t.field("frame_cropping_flag", "u1")) {
    crop[0] = t.field("frame_crop_left_offset", "ue");
    crop[1] = t.field("frame_crop_right_offset", "ue");
    crop[2] = t.field("frame_crop_top_offset", "ue");
    crop[3] = t.field("frame_crop_bottom_offset", "ue");
  }
  t.field("vui_parameters_present_flag", "u1");
  if (!r.ok()) return std::printf("\nerror: %s\n", r.error()), 1;

  // Macroblocks -> pixels. Map units are macroblock rows for progressive
  // video (frame_mbs_only = 1), pairs of rows otherwise. Cropping is in units
  // of 2 pixels for 4:2:0 (one chroma sample), 2 rows x 2 for interlaced.
  long long w = (wmb + 1) * 16, h = (hmu + 1) * 16 * (2 - frame_mbs_only);
  long long cw = w - 2 * (crop[0] + crop[1]), ch = h - 2 * (2 - frame_mbs_only) * (crop[2] + crop[3]);
  std::printf("\nprofile %lld, level %lld.%lld; coded %lldx%lld (whole macroblocks), shown %lldx%lld after cropping\n",
              profile, level / 10, level % 10, w, h, cw, ch);
  std::printf("%zu of %zu bits used for all of this\n", r.position(), rbsp.size() * 8);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return usage();
  std::string mode = argv[1];
  if (mode == "ue" || mode == "se") return encode(mode == "se", argc, argv);
  if (mode == "read") return read_fields(argc, argv);
  if (mode == "sps") return sps(argv[2]);
  return usage();
}
