#include "runtime.h"
#include "log.h"
#include "timer.h"

static int timeout = 1000;

void test_timer() {}

int main() {
  LOG_DEFAULT;
  fleet::Logger::Instance().set_async();
  fleet::Runtime runtime(2);

  // 周期不断变大的定时器
  auto timer = runtime.add_timer(
      1000, []() { InfoL << "timer callback, timeout = " << timeout; }, true);
  runtime.stop();
}