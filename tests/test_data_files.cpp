// Desktop implementation of test_data(): read tests/data/<name> from disk.

#include <cstdio>

#include "test_data.h"

std::string test_data(const char* name) {
  std::string path = std::string(WR_TEST_DATA) + "/" + name, out;
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}
