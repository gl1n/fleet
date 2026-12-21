#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "fd_registry.h"
#include "fiber.h"
#include "poller.h"
#include "thread.h"
#include "timer.h"

namespace fleet {

class Runtime final {
 public:
  using Ptr = std::shared_ptr<Runtime>;
  using thread_id_t = int;
  enum Event { NONE = 0, READ = detail::Poller::READ, WRITE = detail::Poller::WRITE };

  // 构造时启动工作线程。stop 等待任务、I/O 和定时器结束，之后可以重新 start。
  explicit Runtime(size_t threads = 1, const std::string &name = "", size_t stack_size = 0);
  ~Runtime();

  static Runtime *s_get_this();
  const std::string &get_name() const { return _name; }
  void start();
  void stop();

  // 首次调度可以指定线程，挂起后固定在原工作线程恢复。
  void schedule(Fiber::Ptr fiber, thread_id_t thread_id = -1);
  void schedule(std::function<void()> cb, thread_id_t thread_id = -1);

  Timer::Ptr add_timer(uint64_t ms, std::function<void()> cb, bool repeat = false);
  Timer::Ptr add_condition_timer(uint64_t ms, std::function<void()> cb, std::weak_ptr<void> condition,
                                 bool repeat = false);

  // 同一 fd 的所有监听共享一个 Runtime。最后一个监听结束时解除绑定。
  int add_event(int fd, Event event, const std::function<void()> &cb = nullptr);
  bool del_event(int fd, Event event, bool trigger_task);
  bool del_and_trigger_all(int fd);

  // Hook 使用的单次等待。返回 0 表示就绪，失败时设置 errno。
  int wait_event(int fd, Event event, uint64_t timeout, const FdContext::Ptr &ctx);

 private:
  struct Task {
    Fiber::Ptr fiber;
    std::function<void()> cb;
  };

  struct Worker {
    Worker();
    ~Worker();
    void wake();
    bool pop(Task &task);
    int signal;
    std::atomic<int> tid{-1};
    std::mutex mutex;
    std::deque<Task> queue;
    Thread::Ptr thread;
  };

  void enqueue(Task task, thread_id_t thread_id);
  void run(Worker &worker);
  void execute(Worker &worker, Task task, Fiber::Ptr &spare);
  void notify();
  bool can_exit();
  void dispatch_ready();

  struct Watch {
    Fiber::Ptr fiber;
    std::function<void()> callback;
    bool waiting = false;
    int error = 0;
  };
  using WatchPtr = std::shared_ptr<Watch>;
  using WatchPair = std::array<WatchPtr, 2>;
  struct Slot {
    FdContext::Ptr ctx;
    WatchPtr read, write;
    uint32_t generation = 0;
    WatchPtr &watch(Event event) { return event == READ ? read : write; }
    unsigned mask() const { return (read ? READ : NONE) | (write ? WRITE : NONE); }
  };

  friend class FdContext;
  int subscribe(const FdContext::Ptr &ctx, Event event, const WatchPtr &watch);
  bool complete(int fd, unsigned events, int error, bool trigger, const WatchPtr &expected = {},
                uint32_t generation = 0);
  bool complete_locked(FdContext &ctx, unsigned events, int error, WatchPair *discard = nullptr,
                       const WatchPtr &expected = {}, uint32_t generation = 0);
  bool update(int fd, Slot &slot, unsigned mask);

  std::string _name;
  size_t _stack_size;
  std::deque<Worker> _workers;
  std::atomic<size_t> _next{0};
  // 从入队到让出或结束都计数，避免 stop 在出队与执行之间提前返回。
  std::atomic<size_t> _outstanding{0};
  std::atomic<bool> _stopping{true};
  std::mutex _lifecycle_mutex;

  detail::Poller _poller;
  std::shared_ptr<detail::TimerQueue> _timers;
  std::mutex _dispatch_mutex;
  std::mutex _event_mutex;
  std::unordered_map<int, Slot> _slots;
  uint32_t _generation = 0;
};
}  // namespace fleet
