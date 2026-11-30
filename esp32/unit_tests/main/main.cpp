// main.cpp — run every desktop unit test on the ESP32-P4.

#include <cstdio>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "test.h"

extern "C" void app_main() {
  std::printf("\n=== WebRTC stack unit tests on the ESP32-P4 ===\n\n");
  size_t heap_before = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);

  int failed = test::run_all();

  // Leak check and stack head-room: cheap numbers that catch surprises early.
  size_t heap_after = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
  UBaseType_t stack_left = uxTaskGetStackHighWaterMark(nullptr);
  std::printf("heap: %u bytes free before, %u after; main task stack never went below %u bytes free\n",
              unsigned(heap_before), unsigned(heap_after), unsigned(stack_left));
  std::printf("UNIT TESTS DONE: %d failed\n", failed);
}
