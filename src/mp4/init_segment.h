// init_segment.h — Step C1.8: write the CMAF header (the init segment).
//
// The same tree every fragmented MP4 starts with (C1.1, C1.3), about 700 bytes:
//
//   ftyp                      brands: iso6 + cmfc ("I follow the CMAF rules")
//   moov
//     mvhd                    movie header: timescale, next track id
//     trak
//       tkhd                  track id, picture size
//       mdia
//         mdhd                THE TRACK'S CLOCK: ticks per second for every tfdt and duration
//         hdlr                "vide"
//         minf
//           vmhd, dinf/dref   fixed: "video", "the media is in this file"
//           stbl
//             stsd/avc1/avcC  THE CODEC: picture size; SPS and PPS
//                  /btrt      the bitrate (C1.15c, when known)
//             stts stsc stsz stco    the classic tables, EMPTY: the frames come in fragments
//     mvex
//       trex                  "fragments follow", and their defaults
//
// Only three things in it are decisions: the clock (mdhd), the codec setup
// (avc1 + avcC) and the defaults (trex). The rest is fixed structure.
//
// It is written ONCE per recording and never changes — unless the encoder's
// SPS or PPS change (another resolution), which needs a new init segment.
//
// Where the values come from: SPS and PPS are the encoder's own NAL units,
// copied as they are. Profile, constraint flags and level are bytes 1–3 of the
// SPS. Width, height, chroma format and bit depths are INSIDE the SPS too,
// packed in Exp-Golomb codes: since C1.15a they are read with Track A's SPS
// parser (src/h264, in wr_base), so a caller cannot get them wrong.
//
//   SPS of a 1080p camera:  67 64 00 28 ac d9 40 78 02 27 e5 c0 44 ...
//                           |  |  |  |  '-- from here on variable-length codes:
//                           |  |  |  |      120 x 68 macroblocks = 1920 x 1088,
//                           |  |  |  |      "crop 4 units at the bottom" -> 1080
//                           |  '--'--'-- profile 100 (High), flags, level 4.0
//                           '-- NAL header, type 7

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "core/bytes.h"
#include "h264/sps.h"

namespace wr::mp4 {

struct VideoTrackConfig {
  uint32_t track_id = 1;
  // Ticks per second. 90000 is RTP's video clock: capture timestamps from the
  // frame bus can be used as they are, and 30 fps (3000) and 25 fps (3600) are whole numbers.
  uint32_t timescale = 90000;
  // The picture size. 0 (the normal case): taken from the SPS. Set: a check —
  // it must equal what the SPS says, or write_init_segment() fails.
  uint16_t width = 0, height = 0;
  Bytes sps, pps;  // one NAL unit each, WITHOUT start code or length prefix

  // C1.15c. 'avc3' instead of 'avc1': SPS and PPS may also come INSIDE the
  // stream, before keyframes — so they can change during a recording. avcC
  // still carries them for the start. (DASH-IF Ingest §6.3 prefers avc3; Apple's
  // HLS authoring spec prefers avc1. With parameter sets that never change, avc1
  // satisfies both, so it stays the default.) The samples must then carry SPS and
  // PPS in front of every keyframe: see prepend_parameter_sets() in avc.h.
  bool avc3 = false;

  // C1.15c. The btrt box after avcC: the TARGET bitrates of the fragments, bits
  // per second (DASH-IF Ingest §6.3: SHOULD) — an encoder's configured values.
  // Written only when both are known (> 0), as GPAC does: no box of zeros.
  uint32_t max_bitrate = 0, avg_bitrate = 0;
  uint32_t buffer_size = 0;  // bufferSizeDB: decoder buffer in bytes; 0 = not stated
};

// Parse an SPS NAL unit as it comes from the encoder (header byte included,
// still escaped). Fails for anything that is not a well-formed SPS.
std::optional<h264::Sps> read_sps(const Bytes& sps, std::string* error = nullptr);

// The payload of an avcC box (AVCDecoderConfigurationRecord) for one SPS and
// one PPS, with 4-byte NAL lengths, plus the High-profile tail where the
// profile needs it (see avc.h). False for anything but real parameter sets.
bool write_avc_config(const Bytes& sps, const Bytes& pps, Bytes& out, std::string* error = nullptr);

// Appends ftyp + moov to `out`.
bool write_init_segment(const VideoTrackConfig& config, Bytes& out, std::string* error = nullptr);

}  // namespace wr::mp4
