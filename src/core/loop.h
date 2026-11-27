// loop.h — a single-threaded event loop built on poll().
//
// A WebRTC peer juggles many things at once on ONE socket:
//   - STUN connectivity checks arriving
//   - DTLS handshake packets (with retransmit timers)
//   - RTP media flowing in both directions
//   - RTCP reports sent every ~1 s
//   - ICE consent checks every ~5 s
//
// Instead of threads, we use the classic reactor pattern (what libuv, Node.js,
// libjuice, and ESP-IDF's lwIP select() loops all do):
//
//   while running:
//     wait (poll) until a socket is readable OR the next timer is due
//     run the callbacks for whatever happened
//
// Everything runs on one thread, so no locks are needed anywhere in the stack.

#pragma once

#include <cstdint>
#include <functional>
#include <map>

namespace wr {

class EventLoop {
 public:
  using Callback = std::function<void()>;
  using TimerId = uint64_t;

  // Call `cb` whenever `fd` has data to read.
  void watch_readable(int fd, Callback cb);
  void unwatch(int fd);

  // One-shot timer. To repeat, re-arm from inside the callback.
  TimerId add_timer(int64_t delay_ms, Callback cb);
  void cancel_timer(TimerId id);

  void run();   // blocks until stop() is called
  void stop() { running_ = false; }

  // Monotonic milliseconds (never jumps backwards like wall-clock time can).
  static int64_t now_ms();

 private:
  struct Timer {
    int64_t due_ms;
    Callback cb;
  };

  std::map<int, Callback> readers_;
  std::map<TimerId, Timer> timers_;
  TimerId next_timer_id_ = 1;
  bool running_ = false;
};

}  // namespace wr
