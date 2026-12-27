# 命令行

## 用法

```text
tap [选项] <源文件>
tap run [选项] <源文件> [-- 程序参数...]
tap check [选项] <源文件>
```

| 形式 | 说明 |
|---|---|
| `tap <源文件>` | 默认：编译为目标文件并链接成可执行文件 |
| `tap run ...` | 编译为本地可执行文件并运行，返回程序的退出码 |
| `tap check ...` | 只做编译期检查，不产出文件、不链接 |
| `tap`（不带任何参数） | 打印帮助并正常退出（退出码 0） |
| `tap -h` / `-V` | 打印帮助 / 版本与 git 提交 |

帮助信息有中英两版：**默认英文**；`LC_ALL` / `LC_MESSAGES` / `LANG` 中第一个非空的值以
`zh` 开头（如 `zh_CN.UTF-8`）时输出中文。优先级和 POSIX locale 一致，所以 `LC_ALL=C`
会把帮助钉回英文 —— CI 和容器里常常这么设。

## 选项

| 选项 | 说明 |
|------|------|
| `-h`, `--help` | 打印帮助 |
| `-V`, `--version` | 打印版本与 git 提交 |
| `-o <文件>` | 指定输出（IR / 目标文件 / 可执行文件名，视模式而定） |
| `-static` | 静态链接生成的本地可执行文件；仅适用于默认编译和 `run` |
| `-emit-llvm-ir` | 完整编译后写出 LLVM IR（默认 `output.ll`，可用 `-o` 覆盖） |
| `-emit-obj` | 写出目标文件（默认 `output.o`，可用 `-o` 覆盖） |
| `-emit-wasm` | 写出 WebAssembly 目标文件（默认 `output.wasm`，可用 `-o` 覆盖） |
| `--target <triple>` | 指定目标三元组（也支持 `--target=<triple>`），影响模块的 target triple / DataLayout 与目标文件输出；默认宿主目标 |
| `--freestanding` | 裸机模式：不注入 prelude、不生成包装 `main` / `__tap_init_args`，用户函数保持外部链接，入口由链接器指定 |
| `-fno-pic` | 关闭位置无关代码，使用静态重定位（内核用）；默认 PIC |
| `-mcmodel=<模型>` | 代码模型：`small` / `kernel` / `medium` / `large`（也可写 `-mcmodel <模型>`）；默认 `default` |
| `-mno-red-zone` | 关闭 System V 红区（函数加 `noredzone` 属性）；内核中断复用同一内核栈时必须关闭 |
| `-mgeneral-regs-only` | 禁止生成的代码使用 XMM/x87 等浮点/向量寄存器（x86_64 裸机内核配合 `-O2` 使用；关闭循环向量化并给函数打 `target-features` 负特性） |
| `--no-runtime-checks` | 关闭编译器插入的运行时检查（数组越界、空指针解引用、除零/取模溢出、移位越界、空函数指针）与 String 引用计数插桩（`retain`/`release`） |
| `-O0` / `-O1` / `-O2` / `-O3` / `-Os` | 优化级别：`-O0` 不优化（默认，仅做 DCE）；`-O1`~`-O3`、`-Os` 运行 LLVM 默认优化管线；`-O` 等价 `-O2` |
| `-g` | 生成 DWARF 调试信息（行号表），可被 `gdb` / `lldb` 按 `源文件:行号` 断点 |
| `-lex` | 仅词法分析：逐 token 输出（文件、行列、类型、词素） |
| `-parse` | 词法 + 语法分析：将 AST 打印到 stdout，不生成代码；有语法错误时照样打印（残缺的树），退出码 1 |
| `--dump-symbols` | 语法分析后导出声明 / 标识符出现 / 导入为 JSON（供 LSP）；参数为目录时递归扫描建跨文件索引 |
| `-run-lli` | 生成临时 IR 并用 `lli` 执行 |
| `-l<名字>` | 链接第三方库；可重复，顺序即命令行顺序（也认 `-l <名字>`） |
| `-L<目录>` | 追加库搜索路径；可重复（也认 `-L <目录>`） |
| `-Wl,<参数>` | 把参数透传给链接器，逗号分隔多个 |
| `-v`, `--verbose` | 把实际执行的链接 / lli / 运行命令回显到 stderr |
| `-- <程序参数>` | 其后的参数原样传给被 `run` 的程序；**只能与 `run` 同用** |

