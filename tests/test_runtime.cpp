#include <fcntl.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <vector>

#include "hook.h"
#include "log.h"
#include "runtime.h"
#include "tcp_server.h"
#include "timer_queue.h"
#include "utils.h"

using namespace fleet;

#define CHECK(expr)                                                                           \
  do {                                                                                        \
    if (!(expr)) {                                                                            \
      std::fprintf(stderr, "%s:%d %s failed (errno=%d)\n", __FILE__, __LINE__, #expr, errno); \
      std::abort();                                                                           \
    }                                                                                         \
  } while (false)

void timers() {
  auto queue = std::make_shared<detail::TimerQueue>([] {});
  int hits[1000] = {};
  std::vector<Timer::Ptr> handles;
  for (int i = 0; i < 1000; ++i) handles.push_back(queue->add(0, [&, i] { ++hits[i]; }));
  for (int i = 0; i < 1000; i += 2) CHECK(handles[i]->cancel());
  for (auto &cb : queue->collect_expired()) cb();
  for (int i = 0; i < 1000; ++i) CHECK(hits[i] == i % 2);
  CHECK(queue->empty());
  CHECK(!handles[1]->cancel());
  auto repeat = queue->add(
      10000, [] {}, true);
  CHECK(repeat->refresh());
  CHECK(repeat->reset(0, true));
  CHECK(queue->collect_expired().size() == 1);
  CHECK(repeat->cancel());
}

void lifecycle() {
  CHECK(Runtime::s_get_this() == nullptr);
  Timer::Ptr timer;
  int hits = 0;
  {
    Runtime runtime(1);
    // 构造后无需显式 start。暂停时同一工作线程能运行其他任务。
    runtime.schedule([&] {
      CHECK(Runtime::s_get_this() == &runtime);
      CHECK(is_hook_enable());
      runtime.schedule([&] { ++hits; });
      Fiber::yield_to_ready();
      CHECK(hits == 1);
    });
    runtime.stop();
    runtime.stop();
    CHECK(hits == 1);

    runtime.start();
    auto condition = std::make_shared<int>(0);
    timer = runtime.add_condition_timer(
        0,
        [&] {
          CHECK(Runtime::s_get_this() == &runtime);
          ++hits;
        },
        condition);
    runtime.add_condition_timer(0, [] { CHECK(false); }, {});
    runtime.stop();
    CHECK(hits == 2);

    runtime.start();
    runtime.add_timer(1, [&] { ++hits; });
    // 交给析构函数等待最后一个定时器执行完毕。
  }
  CHECK(hits == 3);
  CHECK(!timer->cancel());
  CHECK(!timer->refresh());
  CHECK(!timer->reset(1, true));
  CHECK(!is_hook_enable());
  CHECK(Runtime::s_get_this() == nullptr);
}

void burst() {
  std::atomic<int> done{0};
  Runtime runtime(4);
  CHECK(!is_hook_enable());
  for (int i = 0; i < 300; ++i)
    runtime.schedule([&] {
      int tid = get_thread_id();
      usleep(10000);
      CHECK(tid == get_thread_id());
      ++done;
    });
  runtime.stop();
  CHECK(done == 300);
}

void scheduler() {
  Runtime runtime(3);
  runtime.start();
  std::promise<int> target;
  runtime.schedule([&] { target.set_value(get_thread_id()); });
  int tid = target.get_future().get();
  std::atomic<int> done{0};
  for (int i = 0; i < 150; ++i)
    runtime.schedule(
        [&] {
          CHECK(get_thread_id() == tid);
          Fiber::yield_to_ready();
          CHECK(get_thread_id() == tid);
          ++done;
        },
        tid);
  runtime.schedule([&] {
    runtime.schedule(Fiber::s_get_this());
    Fiber::yield_to_hold();
    ++done;
  });
  runtime.stop();
  CHECK(done == 151);
  auto extra = std::make_shared<Fiber>([] {});
  bool invalid = false;
  try {
    runtime.schedule(extra, -2);
  } catch (const std::invalid_argument &) {
    invalid = true;
  }
  CHECK(invalid);
  runtime.start();
  runtime.schedule(extra);
  runtime.stop();
  CHECK(extra->get_state() == Fiber::TERMINATED);
}

class Echo : public TCPServer {
 public:
  using TCPServer::TCPServer;

  sockaddr_in address() {
    sockaddr_in addr{};
    socklen_t size = sizeof(addr);
    CHECK(getsockname(_socks.at(0)->get_socket(), reinterpret_cast<sockaddr *>(&addr), &size) == 0);
    return addr;
  }

  void handle_client(Socket::Ptr socket) override {
    char c;
    CHECK(socket->recv(&c, 1) == 1);
    CHECK(socket->send(&c, 1) == 1);
  }
};

void server() {
  Runtime runtime(2);
  std::make_shared<TCPServer>(100, &runtime, &runtime).reset();
  auto srv = std::make_shared<Echo>(2000, &runtime, &runtime);
  CHECK(srv->bind(Address::lookup_any_IPAddress("127.0.0.1:0")));
  srv->start();
  srv->start();
  auto addr = srv->address();
  std::promise<void> echoed;
  runtime.schedule([&] {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    CHECK(connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    CHECK(send(fd, "x", 1, 0) == 1);
    char c;
    CHECK(recv(fd, &c, 1, 0) == 1 && c == 'x');
    close(fd);
    echoed.set_value();
  });
  echoed.get_future().get();
  srv->stop();
  srv->stop();
  std::weak_ptr<TCPServer> weak = srv;
  srv.reset();
  runtime.stop();
  CHECK(weak.expired());
}

void hooks() {
  LogEvent event(LogLevel::Info, "example.cpp", "fn", 1);
  CHECK(event._file == "example.cpp");
  int p[2];
  CHECK(pipe(p) == 0);
  Runtime runtime;
  runtime.schedule([&] {
    char c;
    CHECK(write(p[1], "f", 1) == 1);
    int count = 0;
    CHECK(ioctl(p[0], FIONREAD, &count) == 0 && count == 1);
    CHECK(read(p[0], &c, 1) == 1 && c == 'f');
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    for (int flag : {1, 0}) {
      CHECK(ioctl(fd, FIONBIO, &flag) == 0);
      CHECK(bool(fcntl(fd, F_GETFL) & O_NONBLOCK) == bool(flag));
      CHECK(fcntl_p(fd, F_GETFL) & O_NONBLOCK);
    }
    close(fd);
  });
  runtime.stop();
  close(p[0]);
  close(p[1]);
}
void events() {
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  Runtime runtime(1);
  int hits = 0;
  runtime.schedule([&] {
    CHECK(runtime.add_event(pair[0], Runtime::READ, [&] { ++hits; }) == 0);
    CHECK(runtime.add_event(pair[0], Runtime::WRITE, [] { CHECK(false); }) == 0);
    CHECK(runtime.del_event(pair[0], Runtime::WRITE, false));
    CHECK(write(pair[1], "x", 1) == 1);
  });
  runtime.stop();
  CHECK(hits == 1);
  close(pair[0]);
  close(pair[1]);
}

void cancellation() {
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  CHECK(FdManager::Instance().create_FdCtx(pair[0]));
  Runtime runtime(3);
  std::promise<void> waiting;
  std::atomic<int> resumed{0};
  runtime.schedule([&] {
    // 同一线程的下一任务只能在 recv 已挂起之后执行。
    runtime.schedule([&] { waiting.set_value(); }, get_thread_id());
    char c;
    CHECK(recv(pair[0], &c, 1, 0) == -1 && errno == ECANCELED);
    ++resumed;
  });
  waiting.get_future().get();
  close(pair[0]);
  runtime.stop();
  CHECK(resumed == 1);
  close(pair[1]);
}

void deadlines() {
  Runtime runtime(4);
  std::atomic<int> done{0};
  for (int i = 0; i < 64; ++i)
    runtime.schedule([&, i] {
      int pair[2];
      CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
      CHECK(FdManager::Instance().create_FdCtx(pair[0]));
      timeval limit{0, 5000};
      CHECK(setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);
      char c;
      CHECK(recv(pair[0], &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
      if (i == 0) CHECK(recv(pair[0], &c, 1, 0) == -1 && errno == ETIMEDOUT);
      runtime.add_timer(5, [out = pair[1]] { CHECK(send(out, "a", 1, 0) == 1); });
      int n = recv(pair[0], &c, 1, 0);
      if (n < 0) CHECK(errno == ETIMEDOUT);
      limit.tv_sec = 1;
      CHECK(setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);
      if (n < 0) {
        n = recv(pair[0], &c, 1, 0);
      }
      CHECK(n == 1 && c == 'a');
      // 上一轮即使有已入队的过期回调，也不能取消本轮读取。
      runtime.add_timer(5, [out = pair[1]] { CHECK(send(out, "b", 1, 0) == 1); });
      CHECK(recv(pair[0], &c, 1, 0) == 1 && c == 'b');
      close(pair[0]);
      close(pair[1]);
      ++done;
    });
  runtime.stop();
  CHECK(done == 64);
}

void fibers() {
  auto fiber = std::make_shared<Fiber>([] { Fiber::yield_to_hold(); }, 256 * 1024);
  CHECK(fiber->get_stack_size() == 256 * 1024);
  fiber->enter();
  CHECK(fiber->get_state() == Fiber::HOLD);
  fiber->enter();
  CHECK(fiber->get_state() == Fiber::TERMINATED);
  Runtime runtime(1, "reuse", 192 * 1024);
  std::array<uintptr_t, 2> addresses{};
  for (int i = 0; i < 2; ++i)
    runtime.schedule([&, i] {
      CHECK(Fiber::s_get_this()->get_stack_size() == 192 * 1024);
      addresses[i] = reinterpret_cast<uintptr_t>(Fiber::s_get_this().get());
    });
  runtime.stop();
  CHECK(addresses[0] && addresses[0] == addresses[1]);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  std::string test = argv[1];
  if (test == "timers")
    timers();
  else if (test == "lifecycle")
    lifecycle();
  else if (test == "scheduler")
    scheduler();
  else if (test == "burst")
    burst();
  else if (test == "server")
    server();
  else if (test == "hooks")
    hooks();
  else if (test == "events")
    events();
  else if (test == "cancellation")
    cancellation();
  else if (test == "deadlines")
    deadlines();
  else if (test == "fibers")
    fibers();
  else
    CHECK(false);
}
