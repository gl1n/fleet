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

#include "hook.h"
#include "log.h"
#include "tcp_server.h"
#include "utils.h"

using namespace fleet;

#define CHECK(expr)                                                                           \
  do {                                                                                        \
    if (!(expr)) {                                                                            \
      std::fprintf(stderr, "%s:%d %s failed (errno=%d)\n", __FILE__, __LINE__, #expr, errno); \
      std::abort();                                                                           \
    }                                                                                         \
  } while (false)

struct Timers : TimerManager {
  void on_timer_inserted_front() override {}
};

void timers() {
  Timers t;
  int hits[1000] = {};
  std::vector<Timer::Ptr> handles;
  for (int i = 0; i < 1000; ++i) handles.push_back(t.add_timer(0, [&, i] { ++hits[i]; }));
  for (int i = 0; i < 1000; i += 2) CHECK(handles[i]->cancel());
  for (auto &cb : t.list_expired_cb()) cb();
  for (int i = 0; i < 1000; ++i) CHECK(hits[i] == i % 2);
  CHECK(!t.has_timer());
  CHECK(!handles[1]->cancel());
  auto repeat = t.add_timer(
      10000, [] {}, true);
  CHECK(repeat->refresh());
  CHECK(repeat->reset(0, true));
  CHECK(t.list_expired_cb().size() == 1);
  CHECK(repeat->cancel());
}

void burst() {
  std::atomic<int> done{0};
  IOManager iom(4);
  CHECK(!is_hook_enable());
  for (int i = 0; i < 300; ++i)
    iom.schedule([&] {
      int tid = get_thread_id();
      usleep(10000);
      CHECK(tid == get_thread_id());
      ++done;
    });
  iom.stop();
  CHECK(done == 300);
}

void scheduler() {
  Scheduler sc(3);
  sc.start();
  std::promise<int> target;
  sc.schedule([&] { target.set_value(get_thread_id()); });
  int tid = target.get_future().get();
  std::atomic<int> done{0};
  for (int i = 0; i < 150; ++i)
    sc.schedule(
        [&] {
          CHECK(get_thread_id() == tid);
          Fiber::yield_to_ready();
          CHECK(get_thread_id() == tid);
          ++done;
        },
        tid);
  sc.schedule([&] {
    sc.schedule(Fiber::s_get_this());
    Fiber::yield_to_hold();
    ++done;
  });
  sc.stop();
  CHECK(done == 151);
  auto extra = std::make_shared<Fiber>([] {});
  bool invalid = false;
  try {
    sc.schedule(extra, -2);
  } catch (const std::invalid_argument &) {
    invalid = true;
  }
  CHECK(invalid);
  sc.start();
  sc.schedule(extra);
  sc.stop();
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
  IOManager iom(2);
  std::make_shared<TCPServer>(100, &iom, &iom).reset();
  auto srv = std::make_shared<Echo>(2000, &iom, &iom);
  CHECK(srv->bind(Address::lookup_any_IPAddress("127.0.0.1:0")));
  srv->start();
  srv->start();
  auto addr = srv->address();
  std::promise<void> echoed;
  iom.schedule([&] {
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
  iom.stop();
  CHECK(weak.expired());
}

void hooks() {
  LogEvent event(LogLevel::Info, "example.cpp", "fn", 1);
  CHECK(event._file == "example.cpp");
  int p[2];
  CHECK(pipe(p) == 0);
  IOManager iom;
  iom.schedule([&] {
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
  iom.stop();
  close(p[0]);
  close(p[1]);
}
void events() {
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  IOManager iom(1);
  int hits = 0;
  iom.schedule([&] {
    CHECK(iom.add_event(pair[0], IOManager::READ, [&] { ++hits; }) == 0);
    CHECK(iom.add_event(pair[0], IOManager::WRITE, [] { CHECK(false); }) == 0);
    CHECK(iom.del_event(pair[0], IOManager::WRITE, false));
    CHECK(write(pair[1], "x", 1) == 1);
  });
  iom.stop();
  CHECK(hits == 1);
  close(pair[0]);
  close(pair[1]);
}

void cancellation() {
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  CHECK(FdManager::Instance().create_FdCtx(pair[0]));
  IOManager iom(3);
  std::promise<void> waiting;
  std::atomic<int> resumed{0};
  iom.schedule([&] {
    // 同一线程的下一任务只能在 recv 已挂起之后执行。
    iom.schedule([&] { waiting.set_value(); }, get_thread_id());
    char c;
    CHECK(recv(pair[0], &c, 1, 0) == -1 && errno == ECANCELED);
    ++resumed;
  });
  waiting.get_future().get();
  close(pair[0]);
  iom.stop();
  CHECK(resumed == 1);
  close(pair[1]);
}

void deadlines() {
  IOManager iom(4);
  std::atomic<int> done{0};
  for (int i = 0; i < 64; ++i)
    iom.schedule([&, i] {
      int pair[2];
      CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
      CHECK(FdManager::Instance().create_FdCtx(pair[0]));
      timeval limit{0, 5000};
      CHECK(setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);
      char c;
      CHECK(recv(pair[0], &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
      if (i == 0) CHECK(recv(pair[0], &c, 1, 0) == -1 && errno == ETIMEDOUT);
      iom.add_timer(5, [out = pair[1]] { CHECK(send(out, "a", 1, 0) == 1); });
      int n = recv(pair[0], &c, 1, 0);
      if (n < 0) CHECK(errno == ETIMEDOUT);
      limit.tv_sec = 1;
      CHECK(setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);
      if (n < 0) {
        n = recv(pair[0], &c, 1, 0);
      }
      CHECK(n == 1 && c == 'a');
      // 上一轮即使有已入队的过期回调，也不能取消本轮读取。
      iom.add_timer(5, [out = pair[1]] { CHECK(send(out, "b", 1, 0) == 1); });
      CHECK(recv(pair[0], &c, 1, 0) == 1 && c == 'b');
      close(pair[0]);
      close(pair[1]);
      ++done;
    });
  iom.stop();
  CHECK(done == 64);
}

void fibers() {
  auto fiber = std::make_shared<Fiber>([] {}, 256 * 1024);
  CHECK(fiber->get_stack_size() == 256 * 1024);
  fiber->enter();
  CHECK(fiber->get_state() == Fiber::TERMINATED);
  Scheduler sc(1, "reuse", 192 * 1024);
  sc.start();
  std::array<uintptr_t, 2> addresses{};
  for (int i = 0; i < 2; ++i)
    sc.schedule([&, i] {
      CHECK(Fiber::s_get_this()->get_stack_size() == 192 * 1024);
      addresses[i] = reinterpret_cast<uintptr_t>(Fiber::s_get_this().get());
    });
  sc.stop();
  CHECK(addresses[0] && addresses[0] == addresses[1]);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  std::string test = argv[1];
  if (test == "timers")
    timers();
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
