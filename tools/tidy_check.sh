#!/usr/bin/env bash
# clang-tidy 检查（T003）：对 src/ 全部翻译单元以 --warnings-as-errors='*' 运行（规则见 .clang-tidy，
# 头文件过滤 include/netio/.*）。要求 build/dev/compile_commands.json 已生成（dev 预设默认导出）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
if ! command -v clang-tidy >/dev/null 2>&1; then
  echo "tidy_check: clang-tidy not found in PATH (pip install --user clang-tidy==18.1.8)" >&2
  exit 2
fi
if [ ! -f build/dev/compile_commands.json ]; then
  echo "tidy_check: build/dev/compile_commands.json missing; run cmake --preset dev first" >&2
  exit 2
fi
bad=0
files=0
while IFS= read -r f; do
  files=$((files + 1))
  out=$(clang-tidy -p build/dev --quiet --warnings-as-errors='*' "$f" 2>&1)
  if [ $? -ne 0 ]; then
    bad=$((bad + 1))
    echo "TIDY FAILED: $f"
    printf '%s\n' "$out" | grep -E '(warning|error):' | head -5
  fi
done < <(find src -type f -name '*.cc' | sort)
if [ "$bad" -gt 0 ]; then
  echo "tidy_check: $bad/$files files have diagnostics"
  exit 1
fi
echo "tidy_check: passed ($files files, 0 diagnostics)"
