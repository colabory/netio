#!/usr/bin/env bash
# 生成 Doxygen API 文档到 docs/api/html（需要本机安装 doxygen；CI docs job 会 apt 安装）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if ! command -v doxygen >/dev/null 2>&1; then
  echo "gen_api_docs: doxygen not found (install doxygen, e.g. 'apt-get install doxygen')" >&2
  exit 2
fi

cd "$ROOT/docs"
rm -rf api
doxygen Doxyfile
if [ ! -f api/html/index.html ]; then
  echo "gen_api_docs: docs/api/html/index.html was not generated" >&2
  exit 1
fi
echo "gen_api_docs: generated docs/api/html/index.html"
