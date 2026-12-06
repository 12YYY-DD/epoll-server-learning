# 考研复试项目讲述与高频追问手册

> 本手册专为 **考研复试（系统/网络/分布式/AI Infra/嵌入式方向）** 及 **C++ 后端面试** 整理，结合本项目的真实演进历程、踩坑细节与实测数据，可直接背诵演练。

---

## 一、3 分钟项目自我介绍框架（黄金 4 段式）

> **原则**：绝对不要报文件清单，要按 **“定位 → 演进逻辑（为什么这样改） → 真实踩坑与安全细节 → 量化结果”** 来讲，主动把面试官引向你最熟的考点！

1. **一句话定位（20 秒）**
   > “我用 C++17 基于 Linux `epoll` 从零实现了一个零外部依赖的高性能 HTTP/1.1 服务器，支持动态路由、静态资源托管、实时状态监控面板与容器化部署。”

2. **架构演进主线——展示思考深度（70 秒）**
   > “我没有一上来照抄复杂框架，而是分了 4 个阶段通过压测驱动演进：
   > * **初始 V0** 是单线程 Reactor 配工作线程池，压测 4 核虚拟机只有 1 万 QPS、最大毛刺 221ms；定位发现瓶颈在同步 `cout` 锁竞争、每次发包冗余两次 `epoll_ctl` 以及频繁全表扫描超时。
   > * **V1/V2** 我先做了底层加固（忽略 `SIGPIPE`、`weak_ptr` 防 fd 复用、写事件乐观直写、`SIGINT/SIGTERM` 优雅停机），又用有限状态机替代了 `istringstream` 补齐了完整 HTTP/1.1 协议（Body/Query/Keep-Alive/路由/防目录穿越静态服务），把 QPS 推到 1.67 万，同时暴露出单 Reactor 跨线程乒乓和静态文件用户态反复读盘两大瓶颈。
   > * **V3/V4** 我将架构升级为 **主从 Reactor（One Loop Per Thread）**，每个 SubReactor 独占无锁连接表与**索引小根堆定时器**；静态文件改用 **`sendfile` 零拷贝** + `TCP_NODELAY`；日志改用 **Muduo 风格双缓冲异步日志**；最后补齐配置系统、`503` 精准限流、`EMFILE` Idle FD 防护和 Docker 部署。”

3. **重点亮 2 个真实踩坑/亮点（45 秒）**
   > “印象最深的有两个并发与底层问题：一是异步线程池回调里传裸 `fd` 存在内核最小 fd 复用引发的 ABA 串包风险，我改用 `weak_ptr<Connection>` 绑定对象身份彻底解决；二是做静态文件 `sendfile` 时，先 `send` 响应头再 `sendfile` 文件体容易撞上 Nagle + Delayed ACK 触发 40ms 延迟毛刺，同时先 `stat` 再 `open` 存在 TOCTOU 竞态漏洞，最后通过 `TCP_NODELAY` 与 `open + fstat` 一并解决。”

4. **量化数据与质量证明收尾（35 秒）**
   > “最终在同一台 4 核 Ubuntu 虚拟机上用 `wrk` 压测：动态接口从最初 **1.03 万 QPS 飙升到 12.2 万 QPS（提升 11.8 倍，P50 延迟 0.41ms）**，1000 并发长连接下依然稳定 **10.5 万 QPS 零错误**；静态文件零拷贝吞吐从 66 MB/s 提升到 **263.6 MB/s**；10 秒超时误差从 1 秒多收敛到 **0.8 毫秒**。全套 20 项底层 Socket 自动化测试通过了 **ASan/UBSan/LSan** 与 **Valgrind（0 bytes in 0 blocks，0 fd 泄漏）** 双重检测。”

---

## 二、现场演示 4 步脚本（如果复试允许共享屏幕）

1. 启动服务：`./build/release/server --config config/server.conf --access-log`
2. 打开浏览器访问 `http://<虚拟机IP>:8080`：展示实时刷新活跃连接数、累计请求、`VmRSS` 内存和 `sendfile` 零拷贝字节数；
3. 页面交互：点一次 `POST /api/echo`（展示 Body+Query 解析）、点一次 `GET /api/echo`（展示 `405 + Allow: POST`）、点一次 `/%2e%2e/CMakeLists.txt`（展示 `403` 目录穿越防御）；
4. 终端展示：`./scripts/test.sh asan` 或展示 [README.md](../README.md) 中的 V0→V4 压测对比表与 Valgrind 0 泄漏输出。

---

## 三、18 道考研复试高频连环追问与高分答法

### 板块 A：Linux 网络与 I/O 多路复用
1. **`epoll` 相比 `select` / `poll` 为什么高并发性能好？**
   * `select`/`poll` 每次调用都要把整个 fd 集合从用户态拷贝到内核态并 $O(N)$ 线性轮询（`select` 还受 1024 上限限制）；`epoll` 在内核用**红黑树**管理注册的 fd（增删改 $O(\log N)$）并用**双向链表（rdllist）**维护就绪队列，通过回调机制事件驱动，`epoll_wait` 只返回真正就绪的连接（近似 $O(1)$），所以我们 `c=100 → c=1000` 扩 10 倍并发 QPS 仅降 7%。
