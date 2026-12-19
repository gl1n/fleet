#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "mutex.h"

namespace fleet {
class IOManager;
class FdCtx : public std::enable_shared_from_this<FdCtx> {
 public:
  using Ptr = std::shared_ptr<FdCtx>;

  FdCtx(int fd);

  void cancel_waits();

  bool is_init() const { return _is_init; }

  bool is_socket() const { return _is_socket; }

  bool is_close() const { return _is_close; }

  bool get_user_nonblock() const { return _user_nonblock; }

  void set_user_nonblock(bool v) { _user_nonblock = v; }

  bool get_sys_nonblock() const { return _sys_nonblock; }
  void set_sys_nonblock(bool v) { _sys_nonblock = v; }

  uint64_t get_timeout(int type);
  void set_timeout(int type, uint64_t v);

 private:
  friend class IOManager;
  // 从注册到协程恢复期间，跨线程 close 可以找到负责唤醒的 IOManager。
  std::mutex _wait_mutex;
  IOManager *_owner = nullptr;
  unsigned _waiters = 0;
  bool _is_init = false;
  bool _is_socket = false;
  std::atomic<bool> _is_close{false};

  std::atomic<bool> _user_nonblock{false};
  std::atomic<bool> _sys_nonblock{false};

  std::atomic<uint64_t> _recv_timeout{UINT64_MAX};  // 默认的timeout是无穷
  std::atomic<uint64_t> _send_timeout{UINT64_MAX};  // 默认的timeout是无穷

  int _fd;
};

class FdManager {
 public:
  using RWMutexType = RWMutex;
  /**********单例**********/
 public:
  static FdManager &Instance();
  FdManager(const FdManager &) = delete;             // 禁用复制构造函数
  FdManager &operator=(const FdManager &) = delete;  // 禁用赋值函数

 private:
  FdManager() {}
  /***********************/

 public:
  FdCtx::Ptr get_FdCtx(int fd);
  FdCtx::Ptr create_FdCtx(int fd);

  void del_FdCtx(int fd);

 private:
  RWMutexType _fdctxs_mutex;
  // Mutex _fdctxs_mutex;
  std::unordered_map<int, FdCtx::Ptr> _fdctxs;
};
}  // namespace fleet
