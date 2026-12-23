# NetIO 编码规范（Coding Style，T003）

> 工具强制：`clang-format`（`.clang-format`）+ `clang-tidy`（`.clang-tidy`）。本文件只记录工具之外的约定。

## 1. 基础

- 标准：C++17（核心与公开 API）；协程适配层（`sdk/coroutine`）允许 C++20，但必须是独立编译目标。
- 格式化：2 空格缩进、100 列宽、`*` 与 `&` 靠左（`const char* p`）；与 `.clang-format`（Google 基）一致。
- 命名：
  - 类型/结构体/枚举/枚举值：`CamelCase`（`EventLoop`、`ConnectionState::kOpen`）
  - 函数/方法：`CamelCase`（`InLoopThread()`、`Send()`）
  - 成员变量：`snake_case_`（尾部下划线）；局部变量：`snake_case`
  - 常量：`kCamelCase`（`kMaxStages`）
  - 文件：`snake_case.h/.cc`（与类名对应：`event_loop.h` ↔ `EventLoop`）

## 2. 错误处理

- 热路径**不抛异常**；公开 API 返回 `Result<T>` / `ErrorCode`，并标 `[[nodiscard]]`。
- 错误传播用 `NETIO_TRY(expr)`；不要用异常做控制流。
- 所有公开 API 必须写注释说明：语义、线程安全、错误码、是否分配/阻塞。

## 3. 所有权与生命周期

- RAII：`std::unique_ptr` 优先；`shared_ptr` 仅用于跨线程/回调解绑。
- 禁止裸 `new`/`delete`（内存池内部实现除外）；禁止裸 `malloc`（池实现除外）。
- 系统资源（fd、timerfd、eventfd）用独立 RAII 封装；析构必须幂等。
- 热路径（§《宪法》第四条）：不分配、不阻塞、不抛异常、不隐式拷贝、不隐藏锁。

## 4. 头文件

- `#pragma once`；自身头文件放第一组 include，之后系统头、第三方、项目内（按字母序）。
- 头文件必须自包含（可单独编译）；不要依赖 include 顺序。
- 公开头文件放 `include/netio/<layer>/`，实现放 `src/<layer>/`；内部头文件放 `src/<layer>/internal/`（下划线后缀 `_internal.h` 区分）。
- 依赖方向：`base ← memory ← core ← net ← protocol ← runtime ← {obs, plugin} ← sdk`；由 `tools/dependency_check.py` 强制。

## 5. 并发

- `Connection` 公开方法线程安全；内部状态只在所属 `EventLoop` 线程修改。
- 锁：只允许短临界区；禁止持锁调用用户回调/跨线程等待；有界队列优先无锁。
- 共享数据用 `std::atomic` 时标注内存序；新增并发路径需通过 TSAN 预设。

## 6. 测试

- 新增/修改功能必须带单元测试（GTest）；测例名 `TEST(ModuleTest, Behavior)`，中文注释可。
- 错误路径、边界值、并发路径必须覆盖；解析/缓冲区类代码需配 Fuzz harness。
- 基准改动在 `benchmarks/`，与 `baseline.json` 对比。

## 7. 提交与评审

- 提交信息：`<module>: <imperative summary>`（如 `base: implement ErrorCode::ToString`）。
- 架构级变更必须新增 ADR（`docs/adr/`）；破坏性 API 变更需主版本号 + 迁移说明。

## 8. 格式与静态检查门禁（T003 本地实跑工具链）

工具来源（WSL，无需 sudo）：
```bash
pip install --user clang-format==18.1.8 clang-tidy==18.1.8   # 二进制落在 ~/.local/bin
```

脚本：
- `bash tools/format_check.sh`：全仓库（include/src/tests/examples/benchmarks）`clang-format --dry-run --Werror`，0 违规方可通过；修正用 `clang-format -i <file>`。
- `bash tools/tidy_check.sh`：先 `cmake --preset dev`（生成 `build/dev/compile_commands.json`），对 `src/` 全部翻译单元以 `--warnings-as-errors='*'` 运行 clang-tidy（头文件过滤 `include/netio/.*`），0 诊断方可通过。
- `bash tools/ci_local.sh [--quick]`：本地 CI 等价门禁（依赖方向/指标覆盖/格式 → dev 构建+tidy+ctest → tsan → TLS/ZLIB/动态插件可选构建）。
- `python3 tools/abi_check.py --check --libs-dir build/bench`：Release 静态库中 `netio::` 命名空间全局符号与 `docs/release/abi_baseline.json` 对比（符号级 ABI 门禁；实现改动产生的 STL 模板实例弱符号不计入）。

`.clang-tidy` 中**已关闭**的风格类检查及理由（启用集合 = bugprone/performance/readability 中未列出的其余检查）：
- `modernize-use-trailing-return-type`、`modernize-return-braced-init-list`、`modernize-use-auto`、`modernize-loop-convert`、`modernize-pass-by-value`、`modernize-deprecated-headers`、`modernize-concat-nested-namespaces`、`modernize-use-nodiscard`：显式类型/返回类型与现有代码风格一致，热路径可读性优先；
- `modernize-use-using`、`modernize-redundant-void-arg`：C ABI 头（`plugin.h`）保持 C 兼容写法；
- `performance-enum-size`：`ErrorCode` 基准类型 `int32` 与 RPC 线协议 4 字节编码绑定；
- `readability-uppercase-literal-suffix`：全仓库统一小写 `u/ull` 后缀；
- `readability-identifier-naming`、`readability-qualified-auto`、`readability-make-member-function-const`、`readability-convert-member-functions-to-static`、`readability-container-data-pointer`：命名约定见本文件 §2（k 前缀常量、snake_case 成员、C ABI 小写结构）；成员函数 const/static 由接口语义决定。
