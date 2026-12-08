// matter_profile.h — Step C1.20b: Matter's Push AV as a recorder profile. The
// generic recorder (src/recorder) drives a ProducerFactory; this one makes a
// matter_push_av::Transport — sessions of at most five minutes, Matter's names
// (session_N/<track>/segment_1001.m4s ...), Matter's HLS header — from the
// recorder's tracks. The library never names Matter; the app passes this in.

#pragma once

#include <cstdint>

#include "ingest/producer.h"
#include "matter_push_av.h"

namespace matter_push_av {

// `base`: the container options and session settings; its video streams come from the tracks.
wr::ingest::ProducerFactory producer_factory(const TransportConfig& base);

}  // namespace matter_push_av

// For C (cmaf_recorder.h's `profile`): a Matter profile. interface: 0 CMAF, 1 DASH, 2 HLS (Matter's
// CMAFInterfaceEnum). reference_server: every adaptation to the connectedhomeip push_av_server
// (TransportConfig::reference_server) — for that certification tool only, never for production.
// Free it with cmr_matter_profile_free() after cmr_destroy().
extern "C" const void* cmr_matter_profile(int interface, uint32_t segment_ms, uint32_t chunk_ms, int reference_server);
extern "C" void cmr_matter_profile_free(const void* profile);
