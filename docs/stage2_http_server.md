# 阶段 2 复盘：完整 HTTP/1.1 协议栈、路由系统与安全静态文件服务（V1 → V2）

> 本阶段将项目从“网络层 Demo”彻底升级为**可部署、可交互、可演示的 HTTP/1.1 服务器产品**，完成了**网络引擎与业务逻辑解耦**、**有限状态机（FSM）协议解析**、**Keep-Alive 生命周期与流水线保序**、**动态路由 + 防目录穿越静态托管**以及**实时运维监控首页**。

---

## 一、本阶段涉及的核心技术栈总览

| 分类 | 技术栈 / 概念 / API | 在本项目中的落地位置 |
| :--- | :--- | :--- |
| **协议解析与编译原理** | 有限状态机（FSM）、增量断点续解析、RFC 7230 HTTP/1.1 规范、URL `%XX` 解码、大小写无关 Header | [http_request.h](../include/http_request.h)、[http_request.cpp](../src/http_request.cpp) |
| **架构解耦与设计模式** | 回调注入（IoC / 依赖倒置）、单一职责原则（SRP）、`Router` 分发器、REST 404/405 + `Allow` 规范 | [router.h](../include/router.h)、[router.cpp](../src/router.cpp)、[reactor.h](../include/reactor.h) |
| **并发有序性控制** | Per-Connection 序号重排缓冲（Reorder Buffer：`nextRequestSeq`/`nextSendSeq`/`std::map`） | [connection.h](../include/connection.h)、[reactor.cpp](../src/reactor.cpp) |
| **Web 与 Linux 安全** | 纵深防御防目录穿越（逻辑段校验 + POSIX `realpath()` + `stat()` `S_ISREG`）、防 OOM 协议长度限流、`X-Content-Type-Options: nosniff` | [router.cpp](../src/router.cpp)、[http_request.cpp](../src/http_request.cpp) |
| **可观测性与系统编程** | `std::atomic` 零锁实时指标、读取 Linux `/proc/self/status` 获取真实 `VmRSS` 内存、零外部依赖 Web 仪表盘 | [main.cpp](../src/main.cpp)、[www/index.html](../www/index.html) |

---

## 二、逐项拆解：改了什么、为什么这么设计、怎么实现的？

### 1. 用有限状态机（FSM）替代 `find("\r\n\r\n")` 与 `std::istringstream`
* **背景与问题（V1 局限）**：
  1. V1 只找 `\r\n\r\n`，无法解析带 `Content-Length` 的 `POST` 请求体（Body 会残留在读缓冲区里污染下一条请求）；
  2. 每次半包到达都要从头扫一遍 `buffer`，且内部使用 `std::istringstream` 解析，构造 `locale` 与临时字符串带来额外性能开销；
  3. 没有任何报文长度上限校验，恶意客户端发超大 Header/Body 会直接撑爆内存（OOM）。
* **核心思想与实现**（[http_request.cpp](../src/http_request.cpp)）：
  每个 `Connection` 独占一个 `HttpRequestParser` 状态机对象，流转路径为：
  ```text
  REQUEST_LINE ──(读到\r\n)──► HEADERS ──(空行且CL>0)──► BODY ──(收齐CL字节)──► FINISH
       │                          │                        │
       └──────────────(格式非法或超安全阈值)───────────────┴──► ERROR (400/413/414/431/505)
  ```
  * **断点续解析（增量消费）**：每次 `parse(buffer)` 仅用 `size_t consumed` 下标推进，读完请求行立刻切换为 `HEADERS` 并从 `buffer` 头部裁掉已消费字节；半包返回 `INCOMPLETE`，下次 `recv` 后直接从当前状态继续，无需重复解析前面已读完的阶段。
  * **RFC 7230 细节合规**：
    * 所有 Header 名统一 `toLowerAscii()` 存储（兼容 `Content-Length` / `content-length`）；
    * 校验 HTTP/1.1 必须携带 `Host` 头；
    * 拆分 `path` 与 `query`，完整实现 URL `%XX` 解码（Query 中支持 `+` 转空格），并拒绝路径中的 `\0` 空字节注入；
    * 设定四道防 OOM 硬限制：请求行 `≤ 8 KB`（超限 `414`）、Header 总量 `≤ 32 KB` / `100` 条（超限 `431`）、Body `≤ 4 MB`（超限 `413`）。
  * **意外收获（性能反升）**：淘汰 `std::istringstream` 改为纯下标切片后，即使功能暴增，`/api/health` 的 QPS 反而比 V1 提升了 **+11.7%**！

