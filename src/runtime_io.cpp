#include "runtime.h"

#include <cerrno>
#include <utility>

namespace fleet {
// 调用者持有 _event_mutex。每次修改监听集合都换一代，丢弃内核已返回的旧事件。
bool Runtime::update(int fd, Slot &slot, unsigned mask) {
  if (++_generation == 0) ++_generation;
  if (!_poller.update(fd, slot.mask(), mask, _generation)) return false;
  slot.generation = _generation;
  return true;
}

int Runtime::subscribe(int fd, Event event, const WatchPtr &watch) {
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

int Runtime::add_event(int fd, Event event, const std::function<void()> &cb) {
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

int Runtime::wait_event(int fd, Event event, uint64_t timeout, const FdCtx::Ptr &ctx) {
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
bool Runtime::complete(int fd, unsigned events, int error, bool trigger, const WatchPtr &expected,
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

bool Runtime::del_event(int fd, Event event, bool trigger_task) {
  bool removed = complete(fd, event, ECANCELED, trigger_task);
  if (removed && !trigger_task && _stopping && !_outstanding) notify();
  return removed;
}

bool Runtime::del_and_trigger_all(int fd) { return complete(fd, READ | WRITE, ECANCELED, true); }

}  // namespace fleet
