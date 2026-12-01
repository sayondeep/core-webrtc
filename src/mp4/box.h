// box.h — Step C1.1: reading the box structure of an MP4 file.
//
// An MP4 file (ISO Base Media File Format, ISO/IEC 14496-12) is nothing but
// BOXES, back to back. A box is a length, a four-character type, and a payload:
//
//      0               4               8
//      +---------------+---------------+------------------------+
//      |  size (u32)   |  type (4 chr) |  payload ...           |
//      +---------------+---------------+------------------------+
//      |<------------------- size bytes ----------------------->|
//
// All integers are big-endian, like every network protocol we have met.
// The payload of some boxes is again a list of boxes — that makes a tree:
//
//      ftyp                      what kind of file this is
//      moov                      the description: tracks, codecs, timing
//        trak
//          mdia
//            ...
//      mdat                      the media bytes themselves
//
// Three things the 8-byte header cannot say, and how the format solves them
// (§4.2 of the standard):
//
//   1. A box larger than 4 GB:  size == 1 means "the real size is in the next
//      8 bytes" (a 64-bit `largesize`). The header is then 16 bytes long.
//   2. A box whose length is not known when writing starts (a recording!):
//      size == 0 means "this box runs to the end of the file". Only the last
//      box of a file may do that.
//   3. A private box type:  type 'uuid' is followed by a 16-byte identifier.
//
// And one thing the format does NOT say at all: whether a payload is a list
// of boxes or plain data. A reader has to KNOW that 'moov' contains boxes and
// 'mdat' does not. An unknown type must be treated as opaque and skipped —
// which is exactly what lets old players survive files with new boxes in them.
//
// Many boxes are "full boxes": their payload starts with a version (1 byte)
// and flags (3 bytes). Again the type decides; nothing in the header marks it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace wr::mp4 {

// A box type is four characters packed into 32 bits, first character in the
// highest byte:  fourcc("moov") == 0x6d6f6f76.  Comparing types is then one
// integer comparison.
constexpr uint32_t fourcc(const char (&s)[5]) {
  return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 |
         uint32_t(uint8_t(s[2])) << 8 | uint32_t(uint8_t(s[3]));
}

// Back to text for printing. Bytes that are not printable ASCII become '?'
// (old QuickTime types start with 0xA9, the copyright sign).
std::string fourcc_text(uint32_t type);

// What we know about a box type — the knowledge the file itself does not carry.
struct BoxInfo {
  uint32_t type;
  bool full;            // payload starts with version (8 bits) + flags (24 bits)
  bool container;       // payload is a list of boxes
  uint16_t skip;        // fixed fields between the header and the first child box
  bool loose;           // writers disagree about its inside (QuickTime vs ISO):
                        // if the payload does not parse as boxes, treat it as opaque
  const char* meaning;  // one line for humans
};

// nullptr for a type we do not know: such a box is opaque.
const BoxInfo* box_info(uint32_t type);

// One box as found in the input.
struct Box {
  uint32_t type = 0;
  uint64_t offset = 0;       // of the box's first byte, from the start of the input
  uint64_t size = 0;         // the whole box: header + payload
  uint32_t header_size = 0;  // 8; 16 with a 64-bit size; +16 for 'uuid'
  int depth = 0;             // 0 = top level
  bool to_end = false;       // size field was 0: "runs to the end of the file"

  // Full boxes only (info->full): the first four payload bytes, already read.
  uint8_t version = 0;
  uint32_t flags = 0;

  const BoxInfo* info = nullptr;  // nullptr: unknown type
  bool has_children = false;      // the walk goes into this box next

  // Everything after the header (for a full box: after version + flags too).
  // Points into the caller's buffer; valid as long as that buffer is.
  const uint8_t* payload = nullptr;
  size_t payload_size = 0;
};

// Walk all boxes, depth first: a box is visited before its children, children
// in file order. Returns false at the first malformed box and says why in
// *error; boxes seen before it have already been visited.
//
// The input is untrusted (a file from anywhere, later an upload): every size
// is checked against the bytes that are really there before it is used.
using Visitor = std::function<void(const Box&)>;
bool walk(const uint8_t* data, size_t size, const Visitor& visit, std::string* error = nullptr);

// 'ftyp' (start of a file) and 'styp' (start of a media segment) share one
// layout (§4.3): which specification the file follows, as a list of BRANDS.
// A player reads the brands to decide whether it can play the file at all.
struct FileType {
  uint32_t major_brand = 0;         // "the best use of this file"
  uint32_t minor_version = 0;       // informative only
  std::vector<uint32_t> compatible; // every specification the file conforms to
};
std::optional<FileType> read_file_type(const Box& box);

}  // namespace wr::mp4
