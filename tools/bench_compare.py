#!/usr/bin/env python3
"""基准回归比较（T050）：report.json 相对 baseline.json，任一指标回退超过阈值则失败。

用法：python tools/bench_compare.py report.json benchmarks/baseline.json [--threshold 0.10]
退出码：0 = 通过；1 = 存在回退 / 缺指标 / 名称不匹配。
"""
from __future__ import annotations

import argparse
import json
import sys

HIGHER_IS_BETTER = ("msgs_per_sec", "mb_per_sec", "tasks_per_sec", "add_per_sec",
                    "pop_per_sec", "total_per_sec", "iterations_per_sec",
                    "handshakes_per_sec", "resumed_handshakes_per_sec")
LOWER_IS_BETTER = ("bytes_per_connection", "avg_ns", "overhead_pct", "trace_sample_ns")


def main() -> int:
    parser = argparse.ArgumentParser(description="NetIO benchmark regression compare")
    parser.add_argument("report")
    parser.add_argument("baseline")
    parser.add_argument("--threshold", type=float, default=0.10,
                        help="允许的回退比例（默认 0.10 = 10%%）")
    args = parser.parse_args()

    with open(args.report, encoding="utf-8") as f:
        report = json.load(f)
    with open(args.baseline, encoding="utf-8") as f:
        baseline = json.load(f)
    # 支持聚合基线 {"bench_echo": {...}, "bench_threadpool": {...}}
    name = report.get("name")
    if isinstance(name, str) and isinstance(baseline.get(name), dict):
        baseline = baseline[name]

    if report.get("name") != baseline.get("name"):
        print(f"name 不匹配: report={report.get('name')} baseline={baseline.get('name')}")
        return 1

    failed = False
    checked = 0
    for key in HIGHER_IS_BETTER:
        if key not in baseline:
            continue
        checked += 1
        if key not in report:
            print(f"[MISSING] {key}")
            failed = True
            continue
        base = float(baseline[key])
        cur = float(report[key])
        ratio = cur / base if base > 0 else 1.0
        ok = ratio >= (1.0 - args.threshold)
        tag = "OK" if ok else "REGRESSION"
        print(f"[{tag}] {key}: baseline={base:.1f} report={cur:.1f} ratio={ratio:.3f}")
        if not ok:
            failed = True

    if checked == 0:
        print("baseline 中未找到可比较的高优指标")
        return 1

    for key in LOWER_IS_BETTER:
        if key not in baseline:
            continue
        checked += 1
        if key not in report:
            print(f"[MISSING] {key}")
            failed = True
            continue
        base = float(baseline[key])
        cur = float(report[key])
        # 越低越好：允许上升不超过阈值（基线为 0 时按绝对值判断）
        ok = (cur <= base * (1.0 + args.threshold)) if base > 0 else (cur <= args.threshold)
        tag = "OK" if ok else "REGRESSION"
        ratio = (cur / base) if base > 0 else 0.0
        print(f"[{tag}] {key} (lower-is-better): baseline={base:.1f} report={cur:.1f} "
              f"ratio={ratio:.3f}")
        if not ok:
            failed = True

    print("基准比较通过" if not failed else "基准回归失败")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