---

### 2. 网络引擎与业务彻底解耦：依赖倒置 + `Router` 路由系统
* **背景与问题（V1 架构缺陷）**：
  V1 把 `<h1>Hello, HTTP_Server!</h1>` 直接硬编码在 `Reactor::handleRead()` 里，网络 I/O 引擎和业务代码混作一团，无法复用也无法扩展。
* **核心思想与实现**（[reactor.h](../include/reactor.h)、[router.h](../include/router.h)、[router.cpp](../src/router.cpp)）：
  * **依赖倒置（Callback Injection）**：`Reactor` 不再关心任何 URL 或业务，只暴露 `setHttpHandler(std::function<void(const HttpRequest&, HttpResponse&)>)`。业务层 `Router` 通过回调注入进去。
  * **两层哈希路由表**：`routes_[path][method] = handler`
    * 先按 `path` 查，再按 `method` 查：如果路径存在但方法不对（如 `GET /api/echo`），精准返回 **`405 Method Not Allowed`** 并自动生成 **`Allow: POST`** 响应头，而不是含糊地全报 `404`；
    * 自动兼容 `HEAD` 方法（复用 `GET` 逻辑但设置 `headOnly = true`，保留完整 `Content-Length` 而不发响应体）；
    * 所有业务 Handler 调用外包 `try / catch`，防止单个接口抛异常导致工作线程崩溃，统一兜底 `500 Internal Server Error`。

---

### 3. HTTP/1.1 流水线严格保序：Per-Connection 重排缓冲（Reorder Buffer）
* **背景与问题（高并发隐蔽坑！）**：
  当客户端在**同一条 TCP 连接**上一次性粘包发来 5 个请求（HTTP/1.1 Pipelining）：
  `Reactor` 把这 5 个请求同时丢进 4 线程的 `ThreadPool` 并发处理。因为操作系统线程调度不可控，**请求 #2 可能比请求 #1 先算完回到主线程**！如果主线程直接往 `writebuffer` 塞，客户端收到响应顺序就会错位（请求 1 拿到请求 2 的结果）！
* **核心思想与实现**（[connection.h](../include/connection.h)、[reactor.cpp](../src/reactor.cpp)）：
  借鉴 TCP 滑动窗口接收端重排思想，在每个 `Connection` 维护：
  * `nextRequestSeq`：主线程每解析出一条完整请求（或协议错误）分配一个单调递增序号 `seq`；
  * `nextSendSeq`：主线程当前期望写回的下一个序号；
  * `reorderResponses`（`std::map<uint64_t, PendingResponse>`）：仅当 `seq > nextSendSeq`（发生乱序）时暂存响应；
  * **Fast-Path 零额外开销**：99% 情况下 `seq == nextSendSeq`，直接写入 `writebuffer` 并推进 `nextSendSeq`，顺手把 `reorderResponses` 中已连续就绪的后续响应一并排出并调用 `flushWriteBuffer()`！
  * **测试实证**：[test_server.py](../tests/test_server.py) 的 `test_pipelined_ordering` 一次粘包连发 5 条带不同序号的 `POST /api/echo?idx=0..4`，100% 严格按 `0 → 1 → 2 → 3 → 4` 返回。

---

### 4. Keep-Alive 长短连接完整生命周期控制
* **RFC 7230 规则**：
  * 若请求带 `Connection: close` → 短连接；
  * 若请求带 `Connection: keep-alive` → 长连接；
  * 未显式指定时：**`HTTP/1.1` 默认长连接，`HTTP/1.0` 默认短连接**。
* **核心坑点：短连接绝对不能在收到请求时立刻 `close()`！**
  必须等响应数据**全部写入内核发送缓冲区（`writebuffer.empty()`）后**才能关闭连接，否则客户端还没读到响应就收到 `RST`。
