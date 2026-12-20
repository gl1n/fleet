#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace fleet {
namespace detail {
class TimerQueue;
}

class Timer : public std::enable_shared_from_this<Timer> {
  friend class detail::TimerQueue;

 public:
  using Ptr = std::shared_ptr<Timer>;

  // 已经到期、取消或所属 Runtime 已销毁时返回 false。
  bool cancel();
  bool refresh();
  bool reset(uint64_t period, bool from_now);

 private:
  Timer(uint64_t period, std::function<void()> cb, bool repeat, const std::shared_ptr<detail::TimerQueue> &queue);
  bool reschedule(uint64_t period, bool from_now, bool keep_period);

  bool _repeat;
  uint64_t _period;
  uint64_t _next;
  uint64_t _sequence = 0;
  std::function<void()> _cb;
  std::weak_ptr<detail::TimerQueue> _queue;
};
}  // namespace fleet
