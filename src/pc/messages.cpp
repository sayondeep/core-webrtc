#include "pc/messages.h"

namespace wr::pc {

const char* type_name(MessageType t) {
  switch (t) {
    case MessageType::Offer: return "offer";
    case MessageType::Answer: return "answer";
    case MessageType::Candidate: return "candidate";
    case MessageType::EndOfCandidates: return "end-of-candidates";
    case MessageType::RequestOffer: return "request-offer";
    case MessageType::Bye: return "bye";
    case MessageType::IceServers: return "ice-servers";
    case MessageType::Ready: return "ready";
    case MessageType::Hello: return "hello";
  }
  return "?";
}

const char* reason_name(EndReason r) {
  switch (r) {
    case EndReason::Unknown: return "unknown";
    case EndReason::Hangup: return "hangup";
    case EndReason::OutOfResources: return "out-of-resources";
    case EndReason::Replaced: return "replaced";
    case EndReason::Failed: return "failed";
    case EndReason::SetupTimeout: return "setup-timeout";
  }
  return "unknown";
}

}  // namespace wr::pc
