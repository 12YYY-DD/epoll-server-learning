# 阶段 1 复盘：网络层底层加固与工程化改造（V0 → V1）

> 本次改动不改变 HTTP 对外行为，而是聚焦于**稳定性、并发安全、资源生命周期、系统调用正确性与第一阶段性能优化**，补齐一个高并发 Linux 服务器最基础、也是考研复试最常被深挖的底层基本功。

---

## 一、本阶段涉及的核心技术栈总览

| 分类 | 技术栈 / API | 在本项目中的落地位置 |
| :--- | :--- | :--- |
| **Linux 信号处理** | `SIGPIPE` 忽略、`sigaction`、`SIGINT`/`SIGTERM`、Async-Signal-Safe | [main.cpp](../src/main.cpp)、[reactor.cpp](../src/reactor.cpp) |
| **Linux 网络与 I/O** | `socket(..., SOCK_NONBLOCK \| SOCK_CLOEXEC)`、`accept4`、`epoll_create1`、`eventfd`、`send(..., MSG_NOSIGNAL)`、`SOMAXCONN` | [reactor.cpp](../src/reactor.cpp) |
| **C++ 智能指针与并发** | `std::shared_ptr` + `std::weak_ptr`（解决 ABA/fd 复用）、`std::atomic`（`acquire`/`release` 内存序）、`std::mutex` | [connection.h](../include/connection.h)、[reactor.h](../include/reactor.h)、[reactor.cpp](../src/reactor.cpp) |
| **C++ 工程与生命周期** | RAII、成员析构顺序防 UAF、禁止拷贝（`= delete`）、头文件命名空间规范、分级日志 | [reactor.h](../include/reactor.h)、[threadpool.h](../include/threadpool.h)、[utils.h](../include/utils.h) |
| **质量与性能验证** | `-Wall -Wextra` 零告警、ASan/UBSan/LeakSanitizer、`wrk --latency`、底层 Socket 自动化测试 | [CMakeLists.txt](../CMakeLists.txt)、[test_server.py](../tests/test_server.py) |

---

## 二、逐项拆解：改了什么、为什么这么设计、怎么实现的？

### 1. 防进程莫名崩溃：`SIGPIPE` 双保险防护

* **背景与问题（V0 隐患）**：
  在 TCP 通信中，如果客户端已经异常断连（发来 `RST` 或关闭接收端），服务端第一次 `send()` 可能会触发对端回复 `RST`，**第二次再往这个 socket 写数据时，Linux 内核会直接向进程发送 `SIGPIPE` 信号**。`SIGPIPE` 的默认动作是**直接终止整个服务端进程**！一个恶意或网络波动的客户端就能把整台服务器打崩。
* **核心思想与方法**：
  采用**进程级 + 调用级双保险**：
  1. 在 [main.cpp](../src/main.cpp) 启动入口执行 `std::signal(SIGPIPE, SIG_IGN);`，全局忽略 `SIGPIPE`；
  2. 在 [reactor.cpp](../src/reactor.cpp) 的 `send()` 中传入标志位 `MSG_NOSIGNAL`，要求内核在写断开的连接时不要发信号，而是直接返回 `-1` 并置 `errno = EPIPE`，由我们的错误处理逻辑安全调用 `closeConnection(fd)` 回收连接。

---

### 2. 彻底杜绝异步回调的 `fd` 复用（ABA 问题）：`std::weak_ptr<Connection>`
* **背景与问题（V0 隐患）**：
  Linux 内核分配文件描述符遵循“**最小可用整数原则**”。在 V0 代码中，工作线程异步处理请求时只捕获了裸整数 `int client_fd`：
  1. 客户端 A 占用 `fd = 6` 发来请求，任务投递给线程池；
  2. 在工作线程还没算完的几毫秒内，客户端 A 断开，`fd = 6` 被关闭并从 `conns` 移除；
  3. 客户端 B 恰好连上来，内核立刻把刚空出来的 `fd = 6` 分给了客户端 B，存入 `conns[6]`；
  4. 工作线程算完客户端 A 的响应回到主线程，执行 `conns.find(6)`——**居然找到了**！于是把客户端 A 的数据错发给了客户端 B（严重串包事故）。
