#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <unordered_map>

#include "fd_registry.h"
#include "hook.h"
#include "mutex.h"
#include "runtime.h"

namespace fleet {

// 分片数只影响此编译单元，基准可单独重编译它，不改变对外类型的布局。
#ifndef FLEET_FD_SHARDS
#define FLEET_FD_SHARDS 64
#endif
static_assert(FLEET_FD_SHARDS > 0, "FLEET_FD_SHARDS must be positive");

// 让相邻分片的锁落在不同缓存行。C++14 下使用静态存储保证对齐。
struct alignas(128) FdRegistry::Shard {
  RWMutex mutex;
  std::unordered_map<int, FdContext::Ptr> contexts;
};

FdRegistry &FdRegistry::instance() {
  static Shard shards[FLEET_FD_SHARDS];
  static FdRegistry registry(shards);
  return registry;
}

std::size_t FdRegistry::shard_count() { return FLEET_FD_SHARDS; }

FdRegistry::Shard &FdRegistry::shard_for(int fd) const { return _shards[static_cast<unsigned>(fd) % FLEET_FD_SHARDS]; }

FdContext::FdContext(int fd) : FdContext(fd, true) {}

FdContext::FdContext(int fd, bool manage) : _fd(fd) {
  struct stat statbuf {};
  if (fstat(fd, &statbuf) < 0) return;
  _is_socket = S_ISSOCK(statbuf.st_mode);
  _is_init = !manage || enable_hook();
}

bool FdContext::enable_hook() {
  if (_managed) return true;
  if (_is_socket) {
    int flags = fcntl_p(_fd, F_GETFL);
    if (flags < 0 || fcntl_p(_fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    _user_nonblock = bool(flags & O_NONBLOCK);
    _sys_nonblock = true;
  }
  _managed = true;
  return true;
}

void FdContext::cancel_waits() { cancel_events(Runtime::READ | Runtime::WRITE); }

bool FdContext::cancel_events(unsigned events) {
  std::lock_guard<std::mutex> lock(_wait_mutex);
  return cancel_locked(events);
}

bool FdContext::cancel_locked(unsigned events) { return _owner && _owner->complete_locked(*this, events, ECANCELED); }

void FdContext::set_timeout(int type, uint64_t v) {
  if (type == SO_RCVTIMEO) {
    _recv_timeout = v;
  } else {
    _send_timeout = v;
  }
}

uint64_t FdContext::get_timeout(int type) {
  if (type == SO_RCVTIMEO) {
    return _recv_timeout;
  } else {
    return _send_timeout;
  }
}

FdContext::Ptr FdRegistry::lookup(int fd) {
  auto &shard = shard_for(fd);
  RWMutex::ReadLock lock(shard.mutex);
  auto it = shard.contexts.find(fd);
  return it == shard.contexts.end() ? nullptr : it->second;
}

FdContext::Ptr FdRegistry::get(int fd) {
  auto ctx = lookup(fd);
  if (!ctx || !ctx->_managed) return nullptr;
  return ctx;
}

FdContext::Ptr FdRegistry::get_or_create(int fd) { return track(fd, true); }

FdContext::Ptr FdRegistry::track(int fd, bool manage) {
  auto &shard = shard_for(fd);
  for (;;) {
    auto ctx = lookup(fd);
    if (!ctx) {
      RWMutex::WriteLock lock(shard.mutex);
      if (shard.contexts.count(fd)) continue;
      ctx.reset(new FdContext(fd, manage));
      if (!ctx->is_init()) return nullptr;
      ctx->_registered = true;
      shard.contexts.emplace(fd, ctx);
      return ctx;
    }
    // 复用 fd 的新登记可能与上一次 close 的收尾重叠。只等待这个 fd。
    std::lock_guard<std::mutex> binding(ctx->_wait_mutex);
    if (ctx->is_close()) continue;
    if (manage && !ctx->enable_hook()) return nullptr;
    return ctx;
  }
}

void FdRegistry::remove(int fd) { release(fd, false); }

int FdRegistry::close_fd(int fd) { return release(fd, true); }

int FdRegistry::release(int fd, bool close_file) {
  auto &shard = shard_for(fd);
  FdContext::Ptr ctx;
  {
    RWMutex::ReadLock lock(shard.mutex);
    auto it = shard.contexts.find(fd);
    // 未登记的 fd 与首次登记互斥。
    if (it == shard.contexts.end()) return close_file ? close_p(fd) : 0;
    ctx = it->second;
  }
  std::lock_guard<std::mutex> binding(ctx->_wait_mutex);
  if (ctx->is_close()) {
    errno = EBADF;
    return -1;
  }
  // 不持有分片锁时才获取上下文锁，唤醒和 close 完成后再从原分片移除。
  ctx->_is_close = true;
  ctx->cancel_locked(Runtime::READ | Runtime::WRITE);
  int rc = close_file ? close_p(fd) : 0;
  RWMutex::WriteLock lock(shard.mutex);
  shard.contexts.erase(fd);
  return rc;
}

}  // namespace fleet