## 各模式的说明

- **默认**（无 `run` / `-emit-llvm-ir` / `-emit-obj` / `-emit-wasm` / `-run-lli`）：直接生成目标文件并
  链接为可执行文件（默认使用源文件的基础名称，可用 `-o` 指定）。
- **`run`**：执行与默认模式相同的本地编译流程，编译成功后运行可执行文件，返回程序的退出码。
  给了 `-o` 时产物**保留**（那是调用方明确要的文件）；只有没给 `-o` 的文件模式
  才走临时文件并在运行后清理。
- **`-static`**：生成本地可执行文件时启用静态链接；macOS 不支持完整静态链接系统库，因此会
  给出明确错误。
- **`check`**：跑完整流水线（词法 → 语法 → 模块加载 → 单态化 → 语义 → 借用 → 代码生成
  与 IR 校验），然后**停在那里**：不写 IR、不写目标文件、不链接、不运行。通过时静默返回 0，
  有诊断时返回 1。语法、借用、类型三类错误都会**一次报多条**（上限 10 条，报够就打
  `error: too many errors (10), stopping now`）。类型错误这一层不是全量：只有「报完还能
  收尾成合法 IR」的诊断点才改成累积（17 处），其余的仍然报一条就停。
  之所以要跑到代码生成，是因为**类型检查的实现就在 `codegen.c` 里**（`sema.c` 是只填类型
  的「影子模式」，不做诊断）。能省掉的是链接，而链接恰好占大头：一个中等规模示例
  （`examples/json_poc.tp`）完整编译约 139ms，`check` 约 46ms。
- **`--target <triple>`**：交叉编译。目前支持 `-emit-obj` / `-emit-llvm-ir` / `check` / `-lex` / `-parse`；
  与 `-emit-wasm`、`run`、`-run-lli` 以及默认的链接模式互斥（交叉链接 / 内核链接尚未支持）。
  三元组无法识别时报 `unknown target triple`。不传时行为与之前完全一致。
  例：`./build/tap --target x86_64-unknown-none -emit-obj -o hello.o examples/hello.tp`。
- **`--freestanding`**：裸机模式。不注入 `std/prelude.tp`（`print` / `panic` / `Result` / `Drop` 等不可用），
  不生成包装 `main` 与 `__tap_init_args`，不要求存在 `main`；用户函数保持外部链接，由链接器按入口符号取用。
  代码生成仍可能引用 `__tap_panic` / `__tap_exit` 等 Runtime 符号，裸机下由内核侧提供同名桩。
  目前只支持 `-emit-obj` / `-emit-llvm-ir` / `-emit-wasm` / `check` / `-lex` / `-parse`，
  与 `run`、`-run-lli` 及默认链接模式互斥。内核链接由构建脚本直接调用 `ld.lld`
  （`-nostdlib -static -T linker.ld -e _start ...`）完成，编译器不提供 `--kernel` 之类的聚合开关；
  需要的内核代码生成选项用 `-fno-pic` / `-mcmodel=kernel` / `-mno-red-zone` 单独拼接。
  入口函数不要命名为 `main`（`main` 在 tap 里有特殊包装语义，会被映射为 `__tap_user_main`）。
- **`-fno-pic`**：关闭 PIC，目标文件使用静态重定位（`LLVMRelocStatic`）。默认保持 PIC。
- **`-mcmodel=<模型>`**：传给 LLVM TargetMachine 的代码模型，支持 `small` / `kernel` / `medium` / `large`
  （`default` / `tiny` 也认）。典型内核组合：`--freestanding --target x86_64-unknown-none -fno-pic -mcmodel=kernel -mno-red-zone -emit-obj`。
- **`-mno-red-zone`**：关闭 x86_64 System V ABI 的 128 字节红区（给每个函数加 LLVM 枚举属性 `noredzone`）。
  内核在同一个内核栈上压中断帧，红区里的局部变量会被踩坏，所以内核必须带这个开关。默认仍启用红区。
- **`--no-runtime-checks`**：关闭编译器插入的运行时守卫（数组越界、空指针、除零/溢出、移位越界、
  空函数指针）以及 String 的 `__tap_string_retain` / `__tap_string_release` 引用计数插桩。
  裸机 / 内核构建可配合 `--freestanding` 使用，减少对 Runtime 符号的依赖；代价是越界/空指针
  等未定义行为不再被诊断拦截，String 分配的缓冲区也不会自动释放（会泄漏）。用户显式调用的
  `assert` 不受影响。
