# 开发与联调工作流指南（Remote-SSH + Linux 虚拟机）

本项目采用 **Windows 宿主机 IDE（Remote-SSH）直连 Linux 虚拟机** 的原生研发工作流：界面在 Windows 流畅运行，代码、Linux 头文件补全、编译、ASan 体检、`gdb` 调试与 `wrk` 压测全部在虚拟机内原生完成。

---

## 一、这套工作流为什么这样设计？

1. **三套独立构建目录（`build/debug`、`build/asan`、`build/release`）**
   * `debug`（`-O0 -g`）：保留完整调试符号，配合 IDE / `gdb` 单步调试。
   * `asan`（`-fsanitize=address,undefined`）：运行时实时捕获**内存泄漏、堆/栈越界、释放后使用（UAF）、未定义行为**；C++ 网络服务器每次改完代码先跑 `test.sh asan` 做全身体检。
   * `release`（`-O2 -DNDEBUG`）：压测专用，保证 QPS/延迟数据真实反映线上表现。
2. **`compile_commands.json` 自动软链**
   * [CMakeLists.txt](../CMakeLists.txt) 开启 `CMAKE_EXPORT_COMPILE_COMMANDS`，[build.sh](../scripts/build.sh) 构建后自动将其软链到根目录，Remote-SSH 下的 `clangd` / C++ 插件无需手动配置就能精准跳转 `<sys/epoll.h>` 与项目头文件。
3. **底层 Socket 自动化测试套件（`tests/test_server.py`）**
   * 零第三方依赖，模拟 `curl` 难以稳定复现的 **TCP 半包拆包（切开 `\r\n\r\n`）**、**TCP 粘包流水线**、**并发请求**、**TCP RST 异常断连（验证 `SIGPIPE` 保护）** 及 **10s+ 空闲超时**。

---

## 二、首次接入 Linux 虚拟机（3 步完成）

### 1. 在 Linux 虚拟机内开启 SSH 服务并查看 IP
```bash
sudo apt update && sudo apt install -y openssh-server git
sudo systemctl enable --now ssh
ip a   # 查看虚拟机局域网 IP（如 192.168.x.x）
```

### 2. 在 Windows 配置 SSH 免密登录（可选但强烈推荐）
在 Windows PowerShell 中执行（将 `ubuntu@192.168.x.x` 替换为你的虚拟机用户名和 IP）：
```powershell
if (-not (Test-Path "$HOME\.ssh\id_ed25519")) { ssh-keygen -t ed25519 }
type "$HOME\.ssh\id_ed25519.pub" | ssh ubuntu@192.168.x.x "mkdir -p ~/.ssh && chmod 700 ~/.ssh && cat >> ~/.ssh/authorized_keys && chmod 600 ~/.ssh/authorized_keys"
```

### 3. 用 IDE Remote-SSH 连接虚拟机并拉取仓库
1. 在 IDE 左下角（或命令面板）选择 **Remote-SSH: Connect to Host**，输入 `ubuntu@192.168.x.x` 连接虚拟机。
2. 在虚拟机终端中拉取你的仓库（先把当前 Windows 的工作流改动提交并 `git push`）：
   ```bash
   git clone <你的远程仓库地址> epoll-server-learning
   cd epoll-server-learning
   chmod +x scripts/*.sh
   ./scripts/setup_vm.sh
   ```
3. 在 Remote-SSH 窗口中 **Open Folder** 打开 `epoll-server-learning`，如果提示缺少 `g++`/`cmake`/`wrk`，按 `setup_vm.sh` 输出的 `apt` 命令安装即可。

---

## 三、日常研发命令速查（虚拟机终端）

| 场景 | 命令 | 说明 |
| :--- | :--- | :--- |
| 检查环境 | `./scripts/setup_vm.sh` | 检查编译器、CMake、Python3、`wrk`、`gdb`、`valgrind` |
| 编译 | `./scripts/build.sh debug` | 可选 `debug` / `asan` / `release`，加 `--clean` 清空重编 |
| 自动化测试 + 体检 | `./scripts/test.sh asan` | 编译 → 拉起服务 → 跑底层 Socket 测试 → 检查 ASan/UBSan |
| 全量测试（含超时） | `./scripts/test.sh asan --with-timeout` | 额外验证 10s+ 空闲连接超时断开 |
| 前台运行调试 | `./build/debug/server` | 前台启动监听 `8080`，便于浏览器/curl 调试，`Ctrl+C` 停止 |
| 性能基准压测 | `./scripts/bench.sh 4 100 10s / baseline` | 自动编 Release 并执行 `wrk --latency` 压测 |

---

## 四、固定迭代闭环

后续每个阶段都按 5 步推进，确保既掌握设计原理与核心技术栈，又有扎实的工程质量与量化数据：

