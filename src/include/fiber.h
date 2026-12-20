#pragma once

#include <ucontext.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace fleet {

class Runtime;

class Fiber : public std::enable_shared_from_this<Fiber> {
  friend class Runtime;

 public:
  using Ptr = std::shared_ptr<Fiber>;

  enum State {
    INIT,   // 复用后尚未执行
    HOLD,   // 等待外部唤醒
    READY,  // 可以执行，交给 Runtime 时会自动重新排队
    RUNNING,
    TERMINATED,
    EXCEPT
  };

  // 只创建协程，调用 enter() 或交给 Runtime 调度后才执行。
  Fiber(std::function<void()> &&cb, size_t stack_size = 0);

  ~Fiber();

  void reuse(std::function<void()> &&cb);

  void enter();

  uint64_t get_id() const { return _id; }

  size_t get_stack_size() const { return _stack_size; }

  State get_state() const { return _state; }

  // 主动让出执行权。独立使用时由调用者再次 enter()。
  static void yield_to_hold();

  static void yield_to_ready();

  static uint64_t get_fiber_id();

  // 返回当前所在的协程，必要时会创建线程原始协程
  static Fiber::Ptr s_get_this();

 private:
  // 用于创建主协程
  Fiber();

  /**
   * 协程入口函数
   */
  static void main_func();

  // 只能从内部调用
  void yield();

  // 协程id
  uint64_t _id = 0;
  // 协程栈大小
  uint64_t _stack_size = 0;
  // 协程状态
  std::atomic<State> _state{READY};
  // Runtime 用于保证同一协程只在所属线程恢复，并且最多排队一次。
  std::atomic<int> _owner{-1};
  std::atomic<bool> _queued{false};
  // 协程上下文
  ucontext_t _ctx;
  // 协程栈地址
  void *_stack = nullptr;
  // 协程入口函数
  std::function<void()> _cb;
};
}  // namespace fleet
