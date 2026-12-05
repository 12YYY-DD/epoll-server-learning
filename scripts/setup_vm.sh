#!/usr/bin/env bash
set -euo pipefail

export PATH="$HOME/.local/bin:$PATH"

echo "=== Linux 虚拟机开发环境检查 ==="
echo "内核与系统: $(uname -srm)"
if [ -f /etc/os-release ]; then
    grep -E '^(PRETTY_NAME)=' /etc/os-release || true
fi
echo "CPU 核心数: $(nproc 2>/dev/null || echo unknown)"
echo

REQUIRED_TOOLS=(g++ cmake make python3)
OPTIONAL_TOOLS=(wrk ab gdb valgrind)
MISSING_REQ=()
MISSING_OPT=()

check_cmd() {
    local cmd="$1"
    if command -v "$cmd" >/dev/null 2>&1; then
        printf "  [OK]   %-10s -> %s\n" "$cmd" "$(command -v "$cmd")"
        return 0
    else
        printf "  [MISS] %-10s\n" "$cmd"
        return 1
    fi
}

echo "必备工具:"
for c in "${REQUIRED_TOOLS[@]}"; do
    if ! check_cmd "$c"; then
        MISSING_REQ+=("$c")
    fi
done

echo
echo "推荐工具 (压测/调试):"
for c in "${OPTIONAL_TOOLS[@]}"; do
    if ! check_cmd "$c"; then
        MISSING_OPT+=("$c")
    fi
done

echo
if command -v g++ >/dev/null 2>&1; then
    echo "g++ 版本: $(g++ --version | head -n 1)"
fi
if command -v cmake >/dev/null 2>&1; then
    echo "cmake 版本: $(cmake --version | head -n 1)"
fi

if [ ${#MISSING_REQ[@]} -gt 0 ]; then
    echo
    echo "[警告] 缺少必备工具: ${MISSING_REQ[*]}"
    echo "Ubuntu/Debian 可运行以下命令安装:"
    echo "  sudo apt update && sudo apt install -y build-essential cmake python3"
    exit 1
fi

if [ ${#MISSING_OPT[@]} -gt 0 ]; then
    echo
    echo "[提示] 可选工具未安装: ${MISSING_OPT[*]}"
    echo "Ubuntu/Debian 可按需安装:"
    echo "  sudo apt update && sudo apt install -y wrk apache2-utils gdb valgrind"
fi

echo
echo "环境检查通过，可以开始构建与测试！"
