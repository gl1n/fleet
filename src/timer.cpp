#include "timer_queue.h"

#include <utility>
#include "utils.h"

namespace fleet {
Timer::Timer(uint64_t period, std::function<void()> cb, bool repeat, const std::shared_ptr<detail::TimerQueue> &queue)
    : _repeat(repeat), _period(period), _next(get_elapsed_ms() + period), _cb(std::move(cb)), _queue(queue) {}

bool Timer::cancel() {
  auto owner = _queue.lock();
  if (!owner) return false;
  std::unique_lock<std::mutex> lock(owner->_mutex);
  auto &queue = owner->_timers;
  auto it = queue.find({_next, _sequence});
  if (it == queue.end()) return false;
  bool first = it == queue.begin();
  queue.erase(it);
  auto release = std::move(_cb);
  lock.unlock();
  if (first) owner->_notify();
  return true;
}

bool Timer::refresh() { return reschedule(0, true, true); }

bool Timer::reset(uint64_t period, bool from_now) { return reschedule(period, from_now, false); }

bool Timer::reschedule(uint64_t period, bool from_now, bool keep_period) {
  auto owner = _queue.lock();
  if (!owner) return false;
  std::unique_lock<std::mutex> lock(owner->_mutex);
  if (!owner->_timers.erase({_next, _sequence})) return false;
  auto start = from_now ? get_elapsed_ms() : _next - _period;
  if (!keep_period) _period = period;
  _next = start + _period;
  owner->insert(shared_from_this(), lock);
  return true;
}

namespace detail {
Timer::Ptr TimerQueue::add(uint64_t ms, std::function<void()> cb, bool repeat) {
  Timer::Ptr timer(new Timer(ms, std::move(cb), repeat, shared_from_this()));
  std::unique_lock<std::mutex> lock(_mutex);
  insert(timer, lock);
  return timer;
}

void TimerQueue::insert(const Timer::Ptr &timer, std::unique_lock<std::mutex> &lock) {
  bool earlier = _timers.empty() || timer->_next < _timers.begin()->first.first;
  timer->_sequence = ++_sequence;
  _timers.emplace(std::make_pair(timer->_next, timer->_sequence), timer);
  lock.unlock();
  if (earlier) _notify();
}

uint64_t TimerQueue::next_timeout() {
  std::lock_guard<std::mutex> lock(_mutex);
  if (_timers.empty()) return UINT64_MAX;
  auto deadline = _timers.begin()->first.first;
  auto now = get_elapsed_ms();
  return deadline > now ? deadline - now : 0;
}

std::vector<std::function<void()>> TimerQueue::collect_expired() {
  std::vector<std::function<void()>> callbacks;
  std::unique_lock<std::mutex> lock(_mutex);
  auto now = get_elapsed_ms();
  // 记录本轮边界，零间隔的循环定时器也只能触发一次。
  const auto limit = std::make_pair(now, _sequence);
  while (!_timers.empty() && _timers.begin()->first <= limit) {
    auto timer = _timers.begin()->second;
    _timers.erase(_timers.begin());
    if (timer->_repeat) {
      callbacks.push_back(timer->_cb);
      timer->_next = now + timer->_period;
      timer->_sequence = ++_sequence;
      _timers.emplace(std::make_pair(timer->_next, timer->_sequence), timer);
    } else {
      callbacks.push_back(std::move(timer->_cb));
    }
  }
  return callbacks;
}

bool TimerQueue::empty() {
  std::lock_guard<std::mutex> lock(_mutex);
  return _timers.empty();
}
}  // namespace detail
}  // namespace fleet
