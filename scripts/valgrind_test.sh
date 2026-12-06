#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PORT=8080
LOG_DIR="$ROOT_DIR/logs"
VG_LOG="$LOG_DIR/valgrind_memcheck.log"
SERVER_OUT="$LOG_DIR/valgrind_server_stdout.log"
APP_LOG="$LOG_DIR/valgrind_async.log"

mkdir -p "$LOG_DIR"
rm -f "$VG_LOG" "$SERVER_OUT" "$APP_LOG"

if ! command -v valgrind >/dev/null 2>&1; then
    echo "[valgrind] 未检测到 valgrind，请先安装: sudo apt install -y valgrind"
    exit 1
fi

# Valgrind 不能与 ASan 混用，使用 Debug 构建以获取精准源码行号
"$ROOT_DIR/scripts/build.sh" debug
BIN="$ROOT_DIR/build/debug/server"

if python3 -c "import socket, sys; s = socket.socket(); r = s.connect_ex(('127.0.0.1', $PORT)); s.close(); sys.exit(0 if r == 0 else 1)"; then
    echo "[valgrind] 错误: 127.0.0.1:$PORT 已被占用"
    exit 1
fi

VG_PID=""
cleanup() {
    if [ -n "$VG_PID" ] && kill -0 "$VG_PID" 2>/dev/null; then
        kill -TERM "$VG_PID" 2>/dev/null || true
        for _ in $(seq 1 50); do
            if ! kill -0 "$VG_PID" 2>/dev/null; then
                break
            fi
            sleep 0.1
        done
        if kill -0 "$VG_PID" 2>/dev/null; then
            kill -KILL "$VG_PID" 2>/dev/null || true
        fi
    fi
}
trap cleanup EXIT

echo "[valgrind] 启动 Valgrind Memcheck + FD 跟踪..."
(
    cd "$ROOT_DIR" && exec valgrind \
        --leak-check=full \
        --show-leak-kinds=all \
        --track-fds=yes \
        --error-exitcode=99 \
        --log-file="$VG_LOG" \
        "$BIN" --config config/server.conf --port "$PORT" --access-log --log-file "$APP_LOG"
) >"$SERVER_OUT" 2>&1 &
VG_PID=$!

READY=0
for _ in $(seq 1 100); do
    if ! kill -0 "$VG_PID" 2>/dev/null; then
        echo "[valgrind] 进程启动失败，日志如下:"
        cat "$VG_LOG" || true
        cat "$SERVER_OUT" || true
        exit 1
    fi
    if python3 -c "import socket, sys; s = socket.socket(); r = s.connect_ex(('127.0.0.1', $PORT)); s.close(); sys.exit(0 if r == 0 else 1)"; then
        READY=1
        break
    fi
    sleep 0.1
done

if [ "$READY" -ne 1 ]; then
    echo "[valgrind] 等待端口 $PORT 就绪超时"
    exit 1
fi

echo "[valgrind] 服务端已就绪 (PID=$VG_PID)，执行核心自动化测试..."
set +e
python3 "$ROOT_DIR/tests/test_server.py" --host 127.0.0.1 --port "$PORT"
TEST_EXIT=$?

echo "[valgrind] 发送 SIGTERM 触发优雅停机并收集 Valgrind 终检报告..."
kill -TERM "$VG_PID" 2>/dev/null || true
wait "$VG_PID"
VG_EXIT=$?
VG_PID=""
set -e

echo "================ Valgrind 报告摘要 ================"
grep -E "HEAP SUMMARY|in use at exit|definitely lost|indirectly lost|possibly lost|still reachable|All heap blocks|FILE DESCRIPTORS|ERROR SUMMARY" "$VG_LOG" || true
echo "==================================================="

if [ "$TEST_EXIT" -ne 0 ] || [ "$VG_EXIT" -ne 0 ]; then
    echo "[valgrind] 检验失败 (test_exit=$TEST_EXIT, valgrind_exit=$VG_EXIT)"
    cat "$VG_LOG" || true
    exit 1
fi

echo "[valgrind] Valgrind Memcheck + FD 跟踪 0 错误、0 泄漏通过！"
