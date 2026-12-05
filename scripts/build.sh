#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-debug}"
CLEAN="${2:-}"

case "$MODE" in
    debug)
        BUILD_DIR="$ROOT_DIR/build/debug"
        CMAKE_ARGS=(-DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=OFF)
        ;;
    asan)
        BUILD_DIR="$ROOT_DIR/build/asan"
        CMAKE_ARGS=(-DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON)
        ;;
    release)
        BUILD_DIR="$ROOT_DIR/build/release"
        CMAKE_ARGS=(-DCMAKE_BUILD_TYPE=Release -DENABLE_ASAN=OFF)
        ;;
    *)
        echo "用法: $0 [debug|asan|release] [--clean]"
        exit 1
        ;;
esac

if [ "$CLEAN" = "--clean" ]; then
    echo "[build] 清理构建目录: $BUILD_DIR"
    rm -rf "$BUILD_DIR"
fi

mkdir -p "$BUILD_DIR"

echo "[build] 配置 CMake (mode=$MODE)..."
(cd "$BUILD_DIR" && cmake "${CMAKE_ARGS[@]}" "$ROOT_DIR")

# 链接 compile_commands.json 到根目录，便于 IDE 自动识别头文件路径与宏定义
if [ -f "$BUILD_DIR/compile_commands.json" ]; then
    ln -sf "$BUILD_DIR/compile_commands.json" "$ROOT_DIR/compile_commands.json"
fi

JOBS="$(nproc 2>/dev/null || echo 2)"
echo "[build] 开始编译 (jobs=$JOBS)..."
cmake --build "$BUILD_DIR" -- -j"$JOBS"

echo "[build] 构建完成: $BUILD_DIR/server"
