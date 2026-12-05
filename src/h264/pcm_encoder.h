// h264/pcm_encoder.h — our own H.264 encoder, the smallest legal one (Step 28).
//
// An encoder does not have to compress well; it has to write a stream every
// decoder accepts. The simplest tool the standard offers is the I_PCM
// macroblock: "here are this block's 384 samples, raw" (256 Y, 64 U, 64 V).
// No transform, no prediction, no CAVLC tables. So this encoder writes only
// the STRUCTURE (Steps 26-27 in reverse) around raw pixels:
//
//   SPS  Constrained Baseline, size in macroblocks + cropping, frame rate (VUI)
//   PPS  CAVLC, QP 26, deblocking may be switched off per slice
//   IDR  slice header, then per macroblock: mb_type ue(25) = I_PCM,
//        zero bits to the next byte, 384 raw bytes; then the trailing bits
//
// and, between keyframes, P-FRAMES OF SKIPPED MACROBLOCKS: "the next 37
// macroblocks did not change" is one number (mb_skip_run, ue(v)); a skipped
// macroblock is copied from the previous frame (its predicted motion vector
// is 0 here, see pcm_encoder.cpp). Changed macroblocks are sent as I_PCM
// again (mb_type 30 in a P slice: the intra types come after P's five).
// On a picture where little moves, that is most of real compression's
// effect with none of its machinery.
//
// LOSSLESS: what is sent is the pixels themselves, and a skipped block is an
// exact copy, so a decoder rebuilds the input bit for bit. The deblocking
// filter is switched off in every slice so it cannot touch the pixels. That
// makes this encoder a strict test of every bit it writes: decode its output
// with ffmpeg and compare bytes.
//
// The price: an I_PCM frame is as big as the raw frame (1.5 bytes per pixel,
// 640x360 = 345 600 bytes). Fine for files, tests and a small video over
// WebRTC; the P4's hardware encoder makes the real stream (~200 times smaller).

#pragma once

#include <cstdint>
#include <string>

#include "core/bytes.h"
#include "h264/pps.h"
#include "h264/sps.h"

namespace wr::h264 {

// One YUV 4:2:0 picture as three planes (no dependency on video::Frame).
struct Picture {
  int width = 0, height = 0;  // even
  const uint8_t* y = nullptr;
  const uint8_t* u = nullptr;
  const uint8_t* v = nullptr;
  int stride_y = 0, stride_uv = 0;  // bytes per row
};

// Writers for parameter sets: the reverse of parse_sps() / parse_pps(), for
// the fields a Baseline-family stream uses (not the High-profile ones, nor
// HRD parameters or scaling lists). Each returns the RBSP (header byte and
// emulation prevention not included).
Bytes write_sps(const Sps& s);
Bytes write_pps(const Pps& p);

// A NAL unit as it goes into an Annex-B stream: 00 00 00 01, header byte
// (ref_idc, type), escaped payload.
Bytes annex_b_unit(int ref_idc, int type, const Bytes& rbsp);

// The lowest level (Table A-1) that allows this size at this frame rate when
// every macroblock is I_PCM (the bitrate cap decides for raw video). 0 if none
// does: then the stream breaks every level's limit (decoders usually play it).
int level_for(int width, int height, double fps);

struct EncoderConfig {
  int width = 0, height = 0;  // even, at most 16384
  int fps_num = 30, fps_den = 1;
  int keyframe_interval = 30;  // an IDR every N frames (1 = all IDR)
  bool skip_unchanged = true;  // false: every frame I_PCM in full
};

struct FrameInfo {
  bool idr = false;
  int macroblocks = 0, coded = 0, skipped = 0;
  size_t bytes = 0;  // of this access unit, start codes included
};

class PcmEncoder {
 public:
  // Check ok() before encoding: odd or zero sizes are refused.
  explicit PcmEncoder(const EncoderConfig& config);
  bool ok() const { return error_.empty(); }
  const std::string& error() const { return error_; }

  // One picture -> one access unit, Annex B. A keyframe carries SPS + PPS in
  // front, so a decoder (or a late viewer) can start there.
  Bytes encode(const Picture& pic, bool force_keyframe = false);
  const FrameInfo& last() const { return last_; }

  const Sps& sps() const { return sps_; }
  const Pps& pps() const { return pps_; }

 private:
  bool unchanged(const Picture& pic, int mbx, int mby) const;
  void remember(const Picture& pic);

  EncoderConfig config_;
  std::string error_;
  Sps sps_;
  Pps pps_;
  Bytes sps_unit_, pps_unit_;
  int frames_since_idr_ = -1;
  int idr_pic_id_ = 0;
  Bytes prev_y_, prev_u_, prev_v_;  // the previous picture = what the decoder has (lossless)
  FrameInfo last_;
};

}  // namespace wr::h264
