// h264/stats.cpp — see stats.h. Step 29.

#include "h264/stats.h"

#include <algorithm>
#include <cmath>

namespace wr::h264 {

Packets count_rtp_packets(const std::vector<size_t>& nal_sizes, size_t max_payload) {
  Packets p;
  if (max_payload < 3) max_payload = 3;  // FU-A needs 2 header bytes + at least 1 byte of data
  // The STAP-A being filled: how many units, how many bytes so far.
  int group = 0;
  size_t group_bytes = 0;
  auto flush = [&] {
    if (group == 1) p.single++;  // nothing to share the packet with: plain single NAL unit packet
    else if (group > 1) p.stap_a++;
    group = 0;
    group_bytes = 0;
  };

  for (size_t size : nal_sizes) {
    if (size == 0) continue;
    if (size > max_payload) {
      // FU-A (RFC 6184 §5.8): the NAL header byte is not sent as such; every
      // fragment carries a 2-byte FU indicator + FU header (which together
      // hold the original type and NRI). So size - 1 bytes of payload travel
      // in pieces of up to max_payload - 2.
      flush();
      size_t data = size - 1, per = max_payload - 2;
      p.fu_a += int((data + per - 1) / per);
      continue;
    }
    // STAP-A (§5.7.1): 1 byte STAP-A header, then per unit a 2-byte size and
    // the unit itself. Add this unit to the open STAP-A if it still fits.
    size_t with = (group == 0 ? 1 : group_bytes) + 2 + size;
    if (group > 0 && with > max_payload) {
      flush();
      with = 1 + 2 + size;
    }
    if (with > max_payload) {  // fits alone, but not with the STAP-A overhead: send it plainly
      p.single++;
      continue;
    }
    group++;
    group_bytes = with;
  }
  flush();
  return p;
}

Packets count_rtp_packets(const AccessUnit& au, size_t max_payload) {
  std::vector<size_t> sizes;
  for (const NalUnit& n : au.nals) {
    // An access-unit delimiter is never sent over RTP (RFC 6184 §5.1 allows it,
    // but no sender does; the RTP marker bit already ends the frame).
    if (n.type() == kNalAud) continue;
    sizes.push_back(n.size);
  }
  return count_rtp_packets(sizes, max_payload);
}

StreamStats stream_stats(const Stream& s, size_t max_payload, double fps) {
  StreamStats st;
  st.rtp_payload = max_payload;
  if (fps <= 0 && !s.params.sps.empty()) fps = s.params.sps.begin()->second.frame_rate();
  if (fps <= 0) fps = 30;
  st.fps = fps;

  // Pictures in decoding order; display position = where its GOP starts + its
  // display_index within the GOP (Step 27 counts that from each IDR).
  std::vector<int> display;
  int gop_start = 0, last_idr = -1, idr_gaps = 0, gap_sum = 0;
  size_t key_bytes = 0, other_bytes = 0;
  for (const AccessUnit& au : s.units) {
    if (!au.has_picture()) continue;
    int i = int(st.frames.size());
    FrameStats f;
    f.bytes = au.size;
    f.idr = au.idr;
    f.type = au.type;
    f.slices = au.slices;
    f.packets = count_rtp_packets(au, max_payload);
    st.frames.push_back(f);

    if (au.idr) {
      gop_start = i;
      if (last_idr >= 0) {
        gap_sum += i - last_idr;
        idr_gaps++;
      }
      last_idr = i;
      st.keyframes++;
      key_bytes += au.size;
    } else {
      other_bytes += au.size;
    }
    display.push_back(au.display_index >= 0 ? gop_start + au.display_index : -1);
    st.bytes += au.size;
    st.largest_frame = std::max(st.largest_frame, au.size);
    st.max_slices = std::max(st.max_slices, au.slices);
    st.max_packets = std::max(st.max_packets, f.packets.total());
  }

  const int n = int(st.frames.size());
  if (n == 0) return st;
  st.seconds = n / fps;
  st.avg_kbps = st.bytes * 8.0 / st.seconds / 1000;
  if (idr_gaps) st.keyframe_interval = double(gap_sum) / idr_gaps;
  if (st.keyframes) st.avg_keyframe = double(key_bytes) / st.keyframes;
  if (n > st.keyframes) st.avg_other = double(other_bytes) / (n - st.keyframes);

  int packets = 0;
  for (const FrameStats& f : st.frames) packets += f.packets.total();
  st.avg_packets = double(packets) / n;

  // The busiest second: a window of round(fps) consecutive frames.
  int w = std::max(1, int(std::lround(fps)));
  if (w >= n) {
    st.peak_kbps = st.avg_kbps;
  } else {
    size_t sum = 0, best = 0;
    for (int i = 0; i < n; i++) {
      sum += st.frames[i].bytes;
      if (i >= w) sum -= st.frames[i - w].bytes;
      if (i >= w - 1) best = std::max(best, sum);
    }
    st.peak_kbps = best * 8.0 / (w / fps) / 1000;
  }

  // Reordering. The decoder may show the picture at display position k once
  // it has decoded every picture shown up to k; the last of those to arrive
  // (in decoding order) is the prefix maximum of their decoding positions. How
  // far that is past k = frames it had to hold back.
  //   decoding I0 P3 B1 B2 (positions 0 1 2 3), display I0 B1 B2 P3:
  //   k=0: I0 decoded at 0 -> 0;  k=1: B1 needs position 2 -> 1;
  //   k=2: B2 at 3 -> 1;  k=3: P3 (and all before) by 3 -> 0.   Holds back 1.
  std::vector<int> decoded_at(size_t(n), -1);
  for (int i = 0; i < n; i++)
    if (display[size_t(i)] >= 0 && display[size_t(i)] < n) decoded_at[size_t(display[size_t(i)])] = i;
  int latest = -1;
  for (int k = 0; k < n; k++) {
    latest = std::max(latest, decoded_at[size_t(k)]);
    st.reorder_frames = std::max(st.reorder_frames, latest - k);
  }
  return st;
}

}  // namespace wr::h264
