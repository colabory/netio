#!/usr/bin/env bash
# 在 WSL Ubuntu 中构建并测试（复用本地 g++ 13 + conda cmake/ninja/gtest）。
# 用法（Windows 侧）：
#   MSYS_NO_PATHCONV=1 wsl.exe -d Ubuntu -- bash /mnt/c/Users/27108/Desktop/netio/tools/wsl_build.sh [preset]
# 默认 preset=dev；可选 tsan / release。
set -euo pipefail

PRESET="${1:-dev}"
ROOT="/mnt/c/Users/27108/Desktop/netio"

export PATH="$HOME/.local/bin:$HOME/miniconda3/bin:$PATH"

cd "$ROOT"
echo "=== configure ($PRESET) ==="
cmake --preset "$PRESET" -DCMAKE_PREFIX_PATH="$HOME/miniconda3"

echo "=== build ($PRESET) ==="
cmake --build --preset "$PRESET"

echo "=== test ($PRESET) ==="
if [ "$PRESET" = "bench" ] || [ "$PRESET" = "fuzz" ]; then
  echo "skip tests for preset $PRESET"
elif [ "$PRESET" = "tsan" ]; then
  # WSL2 新内核 ASLR 下 TSan 报 "unexpected memory mapping"，用 setarch -R 关闭地址随机化
  setarch "$(uname -m)" -R ctest --preset "$PRESET" --output-on-failure
else
  ctest --preset "$PRESET" --output-on-failure
fi
