#include "timer.h"

#include <utility>
#include "utils.h"

namespace fleet {
Timer::Timer(uint64_t period, std::function<void()> cb, bool repeat, TimerManager *manager)
    : _repeat(repeat), _period(period), _next(get_elapsed_ms() + period), _cb(std::move(cb)), _manager(manager) {}

bool Timer::cancel() {
  TimerManager::RWMutexType::WriteLock lock(_manager->_timer_list_mutex);
  auto &queue = _manager->_timers;
  auto it = queue.find({_next, _sequence});
  if (it == queue.end()) return false;
  bool first = it == queue.begin();
  queue.erase(it);
  auto release = std::move(_cb);
  lock.unlock();
  if (first) _manager->on_timer_inserted_front();
  return true;
}

bool Timer::refresh() { return reschedule(0, true, true); }

bool Timer::reset(uint64_t period, bool from_now) { return reschedule(period, from_now, false); }

bool Timer::reschedule(uint64_t period, bool from_now, bool keep_period) {
  TimerManager::RWMutexType::WriteLock lock(_manager->_timer_list_mutex);
  if (!_manager->_timers.erase({_next, _sequence})) return false;
  auto start = from_now ? get_elapsed_ms() : _next - _period;
  if (!keep_period) _period = period;
  _next = start + _period;
  _manager->add_timer(shared_from_this(), lock);
  return true;
}

TimerManager::TimerManager() = default;
TimerManager::~TimerManager() = default;

Timer::Ptr TimerManager::add_timer(uint64_t ms, std::function<void()> cb, bool repeat) {
  Timer::Ptr timer(new Timer(ms, std::move(cb), repeat, this));
  RWMutexType::WriteLock lock(_timer_list_mutex);
  add_timer(timer, lock);
  return timer;
}

void TimerManager::add_timer(Timer::Ptr timer, RWMutexType::WriteLock &lock) {
  bool earlier = _timers.empty() || timer->_next < _timers.begin()->first.first;
  timer->_sequence = ++_sequence;
  _timers.emplace(std::make_pair(timer->_next, timer->_sequence), timer);
  lock.unlock();
  if (earlier) on_timer_inserted_front();
}

Timer::Ptr TimerManager::add_condition_timer(uint64_t ms, std::function<void()> cb, std::weak_ptr<void> weak_cond,
                                             bool repeat) {
  return add_timer(
      ms,
      [cb, weak_cond]() {
        auto weak_ptr = weak_cond.lock();
        if (weak_ptr) {
          cb();
        }
      },
      repeat);
}

uint64_t TimerManager::get_next_timer() {
  RWMutexType::ReadLock lock(_timer_list_mutex);
  if (_timers.empty()) return UINT64_MAX;
  auto deadline = _timers.begin()->first.first;
  auto now = get_elapsed_ms();
  return deadline > now ? deadline - now : 0;
}

std::vector<std::function<void()>> TimerManager::list_expired_cb() {
  std::vector<std::function<void()>> callbacks;
  RWMutexType::WriteLock lock(_timer_list_mutex);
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

bool TimerManager::has_timer() {
  RWMutexType::ReadLock lock(_timer_list_mutex);
  return !_timers.empty();
}
}  // namespace fleet
