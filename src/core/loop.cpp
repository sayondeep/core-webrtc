#include "core/loop.h"

#include "platform/platform.h"

#include <sys/poll.h>  // Step 9: <poll.h> does not exist on ESP-IDF; <sys/poll.h> works everywhere

// Step 30a — the wake-up socket for post()
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <vector>

namespace wr {

int64_t EventLoop::now_ms() { return platform::now_ms(); }  // Step 8: platform clock

EventLoop::~EventLoop() {
  if (wake_fd_ >= 0) ::close(wake_fd_);
}

// A UDP socket on 127.0.0.1, any port, connected to its own address: what it
// send()s, it receives. Non-blocking, so draining it never waits.
bool EventLoop::open_wake_socket() {
  int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return false;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;
  socklen_t len = sizeof a;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0 ||  // which port did we get?
      ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
      ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK) != 0) {
    ::close(fd);
    return false;
  }
  wake_fd_ = fd;
  return true;
}

void EventLoop::post(Callback cb) {
  bool send_wake = false;
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(post_mutex_);
    posted_.push_back(std::move(cb));
    if (wake_fd_ < 0 && !open_wake_socket()) std::perror("EventLoop::post: wake socket");
    // Only the first post since the loop last emptied the queue sends a byte;
    // the others find wake_pending_ set and just queue.
    if (!wake_pending_ && wake_fd_ >= 0) {
      wake_pending_ = true;
      send_wake = true;
      fd = wake_fd_;
    }
  }
  // Outside the lock: the loop thread never waits for a send to finish.
  if (send_wake) {
    uint8_t b = 1;
    (void)::send(fd, &b, 1, 0);  // if it fails, the loop still finds the queue on its next turn
  }
}

void EventLoop::run_posted() {
  std::vector<Callback> batch;
  {
    std::lock_guard<std::mutex> lock(post_mutex_);
    batch.swap(posted_);
    // Cleared together with taking the queue: a post() from now on sends a new
    // byte, so nothing posted after this line can be missed.
    wake_pending_ = false;
  }
  for (Callback& cb : batch) {
    cb();
    posted_run_++;
  }
}

void EventLoop::watch_readable(int fd, Callback cb) { readers_[fd] = std::move(cb); }

void EventLoop::watch_writable(int fd, Callback cb) { writers_[fd] = std::move(cb); }

void EventLoop::unwatch_writable(int fd) { writers_.erase(fd); }

void EventLoop::unwatch(int fd) {
  readers_.erase(fd);
  writers_.erase(fd);
}

EventLoop::TimerId EventLoop::add_timer(int64_t delay_ms, Callback cb) {
  TimerId id = next_timer_id_++;
  timers_[id] = Timer{now_ms() + delay_ms, std::move(cb)};
  return id;
}

void EventLoop::cancel_timer(TimerId id) { timers_.erase(id); }

void EventLoop::run() {
  running_ = true;
  // The wake socket must exist BEFORE the first poll(). Created lazily by the
  // first post() instead, it could appear while the loop already sleeps in a
  // poll() that does not watch it: the post would go unnoticed until a timer
  // or socket woke the loop (found by the encoder-source test: four frames,
  // then silence until the 5 s fail-safe). Costs one socket per running loop
  // (lwIP on the ESP32 allows 10 by default).
  {
    std::lock_guard<std::mutex> lock(post_mutex_);
    if (wake_fd_ < 0 && !open_wake_socket()) std::perror("EventLoop::run: wake socket");
  }
  while (running_) {
    // 1. How long may we sleep? Until the earliest timer, or forever if none.
    int timeout = -1;
    int64_t now = now_ms();
    int wake_fd;
    bool have_posted;
    {
      std::lock_guard<std::mutex> lock(post_mutex_);
      wake_fd = wake_fd_;
      have_posted = !posted_.empty();
    }
    for (auto& [id, t] : timers_) {
      int64_t wait = t.due_ms - now;
      if (wait < 0) wait = 0;
      if (timeout < 0 || wait < timeout) timeout = int(wait);
    }
    if (have_posted) timeout = 0;  // work is waiting: do not sleep

    // 2. Sleep in poll() until a socket is readable/writable or the timeout expires.
    //    A socket may be watched for both, so build one pollfd per fd.
    std::map<int, short> wanted;
    for (auto& [fd, cb] : readers_) wanted[fd] |= POLLIN;
    for (auto& [fd, cb] : writers_) wanted[fd] |= POLLOUT;
    std::vector<pollfd> fds;
    for (auto& [fd, events] : wanted) fds.push_back(pollfd{fd, events, 0});
    if (wake_fd >= 0) fds.push_back(pollfd{wake_fd, POLLIN, 0});  // Step 30a: post()

    // Only timers, no sockets? An empty vector's data() is nullptr. macOS and
    // Linux accept poll(nullptr, 0, t) as "just sleep", but ESP-IDF's poll()
    // fails with ENOENT (found by the unit tests on the P4). A pollfd with
    // fd = -1 is ignored everywhere (POSIX), so it makes a portable sleep.
    if (fds.empty()) fds.push_back(pollfd{-1, 0, 0});

    int n = ::poll(fds.data(), nfds_t(fds.size()), timeout);
    if (n < 0 && errno != EINTR) {
      std::perror("poll");
      return;
    }

    // Step 30a: empty the wake socket (one byte, or none), then run what was posted.
    if (wake_fd >= 0 && (fds.back().revents & POLLIN)) {
      uint8_t buf[16];
      while (::recv(wake_fd, buf, sizeof buf, 0) > 0) {
      }
    }
    run_posted();
    if (!running_) break;  // a posted callback called stop()

    // 3. Fire due timers. Collect first: callbacks may add/cancel timers.
    now = now_ms();
    std::vector<TimerId> due;
    for (auto& [id, t] : timers_)
      if (t.due_ms <= now) due.push_back(id);
    for (TimerId id : due) {
      auto it = timers_.find(id);
      if (it == timers_.end()) continue;  // cancelled by an earlier callback
      Callback cb = std::move(it->second.cb);
      timers_.erase(it);
      cb();
    }

    // 4. Dispatch readable sockets. POLLHUP (peer closed) counts as readable:
    //    the next recv() returns 0, which is how TCP reports "connection closed".
    for (auto& p : fds) {
      if (!(p.revents & (POLLIN | POLLERR | POLLHUP))) continue;
      auto it = readers_.find(p.fd);
      if (it == readers_.end()) continue;  // unwatched by an earlier callback
      Callback cb = it->second;            // copy: callback may unwatch itself
      cb();
    }

    // 5. Dispatch writable sockets (Step 10): the kernel's send buffer has room again.
    for (auto& p : fds) {
      if (!(p.revents & (POLLOUT | POLLERR))) continue;
      auto it = writers_.find(p.fd);
      if (it == writers_.end()) continue;
      Callback cb = it->second;
      cb();
    }
  }
}

}  // namespace wr
