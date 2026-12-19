#include "iomanager.h"

#include <sys/epoll.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <system_error>
#include <utility>

#include "hook.h"

namespace fleet {
IOManager::IOManager(size_t threads, const std::string &name, size_t stack_size)
    : Scheduler(threads, name, stack_size), _epfd(epoll_create1(EPOLL_CLOEXEC)) {
  if (_epfd < 0) throw std::system_error(errno, std::generic_category(), "epoll_create1");
  start();
}

IOManager::~IOManager() {
  stop();
  close(_epfd);
}

IOManager *IOManager::s_get_this() { return dynamic_cast<IOManager *>(Scheduler::s_get_this()); }
void IOManager::on_worker_start() { set_hook_enable(true); }

// 调用者持有 _event_mutex。每次修改监听集合都换一代，丢弃内核已返回的旧事件。
bool IOManager::update(int fd, Slot &slot, unsigned mask) {
  int op = !mask ? EPOLL_CTL_DEL : (slot.mask() ? EPOLL_CTL_MOD : EPOLL_CTL_ADD);
  if (++_generation == 0) ++_generation;
  epoll_event ev{};
  ev.events = EPOLLET | mask;
  ev.data.u64 = (uint64_t(_generation) << 32) | uint32_t(fd);
  if (epoll_ctl(_epfd, op, fd, &ev) < 0) return false;
  slot.generation = _generation;
  return true;
}

int IOManager::subscribe(int fd, Event event, const WatchPtr &watch) {
  if (event != READ && event != WRITE) {
    errno = EINVAL;
    return -1;
  }
  std::lock_guard<std::mutex> lock(_event_mutex);
  auto &slot = _slots[fd];
  if (slot.watch(event)) {
    errno = EEXIST;
    return -1;
  }
  if (!update(fd, slot, slot.mask() | event)) {
    if (!slot.mask()) _slots.erase(fd);
    return -1;
  }
  slot.watch(event) = watch;
  return 0;
}

int IOManager::add_event(int fd, Event event, const std::function<void()> &cb) {
  auto watch = std::make_shared<Watch>();
  if (cb) {
    watch->callback = cb;
  } else {
    if (s_get_this() != this) {
      errno = EINVAL;
      return -1;
    }
    watch->fiber = Fiber::s_get_this();
  }
  return subscribe(fd, event, watch);
}

int IOManager::wait_event(int fd, Event event, uint64_t timeout, const FdCtx::Ptr &ctx) {
  if (!ctx || ctx->_fd != fd || s_get_this() != this) {
    errno = EINVAL;
    return -1;
  }
  auto watch = std::make_shared<Watch>();
  watch->waiting = true;
  watch->fiber = Fiber::s_get_this();
  {
    std::lock_guard<std::mutex> lock(ctx->_wait_mutex);
    if (ctx->is_close() || (ctx->_owner && ctx->_owner != this)) {
      errno = ctx->is_close() ? EBADF : EBUSY;
      return -1;
    }
    if (subscribe(fd, event, watch) < 0) return -1;
    ctx->_owner = this;
    ++ctx->_waiters;
  }
  Timer::Ptr timer;
  if (timeout != UINT64_MAX) {
    // 回调可能已离开定时器队列。只允许它完成自己的那一次等待。
    timer = add_timer(timeout, [this, fd, event, watch] { complete(fd, event, ETIMEDOUT, true, watch); });
  }
  Fiber::yield_to_hold();
  if (timer) timer->cancel();
  {
    std::lock_guard<std::mutex> lock(ctx->_wait_mutex);
    if (--ctx->_waiters == 0) ctx->_owner = nullptr;
  }
  if (!watch->error && !ctx->is_close()) return 0;
  errno = watch->error ? watch->error : EBADF;
  return -1;
}

// 从槽位移除是唯一的完成点。就绪、超时、关闭、显式取消都必须先取得该槽位。
bool IOManager::complete(int fd, unsigned events, int error, bool trigger, const WatchPtr &expected,
                         uint32_t generation) {
  WatchPtr ready[2];
  std::lock_guard<std::mutex> lock(_event_mutex);
  auto it = _slots.find(fd);
  if (it == _slots.end()) return false;
  auto &slot = it->second;
  if (generation && generation != slot.generation) return false;
  if (expected && slot.watch(static_cast<Event>(events)) != expected) return false;

  unsigned mask = slot.mask();
  if (!(events & mask)) return false;
  unsigned remaining = mask & ~events;
  if (!update(fd, slot, remaining)) {
    if (errno != EBADF && errno != ENOENT) return false;
    error = EBADF;
    remaining = NONE;
  }
  if (!(remaining & READ)) ready[0] = std::move(slot.read);
  if (!(remaining & WRITE)) ready[1] = std::move(slot.write);
  if (!remaining) _slots.erase(it);

  for (auto &watch : ready) {
    // trigger 只控制显式注册的回调。Hook 内部挂起的调用必须返回取消结果。
    if (!watch || (!trigger && !watch->waiting)) continue;
    watch->error = error;
    if (watch->fiber)
      schedule(std::move(watch->fiber));
    else
      schedule(std::move(watch->callback));
  }
  return true;
}

bool IOManager::del_event(int fd, Event event, bool trigger_task) {
  bool removed = complete(fd, event, ECANCELED, trigger_task);
  if (removed && !trigger_task && Scheduler::stopping()) notify();
  return removed;
}

bool IOManager::del_and_trigger_all(int fd) { return complete(fd, READ | WRITE, ECANCELED, true); }

bool IOManager::stopping() {
  if (!Scheduler::stopping()) return false;
  // 过期定时器取出后、任务入队前不能停止。
  std::lock_guard<std::mutex> dispatch(_dispatch_mutex);
  std::lock_guard<std::mutex> events(_event_mutex);
  return _slots.empty() && !has_timer() && Scheduler::stopping();
}

void IOManager::idle() {
  auto delay = get_next_timer();
  int timeout = delay == UINT64_MAX ? -1 : static_cast<int>(std::min<uint64_t>(delay, INT_MAX));
  wait_for_work(_epfd, timeout);
  poll_ready();
}

void IOManager::poll_ready() {
  // 多个线程可能同时观察到 epoll 可读，只需一个线程分发本批事件。
  std::unique_lock<std::mutex> dispatch(_dispatch_mutex, std::try_to_lock);
  if (!dispatch) return;
  epoll_event events[64];
  int n = epoll_wait(_epfd, events, 64, 0);
  for (int i = 0; i < n; ++i) {
    auto &ev = events[i];
    unsigned mask = ev.events & (EPOLLIN | EPOLLOUT);
    if (ev.events & (EPOLLERR | EPOLLHUP)) mask |= READ | WRITE;
    complete(static_cast<int>(uint32_t(ev.data.u64)), mask, 0, true, {}, ev.data.u64 >> 32);
  }
  for (auto &cb : list_expired_cb()) schedule(std::move(cb));
}

void IOManager::on_timer_inserted_front() { notify(); }
}  // namespace fleet
