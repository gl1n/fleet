#pragma once

#include <cstdint>
#include <vector>

#include "uncopyable.h"

namespace fleet {
namespace detail {

// 只处理内核事件。由 Runtime 决定一个事件应该唤醒哪个协程。
class Poller : private Uncopyable {
 public:
  enum Mask : unsigned { READ = 1, WRITE = 4 };
  struct Ready {
    int fd;
    unsigned events;
    uint32_t generation;
  };

  Poller();
  ~Poller();

  bool update(int fd, unsigned previous, unsigned next, uint32_t generation);
  // 同时等待当前工作线程的通知和共享的 I/O 事件。
  void wait(int signal, uint64_t timeout_ms);
  // 调用方串行分发，返回的事件只在下一次 poll_ready 前有效。
  const std::vector<Ready> &poll_ready();

 private:
  int _epfd;
  std::vector<Ready> _ready;
};

}  // namespace detail
}  // namespace fleet