2. **ET（边缘触发）和 LT（水平触发）有什么区别？为什么你选 ET？需要注意什么？**
   * LT 只要缓冲区还有未读数据或可写空间就会持续通知；ET 只在状态变化瞬间通知一次，减少重复触发 `epoll_wait` 的次数。使用 ET 必须把 fd 设为**非阻塞（`O_NONBLOCK`）**，并在每次 `accept4`/`recv`/`send`/`read(eventfd)` 中 `while` 循环操作直到返回 `EAGAIN/EWOULDBLOCK`（遇到 `EINTR` 需重试），否则残留事件不会再次触发导致请求假死。
3. **写事件为什么不直接挂 `EPOLLOUT`，而是采用“乐观直写”？**
   * TCP 内核发送缓冲区绝大多数时间都不满。如果每次响应都先 `epoll_ctl(MOD, EPOLLOUT)` 等下一轮 `epoll_wait` 发完再取消监听，会平白多出 2 次 `epoll_ctl` 系统调用和 1 轮事件循环延迟。先直接 `send/sendfile`，只在遇到 `EAGAIN` 发不完时才注册 `EPOLLOUT`，发完后立即撤掉防 CPU 空转。
4. **客户端异常断开时为什么会导致服务端崩溃？你怎么解决的？**
   * 往对端已发送 `RST` 的连接再次写数据，内核会产生 `SIGPIPE` 信号，默认行为是直接杀死进程。我采用双保险：进程启动时 `signal(SIGPIPE, SIG_IGN)`，同时每次 `send()` 传入 `MSG_NOSIGNAL`，将崩溃转为 `errno == EPIPE` 后安全清理连接。
5. **TCP 粘包和半包是怎么产生的？你的服务器怎么解决？**
   * TCP 是面向字节流的无边界传输，内核可能合并多个小包（粘包）或把一个大包拆成多段（半包）。我们给每条连接配备独立读缓冲 `buffer` 与 HTTP 有限状态机（FSM），半包时记录当前阶段与已读进度挂起等待下次 `recv`，粘包时用 `while` 循环连续解析并按序写入发送队列。
6. **什么是 `EMFILE` 活锁问题？你怎么防范的？**
   * 当进程打开 fd 达到 `ulimit -n` 上限时，`accept4` 返回 `EMFILE`，未接出的连接滞留在全连接队列导致监听事件反复触发或堵死新连接。我们一靠 `max_conns` 在达到系统上限前精准返回 `503` 限流；二是在启动时预留一个 `/dev/null` 占位 `idleFd_`，触发 `EMFILE` 时先关 `idleFd_` 腾出名额、`accept4` 接出并立即关闭、再重新占回 `/dev/null`。

### 板块 B：并发模型、OS 信号与 C++ 底层
7. **为什么从“单 Reactor + 线程池”改成“主从 Reactor（One Loop Per Thread）”后 QPS 暴涨 7 倍多？**
   * V2 压测定位发现，对于几十字节动态接口或轻量静态文件，单 Reactor 接包后锁线程池唤醒工作线程、再通过 `eventfd` 锁队列回调主线程的“跨线程乒乓”耗时远超业务逻辑本身，且单主线程 I/O 有单核天花板。主从 Reactor 让每个连接余生固定在一个 SubReactor 线程内**零锁闭环处理**，消除锁争用和跨核 Cache 失效，吃满 4 核 CPU。
8. **主从 Reactor 下如果遇到耗时的数据库查询或重计算业务怎么办？**
   * 不能直接在 SubReactor 线程里同步阻塞（会卡住同线程上的所有其他连接）。我们保留了 `ThreadPool` 和 `SubReactor::queueInLoop()`，重计算任务可异步投递给计算线程池，算完后通过 `weak_ptr<Connection>` + `queueInLoop` 经 `eventfd` 唤醒原 SubReactor 线程发回响应。
9. **多线程异步回调里为什么用 `weak_ptr<Connection>` 而不是传裸 `int fd`？**
   * 解决 Linux fd 复用的 **ABA 问题**。Linux 优先复用刚关闭的最小整数 fd，若旧连接在工作线程计算期间断开，新连接可能拿到同一个 fd 编号，传裸 `fd` 会导致严重串包。`weak_ptr` 绑定的是具体连接对象身份且不延长其生命周期，回主线程 `lock()` 失败或检测到 `closed` 直接安全丢弃。
10. **信号处理函数里为什么不能直接加锁或打日志？怎么实现优雅停机？**
    * 信号是异步中断，可能打断正在持有同一把锁的线程导致死锁，且 `malloc`/`cout` 不是 POSIX Async-Signal-Safe 的。我们在 `SIGINT/SIGTERM` 回调中只做无锁原子写 `running = false` + `write(wakeupFd)` 唤醒 `epoll_wait`，随后主线程按“停止 Main 循环 → 停止并 `join` 所有 SubReactor 释放全部连接与 `FileHandle` → 关闭内核 fd → 停止 `AsyncLogger` 刷尽最后一条日志”的顺序有序析构。
