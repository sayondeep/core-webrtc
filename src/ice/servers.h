// ice/servers.h — which ICE servers to use, and the transport policy.
//
// Plain data, no sockets: these values come from outside the device (a cloud
// service, a Matter command) and travel through signaling to the streamer, so
// the link protocol (pc/messages.h) carries them — without needing the ICE
// code itself. The gatherer (ice/gatherer.h) is what uses them.

#pragma once

#include <cstdint>
#include <string>

namespace wr::ice {

struct StunServer {
  std::string host;  // "stun.l.google.com"
  uint16_t port = 3478;
};

// RTCIceTransportPolicy: "all" (every candidate type) or "relay" (only TURN
// relays: hides the device's addresses from the viewer). Matter passes it per
// session along with the ICE servers.
enum class TransportPolicy { All, Relay };

}  // namespace wr::ice
