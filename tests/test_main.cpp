#include <exception>

#include "test.h"

int main() {
  int failed_tests = 0;
  for (auto& c : test::registry()) {
    int before = test::failures();
    try {
      c.fn();
    } catch (const std::exception& e) {
      std::printf("    EXCEPTION: %s\n", e.what());
      test::failures()++;
    }
    bool ok = test::failures() == before;
    if (!ok) failed_tests++;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", c.name);
  }
  std::printf("\n%zu tests, %d failed\n", test::registry().size(), failed_tests);
  return failed_tests == 0 ? 0 : 1;
}
