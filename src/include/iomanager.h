#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "fd_manager.h"
#include "scheduler.h"
#include "timer.h"

namespace fleet {
class IOManager : public Scheduler, public TimerManager {
 public:
  using Ptr = std::shared_ptr<IOManager>;
  using RWMutexType = RWMutex;
  enum Event { NONE = 0, READ = 1, WRITE = 4 };

  IOManager(size_t threads = 1, const std::string &name = "", size_t stack_size = 0);
  ~IOManager() override;

  int add_event(int fd, Event event, const std::function<void()> &cb = nullptr);
  bool del_event(int fd, Event event, bool trigger_task);
  bool del_and_trigger_all(int fd);

  // Hook 使用的单次等待。返回 0 表示就绪，失败时设置 errno。
  int wait_event(int fd, Event event, uint64_t timeout, const FdCtx::Ptr &ctx);
  static IOManager *s_get_this();

 protected:
  void on_worker_start() override;
  bool stopping() override;
  void idle() override;
  void poll_ready() override;
  void on_timer_inserted_front() override;

 private:
  struct Watch {
    Fiber::Ptr fiber;
    std::function<void()> callback;
    bool waiting = false;
    int error = 0;
  };
  using WatchPtr = std::shared_ptr<Watch>;
  struct Slot {
    WatchPtr read, write;
    uint32_t generation = 0;
    WatchPtr &watch(Event event) { return event == READ ? read : write; }
    unsigned mask() const { return (read ? READ : NONE) | (write ? WRITE : NONE); }
  };

  int subscribe(int fd, Event event, const WatchPtr &watch);
  bool complete(int fd, unsigned events, int error, bool trigger, const WatchPtr &expected = {},
                uint32_t generation = 0);
  bool update(int fd, Slot &slot, unsigned mask);
  int _epfd;
  std::mutex _event_mutex;
  std::unordered_map<int, Slot> _slots;
  uint32_t _generation = 0;
  std::mutex _dispatch_mutex;
};
}  // namespace fleet