1. **设计对齐**：先讲清“为什么这样设计、底层原理/数据结构选型、常见面试坑点”。
2. **代码实现**：落地模块代码，并往 [tests/test_server.py](../tests/test_server.py) 补充新场景的自动化测试。
3. **体检验收**：执行 `./scripts/test.sh asan`，要求编译告警清零、测试全通过、ASan/UBSan 零报错。
4. **量化压测**：涉及性能改动时执行 `./scripts/bench.sh`，将指标记入下方对比表。
5. **复盘提交**：小步提交 Git，沉淀本阶段的**考研复试高频问答要点**。

---

## 五、分阶段路线图与压测对比表

### 演进里程碑
- [x] **阶段 0**：打通 Linux 虚拟机免密 SSH 工作流，跑通 `./scripts/test.sh asan` 与 `./scripts/bench.sh`（已记录 V0 基线）
- [x] **阶段 1（底层加固）**：`SIGPIPE` 忽略、`weak_ptr` 防 fd 复用、`handleWrite` 修复、优雅停机、消除头文件 `using namespace std`（详见 [stage1_hardening.md](stage1_hardening.md)）
- [x] **阶段 2（HTTP 产品成型）**：状态机完整解析（含 Body/Query）、Keep-Alive、流水线保序、路由分发、静态文件服务与防目录穿越、实时监控首页（详见 [stage2_http_server.md](stage2_http_server.md)）
- [x] **阶段 3（性能与架构进阶）**：索引小根堆定时器、双缓冲异步日志、`sendfile` 零拷贝、主从 Reactor（One Loop Per Thread）（详见 [stage3_high_performance.md](stage3_high_performance.md)）
- [x] **阶段 4（产品化与复试呈现）**：统一配置系统（CLI/ENV/Conf）、精准 503 限流与 `EMFILE` Idle FD 防护、类 Nginx 异步 Access Log、多阶段 `Dockerfile`、`systemd`、Valgrind 0 泄漏终检、多梯度压测、`README.md` 与复试手册（详见 [stage4_production.md](stage4_production.md) & [interview_guide.md](interview_guide.md)）

### 压测性能演进记录（用于复试展示）

> 测试环境：Ubuntu 20.04.6 LTS（Linux 5.15 x86_64），4 vCPU，`g++ 9.4.0 -O2`，`wrk -t4 -c100 -d10s --latency http://127.0.0.1:8080/`

| 版本 | 核心改动说明 | QPS (Req/sec) | 平均延迟 | P99 延迟 | Socket 错误数 | 备注 |
| :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| **V0 基线** | 单 Reactor + 4 线程 + 同步 `cout` | 10,342.70 | 9.48 ms | 24.35 ms | 0 | Max 延迟 221.31 ms |
| **V1 加固** | 忽略 `SIGPIPE`、`weak_ptr` 防 fd 复用、直接 `send` 优先、分级日志、优雅停机 | 14,984.77 | 6.77 ms | 19.99 ms | 0 | QPS +44.9%，Max 延迟从 221ms 降至 33ms |
| **V2 HTTP (/api/health)** | 有限状态机(去 `istringstream`) + Router + 流水线保序 + 原子指标 | 16,740.56 | 5.97 ms | 15.17 ms | 0 | 相比 V1 再涨 +11.7%，Max 延迟 26.81ms |
| **V2 静态文件 (GET /)** | 磁盘实时读取 4.8KB `www/index.html` (`realpath`+`ifstream`) | 12,080.82 | 8.38 ms | 22.51 ms | 0 | 吞吐 66.17 MB/s，作为阶段 3 零拷贝对照组 |
| **V3 进阶 (/api/health)** | 主从 Reactor(4 IO线程) + 索引小根堆 + 双缓冲异步日志 | **122,040.30** | **1.79 ms** | **11.82 ms** | 0 | **11.80× 于 V0**，P50 仅 **407 μs**，10s 处理 123 万请求 |
| **V3 零拷贝 (GET /)** | 主从 Reactor + `sendfile` 零拷贝 + `TCP_NODELAY` | **46,172.91** | **2.22 ms** | **6.26 ms** | 0 | **吞吐 263.59 MB/s**（3.98× 于 V2），10s 传 2.58 GB |
| **V4 梯度 (c=100)** | 产品完整版（Config + 503限流 + EMFILE防护） | **113,186.84** | **1.77 ms** | **10.95 ms** | 0 | `ulimit -n 65535`，P50 `0.47 ms` |
| **V4 梯度 (c=500)** | 同上，500 并发长连接 | **107,030.33** | **4.98 ms** | **18.80 ms** | 0 | 10s 处理 107.8 万请求 |
| **V4 梯度 (c=1000)** | 同上，1000 并发长连接 | **104,896.69** | **9.13 ms** | **22.83 ms** | 0 | 并发翻 10 倍 QPS 仅降 7.3%，0 错误；Valgrind `0 bytes in 0 blocks` |
