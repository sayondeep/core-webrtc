// h264_info — Step 27: what is inside an H.264 file (Annex B).
//
//   ./build/h264_info clip.h264            stream summary + one line per frame
//   ./build/h264_info --nals clip.h264     also every NAL unit
//   ./build/h264_info --payload 500 clip.h264   RTP packets counted for another payload limit
//                                          (Step 29; default 1178 = 1200-byte packets)
//
// Try it on files of different profiles:
//   ffmpeg -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 30 -pix_fmt yuv420p \
//          -c:v libx264 -profile:v baseline -g 10 base.h264
//   ffmpeg -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 30 -pix_fmt yuv420p \
//          -c:v libx264 -profile:v main -bf 2 main.h264         (B-frames: watch decode vs display)
// and compare with: ffprobe -show_frames -show_packets clip.h264

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "core/bytes.h"
#include "h264/access_unit.h"
#include "h264/stats.h"

using namespace wr;
using namespace wr::h264;

namespace {

const char* chroma_name(int idc) {
  switch (idc) {
    case 0: return "monochrome";
    case 1: return "4:2:0";
    case 2: return "4:2:2";
    default: return "4:4:4";
  }
}

void print_sps(const Sps& s) {
  std::printf("SPS %d  %s, level %s   (SDP profile-level-id %s)\n", s.id, s.profile_name().c_str(),
              s.level_name().c_str(), s.profile_level_id().c_str());
  std::printf("       %dx%d", s.width(), s.height());
  if (s.width() != s.coded_width() || s.height() != s.coded_height())
    std::printf("  (coded %dx%d = %dx%d macroblocks, cropped L%d R%d T%d B%d units)", s.coded_width(),
                s.coded_height(), s.width_in_mbs, s.coded_height() / 16, s.crop_left, s.crop_right, s.crop_top,
                s.crop_bottom);
  else
    std::printf("  (%dx%d macroblocks, no cropping)", s.width_in_mbs, s.coded_height() / 16);
  std::printf("\n       %s, %d-bit%s, %s\n", chroma_name(s.chroma_format_idc), s.bit_depth_luma,
              s.frame_mbs_only ? "" : ", may be interlaced", s.vui.full_range ? "full range" : "limited range");
  if (s.frame_rate() > 0)
    std::printf("       %.3f frames/s  (VUI: time_scale %u / (2 x num_units_in_tick %u))\n", s.frame_rate(),
                s.vui.time_scale, s.vui.num_units_in_tick);
  std::printf("       frame_num %d bits; POC type %d%s; up to %d reference frames", s.log2_max_frame_num, s.poc_type,
              s.poc_type == 2 ? " (display order = decoding order: no B-frames)" : "", s.max_num_ref_frames);
  if (s.vui.max_num_reorder_frames >= 0) std::printf("; reorder up to %d", s.vui.max_num_reorder_frames);
  std::printf("\n");
}

void print_pps(const Pps& p) {
  std::printf("PPS %d  -> SPS %d, %s, pic_init_qp %d, refs %d/%d, deblocking control %s%s%s\n", p.id, p.sps_id,
              p.cabac ? "CABAC" : "CAVLC", p.pic_init_qp, p.num_ref_idx_l0_default, p.num_ref_idx_l1_default,
              p.deblocking_filter_control_present ? "yes" : "no", p.transform_8x8_mode ? ", 8x8 transform" : "",
              p.num_slice_groups > 1 ? ", slice groups (FMO)" : "");
}

}  // namespace