11. **你用过哪些 C++11/17 特性？`std::atomic` 的内存序怎么选？**
    * 智能指针（`unique_ptr`/`shared_ptr`/`weak_ptr`）配合 RAII 管理连接与文件句柄、移动语义（`std::move`）避免字符串/缓冲拷贝、lambda 闭包、条件变量、原子变量。对于纯统计计数器（`totalRequests`/`sendfileBytes`）使用 `memory_order_relaxed` 降低开销；对于控制线程启停可见性的 `running_` 与全局指针 `g_reactor` 使用 `acquire`/`release` 保证跨线程同步可见性。

### 板块 C：HTTP 协议、安全与零拷贝
12. **讲讲你的 HTTP 状态机怎么设计的？怎么防止慢速/超大报文 OOM 攻击？**
    * 状态流转 `REQUEST_LINE → HEADERS → BODY → FINISH / ERROR`，使用 `size_t consumed` 下标推进增量消费（淘汰了耗性能的 `istringstream`）。设置四道硬限：请求行 `≤ 8KB`（414）、Header `≤ 32KB / 100条`（431）、Body `≤ 4MB`（413），非法格式或缺失 HTTP/1.1 `Host` 立刻返回 `400` 并标记短连接发完即断。
13. **静态文件服务怎么防止目录穿越攻击和 TOCTOU 竞态漏洞？**
    * 三道防线：① URL `%XX` 解码后拦截 `..`、`\`、`\0` 路径段；② 用 `realpath()` 解析出目标物理绝对路径，强校验前缀必须落在规范化静态根目录内（彻底防符号链接逃逸）；③ 直接 `open(O_RDONLY | O_CLOEXEC)` 拿到 fd 后再对同一 fd 调 `fstat()` 验证 `S_ISREG`，消灭 `stat` 与 `open` 之间的 TOCTOU 时间窗。
14. **`sendfile` 零拷贝具体省了哪些拷贝？大文件遇到 `EAGAIN` 怎么续传？**
    * 传统 `read + send` 经 4 次上下文切换、2 次 DMA + 2 次 CPU 拷贝且占用用户态堆内存；`sendfile` 让数据直接从内核 Page Cache 流向 Socket 发送缓冲（配合网卡 SG-DMA 做到 0 次 CPU 拷贝、2 次上下文切换），用户态内存恒为 0。非阻塞遇 `EAGAIN` 时保留 `WriteChunk` 的 `fileOffset` 与 `fileRemaining` 并挂 `EPOLLOUT`，可写事件到来继续 `sendfile`，发完出队由 RAII `FileHandle` 自动 `close`。
15. **为什么开启了 `TCP_NODELAY`？**
    * 发送静态文件时先 `send()` 发百字节响应头、紧接着 `sendfile()` 发文件体；若开启 Nagle 算法撞上对端 TCP 延迟确认（Delayed ACK），会产生 40ms 延迟毛刺。开启 `TCP_NODELAY = 1` 禁用 Nagle 后，静态文件 P99 延迟低至 `6.26 ms`。

### 板块 D：数据结构、异步日志与工程调优
16. **索引小根堆定时器相比 `std::priority_queue` 和时间轮有什么优劣？**
    * 相比 `std::priority_queue`，增加 `unordered_map<id, idx>` 反向索引后支持 $O(\log N)$ 原地刷新和精确删除，无惰性脏节点堆积，且 $O(1)$ 取堆顶喂给 `epoll_wait` 精度达 `0.8 ms`。时间轮在超大规模（百万连接）固定粒度超时下插入/删除可达 $O(1)$，但需要固定 tick 唤醒；索引小根堆对任意超时时长通用且零空转，非常适合中大型服务器。
17. **双缓冲异步日志怎么做到不阻塞网络线程且防内存打爆？**
    * 前端线程仅在极短锁内 `memcpy` 写 64 KB 内存块；后端线程定期或满块唤醒时，在极短锁内 `swap` 交换缓冲指针并补入两块复用备用缓冲，立刻解锁后在锁外批量 `fwrite + fflush` 落盘（支持 10 MB 自动滚动）。若日志风暴导致堆积超 25 块，主动丢弃中间积压块保护主服务不 OOM。
18. **你是怎么验证代码没有内存泄漏和野指针的？ASan 和 Valgrind 有什么区别？**
    * 构建了独立 `asan` 与 `debug` 构建配置：日常每次改动运行 20 项底层 Socket 自动化测试 + **ASan/UBSan/LeakSanitizer**（编译期插桩，快且能抓栈越界和 UB）；收官用 **Valgrind Memcheck + `--track-fds=yes`**（动态二进制翻译，可检未初始化读与文件描述符泄漏）复测，最终优雅退出结果 `0 bytes in 0 blocks`，`0 errors`，`0 业务 fd 泄漏`。
