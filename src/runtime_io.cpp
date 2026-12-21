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

int Runtime::subscribe(const FdContext::Ptr &ctx, Event event, const WatchPtr &watch) {
  if (event != READ && event != WRITE) {
    errno = EINVAL;
    return -1;
  }
  std::lock_guard<std::mutex> binding(ctx->_wait_mutex);
  if (ctx->is_close() || (ctx->_owner && ctx->_owner != this)) {
    errno = ctx->is_close() ? EBADF : EBUSY;
    return -1;
  }
  int fd = ctx->_fd;
  std::lock_guard<std::mutex> lock(_event_mutex);
  // 与 can_exit 在同一把锁下检查，避免最后一个 worker 退出后留下悬空监听。
  if (_stopping && s_get_this() != this) {
    errno = ECANCELED;
    return -1;
  }
  auto &slot = _slots[fd];
  if (slot.watch(event)) {
    errno = EEXIST;
    return -1;
  }
  if (!update(fd, slot, slot.mask() | event)) {
    if (!slot.mask()) _slots.erase(fd);
    return -1;
  }
  slot.ctx = ctx;
  slot.watch(event) = watch;
  ctx->_owner = this;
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
  auto ctx = FdRegistry::instance().track(fd, false);
  return ctx ? subscribe(ctx, event, watch) : -1;
}

int Runtime::wait_event(int fd, Event event, uint64_t timeout, const FdContext::Ptr &ctx) {
  if (!ctx || !ctx->_registered || ctx->_fd != fd || s_get_this() != this) {
    errno = EINVAL;
    return -1;
  }
  auto watch = std::make_shared<Watch>();
  watch->waiting = true;
  watch->fiber = Fiber::s_get_this();
  if (subscribe(ctx, event, watch) < 0) return -1;
  Timer::Ptr timer;
  if (timeout != UINT64_MAX) {
    // 回调可能已离开定时器队列。只允许它完成自己的那一次等待。
    timer = add_timer(timeout, [this, fd, event, watch] { complete(fd, event, ETIMEDOUT, true, watch); });
  }
  Fiber::yield_to_hold();
  if (timer) timer->cancel();
  if (!watch->error && !ctx->is_close()) return 0;
  errno = watch->error ? watch->error : EBADF;
  return -1;
}

// 只在本地查找上下文。释放槽位锁后再锁上下文，与跨线程 close 使用相同锁序。
bool Runtime::complete(int fd, unsigned events, int error, bool trigger, const WatchPtr &expected,
                       uint32_t generation) {
  FdContext::Ptr ctx;
  {
    std::lock_guard<std::mutex> lock(_event_mutex);
    auto it = _slots.find(fd);
    if (it == _slots.end()) return false;
    ctx = it->second.ctx;
  }
  // 静默移除的回调可能在析构时再次 close，必须在两把锁释放之后销毁。
  WatchPair discard;
  std::lock_guard<std::mutex> binding(ctx->_wait_mutex);
  return complete_locked(*ctx, events, error, trigger ? nullptr : &discard, expected, generation);
}

// 调用者持有 ctx._wait_mutex。就绪、超时、关闭、取消只有一个能摘下同一次监听。
bool Runtime::complete_locked(FdContext &ctx, unsigned events, int error, WatchPair *discard, const WatchPtr &expected,
                              uint32_t generation) {
  int fd = ctx._fd;
  WatchPair local;
  auto &ready = discard ? *discard : local;
  std::lock_guard<std::mutex> lock(_event_mutex);
  auto it = _slots.find(fd);
  if (it == _slots.end() || it->second.ctx.get() != &ctx) return false;
  auto &slot = it->second;
  if (generation && generation != slot.generation) return false;
  if (expected && slot.watch(static_cast<Event>(events)) != expected) return false;

  unsigned mask = slot.mask();
  if (!(events & mask)) return false;
  unsigned remaining = mask & ~events;
  if (!update(fd, slot, remaining)) {
    if (!ctx.is_close()) {
      if (errno != EBADF && errno != ENOENT) return false;
      error = EBADF;
    }
    remaining = NONE;
  }
  if (!(remaining & READ)) ready[0] = std::move(slot.read);
  if (!(remaining & WRITE)) ready[1] = std::move(slot.write);
  if (!remaining) {
    ctx._owner = nullptr;
    _slots.erase(it);
  }

  for (auto &watch : ready) {
    if (!watch) continue;
    // 即使静默删除，Hook 内部挂起的调用仍需要返回取消结果。
    if (discard && !watch->waiting) continue;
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
