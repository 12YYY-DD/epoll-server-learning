# cpp-epoll-server

基于 **Linux C++17** 从零手写的高性能、零第三方运行时依赖的 **HTTP/1.1 网络服务器**（v1.0.0），采用 **主从 Reactor（One Loop Per Thread）+ `epoll` ET + 索引小根堆定时器 + `sendfile` 零拷贝 + 双缓冲异步日志** 架构。

> **核心实测成绩**（4 vCPU Ubuntu 20.04 虚拟机，`wrk -t4 -c100 -d10s --latency`）：
> * 动态接口峰值 **`122,040 req/s`**（P50 延迟 **`0.41 ms`**），相比初始单 Reactor 基线提升 **`11.80×`**；
> * `c=1000` 千并发长连接下仍稳定 **`104,897 req/s`**（0 错误）；
> * `sendfile` 零拷贝静态文件吞吐 **`263.59 MB/s`**（46,173 QPS，10 秒传输 `2.58 GB`）；
> * **ASan + UBSan + LeakSanitizer** 与 **Valgrind Memcheck + `--track-fds=yes`** 双重权威体检：**`0 errors`，`0 bytes in 0 blocks`** 零泄漏通过。

---

## 核心特性

* **高并发网络引擎**：Main Reactor（Acceptor）+ N 个 SubReactor（`One Loop Per Thread`）无锁闭环模型，全非阻塞 `epoll` ET 边缘触发、`accept4`、`eventfd` 唤醒、`TCP_NODELAY` 禁用 Nagle、`SIGPIPE` 双保险防护。
* **完整 HTTP/1.1 协议栈**：连接级有限状态机（FSM）增量解析（支持半包断点续解析、粘包流水线严格保序、`POST` Body、URL `%XX` 解码与 Query 解析、大小写无关 Header、Keep-Alive/短连接发完即断、防 OOM 协议长度限流与 `400/403/404/405/413/414/431/500/503/505` 标准状态码）。
* **路由分发与安全静态托管**：依赖倒置 `Router` 动态路由（区分 `404` 与 `405 + Allow`、支持 `HEAD`），静态文件采用 **三层纵深防御**（逻辑路径段拦截 + POSIX `realpath()` 防符号链接逃逸 + `open + fstat` 防 TOCTOU）与 **Linux `sendfile(2)` 零拷贝** 流式传输。
* **高精度定时器与异步日志**：手写 **索引小根堆（Indexed Min-Heap）**，$O(1)$ 计算 `epoll_wait` 精准超时（10s 实测误差 `< 1 ms`）、$O(\log N)$ 原地刷新与删除；**Muduo 风格双缓冲异步日志**，64 KB 固定块复用 + 指针 `swap` 无锁刷盘 + 按大小滚动切分。
* **生产级工程闭环**：`命令行 > 环境变量 > 配置文件 > 默认值` 统一配置系统、精准最大连接数 `503` 限流、`EMFILE` Idle FD 腾挪防活锁、类 Nginx 异步 Access Log、`SIGINT/SIGTERM` 优雅停机、实时运维监控首页、多阶段 `Dockerfile` 与 `systemd` 部署模板。

---

## 整体架构图

```mermaid
flowchart TB
    Client["客户端 (wrk / 浏览器 / 并发 TCP 连接)"] --> Main

    subgraph Main["Main Reactor (Acceptor 主线程)"]
        Listen["listenfd (epoll ET + accept4)"] --> Limit["max_conns 503 限流 & EMFILE Idle FD"]
        Limit --> RR["Round-Robin 轮询分发 + TCP_NODELAY"]
    end

    RR -- "eventfd 唤醒" --> Sub0
    RR -- "eventfd 唤醒" --> SubN

    subgraph Sub0["SubReactor #0 (One Loop Per Thread · 无锁闭环)"]
        Ep0["独立 epfd (ET)"] --> Recv0["recv -> HTTP/1.1 FSM 状态机"]
        Recv0 --> Router0["Router 动态路由 / realpath+open+fstat"]
        Router0 --> Send0["WriteQueue: send(Header) + sendfile(Body)"]
        Timer0["索引小根堆 TimerHeap (O(1)喂给 epoll_wait)"] -. "精准超时回收" .-> Ep0
    end

    subgraph SubN["SubReactor #N-1 (One Loop Per Thread · 无锁闭环)"]
        EpN["独立 epfd (ET) + 无锁 conns_ + TimerHeap"]
    end

    Sub0 -. "极短锁 memcpy" .-> Log["AsyncLogger 双缓冲异步日志 (64KB swap 批量落盘)"]
    SubN -. "极短锁 memcpy" .-> Log
```

