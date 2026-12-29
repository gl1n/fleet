## 一个C++协程网络库

### 构建和回归测试

在 Linux 上安装 Bazelisk 和支持 C++14 的编译器。项目通过 `.bazelversion` 固定 Bazel 9.4.0，首次构建需要联网下载依赖。

```bash
bazel build //...
bazel test //...
```

- `bazel build //:fleet` 单独构建静态库，产物为 `bazel-bin/libfleet_static.a`。
- `bazel test //tests:test_thread` 检查线程名称、线程 ID 和互斥计数。用 `bazel test //tests:runtime_deadlines` 单独运行超时回归测试。
- `bazel run //examples:fiber2` 运行协程示例。[示例](examples/)的目标名取自文件名，省略 `.cpp`。部分示例需要外网、持续监听或故意触发断言，`bazel test //...` 不会运行它们。
- `bazel build -c dbg //...` 构建调试版本，`bazel test -c opt //...` 验证优化版本。

使用 clangd 时，构建后执行 `python3 tools/compile_commands.py`，在仓库根目录生成 `compile_commands.json`。如果使用了 `-c dbg` 或 `-c opt`，生成时传入相同参数。

### Fiber 和 Runtime

`Fiber` 保存执行栈和暂停位置。单独使用时，调用 `enter()` 执行到下一次让出或结束，示例见 [fiber2.cpp](examples/fiber2.cpp)。

`Runtime` 负责调度协程、等待 I/O 和处理定时器。下面的例子只用一个工作线程，依次打印 A、B、C。

```cpp
#include <cstdio>
#include "runtime.h"

int main() {
  fleet::Runtime runtime(1);
  runtime.schedule([&] {
    std::puts("A");
    runtime.schedule([] { std::puts("B"); });
    fleet::Fiber::yield_to_ready();
    std::puts("C");
  });
  runtime.stop();
}
```

打印 A 后，任务 B 已经排队。`yield_to_ready()` 让当前协程排到 B 后面，所以 B 先执行。换成 `yield_to_hold()` 时，调用方需要保留协程并安排唤醒，例如在 I/O 就绪或定时器到期后调用 `schedule(fiber)`。

#### 从旧接口迁移

将 `scheduler.h`、`iomanager.h` 换成 `runtime.h`，将 `Scheduler`、`IOManager` 换成 `Runtime`。构造时自动启动，所有工作线程默认启用 Hook。原来传给 `Fiber` 构造函数的第三个布尔参数已移除。

### 调度和退出

- `Runtime(线程数, 名称, 协程栈大小)` 的栈大小以字节为单位，传 0 时默认 128 KiB。
- 未指定线程的新任务轮流入队。协程首次运行后固定在该线程恢复，指定无效线程或要求迁移已有协程会抛出 `std::invalid_argument`。
- 在工作线程外调用 `stop()` 或析构 `Runtime`，等待已有任务、定时器和 I/O 等待结束。先停止提交新任务、停止 TCP 服务、取消不再需要的定时器并结束仍在等待的连接。停止后可以调用 `start()` 重新启动。
- `Runtime::s_get_this()` 在工作线程内返回当前实例，在外部返回空指针。受管 socket 在工作线程中等待超时返回 `ETIMEDOUT`，主动取消等待返回 `ECANCELED`。普通文件和未登记的 fd 沿用系统调用行为。

### FdRegistry 与分片基准

`fd_registry.h` 中的 `FdRegistry::instance()` 是进程共享的注册表。每个分片有独立的读写锁和哈希表，所有路径按 `fd % N` 选择同一个分片。默认 N 为 64，与 Runtime 和 Worker 的数量无关。分片只隔离不同分片之间的锁竞争，同一 fd 的等待归属仍由 `FdContext` 管理。

```cpp
auto &registry = fleet::FdRegistry::instance();
auto ctx = registry.get_or_create(fd);  // 登记并接管 socket
auto current = registry.get(fd);        // 只查已接管的 fd
registry.remove(fd);                    // 取消等待，移除记录，保留系统 fd
```

正常关闭直接调用 `close(fd)`，Hook 会同时清理记录。迁移旧代码时，将 `fd_manager.h`、`FdManager`、`FdCtx` 替换为 `fd_registry.h`、`FdRegistry`、`FdContext`。原来的 `Instance()`、`get_FdCtx()`、`create_FdCtx()`、`del_FdCtx()` 分别改为 `instance()`、`get()`、`get_or_create()`、`remove()`。

运行 `python3 benchmarks/run_fd_registry.py` 对比分片数。负载定义、编译选项和实测结果见[分片基准](benchmarks/README.md)。

### 跨线程关闭与取消

- `Runtime::add_event()` 和 Hook 的 I/O 等待共用一个 fd 的监听记录。仅注册事件不会修改原始 socket 的阻塞模式，也不会自动启用 Hook。
- 同一 fd 有监听时由一个 Runtime 负责。重复注册同一方向返回 `EEXIST`，另一个 Runtime 尝试注册返回 `EBUSY`。最后一个监听结束后即可换 Runtime。停止期间及停止后，外部线程的新注册返回 `ECANCELED`。
- 可从普通线程或其他 Runtime 调用 `Socket::cancel_read()`、`cancel_write()`、`cancel_accept()` 和 `cancel_all()`。成功取消返回 `true`，没有对应等待返回 `false`。取消保留连接，后续可重新等待。
- 通过 `close()` 关闭 fd 时，框架先取消所有监听。取消会让挂起的 Hook 调用返回 `-1` 并设置 `errno = ECANCELED`，显式注册的回调则在原 Runtime 执行一次。回调执行时 fd 可能已经关闭，不能把回调触发视为仍可读写的保证。只想撤销显式回调时，可在关闭前调用 `del_event(fd, event, false)`。

### 源码阅读顺序

1. [fiber.cpp](src/fiber.cpp) 中的 `enter()` 和 `yield()` 负责在协程栈与线程原始栈之间切换。
2. [runtime.cpp](src/runtime.cpp) 中的 `run()` 从队列取任务，`execute()` 恢复协程，`dispatch_ready()` 把就绪事件和到期回调送回队列。
3. [runtime_io.cpp](src/runtime_io.cpp) 中的 `wait_event()` 登记等待并让出执行权。`complete_locked()` 统一处理就绪、超时和取消，同一次等待只完成一次。
4. [poller.cpp](src/poller.cpp) 封装 Linux 事件监听，[timer.cpp](src/timer.cpp) 维护定时器队列。两者都不直接操作协程。
5. [hook.cpp](src/hook.cpp) 中的 `do_io()` 在读写暂时无法完成时调用 `wait_event()`，恢复后重试系统调用。

### 历史压测
```bash
❯ ./webbench -c 2000 -t 50 http://127.0.0.1:1234/
Webbench - Simple Web Benchmark 1.5
Copyright (c) Radim Kolar 1997-2004, GPL Open Source Software.

Benchmarking: GET http://127.0.0.1:1234/
2000 clients, running 50 sec.

Speed=2429830 pages/min, 2956290 bytes/sec.
Requests: 2024859 susceed, 0 failed.
```
