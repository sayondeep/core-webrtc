// ESP32 implementation of test_data(): files from tests/data are linked into
// the firmware by EMBED_FILES (see CMakeLists.txt, which also generates the
// table below from its list of files — add a file there, not here).

#include <cstring>

#include "test_data.h"

struct EmbeddedFile {
  const char* name;
  const char* start;
  const char* end;
};

#include "test_data_table.inc"  // kFiles[]

std::string test_data(const char* name) {
  for (const EmbeddedFile& f : kFiles)
    if (std::strcmp(name, f.name) == 0) return std::string(f.start, f.end);
  return "";
}
