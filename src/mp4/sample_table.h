// sample_table.h — Step C1.2: the classic MP4 index (ISO/IEC 14496-12 §8.6–8.7).
//
// In a classic MP4 the frames ("samples") lie in one big mdat, back to back,
// with no markers between them. Everything a player needs to find frame N is
// in moov/trak/mdia/minf/stbl, split over several small tables, each stored
// as compactly as possible:
//
//   stsz  sample sizes          one size per sample (or one size for all)
//   stco  chunk offsets         where each CHUNK starts in the file
//   stsc  sample-to-chunk       how many samples each chunk holds (run-length coded)
//   stts  time-to-sample        how long each sample lasts (run-length coded)
//   ctts  composition offsets   display time minus decode time (only with B-frames)
//   stss  sync samples          which samples are keyframes (absent = all of them)
//
// A CHUNK is a run of consecutive samples of one track stored together. A file
// with audio and video interleaves chunks (some video, some audio, ...) so a
// player reading front to back gets both. Offsets are stored per chunk, not per
// sample: a sample's offset is its chunk's offset plus the sizes of the samples
// before it in that chunk.
//
// Every table can only be written once ALL samples are known. That is why a
// camera — which does not know when a recording ends, and may lose power
// before it does — cannot produce this layout. (Fragments, Step C1.3.)
//
// Times are counted in the track's own TIMESCALE (mdhd): ticks per second.
// 30 fps at timescale 30000 is 1000 ticks per frame; at 90000 (RTP's clock
// for video) it is 3000.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "mp4/avc.h"
#include "mp4/fragment.h"

namespace wr::mp4 {

// One frame, with everything the tables say about it.
struct Sample {
  uint64_t offset = 0;      // in the file
  uint32_t size = 0;
  uint64_t decode_time = 0; // DTS, in timescale ticks: when the decoder needs it
  int64_t display_offset = 0; // CTS - DTS (ctts): when it is shown, relative to that
  uint32_t duration = 0;    // ticks until the next sample's decode time
  uint32_t chunk = 0;       // 1-based, as the tables count (0 for a frame from a fragment)
  uint32_t fragment = 0;    // mfhd sequence number (0 for a frame from moov's tables)
  bool keyframe = false;    // decoding can start here (stss, or the sample flags)
};

struct Track {
  uint32_t id = 0;            // tkhd
  uint32_t handler = 0;       // hdlr: 'vide', 'soun', ...
  uint32_t timescale = 0;     // mdhd: ticks per second
  uint64_t duration = 0;      // mdhd, in ticks
  uint32_t codec = 0;         // type of the sample entry: 'avc1', 'mp4a', ...
  uint16_t width = 0, height = 0;  // video sample entry
  std::optional<AvcConfig> avc;    // avcC, for H.264 tracks
  std::vector<Sample> samples;     // moov's tables first, then every fragment's frames
  std::vector<Fragment> fragments; // one per traf of this track (C1.3); empty in a classic file
};

// Every track of a classic or fragmented MP4: moov's tables, then the frames
// of every moof (fragment.h). Checks that the tables agree with each other and
// that every sample lies inside the file; returns nullopt and a reason if not.
std::optional<std::vector<Track>> read_tracks(const uint8_t* file, size_t size, std::string* error = nullptr);

}  // namespace wr::mp4
