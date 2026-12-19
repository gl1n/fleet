## 一个C++协程网络库

### 构建和回归测试

在 Linux 上使用 CMake 和支持 C++14 的编译器。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j4
(cd build && ctest --output-on-failure)
```

CTest 只运行有限时长的本机测试。需要外网、持续监听或演示断言的示例仍可单独运行。

### 调度和退出

- `Scheduler` 和 `IOManager` 的第三个构造参数可以指定回调协程栈大小，单位为字节，传 0 时默认 128 KiB。
- 未指定线程的新任务轮流入队。协程首次运行后固定在该线程恢复，指定无效线程或要求迁移已有协程会抛出 `std::invalid_argument`。
- 在工作线程外调用调度器的 `stop()` 等待已有任务完成。先停止 TCP 服务、取消循环定时器并结束仍在等待的连接。服务停止接收新连接后，已有连接由各自的处理函数结束。
- `IOManager` 工作线程中的受管 socket 在等待超时时返回 `ETIMEDOUT`，主动取消等待返回 `ECANCELED`。普通文件和未登记的 fd 沿用系统调用行为。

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
