#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace fleet {
class Runtime;
class FdContext : public std::enable_shared_from_this<FdContext> {
 public:
  using Ptr = std::shared_ptr<FdContext>;

  FdContext(int fd);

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
  friend class FdRegistry;
  friend class Socket;
  FdContext(int fd, bool manage);
  bool enable_hook();
  bool cancel_events(unsigned events);
  bool cancel_locked(unsigned events);

  // 仅在有监听时绑定 Runtime。读写 _owner 和调用它都必须持有此锁。
  // 同时操作事件槽时，先锁 _wait_mutex，再锁 Runtime::_event_mutex。
  std::mutex _wait_mutex;
  Runtime *_owner = nullptr;
  bool _registered = false;  // 仅 FdRegistry 创建的上下文能绑定 Runtime。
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

class FdRegistry {
 public:
  static FdRegistry &instance();
  static std::size_t shard_count();
  FdRegistry(const FdRegistry &) = delete;
  FdRegistry &operator=(const FdRegistry &) = delete;

  // get 只返回由 Hook 接管的上下文。remove 取消等待并移除记录，保留系统 fd。
  FdContext::Ptr get(int fd);
  FdContext::Ptr get_or_create(int fd);
  void remove(int fd);
  int close_fd(int fd);

 private:
  friend class Runtime;
  friend class Socket;
  struct Shard;
  explicit FdRegistry(Shard *shards) : _shards(shards) {}
  Shard &shard_for(int fd) const;

  // 仅监听的 fd 也能被跨线程关闭，但不改变其阻塞模式及 Hook 行为。
  FdContext::Ptr track(int fd, bool manage);
  FdContext::Ptr lookup(int fd);
  int release(int fd, bool close_file);

  Shard *const _shards;
};
}  // namespace fleet
