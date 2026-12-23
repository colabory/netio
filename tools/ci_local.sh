#!/usr/bin/env bash
# 本地 CI 等价门禁（T005）：按 .github/workflows/ci.yml 顺序执行
#   lint（依赖方向 / 指标覆盖 / clang-format）→ dev 构建 + clang-tidy + ctest
#   → tsan → 可选构建（TLS / ZLIB / 动态插件）。
# 用法：bash tools/ci_local.sh           （全量，耗时数分钟）
#       bash tools/ci_local.sh --quick   （跳过 tsan 与可选构建）
set -euo pipefail
export PATH="$HOME/.local/bin:$HOME/miniconda3/bin:$PATH"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
QUICK=0
if [ "${1:-}" = "--quick" ]; then QUICK=1; fi
PREFIX="${CMAKE_PREFIX_PATH:-$HOME/miniconda3}"

echo "=== [1/5] lint ==="
python3 tools/dependency_check.py
python3 tools/gen_metrics.py --strict
bash tools/format_check.sh

echo "=== [2/5] dev configure + build ==="
cmake --preset dev -DCMAKE_PREFIX_PATH="$PREFIX"
cmake --build --preset dev

echo "=== [3/5] clang-tidy + dev tests ==="
bash tools/tidy_check.sh
ctest --preset dev --output-on-failure

if [ "$QUICK" -eq 1 ]; then
  echo "=== CI local (quick) PASSED ==="
  exit 0
fi

echo "=== [4/5] tsan ==="
cmake --preset tsan -DCMAKE_PREFIX_PATH="$PREFIX"
cmake --build --preset tsan
setarch "$(uname -m)" -R ctest --preset tsan --output-on-failure

echo "=== [5/5] optional builds: TLS / ZLIB / DYN_PLUGIN ==="
cmake -S . -B build/tls -G Ninja -DCMAKE_PREFIX_PATH="$PREFIX" -DCMAKE_BUILD_TYPE=Debug \
  -DNETIO_WITH_TLS=ON -DNETIO_ENABLE_SANITIZERS=ON -DNETIO_ENABLE_ASSERTS=ON \
  -DNETIO_BUILD_TESTS=ON -DNETIO_BUILD_EXAMPLES=OFF -DNETIO_WERROR=ON
cmake --build build/tls --target netio_tls_transport_test netio_net_server_tls_test
ctest --test-dir build/tls -R tls --output-on-failure
cmake -S . -B build/zlib -G Ninja -DCMAKE_PREFIX_PATH="$PREFIX" -DCMAKE_BUILD_TYPE=Debug \
  -DNETIO_WITH_ZLIB=ON -DNETIO_ENABLE_SANITIZERS=ON -DNETIO_ENABLE_ASSERTS=ON \
  -DNETIO_BUILD_TESTS=ON -DNETIO_BUILD_EXAMPLES=OFF -DNETIO_WERROR=ON
cmake --build build/zlib --target netio_websocket_codec_test netio_websocket_echo_test \
  netio_websocket_client_test
ctest --test-dir build/zlib -R websocket --output-on-failure
cmake -S . -B build/dyn -G Ninja -DCMAKE_PREFIX_PATH="$PREFIX" -DCMAKE_BUILD_TYPE=Debug \
  -DNETIO_ENABLE_DYN_PLUGIN=ON -DNETIO_ENABLE_SANITIZERS=ON -DNETIO_ENABLE_ASSERTS=ON \
  -DNETIO_BUILD_TESTS=ON -DNETIO_BUILD_EXAMPLES=OFF -DNETIO_WERROR=ON
cmake --build build/dyn --target netio_dynamic_plugin_test
ctest --test-dir build/dyn -R dynamic_plugin --output-on-failure

echo "=== CI local PASSED ==="
