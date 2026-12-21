#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "mutex.h"

namespace fleet {
class Runtime;
class FdCtx : public std::enable_shared_from_this<FdCtx> {
 public:
  using Ptr = std::shared_ptr<FdCtx>;

  FdCtx(int fd);

  // 取消已有等待，不关闭 fd，之后还可以重新注册。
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
  friend class Runtime;
  friend class FdManager;
  friend class Socket;
  FdCtx(int fd, bool manage);
  bool enable_hook();
  bool cancel_events(unsigned events);
  bool cancel_locked(unsigned events);

  // 仅在有监听时绑定 Runtime。读写 _owner 和调用它都必须持有此锁。
  // 同时操作事件槽时，先锁 _wait_mutex，再锁 Runtime::_event_mutex。
  std::mutex _wait_mutex;
  Runtime *_owner = nullptr;
  bool _registered = false;  // 仅 FdManager 创建的上下文能绑定 Runtime。
  std::atomic<bool> _managed{false};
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
  int close_fd(int fd);

 private:
  friend class Runtime;
  friend class Socket;
  // 仅监听的 fd 也能被跨线程关闭，但不改变其阻塞模式及 Hook 行为。
  FdCtx::Ptr track(int fd, bool manage);
  FdCtx::Ptr lookup(int fd);
  int release(int fd, bool close_file);
  RWMutexType _fdctxs_mutex;
  std::unordered_map<int, FdCtx::Ptr> _fdctxs;
};
}  // namespace fleet
