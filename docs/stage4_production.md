# 阶段 4 复盘：产品化工程闭环、过载保护与双重终极体检（V3 → V4 / v1.0.0）

> 本阶段将已具备 12 万 QPS 内核的高性能引擎，完善为**配置清晰、具备过载韧性、支持一键容器化/系统服务部署、并通过 ASan + Valgrind 双重权威检验**的 v1.0.0 完整产品。

---

## 一、本阶段涉及的核心技术栈总览

| 分类 | 核心技术栈 / 工程实践 | 在本项目中的落地位置 |
| :--- | :--- | :--- |
| **配置与 CLI 设计** | 零依赖配置解析器、四级优先级覆盖（`CLI > ENV > Config File > Defaults`）、严格数值边界校验与标准退出码 | [config.h](../include/config.h)、[config.cpp](../src/config.cpp)、[server.conf](../config/server.conf) |
| **高可用与过载保护** | Main Reactor 原子预占精准 `max_conns` 限流、`503 Service Unavailable` + `shutdown(SHUT_WR)` 防 RST 冲包、**`EMFILE` Idle FD 腾挪术** | [reactor.h](../include/reactor.h)、[reactor.cpp](../src/reactor.cpp)、[sub_reactor.cpp](../src/sub_reactor.cpp) |
| **可观测性（Access Log）** | `inet_ntop` 采集对端 IP、类 Nginx 异步访问日志（含微秒耗时）、开关零开销设计 | [connection.h](../include/connection.h)、[sub_reactor.cpp](../src/sub_reactor.cpp) |
| **部署与运维交付** | Docker **多阶段构建（Multi-stage Build）** + 非 root 最小权限运行、`systemd` 托管（`LimitNOFILE=65535`、`KillSignal=SIGTERM`） | [Dockerfile](../Dockerfile)、[.dockerignore](../.dockerignore)、[cpp-server.service](../deploy/cpp-server.service) |
| **权威质量验证** | **Valgrind Memcheck + `--track-fds=yes`**、ASan/UBSan/LSan 20 项全量测试、`c=100/500/1000` 梯度压测 | [valgrind_test.sh](../scripts/valgrind_test.sh)、[test_server.py](../tests/test_server.py) |

---

## 二、逐项拆解：改了什么、为什么这么设计、怎么实现的？

### 1. 分层配置优先级设计（`CLI > ENV > Config File > Defaults`）
* **为什么按这个优先级？**
  这是工业界服务端软件（Nginx、Redis、Docker 容器化应用）的通用约定：
  * **默认值**保证零配置也能 `./server` 直接跑；
  * **配置文件**（`--config config/server.conf`）适合常规部署版本化管理；
  * **环境变量**（`PORT`、`LOG_FILE` 等）方便 Docker / K8s 注入覆盖；
  * **命令行参数**（`-p`、`-t`、`--max-conns`、`--access-log`）拥有最高优先级，方便临时排障与测试脚本覆盖。
* **边界健壮性**：使用 `strtoll`/`strtoull` 严格校验端口范围 `1..65535`、线程数 `0..256`、超时 `1..86400`，拒绝非法值（如 `8080abc` 或 `99999`）并以标准参数错误码 `2` 退出。

---

### 2. 精准最大连接数限流 + `shutdown(SHUT_WR)` 细节 + `EMFILE` Idle FD 防活锁
* **精准计数为什么要在 Main Reactor 预占？**
  如果等到 SubReactor 线程异步取出 `pendingFds_` 后才 `activeConnections++`，突发瞬时涌入 100 个连接时，`Main Reactor` 还没看到计数上涨就会全部放行导致限流击穿。
  **解法**：在 `Reactor::handleAccept()` 判定放行时**当场原子预占 `activeConnections.fetch_add(1)`**；若 `SubReactor` 在接手前停机或 `epoll_ctl(ADD)` 失败，则严格对称地 `fetch_sub(1)` 回滚，保证计数绝对守恒、高并发限流 100% 精准。
* **为什么拒流回 503 后要调 `shutdown(connfd, SHUT_WR)` 再 `close()`？**
  如果不先半关闭写端就直接 `close()`，一旦客户端在收到 503 前先发了请求字节进入内核接收缓冲，Linux TCP 协议栈在 `close()` 时发现接收队列非空会发送 **TCP RST**，可能把客户端尚未读走的 `503` 响应直接冲掉；先 `shutdown(SHUT_WR)` 发送规范 FIN，客户端就能稳稳读出完整的 `503 Too Many Active Connections`。
