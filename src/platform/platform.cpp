#include "platform/platform.h"

#ifdef ESP_PLATFORM
// ---------------------------------------------------------------- ESP32 ----
#include "esp_random.h"
#include "esp_timer.h"

namespace wr::platform {

void fill_random(uint8_t* out, size_t len) { esp_fill_random(out, len); }

int64_t now_ms() { return esp_timer_get_time() / 1000; }

}  // namespace wr::platform

#else
// ---------------------------------------------------------- macOS / Linux --
#include <chrono>
#include <cstdlib>  // arc4random_buf (macOS, glibc >= 2.36)

namespace wr::platform {

void fill_random(uint8_t* out, size_t len) { arc4random_buf(out, len); }

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace wr::platform

#endif
