#!/usr/bin/env bash
set -euo pipefail

export PATH="$HOME/.local/bin:$PATH"

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THREADS="${1:-4}"
CONNECTIONS="${2:-100}"
DURATION="${3:-10s}"
PATH_URI="${4:-/}"
NOTE="${5:-manual}"

PORT=8080
LOG_DIR="$ROOT_DIR/logs"
mkdir -p "$LOG_DIR"
SERVER_LOG="$LOG_DIR/server_bench.log"

# 尝试提高当前会话的文件描述符软上限，支撑 c=500/c=1000 高并发梯度压测
ulimit -n 65535 2>/dev/null || ulimit -n 8192 2>/dev/null || ulimit -n 4096 2>/dev/null || true

BENCH_TOOL=""
if command -v wrk >/dev/null 2>&1; then
    BENCH_TOOL="wrk"
elif command -v ab >/dev/null 2>&1; then
    BENCH_TOOL="ab"
else
    echo "[bench] 未检测到 wrk 或 ab，请安装 apache2-utils 或编译 wrk。"
    exit 1
fi

"$ROOT_DIR/scripts/build.sh" release

BIN="$ROOT_DIR/build/release/server"
if python3 -c "import socket, sys; s = socket.socket(); r = s.connect_ex(('127.0.0.1', $PORT)); s.close(); sys.exit(0 if r == 0 else 1)"; then
    echo "[bench] 错误: 127.0.0.1:$PORT 已被占用，请先停止已有服务。"
    exit 1
fi

SERVER_PID=""
cleanup() {
    if [ -n "$SERVER_PID" ] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill -TERM "$SERVER_PID" 2>/dev/null || true
        sleep 0.3
        if kill -0 "$SERVER_PID" 2>/dev/null; then
            kill -KILL "$SERVER_PID" 2>/dev/null || true
        fi
        wait "$SERVER_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

echo "[bench] 启动 Release 版服务端 (stdout 重定向至 /dev/null 避免终端刷屏干扰)..."
(cd "$ROOT_DIR" && exec "$BIN") >/dev/null 2>"$SERVER_LOG" &
SERVER_PID=$!

READY=0
for _ in $(seq 1 30); do
    if python3 -c "import socket, sys; s = socket.socket(); r = s.connect_ex(('127.0.0.1', $PORT)); s.close(); sys.exit(0 if r == 0 else 1)"; then
        READY=1
        break
    fi
    sleep 0.1
done

if [ "$READY" -ne 1 ]; then
    echo "[bench] 服务端启动超时，错误日志："
    cat "$SERVER_LOG"
    exit 1
fi

URL="http://127.0.0.1:${PORT}${PATH_URI}"
echo
echo "备注: ${NOTE} | 工具: ${BENCH_TOOL} | CPU核数: $(nproc 2>/dev/null || echo unknown) | ulimit -n: $(ulimit -n) | 时间: $(date '+%Y-%m-%d %H:%M:%S')"
echo "-----------------------------------------------------------------------"
if [ "$BENCH_TOOL" = "wrk" ]; then
    echo "=== wrk -t${THREADS} -c${CONNECTIONS} -d${DURATION} --latency ${URL} ==="
    wrk -t"$THREADS" -c"$CONNECTIONS" -d"$DURATION" --latency "$URL"
else
    # 把类似 10s 的时长转换为秒数给 ab -t 使用
    DUR_SEC="${DURATION%s}"
    echo "=== ab -k -c ${CONNECTIONS} -t ${DUR_SEC} -n 500000 ${URL} ==="
    ab -k -c "$CONNECTIONS" -t "$DUR_SEC" -n 500000 "$URL"
fi
echo "-----------------------------------------------------------------------"

if ! kill -0 "$SERVER_PID" 2>/dev/null; then
    echo "[bench] 警告: 压测期间服务端异常退出！错误日志:"
    cat "$SERVER_LOG"
    exit 1
fi

echo "[bench] 压测完成，请将关键指标记录到 docs/WORKFLOW.md 的压测对比表。"
