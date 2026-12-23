#!/usr/bin/env python3
"""ABI 表面检查（T072 的本地可执行替代：abi-compliance-checker/abidiff 需额外安装，本仓库 CI 未预装）。

对 Release 构建（默认 build/bench）的各静态库归档提取【定义的全局符号】（nm -C --defined-only -g），
与基线文件（docs/release/abi_baseline.json）对比：
  - 符号消失（或签名改变 → 旧签名消失）= 破坏性 ABI 变更 → 失败（须升主版本并更新基线；
    或通过 --update 在明确评审后刷新基线）；
  - 新增符号 = 向后兼容，仅提示。
局限：仅比较符号级 ABI（C ABI/C++ 链接面）；结构体内存布局/虚表布局的细粒度变更由
abi-compliance-checker/abidiff 在具备工具的环境中补充核对（docs/release/release-checklist.md）。

用法：
  python3 tools/abi_check.py --generate [--libs-dir build/bench] [--out docs/release/abi_baseline.json]
  python3 tools/abi_check.py --check    [--libs-dir build/bench] [--baseline docs/release/abi_baseline.json]
退出码：0 通过；1 存在被移除的符号（破坏性）；2 环境/参数错误。
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

DEFAULT_LIBS = [
    "netio_base", "netio_memory", "netio_core", "netio_obs", "netio_protocol",
    "netio_runtime", "netio_plugin", "netio_net", "netio_sdk", "netio_rpc",
]


netio_PREFIXES = (
    "netio::",
    "vtable for netio::",
    "typeinfo for netio::",
    "typeinfo name for netio::",
    "guard variable for netio::",
    "non-virtual thunk to netio::",
    "virtual thunk to netio::",
)


def _is_netio_symbol(name: str) -> bool:
    if not name.startswith(netio_PREFIXES):
        return False
    # 编译器/优化相关的非公开符号不纳入 ABI 基线（不同 GCC 版本内联/clone 策略不同）：
    #  - lambda 闭包类型及其运算符/typeinfo（如 `...::{lambda(...)#1}::operator()`）；
    #  - `typeinfo name for` 为 RTTI 字符串变量，不是可链接 API。
    if "{lambda" in name or name.startswith("typeinfo name for "):
        return False
    return True


def collect_symbols(libs_dir: Path, libs: list[str]) -> dict[str, list[str]]:
    out: dict[str, list[str]] = {}
    for lib in libs:
        archive = libs_dir / f"lib{lib}.a"
        if not archive.is_file():
            continue
        proc = subprocess.run(
            ["nm", "-C", "--defined-only", "-g", str(archive)],
            capture_output=True, text=True, check=True,
        )
        names = set()
        for line in proc.stdout.splitlines():
            parts = line.split(" ", 2)
            # 格式: <addr> <type> <name>；跳过无地址行与弱/本地符号外的类型判断（-g 已过滤本地）。
            if len(parts) >= 3 and parts[1] in ("T", "D", "B", "R", "V", "W", "u"):
                name = parts[2].strip()
                # 仅统计 netio 命名空间符号：实现改动会改变从标准库模板实例化出的
                # 弱符号（如 std::deque/std::vector 内部符号），它们不属于公共 ABI。
                if name and _is_netio_symbol(name):
                    names.add(name)
        out[lib] = sorted(names)
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description="NetIO ABI symbol surface check")
    parser.add_argument("--libs-dir", default="build/bench")
    parser.add_argument("--baseline", default="docs/release/abi_baseline.json")
    parser.add_argument("--out", default="docs/release/abi_baseline.json")
    parser.add_argument("--generate", action="store_true")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    libs_dir = Path(args.libs_dir)
    if not libs_dir.is_dir():
        print(f"abi_check: libs dir not found: {libs_dir}（先构建 Release/bench 预设）", file=sys.stderr)
        return 2
    current = collect_symbols(libs_dir, DEFAULT_LIBS)
    if not current:
        print(f"abi_check: no static libs found in {libs_dir}", file=sys.stderr)
        return 2

    if args.generate:
        baseline = {"schema": "netio-abi-symbols-v1", "libraries": current}
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(baseline, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        total = sum(len(v) for v in current.values())
        print(f"abi_check: baseline written to {out} ({len(current)} libs, {total} symbols)")
        return 0

    if not args.check:
        parser.print_help()
        return 2

    baseline_path = Path(args.baseline)
    if not baseline_path.is_file():
        print(f"abi_check: baseline missing: {baseline_path}", file=sys.stderr)
        return 2
    baseline = json.loads(baseline_path.read_text(encoding="utf-8")).get("libraries", {})

    removed: list[str] = []
    added: list[str] = []
    for lib, old_symbols in baseline.items():
        new_symbols = set(current.get(lib, []))
        for sym in old_symbols:
            if sym not in new_symbols:
                removed.append(f"{lib}: {sym}")
        old_set = set(old_symbols)
        for sym in sorted(new_symbols):
            if sym not in old_set:
                added.append(f"{lib}: {sym}")

    total = sum(len(v) for v in current.values())
    print(f"abi_check: checked {len(current)} libs, {total} symbols; added={len(added)} removed={len(removed)}")
    if added:
        print("  [INFO] 新增符号（向后兼容）:")
        for a in added[:20]:
            print(f"    + {a}")
        if len(added) > 20:
            print(f"    ... 其余 {len(added) - 20} 条省略")
    if removed:
        print("  [FAIL] 被移除的符号（破坏性 ABI 变更；如为有意变更请升主版本并 --generate 更新基线）:")
        for r in removed[:40]:
            print(f"    - {r}")
        if len(removed) > 40:
            print(f"    ... 其余 {len(removed) - 40} 条省略")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
