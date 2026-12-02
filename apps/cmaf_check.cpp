// cmaf_check — Step C1.5: does this fragmented MP4 follow the CMAF rules?
//
//   ./build-pushav/cmaf_check recording.mp4                 one file: header + fragments
//   ./build-pushav/cmaf_check init.mp4 seg_1.m4s seg_2.m4s  the pieces, in order
//
// Several files are checked as one: glued together, a CMAF header and its
// segments must be a valid fragmented MP4. Prints one line per rule:
//
//   ok    the rule holds
//   FAIL  a CMAF rule is broken (where, and the values)
//   note  legal, worth knowing
//
// Exit code 1 if any rule fails. The rules are explained in src/mp4/cmaf.h.

#include <cstdio>
#include <string>
#include <vector>

#include "mp4/cmaf.h"

using namespace wr;

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: cmaf_check <header-or-whole-file> [segment ...]\n");
    return 2;
  }
  std::vector<uint8_t> all;
  for (int i = 1; i < argc; i++) {
    std::FILE* f = std::fopen(argv[i], "rb");
    if (!f) {
      std::fprintf(stderr, "cannot open %s\n", argv[i]);
      return 2;
    }
    size_t before = all.size(), n;
    uint8_t buf[65536];
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) all.insert(all.end(), buf, buf + n);
    std::fclose(f);
    std::printf("%-40s %8zu bytes  (at %zu)\n", argv[i], all.size() - before, before);
  }

  std::string error;
  auto report = mp4::check_cmaf(all.data(), all.size(), &error);
  if (!report) {
    std::fprintf(stderr, "not a readable fragmented MP4: %s\n", error.c_str());
    return 1;
  }
  std::printf("\n");
  for (const mp4::CmafFinding& f : report->findings) {
    const char* mark = f.verdict == mp4::Verdict::pass ? "ok  " : f.verdict == mp4::Verdict::fail ? "FAIL" : "note";
    std::printf("%s  %-62s %s\n", mark, f.rule.c_str(), f.detail.c_str());
  }
  size_t failures = report->failures();
  std::printf("\n%s\n", failures == 0 ? "a CMAF track: every checked rule holds"
                                      : (std::to_string(failures) + " rule(s) broken: not a CMAF track").c_str());
  return failures == 0 ? 0 : 1;
}
