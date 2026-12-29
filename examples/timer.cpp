#include "log.h"
#include "runtime.h"

int main() {
  LOG_DEFAULT;
  fleet::Runtime runtime;

  for (int i = 1; i <= 5; ++i) {
    auto timeout = i * 1000;
    runtime.add_timer(timeout, [timeout]() { InfoL << "timer callback, timeout = " << timeout; });
  }

  runtime.stop();
}
