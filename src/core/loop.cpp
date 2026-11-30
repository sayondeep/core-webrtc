#include "core/loop.h"

#include "platform/platform.h"

#include <sys/poll.h>  // Step 9: <poll.h> does not exist on ESP-IDF; <sys/poll.h> works everywhere

#include <cerrno>
#include <cstdio>
#include <vector>

namespace wr {

int64_t EventLoop::now_ms() { return platform::now_ms(); }  // Step 8: platform clock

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
  while (running_) {
    // 1. How long may we sleep? Until the earliest timer, or forever if none.
    int timeout = -1;
    int64_t now = now_ms();
    for (auto& [id, t] : timers_) {
      int64_t wait = t.due_ms - now;
      if (wait < 0) wait = 0;
      if (timeout < 0 || wait < timeout) timeout = int(wait);
    }

    // 2. Sleep in poll() until a socket is readable/writable or the timeout expires.
    //    A socket may be watched for both, so build one pollfd per fd.
    std::map<int, short> wanted;
    for (auto& [fd, cb] : readers_) wanted[fd] |= POLLIN;
    for (auto& [fd, cb] : writers_) wanted[fd] |= POLLOUT;
    std::vector<pollfd> fds;
    for (auto& [fd, events] : wanted) fds.push_back(pollfd{fd, events, 0});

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
