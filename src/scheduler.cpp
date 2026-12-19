#include "scheduler.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "macro.h"
#include "utils.h"

namespace fleet {
static thread_local Scheduler *t_scheduler = nullptr;
static thread_local int t_signal = -1;

Scheduler::Worker::Worker() : signal(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
  if (signal < 0) throw std::system_error(errno, std::generic_category(), "eventfd");
}
Scheduler::Worker::~Worker() { close(signal); }

void Scheduler::Worker::wake() {
  // eventfd 累积通知，即使通知早于 poll 也不会丢失。
  while (eventfd_write(signal, 1) < 0 && errno == EINTR) {
  }
}

Scheduler::Scheduler(size_t threads, const std::string &name, size_t stack_size)
    : _name(name), _stack_size(stack_size), _workers(threads) {
  if (!threads) throw std::invalid_argument("Scheduler needs at least one worker");
}

Scheduler::~Scheduler() { ASSERT(_stopping); }

Scheduler *Scheduler::s_get_this() { return t_scheduler; }

void Scheduler::start() {
  MutexType::Lock lock(_mutex);
  if (!_stopping.exchange(false)) return;
  _thread_ids.clear();
  for (auto &worker : _workers) {
    worker.thread =
        std::make_shared<Thread>([this, &worker] { run(worker); }, _name + "_" + std::to_string(_thread_ids.size()));
    worker.tid = worker.thread->get_id();
    _thread_ids.push_back(worker.tid);
  }
}

void Scheduler::stop() {
  if (s_get_this() == this) throw std::logic_error("stop must be called outside the worker pool");
  MutexType::Lock lock(_mutex);
  if (_stopping.exchange(true)) return;
  notify();
  for (auto &worker : _workers) worker.thread->join();
}

void Scheduler::schedule(Fiber::Ptr fiber, thread_id_t thread_id) {
  // 先占用唯一的排队位置，再读所属线程。出队方按相反顺序发布，
  // 避免并发提交同一个新协程时把两次恢复分配到不同的线程。
  if (!fiber || fiber->_queued.exchange(true)) return;
  try {
    int owner = fiber->_owner.load();
    if (owner != -1 && thread_id != -1 && owner != thread_id)
      throw std::invalid_argument("fiber belongs to another thread");
    enqueue({fiber, {}}, owner == -1 ? thread_id : owner);
  } catch (...) {
    fiber->_queued = false;
    throw;
  }
}

void Scheduler::schedule(std::function<void()> cb, thread_id_t thread_id) {
  if (cb) enqueue({{}, std::move(cb)}, thread_id);
}

void Scheduler::enqueue(Task task, thread_id_t tid) {
  Worker *target = nullptr;
  if (tid == -1) {
    target = &_workers[_next.fetch_add(1, std::memory_order_relaxed) % _workers.size()];
  } else {
    for (auto &worker : _workers) {
      if (worker.tid == tid) {
        target = &worker;
        break;
      }
    }
    if (!target) throw std::invalid_argument("unknown scheduler thread");
  }
  bool wake;
  {
    MutexType::Lock lock(target->mutex);
    wake = target->queue.empty();
    target->queue.push_back(std::move(task));
    ++_outstanding;
  }
  if (wake) target->wake();
}

void Scheduler::run(Worker &worker) {
  t_scheduler = this;
  t_signal = worker.signal;
  worker.tid = get_thread_id();
  Fiber::s_get_this();
  on_worker_start();
  Fiber::Ptr spare;
  unsigned batch = 0;
  while (true) {
    // 持续有就绪任务时也要给 I/O 和定时器处理机会。
    if (++batch == 64) {
      batch = 0;
      poll_ready();
    }
    Task task;
    {
      MutexType::Lock lock(worker.mutex);
      if (!worker.queue.empty()) {
        task = std::move(worker.queue.front());
        worker.queue.pop_front();
      }
    }
    if (!task.fiber && !task.cb) {
      if (stopping()) break;
      ++_idle_thread_count;
      idle();
      --_idle_thread_count;
      continue;
    }

    bool callback = bool(task.cb);
    if (callback) {
      if (spare) {
        task.fiber = std::move(spare);
        task.fiber->reuse(std::move(task.cb));
      } else {
        task.fiber = std::make_shared<Fiber>(std::move(task.cb), _stack_size);
      }
    }
    auto &fiber = task.fiber;
    fiber->_owner = worker.tid.load();
    fiber->_queued = false;
    if (fiber->get_state() != Fiber::TERMINATED && fiber->get_state() != Fiber::EXCEPT) {
      fiber->enter();
      if (fiber->get_state() == Fiber::READY) {
        schedule(fiber);
      } else if (callback && fiber.unique() &&
                 (fiber->get_state() == Fiber::TERMINATED || fiber->get_state() == Fiber::EXCEPT)) {
        spare = std::move(fiber);
      }
    }
    task.fiber.reset();
    if (--_outstanding == 0 && _stopping) notify();
  }
  t_signal = -1;
  t_scheduler = nullptr;
}

void Scheduler::notify() {
  for (auto &worker : _workers) worker.wake();
}

bool Scheduler::stopping() { return _stopping && !_outstanding; }

void Scheduler::wait_for_work(int io_fd, int timeout_ms) {
  pollfd fds[] = {{t_signal, POLLIN, 0}, {io_fd, POLLIN, 0}};
  if (poll(fds, 2, timeout_ms) < 0) return;
  if (fds[0].revents & POLLIN) {
    eventfd_t count;
    while (eventfd_read(t_signal, &count) < 0 && errno == EINTR) {
    }
  }
}

void Scheduler::idle() { wait_for_work(-1, -1); }
}  // namespace fleet
