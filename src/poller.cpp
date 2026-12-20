#include "poller.h"

#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <system_error>

namespace fleet {
namespace detail {

Poller::Poller() : _epfd(epoll_create1(EPOLL_CLOEXEC)) {
  if (_epfd < 0) throw std::system_error(errno, std::generic_category(), "epoll_create1");
}

Poller::~Poller() { close(_epfd); }

bool Poller::update(int fd, unsigned previous, unsigned next, uint32_t generation) {
  static_assert(unsigned(READ) == EPOLLIN && unsigned(WRITE) == EPOLLOUT, "unexpected epoll flags");
  int op = !next ? EPOLL_CTL_DEL : (previous ? EPOLL_CTL_MOD : EPOLL_CTL_ADD);
  epoll_event ev{};
  ev.events = EPOLLET | next;
  ev.data.u64 = (uint64_t(generation) << 32) | uint32_t(fd);
  return epoll_ctl(_epfd, op, fd, &ev) == 0;
}

void Poller::wait(int signal, uint64_t timeout_ms) {
  int timeout = timeout_ms == UINT64_MAX ? -1 : static_cast<int>(std::min<uint64_t>(timeout_ms, INT_MAX));
  pollfd fds[] = {{signal, POLLIN, 0}, {_epfd, POLLIN, 0}};
  if (poll(fds, 2, timeout) <= 0) return;
  if (fds[0].revents & POLLIN) {
    eventfd_t count;
    while (eventfd_read(signal, &count) < 0 && errno == EINTR) {
    }
  }
}

const std::vector<Poller::Ready> &Poller::poll_ready() {
  constexpr int batch_size = 64;
  epoll_event events[batch_size];
  int n = epoll_wait(_epfd, events, batch_size, 0);
  _ready.clear();
  for (int i = 0; i < n; ++i) {
    const auto &ev = events[i];
    unsigned mask = ev.events & (EPOLLIN | EPOLLOUT);
    if (ev.events & (EPOLLERR | EPOLLHUP)) mask |= READ | WRITE;
    _ready.push_back({static_cast<int>(uint32_t(ev.data.u64)), mask, uint32_t(ev.data.u64 >> 32)});
  }
  return _ready;
}

}  // namespace detail
}  // namespace fleet
