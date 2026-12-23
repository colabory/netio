#!/usr/bin/env python3
"""指标接线一致性校验（T060）。

以 include/netio/obs/metric_names.h 为唯一来源：
  - 提取所有 `inline constexpr char kXxx[] = "netio_..."` 常量；
  - 在 src/ 与 include/（排除 metric_names.h 本身）中查找对常量的使用；
  - 输出“已接线 / 未接线”报告。

用法：python tools/gen_metrics.py [--root PATH] [--strict]
  --strict：存在未接线指标时退出码 1（CI 全量接线完成后启用）。
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

DECL_RE = re.compile(r'inline\s+constexpr\s+char\s+(k\w+)\[\]\s*=\s*"(netio_\w+)"')
EXTS = {".h", ".cc", ".cpp"}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=str(Path(__file__).resolve().parent.parent))
    parser.add_argument("--strict", action="store_true")
    args = parser.parse_args()
    root = Path(args.root).resolve()
    names_header = root / "include" / "netio" / "obs" / "metric_names.h"
    if not names_header.is_file():
        print(f"missing {names_header}")
        return 1

    decls = DECL_RE.findall(names_header.read_text(encoding="utf-8"))

    # 收集源码文本（排除 metric_names.h 自身）
    texts = []
    for base in ("src", "include"):
        d = root / base
        if not d.is_dir():
            continue
        for p in d.rglob("*"):
            if p.is_file() and p.suffix in EXTS and p.resolve() != names_header.resolve():
                texts.append(p.read_text(encoding="utf-8", errors="ignore"))
    corpus = "\n".join(texts)

    wired, missing = [], []
    for const, metric in decls:
        pattern = re.compile(r"\b" + re.escape(const) + r"\b")
        (wired if pattern.search(corpus) else missing).append(f"{const} -> {metric}")

    print(f"指标总数: {len(decls)}  已接线: {len(wired)}  未接线: {len(missing)}")
    for item in wired:
        print(f"  [WIRED]   {item}")
    for item in missing:
        print(f"  [MISSING] {item}")

    if args.strict and missing:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