* **核心思想与方法（对象身份绑定 + 弱引用探测）**：
  * 给每个 `Connection` 分配全局单调递增的 `id` 和 `closed` 标记，由 Reactor 主线程的 `conns` 表独占持有 `std::shared_ptr<Connection>`。
  * 投递到工作线程的闭包不再捕获裸 `int fd`，而是捕获 **`std::weak_ptr<Connection> weakConn = conn;`**（既不延长已断连接的生命周期，又唯一绑定到了那一次连接对象本身）。
  * 任务回到主线程后执行：
    ```cpp
    auto target = weakConn.lock();
    if (!target || target->closed) {
        return;  // 原连接已关闭，即使 fd 已被新连接复用，也会安全丢弃
    }
    ```
  * **配套验证**：在 [test_server.py](../tests/test_server.py) 新增 `test_fd_reuse_storm`（连发 40 轮“粘包请求 → 强发 RST → 立刻新建连接”），高强度触发内核复用同一个 `fd`，验证零串包、零崩溃。

---

### 3. 写事件路径重构：修复 `handleWrite` Bug + Fast-Path 乐观直写
* **背景与问题（V0 隐患与瓶颈）**：
  1. **逻辑 Bug**：V0 的 `handleWrite()` 在 `send() < 0` 出错调用 `closeConnection(fd)` 后用的是 `break` 而不是 `return`，跳出循环后会继续往下判断 `writebuffer` 甚至对已关闭的 `fd` 调 `epoll_ctl`；且 `send() == 0` 未处理存在死循环风险。
  2. **性能浪费**：V0 每次回写响应时，无条件调用 `epoll_ctl(EPOLL_CTL_MOD, EPOLLOUT)` → 等下一轮 `epoll_wait` 唤醒 → 调 `send()` → 发完后再调 `epoll_ctl(EPOLL_CTL_MOD)` 取消 `EPOLLOUT`。对于绝大多数能一次塞进内核发送缓冲的小响应，平白多出了 **2 次 `epoll_ctl` 系统调用 + 1 轮事件循环等待延迟**。
* **核心思想与方法（Fast-Path 乐观直写 + 状态位去重）**：
  * 在 `Connection` 中增加 `bool writing` 标记当前是否已注册 `EPOLLOUT`，抽取统一方法 `flushWriteBuffer(conn)`：
    1. 响应追加到 `writebuffer` 后，**直接在主线程尝试循环 `send()`**；
    2. 遇到 `EINTR` 重试，遇到 `EAGAIN/EWOULDBLOCK` 说明内核发送缓冲满了，跳出循环并通过 `updateEpollWrite(conn, true)` 注册 `EPOLLOUT`；
    3. 遇到其他错误或 `n == 0` 时调用 `closeConnection()` 后**立刻 `return`**；
    4. 如果一次直写就把 `writebuffer` 发空且原先 `writing == false`，**全程零次 `epoll_ctl`**！只有写缓冲满的时候才退化为 `EPOLLOUT` 异步续发（慢路径 Slow-Path）。

---

### 4. 优雅停机（Graceful Shutdown）与 RAII 资源安全析构
* **背景与问题（V0 隐患）**：
  V0 的 `Reactor::run()` 是死循环 `while (true)`，没有析构函数也没有信号处理。按 `Ctrl+C` 或 `kill -TERM` 时进程被内核粗暴杀死：在途线程池任务被腰斩、文件描述符来不及关闭，且 **LeakSanitizer 无法在正常退出时检验内存泄漏**。
* **核心思想与方法（Async-Signal-Safe + 析构防 UAF）**：
  1. **信号处理必须异步信号安全**：在 [main.cpp](../src/main.cpp) 中用 `sigaction` 注册 `SIGINT`/`SIGTERM`（不设 `SA_RESTART`，使阻塞中的 `epoll_wait` 立即返回 `EINTR`）。信号回调里绝不加锁、绝不分配内存、绝不打印 `cout`，只做两件 POSIX 安全的事：原子设置 `running = false`，以及调用 `write(wakeupFd, &one, 8)` 唤醒 `epoll_wait`。
  2. **严格的退出与析构顺序（防线程池 Use-After-Free）**：
     如果先关闭 `wakeupFd`/`conns`，而工作线程还在运行并调用 `this->addTask(...)`，就会访问到已失效成员导致 UAF 崩溃！
     因此我们在 `ThreadPool` 增加了幂等的 `shutdown()`，并在 `~Reactor()` 中严格按三步退出，同时将 `ThreadPool pool` 声明在 `Reactor` 成员列表最末尾形成双重保障：
     * 第一步：`pool.shutdown()` 等待所有工作线程执行完在途任务并 `join()`；
     * 第二步：清空 `pendingTasks`，遍历关闭所有活跃客户端 `fd` 并清空 `conns`；
     * 第三步：依次关闭 `wakeupFd`、`sockfd`、`epfd`。
  3. **效果**：测试脚本发 `SIGTERM` 后服务端毫秒级退出并打印 `[INFO] Server stopped cleanly`，**LeakSanitizer 完成了全生命周期零泄漏校验**！

