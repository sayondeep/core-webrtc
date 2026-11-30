// test.h — a ~40-line test framework, so we don't need gtest.
//
//   TEST(my_test) { CHECK(1 + 1 == 2); CHECK_EQ(to_hex(x), "abcd"); }
//
// Tests self-register at static-initialisation time; test_main.cpp runs them all.

#pragma once

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace test {

struct Case {
  const char* name;
  std::function<void()> fn;
};

inline std::vector<Case>& registry() {
  static std::vector<Case> r;
  return r;
}

inline int& failures() {
  static int f = 0;
  return f;
}

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, fn}); }
};

inline std::string str(const std::string& s) { return "\"" + s + "\""; }
inline std::string str(const char* s) { return str(std::string(s)); }
template <class T>
std::string str(const T& v) {
  return std::to_string(v);
}

// Run every registered test; returns the number that failed.
// Used by tests/test_main.cpp (desktop) and esp32/unit_tests (on the board).
inline int run_all() {
  int failed_tests = 0;
  for (auto& c : registry()) {
    int before = failures();
    c.fn();
    bool ok = failures() == before;
    if (!ok) failed_tests++;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", c.name);
  }
  std::printf("\n%zu tests, %d failed\n", registry().size(), failed_tests);
  return failed_tests;
}

}  // namespace test

#define TEST(name)                                          \
  static void name();                                       \
  static test::Registrar registrar_##name(#name, name);     \
  static void name()

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      test::failures()++;                                                    \
    }                                                                        \
  } while (0)

#define CHECK_EQ(actual, expected)                                           \
  do {                                                                       \
    auto&& a_ = (actual);                                                    \
    auto&& e_ = (expected);                                                  \
    if (!(a_ == e_)) {                                                       \
      std::printf("    FAIL %s:%d: %s\n      got:      %s\n      expected: %s\n", \
                  __FILE__, __LINE__, #actual, test::str(a_).c_str(),        \
                  test::str(e_).c_str());                                    \
      test::failures()++;                                                    \
    }                                                                        \
  } while (0)
