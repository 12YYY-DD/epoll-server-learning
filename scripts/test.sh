#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-asan}"
shift || true
EXTRA_TEST_ARGS=("$@")

PORT=8080
LOG_DIR="$ROOT_DIR/logs"
SERVER_LOG="$LOG_DIR/server_${MODE}_test.log"
ASYNC_LOG="$LOG_DIR/async_${MODE}_test.log"
mkdir -p "$LOG_DIR"
rm -f "$ASYNC_LOG"

"$ROOT_DIR/scripts/build.sh" "$MODE"

BIN="$ROOT_DIR/build/$MODE/server"
if [ ! -x "$BIN" ]; then
    echo "[test] 找不到可执行文件: $BIN"
    exit 1
fi

# 检查端口是否已被其他进程占用
if python3 -c "import socket, sys; s = socket.socket(); r = s.connect_ex(('127.0.0.1', $PORT)); s.close(); sys.exit(0 if r == 0 else 1)"; then
    echo "[test] 错误: 127.0.0.1:$PORT 已被占用，请先停止已有服务。"
    exit 1
fi

SERVER_PID=""
cleanup() {
    if [ -n "$SERVER_PID" ] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill -TERM "$SERVER_PID" 2>/dev/null || true
        for _ in $(seq 1 20); do
            if ! kill -0 "$SERVER_PID" 2>/dev/null; then
                break
            fi
            sleep 0.1
        done
        if kill -0 "$SERVER_PID" 2>/dev/null; then
            kill -KILL "$SERVER_PID" 2>/dev/null || true
        fi
        wait "$SERVER_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

echo "[test] 启动服务端 ($BIN) -> 日志: $SERVER_LOG"
export ASAN_OPTIONS="detect_leaks=1:halt_on_error=0:abort_on_error=0"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=0"
export LOG_FILE="$ASYNC_LOG"

(cd "$ROOT_DIR" && exec "$BIN") >"$SERVER_LOG" 2>&1 &
SERVER_PID=$!

# 等待端口就绪
READY=0
for _ in $(seq 1 30); do
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "[test] 服务端启动后立即退出！日志如下："
        cat "$SERVER_LOG"
        exit 1
    fi
    if python3 -c "import socket, sys; s = socket.socket(); r = s.connect_ex(('127.0.0.1', $PORT)); s.close(); sys.exit(0 if r == 0 else 1)"; then
        READY=1
        break
    fi
    sleep 0.1
done

if [ "$READY" -ne 1 ]; then
    echo "[test] 等待端口 $PORT 超时！日志如下："
    cat "$SERVER_LOG"
    exit 1
fi

echo "[test] 服务端已就绪 (PID=$SERVER_PID)，开始执行自动化测试..."
set +e
python3 "$ROOT_DIR/tests/test_server.py" --host 127.0.0.1 --port "$PORT" --binary "$BIN" "${EXTRA_TEST_ARGS[@]}"
TEST_EXIT=$?
set -e

SERVER_ALIVE=1
if ! kill -0 "$SERVER_PID" 2>/dev/null; then
    SERVER_ALIVE=0
    echo "[test] 警告: 测试期间服务端进程已异常退出！(常见原因: SIGPIPE 或段错误)"
fi

cleanup
SERVER_PID=""

SAN_ERROR=0
if grep -Eq "ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:" "$SERVER_LOG"; then
    SAN_ERROR=1
    echo
    echo "================ ASan / UBSan 检测到问题 ================"
    grep -n -C 5 -E "ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:" "$SERVER_LOG" || true
    echo "========================================================"
fi

if [ "$TEST_EXIT" -ne 0 ] || [ "$SERVER_ALIVE" -ne 1 ] || [ "$SAN_ERROR" -ne 0 ]; then
    echo
    echo "[test] 测试未通过 (test_exit=$TEST_EXIT, server_alive=$SERVER_ALIVE, sanitizer_error=$SAN_ERROR)"
    echo "--- 服务端日志末尾 (最多 40 行) ---"
    tail -n 40 "$SERVER_LOG" || true
    exit 1
fi

if [ ! -s "$ASYNC_LOG" ] || ! grep -q "Server stopped cleanly" "$ASYNC_LOG"; then
    echo "[test] 错误: 异步日志文件校验失败 ($ASYNC_LOG)"
    cat "$ASYNC_LOG" 2>/dev/null || true
    exit 1
fi

echo "[test] 全部测试通过、异步日志落盘完整且无 Sanitizer 报错！(mode=$MODE)"
