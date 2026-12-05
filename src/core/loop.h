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
//
// Step 30a — with ONE exception: work that must not wait for the network
// runs in its own thread (the camera and encoder task, later audio). Such a
// thread never touches the stack; it hands its result over with post(), and
// the callback runs here, on the loop's thread. post() is the only function
// of this class that may be called from another thread.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

namespace wr {

class EventLoop {
 public:
  EventLoop() = default;
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  using Callback = std::function<void()>;
  using TimerId = uint64_t;

  // Call `cb` whenever `fd` has data to read.
  void watch_readable(int fd, Callback cb);

  // Step 10 — call `cb` whenever `fd` can accept more data to send.
  // UDP never needs this (a datagram is sent whole or dropped). TCP does: if
  // the peer reads slowly, send() takes only part of our data and we must wait
  // for room. Watch only while data is pending — a socket with an empty send
  // buffer is ALWAYS writable, so a permanent watch would spin the loop.
  void watch_writable(int fd, Callback cb);
  void unwatch_writable(int fd);

  void unwatch(int fd);  // stop watching fd for anything (call before closing it)

  // One-shot timer. To repeat, re-arm from inside the callback.
  TimerId add_timer(int64_t delay_ms, Callback cb);
  void cancel_timer(TimerId id);

  void run();   // blocks until stop() is called
  void stop() { running_ = false; }  // loop thread only; from elsewhere: post([&] { loop.stop(); })

  // Step 30a — thread-safe: run `cb` on the loop's thread, soon. Callbacks run
  // in the order they were posted. Callable before run(); they run once it starts.
  //
  // How the sleeping loop notices: poll() only wakes for sockets and its
  // timeout. So the loop owns a UDP socket bound to 127.0.0.1 and connected
  // to ITSELF; post() sends it one byte, poll() sees it readable and wakes.
  // (The "self-pipe trick"; a socket instead of a pipe because lwIP's poll()
  // on the ESP32 handles sockets, not pipes.) At most one byte is in flight:
  // lwIP queues only 6 datagrams per socket, and one is enough to wake.
  void post(Callback cb);

  // Posted callbacks that have run (for tests and diagnostics).
  uint64_t posted_run() const { return posted_run_; }

  // Monotonic milliseconds (never jumps backwards like wall-clock time can).
  static int64_t now_ms();

 private:
  struct Timer {
    int64_t due_ms;
    Callback cb;
  };

  std::map<int, Callback> readers_;
  std::map<int, Callback> writers_;
  std::map<TimerId, Timer> timers_;
  TimerId next_timer_id_ = 1;
  bool running_ = false;

  // Step 30a — post(). Everything below the mutex is shared with other threads.
  bool open_wake_socket();  // called with post_mutex_ held
  void run_posted();        // loop thread
  std::mutex post_mutex_;
  std::vector<Callback> posted_;
  bool wake_pending_ = false;  // a wake byte is on its way
  int wake_fd_ = -1;
  uint64_t posted_run_ = 0;    // loop thread only
};

}  // namespace wr
