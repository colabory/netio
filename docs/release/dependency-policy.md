# 依赖与许可证策略（T103）

## 运行时依赖

- **核心零第三方依赖**：`include/` 与 `src/` 不包含任何第三方库头文件（`tools/gen_sbom.py` 扫描确认）。
- 白名单（编译开关，默认关闭）：`fmt`、`spdlog`（MIT 系许可）；`Abseil`/`Boost` 需 ADR 评审后引入。
- 新增依赖流程：提交 ADR 说明收益/体积/许可 → 更新本文件白名单 → `tools/gen_sbom.py` 重新生成 SBOM。

## 测试 / 工具依赖

| 组件 | 版本 | 许可 | 范围 |
|---|---|---|---|
| GoogleTest | 1.11.0（conda 提供） | BSD-3-Clause | 仅测试目标 |
| CMake / Ninja / g++ | 4.2.3 / 1.13.2 / 13.3.0 | BSD / Apache-2.0 / GPL-3.0+with-runtime-exception | 构建工具，不随产物分发 |

## 许可证声明

- 本项目 1.0.0 采用 **Apache License 2.0**（`LICENSE` / `NOTICE`，SBOM `Apache-2.0`；2026-12-23 由维护者确定）并更新 `LICENSE` 与 SBOM。
- 第三方许可证清单由 SBOM 输出（`docs/release/sbom.json`）。

## SBOM

```bash
python tools/gen_sbom.py --out docs/release/sbom.json
```

输出 CycloneDX 1.5 结构（组件、purl、许可证、scope、工具链版本）。

## 漏洞响应

- 当前无第三方运行时依赖 → 供应链暴露面限于构建/测试工具链。
- 引入依赖后：发布前用 `pip-audit`/`osv-scanner` 类工具扫描 SBOM（尚未接入 CI，见 T103 备注）；安全公告处理走 ADR 记录。
