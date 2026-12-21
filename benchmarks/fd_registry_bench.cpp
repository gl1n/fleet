#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "fd_registry.h"
#include "hook.h"
#include "runtime.h"

namespace {
using Clock = std::chrono::steady_clock;
using Pair = std::array<int, 2>;
using Pool = std::array<Pair, 128>;
using fleet::FdRegistry;
using fleet::Runtime;

#define CHECK(expr)                                                                            \
  do {                                                                                         \
    if (!(expr)) {                                                                             \
      std::fprintf(stderr, "%s:%d: %s failed (errno=%d)\n", __FILE__, __LINE__, #expr, errno); \
      std::abort();                                                                            \
    }                                                                                          \
  } while (false)

enum class Task { Lookup, SameFd, SocketClose, SendRecv, PingPong };

// 同一 Worker 上的第二条协程。每次应答后，等待下一对 socket 上的请求。
void echo(const Pool &pool) {
  for (;;) {
    for (const auto &pair : pool) {
      char c;
      CHECK(recv(pair[1], &c, 1, 0) == 1);
      if (c == 'q') return;
      CHECK(send(pair[1], &c, 1, 0) == 1);
    }
  }
}

uint64_t batch(Task task, const Pool &pool, int shared_fd) {
  auto &registry = FdRegistry::instance();
  if (task == Task::Lookup || task == Task::SameFd) {
    for (const auto &pair : pool)
      for (int fd : pair) CHECK(registry.get(task == Task::SameFd ? shared_fd : fd));
    return pool.size() * 2;
  }
  if (task == Task::SocketClose) {
    for (size_t i = 0; i < pool.size(); ++i) {
      int fd = socket(AF_UNIX, SOCK_STREAM, 0);
      CHECK(fd >= 0 && close(fd) == 0);
    }
    return pool.size();
  }
  // 读对端会立即拿到数据，读本端则必须挂起，等待 echo 协程应答。
  for (const auto &pair : pool) {
    CHECK(send(pair[0], "x", 1, 0) == 1);
    char reply;
    int in = task == Task::PingPong ? pair[0] : pair[1];
    CHECK(recv(in, &reply, 1, 0) == 1 && reply == 'x');
  }
  return pool.size();
}

struct Result {
  uint64_t count;
  Clock::time_point finish;
};

void measure(Task task, const char *name, const std::vector<Pool> &pools, int ms) {
  std::vector<std::unique_ptr<Runtime>> runtimes;
  std::vector<std::promise<Result>> results(pools.size());
  std::atomic<size_t> ready{0};
  std::promise<Clock::time_point> start;
  auto gate = start.get_future().share();
  for (size_t i = 0; i < pools.size(); ++i) {
    runtimes.emplace_back(new Runtime(1));
    runtimes.back()->schedule([&, i] {
      CHECK(fleet::is_hook_enable());
      if (task == Task::PingPong) Runtime::s_get_this()->schedule([&, i] { echo(pools[i]); });
      const int shared_fd = pools.front().front()[0];
      ++ready;
      auto end = gate.get() + std::chrono::milliseconds(ms);
      uint64_t count = 0;
      do {
        count += batch(task, pools[i], shared_fd);
      } while (Clock::now() < end);
      results[i].set_value({count, Clock::now()});
      if (task == Task::PingPong) CHECK(send(pools[i].front()[0], "q", 1, 0) == 1);
    });
  }
  while (ready != pools.size()) std::this_thread::yield();
  auto begin = Clock::now();
  start.set_value(begin);
  auto finish = begin;
  uint64_t total = 0;
  for (auto &promise : results) {
    auto result = promise.get_future().get();
    finish = std::max(finish, result.finish);
    total += result.count;
  }
  for (auto &runtime : runtimes) runtime->stop();
  double seconds = std::chrono::duration<double>(finish - begin).count();
  std::printf("%zu,%zu,%s,%llu,%.9f\n", FdRegistry::shard_count(), pools.size(), name,
              static_cast<unsigned long long>(total), seconds);
}
}  // namespace

int main(int argc, char **argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s THREADS MILLISECONDS\n", argv[0]);
    return 2;
  }
  int threads = std::atoi(argv[1]), ms = std::atoi(argv[2]);
  if (threads <= 0 || ms <= 0) return 2;

  // 预先登记并打乱成对的 fd，避免按线程号分配时恰好只命中某几片。
  std::vector<Pool> pools(threads);
  std::vector<Pair> pairs(threads * pools.front().size());
  for (auto &pair : pairs) {
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) == 0);
    for (int fd : pair) CHECK(FdRegistry::instance().get_or_create(fd));
  }
  std::shuffle(pairs.begin(), pairs.end(), std::mt19937(42));
  auto next = pairs.begin();
  for (auto &pool : pools)
    for (auto &pair : pool) pair = *next++;

  measure(Task::Lookup, "lookup", pools, ms);
  measure(Task::SameFd, "same_fd", pools, ms);
  measure(Task::SocketClose, "socket_close", pools, ms);
  measure(Task::SendRecv, "send_recv", pools, ms);
  measure(Task::PingPong, "ping_pong", pools, ms);
  for (const auto &pair : pairs)
    for (int fd : pair) CHECK(close(fd) == 0);
}