- **`-O0` / `-O1` / `-O2` / `-O3` / `-Os`**：优化级别，默认 `-O0`（仅跑 `globaldce,strip-dead-prototypes`，
  与旧行为一致）。`-O` 等价 `-O2`。非 0 级别在 `generate_code` 末尾、写出 IR / 目标文件之前，按模块的
  target triple 建目标机器并运行 LLVM 默认优化管线（`default<O1>` / `default<O2>` / `default<O3>` /
  `default<Os>`），随后再补跑 `globaldce,strip-dead-prototypes` 清掉未使用的内部函数与 extern 声明。
  管线不会 internalize 外部链接函数，因此 `--freestanding` 下用户函数仍作为链接器入口保留。
  优化对 `-emit-llvm-ir` / `-emit-obj` / 默认链接 / `run` 均生效；`-O` 与 `-emit-wasm` 暂不组合
  （wasm 在写出时才改目标 triple，会与优化用的目标机器不一致）。
- **`-mgeneral-regs-only`**：只在 x86_64 目标生效。禁止优化管线向量化，也只让代码生成使用通用寄存器
  （给每个生成的函数打 `target-features` = `-mmx,-sse,-sse2,...` 与 `min-legal-vector-width=0`，
  优化与写出目标文件的目标机器也带同样特性）。内核中断/系统调用入口不保存 SSE 状态，
  开着 `-O2` 时内核代码里的 XMM 值会被中断处理踩坏，所以 x86_64 内核必须同时带这个开关；
  代价是内核里不能使用浮点/向量运算（裸机内核本来也不用）。
- **`-g`**：生成 DWARF 调试信息。只做**行号表**——每个函数一个 `DISubprogram`、每条语句一个
  位置，所以 `gdb` 里 `break prog.tp:8`、`bt`、`info line` 都能给出 tap 源码行。
  **不描述局部变量和形参的类型**（代价大、收益小），因此 `info locals` 是 `No locals.`、
  也还不能在调试器里 `print` 变量。`-g` 只影响产物，不影响编译结果：不开时生成的 IR 与
  加 `-g` 之前**逐字节相同**。WASM 的调试信息是另一套格式（现在没做），所以 `-g` 与
  `-emit-wasm` 互斥。
