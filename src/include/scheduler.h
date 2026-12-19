#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "fiber.h"
#include "mutex.h"
#include "thread.h"

namespace fleet {
class Scheduler {
 public:
  using Ptr = std::shared_ptr<Scheduler>;
  using MutexType = Mutex;
  using thread_id_t = int;

  Scheduler(size_t threads = 1, const std::string &name = "", size_t stack_size = 0);
  virtual ~Scheduler();

  const std::string &get_name() const { return _name; }
  static Scheduler *s_get_this();
  virtual void start();
  void stop();

  // 首次调度可以指定线程，挂起后固定在原工作线程恢复。
  void schedule(Fiber::Ptr fiber, thread_id_t thread_id = -1);
  void schedule(std::function<void()> cb, thread_id_t thread_id = -1);

 protected:
  virtual bool stopping();
  virtual void idle();
  virtual void on_worker_start() {}
  virtual void poll_ready() {}
  virtual void notify();
  bool has_idle_threads() const { return _idle_thread_count > 0; }
  // 同时等待本线程的任务通知和可选的 I/O 事件。
  void wait_for_work(int io_fd, int timeout_ms);

  std::vector<int> _thread_ids;
  std::string _name;

 private:
  struct Task {
    Fiber::Ptr fiber;
    std::function<void()> cb;
  };

  struct Worker {
    Worker();
    ~Worker();
    void wake();
    int signal;
    std::atomic<int> tid{-1};
    MutexType mutex;
    std::deque<Task> queue;
    Thread::Ptr thread;
  };

  void enqueue(Task task, thread_id_t thread_id);
  void run(Worker &worker);
  size_t _stack_size;
  std::deque<Worker> _workers;
  std::atomic<size_t> _next{0};
  // 任务从入队到让出或结束都计数，避免 stop() 在出队与执行之间提前返回。
  std::atomic<size_t> _outstanding{0};
  std::atomic<size_t> _idle_thread_count{0};
  std::atomic<bool> _stopping{true};
  MutexType _mutex;
};
}  // namespace fleet
