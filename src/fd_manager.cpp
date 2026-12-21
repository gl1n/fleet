#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstdint>
#include <memory>

#include "fd_manager.h"
#include "hook.h"
#include "mutex.h"
#include "runtime.h"

namespace fleet {

FdManager &FdManager::Instance() {
  static FdManager instance;
  return instance;
}

FdCtx::FdCtx(int fd) : FdCtx(fd, true) {}

FdCtx::FdCtx(int fd, bool manage) : _fd(fd) {
  struct stat statbuf {};
  if (fstat(fd, &statbuf) < 0) return;
  _is_socket = S_ISSOCK(statbuf.st_mode);
  _is_init = !manage || enable_hook();
}

bool FdCtx::enable_hook() {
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

void FdCtx::cancel_waits() { cancel_events(Runtime::READ | Runtime::WRITE); }

bool FdCtx::cancel_events(unsigned events) {
  std::lock_guard<std::mutex> lock(_wait_mutex);
  return cancel_locked(events);
}

bool FdCtx::cancel_locked(unsigned events) { return _owner && _owner->complete_locked(*this, events, ECANCELED); }

void FdCtx::set_timeout(int type, uint64_t v) {
  if (type == SO_RCVTIMEO) {
    _recv_timeout = v;
  } else {
    _send_timeout = v;
  }
}

uint64_t FdCtx::get_timeout(int type) {
  if (type == SO_RCVTIMEO) {
    return _recv_timeout;
  } else {
    return _send_timeout;
  }
}

FdCtx::Ptr FdManager::lookup(int fd) {
  RWMutexType::ReadLock lock(_fdctxs_mutex);
  auto it = _fdctxs.find(fd);
  return it == _fdctxs.end() ? nullptr : it->second;
}

FdCtx::Ptr FdManager::get_FdCtx(int fd) {
  auto ctx = lookup(fd);
  if (!ctx || !ctx->_managed) return nullptr;
  return ctx;
}

FdCtx::Ptr FdManager::create_FdCtx(int fd) { return track(fd, true); }

FdCtx::Ptr FdManager::track(int fd, bool manage) {
  for (;;) {
    auto ctx = lookup(fd);
    if (!ctx) {
      RWMutexType::WriteLock lock(_fdctxs_mutex);
      if (_fdctxs.count(fd)) continue;
      ctx.reset(new FdCtx(fd, manage));
      if (!ctx->is_init()) return nullptr;
      ctx->_registered = true;
      _fdctxs.emplace(fd, ctx);
      return ctx;
    }
    // 复用 fd 的新登记可能与上一次 close 的收尾重叠。只等待这个 fd。
    std::lock_guard<std::mutex> binding(ctx->_wait_mutex);
    if (ctx->is_close()) continue;
    if (manage && !ctx->enable_hook()) return nullptr;
    return ctx;
  }
}

void FdManager::del_FdCtx(int fd) { release(fd, false); }

int FdManager::close_fd(int fd) { return release(fd, true); }

int FdManager::release(int fd, bool close_file) {
  FdCtx::Ptr ctx;
  {
    RWMutexType::ReadLock lock(_fdctxs_mutex);
    auto it = _fdctxs.find(fd);
    // 未登记的 fd 与首次登记互斥。
    if (it == _fdctxs.end()) return close_file ? close_p(fd) : 0;
    ctx = it->second;
  }
  std::lock_guard<std::mutex> binding(ctx->_wait_mutex);
  if (ctx->is_close()) {
    errno = EBADF;
    return -1;
  }
  // 先阻止新监听，再取消已有等待。唤醒和系统 close 期间不占用表的写锁。
  ctx->_is_close = true;
  ctx->cancel_locked(Runtime::READ | Runtime::WRITE);
  int rc = close_file ? close_p(fd) : 0;
  RWMutexType::WriteLock lock(_fdctxs_mutex);
  _fdctxs.erase(fd);
  return rc;
}

}  // namespace fleet
