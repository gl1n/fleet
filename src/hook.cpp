#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <utility>

#include "fd_manager.h"
#include "fiber.h"
#include "hook.h"
#include "runtime.h"
#include "log.h"
#include "macro.h"
#include "timer.h"
#include "utils.h"

static uint64_t s_connect_timeout = 5000;

namespace fleet {
static thread_local bool t_hook_enable = false;

// 根据需要定义XX宏，然后才能使用HOOK_FUN宏
#define HOOK_FUN(XX) \
  XX(sleep)          \
  XX(usleep)         \
  XX(nanosleep)      \
  XX(socket)         \
  XX(connect)        \
  XX(accept)         \
  XX(read)           \
  XX(readv)          \
  XX(recv)           \
  XX(recvfrom)       \
  XX(recvmsg)        \
  XX(write)          \
  XX(writev)         \
  XX(send)           \
  XX(sendto)         \
  XX(sendmsg)        \
  XX(close)          \
  XX(fcntl)          \
  XX(ioctl)          \
  XX(getsockopt)     \
  XX(setsockopt)     \
  XX(pipe)

void hook_init() {
  // 记录系统库的函数
#define XX(name) name##_p = (name##_type)dlsym(RTLD_NEXT, #name);
  HOOK_FUN(XX)
#undef XX
}  // hook_init() end

struct _HookIniter {
  _HookIniter() { hook_init(); }
};
static _HookIniter s_hook_initer;  // 保证main函数执行前已经完成了hook初始化

bool is_hook_enable() { return t_hook_enable; }

void set_hook_enable(bool flag) { t_hook_enable = flag; }

}  // namespace fleet

template <typename OriginFun, typename... Args>
static ssize_t do_io(int fd, OriginFun func, fleet::Runtime::Event event, int timeout_so, Args &&...args) {
  auto call = [&] { return func(fd, std::forward<Args>(args)...); };
  auto *runtime = fleet::is_hook_enable() ? fleet::Runtime::s_get_this() : nullptr;
  if (!runtime) return call();
  auto ctx = fleet::FdManager::Instance().get_FdCtx(fd);
  if (!ctx || !ctx->is_socket() || ctx->get_user_nonblock()) return call();

  auto timeout = ctx->get_timeout(timeout_so);
  auto start = fleet::get_elapsed_ms();
  while (!ctx->is_close()) {
    auto n = call();
    if (n != -1 || (errno != EINTR && errno != EAGAIN)) return n;
    if (errno == EINTR) continue;
    auto remaining = timeout;
    if (timeout != UINT64_MAX) {
      auto elapsed = fleet::get_elapsed_ms() - start;
      if (elapsed >= timeout) {
        errno = ETIMEDOUT;
        return -1;
      }
      remaining -= elapsed;
    }
    if (runtime->wait_event(fd, event, remaining, ctx) < 0) return -1;
  }
  errno = EBADF;
  return -1;
}

static bool suspend_for(uint64_t ms) {
  auto *runtime = fleet::is_hook_enable() ? fleet::Runtime::s_get_this() : nullptr;
  if (!runtime) return false;
  runtime->add_timer(ms, [runtime, fiber = fleet::Fiber::s_get_this()] { runtime->schedule(fiber); });
  fleet::Fiber::yield_to_hold();
  return true;
}

