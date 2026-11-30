// ESP32 implementation of test_data(): files from tests/data are linked into
// the firmware by EMBED_FILES. For "chrome_offer.sdp" the build creates the
// symbols _binary_chrome_offer_sdp_start / _end ('.' becomes '_').

#include <cstring>

#include "test_data.h"

extern const char chrome_offer_start[] asm("_binary_chrome_offer_sdp_start");
extern const char chrome_offer_end[] asm("_binary_chrome_offer_sdp_end");

std::string test_data(const char* name) {
  if (std::strcmp(name, "chrome_offer.sdp") == 0) return std::string(chrome_offer_start, chrome_offer_end);
  return "";
}
