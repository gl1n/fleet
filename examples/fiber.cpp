#include <memory>
#include <vector>

#include "fiber.h"
#include "log.h"
#include "thread.h"
#include "utils.h"

int main(int argc, char **argv) {
  LOG_DEFAULT;
  fleet::Logger::Instance().set_async();
  InfoL << "main begin";

  std::vector<fleet::Thread::Ptr> ths;
  for (int i = 0; i < 3; i++) {
    auto th = std::make_shared<fleet::Thread>(
        []() {
          auto fiber = std::make_shared<fleet::Fiber>([]() {
            DebugL << "2";
            fleet::Fiber::yield_to_hold();
            DebugL << "4";
          });
          InfoL << "1";
          fiber->enter();
          InfoL << "3";
          fiber->enter();
          InfoL << "5";
        },
        "");
    ths.push_back(th);
  }

  for (auto &t : ths) {
    t->join();
  }

  return 0;
}