extern "C" {
// 定义头文件中声明的函数指针
#define XX(name) name##_type name##_p = nullptr;
HOOK_FUN(XX)
#undef XX

unsigned int sleep(unsigned int seconds) { return suspend_for(uint64_t(seconds) * 1000) ? 0 : sleep_p(seconds); }

int usleep(useconds_t usec) { return suspend_for((uint64_t(usec) + 999) / 1000) ? 0 : usleep_p(usec); }

int nanosleep(const struct timespec *req, struct timespec *rem) {
  if (!fleet::is_hook_enable() || !req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000)
    return nanosleep_p(req, rem);
  uint64_t ms = uint64_t(req->tv_sec) * 1000 + (req->tv_nsec + 999999) / 1000000;
  return suspend_for(ms) ? 0 : nanosleep_p(req, rem);
}

int socket(int domain, int type, int protocol) {
  int fd = socket_p(domain, type, protocol);
  if (!fleet::t_hook_enable) {
    return fd;
  }
  if (fd == -1) {
    return fd;
  }
  // 创建关于fd的FdCtx
  fleet::FdManager::Instance().create_FdCtx(fd);
  return fd;
}

int connect_with_timeout(int fd, const struct sockaddr *address, socklen_t len, uint64_t timeout_ms) {
  auto *runtime = fleet::is_hook_enable() ? fleet::Runtime::s_get_this() : nullptr;
  auto ctx = runtime ? fleet::FdManager::Instance().get_FdCtx(fd) : nullptr;
  if (!ctx || !ctx->is_socket() || ctx->get_user_nonblock()) return connect_p(fd, address, len);
  int rc = connect_p(fd, address, len);
  if (rc == 0 || errno != EINPROGRESS) return rc;
  if (runtime->wait_event(fd, fleet::Runtime::WRITE, timeout_ms, ctx) < 0) return -1;

  int error = 0;
  socklen_t size = sizeof(error);
  if (getsockopt_p(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0) return -1;
  if (!error) return 0;
  errno = error;
  return -1;
}

int connect(int socket, const struct sockaddr *address, socklen_t address_len) {
  return connect_with_timeout(socket, address, address_len, s_connect_timeout);
}

int accept(int socket, struct sockaddr *address, socklen_t *address_len) {
  // socket是服务端，fd是客户端
  int fd = do_io(socket, accept_p, fleet::Runtime::READ, SO_RCVTIMEO, address, address_len);
  if (fd >= 0 && fleet::is_hook_enable()) {
    fleet::FdManager::Instance().create_FdCtx(fd);
  }
  return fd;
}

#ifdef __GLIBC__
// 启用 FORTIFY 后 libc 可能直接调用带长度校验的入口。每次重试仍由 libc 检查缓冲区。
ssize_t __read_chk(int fd, void *buf, size_t len, size_t capacity) {
  static auto checked = reinterpret_cast<decltype(&__read_chk)>(dlsym(RTLD_NEXT, "__read_chk"));
  return do_io(fd, checked, fleet::Runtime::READ, SO_RCVTIMEO, buf, len, capacity);
}

ssize_t __recv_chk(int fd, void *buf, size_t len, size_t capacity, int flags) {
  static auto checked = reinterpret_cast<decltype(&__recv_chk)>(dlsym(RTLD_NEXT, "__recv_chk"));
  if (flags & MSG_DONTWAIT) return checked(fd, buf, len, capacity, flags);
  return do_io(fd, checked, fleet::Runtime::READ, SO_RCVTIMEO, buf, len, capacity, flags);
}

ssize_t __recvfrom_chk(int fd, void *buf, size_t len, size_t capacity, int flags, sockaddr *addr, socklen_t *size) {
  static auto checked = reinterpret_cast<decltype(&__recvfrom_chk)>(dlsym(RTLD_NEXT, "__recvfrom_chk"));
  if (flags & MSG_DONTWAIT) return checked(fd, buf, len, capacity, flags, addr, size);
  return do_io(fd, checked, fleet::Runtime::READ, SO_RCVTIMEO, buf, len, capacity, flags, addr, size);
}
#endif

ssize_t read(int fd, void *buf, size_t count) {
  return do_io(fd, read_p, fleet::Runtime::READ, SO_RCVTIMEO, buf, count);
}

ssize_t readv(int fd, const struct iovec *iov, int iovcnt) {
  return do_io(fd, readv_p, fleet::Runtime::READ, SO_RCVTIMEO, iov, iovcnt);
}

ssize_t recv(int sockfd, void *buf, size_t len, int flags) {
  if (flags & MSG_DONTWAIT) return recv_p(sockfd, buf, len, flags);
  return do_io(sockfd, recv_p, fleet::Runtime::READ, SO_RCVTIMEO, buf, len, flags);
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags, struct sockaddr *src_addr, socklen_t *addrlen) {
  if (flags & MSG_DONTWAIT) return recvfrom_p(sockfd, buf, len, flags, src_addr, addrlen);
  return do_io(sockfd, recvfrom_p, fleet::Runtime::READ, SO_RCVTIMEO, buf, len, flags, src_addr, addrlen);
}

ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags) {
  if (flags & MSG_DONTWAIT) return recvmsg_p(sockfd, msg, flags);
  return do_io(sockfd, recvmsg_p, fleet::Runtime::READ, SO_RCVTIMEO, msg, flags);
}

ssize_t write(int fd, const void *buf, size_t count) {
  return do_io(fd, write_p, fleet::Runtime::WRITE, SO_SNDTIMEO, buf, count);
}

ssize_t writev(int fd, const struct iovec *iov, int iovcnt) {
  return do_io(fd, writev_p, fleet::Runtime::WRITE, SO_SNDTIMEO, iov, iovcnt);
}

ssize_t send(int socket, const void *msg, size_t len, int flags) {
  if (flags & MSG_DONTWAIT) return send_p(socket, msg, len, flags);
  return do_io(socket, send_p, fleet::Runtime::WRITE, SO_SNDTIMEO, msg, len, flags);
}

ssize_t sendto(int socket, const void *msg, size_t len, int flags, const struct sockaddr *to, socklen_t tolen) {
  if (flags & MSG_DONTWAIT) return sendto_p(socket, msg, len, flags, to, tolen);
  return do_io(socket, sendto_p, fleet::Runtime::WRITE, SO_SNDTIMEO, msg, len, flags, to, tolen);
}

ssize_t sendmsg(int socket, const struct msghdr *msg, int flags) {
  if (flags & MSG_DONTWAIT) return sendmsg_p(socket, msg, flags);
  return do_io(socket, sendmsg_p, fleet::Runtime::WRITE, SO_SNDTIMEO, msg, flags);
}

int close(int fd) {
  auto &manager = fleet::FdManager::Instance();
  if (auto ctx = manager.get_FdCtx(fd)) {
    ctx->cancel_waits();
    manager.del_FdCtx(fd);
  }
  if (auto *runtime = fleet::Runtime::s_get_this()) runtime->del_and_trigger_all(fd);
  return close_p(fd);
}

int fcntl(int fd, int cmd, ...) {
  va_list va;
  // va_start的第二个参数应该传入...之前的那个参数
  va_start(va, cmd);
  switch (cmd) {
    case F_SETFL: {
      int arg = va_arg(va, int);
      va_end(va);
      fleet::FdCtx::Ptr ctx = fleet::FdManager::Instance().get_FdCtx(fd);
      if (!ctx || ctx->is_close() || !ctx->is_socket()) {
        return fcntl_p(fd, cmd, arg);
      }
      int rc = fcntl_p(fd, cmd, arg | O_NONBLOCK);
      if (!rc) ctx->set_user_nonblock(arg & O_NONBLOCK);
      return rc;
    }
    case F_GETFL: {
      va_end(va);
      // 直接执行用户的命令
      int arg = fcntl_p(fd, cmd);
      fleet::FdCtx::Ptr ctx = fleet::FdManager::Instance().get_FdCtx(fd);
      if (!ctx || ctx->is_close() || !ctx->is_socket()) {
        return arg;
      }
      if (arg < 0) return arg;
      // 但得根据用户之前的设置返回结果
      if (ctx->get_user_nonblock()) {
        return arg | O_NONBLOCK;
      } else {
        return arg & ~O_NONBLOCK;
      }
    }
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_SETFD:
    case F_SETOWN:
    case F_SETSIG:
    case F_SETLEASE:
    case F_NOTIFY:
#ifdef F_SETPIPE_SZ
    case F_SETPIPE_SZ:
#endif
    {
      int arg = va_arg(va, int);
      va_end(va);
      return fcntl_p(fd, cmd, arg);
    }
    case F_GETFD:
    case F_GETOWN:
    case F_GETSIG:
    case F_GETLEASE:
#ifdef F_GETPIPE_SZ
    case F_GETPIPE_SZ:
#endif
    {
      va_end(va);
      return fcntl_p(fd, cmd);
    }
    case F_SETLK:
    case F_SETLKW:
    case F_GETLK: {
      struct flock *arg = va_arg(va, struct flock *);
      va_end(va);
      return fcntl_p(fd, cmd, arg);
    }
    case F_GETOWN_EX:
    case F_SETOWN_EX: {
      struct f_owner_ex *arg = va_arg(va, struct f_owner_ex *);
      va_end(va);
      return fcntl_p(fd, cmd, arg);
    }
    default:
      va_end(va);
      return fcntl_p(fd, cmd);
  }
}

int ioctl(int fd, unsigned long request, ...) noexcept {
  if (request == FIOCLEX || request == FIONCLEX) return ioctl_p(fd, request);
  va_list args;
  va_start(args, request);
  void *arg = va_arg(args, void *);
  va_end(args);
  if (request != FIONBIO || !arg) return ioctl_p(fd, request, arg);
  auto ctx = fleet::FdManager::Instance().get_FdCtx(fd);
  if (!ctx || !ctx->is_socket()) return ioctl_p(fd, request, arg);
  int enabled = 1;
  int rc = ioctl_p(fd, FIONBIO, &enabled);
  if (!rc) ctx->set_user_nonblock(*static_cast<int *>(arg) != 0);
  return rc;
}

int getsockopt(int socket, int level, int option_name, void *option_value, socklen_t *option_len) {
  return getsockopt_p(socket, level, option_name, option_value, option_len);
}

int setsockopt(int fd, int level, int option, const void *value, socklen_t len) {
  int rc = setsockopt_p(fd, level, option, value, len);
  if (!rc && level == SOL_SOCKET && (option == SO_RCVTIMEO || option == SO_SNDTIMEO)) {
    if (auto ctx = fleet::FdManager::Instance().get_FdCtx(fd)) {
      const auto *tv = static_cast<const timeval *>(value);
      uint64_t ms = uint64_t(tv->tv_sec) * 1000 + (tv->tv_usec + 999) / 1000;
      ctx->set_timeout(option, ms ? ms : UINT64_MAX);
    }
  }
  return rc;
}

int pipe(int fd[2]) { return pipe_p(fd); }
}
