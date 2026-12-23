#!/usr/bin/env bash
# WSL Ubuntu 开发环境准备脚本（一次性执行）。
# 用法（在 Windows 侧）：MSYS_NO_PATHCONV=1 wsl.exe -d Ubuntu -- bash /mnt/c/Users/27108/Desktop/netio/tools/wsl_setup.sh
set -e
mkdir -p "$HOME/.local/bin"
ln -sf "$HOME/miniconda3/bin/cmake" "$HOME/.local/bin/cmake"
ln -sf "$HOME/miniconda3/bin/ctest" "$HOME/.local/bin/ctest"
export PATH="$HOME/.local/bin:$HOME/miniconda3/bin:$PATH"
echo "cmake: $(cmake --version | head -1)"
echo "--- pip install ninja ---"
"$HOME/miniconda3/bin/pip" install -q ninja 2>&1 | tail -2
ln -sf "$HOME/miniconda3/bin/ninja" "$HOME/.local/bin/ninja"
echo "ninja: $(ninja --version)"
echo "--- toolchain ---"
echo "g++: $(g++ --version | head -1)"
echo "--- net check ---"
curl -sI -m 10 https://github.com | head -1 || echo "github unreachable"