---

## 目录结构

```text
epoll-server-learning/
├── CMakeLists.txt              # C++17 构建配置（Debug / ASan+UBSan / Release + compile_commands）
├── Dockerfile                  # 多阶段构建极简生产镜像（非 root 运行）
├── config/server.conf          # 默认配置文件模板
├── deploy/cpp-server.service   # Linux systemd 托管服务配置
├── include/                    # 核心头文件（零 using namespace std）
│   ├── config.h                # CLI / 环境变量 / 配置文件解析
│   ├── reactor.h / sub_reactor.h  # 主从 Reactor 架构与 ServerStats 原子指标
│   ├── connection.h            # 连接上下文与 WriteChunk 零拷贝发送队列
│   ├── timer_heap.h            # 索引小根堆定时器
│   ├── async_logger.h          # Muduo 风格双缓冲异步日志
│   ├── http_request.h / http_response.h  # HTTP/1.1 FSM 解析器 & RAII FileHandle
│   ├── router.h                # 动态路由与防目录穿越静态文件服务
│   ├── threadpool.h / utils.h  # 通用线程池与基础工具
├── src/                        # 对应 C++17 源码实现
├── www/                        # 零外部依赖实时监控与接口测试面板
├── tests/test_server.py        # 20 项全场景底层 Socket + CLI/限流/AccessLog 自动化测试
├── scripts/                    # 一键环境检查、编译、ASan 测试、Valgrind 终检、wrk 压测脚本
└── docs/                       # 研发工作流、V0->V4 各阶段技术复盘与考研复试手册
```

---

## 快速开始（Linux）

### 1. 编译与运行
```bash
# 检查编译器与工具链
./scripts/setup_vm.sh

# 编译 Release 版本（亦支持 debug / asan）
./scripts/build.sh release

# 使用默认配置启动（监听 8080，自动按 CPU 核数启动 SubReactor）
./build/release/server --config config/server.conf

# 或自定义参数运行（查看全部选项请用 --help）
./build/release/server -p 8080 -t 4 --max-conns 10000 --access-log --log-file logs/server.log
```
启动后在浏览器打开 `http://<服务器IP>:8080`，即可访问实时监控与交互式接口测试面板。

### 2. 自动化测试与双重内存体检
```bash
# 运行 20 项全场景自动化测试 + ASan / UBSan / LeakSanitizer 体检（含 10s 超时）
./scripts/test.sh asan --with-timeout

# 运行 Valgrind Memcheck + 文件描述符泄漏追踪终检
./scripts/valgrind_test.sh
```

### 3. Docker 一键构建与部署
```bash
docker build -t cpp-epoll-server:1.0.0 .
docker run -d --name epoll-server -p 8080:8080 --ulimit nofile=65535:65535 cpp-epoll-server:1.0.0
```

---

## 全阶段性能演进与高并发压测报告

> **测试环境**：Ubuntu 20.04.6 LTS（Linux 5.15 x86_64），4 vCPU，`g++ 9.4.0 -O2`，`wrk -t4 -d10s --latency`（服务端与压测客户端同机运行，全程 **0 Socket 错误**）。

### 1. V0 → V3 架构演进对比（`c=100`）