int main(int argc, char** argv) {
  bool list_nals = false;
  const char* path = nullptr;
  long payload = long(kDefaultRtpPayload);
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--nals") == 0) list_nals = true;
    else if (std::strcmp(argv[i], "--payload") == 0 && i + 1 < argc) payload = std::strtol(argv[++i], nullptr, 10);
    else path = argv[i];
  }
  if (!path || payload < 3) {
    std::printf("usage: h264_info [--nals] [--payload BYTES] file.h264\n");
    return 1;
  }
  FILE* f = std::fopen(path, "rb");
  if (!f) return std::printf("cannot open %s\n", path), 1;
  Bytes data;
  uint8_t buf[65536];
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
  std::fclose(f);

  Stream s = analyze(data.data(), data.size());
  size_t nal_count = 0;
  for (const AccessUnit& au : s.units) nal_count += au.nals.size();
  std::printf("%s: %zu bytes, %zu NAL units, %zu access units\n\n", path, data.size(), nal_count, s.units.size());
  for (const auto& kv : s.params.sps) print_sps(kv.second);
  for (const auto& kv : s.params.pps) print_pps(kv.second);

  if (list_nals) {
    std::printf("\n  offset   size  start  ref  type\n");
    for (const AccessUnit& au : s.units)
      for (const NalUnit& n : au.nals) {
        size_t removed = 0;
        nal_rbsp(n, &removed);
        std::printf("  %6zu  %5zu  %d      %d    %-2d %-8s", n.offset, n.size, n.start_code, n.ref_idc(), n.type(),
                    nal_type_name(n.type()));
        if (removed) std::printf("  %zu emulation-prevention byte%s", removed, removed > 1 ? "s" : "");
        std::printf("\n");
      }
  }

  std::printf("\n  decode  display  type    bytes   QP  frame_num   POC  RTP packets  units\n");
  std::map<std::string, std::pair<int, size_t>> by_type;  // count, bytes
  int last_idr = -1, gop = 0;
  bool reordered = false;
  size_t picture_bytes = 0;
  int pictures = 0;
  for (size_t i = 0; i < s.units.size(); i++) {
    const AccessUnit& au = s.units[i];
    std::string units;
    for (const NalUnit& n : au.nals) units += std::string(units.empty() ? "" : " ") + nal_type_name(n.type());
    if (!au.has_picture()) {
      std::printf("  %6zu        -  -     %6zu    -          -     -            -  %s\n", i, au.size, units.c_str());
      continue;
    }
    std::string type = au.idr ? "IDR" : slice_type_name(au.type);
    Packets pk = count_rtp_packets(au, size_t(payload));
    std::printf("  %6zu  %7d  %-4s  %6zu   %2d  %9d  %4d  %11d  %s\n", i, au.display_index, type.c_str(), au.size,
                au.qp, au.first_slice.frame_num, au.poc, pk.total(), units.c_str());
    by_type[type].first++;
    by_type[type].second += au.size;
    picture_bytes += au.size;
    if (au.idr) {
      if (last_idr >= 0 && gop == 0) gop = pictures - last_idr;
      last_idr = pictures;
    }
    // Display position vs decoding position, both counted from the last IDR.
    if (au.display_index != pictures - (last_idr < 0 ? 0 : last_idr)) reordered = true;
    pictures++;
  }

  std::printf("\n");
  for (const char* t : {"IDR", "I", "P", "B", "SP", "SI"}) {
    auto it = by_type.find(t);
    if (it != by_type.end())
      std::printf("%-4s %4d frames, average %7.0f bytes\n", t, it->second.first,
                  double(it->second.second) / it->second.first);
  }
  if (gop) std::printf("keyframe (IDR) every %d frames\n", gop);
  std::printf("display order %s decoding order%s\n", reordered ? "differs from" : "equals",
              reordered ? ": frames are reordered (B-frames), the decoder must hold some back" : "");
  if (!s.params.sps.empty() && pictures) {
    double fps = s.params.sps.begin()->second.frame_rate();
    if (fps > 0)
      std::printf("%d frames = %.2f s at %.3f frames/s, %.0f kbit/s\n", pictures, pictures / fps, fps,
                  double(picture_bytes) * 8 / (pictures / fps) / 1000);
  }
  // Step 29: what the stream asks of the network.
  StreamStats st = stream_stats(s, size_t(payload));
  if (!st.frames.empty()) {
    std::printf("busiest second %.0f kbit/s; largest frame %zu bytes", st.peak_kbps, st.largest_frame);
    if (st.keyframe_ratio() > 0) std::printf("; keyframe = %.1f x the other frames", st.keyframe_ratio());
    std::printf("\nRTP (payload <= %ld bytes): %.1f packets per frame, %d in the biggest burst\n", payload,
                st.avg_packets, st.max_packets);
    if (st.reorder_frames)
      std::printf("the decoder holds back up to %d frame%s (%.0f ms) before showing\n", st.reorder_frames,
                  st.reorder_frames > 1 ? "s" : "", st.reorder_frames * 1000 / st.fps);
  }
  for (const std::string& e : s.errors) std::printf("error: %s\n", e.c_str());
  return s.errors.empty() ? 0 : 2;
}
