# C/C++ Code Review Agent：如何让 LLM 用好 clangd 和 LSP

Repository index: [readme.md](../readme.md). 实现入口见 [cpp-review-context](cpp-review-context.md)。下面保留设计讨论。

设计建议 · 2026-12-20 · 面向已有 LSP 支持的 Code Review Agent

**保留 clangd，把面向编辑器的“按位置查询”封装成面向审查的“按符号取证”。**
先让 Agent 能从 diff 直接拿到变更符号、定义和相关调用代码，再按实际需求补充
Clang 分析能力。第一版不必重写语言服务器，也不必另建全仓代码图。

本文中的工具名、数据格式和审查案例均为设计示例，不代表 Codelint 已实现这些接口。

## 1. 为什么直接增加 LSP 工具不一定有效

LSP（Language Server Protocol）是编辑器与语言服务器之间的通信协议。
clangd 是实现该协议的 C/C++ 语言服务器。需要分别考虑两个问题：
clangd 能否提供可靠的语义信息，以及 Agent 能否以较低的成本用上这些信息。

### 编辑器有光标，Agent 有变更

编辑器可以直接发出这样的请求：

```json
{
  "method": "textDocument/definition",
  "params": {
    "textDocument": { "uri": "file:///project/src/vehicle.cpp" },
    "position": { "line": 126, "character": 23 }
  }
}
```

Agent 通常知道自己要检查的是某个调用点，却未必知道标识符的精确列号。
让模型计算行列、处理字符编码或根据函数名猜测重载，容易产生额外查询。
更合适的做法是由程序解析 diff 或搜索结果中的位置，为已解析的符号分配短 ID。
模型可以直接使用这个 ID：

```json
{ "tool": "inspect_symbol", "symbol_id": "S1024" }
```

如果同名函数有多个重载，先列出包含完整签名和位置的候选项，不要默认选择第一个。

### 位置列表还不是审查证据

`textDocument/references` 可以返回一批文件位置，但引用不一定是调用。
模型通常还要读文件、找到外围函数、判断用法，再决定哪里值得深入。
工具可以先完成这些机械步骤，返回带源码的结果：

```text
S1024  VehicleController::updateSpeed(uint32_t)
已识别 12 个直接调用点，当前展示 2 个

[S201] CruiseControl::run() — src/cruise.cpp:86
    controller.updateSpeed(targetSpeed);

[S302] EmergencyBrake::execute() — src/brake.cpp:124
    controller.updateSpeed(0U);
```

工具应说明结果是否截断、索引是否就绪、采用了哪种编译配置。函数指针、回调和虚调用
可能只能解析到候选目标。不要把“没有查到调用者”解释成“没有调用者”。

### 两项相关实验

