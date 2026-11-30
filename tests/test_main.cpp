// No try/catch: the stack builds with -fno-exceptions (ESP-IDF default).

#include "test.h"

int main() { return test::run_all() == 0 ? 0 : 1; }
