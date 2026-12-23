#!/usr/bin/env bash
# clang-format 检查（T003）：仓库内全部 C++ 源码须符合 .clang-format。
# 依赖：PATH 中可找到 clang-format（WSL 可用 `pip install --user clang-format==18.1.8`）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
if ! command -v clang-format >/dev/null 2>&1; then
  echo "format_check: clang-format not found in PATH" >&2
  exit 2
fi
bad=0
total=0
while IFS= read -r f; do
  total=$((total + 1))
  if ! clang-format --dry-run --Werror "$f" >/dev/null 2>&1; then
    echo "UNFORMATTED: $f"
    bad=$((bad + 1))
  fi
done < <(find include src tests examples benchmarks -type f \
  \( -name '*.h' -o -name '*.cc' -o -name '*.cpp' \) 2>/dev/null | sort)
if [ "$bad" -gt 0 ]; then
  echo "format_check: $bad/$total files unformatted (run: clang-format -i <file>)"
  exit 1
fi
echo "format_check: passed ($total files)"
