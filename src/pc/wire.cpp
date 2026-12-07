#include "pc/wire.h"

namespace wr::pc {

static void put_str16(ByteWriter& w, const std::string& s) {
  size_t n = s.size() > kMaxWireString ? kMaxWireString : s.size();
  w.u16(uint16_t(n));
  w.bytes(reinterpret_cast<const uint8_t*>(s.data()), n);
}

Bytes encode(const Message& m) {
  ByteWriter w;
  w.u8(kWireVersion);
  w.u8(uint8_t(m.type));
  w.u16(m.session);
  switch (m.type) {
    case MessageType::Offer:
    case MessageType::Answer:
      w.u32(uint32_t(m.sdp.size()));
      w.bytes(reinterpret_cast<const uint8_t*>(m.sdp.data()), m.sdp.size());
      break;
    case MessageType::Candidate:
      put_str16(w, m.candidate.candidate);
      put_str16(w, m.candidate.sdp_mid);
      w.u16(uint16_t(m.candidate.sdp_mline_index));
      put_str16(w, m.candidate.username_fragment);
      break;
    case MessageType::IceServers: {
      size_t n = m.stun_servers.size() > kMaxWireIceServers ? kMaxWireIceServers : m.stun_servers.size();
      w.u8(m.policy == ice::TransportPolicy::Relay ? 1 : 0);
      w.u8(uint8_t(n));
      for (size_t i = 0; i < n; i++) {
        put_str16(w, m.stun_servers[i].host);
        w.u16(m.stun_servers[i].port);
      }
      break;
    }
    case MessageType::Bye:
      w.u8(uint8_t(m.reason));
      break;
    case MessageType::Ready:
      w.u32(m.epoch);
      w.u8(m.max_sessions);
      break;
    case MessageType::Hello:
      w.u32(m.epoch);
      break;
    case MessageType::EndOfCandidates:
    case MessageType::RequestOffer:
      break;
  }
  return w.buffer();
}

// Read a length-prefixed string; false if it is longer than `max` or the bytes are not there.
static bool get_str(ByteReader& r, size_t len, size_t max, std::string& out) {
  if (!r.ok() || len > max) return false;
  const uint8_t* p = r.ptr(len);
  if (!p && len > 0) return false;
  out.assign(reinterpret_cast<const char*>(p), len);
  return true;
}
static bool get_str16(ByteReader& r, std::string& out) {
  uint16_t len = r.u16();
  return get_str(r, len, kMaxWireString, out);
}

std::optional<Message> decode(const uint8_t* data, size_t len, std::string* error) {
  auto no = [&](const char* why) -> std::optional<Message> {
    if (error) *error = why;
    return std::nullopt;
  };
  ByteReader r(data, len);
  uint8_t version = r.u8();
  uint8_t type = r.u8();
  if (!r.ok()) return no("shorter than the header");
  if (version != kWireVersion) return no("unknown wire version");
  Message m;
  m.session = r.u16();
  if (!r.ok()) return no("shorter than the header");

  switch (MessageType(type)) {
    case MessageType::Offer:
    case MessageType::Answer: {
      uint32_t n = r.u32();
      if (!get_str(r, n, kMaxWireSdp, m.sdp)) return no("bad sdp field");
      break;
    }
    case MessageType::Candidate: {
      if (!get_str16(r, m.candidate.candidate) || !get_str16(r, m.candidate.sdp_mid)) return no("bad candidate field");
      m.candidate.sdp_mline_index = r.u16();
      if (!get_str16(r, m.candidate.username_fragment)) return no("bad candidate field");
      break;
    }
    case MessageType::IceServers: {
      uint8_t policy = r.u8();
      uint8_t count = r.u8();
      if (!r.ok() || policy > 1 || count > kMaxWireIceServers) return no("bad ice-servers header");
      m.policy = policy ? ice::TransportPolicy::Relay : ice::TransportPolicy::All;
      for (uint8_t i = 0; i < count; i++) {
        ice::StunServer s;
        if (!get_str16(r, s.host)) return no("bad ice-server host");
        s.port = r.u16();
        m.stun_servers.push_back(s);
      }
      break;
    }
    case MessageType::Bye: {
      uint8_t reason = r.u8();
      // Only ever added to: a newer sender may know reasons we do not.
      m.reason = reason <= uint8_t(EndReason::SetupTimeout) ? EndReason(reason) : EndReason::Unknown;
      break;
    }
    case MessageType::Ready:
      m.epoch = r.u32();
      m.max_sessions = r.u8();
      break;
    case MessageType::Hello:
      m.epoch = r.u32();
      break;
    case MessageType::EndOfCandidates:
    case MessageType::RequestOffer:
      break;
    default:
      return no("unknown message type");
  }
  if (!r.ok()) return no("truncated");
  if (!r.empty()) return no("bytes left over after the message");
  m.type = MessageType(type);
  return m;
}

}  // namespace wr::pc
