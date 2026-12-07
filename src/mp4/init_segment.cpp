// init_segment.cpp — Step C1.8: ftyp + moov for one H.264 track. See init_segment.h.
//
// Field by field, in the order of ISO/IEC 14496-12 (§8.2–8.8) and 14496-15 (§5.3–5.4).

#include "mp4/init_segment.h"

#include "h264/nal.h"
#include "mp4/avc.h"
#include "mp4/box_writer.h"

namespace wr::mp4 {

namespace {

bool fail(std::string* error, const std::string& text) {
  if (error) *error = text;
  return false;
}

// The 3x3 matrix that maps the picture to the screen, as 16.16 (and 2.30)
// fixed-point numbers. This one means "unchanged": no rotation, no scaling.
void identity_matrix(BoxWriter& w) {
  const uint32_t m[9] = {0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000};
  for (uint32_t v : m) w.u32(v);
}

}  // namespace

std::optional<h264::Sps> read_sps(const Bytes& sps, std::string* error) {
  // NAL header: 1 bit forbidden (0), 2 bits ref_idc, 5 bits type. SPS = 7.
  if (sps.size() < 4 || (sps[0] & 0x9f) != 7)
    return fail(error, "not an SPS (NAL type 7, without start code)"), std::nullopt;
  // The parser reads the RBSP: the bytes after the header, with the 0x03 the
  // encoder inserted after every 00 00 removed again ("emulation prevention").
  std::string why;
  Bytes rbsp = h264::unescape_rbsp(sps.data() + 1, sps.size() - 1);
  std::optional<h264::Sps> parsed = h264::parse_sps(rbsp, &why);
  if (!parsed) return fail(error, "SPS: " + why), std::nullopt;
  return parsed;
}

bool write_avc_config(const Bytes& sps, const Bytes& pps, Bytes& out, std::string* error) {
  std::optional<h264::Sps> s = read_sps(sps, error);
  if (!s) return false;
  if (pps.empty() || (pps[0] & 0x9f) != 8) return fail(error, "not a PPS (NAL type 8, without start code)");
  if (sps.size() > 0xffff || pps.size() > 0xffff) return fail(error, "parameter set longer than 65535 bytes");

  out.push_back(1);        // configurationVersion
  out.push_back(sps[1]);   // AVCProfileIndication   } the three bytes after the SPS's
  out.push_back(sps[2]);   // profile_compatibility  } NAL header, copied: they are
  out.push_back(sps[3]);   // AVCLevelIndication     } what "avc1.PPCCLL" shows
  out.push_back(0xfc | 3); // 6 reserved bits (1), lengthSizeMinusOne = 3: 4-byte NAL lengths
  out.push_back(0xe0 | 1); // 3 reserved bits (1), number of SPS = 1
  out.push_back(uint8_t(sps.size() >> 8));
  out.push_back(uint8_t(sps.size()));
  out.insert(out.end(), sps.begin(), sps.end());
  out.push_back(1);        // number of PPS
  out.push_back(uint8_t(pps.size() >> 8));
  out.push_back(uint8_t(pps.size()));
  out.insert(out.end(), pps.begin(), pps.end());

  // High profiles: four more bytes, copied out of the parsed SPS.
  // h264_high_1080p (4:2:0, 8 bit) -> fd f8 f8 00; 4:2:2 at 10 bit -> fe fa fa 00.
  if (avc_profile_has_high_fields(sps[1])) {
    if (s->bit_depth_luma < 8 || s->bit_depth_luma > 15 || s->bit_depth_chroma < 8 || s->bit_depth_chroma > 15)
      return fail(error, "SPS bit depth outside 8..15");
    out.push_back(uint8_t(0xfc | (s->chroma_format_idc & 3)));       // 6 reserved bits (1), chroma_format
    out.push_back(uint8_t(0xf8 | (s->bit_depth_luma - 8)));          // 5 reserved bits (1), bit_depth_luma_minus8
    out.push_back(uint8_t(0xf8 | (s->bit_depth_chroma - 8)));        // 5 reserved bits (1), bit_depth_chroma_minus8
    out.push_back(0);                                                // numOfSequenceParameterSetExt
  }
  return true;
}

bool write_init_segment(const VideoTrackConfig& c, Bytes& out, std::string* error) {
  if (c.track_id == 0) return fail(error, "track id 0 is not allowed");
  if (c.timescale == 0) return fail(error, "timescale 0");
  if (c.max_bitrate && c.avg_bitrate > c.max_bitrate) return fail(error, "btrt: an average bitrate above the maximum");
  Bytes avcc;
  if (!write_avc_config(c.sps, c.pps, avcc, error)) return false;
  // The picture size: from the SPS (after cropping). A size given by the
  // caller is only a check.
  std::optional<h264::Sps> s = read_sps(c.sps, error);
  if (!s) return false;
  const int sps_width = s->width(), sps_height = s->height();
  if (sps_width <= 0 || sps_width > 0xffff || sps_height <= 0 || sps_height > 0xffff)
    return fail(error, "SPS picture size out of range");
  if ((c.width && c.width != sps_width) || (c.height && c.height != sps_height))
    return fail(error, "picture size " + std::to_string(c.width) + "x" + std::to_string(c.height) + " given, but the SPS says " +
                           std::to_string(sps_width) + "x" + std::to_string(sps_height));
  const uint16_t width = uint16_t(sps_width), height = uint16_t(sps_height);

  BoxWriter w(out);
  {
    // ---------------------------------------------------------------- ftyp
    auto ftyp = w.box("ftyp");
    w.type("iso6");  // major brand: ISO base media, 6th edition (fragments with tfdt, default-base-is-moof)
    w.u32(0);        // minor version
    w.type("iso6");  // compatible brands: every specification this file follows
    w.type("cmfc");  //   CMAF
  }
  {
    auto moov = w.box("moov");
    {
      // -------------------------------------------------------------- mvhd
      auto mvhd = w.full_box("mvhd", 0, 0);
      w.u32(0);            // creation_time    } seconds since 1904; 0 = not stated
      w.u32(0);            // modification_time}
      w.u32(c.timescale);  // the MOVIE's timescale (for mvhd/tkhd durations); the track has its own in mdhd
      w.u32(0);            // duration: 0, the media is in fragments
      w.u32(0x00010000);   // rate 1.0  (16.16 fixed point): normal speed
      w.u16(0x0100);       // volume 1.0 (8.8)
      w.zeros(2 + 8);      // reserved
      identity_matrix(w);
      w.zeros(24);         // pre_defined
      w.u32(c.track_id + 1);  // next_track_ID: a value no track uses
    }
    {
      auto trak = w.box("trak");
      {
        // ------------------------------------------------------------ tkhd
        // flags: 1 enabled | 2 in movie | 4 in preview
        auto tkhd = w.full_box("tkhd", 0, 7);
        w.u32(0);           // creation_time
        w.u32(0);           // modification_time
        w.u32(c.track_id);
        w.u32(0);           // reserved
        w.u32(0);           // duration
        w.zeros(8);         // reserved
        w.u16(0);           // layer: front
        w.u16(0);           // alternate_group
        w.u16(0);           // volume: 0 for video
        w.u16(0);           // reserved
        identity_matrix(w);
        w.u32(uint32_t(width) << 16);   // 16.16 fixed point
        w.u32(uint32_t(height) << 16);
      }
      {
        auto mdia = w.box("mdia");
        {
          // ---------------------------------------------------------- mdhd
          auto mdhd = w.full_box("mdhd", 0, 0);
          w.u32(0);            // creation_time
          w.u32(0);            // modification_time
          w.u32(c.timescale);  // THE TRACK'S CLOCK: every tfdt and sample duration counts in it
          w.u32(0);            // duration
          w.u16(0x55c4);       // language "und" (undetermined): three letters, 5 bits each, minus 0x60
          w.u16(0);            // pre_defined
        }
        {
          // ---------------------------------------------------------- hdlr
          auto hdlr = w.full_box("hdlr", 0, 0);
          w.u32(0);        // pre_defined
          w.type("vide");  // handler_type: a video track
          w.zeros(12);     // reserved
          const char name[] = "VideoHandler";  // for humans; ends with its 0 byte
          w.bytes(reinterpret_cast<const uint8_t*>(name), sizeof name);
        }
        {
          auto minf = w.box("minf");
          {
            auto vmhd = w.full_box("vmhd", 0, 1);  // flags 1: required to be set
            w.u16(0);    // graphicsmode: copy
            w.zeros(6);  // opcolor
          }
          {
            auto dinf = w.box("dinf");
            auto dref = w.full_box("dref", 0, 0);
            w.u32(1);  // entry_count
            auto url = w.full_box("url ", 0, 1);  // flags 1: the media is in this same file; no URL follows
          }
          {
            auto stbl = w.box("stbl");
            {
              // ------------------------------------------------------ stsd
              auto stsd = w.full_box("stsd", 0, 0);
              w.u32(1);  // entry_count: one sample description
              {
                // avc1 = a visual sample entry: 78 fixed bytes, then child boxes.
                // avc3: the same, with parameter sets allowed in the stream too.
                auto entry = c.avc3 ? w.box("avc3") : w.box("avc1");
                w.zeros(6);          // reserved
                w.u16(1);            // data_reference_index: the dref entry above
                w.zeros(16);         // pre_defined, reserved
                w.u16(width);        // picture size (cropped: what is shown)
                w.u16(height);
                w.u32(0x00480000);   // horizontal resolution 72 dpi (16.16)
                w.u32(0x00480000);   // vertical resolution
                w.u32(0);            // reserved
                w.u16(1);            // frame_count: one frame per sample
                w.zeros(32);         // compressorname: empty
                w.u16(0x0018);       // depth: 24-bit colour
                w.u16(0xffff);       // pre_defined = -1
                {
                  auto box = w.box("avcC");
                  w.bytes(avcc);
                }
                if (c.max_bitrate && c.avg_bitrate) {
                  // btrt (C1.15c): a plain box of three numbers.
                  auto btrt = w.box("btrt");
                  w.u32(c.buffer_size);  // bufferSizeDB
                  w.u32(c.max_bitrate);  // maxBitrate
                  w.u32(c.avg_bitrate);  // avgBitrate
                }
              }
            }
            // The classic tables (C1.2), all empty: a header and a count of 0.
            {
              auto stts = w.full_box("stts", 0, 0);
              w.u32(0);
            }
            {
              auto stsc = w.full_box("stsc", 0, 0);
              w.u32(0);
            }
            {
              auto stsz = w.full_box("stsz", 0, 0);
              w.u32(0);  // sample_size: 0 = sizes differ
              w.u32(0);  // sample_count
            }
            {
              auto stco = w.full_box("stco", 0, 0);
              w.u32(0);
            }
          }
        }
      }
    }
    {
      // -------------------------------------------------------------- mvex
      auto mvex = w.box("mvex");
      auto trex = w.full_box("trex", 0, 0);
      w.u32(c.track_id);
      w.u32(1);  // default_sample_description_index: the avc1 entry
      w.u32(0);  // default_sample_duration } every fragment states its own
      w.u32(0);  // default_sample_size     } (tfhd defaults or trun rows)
      w.u32(0);  // default_sample_flags    }
    }
  }
  return w.ok() || fail(error, "internal: boxes not balanced");
}

}  // namespace wr::mp4
