#!/usr/bin/env python3
"""生成最小 CycloneDX 风格 SBOM（T103）。

扫描源码中的第三方 include 与构建配置，输出本项目的组件清单：
  - 本项目（netio，Apache-2.0 许可证）
  - 运行时第三方依赖（预期为空：核心零第三方依赖）
  - 测试依赖（gtest，仅测试目标）
  - 工具链（记录检测到的 g++/cmake 版本，可选）

用法：python tools/gen_sbom.py [--out docs/release/sbom.json] [--root PATH]
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

KNOWN_THIRD_PARTY = {
    "gtest": ("pkg:conda/gtest@1.11.0", "BSD-3-Clause", "test"),
    "gmock": ("pkg:conda/gtest@1.11.0", "BSD-3-Clause", "test"),
    "benchmark": ("pkg:github/google/benchmark", "Apache-2.0", "benchmark"),
    "openssl": ("pkg:generic/openssl", "Apache-2.0", "optional"),
    "spdlog": ("pkg:conan/spdlog", "MIT", "optional"),
    "fmt": ("pkg:conan/fmt", "MIT", "optional"),
}

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*<([a-zA-Z0-9_]+)/', re.M)


def detect_headers(root: Path) -> set[str]:
    tops: set[str] = set()
    for base in ("include", "src", "tests", "benchmarks", "examples"):
        d = root / base
        if not d.is_dir():
            continue
        for p in d.rglob("*"):
            if p.is_file() and p.suffix in {".h", ".cc", ".cpp", ".hpp"}:
                text = p.read_text(encoding="utf-8", errors="ignore")
                for m in INCLUDE_RE.finditer(text):
                    tops.add(m.group(1))
    return tops


def netio_version() -> str:
    """从 include/netio/base/version.h 读取 kVersionString（唯一来源）。"""
    path = Path(__file__).resolve().parent.parent / "include" / "netio" / "base" / "version.h"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return "unknown"
    m = re.search(r'kVersionString\s*=\s*"([^"]+)"', text)
    return m.group(1) if m else "unknown"


def tool_version(cmd: list[str]) -> str | None:
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=5)
        line = (out.stdout or out.stderr).strip().splitlines()
        return line[0] if line else None
    except Exception:
        return None


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=str(Path(__file__).resolve().parent.parent))
    parser.add_argument("--out", default="")
    args = parser.parse_args()
    root = Path(args.root).resolve()

    tops = detect_headers(root)
    components = []
    runtime_third_party = sorted(t for t in tops if t in KNOWN_THIRD_PARTY and KNOWN_THIRD_PARTY[t][2] != "test")
    for name in sorted(tops):
        if name in KNOWN_THIRD_PARTY:
            purl, lic, scope = KNOWN_THIRD_PARTY[name]
            components.append({
                "type": "library",
                "name": name,
                "purl": purl,
                "license": lic,
                "scope": scope,
            })

    sbom = {
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "version": 1,
        "metadata": {
            "component": {
                "type": "application",
                "name": "netio",
                "version": netio_version(),
                "description": "High-performance C++ network programming framework",
            },
            "properties": [
                {"name": "netio:runtime_third_party_deps", "value": ", ".join(runtime_third_party) or "none"},
                {"name": "netio:third_party_include_tops", "value": ", ".join(sorted(tops & set(KNOWN_THIRD_PARTY))) or "none"},
                {"name": "netio:toolchain:g++", "value": tool_version(["g++", "--version"]) or "unavailable"},
                {"name": "netio:toolchain:cmake", "value": tool_version(["cmake", "--version"]) or "unavailable"},
                {"name": "netio:toolchain:ninja", "value": tool_version(["ninja", "--version"]) or "unavailable"},
            ],
            "licenses": [{"expression": "Apache-2.0"}],
        },
        "components": components,
    }

    text = json.dumps(sbom, ensure_ascii=False, indent=2)
    if args.out:
        out_path = Path(args.out)
        if not out_path.is_absolute():
            out_path = root / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(text + "\n", encoding="utf-8")
        print(f"SBOM written: {out_path} (components={len(components)}, runtime_third_party={runtime_third_party or 'none'})")
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