* **经典高并发杀手：`EMFILE` 活锁与 Idle FD 腾挪术**
  * **问题**：若进程打开的 fd 真的触及系统上限 `ulimit -n`，`accept4()` 会返回 `-1` 且 `errno == EMFILE`。此时新连接仍停在内核全连接队列中，若放任不管，在 LT 模式下 `epoll_wait` 会疯狂死循环唤醒导致 CPU 100%，在 ET 模式下会永久阻塞后续正常连接接入。
  * **解法（Muduo / Nginx 经典手法）**：在 `Reactor` 启动时预先 `open("/dev/null", O_RDONLY | O_CLOEXEC)` 占住一个空闲文件描述符 `idleFd_`；一旦撞上 `EMFILE`，立刻 `close(idleFd_)` 腾出 1 个名额 → `accept4()` 接出排队连接 → 立即 `close()` 优雅丢弃 → 再重新 `open("/dev/null")` 占回坑位。既不丢系统稳定性，又绝不触发活锁！

---

### 3. 零开销开关的异步 Access Log
* 在 `accept4` 时顺带通过 `inet_ntop` 取出客户端 IP 存入 `Connection::peerIp`；
* 当 `access_log = false`（压测默认关闭）时，**完全跳过 `steady_clock::now()` 计时和字符串拼接**，保持 11 万+ 峰值性能；
* 当开启 `--access-log` 时，记录微秒级处理耗时并通过已有的 `AsyncLogger` 双缓冲异步落盘：
  ```text
  2026-12-06 11:24:25 [INFO] [tid:108412] ACCESS 127.0.0.1 "GET /api/health HTTP/1.1" 200 66B 8us
  ```

---

### 4. 多阶段构建 `Dockerfile` 与 `systemd` 生产托管
* **为什么用 Multi-stage Build（多阶段构建）？**
  * 第一阶段 `builder` 安装 `build-essential` 和 `cmake` 编出 `-O2` Release 二进制；
  * 第二阶段 `runtime` 仅拷贝最终二进制、`www/` 和 `config/server.conf`，**不包含编译器与源码**，大幅缩小镜像体积并减小安全攻击面；同时创建非 root 系统用户 `appuser` 运行服务，符合容器安全最小权限原则。
* **`systemd` 关键配置**（[cpp-server.service](../deploy/cpp-server.service)）：
  * `LimitNOFILE=65535` 突破默认 1024 fd 限制；
  * `KillSignal=SIGTERM` 精准对接我们在阶段 1/3 实现的优雅停机链路。

---

## 三、双重终极体检与高并发梯度压测结果

### 1. 为什么做了 ASan 还要再跑 Valgrind？
* **ASan/UBSan/LSan**（编译期插桩）：运行速度快（仅慢 ~2×），能同时抓栈/全局变量越界与未定义行为（UBSan），适合日常高频回归；
* **Valgrind Memcheck**（动态二进制翻译，不能与 ASan 混编，必须跑在 Debug 二进制上）：能够检测未初始化内存条件跳转，并且搭配 **`--track-fds=yes`** 可以直接盘点进程退出时是否遗漏了任何打开的 socket / file / epoll / eventfd 句柄！

**实测结果**：
* **ASan + UBSan + LeakSanitizer**：12 个源文件 `-Wall -Wextra` **0 告警**，**20 / 20 项测试全通过**，0 报错、0 泄漏；
* **Valgrind Memcheck + FD 跟踪**（完整执行 16 项网络/大文件/并发/RST 压测后 `SIGTERM` 优雅退出）：
  ```text
  FILE DESCRIPTORS: 4 open at exit.   # stdin(0), stdout(1), stderr(2), valgrind log(3) -> 0 业务 fd 泄漏
  HEAP SUMMARY:
      in use at exit: 0 bytes in 0 blocks
  All heap blocks were freed -- no leaks are possible
  ERROR SUMMARY: 0 errors from 0 contexts (suppressed: 0 from 0)
  ```

### 2. 高并发连接梯度压测（`GET /api/health`，4 vCPU，`ulimit -n 65535`）

| 并发连接数 | QPS (Req/sec) | 10s 处理总量 | 平均延迟 | P50 延迟 | P99 延迟 | Socket 错误 |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **c = 100** | **113,186.84** | 1,141,636 | 1.77 ms | 0.47 ms | 10.95 ms | 0 |
| **c = 500** | **107,030.33** | 1,077,598 | 4.98 ms | 4.39 ms | 18.80 ms | 0 |
| **c = 1000** | **104,896.69** | 1,058,477 | 9.13 ms | 9.31 ms | 22.83 ms | 0 |

* **关键洞察**：并发连接数放大 **10 倍**（`100 → 1000`），QPS 仅下降 **7.3%** 且全程保持 **10.5 万+ / 0 错误**，直观验证了 `epoll` 仅关注活跃连接（$O(1)$ 事件通知）+ 主从 Reactor 多核扩展 + 索引小根堆 $O(\log N)$ 定时器的卓越伸缩性。