| 版本与场景 | 核心改动 | QPS (Req/sec) | 倍数 | 平均延迟 | P50 延迟 | P99 延迟 | 吞吐率 |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **V0 基线**（固定 HTML） | 单 Reactor + 4 线程 + 同步 `cout` | 10,342.70 | 1.00× | 9.48 ms | 9.30 ms | 24.35 ms | 1.16 MB/s |
| **V1 加固**（固定 HTML） | 乐观直写 + 分级日志 + `weak_ptr` + 优雅停机 | 14,984.77 | 1.45× | 6.77 ms | 5.59 ms | 19.99 ms | 1.69 MB/s |
| **V2 HTTP**（`/api/health`） | 下标 FSM（去 `istringstream`）+ Router + 保序 | 16,740.56 | 1.62× | 5.97 ms | 5.40 ms | 15.17 ms | 3.18 MB/s |
| **V3 进阶**（`/api/health`） | **主从 Reactor + 小根堆定时器 + 异步日志** | **122,040.30** | **11.80×** | **1.79 ms** | **0.41 ms** | **11.82 ms** | **23.16 MB/s** |
| **V2 静态**（`GET /`，`ifstream`） | 单 Reactor + 每次读盘进用户态拷贝 | 12,080.82 | 1.00× | 8.38 ms | 7.47 ms | 22.51 ms | 66.17 MB/s |
| **V3 零拷贝**（`GET /`，`sendfile`） | **主从 Reactor + `sendfile` 零拷贝 + `TCP_NODELAY`** | **46,172.91** | **3.82×** | **2.22 ms** | **2.12 ms** | **6.26 ms** | **263.59 MB/s** |

### 2. V4 多并发连接梯度压测（`/api/health`，`ulimit -n 65535`）

| 并发连接数 | QPS (Req/sec) | 10s 总请求量 | 平均延迟 | P50 延迟 | P99 延迟 | 错误数 |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **c = 100** | **113,186.84** | 1,141,636 | 1.77 ms | 0.47 ms | 10.95 ms | 0 |
| **c = 500** | **107,030.33** | 1,077,598 | 4.98 ms | 4.39 ms | 18.80 ms | 0 |
| **c = 1000** | **104,896.69** | 1,058,477 | 9.13 ms | 9.31 ms | 22.83 ms | 0 |

### 3. 内存与文件描述符终检（Valgrind Memcheck）
```text
== FILE DESCRIPTORS: 4 open at exit. (仅 stdin/stdout/stderr/valgrind 日志，0 业务 fd 泄漏)
== HEAP SUMMARY:
==     in use at exit: 0 bytes in 0 blocks
== All heap blocks were freed -- no leaks are possible
== ERROR SUMMARY: 0 errors from 0 contexts (suppressed: 0 from 0)
```

---

## 技术演进文档与复试资料导航

* 🛠️ **[开发与测试工作流](docs/WORKFLOW.md)**：三套构建模式、压测记录总表与研发闭环。
* 📘 **[阶段 1 复盘：底层加固](docs/stage1_hardening.md)**：`SIGPIPE`、`weak_ptr` 防 fd 复用、乐观直写、Async-Signal-Safe 优雅停机。
* 📘 **[阶段 2 复盘：HTTP/1.1 协议栈与安全](docs/stage2_http_server.md)**：有限状态机、Keep-Alive、流水线保序、`realpath` 防目录穿越。
* 📘 **[阶段 3 复盘：架构与性能大跃升](docs/stage3_high_performance.md)**：主从 Reactor、索引小根堆、`sendfile` 零拷贝、双缓冲异步日志。
* 📘 **[阶段 4 复盘：产品化收官与终检](docs/stage4_production.md)**：配置优先级、精准 `503` 限流、`EMFILE` Idle FD、多阶段 Docker 与 Valgrind/梯度压测报告。
* 🎓 **[考研复试讲述与高频追问手册](docs/interview_guide.md)**：3 分钟项目陈述模板 + 18 道全栈连环追问高分答法 + 现场演示清单。