* **实现方法**（[reactor.cpp](../src/reactor.cpp)）：
  * 遇到 `!keepAlive` 或解析出错（`400`/`413` 等）时，置 `conn->stopReading = true`（不再解析后续粘包）；
  * 响应进入 `deliverResponse` 时将 `conn->closeAfterWrite = true`；
  * 在 `flushWriteBuffer` 中，只有当 `conn->writebuffer.empty() && conn->closeAfterWrite` 成立时（无论是一次乐观直写发完，还是经过多轮 `EPOLLOUT` 才发完），才调用 `closeConnection(conn->fd)` 安全关闭！

---

### 5. 静态文件服务与纵深防御（防目录穿越攻击）
* **背景与安全风险**：
  开放静态文件托管后，最经典的 Web 漏洞就是**目录穿越（Directory Traversal）**——攻击者请求 `GET /../../etc/passwd` 或 URL 编码绕过 `GET /%2e%2e/CMakeLists.txt` 试图窃取服务器任意文件，或利用目录内的符号链接逃逸出静态根目录。
* **三道纵深防线**（[router.cpp](../src/router.cpp)）：
  1. **URL 解码 + 逻辑路径段拦截**：先对 URI 路径执行 `%XX` 解码，按 `/` 切分路径段，出现 `..`、`\`、`\0` 立即拦截返回 `403 Forbidden`（即使目标文件不存在，也拒绝目录结构探测）。
  2. **POSIX `realpath()` 物理路径校验**：初始化时用 `realpath()` 解析静态根目录 `canonicalStaticRoot_`，每次请求同样用 `realpath()` 解析目标文件的物理绝对路径，严格校验其必须以 `canonicalStaticRoot_ + "/"` 为前缀——**彻底封死符号链接逃逸和任何多重编码变体**。
  3. **文件属性与类型校验**：通过 `stat()` 确认 `S_ISREG` 普通文件且未超大小上限（拒绝读取目录、管道、设备文件），根据扩展名映射准确 MIME 类型，并附带 `X-Content-Type-Options: nosniff` 防浏览器 MIME 嗅探攻击。

---

### 6. 产品化内置 API 与零依赖实时监控首页
* **内置接口**（[main.cpp](../src/main.cpp)）：
  * `GET /api/health`：轻量健康检查 JSON；
  * `GET /api/stats`：读取 `Reactor` 内置 `ServerStats` 原子计数器（零锁统计活跃连接、累计连接、请求总数、2xx/4xx/5xx 分布），并直接读取 Linux 内核伪文件 `/proc/self/status` 中的 `VmRSS` 字段汇报真实常驻内存；
  * `POST /api/echo`：完整回显 Query 参数与 JSON 转义后的请求体，方便验证与联调。
* **前端演示面板**（[www/index.html](../www/index.html)、[www/style.css](../www/style.css)）：
  纯原生 HTML/CSS/JS（不依赖任何外网 CDN），支持实时刷新服务端指标与页面一键测试 `POST /api/echo`、`404`、`405` 及目录穿越 `403` 防护。

---

## 三、V1 vs V2 实测验收与性能分析

### 1. 质量体检结果（`./scripts/test.sh asan --with-timeout`）
* **编译告警（`-Wall -Wextra`）**：8 个源文件全部 **0 告警**
* **自动化测试**：[test_server.py](../tests/test_server.py) **15 / 15 全通过**（涵盖静态 MIME、JSON API、HEAD、POST Body+Query、Body 拆碎半包、5 条流水线粘包保序、Keep-Alive/Close/HTTP1.0、大小写 Header、404/405、400/413/505、5 种目录穿越攻击、120 并发混合请求、RST 防 `SIGPIPE`、40 轮 `fd` 复用防串包、10s+ 空闲超时）
* **内存体检（ASan + UBSan + LeakSanitizer）**：**0 报错、0 泄漏**

### 2. Release 压测对比（Ubuntu 20.04 4 vCPU，`wrk -t4 -c100 -d10s --latency`）

| 版本与场景 | QPS (Req/sec) | 平均延迟 | P99 延迟 | Max 延迟 | 吞吐率 | 说明 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **V0 基线**（固定 HTML + 同步 `cout`） | 10,342.70 | 9.48 ms | 24.35 ms | 221.31 ms | 1.16 MB/s | 初始版本 |
| **V1 加固**（固定 HTML + 乐观直写） | 14,984.77 | 6.77 ms | 19.99 ms | 33.44 ms | 1.69 MB/s | 底层加固 |
| **V2 动态 API**（`GET /api/health`） | **16,740.56** | **5.97 ms** | **15.17 ms** | **26.81 ms** | 3.18 MB/s | FSM 去 `istringstream` 反升 +11.7% |
| **V2 静态文件**（`GET /`，4.8KB HTML） | **12,080.82** | 8.38 ms | 22.51 ms | 33.51 ms | **66.17 MB/s** | 每次 `realpath`+`ifstream` 读盘（阶段 3 优化靶子） |

### 3. 为阶段 3 精准定位的下一代瓶颈
通过这组对比数据，两个瓶颈一目了然：
1. **单 Reactor + 每次请求跨线程池往返** 依然把动态接口 QPS 锁在 ~1.7 万（阶段 3 升级 **主从 Reactor / One Loop Per Thread** 彻底打破）；
2. **静态文件每次请求都要 `realpath` + `open` + `read` 拷贝进用户态 `std::string` 再拷贝进 `writebuffer` 再 `send` 回内核**，开销明显（阶段 3 引入 **`sendfile` / `mmap` 零拷贝** 消除用户态冗余拷贝，同时把超时扫描换成 **小根堆定时器**、日志换成 **双缓冲异步日志**）。

---

## 四、考研复试高频追问与答题要点（本阶段必会）

1. **Q：为什么 HTTP 解析要用有限状态机（FSM），而不能简单找 `\r\n\r\n`？**
   * **答**：TCP 是面向字节流的，一个 HTTP 请求可能被拆成任意片（半包），也可能多个请求粘在一起（粘包），且 `POST` 请求在 `\r\n\r\n` 之后还有 `Content-Length` 指定的请求体。FSM 为每个连接维护当前解析阶段（`REQUEST_LINE → HEADERS → BODY → FINISH`），收到半包时挂起保存进度，下次 `recv` 直接断点续解析，避免 $O(N^2)$ 重复扫描；同时还能在流转途中实时校验各段长度上限，防御 OOM 慢速攻击。
2. **Q：你的服务器怎么处理 HTTP/1.1 长连接（Keep-Alive）和短连接？短连接何时关闭 socket？**
   * **答**：按 RFC 7230 解析 `Connection` 头，若未指定则 HTTP/1.1 默认长连接、HTTP/1.0 默认短连接。遇到短连接（或 400 协议错误）时，先停止继续读取该连接后续请求，给连接打上 `closeAfterWrite` 标记，**必须等 `writebuffer` 所有响应字节完全 `send` 进内核后再调用 `close()`**，避免响应未发完就关闭导致对端收到 RST。
3. **Q：多线程处理同一条 TCP 连接上的多个粘包（流水线）请求时，如何保证响应不乱序？**
   * **答**：给每条连接维护递增请求序号 `nextRequestSeq` 和待发序号 `nextSendSeq`，以及一个按序排列的重排缓存 `reorderResponses`。主线程解析出请求时分配序号，工作线程完成后携带序号回调主线程；若恰好等于 `nextSendSeq` 直接发送，若乱序提前到达则暂存，等前面的响应发完后按序一起写出，保证 HTTP/1.1 Pipelining 严格有序。
4. **Q：静态文件服务器怎么防止目录穿越（`../../etc/passwd`）攻击？只判断字符串里有没有 `".."` 够吗？**
   * **答**：只判断原始 URL 里的 `".."` 是不够的，因为攻击者可以用 URL 编码（`%2e%2e%2f`）绕过，或者利用目录内已有的符号链接（symlink）跳出静态根目录。我们做了三层纵深防御：① 先做 URL 解码并按路径段拦截 `..`、`\`、`\0`；② 用 Linux 系统调用 `realpath()` 解析出目标文件的物理绝对路径，校验它必须以规范化后的静态根目录为前缀；③ 用 `stat()` 确认目标是普通文件（`S_ISREG`）而非目录或特殊设备。
5. **Q：同样返回几十字节响应，为什么你引入了更复杂的状态机和路由表，V2 的 QPS 反而比 V1 更高？**
   * **答**：V1 解析请求时每次都构造了多个 `std::istringstream` 对象，C++ 流内部涉及 `locale` 与多次临时内存分配；V2 改为基于 `size_t` 下标偏移的零流式状态机解析，配合 `std::string::reserve()` 预分配，减少了不少热路径堆分配与拷贝开销，因此功能更全的同时性能不降反升。
