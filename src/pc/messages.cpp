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
  }
  return "?";
}

}  // namespace wr::pc