---

### 5. Linux 系统调用规范化与 ET 边缘触发铁律
* **消除隐藏的 `fd` 泄漏与多余系统调用**：
  * 使用 `socket(..., SOCK_NONBLOCK | SOCK_CLOEXEC)`、`accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)`、`epoll_create1(EPOLL_CLOEXEC)`、`eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)`，一步完成非阻塞与 `FD_CLOEXEC` 设置（避免将来 `fork/exec` 子进程继承无关 fd，且 `accept4` 比 `accept + fcntl` 省一次系统调用）。
  * `listen(sockfd, SOMAXCONN)` 替代写死的 `10`，避免高并发建连时全连接队列溢出丢包。
* **严格遵守 `EPOLLET`（边缘触发）读尽原则**：
  * `handleWakeup()` 改为 `while (true)` 循环 `read(wakeupFd, ...)` 直到 `EAGAIN`，并处理所有 `read`/`write` 返回值，**彻底清零了 V0 的 2 条 `-Wunused-result` 编译告警**。
* **系统调用健壮性**：
  * 构造阶段所有关键系统调用（`socket`/`setsockopt`/`bind`/`listen`/`epoll_create1`/`eventfd`/`epoll_ctl`）全部校验返回值，失败时释放已申请 fd 并抛出包含 `strerror(errno)` 的 `std::runtime_error`。

---

### 6. 热路径减负与工程规范清理
* **分级线程安全日志**（[utils.h](../include/utils.h)、[utils.cpp](../src/utils.cpp)）：
  * 移除热路径上每次请求近 10 次的 `std::cout << ... << std::endl`（多线程抢全局锁 + `endl` 强制刷缓冲进内核 `write` 是 V0 的头号性能杀手）。
  * 引入 `DEBUG / INFO / WARN / ERROR` 四级日志（默认 `INFO`，支持 `LOG_LEVEL=DEBUG` 环境变量动态开启调试日志），内部加锁防止多线程输出交错，以 `'\n'` 替代 `std::endl`。
* **连接表与超时检查优化**：
  * `conns` 由 `std::map`（红黑树 $O(\log N)$）换为 `std::unordered_map`（哈希表均摊 $O(1)$）。
  * `handleRead` 只要 `recv > 0` 即更新 `conn->lastActive`（防止慢速大包在未收齐 `\r\n\r\n` 前被误杀）。
  * 超时检查增加节流：至少间隔 1 秒才扫描一次 `checkTimeouts()`，不再每次 `epoll_wait` 返回都全表空转（阶段 3 将进一步用小根堆/时间轮优化为 $O(\log N)$）。
* **C++ 头文件卫生**：
  * 全部 6 个头文件彻底移除 `using namespace std;`，给 `HttpResponse::statusCode` 增加默认值 `200` 防止未初始化读取，禁止 `Reactor` 和 `ThreadPool` 拷贝构造/拷贝赋值。

---

## 三、V0 vs V1 实测验收与性能对比

### 1. 质量体检结果（`./scripts/test.sh asan --with-timeout`）
* **编译告警（`-Wall -Wextra`）**：V0 `2 条告警` → **V1 `0 告警`**
* **自动化测试**：**7 / 7 全通过**（含 10s+ 空闲超时与高并发 `fd` 复用风暴测试）
* **内存体检（ASan + UBSan + LeakSanitizer）**：优雅退出闭环生效，**0 报错、0 泄漏**

### 2. Release 压测对比（Ubuntu 20.04 4 vCPU，`wrk -t4 -c100 -d10s --latency`）

