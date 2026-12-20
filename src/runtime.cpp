#include "runtime.h"

#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "hook.h"
#include "timer_queue.h"
#include "utils.h"

namespace fleet {
static thread_local Runtime *t_runtime = nullptr;

Runtime::Worker::Worker() : signal(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
  if (signal < 0) throw std::system_error(errno, std::generic_category(), "eventfd");
}
Runtime::Worker::~Worker() { close(signal); }

void Runtime::Worker::wake() {
  // eventfd 累积通知，即使通知早于 poll 也不会丢失。
  while (eventfd_write(signal, 1) < 0 && errno == EINTR) {
  }
}

bool Runtime::Worker::pop(Task &task) {
  std::lock_guard<std::mutex> lock(mutex);
  if (queue.empty()) return false;
  task = std::move(queue.front());
  queue.pop_front();
  return true;
}

Runtime::Runtime(size_t threads, const std::string &name, size_t stack_size)
    : _name(name),
      _stack_size(stack_size),
      _workers(threads),
      _timers(std::make_shared<detail::TimerQueue>([this] { notify(); })) {
  if (!threads) throw std::invalid_argument("Runtime needs at least one worker");
  start();
}

Runtime::~Runtime() { stop(); }

Runtime *Runtime::s_get_this() { return t_runtime; }

void Runtime::start() {
  if (s_get_this() == this) return;
  std::lock_guard<std::mutex> lock(_lifecycle_mutex);
  if (!_stopping.exchange(false)) return;
  size_t started = 0;
  try {
    for (auto &worker : _workers) {
      worker.thread = std::make_shared<Thread>([this, &worker] { run(worker); }, _name + "_" + std::to_string(started));
      worker.tid = worker.thread->get_id();
      ++started;
    }
  } catch (...) {
    _stopping = true;
    notify();
    for (size_t i = 0; i < started; ++i) _workers[i].thread->join();
    throw;
  }
}

void Runtime::stop() {
  if (s_get_this() == this) throw std::logic_error("stop must be called outside the worker pool");
  std::lock_guard<std::mutex> lock(_lifecycle_mutex);
  if (_stopping.exchange(true)) return;
  notify();
  for (auto &worker : _workers) worker.thread->join();
}

void Runtime::schedule(Fiber::Ptr fiber, thread_id_t thread_id) {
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

void Runtime::schedule(std::function<void()> cb, thread_id_t thread_id) {
  if (cb) enqueue({{}, std::move(cb)}, thread_id);
}

void Runtime::enqueue(Task task, thread_id_t tid) {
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
    if (!target) throw std::invalid_argument("unknown runtime thread");
  }
  bool wake;
  {
    std::lock_guard<std::mutex> lock(target->mutex);
    wake = target->queue.empty();
    target->queue.push_back(std::move(task));
    ++_outstanding;
  }
  if (wake) target->wake();
}

void Runtime::run(Worker &worker) {
  t_runtime = this;
  worker.tid = get_thread_id();
  Fiber::s_get_this();
  set_hook_enable(true);

  Fiber::Ptr spare;
  unsigned batch = 0;
  while (true) {
    // 持续有就绪任务时也要给 I/O 和定时器处理机会。
    if (++batch == 64) {
      batch = 0;
      dispatch_ready();
    }
    Task task;
    if (!worker.pop(task)) {
      if (can_exit()) break;
      _poller.wait(worker.signal, _timers->next_timeout());
      dispatch_ready();
      continue;
    }
    execute(worker, std::move(task), spare);
    if (--_outstanding == 0 && _stopping) notify();
  }

  set_hook_enable(false);
  t_runtime = nullptr;
}

void Runtime::execute(Worker &worker, Task task, Fiber::Ptr &spare) {
  // 每个工作线程只缓存一个执行完毕且没有外部引用的回调协程。
  bool callback = bool(task.cb);
  auto &fiber = task.fiber;
  if (callback) {
    if (spare) {
      fiber = std::move(spare);
      fiber->reuse(std::move(task.cb));
    } else {
      fiber = std::make_shared<Fiber>(std::move(task.cb), _stack_size);
    }
  }

  fiber->_owner = worker.tid.load();
  fiber->_queued = false;
  if (fiber->get_state() == Fiber::TERMINATED || fiber->get_state() == Fiber::EXCEPT) return;
  fiber->enter();
  auto state = fiber->get_state();
  if (state == Fiber::READY) {
    schedule(fiber);
  } else if (callback && fiber.unique() && (state == Fiber::TERMINATED || state == Fiber::EXCEPT)) {
    spare = std::move(fiber);
  }
}

void Runtime::notify() {
  for (auto &worker : _workers) worker.wake();
}

bool Runtime::can_exit() {
  if (!_stopping || _outstanding) return false;
  // 不能在取出事件或过期定时器后、恢复任务入队前退出。
  std::lock_guard<std::mutex> dispatch(_dispatch_mutex);
  std::lock_guard<std::mutex> events(_event_mutex);
  return _slots.empty() && _timers->empty() && !_outstanding;
}

void Runtime::dispatch_ready() {
  // 多个工作线程可能同时被唤醒，只需一个分发本批事件。
  std::unique_lock<std::mutex> dispatch(_dispatch_mutex, std::try_to_lock);
  if (!dispatch) return;
  for (const auto &ev : _poller.poll_ready()) complete(ev.fd, ev.events, 0, true, {}, ev.generation);
  for (auto &cb : _timers->collect_expired()) schedule(std::move(cb));
}

Timer::Ptr Runtime::add_timer(uint64_t ms, std::function<void()> cb, bool repeat) {
  return _timers->add(ms, std::move(cb), repeat);
}

Timer::Ptr Runtime::add_condition_timer(uint64_t ms, std::function<void()> cb, std::weak_ptr<void> condition,
                                        bool repeat) {
  return add_timer(
      ms,
      [cb = std::move(cb), condition] {
        if (auto guard = condition.lock()) cb();
      },
      repeat);
}
}  // namespace fleet
