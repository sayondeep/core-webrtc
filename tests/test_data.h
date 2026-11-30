// test_data.h — contents of a file in tests/data (e.g. "chrome_offer.sdp").
//
// Desktop: read from disk. ESP32: the files are embedded into the firmware
// (esp32/unit_tests), because the board has no copy of the repository.
// Returns "" if the file is unknown.

#pragma once

#include <string>

std::string test_data(const char* name);