- **`-lex`** 与 **`-parse`** 互斥于后续流水线：若同时传 `-lex`，只执行词法阶段。
- **`--dump-symbols`**：在**语法分析之后、模块合并 / prelude 注入 / 单态化之前**导出符号，
  所以输出里的名字和位置与源码一一对应，也不掺进 std 库的声明。有语法错误时仍导出
  残缺树的符号（和 `-parse` 一样），并标上 `"parseError": true`；**一个坏文件不会中断
  整份导出**，也不会让 JSON 断在半截（详见[符号导出](#符号导出--dump-symbols)）。退出码：
  0 表示全部干净，1 表示至少有一个文件没解析干净。参数是目录时递归扫描所有
  `.tp` / `.tap`，一次导出整个工作区的索引。JSON 结构见下节。
- **`-v`**：只影响输出，不改变编译结果。回显的命令带引号、可直接复制粘贴；因为输出走
  stderr，`tap run -v prog.tp > out.txt` 的 `out.txt` 里仍然只有程序自己的输出。
  `-v` 下**不删临时目录**（回显的链接命令里带着目标文件路径，删了就没法照着跑），
  目录路径会单独打一行。各平台的链接命令见[链接文档](linking.md)。

互斥规则由 `main.c` 在解析完参数后统一检查，冲突时直接报错而不是静默取其一：
`run` 不能与其他输出/执行模式组合，`check` 不能与任何「要写出东西」或「要执行」的选项
（`-o` / `-emit-llvm-ir` / `-emit-*` / `-run-lli` / `-lex` / `-parse` / `-static`）组合，
`--` 程序参数只能跟 `run` 一起用，`-static` 只能用于生成或运行本地可执行文件，
`-g` 不能与 `-emit-wasm` 同用（`-O` 同样不能与 `-emit-wasm` 同用），`run` / `check` / `build` 只能给一个；`--target` 不能与
`-emit-wasm` / `run` / `-run-lli` 及默认链接模式同用；`--freestanding` 不能与 `run` /
`-run-lli` 及默认链接模式同用。
`--dump-symbols` 也不能与其他模式（`-o` / `-emit-*` / `-run-lli` / `-lex` / `-parse` /
`-static` / `run` / `check` / `build`）组合。

## 符号导出（`--dump-symbols`）

面向编辑器工具链：把源码的声明、标识符出现位置、导入关系导出成 JSON 写到 stdout，
语言服务器据此建索引，实现跳转定义、悬停、大纲、查找引用。输出只写 stdout，诊断仍走
stderr，所以可以直接重定向到文件。

导出发生在**语法分析之后、模块合并 / prelude 注入 / 单态化之前**，因此名字和位置与源码
一一对应，也不掺进 std 库的声明。有语法错误时仍导出残缺树的符号（和 `-parse` 一样），
并标上 `"parseError": true`。

### 单文件模式

```bash
./build/tap --dump-symbols tests/run-pass/functions/fibonacci.tp > symbols.json
```

顶层字段：

| 字段 | 说明 |
|---|---|
| `version` | 格式版本，当前为 `2` |
| `lineBase` | 恒为 `1`：行号、列号都是从 1 开始（LSP 的 range 是 0-based，消费方需减 1） |
| `file` | 源文件路径 |
| `module` | 模块名；单文件模式为 `null` |
| `parseError` | 只在这个文件没解析干净时出现，恒为 `true`（见下） |
| `symbols` | 声明符号数组 |
| `occurrences` | 标识符出现位置数组 |
| `imports` | 导入关系数组 |

`symbols` 里每条的公共字段是 `name` / `kind` / `line` / `column`；`kind` 取值：
`function`、`extern_function`、`struct`、`field`、`enum`、`variant`、`const`、`trait`、
`method`、`impl`、`param`。此外：

- `detail` 是签名或类型文本（如 `fn main(x: i32): i32`），用于悬停；`variant` 没有。
- `container` 是所属声明的名字（形参指向函数、字段指向结构体、变体指向枚举、方法指向 trait），顶层声明没有。
- `isPub` / `isExtern` 为真时才出现。

`occurrences` 是**查找引用的数据源**，每条是 `name` / `role` / `line` / `column`，
可选 `container`（所在函数）、`decl` / `type`（只有声明处有）。`role` 取值：

| role | 含义 | 例子 |
|---|---|---|
| `def` | 局部定义 | `let x = ...` 的 `x`、函数形参 |
| `use` | 标识符引用 | `x`、`p.x`（见下方说明） |
| `call` | 函数调用 | `print(...)` 的 `print` |
| `field` | 字段访问 / 初始化 | `Point { x: 1 }` 的 `x` |
| `variant` | 枚举变体引用 | match 分支的模式 |
| `type` | 类型引用 | `let p: Point` 的 `Point` |

**注意**：导出早于 `normalize_qualified_names`，所以 `p.x` 这种带点访问在 AST 里还是单个
标识符节点，会记成 `use` 且 `name` 为 `"p.x"`。消费方做引用匹配时应按 `.` 拆开、用最后一段
参与查找；`field` 角色的裸字段名可直接精确匹配。

`def` 条目带两个额外字段（只在声明处出现）：`decl` 是声明形式（`let` / `const` / `param`），
`type` 是源码里写出来的类型文本，泛型带实参：

```json
{"name": "items", "role": "def", "decl": "param", "type": "Vec<i32>", "line": 10, "column": 45}
```

`type` 只反映**写出来的标注**，不做类型推断：`let n = 10` 这种没有标注的声明没有 `type`
字段（字面量本身是多态的，导出阶段给不出确定的类型），悬停时只显示 `let n`。

`imports` 里每条是 `module` / `member` / `alias`（可为 `null`）、`wildcard` / `line` / `column`。

### 有语法错误时

导出模式自带一层错误恢复点（`helpers.h` 的 `tap_recovery_*` / `tap_bail`）：lexer 的致命
错误（未闭合字符串、非法转义）和不可恢复的语法错误不再 `exit(1)`，而是跳回来，把这个
文件当成一次失败继续下一个。因此 **JSON 永远是完整的**，消费方不需要再拼半截字符串。

两种失败程度：

- parser 恢复成功的（大多数情况）：符号来自**残缺树**，`symbols` / `occurrences` 可能有
  缺失，带 `"parseError": true`；
- 连残缺树都没拿到的（比如错误就出在函数签名上）：`symbols` / `occurrences` / `imports`
  都是空数组，同样带 `"parseError": true`，`file` / `module` 仍然有值 —— 索引侧据此知道
  「这个文件存在，只是这次没解析出来」，而不是「文件没了」。

具体错误信息照旧打到 stderr（`error: ...` + `--> 文件:行:列` + 源码片段），stdout 只有 JSON。
`malloc` 失败的路径也走同一个恢复点：这个文件按上面的空壳形式导出，扫描继续；没有恢复点
的普通编译仍然是 `exit(1)`。

### 目录模式（跨文件索引）

```bash
./build/tap --dump-symbols /path/to/project > index.json
```

参数是目录时递归扫描其中所有 `.tp` / `.tap` 文件（按路径排序，结果稳定），输出一个
`files` 数组，每个元素就是上面单文件模式的完整对象（含 `file` / `module` / `symbols` /
`occurrences` / `imports`）。坏文件**不会中断扫描**：它带着 `parseError` 导出（可能为空壳），
后面的文件照常导出，最后再往 stderr 补一句 `note: N of M file(s) had syntax errors`。

`module` 字段由文件路径相对目录参数推导：去掉扩展名、路径分隔符换成点。例如目录为
`/proj`、`/proj/std/math.tp` 的模块名是 `std.math`。它和编译器的模块名规则
（`import std.math` ↔ `std/math.tp`，见[模块导入文档](module.md)）一致。

消费方建立跨文件解析的方法：

1. 以 `module` 为每个文件建索引；
2. 用各文件的 `imports` 把别名映射到模块名（`import std.math as m` → 别名 `m` → `std.math` →
   模块名为 `std.math` 的文件），单成员/通配导入同理解析到 `member`；
3. 对 `occurrences` 里的 `call` / `type` / `use`，先看裸名是否命中本文件符号，未命中就按别名
   解析到目标模块的 `symbols`；
4. 收集同名符号的全部出现位置即为查找引用的结果。

这是编译器侧的数据导出；协议层与索引缓存由语言服务器负责。

## 包模式（由 tapm 驱动）

编译器**不读任何清单文件**，只接受显式源文件。包模式的活全部在 `tapm`：
`tapm build` / `tapm run` / `tapm check` 读项目根的 `tap.toml` 拿 `entry` 和 `name`，
把 `[modules]` 和 `packages/<依赖>/src` 翻译成 `TAP_MODULE_PATH` 的别名条目，然后以文件模式
调用 `tap`（产物放在 `<包根>/build/<name>`，Windows 上加 `.exe`）。

直接对 `tap` 敲 `tap build`、或不带文件运行 `tap run` / `tap check` 会报错并提示改用
`tapm build` / `tapm run` / `tapm check`。包布局约定见 tapm 仓库的 `docs/design.md`。

## 源文件扩展名

源文件扩展名无强制要求，仓库内示例多为 `.tp`；模块解析同时接受 `.tp` 和 `.tap`
（同名时 `.tp` 优先）。

## 示例

```bash
./build/tap tests/run-pass/basics/hello.tp
./build/tap -static -o hello-static tests/run-pass/basics/hello.tp
./build/tap run tests/run-pass/basics/hello.tp
./build/tap run tests/run-pass/stdlib/env_args.tp -- alpha beta   # 程序参数用 -- 透传
./build/tap -o hello.bin tests/run-pass/basics/hello.tp
./build/tap -g -o hello-dbg tests/run-pass/basics/hello.tp     # 带行号表，可 gdb 断点
./build/tap -emit-llvm-ir -o out.ll tests/run-pass/functions/fibonacci.tp
./build/tap -emit-wasm -o out.wasm tests/run-pass/functions/fibonacci.tp
./build/tap -run-lli tests/run-pass/basics/print.tp
./build/tap -lex tests/run-pass/functions/fibonacci.tp
./build/tap -parse tests/run-pass/functions/fibonacci.tp
./build/tap --dump-symbols tests/run-pass/functions/fibonacci.tp    # 导出单文件符号 JSON
./build/tap --dump-symbols std > index.json                        # 递归导出工作区索引
```

交互式示例（贪吃蛇、俄罗斯方块、JSON 解析器）见 [`examples/README.md`](../examples/README.md)。
