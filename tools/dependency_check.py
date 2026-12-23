#!/usr/bin/env python3
"""NetIO 依赖方向检查（T004）。

规则（见 specs/001-netio-core/constitution.md 第三条与 plan.md §3）：
  1. 层级单向：base(0) <- memory(1) <- core(2) <- net(3)/tls(3) <- protocol(4)
     <- runtime(5) <- obs(6)/plugin(6) <- sdk(7) <- rpc(8)
     一个文件只能 include 本身层级或更低层级的模块头（netio/<layer>/...）。
  2. 跨切面例外：base/ 与 obs/（可观测性，横切关注点）允许被任何层引用。
  3. 明确禁止：core、net 不得 include netio/protocol/* 的具体实现头。
  4. sdk 不得被低于 sdk 的层 include；rpc(8) 作为上层可选模块允许依赖 sdk。

只检查 include/ 与 src/；tests/、examples/、benchmarks/ 不受限。
用法：python tools/dependency_check.py [--root PATH]
退出码：0 = 通过，1 = 存在违规。
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

LAYER_ORDER = {
    "base": 0,
    "memory": 1,
    "core": 2,
    "net": 3,
    "tls": 3,       # 可选 TLS 装饰器：位于 net 之上（可引用 net/base/obs），不影响核心零依赖
    "protocol": 4,
    "runtime": 5,
    "obs": 6,
    "plugin": 6,
    "sdk": 7,
    "rpc": 8,       # 可选 RPC 上层模块：可引用 sdk/protocol/net/base
}

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]netio/([a-z_]+)/([^>"]*)')
CHECK_DIRS = ("include", "src")
EXTS = {".h", ".hh", ".hpp", ".cc", ".cpp"}


def layer_of(parts: tuple[str, ...]) -> str | None:
    """从相对路径片段推断模块层级（netio/<layer>/... 或 src/<layer>/...）。"""
    for p in parts:
        if p in LAYER_ORDER:
            return p
    return None


def check_file(path: Path, root: Path) -> list[str]:
    rel = path.relative_to(root)
    own_layer = layer_of(rel.parts)
    if own_layer is None:
        return []  # 非分层文件（如顶层 CMake 相关），跳过

    violations: list[str] = []
    try:
        text = path.read_text(encoding="utf-8", errors="ignore")
    except OSError as exc:  # pragma: no cover
        return [f"{rel}: 无法读取（{exc}）"]

    for lineno, line in enumerate(text.splitlines(), start=1):
        m = INCLUDE_RE.match(line)
        if not m:
            continue
        dep_layer = m.group(1)
        if dep_layer not in LAYER_ORDER:
            continue
        # 规则 2：跨切面例外（base 与 obs 允许被任何层引用）
        if dep_layer in ("base", "obs"):
            continue
        # 规则 4：sdk 不得被下层（< sdk）引用；rpc(8) 等上层可选模块允许依赖 sdk
        if (
            dep_layer == "sdk"
            and own_layer != "sdk"
            and LAYER_ORDER[own_layer] < LAYER_ORDER["sdk"]
        ):
            violations.append(
                f"{rel}:{lineno}: [{own_layer}] 禁止引用 sdk 层头: {line.strip()}"
            )
            continue
        # 规则 3：core/net 禁止协议头
        if own_layer in ("core", "net") and dep_layer == "protocol":
            violations.append(
                f"{rel}:{lineno}: [{own_layer}] 禁止引用协议层头: {line.strip()}"
            )
            continue
        # 规则 1：只能引用 <= 自己层级的模块
        if LAYER_ORDER[dep_layer] > LAYER_ORDER[own_layer]:
            violations.append(
                f"{rel}:{lineno}: [{own_layer}] 不得向上引用 [{dep_layer}] 层: {line.strip()}"
            )
    return violations


def main() -> int:
    parser = argparse.ArgumentParser(description="NetIO dependency direction check")
    parser.add_argument("--root", default=str(Path(__file__).resolve().parent.parent))
    args = parser.parse_args()
    root = Path(args.root).resolve()

    violations: list[str] = []
    scanned = 0
    for d in CHECK_DIRS:
        base = root / d
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.is_file() and path.suffix in EXTS:
                scanned += 1
                violations.extend(check_file(path, root))

    if violations:
        print(f"依赖检查失败：{len(violations)} 处违规（扫描 {scanned} 个文件）")
        for v in violations:
            print(f"  [FAIL] {v}")
        return 1
    print(f"依赖检查通过（扫描 {scanned} 个文件）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
