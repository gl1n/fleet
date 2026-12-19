#include <asm-generic/socket.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <cstdint>
#include <memory>

#include "fd_manager.h"
#include "hook.h"
#include "iomanager.h"
#include "mutex.h"

namespace fleet {

FdManager &FdManager::Instance() {
  static FdManager instance;
  return instance;
}

FdCtx::FdCtx(int fd) : _fd(fd) {
  struct stat statbuf {};
  if (fstat(fd, &statbuf) < 0) return;
  _is_socket = S_ISSOCK(statbuf.st_mode);
  if (_is_socket) {
    int flags = fcntl_p(fd, F_GETFL);
    if (flags < 0 || fcntl_p(fd, F_SETFL, flags | O_NONBLOCK) < 0) return;
    _user_nonblock = bool(flags & O_NONBLOCK);
    _sys_nonblock = true;
  }
  _is_init = true;
}

void FdCtx::cancel_waits() {
  std::lock_guard<std::mutex> lock(_wait_mutex);
  _is_close = true;
  if (_owner) _owner->del_and_trigger_all(_fd);
}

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

FdCtx::Ptr FdManager::get_FdCtx(int fd) {
  if (fd == -1) {
    return nullptr;
  }

  RWMutexType::ReadLock lock(_fdctxs_mutex);
  auto it = _fdctxs.find(fd);
  // 存在fd
  if (it != _fdctxs.end()) {
    return it->second;
  }
  // 不存在
  return nullptr;
}

FdCtx::Ptr FdManager::create_FdCtx(int fd) {
  if (fd == -1) {
    return nullptr;
  }
  RWMutexType::WriteLock lock(_fdctxs_mutex);
  auto it = _fdctxs.find(fd);
  if (it != _fdctxs.end()) return it->second;
  auto ctx = std::make_shared<FdCtx>(fd);
  if (!ctx->is_init()) return nullptr;
  _fdctxs.emplace(fd, ctx);
  return ctx;
}

void FdManager::del_FdCtx(int fd) {
  RWMutexType::WriteLock lock(_fdctxs_mutex);
  _fdctxs.erase(fd);  // erase方法可以传入不存在的key
}

}  // namespace fleet
