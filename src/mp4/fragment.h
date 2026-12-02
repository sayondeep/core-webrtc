// fragment.h — Step C1.3: fragmented MP4 (ISO/IEC 14496-12 §8.8).
//
// A classic MP4 describes all its frames in one index (moov's sample tables),
// written after the last frame. A fragmented MP4 writes moov once with EMPTY
// tables, then pieces that describe themselves:
//
//   ftyp moov(... mvex/trex)   once: codecs, clocks, per-track defaults
//   moof mdat                  fragment 1: a small index + the frames it indexes
//   moof mdat                  fragment 2
//   ...
//
// Inside one moof:
//
//   mfhd   sequence number: 1, 2, 3 ... — a gap means a lost fragment
//   traf   one per track that has frames in this fragment
//     tfhd   track id, where the data is counted from, defaults for this fragment
//     tfdt   decode time of the fragment's first frame (where it sits on the timeline)
//     trun   one row per frame; which columns exist is set by its flags
//
// Every per-frame value (duration, size, flags) is looked up in this order,
// the first that has it wins:
//
//   trun row  ->  trun header (first frame's flags only)  ->  tfhd  ->  trex
//
// A writer uses this to keep fragments small: one default instead of a column.
//
// Where a frame's bytes are:
//   base   = tfhd base_data_offset if given
//            else the start of the moof if tfhd says default-base-is-moof
//            else the start of the moof for the moof's first traf, and the end
//            of the previous traf's data for later ones
//   data   = base + trun data_offset if given, else where the previous trun's
//            data ended (or base, for the first trun)
//   frames follow back to back from `data`.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wr::mp4 {

struct Track;

// tfhd flags: which optional fields follow the track id.
constexpr uint32_t kTfhdBaseDataOffset = 0x000001;        // u64 base_data_offset
constexpr uint32_t kTfhdSampleDescription = 0x000002;     // u32 sample_description_index
constexpr uint32_t kTfhdDefaultDuration = 0x000008;       // u32
constexpr uint32_t kTfhdDefaultSize = 0x000010;           // u32
constexpr uint32_t kTfhdDefaultFlags = 0x000020;          // u32
constexpr uint32_t kTfhdDurationIsEmpty = 0x010000;       // no frames, only time passes
constexpr uint32_t kTfhdDefaultBaseIsMoof = 0x020000;     // offsets count from the moof

// trun flags: which fields the header and each row have.
constexpr uint32_t kTrunDataOffset = 0x000001;            // header: s32 data_offset
constexpr uint32_t kTrunFirstSampleFlags = 0x000004;      // header: u32 flags of frame 1
constexpr uint32_t kTrunDuration = 0x000100;              // row: u32 duration
constexpr uint32_t kTrunSize = 0x000200;                  // row: u32 size
constexpr uint32_t kTrunFlags = 0x000400;                 // row: u32 sample flags
constexpr uint32_t kTrunCompositionOffset = 0x000800;     // row: display - decode time (signed in v1)

// The 32 bits of "sample flags", as trex, tfhd and trun store them:
//
//   bits 31-28  reserved
//        27-26  is_leading
//        25-24  depends_on       1 = depends on other frames (P/B), 2 = on none (I)
//        23-22  is_depended_on   1 = others need it, 2 = nobody does (can be dropped)
//        21-20  has_redundancy
//        19-17  padding
//        16     is_non_sync      1 = NOT a keyframe — the bit players look at
//        15-0   degradation_priority
struct SampleFlags {
  uint8_t is_leading = 0;
  uint8_t depends_on = 0;
  uint8_t is_depended_on = 0;
  uint8_t has_redundancy = 0;
  uint8_t padding = 0;  // unused bits at the end of the sample (not for video)
  bool non_sync = false;
  uint16_t priority = 0;

  bool keyframe() const { return !non_sync; }
};
SampleFlags decode_sample_flags(uint32_t bits);
uint32_t encode_sample_flags(const SampleFlags& f);

// One moof's part of a track: the per-fragment timeline mp4_extract prints.
struct Fragment {
  uint32_t sequence = 0;      // mfhd
  uint64_t moof_offset = 0;   // in the file
  uint64_t decode_time = 0;   // of its first frame (tfdt, or carried on from the previous fragment)
  bool has_tfdt = false;
  uint64_t expected_time = 0; // where the previous fragment of this track ended
  size_t first_sample = 0;    // index into Track::samples
  size_t sample_count = 0;

  // How the fragment is built — what the CMAF check looks at (C1.5).
  uint64_t moof_size = 0;
  uint32_t tracks_in_moof = 0;      // traf boxes in this moof
  uint32_t tfhd_flags = 0;
  uint32_t runs = 0;                // trun boxes in this traf
  bool data_offset_in_every_run = true;
};

// Adds the frames of every moof in the file to `tracks` (already read from moov,
// so codec and timescale are known), and one Fragment per traf. Checks that
// sequence numbers count up, that every trun's rows match its count, and that
// every frame lies inside an mdat.
bool read_fragments(const uint8_t* file, size_t size, std::vector<Track>& tracks, std::string* error);

}  // namespace wr::mp4
