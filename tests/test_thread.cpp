#include <memory>
#include <string>
#include <vector>

#include "check.h"
#include "mutex.h"
#include "thread.h"
#include "utils.h"

int main() {
  constexpr int kThreads = 3;
  constexpr int kIterations = 10000;
  fleet::Mutex mutex;
  fleet::Semaphore start;
  int count = 0;
  std::vector<fleet::Thread::Ptr> threads;

  CHECK(fleet::Thread::s_get_this() == nullptr);
  for (int i = 0; i < kThreads; ++i) {
    const std::string name = "thread_" + std::to_string(i);
    auto worker = [&, name] {
      start.wait();
      auto *self = fleet::Thread::s_get_this();
      CHECK(self != nullptr);
      CHECK(self->get_id() == fleet::get_thread_id());
      CHECK(self->get_name() == name);
      CHECK(fleet::Thread::s_get_name() == name);
      CHECK(fleet::get_thread_name() == name);

      for (int j = 0; j < kIterations; ++j) {
        fleet::Mutex::Lock lock(mutex);
        ++count;
      }
    };
    threads.push_back(std::make_shared<fleet::Thread>(worker, name));
  }

  // 所有线程创建后再开始计数，让它们竞争同一把锁。
  for (int i = 0; i < kThreads; ++i) start.post();
  for (auto &thread : threads) thread->join();
  CHECK(count == kThreads * kIterations);
}
