// box.cpp — Step C1.1: walking the box tree. See box.h for the format.

#include "mp4/box.h"

#include "core/bytes.h"

namespace wr::mp4 {

namespace {

// ---------------------------------------------------------------------------
// What the file does not say about itself: which types are full boxes, which
// contain boxes, and what they are for. One row per type we understand.
//
//   full       payload starts with version + flags
//   container  payload is a list of boxes ...
//   skip       ... after this many bytes of fixed fields
//   loose      see BoxInfo::loose
//
// The sample entries ('avc1', 'mp4a', ...) are the odd ones: a fixed block of
// fields first (78 bytes for video, 28 for audio: §12.1.3, §12.2.3), and only
// then child boxes such as 'avcC'.
// ---------------------------------------------------------------------------
#define F true   // full box
#define C true   // container
#define L true   // loose
const BoxInfo kBoxes[] = {
    // type             full   cont.  skip loose  meaning
    // ---- file level
    {fourcc("ftyp"), false, false, 0, false, "file type: which specifications (brands) this file follows"},
    {fourcc("styp"), false, false, 0, false, "segment type: the same statement for one media segment"},
    {fourcc("moov"), false, C, 0, false, "movie: describes every track; holds no media"},
    {fourcc("moof"), false, C, 0, false, "movie fragment: describes the samples in the mdat that follows"},
    {fourcc("mdat"), false, false, 0, false, "media data: the encoded frames themselves"},
    {fourcc("free"), false, false, 0, false, "free space (ignored)"},
    {fourcc("skip"), false, false, 0, false, "free space (ignored)"},
    {fourcc("wide"), false, false, 0, false, "QuickTime: room for a 64-bit size (ignored)"},
    {fourcc("sidx"), F, false, 0, false, "segment index: duration and byte range of what follows"},
    {fourcc("prft"), F, false, 0, false, "producer reference time: wall-clock time of a sample"},
    {fourcc("emsg"), F, false, 0, false, "event message"},
    {fourcc("mfra"), false, C, 0, false, "fragment random access: index of the fragments (end of file)"},
    {fourcc("tfra"), F, false, 0, false, "where each keyframe's fragment starts"},
    {fourcc("mfro"), F, false, 0, false, "size of the mfra box, so it can be found from the end of the file"},
    {fourcc("uuid"), false, false, 0, false, "private extension"},
    // ---- inside moov
    {fourcc("mvhd"), F, false, 0, false, "movie header: timescale and duration of the whole file"},
    {fourcc("iods"), F, false, 0, false, "MPEG-4 object descriptor (legacy)"},
    {fourcc("trak"), false, C, 0, false, "one track (video, audio, ...)"},
    {fourcc("tkhd"), F, false, 0, false, "track header: id, duration, picture size"},
    {fourcc("edts"), false, C, 0, false, "edits"},
    {fourcc("elst"), F, false, 0, false, "edit list: maps media time to presentation time"},
    {fourcc("mdia"), false, C, 0, false, "media: everything about this track's samples"},
    {fourcc("mdhd"), F, false, 0, false, "media header: this track's own timescale"},
    {fourcc("hdlr"), F, false, 0, false, "handler: what kind of track (vide, soun, meta)"},
    {fourcc("minf"), false, C, 0, false, "media information"},
    {fourcc("vmhd"), F, false, 0, false, "video media header"},
    {fourcc("smhd"), F, false, 0, false, "sound media header"},
    {fourcc("nmhd"), F, false, 0, false, "null media header (neither video nor sound)"},
    {fourcc("dinf"), false, C, 0, false, "data information: where the media bytes are"},
    {fourcc("dref"), F, C, 4, false, "data references"},
    {fourcc("url "), F, false, 0, false, "data reference: flag 1 = the media is in this same file"},
    {fourcc("stbl"), false, C, 0, false, "sample table: where each frame is and when it plays"},
    {fourcc("stsd"), F, C, 4, false, "sample descriptions: the codec and its setup"},
    {fourcc("stts"), F, false, 0, false, "sample times: the duration of each sample"},
    {fourcc("ctts"), F, false, 0, false, "composition offsets: display time minus decode time (B-frames)"},
    {fourcc("stss"), F, false, 0, false, "sync samples: which samples are keyframes"},
    {fourcc("stsc"), F, false, 0, false, "sample-to-chunk: how samples are grouped into chunks"},
    {fourcc("stsz"), F, false, 0, false, "sample sizes"},
    {fourcc("stco"), F, false, 0, false, "chunk offsets (32-bit): where each chunk starts in the file"},
    {fourcc("co64"), F, false, 0, false, "chunk offsets (64-bit)"},
    {fourcc("sdtp"), F, false, 0, false, "sample dependencies: which samples others depend on"},
    {fourcc("sgpd"), F, false, 0, false, "sample group description"},
    {fourcc("sbgp"), F, false, 0, false, "sample-to-group"},
    // ---- sample entries (children of stsd) and their setup boxes
    {fourcc("avc1"), false, C, 78, L, "H.264 video; parameter sets (SPS, PPS) are stored here only"},
    {fourcc("avc3"), false, C, 78, L, "H.264 video; parameter sets may also come inside the stream"},
    {fourcc("hvc1"), false, C, 78, L, "H.265 video"},
    {fourcc("hev1"), false, C, 78, L, "H.265 video; parameter sets may also come inside the stream"},
    {fourcc("encv"), false, C, 78, L, "encrypted video"},
    {fourcc("avcC"), false, false, 0, false, "H.264 decoder setup: profile, level, SPS, PPS"},
    {fourcc("hvcC"), false, false, 0, false, "H.265 decoder setup"},
    {fourcc("mp4a"), false, C, 28, L, "MPEG-4 audio (AAC)"},
    {fourcc("Opus"), false, C, 28, L, "Opus audio"},
    {fourcc("enca"), false, C, 28, L, "encrypted audio"},
    {fourcc("esds"), F, false, 0, false, "MPEG-4 decoder setup"},
    {fourcc("dOps"), false, false, 0, false, "Opus decoder setup"},
    {fourcc("btrt"), false, false, 0, false, "bitrate: buffer size, maximum, average"},
    {fourcc("pasp"), false, false, 0, false, "pixel aspect ratio"},
    {fourcc("colr"), false, false, 0, false, "colour information"},
    // ---- fragments
    {fourcc("mvex"), false, C, 0, false, "movie extends: this file continues in fragments (moof)"},
    {fourcc("mehd"), F, false, 0, false, "movie extends header: total duration, if known"},
    {fourcc("trex"), F, false, 0, false, "track extends: default values for samples in fragments"},
    {fourcc("mfhd"), F, false, 0, false, "fragment header: sequence number"},
    {fourcc("traf"), false, C, 0, false, "track fragment: one track's part of this fragment"},
    {fourcc("tfhd"), F, false, 0, false, "track fragment header: track id and defaults"},
    {fourcc("tfdt"), F, false, 0, false, "decode time of this fragment's first sample"},
    {fourcc("trun"), F, false, 0, false, "track run: one row per sample (duration, size, flags)"},
    // ---- metadata
    {fourcc("udta"), false, C, 0, L, "user data"},
    {fourcc("meta"), F, C, 0, L, "metadata"},
    {fourcc("ilst"), false, C, 0, L, "metadata items"},
};
#undef F
#undef C
#undef L

constexpr uint32_t kUuid = fourcc("uuid");

// A tree deeper than this is not a media file, it is an attack on our stack
// (the ESP32's stack is a few kilobytes). Real files stay below 10.
constexpr int kMaxDepth = 16;

// The raw facts of one box header.
struct Header {
  uint32_t type = 0;
  uint64_t size = 0;      // whole box
  uint32_t header = 0;    // bytes before the payload
  bool to_end = false;
};

// Read the header of the box that starts at p, with `avail` bytes left in its
// parent (or in the file). Every size rule of §4.2 is checked here, once.
bool read_header(const uint8_t* p, size_t avail, bool top_level, Header& h, std::string* why) {
  auto fail = [&](const std::string& text) {
    if (why) *why = text;
    return false;
  };
  if (avail < 8)
    return fail(std::to_string(avail) + " stray byte(s) where a box header (8 bytes) should start");

  ByteReader r(p, avail);
  uint32_t size32 = r.u32();
  h.type = r.u32();
  h.header = 8;
  h.to_end = false;

  if (size32 == 1) {
    // 64-bit size follows the type.
    if (avail < 16) return fail("box '" + fourcc_text(h.type) + "' announces a 64-bit size but the file ends");
    uint64_t high = r.u32(), low = r.u32();
    h.size = high << 32 | low;
    h.header = 16;
  } else if (size32 == 0) {
    // "To the end of the file" — meaningless inside another box.
    if (!top_level) return fail("box '" + fourcc_text(h.type) + "' has size 0 (to end of file) inside another box");
    h.size = avail;
    h.to_end = true;
  } else {
    h.size = size32;
  }

  if (h.type == kUuid) h.header += 16;  // the 16-byte extended type

  if (h.size < h.header)
    return fail("box '" + fourcc_text(h.type) + "' says size " + std::to_string(h.size) +
                ", smaller than its own header (" + std::to_string(h.header) + ")");
  if (h.size > avail)
    return fail("box '" + fourcc_text(h.type) + "' says size " + std::to_string(h.size) + " but only " +
                std::to_string(avail) + " byte(s) remain");
  return true;
}

// Do the n bytes at p divide exactly into boxes? Used for `loose` containers
// before we commit to treating their payload as a box list.
bool tiles(const uint8_t* p, size_t n) {
  size_t pos = 0;
  while (pos < n) {
    Header h;
    if (!read_header(p + pos, n - pos, false, h, nullptr)) return false;
    pos += size_t(h.size);  // h.size <= n - pos was checked: fits in size_t
  }
  return true;
}

struct Walker {
  const Visitor& visit;
  std::string* error;

