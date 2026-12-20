#pragma once

#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "timer.h"

namespace fleet {
namespace detail {

class TimerQueue : public std::enable_shared_from_this<TimerQueue> {
  friend class fleet::Timer;

 public:
  explicit TimerQueue(std::function<void()> notify) : _notify(std::move(notify)) {}

  Timer::Ptr add(uint64_t ms, std::function<void()> cb, bool repeat = false);
  uint64_t next_timeout();
  std::vector<std::function<void()>> collect_expired();
  bool empty();

 private:
  void insert(const Timer::Ptr &timer, std::unique_lock<std::mutex> &lock);

  std::mutex _mutex;
  // 同一毫秒到期时按登记顺序取出，取消只影响自己的记录。
  std::map<std::pair<uint64_t, uint64_t>, Timer::Ptr> _timers;
  uint64_t _sequence = 0;
  std::function<void()> _notify;
};

}  // namespace detail
}  // namespace fleet
