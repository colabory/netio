# Quickstart 演练记录（T106 / QAS-10）

- 日期：2026-12-23（v1.0.0 发布候选）
- 环境：WSL2 Ubuntu 24.04（内核 6.6.87，g++ 13.3，CMake/Ninja conda，GTest 1.11），14 逻辑核
- 演练方式：按 `specs/001-netio-core/quickstart.md` 步骤，在**全新目录**从零执行构建/测试/示例/基准并计时
  （脚本化单人演练；未引入外部新开发者，真人演练结果可由同一脚本复现）。
- 原始日志：`tools/_rehearsal.sh` 输出（本地 `build/reports/rehearsal.log`，未入库）。

## 演练结果（第 4 次运行，全部步骤通过）

| 步骤 | 结果 | 耗时 |
|---|---|---|
| [1] dev 配置（全新目录） | configure_rc=0 | 6 s |
| [2] dev 构建（ASAN/UBSAN + `-Werror`，含全部测试与示例） | build_rc=0 | 100 s |
| [3] dev ctest | **68/68 通过**（演练时点；此后新增 `unit.timer_wheel`（T022），当前为 69 套件） | 8 s |
| [4] echo 示例冒烟（Python 原始 socket 发送 LengthField 帧 → 回显 `hello`；SIGTERM 优雅关闭打印 `shutdown complete`） | client_rc=0 · server_rc=0 | 1 s |
| [5] http_server 示例冒烟（`/hello`→200 `world`；`/users/42`→200 `user=42`；SIGTERM 优雅关闭） | client_rc=0 | <1 s |
| [6] bench 配置 + `bench_echo`（Release，1 s 回显） | 配置/构建/运行 rc=0，≈331k msg/s | 13 s |
| **合计** | **≤30 分钟目标达成（QAS-10）** | **128 s（≈2.1 分钟）** |

## 演练中发现并修复的问题

1. **版本常量与版本字符串不一致**：1.0.0 升级时 `kVersionMinor` 未从 1 改为 0（`kVersionMajor=1, kVersionMinor=1` 而
   `kVersionString="1.0.0"`），被 `unit.clock` 的 `VersionTest.VersionStringMatchesComponents` 在干净构建的 ctest 中捕获；
   已修复（1.0.0）并将测试断言收紧为对版本字符串+三个分量同时校验。
2. **文档清晰度**：quickstart 未说明默认 `LengthFieldConfig` 的帧长度语义——长度字段值 = **帧总长（含 4 字节头）**
   （默认 `length_adjustment=0`）。已补充说明于 quickstart §2。
3. 演练脚本自身两处问题（非框架缺陷）：Python 客户端 `recv` 未循环收满导致短读；回显长度字段按总长解析。已修正脚本。

## 备注

- 本次演练未执行可选模块（TLS/ZLIB）与基准全量运行（这些在门禁与 `docs/performance/README.md` 中单独记录）；
  其在 quickstart §5b 中给出命令。
- 首次构建 100 s 主要为 Debug+ASAN 全目标编译；增量构建远小于此。