  bool fail(uint64_t offset, const std::string& text) {
    if (error) *error = "at offset " + std::to_string(offset) + ": " + text;
    return false;
  }

  // The n bytes at p are a list of boxes; `offset` is where p sits in the file.
  bool list(const uint8_t* p, size_t n, uint64_t offset, int depth) {
    size_t pos = 0;
    while (pos < n) {
      Header h;
      std::string why;
      if (!read_header(p + pos, n - pos, depth == 0, h, &why)) return fail(offset + pos, why);

      Box b;
      b.type = h.type;
      b.offset = offset + pos;
      b.size = h.size;
      b.header_size = h.header;
      b.depth = depth;
      b.to_end = h.to_end;
      b.info = box_info(h.type);
      b.payload = p + pos + h.header;
      b.payload_size = size_t(h.size) - h.header;

      if (b.info && b.info->full) {
        if (b.payload_size < 4)
          return fail(b.offset, "full box '" + fourcc_text(b.type) + "' is too short for version + flags");
        ByteReader r(b.payload, 4);
        // One u32: the top byte is the version, the lower three are the flags.
        uint32_t version_and_flags = r.u32();
        b.version = uint8_t(version_and_flags >> 24);
        b.flags = version_and_flags & 0x00ffffff;
        b.payload += 4;
        b.payload_size -= 4;
      }

      // Children start after the fixed fields, if this type has any.
      const uint8_t* children = nullptr;
      size_t children_size = 0;
      if (b.info && b.info->container) {
        if (b.payload_size >= b.info->skip) {
          children = b.payload + b.info->skip;
          children_size = b.payload_size - b.info->skip;
          b.has_children = !b.info->loose || tiles(children, children_size);
        } else if (!b.info->loose) {
          return fail(b.offset, "box '" + fourcc_text(b.type) + "' is too short for its fixed fields");
        }
      }

      visit(b);

      if (b.has_children) {
        if (depth + 1 >= kMaxDepth) return fail(b.offset, "boxes nested too deep");
        if (!list(children, children_size, b.offset + uint64_t(children - (p + pos)), depth + 1)) return false;
      }
      pos += size_t(h.size);
    }
    return true;
  }
};

}  // namespace

std::string fourcc_text(uint32_t type) {
  std::string s(4, '?');
  for (int i = 0; i < 4; i++) {
    uint8_t c = uint8_t(type >> (24 - 8 * i));
    if (c >= 0x20 && c < 0x7f) s[size_t(i)] = char(c);
  }
  return s;
}

const BoxInfo* box_info(uint32_t type) {
  for (const BoxInfo& info : kBoxes)
    if (info.type == type) return &info;
  return nullptr;
}

bool walk(const uint8_t* data, size_t size, const Visitor& visit, std::string* error) {
  Walker w{visit, error};
  return w.list(data, size, 0, 0);
}

std::optional<FileType> read_file_type(const Box& box) {
  if (box.type != fourcc("ftyp") && box.type != fourcc("styp")) return std::nullopt;
  // major_brand(4) minor_version(4) then compatible_brands, 4 bytes each, to the end of the box.
  if (box.payload_size < 8 || box.payload_size % 4 != 0) return std::nullopt;
  ByteReader r(box.payload, box.payload_size);
  FileType ft;
  ft.major_brand = r.u32();
  ft.minor_version = r.u32();
  while (!r.empty()) ft.compatible.push_back(r.u32());
  return ft;
}

}  // namespace wr::mp4
