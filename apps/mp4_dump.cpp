// mp4_dump — Step C1.1: print the box tree of an MP4 file.
//
//   ./build/mp4_dump tests/data/chrome_fragmented.mp4     recorded by Chrome (web/record.html)
//   ./build/mp4_dump some_video.mp4                       any MP4 or MOV file
//
// Reading the two side by side is the exercise. A classic MP4 has ONE table
// for the whole file (moov ... stbl) and one big mdat: nobody can play it, or
// even finish writing it, before the recording is over. A fragmented MP4 has
// a short moov that only describes the tracks, then the media in small
// self-contained pieces: moof (a table for a second or two) + mdat, repeated.
// That second layout is what a camera uploads.

#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

#include "mp4/box.h"

using namespace wr;

// The whole file in memory. Fine for a learning tool; the camera will never
// read MP4, it only writes it, piece by piece.
static bool read_file(const char* path, std::vector<uint8_t>& out) {
  std::FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
  std::fclose(f);
  return true;
}

static std::string brands(const mp4::FileType& ft) {
  std::string s = "major '" + mp4::fourcc_text(ft.major_brand) + "', compatible:";
  for (uint32_t b : ft.compatible) s += " " + mp4::fourcc_text(b);
  return s;
}

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: mp4_dump <file.mp4>\n");
    return 2;
  }
  std::vector<uint8_t> file;
  if (!read_file(argv[1], file)) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  std::printf("%s: %zu bytes\n\n", argv[1], file.size());
  std::printf("%10s %10s  %s\n", "offset", "size", "box");

  // Collected while walking, for the summary at the end.
  uint64_t media_bytes = 0;  // payload of every mdat
  int fragments = 0, tracks = 0, unknown = 0;
  bool has_moov = false, extends = false;

  std::string error;
  bool ok = mp4::walk(
      file.data(), file.size(),
      [&](const mp4::Box& b) {
        // "    mvhd v1" — indented by depth; full boxes show their version, and flags if any are set.
        std::string name(size_t(b.depth) * 2, ' ');
        name += mp4::fourcc_text(b.type);
        if (b.info && b.info->full) {
          name += " v" + std::to_string(b.version);
          if (b.flags) {
            char flags[16];
            std::snprintf(flags, sizeof flags, " f=%" PRIx32, b.flags);
            name += flags;
          }
        }

        std::string note = b.info ? b.info->meaning : "(unknown type: skipped)";
        if (b.header_size >= 16 && b.type != mp4::fourcc("uuid")) note += "  [64-bit size]";
        if (b.to_end) note += "  [size 0: runs to the end of the file]";
        if (b.info && b.info->container && !b.has_children) note += "  [contents not understood: skipped]";

        std::printf("%10" PRIu64 " %10" PRIu64 "  %-22s %s\n", b.offset, b.size, name.c_str(), note.c_str());
        if (auto ft = mp4::read_file_type(b))
          std::printf("%10s %10s  %-22s   %s\n", "", "", "", brands(*ft).c_str());

        if (b.type == mp4::fourcc("mdat")) media_bytes += b.payload_size;
        if (b.type == mp4::fourcc("moof")) fragments++;
        if (b.type == mp4::fourcc("trak")) tracks++;
        if (b.type == mp4::fourcc("moov")) has_moov = true;
        if (b.type == mp4::fourcc("mvex")) extends = true;
        if (!b.info) unknown++;
      },
      &error);

  if (!ok) {
    std::printf("\nMALFORMED %s\n", error.c_str());
    return 1;
  }

  // What kind of file is it? The box types alone answer that.
  const char* layout = fragments > 0 && has_moov ? "fragmented MP4: a short description (moov), then the media in pieces (moof + mdat)"
                     : fragments > 0             ? "media segment(s) only: no moov here, the description is in a separate init segment"
                     : extends                   ? "init segment: describes the tracks and promises fragments (mvex), holds no media"
                     : has_moov                  ? "classic MP4: one table (moov) for the whole file, one block of media (mdat)"
                                                 : "no moov and no moof: not a playable MP4 on its own";
  std::printf("\nlayout     %s\n", layout);
  std::printf("tracks     %d\n", tracks);
  if (fragments) std::printf("fragments  %d\n", fragments);
  if (!file.empty()) {
    uint64_t overhead = file.size() - media_bytes;
    std::printf("bytes      media (mdat payload) %" PRIu64 " (%.1f %%), boxes around it %" PRIu64 " (%.1f %%)\n", media_bytes,
                100.0 * double(media_bytes) / double(file.size()), overhead,
                100.0 * double(overhead) / double(file.size()));
  }
  if (unknown) std::printf("unknown    %d box(es) of a type this tool does not know\n", unknown);
  return 0;
}
