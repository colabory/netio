# 001-netio-core —— NetIO 高性能 C++ 网络框架 SDD 包

本目录是 NetIO 的 **Spec-Driven Development（规格驱动开发）** 文档包，源码实现时与仓库 `include/ src/ tests/` 同仓维护。

## 阅读顺序

| 顺序 | 文件 | 作用 |
|---|---|---|
| 1 | `constitution.md` | 工程宪法：10 条不可协商的原则与合规检查 |
| 2 | `spec.md` | 规格：用户故事 US-01..08、功能需求 FR-01..12、质量属性场景 QAS-01..12、非目标、待确认约束 |
| 3 | `plan.md` | 技术方案：架构、模块、线程/内存/背压/管线/插件设计、配置、测试与 CI、迭代计划、风险 |
| 4 | `research.md` | 架构决策记录 ADR-0001..0012 与待验证研究项 |
| 5 | `data-model.md` | 核心实体、连接状态机、错误码分类、每连接内存核算、配置示例 |
| 6 | `contracts/` | 稳定接口契约头文件（error / event_loop / buffer / connection / codec / plugin / net_server） |
| 7 | `tasks.md` | 112 条任务、依赖、并行标记、迭代映射、关键路径、DoD |
| 8 | `quickstart.md` | 30 分钟上手指引与排障速查 |

## 方案一句话

**多 Reactor（one loop per thread）+ 业务线程池 + 分层解耦 + 插件化传输/协议 + 内置背压与可观测性**；默认 epoll、io_uring 可选；源码集成窄虚接口 + C ABI 二进制插件；以 epoll 传输、成本可控的方式先验证 10 万连接、P99<1ms 的风险原型，再固化生产基线。

## 如何开始实现

1. 先确认 `spec.md` §7 的约束问卷（1–20），更新为约束基线 v0.2。
2. 按 `tasks.md` 从 **T001** 开始（迭代 0：项目骨架与治理）；并行项见 `[P]`。
3. 每次实现一个 Phase 后对照对应 US/QAS 验收，再进入下一迭代。

## 状态

- 约束基线：**v0.2 已冻结**（按问卷建议值填写，见 `constraints-v0.2.md`；仅第 14 项团队与交付待确认）
- 本 SDD 包：**v1.1**（2026-12-21）
- 下一步：按 `tasks.md` 从 T001 开始实现（迭代 0）