| 指标 | V0 基线 | V1 底层加固 | 变化幅度 |
| :--- | :---: | :---: | :---: |
| **QPS（Requests/sec）** | 10,342.70 | **14,984.77** | **+44.9%** |
| **平均延迟（Avg）** | 9.48 ms | **6.77 ms** | **-28.6%** |
| **P50 延迟** | 9.30 ms | **5.59 ms** | **-39.9%** |
| **P99 延迟** | 24.35 ms | **19.99 ms** | **-17.9%** |
| **最大延迟毛刺（Max）** | 221.31 ms | **33.44 ms** | **-84.9%** |
| **Socket 错误数** | 0 | **0** | 稳定 |

### 3. 深度思考：为什么 V1 只有 ~1.5 万 QPS？（为阶段 3 埋下伏笔）
去掉同步 `cout` 和冗余 `epoll_ctl` 后，最大毛刺直降 85%、QPS 提升 45%，但仍停在 1.5 万左右，原因非常清晰：
> **当前即使是 100 字节的极轻量静态 HTML 响应，也必须走完一次“主线程 → 锁线程池 + 唤醒工作线程 → 锁主线程任务队列 + `eventfd` 写/读唤醒主线程”的双程跨线程切换。**
> 线程间锁争用和上下文切换开销，远大于拼装 100 字节字符串本身！

这正是我们后续在**阶段 3** 演进为 **主从 Reactor（One Loop Per Thread）** 的直接实验依据：让每个 Sub Reactor 线程在本地闭环完成网络 IO 与轻量 HTTP 响应，消除无谓的跨线程切换与锁争用，届时 QPS 会实现数量级跃升。

---

## 四、考研复试高频追问与答题要点（本阶段必会）

1. **Q：你的服务器为什么要在多线程回调中用 `weak_ptr<Connection>` 而不是直接传 `fd`？**
   * **答**：防止 `fd` 复用的 ABA 问题。Linux 内核会优先复用刚关闭的最小 fd；若旧连接在工作线程计算期间断开，新连接可能拿到相同 fd，传裸 `fd` 会把旧响应错发给新连接。传 `weak_ptr` 既不会因工作线程持有引用而拖延连接销毁，又能在回主线程 `lock()` 时精确判断原连接对象是否仍存活。
2. **Q：为什么客户端异常断连可能导致服务器直接崩溃？怎么防？**
   * **答**：往已收到对端 `RST` 的 socket 继续写数据会触发 `SIGPIPE` 信号，默认行为是杀掉整个进程。解决方案是进程启动时 `signal(SIGPIPE, SIG_IGN)`，并在 `send()` 时加 `MSG_NOSIGNAL`，把崩溃转化为 `EPIPE` 错误码后平滑关闭连接。
3. **Q：写事件为什么不直接注册 `EPOLLOUT`，而是先“乐观直写”？**
   * **答**：内核 TCP 发送缓冲区绝大多数时候都是空闲的。如果每次发包都先 `epoll_ctl(MOD, EPOLLOUT)` 等下一轮 `epoll_wait` 再发、发完再取消，会多出 2 次系统调用和 1 次事件循环延迟；先在主线程直接 `send()`，只有遇到 `EAGAIN` 发不完时才注册 `EPOLLOUT`，大幅降低小包延迟和系统调用开销。
4. **Q：信号处理函数里能直接加锁关闭连接或打印日志吗？你是怎么做优雅停机的？**
   * **答**：不能，因为信号可能打断正在持有同一把锁的代码，造成死锁（必须只调用 POSIX Async-Signal-Safe 函数）。我们的做法是在 `SIGINT/SIGTERM` 回调中只做无锁原子写 `running = false` + `write(wakeupFd)` 唤醒 `epoll_wait`，让主循环自然退出，再按“先停线程池 `join()` → 再关客户端连接 → 最后关 `wakeupFd/sockfd/epfd`”的顺序析构，彻底避免工作线程 UAF。
5. **Q：`epoll` 的 ET（边缘触发）模式下，`eventfd` 的 `read` 和 `accept`/`recv` 有什么共同注意事项？**
   * **答**：ET 模式只在状态变化时通知一次，必须配合非阻塞 fd，并在每次回调中用 `while` 循环把数据读尽/连接接尽，直到返回 `EAGAIN/EWOULDBLOCK` 为止（同时对 `EINTR` 做重试），否则残留事件不会再次触发，导致请求假死或唤醒丢失。
