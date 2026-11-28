#!/usr/bin/env bash
# 构建 donsole-t（Qt6 终端窗口）
set -euo pipefail
cd "$(dirname "$0")"
command -v cmake >/dev/null || { echo "需要 cmake"; exit 1; }
pkg-config --exists Qt6Widgets 2>/dev/null || echo "提示: 需要 Qt6（Debian/Ubuntu: sudo apt install qt6-base-dev；macOS: brew install qt）"
cmake -S src -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc 2>/dev/null || echo 4)"
echo "构建完成: $(pwd)/build/donsole-t"
