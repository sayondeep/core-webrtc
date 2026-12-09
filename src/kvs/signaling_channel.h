// signaling_channel.h — the camera's open line to its KVS signaling channel (Step R4b).
//
// Three layers, each built in an earlier step, stacked:
//
//   kvs::SignalingChannel   this file: the presigned URL, KVS's JSON messages, a ping
//     ws::Client            the WebSocket protocol, client side (R4a)
//       net::TlsStream      TLS on a socket on the loop (this step; tls::Session from the recorder)
//
// open()      connects to the channel's WSS endpoint as MASTER. on_open: the
//             service now delivers every viewer's messages to us.
// on_message  one parsed message (kvs::Incoming): a viewer's offer, its
//             candidates, or a notice from the service.
// on_closed   the line is down, with the reason. One object is one connection:
//             to reconnect, make a new SignalingChannel (the URL must be signed
//             again anyway). Not from inside its own callbacks: from a timer.
//
// A ping every 10 s (as the KVS SDK does) keeps the connection through NATs and
// lets both ends notice a dead one; the service closes a silent connection.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "aws/sigv4.h"
#include "core/bytes.h"
#include "core/loop.h"
#include "kvs/messages.h"
#include "net/tls_stream.h"
#include "ws/client.h"

namespace wr::kvs {

class SignalingChannel {
 public:
  struct Config {
    std::string wss_endpoint;  // "wss://m-....kinesisvideo.us-east-1.amazonaws.com"
    uint16_t port = 443;       // (tests use another)
    std::string channel_arn;
    std::string region;
    aws::Credentials credentials;
    std::vector<Bytes> trust_roots;
    std::function<int64_t()> clock;  // seconds since 1970 (UTC); default: std::time
    int ping_interval_ms = 10000;
  };
  struct Events {
    std::function<void()> on_open;
    std::function<void(const Incoming&)> on_message;
    // A message we could not read: reported, the connection stays.
    std::function<void(const std::string& why)> on_bad_message;
    std::function<void(const std::string& why)> on_closed;
  };

  SignalingChannel(EventLoop& loop, Config config, Events events);
  ~SignalingChannel();
  SignalingChannel(const SignalingChannel&) = delete;
  SignalingChannel& operator=(const SignalingChannel&) = delete;

  void open();
  // One JSON text message to the service (R5: answers and candidates). False if not open.
  bool send(const std::string& text);
  void close();  // no on_closed follows
  bool is_open() const { return ws_.open(); }
  // How many of our messages the service acknowledged (an empty text each).
  uint64_t acks() const { return acks_; }

 private:
  void flush();  // the WebSocket client's bytes -> the TLS stream
  void closed(const std::string& why);
  void schedule_ping();

  EventLoop& loop_;
  Config config_;
  Events ev_;
  std::string host_;
  ws::Client ws_;
  std::unique_ptr<net::TlsStream> stream_;
  EventLoop::TimerId ping_timer_ = 0;
  bool closed_reported_ = false;
  uint64_t acks_ = 0;
};

}  // namespace wr::kvs
