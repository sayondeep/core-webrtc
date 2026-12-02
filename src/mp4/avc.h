// avc.h — Step C1.2: how H.264 is stored inside MP4 (ISO/IEC 14496-15).
//
// An H.264 encoder produces NAL UNITS: small packets, each starting with a
// one-byte header whose low 5 bits say what it is (7 = SPS, 8 = PPS,
// 5 = keyframe slice, 1 = ordinary slice, 6 = extra info). Track A's Step 27
// takes them apart; here we only need to move them around.
//
// There are two ways to tell where one NAL unit ends and the next begins:
//
//   Annex B (a raw .h264 file, what an encoder like the P4's emits):
//     00 00 00 01 <NAL> 00 00 00 01 <NAL> ...
//     a START CODE before each unit; a reader scans for it.
//
//   MP4 ("AVCC" format, what goes into an mdat):
//     <length><NAL> <length><NAL> ...
//     a LENGTH before each unit (usually 4 bytes); a reader jumps.
//
// MP4 picked lengths because a reader never has to scan, and no NAL byte
// pattern can be mistaken for a boundary.
//
// The parameter sets — SPS (picture size, profile, frame numbering) and PPS
// (coding options) — are needed before any picture can be decoded. In an
// 'avc1' track they are NOT in the samples: they sit once in the 'avcC' box
// of the description. A player reads avcC first, then the samples.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::mp4 {

// The contents of an 'avcC' box: "AVCDecoderConfigurationRecord" (14496-15 §5.3.3).
//
//   u8   configurationVersion = 1
//   u8   AVCProfileIndication      } the same three bytes as SPS bytes 1–3,
//   u8   profile_compatibility     } and as SDP's profile-level-id
//   u8   AVCLevelIndication        }
//   u8   111111 + lengthSizeMinusOne (2 bits)    -> 1, 2 or 4-byte lengths
//   u8   111   + numOfSequenceParameterSets (5 bits)
//        { u16 length, SPS bytes } * n
//   u8   numOfPictureParameterSets
//        { u16 length, PPS bytes } * n
//   (High profiles may append chroma / bit-depth fields; we do not need them.)
struct AvcConfig {
  uint8_t profile = 0;        // 66 Baseline, 77 Main, 100 High
  uint8_t compatibility = 0;  // constraint flags
  uint8_t level = 0;          // 31 means level 3.1
  uint8_t length_size = 4;    // bytes before each NAL unit in a sample
  std::vector<Bytes> sps;
  std::vector<Bytes> pps;
};
std::optional<AvcConfig> read_avc_config(const uint8_t* data, size_t size, std::string* error = nullptr);

// "avc1.42E01F" — the codec string players, HLS and DASH use (RFC 6381):
// 'avc1.' + the three bytes above in hex.
std::string codec_string(const AvcConfig& config);

// One sample (one frame) from an mdat, length-prefixed, appended to `out` as
// Annex B. With `parameter_sets` the SPS and PPS go in front, so a decoder can
// start at this frame — do that before every keyframe.
// `nal_types` (optional) receives the type of each NAL unit copied.
// Returns false if the lengths do not exactly fill the sample.
bool append_annex_b(const AvcConfig& config, const uint8_t* sample, size_t size, bool parameter_sets, Bytes& out,
                    std::vector<uint8_t>* nal_types = nullptr);

// ---------------------------------------------------------------------------
// The other direction (Step C1.9): from the encoder to an mdat.
// ---------------------------------------------------------------------------

// One NAL unit inside an Annex-B buffer (no start code; points into the buffer).
struct Nal {
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint8_t type() const { return data[0] & 0x1f; }
};

// Cut an Annex-B buffer at its start codes (00 00 01, or 00 00 00 01).
// Finding the boundaries needs no knowledge of what is inside the units — that
// is Track A's Step 27. Zero bytes after a unit belong to the next start code.
std::vector<Nal> split_annex_b(const uint8_t* data, size_t size);

// What one frame from the encoder contained.
struct FrameNals {
  bool keyframe = false;  // an IDR slice (type 5) is in it
  bool picture = false;   // a slice (type 1 or 5) is in it: without one it is not a frame
  Bytes sps, pps;         // filled when the frame carries them (encoders send them with keyframes)
};

// One frame from the encoder (Annex B) -> one MP4 sample: a 4-byte length
// before every NAL unit. SPS and PPS are NOT copied into the sample — in an
// 'avc1' track they live in avcC only — but handed back in `found`, which is
// how the recorder learns them for the init segment.
// Returns false if the buffer holds no NAL unit at all.
bool annex_b_to_sample(const uint8_t* data, size_t size, Bytes& sample, FrameNals* found = nullptr);

}  // namespace wr::mp4
