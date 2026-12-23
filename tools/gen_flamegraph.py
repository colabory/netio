#!/usr/bin/env python3
"""生成 CPU 火焰图（纯标准库实现：perf record 采样 → perf script 解析 → 折叠栈 → SVG）。

用法：python3 tools/gen_flamegraph.py <output.svg> [--freq N] [--top N] [--] <command> [args...]

说明：
  - 需要 perf（Ubuntu: `apt-get install linux-tools-generic`）。WSL 下 /usr/bin/perf 可能因内核
    版本不匹配拒绝运行，脚本会自动回退到 /usr/lib/linux-tools-*/perf，也可用 NETIO_PERF_BIN 指定；
  - 仅用户态采样（`perf_event_paranoid=2` 可用；内核栈不采集）；
  - SVG 为本脚本自绘的简化火焰图（宽度 ∝ 样本数，纵向为调用栈深度，悬停显示样本数与占比），
    同时在 stdout 输出按 inclusive/exclusive 排序的热点函数表。
"""
from __future__ import annotations

import argparse
import glob
import html
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import defaultdict


def find_perf() -> str | None:
    env = os.environ.get("NETIO_PERF_BIN")
    if env and os.path.exists(env):
        return env
    candidate = shutil.which("perf")
    if candidate:
        try:
            r = subprocess.run([candidate, "--version"], capture_output=True, text=True, timeout=10)
            if r.returncode == 0:
                return candidate
        except Exception:
            pass
    libs = sorted(glob.glob("/usr/lib/linux-tools*/perf"))
    return libs[-1] if libs else None


FRAME_RE = re.compile(r"^\s+([0-9a-f]+)\s(.+?)\s\((.+)\)\s*$")
HEADER_RE = re.compile(r"^\S+\s+\d+\s+[\d.]+:\s")


def parse_perf_script(text: str) -> list[list[str]]:
    # 每个样本：栈帧按 leaf → root 排列。
    samples: list[list[str]] = []
    current: list[str] | None = None
    for line in text.splitlines():
        if HEADER_RE.match(line):
            if current:
                samples.append(current)
            current = []
            continue
        m = FRAME_RE.match(line)
        if m and current is not None:
            sym = m.group(2).strip()
            current.append(sym)
    if current:
        samples.append(current)
    return samples


def collapse(samples: list[list[str]]) -> dict[tuple[str, ...], int]:
    folded: dict[tuple[str, ...], int] = defaultdict(int)
    for stack in samples:
        if not stack:
            continue
        folded[tuple(reversed(stack))] += 1
    return folded


def hotspot_table(folded: dict[tuple[str, ...], int], top: int) -> tuple[list, list]:
    inclusive: dict[str, int] = defaultdict(int)
    exclusive: dict[str, int] = defaultdict(int)
    for stack, count in folded.items():
        for fn in set(stack):
            inclusive[fn] += count
        exclusive[stack[-1]] += count
    inc = sorted(inclusive.items(), key=lambda kv: (-kv[1], kv[0]))[:top]
    exc = sorted(exclusive.items(), key=lambda kv: (-kv[1], kv[0]))[:top]
    return inc, exc


class Node:
    def __init__(self, name: str):
        self.name = name
        self.count = 0
        self.children: dict[str, Node] = {}


def build_tree(folded: dict[tuple[str, ...], int]) -> Node:
    root = Node("root")
    for stack, count in folded.items():
        node = root
        node.count += count
        for fn in stack:
            child = node.children.get(fn)
            if child is None:
                child = Node(fn)
                node.children[fn] = child
            node = child
            node.count += count
    return root


def render_svg(root: Node, title: str, width: int = 1400, row_height: int = 18) -> str:
    total = max(root.count, 1)

    def max_depth(node: Node) -> int:
        if not node.children:
            return 1
        return 1 + max(max_depth(c) for c in node.children.values())

    depth = max_depth(root) + 1
    height = depth * row_height + 40
    rects: list[str] = []

    def layout(node: Node, x: float, y: float) -> None:
        cursor = x
        for name in sorted(node.children):
            child = node.children[name]
            w = width * child.count / total
            if w >= 1.0:
                pct = 100.0 * child.count / total
                label = name if len(name) <= max(4, int(w / 6.5)) else name[: max(4, int(w / 6.5)) - 1] + "…"
                tip = html.escape(f"{name}  samples={child.count} ({pct:.1f}%)")
                rects.append(
                    f'<rect x="{cursor:.1f}" y="{y:.1f}" width="{max(w - 1, 1):.1f}" '
                    f'height="{row_height - 1}" fill="{color_for(name)}" rx="2">'
                    f"<title>{tip}</title></rect>"
                )
                if w > 30:
                    rects.append(
                        f'<text x="{cursor + 3:.1f}" y="{y + row_height - 5:.1f}" '
                        f'font-size="11" fill="#000">{html.escape(label)}</text>'
                    )
                if child.children:
                    layout(child, cursor, y + row_height)
                cursor += w

    layout(root, 0.0, 24.0)
    head = (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}">'
        f'<style>text{{font-family:monospace}}</style>'
        f'<rect width="100%" height="100%" fill="#f4f4f4"/>'
        f'<text x="8" y="16" font-size="13" font-weight="bold">{html.escape(title)}</text>'
    )
    return head + "".join(rects) + "</svg>\n"


def color_for(name: str) -> str:
    # 稳定色相（避免纯红/纯绿，参考 FlameGraph 风格）。
    h = 0
    for ch in name:
        h = (h * 131 + ord(ch)) & 0xFFFFFFFF
    hue = h % 60 + 10
    return f"hsl({hue}, 70%, 72%)"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("output")
    parser.add_argument("--freq", type=int, default=99)
    parser.add_argument("--call-graph", default="dwarf,16384")
    parser.add_argument("--top", type=int, default=15)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    cmd = args.command
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    if not cmd:
        parser.error("missing command to profile")

    perf = find_perf()
    if perf is None:
        print("gen_flamegraph: perf not found (apt-get install linux-tools-generic or set NETIO_PERF_BIN)",
              file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory() as tmp:
        data = os.path.join(tmp, "perf.data")
        rec = subprocess.run(
            [perf, "record", "-F", str(args.freq), "--call-graph", args.call_graph, "-o", data, "--"]
            + cmd
        )
        if rec.returncode != 0:
            print(f"gen_flamegraph: perf record failed rc={rec.returncode}", file=sys.stderr)
            return rec.returncode
        sc = subprocess.run([perf, "script", "-i", data], capture_output=True, text=True)
        if sc.returncode != 0:
            print(f"gen_flamegraph: perf script failed: {sc.stderr[:200]}", file=sys.stderr)
            return sc.returncode
        samples = parse_perf_script(sc.stdout)

    folded = collapse(samples)
    if not folded:
        print("gen_flamegraph: no samples decoded", file=sys.stderr)
        return 1
    total = sum(folded.values())
    inc, exc = hotspot_table(folded, args.top)
    print(f"gen_flamegraph: samples={total} unique_stacks={len(folded)}")
    print(f"  top inclusive (of {total} samples):")
    for fn, c in inc:
        print(f"    {100.0 * c / total:5.1f}%  {c:6d}  {fn}")
    print(f"  top exclusive (of {total} samples):")
    for fn, c in exc:
        print(f"    {100.0 * c / total:5.1f}%  {c:6d}  {fn}")

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "w", encoding="utf-8") as f:
        f.write(render_svg(build_tree(folded), "NetIO: " + " ".join(cmd)))
    print(f"gen_flamegraph: wrote {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