- [ByteAsk：Claude Code with a Language Server（2026-11）](https://byteask.ai/research/lsp-claude-code-cpp)
  在 40 个 C/C++ 项目的 255 个问题上比较了两套工作流。每组 359 次修复尝试中，
  使用 clangd 的一组成功 270 次，对照组成功 275 次，差异没有统计显著性。
  搜索及修复任务的 Token 用量增加 19%，API 成本增加 11%。虽然搜索结果更短，
  Agent 却读取了更多文件内容，发起了更多模型请求。单独的可选使用实验中，
  Agent 仅在 5% 的运行中调用了语言服务器。针对指定重载的调用者查找任务，
  要求使用 LSP 只让平均召回率提高了 0.6 个百分点。
  [实验代码和样本](https://github.com/ByteAsk/lsp-claude-code-cpp)
- [SWElsp：Symbol-Indexed Navigation for Efficient Coding Agents（2026-12）](https://arxiv.org/abs/2612.29124)
  在搜索结果和错误堆栈中附加符号标识，让 Agent 可以直接获取定义和引用。
  作者报告，在保持任务表现的同时，SWE-bench Multilingual 上的 API 成本降低了
  10.1%–21.3%，SWE-QA 上降低了 19.8%–29.6%，搜索和读取产生的输出减少了
  17%–41%。消融实验中，仅增加导航工具反而让部分模型的任务成功率下降。
  [项目代码](https://github.com/THU-WingTecher/swelsp)

两项研究都是预印本，考察的是修复、导航或问答，并未直接测量 C/C++ PR 审查质量。
值得验证的假设是：**语义查询能否替代已有的重复搜索和文件读取，而不是在它们之外再增加一轮操作。**

## 2. 一次审查应该给模型什么

以返回类型变更为例。假设 PR 只改动了头文件中的一行：

```diff
- int32_t getSpeed();
+ uint32_t getSpeed();
```

只读 diff，模型很难判断有没有实际回归。审查工具可以在基线和新版本中分别解析声明，
找到调用点，优先返回依赖返回值符号性的用法，即使这些代码不在 diff 中：

```yaml
symbol_id: S1024
symbol: Vehicle::getSpeed
change: return_type_changed
before: int32_t
after: uint32_t
build_config: vehicle-release
callers_found: 8
usages_shown: 2
relevant_usages:
  - symbol: Controller::update
    location: controller.cpp:128
    code: |
      if (vehicle.getSpeed() < 0) {
          handleError();
      }
  - symbol: Monitor::check
    location: monitor.cpp:56
    code: |
      auto speed = vehicle.getSpeed();
      if (speed < 0) {
          reportInvalidSpeed();
      }
```

模型据此可以给出可核实的评论：

> `getSpeed()` 改为返回 `uint32_t` 后，`controller.cpp:128` 和 `monitor.cpp:56`
> 的 `< 0` 判断都恒为假。如果旧接口用负数表示读取失败，这两处将不再处理该错误。
> 请确认新的失败返回约定，并同步更新调用方和失败路径测试。

这里要区分**类型可以证明的事实**和**需要核对的业务约定**。前者是两个比较恒为假；
后者是旧接口是否真的用负数表示失败。下一步应按需读取实现、接口文档或测试。

## 3. 如何组织分析能力

### 审查入口：diff 和构建配置

- 输入基线版本、待审版本、统一 diff、PR 意图和项目规则。对删除的代码查询基线，
  对新增代码查询待审版本；签名变化需要比较两侧声明。
- 使用与目标构建匹配的 `compile_commands.json`、生成头文件、宏定义、语言标准和目标平台。
  编译数据库供分析工具使用，模型只需看到与当前结论有关的配置摘要。
- 头文件可能被不同翻译单元以不同宏定义包含。对于嵌入式项目，优先检查受影响的目标配置。
  如果只分析了其中一种，报告中应标明范围。

### 语义分析：优先复用已有能力

**clangd / LSP：日常语义导航。** 复用定义、引用、类型和跨文件索引。
除标准 LSP 请求外，还可以在确认当前版本支持后使用以下 clangd 扩展：

- `textDocument/symbolInfo`：从位置解析 Clang USR 和可用的 clangd 符号 ID。
- `textDocument/ast`：获取特定源码范围的 AST，提取隐式转换等必要事实。
- `textDocument/inactiveRegions`：接收当前配置下未生效的条件编译区域通知。

短 ID 是 Agent 会话中的查询句柄。后端应记录它对应的版本、构建配置和符号信息，
不要假设签名修改后两个版本的 USR 一定相同。

参考：[clangd 扩展](https://clangd.llvm.org/extensions) ·
[索引设计](https://clangd.llvm.org/design/indexing) ·
[编译命令和头文件处理](https://clangd.llvm.org/design/compile-commands)

**[Clang LibTooling](https://clang.llvm.org/docs/LibTooling.html)：C/C++ 专项分析。**
当导航无法回答问题时，可直接访问 AST、类型系统、预处理信息和控制流图。
适合检查隐式转换、模板实例化、宏展开及继承关系。跨函数数据流仍需专门分析，
不能从一棵 AST 直接得到。复用 Codelint 和 clang-tidy 的确定性诊断，
让模型解释规则、关联上下文。用于 AUTOSAR 预检时，保留规则 ID、位置与检查范围，
不要把模型判断当作合规证明。

**[Tree-sitter](https://tree-sitter.github.io/tree-sitter/)：构建环境不完整时的备选。**
适合快速提取函数边界、文件结构和 diff 对应的语法节点。
它不能独立确认重载选择、模板实例化或目标平台实际生效的宏配置。

**[SCIP](https://github.com/sourcegraph/scip) / [scip-clang](https://github.com/sourcegraph/scip-clang)：可选的持久化索引。**
如果 CI 反复为相同版本建立索引，可以评估预生成符号和引用索引。
先测量 clangd 自带的缓存或静态索引能否满足需求。SCIP 是索引格式，不是数据流分析引擎。

### 上下文处理：把工具结果变成可读证据

从变更符号开始，优先选择能说明行为变化的调用点、相关声明和测试。
合并重复片段，保留文件位置、外围函数及必要的分支条件。短函数可返回完整定义；
长函数先返回相关片段，并提供继续读取的入口。不要默认把整个 AST 或所有引用塞给模型。

保留文本搜索，用于查找注释、配置、文档、宏名称和未被索引的代码。
让搜索结果与语义查询共用同一套短 ID，避免模型重新定位已找到的代码。

## 4. 建议暴露给 Agent 的工具

### P0：优先封装现有 LSP 和文本搜索

- `get_changed_symbols`：将 diff 映射到函数、类、变量等符号，保留前后版本和变更位置。
- `inspect_symbol`：按 ID 返回签名、类型、定义位置和相关源码。
- `find_usages`：返回引用所在函数和源码，尽可能区分调用、读写、取地址等用法。
- `get_callers` / `get_callees`：返回调用关系及调用点，区分已解析和候选目标。
- `search_code`：搜索源码及非代码文本，能解析到符号时附加短 ID。

### P1：按实际审查需求补充 C/C++ 语义

- `get_type_info`：展开 `typedef`、`using` 等类型别名，保留原始写法。
- `get_implicit_conversions`：返回转换前后类型、发生位置和表达式。
- `get_macro_expansion`：返回指定翻译单元和配置下的宏展开结果。
- `get_inheritance`：查询基类、派生类和重写关系。
- `get_include_dependencies`：查找头文件变更可能影响的翻译单元。
- `get_diagnostics`：获取编译器、clang-tidy 和 Codelint 诊断，区分新增和已有问题。

### P2：需要额外分析能力的审查问题

- `compare_symbol_versions` / `analyze_change_impact`：比较接口和实现，定位可能受影响的使用点。
- `get_control_flow` / `get_dataflow`：提取与判断有关的执行路径和变量传播证据。
- `get_related_tests`：按符号引用、测试目标或历史关联寻找相关测试，说明匹配依据。

这些是工具职责划分，不要求每一项都作为独立方法提供给模型。对经常连续出现的查询，
例如“定位定义后读取函数体”，可在后端合并为一次调用。

## 5. 实施顺序与效果验证

1. **先改接口。** 给 diff 和搜索结果附加符号 ID，把定义和引用连同源码一起返回。
   保留文本搜索，不强制所有查询先走 LSP。
2. **再补语义。** 从历史误报、漏报中挑选高频问题，例如隐式转换、宏配置或重载选择，
   复用 Codelint 或通过 LibTooling 补齐缺失的证据。
3. **最后按需持久化。** 如果测量确认 CI 冷启动和重复查询成为瓶颈，再考虑增量索引。
   小规模场景可先用 SQLite 缓存查询结果，缓存键应区分源码版本和编译配置。

用同一批历史 PR 回放三种方案：纯文本搜索、现有 LSP 接口、带符号 ID 和源码片段的接口。
固定模型、审查提示、构建配置和预算，不向模型提供事后的修复提交或评审结论。
样本应包含有已知回归的变更，也要包含经人工确认没有相关问题的变更。

评估时优先看已知缺陷召回率、经人工确认的误报数，以及能否定位到 diff 外的受影响代码。
同时记录每个 PR 的工具调用次数、重复读取量、Token 成本和端到端耗时。
如果新接口只增加调用次数，却没有提高有效发现率或减少读取成本，就先调整返回内容和调用方式。
