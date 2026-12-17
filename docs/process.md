# std.process 跨平台方案（Windows 支持）

> 状态：**已实现**（M1–M5 全部落地，见 §10 的落地记录）。
> 目标读者：改 tap 的 runtime 或 `std.process` 的人。
>
> 注：本文原属 `tap-lang/process` 包（`docs/windows.md`）。该模块现已并入标准库：
> 代码在 `std/process.tp`（`import std.process`），用例在
> `tests/run-pass/stdlib/process_*.tp`。文中提到的 `std/process.tp` 即
> `std/process.tp`，`tests/run-pass/stdlib/process_*.tp` 对应上述用例；测试跑法也从 `tapm test`
> 换成了仓库自带的 `tests/run-tests.sh`（`scripts/mingw-build.bat test-native`）。

## 1. 目标与非目标

**目标**：`process` 在 Windows 原生（MinGW-w64 / UCRT64 / MSVC）上可用，行为和 POSIX 版一致。

- argv 直接 spawn，**不过 shell**（不拼接命令行字符串交给 `cmd /c`）
- stdout / stderr **分开**捕获，大输出不死锁
- 可设环境变量、工作目录
- 拿到退出码；`status_inherit` 继承父进程标准流，实时显示
- 对外 API 不变：`new` / `arg` / `args` / `env` / `current_dir` / `output` /
  `status_inherit` / `status`。调用方（如 tapm）零改动

**非目标**（本期不做）：

- stdin 重定向（现状也是继承）
- 超时 / kill（Windows 上要 `TerminateProcess` + Job Object，另开一期）
- 把 `std.fs`、`std.net` 一起改成宽字符 API（见 §8 开放问题 2）

## 2. 现状与阻塞

`process` 现在是纯 tap 实现，直接绑 POSIX 系统调用：

| 用到的符号 | 用途 | Windows |
|---|---|---|
| `fork` / `pipe` / `poll` / `waitpid` | 起子进程、接管道、等两路可读、回收 | ❌ 不存在（链接期就报错） |
| `setenv` | 子进程里覆盖环境变量 | ❌ UCRT 没有，要 `_putenv_s` |
| `read` / `close` / `dup2` / `execvp` / `chdir` | 读写管道、切目录 | ⚠️ MinGW 有 POSIX 别名（`_read` 等），MSVC 只有下划线版 |

实测（`tap build`，mingw + ucrt64）：

```
ld.lld: error: undefined symbol: poll / pipe / fork / waitpid
link failed with linker exit code: 1
```

PE 链接期不允许缺符号，所以**哪怕这些代码路径在 Windows 上永远走不到，也链接不过**。
"运行时判平台"这条路直接堵死 —— 必须在链接期选实现。

## 3. 方案选型

| 方案 | 做法 | 优点 | 缺点 | 结论 |
|---|---|---|---|---|
| A. Runtime 胶水层 | 进程逻辑写进 `libtap_runtime.a`，C 里 `#ifdef _WIN32` | 单一实现点；`String` ABI 不泄漏到 `.tp`；`.tp` 无平台分支；与 `std/fs`、`std/net` 同一套模式 | 进程语义进编译器 runtime；抬高 process 的最低 tap 版本；runtime 变胖 | **推荐** |
| B. tap 里直连 Win32 | `extern fn CreateProcessA(...)`，用 `[u8; 104]` 手工拼 `STARTUPINFO` | 不动 runtime，process 自包含 | 结构体偏移手写、易错；`String`→`LPCSTR` 转码要自己做；两份平台代码都在 `.tp` 里，且仍需要条件编译才能选实现 | 不推荐 |
| C. 条件编译 + 平台分包 | `process.posix` / `process.win32`，编译器按平台选模块 | 逻辑仍用 tap 写 | 要做一门语言特性（`cfg` / 包清单 `[target.*]`），工作量和风险远大于本题 | 后置 |
| D. 双套 extern + 空桩 | Windows 上给 `fork` 之类塞空实现 | 能链接 | 运行时炸；只是掩盖问题 | 排除 |

选 A 的理由不只是省事：`docs/extern.md` §4 已经把这条路写成结论 ——
"`std/fs`、`std/net` 全是这个模式，也是 process 包跨平台改造要走的路线：把
`fork`/`execvp` 的平台差异收进 `__tap_process_run`，`.tp` 侧只留简单签名"。

代价要认：**process 从此依赖新 runtime**。用旧 tap 编译新 process 会报
`undefined symbol: __tap_process_run`。缓解手段见 §8 开放问题 4。

## 4. 接口设计（runtime ABI）

设计约束（来自 `runtime/include/tap_runtime.h`）：

- `String` 只能**按指针**跨 ABI（Win64 的 16 字节结构体走 byval/sret，和 LLVM 裸聚合对不上）
- 所以 `String` 入参写成 `const String *`，出参用**返回值**（编译器自动加 out 槽）
- 不能返回多个值；结构体按值也不安全 → 用**不透明结果句柄**

### 4.1 五个函数

```c
// 跑完一个进程并等它结束。成功返回结果句柄；无法建立进程时返回 NULL。
//
// arguments : 已展开的参数表，**不含 argv[0]**，元素之间用 '\0' 分隔
//             例： "-c\0echo hi\0" → argv = [program, "-c", "echo hi"]
// env       : "KEY=VALUE" 列表，同样 '\0' 分隔；空串表示不覆盖任何变量
// working_dir: 空串表示继承当前目录
// mode      : 0 = 捕获 stdout/stderr，1 = 继承父进程标准流
void *__tap_process_run(const String *program, const String *arguments,
                        const String *env, const String *working_dir,
                        int32_t mode);

int32_t __tap_process_status(void *result);            // 退出码
void    __tap_process_stdout(String *out, void *result); // 拷贝出 String
void    __tap_process_stderr(String *out, void *result);
int32_t __tap_process_free(void *result);              // 释放整份结果
```

tap 侧声明（`String` 返回值自动变成 `String *out` 首参）：

```tap
extern fn __tap_process_run(program: String, arguments: String, env: String,
                            working_dir: String, mode: i32): *i8;
extern fn __tap_process_status(result: *i8): i32;
extern fn __tap_process_stdout(result: *i8): String;
extern fn __tap_process_stderr(result: *i8): String;
extern fn __tap_process_free(result: *i8): i32;
```

**为什么用 `\0` 分隔的扁平表**：C 侧没法接一个 `Vec<String>`（没有"String 数组"的 ABI）。
扁平表可以：
- 在 tap 侧用 `StringBuilder` + `append_byte(0)` 直接拼出来，不需要 malloc 指针数组
- C 侧按 `String.length` 走字节（`String` 允许内嵌 NUL，头文件明写"必须用 length，不能用 strlen"）
- POSIX 侧复制成连续缓冲区后把 NUL 换成 `\0` 就是现成的 `char **argv`

### 4.2 语义对齐（两平台必须一致）

| 情况 | 取值 | 说明 |
|---|---|---|
| 正常退出 | `0..255` | 和 POSIX `WEXITSTATUS` 一致 |
| 程序不存在 | `127` | POSIX 是子进程 `execvp` 失败后 `_exit(127)`；**Windows 侧也要返回 127**（CreateProcess 报 `ERROR_FILE_NOT_FOUND` 时不要返回 NULL），否则 `04-missing-and-status.tp` 两端表现不同 |
| 被信号 / 异常终止 | `-1` | POSIX 信号；Windows 把 `>= 0xC0000000` 的 NTSTATUS 归一化成 -1 |
| 无法建立进程 | 返回 NULL | 只覆盖真正的基础设施失败（管道/内存），tap 侧转成 `Result.Err` |

现状里 `decode_status` 那段（`(status & 127) == 0 ? (status >> 8) & 255 : -1`）下沉到 C，
`.tp` 里 `status` 字段从此就是"退出码"本身。

## 5. 两个平台的实现要点

### 5.1 公共骨架

```
run(program, args, env, cwd, mode)
  ├─ 解析 args/env（按 length 走字节，不 strchr）
  ├─ 平台 spawn → 句柄（pid + 管道读端 / 进程 HANDLE）
  ├─ mode == 0：双路读循环，直到两路 EOF 且子进程已退出
  ├─ wait → status
  └─ 打包成 result（status + stdout 缓冲 + stderr 缓冲）
```

读循环必须**同时**推进两路，顺序读会死锁（子进程写 stderr 超过管道缓冲后阻塞）。
现有 POSIX 实现用 `poll` 解决，Windows 用 `PeekNamedPipe` 轮询，语义对齐：

```
// POSIX
while (open_out || open_err) {
    poll(fds, 2, 1000);
    if (revents & POLLIN) read(...)   // read 返回 0 → 该路 EOF
}

// Windows
for (;;) {
    PeekNamedPipe(out_r, NULL, 0, NULL, &avail, NULL);   // avail > 0 才读
    if (avail) ReadFile(out_r, buf, min(avail, size), &n, NULL);
    else if (WaitForSingleObject(proc, 0) == WAIT_OBJECT_0 && !has_data) break;
    else Sleep(1);
}
```

### 5.2 POSIX

- `pipe2(O_CLOEXEC)`（没有就 `pipe` + `fcntl`）
- `fork` → 子进程：`dup2` 两路到 1/2，`chdir(cwd)`，逐条 `setenv`（保留父进程其余变量，
  和现在的语义一致），`execvp` 失败 `_exit(127)`
- 父进程：`poll` + `read` 循环，`waitpid` 收尸
- 所有 C 字符串在 `fork` **之前**建好（README 里那条实测教训仍然成立）

### 5.3 Windows

| 环节 | API |
|---|---|
| 建管道 | `CreatePipe`（`SECURITY_ATTRIBUTES.bInheritHandle = TRUE`）+ `SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0)` |
| 命令行 | 自己拼：每个参数按 MSVCRT 规则加引号（反斜杠在引号前要加倍）。`src/run.c` 里已有 `quote_windows_argument`，但它是编译器的 `static` 函数、链接不到 runtime —— 照抄一份到 runtime 里（十几行） |
| 启动 | `CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, 0, env_block, cwd, &si, &pi)` |
| 环境块 | `GetEnvironmentStringsW` 取出父进程环境 → 按 `KEY=` 覆盖 → `K=V\0...\0\0` |
| 标准流 | `si.dwFlags = STARTF_USESTDHANDLES`；inherit 模式下三个句柄都取 `GetStdHandle` |
| 读 | `PeekNamedPipe` + `ReadFile`（见上） |
| 等待 | `WaitForSingleObject(pi.hProcess, INFINITE)` + `GetExitCodeProcess` |
| 收尾 | `CloseHandle` × 6（两管道两端 + 进程 + 线程） |

细节：

- **用 W 版 API + UTF-8↔UTF-16 转码**，不用 A 版。tap 的 `String` 是 UTF-8；A 版按系统
  代码页（中文 Windows 是 GBK）解释，`tapm install` 在中文路径下会直接把路径传给 git 传错。
  runtime 目前没有转码 helper，需要新增一对（约 30 行）：
  ```c
  wchar_t *__tap_utf8_to_wide(const String *value);   // 内部用
  // 以后 std.fs 迁到 Wide API 时可以直接复用
  ```
- `lpApplicationName = NULL` + 命令行首段是程序名 → CreateProcess 会按 `PATH` 搜索，
  等价于 `execvp`。程序名含空格时也要加引号。
- 不加 `CREATE_NO_WINDOW`：子进程要和父进程共用一个控制台，`status_inherit` 才能实时出进度。
- Ctrl-C：同一控制台的子进程会一起收到，和 POSIX 的进程组语义接近，默认不动。

## 6. `process` 包的改造

`src/command.tp` 从"自己搭进程"变成"拼参数 + 调胶水"，**对外 API 一个字不改**。

改前（约 300 行，POSIX 绑定）：`to_c_string` / `malloc` 转 `**u8` / `pipe` / `fork` /
`dup2` / `poll` / `read` / `waitpid` / `decode_status` / `Capture` 结构体。

改后（约 150 行）：

```tap
pub fn output(command: Command): Result<Output, String> {
    let args: String = join_arguments(command.args);     // '\0' 分隔
    let env: String = join_env(command.env_keys, command.env_values);
    let result: *i8 = __tap_process_run(command.program, args, env,
                                        command.working_dir, MODE_CAPTURE);
    if (result == null) {
        return Result<Output, String>.Err(
            "cannot start '" + command.program + "'");
    }
    let status: i32 = __tap_process_status(result);
    let out_text: String = __tap_process_stdout(result);
    let err_text: String = __tap_process_stderr(result);
    __tap_process_free(result);
    return Result<Output, String>.Ok(Output {
        status: status, stdout: out_text, stderr: err_text,
    });
}
```

`status_inherit` 只是 `mode = MODE_INHERIT` 的同一个调用。

顺带解决 README 里"仅 POSIX"和"不支持 stdin"两段说明（后者保留）。

## 7. 测试

现有 7 个用例全部基于 `sh -c`，Windows 上要能跑：

| 用例 | 处理 |
|---|---|
| `01-output` / `02-stderr-and-exit` / `06-large-output` | 把 `sh -c` 换成本地 shell 适配：Windows 用 `cmd /c`，POSIX 用 `sh -c`。断言内容改成两边都成立的（`echo`、`>&2` 在 cmd 里写法不同 → 用 `cmd /c "echo out & echo err 1>&2 & exit 3"`） |
| `03-env-and-current-dir` | 读环境变量那一步改成跨平台（POSIX 用 `sh -c 'echo $A'`，Windows 用 `cmd /c echo %A%`） |
| `04-missing-and-status` | 直接可用（`tap-process-command-that-does-not-exist` 两端都应得 127）——**这是 §4.2 语义对齐的验收点** |
| `05-signal` | Windows 没有信号 → 平台判断后打印 `SKIP` 并 `return 0` |
| `07-status-inherit` | 只校验退出码，可跨平台 |

新增 Windows 侧用例（同样用平台判断跳过对方平台）：

- `08-large-both-streams`：stdout 和 stderr 各写 200 KB，交替写；验证不死锁、内容完整
- `09-cmdline-quoting`：参数里带空格、双引号、结尾反斜杠（`a b`、`x"y`、`C:\temp\`），
  子进程原样回显；验证 §5.3 的引号算法

测试跑法：`tapm test`（`TAP=/path/to/tap`）。**process 仓库目前没有 CI**，建议补一个
最小 workflow：ubuntu-24.04 + windows-2022，两步 —— 装 tap、`tapm test`。

## 8. 里程碑

| 阶段 | 内容 | 产出 | 风险 |
|---|---|---|---|
| M1 | runtime 加 `runtime/src/process.c`（POSIX + Windows 两套），构建接线（`Makefile` 的 `RUNTIME_OBJECT` 多一个 `process.o` 并进 `ar`；`CMakeLists.txt` 两处 `add_library` 加源文件），`tap_runtime.h` 补 `TAP_RUNTIME_API` 声明（共享库导出，否则 lli 模式解析不到） | runtime 能编，符号可链接 | 低 |
| M2 | `std/process.tp` 改写成薄封装，删除 POSIX 绑定 | `process` 在新 runtime 上编译通过 | 中（`\0` 扁平表编码要一次对） |
| M3 | 7 个现有用例跨平台化 + 2 个新用例；process 加 CI | 三平台 CI 绿 | 中 |
| M4 | tapm 去 POSIX 化：`sys.system("rm -rf … && mkdir -p …")` 换成 fs API（`remove_entry` 只删空目录，需要在 tapm 里写递归删除）、`TAP_MODULE_PATH` 分隔符按平台选 `;` / `:`（编译器 `_WIN32` 下就是 `;`，`test.tp` 现在硬编码 `:`，Windows 上会把整条路径当成一个根） | Windows 上 `tapm new / list / install / test` 全通 | 中 |
| M5 | 文档：process README 去掉"仅 POSIX"、`tap/docs/runtime.md` 补这组 ABI、`docs/extern.md` §4 标注"已落地" | — | 低 |

M1/M2 落地后 `tap build` 在 Windows 上就能过链接，桩库（`tap/tmp/posixstub`）随之作废。

> 也可以不新增文件、直接把这段并进 `runtime/src/runtime.c`（约 +250 行），省掉构建接线。
> 但 `process.c` 的平台代码密度很高（两套 spawn + 两套读循环），独立文件更好读；
> 两者对安装产物没有区别（`libtap_runtime.a` + 头文件）。

## 9. 风险与开放问题

1. **退出码归一化**：Windows 的 NTSTATUS（如 `0xC000013A` = Ctrl-C 终止）要映射成 -1，
   否则 `status` 变成负数且含义模糊。§4.2 已规定，实现时要有对应用例。
2. **编码**：本方案让 process 走 W 版 API + UTF-8→UTF-16，但 `std.fs` 仍然是 A 版
   （`fopen` / `RemoveDirectoryA`）。于是同一份 tapm 里，"调 git" 的路径正确，
   "自己建目录"的路径在中文目录下仍然可能出错。要不要顺手把 `std.fs` 也迁到 Wide？
   ——建议单独一期，因为要动 11 个 `__tap_*` 函数和 runtime 的文件句柄表。
3. **runtime 版本耦合**：新 process 需要新 tap。旧 tap 编译新 process 会报
   `undefined symbol: __tap_process_run`（链接错误里已经有 `note: requested libraries`
   那段提示，但这里是 runtime 符号，提示不到位）。可选做法：
   - process README 写最低 tap 版本（最简单，建议先这样）
   - `package.toml` 加 `tap = ">=0.2"` 约束，由 tapm 在 install 时校验（要给 tapm 加功能）
4. **`status_inherit` 的实时性**：Windows 上子进程直接继承父控制台句柄，输出是实时的；
   但如果调用方的 stdout 被重定向到管道，子进程也会跟着重定向 —— 和 POSIX 一致，无需处理。
5. **命令行长度上限**：Windows 是 32767 字符（POSIX 是 `ARG_MAX`，通常 2 MB）。
   超长参数（如超长 git URL 列表）在 Windows 上会失败，CreateProcess 返回
   `ERROR_FILENAME_EXCED_RANGE`。归到"启动失败 → NULL → Result.Err"，不额外建机制。

## 10. 落地记录

原计划照做了，但实现时踩到几件方案里没写到的事，记下来免得下次重踩。

### 10.1 三处 Win32 的坑

| 现象 | 原因 | 处理 |
|---|---|---|
| `CreateProcessW` 直接失败（`ERROR_INVALID_PARAMETER`） | 传了宽字符环境块却没带 `CREATE_UNICODE_ENVIRONMENT`，Win32 按 ANSI 解释它 | 有环境块时才加这个标志 |
| `git -C packages/foo` 报 "not a git repository" | `lpCurrentDirectory` **只接受绝对路径**，POSIX 的 `chdir` 接受相对路径 | 用 `GetFullPathNameW` 先解析成绝对路径 |
| 删不掉 clone（「拒绝访问」） | Git for Windows 把 `.git/objects` 里的松散对象设成只读 | 新增 `__tap_make_writable`，递归删除前先清属性 |

### 10.2 参数表的编码（§4.1 的边界补全）

`\0` 分隔表要能表达**空参数**，而 `"a\0"` 到 `"a\0\0"` 的歧义必须定死：

- tap 侧每追加一个元素就补一个 `\0`（`join_arguments`）
- C 侧解析时**丢掉末尾那一段空串**

于是 `"a\0"` → `["a"]`，`"a\0\0"` → `["a", ""]`，`""` → `[]`。

### 10.3 顺带迁了 `std.fs`（原 §9 开放问题 2）

`std.fs` 现在整条链走 W 版 API：`_wfopen` / `_wremove` / `_wmkdir` /
`GetFileAttributesW` / `CreateSymbolicLinkW` / `FindFirstFileW`。转码 helper
（`tap_wide_from_utf8` / `tap_string_from_wide`）放在 `runtime.c`，`process.c` 也用同一份
（`runtime/src/runtime_internal.h`，内部头文件，不安装）。

`tap/tests/run-pass/stdlib/fs_unicode.tp` 用中文目录名 + 中文文件名做了回归。

### 10.4 测试的实际做法

- 7 个用例**没有**改成 Windows 批处理那一套：它们仍然用 `sh -c`，因为 Windows 上的
  CI / 开发环境（MSYS2、Cygwin）本来就有 `sh`，而用例要验证的是「tap 起进程 + 收管道」，
  用什么 shell 造输出无关紧要。好处是三个平台跑的是同一份断言。
- `03-env-and-current-dir` 的 `/tmp` 换成了用例自己建的相对目录 —— Windows 上 `/tmp`
  不是有效路径。
- `05-signal` 按平台分叉：POSIX 断言 `-1`；Windows 只断言「不是 0」，因为 MSYS 的 sh 收到
  SIGTERM 后是自己 `exit(15 << 8)`，拿不到 POSIX 那种「被信号终止」的状态。
- 跑测试用 `tapm test`，仓库里**不放**自己的 runner：用例的发现 / 隔离 / 统计
  都是包管理器的事，每个包各写一份 `run-tests.sh` 只会漂移。仓库里只有一个
  `tapm-test.bat`，职责是「把开发用的 `tapm.exe` / `tap.exe` 塞进 `TAPM` / `TAP`，
  然后调 `tapm test`」—— 纯 Windows 启动器，不含任何测试逻辑。

### 10.5 tapm 侧（§8 的 M4）

- `sys.system("rm -rf … && mkdir -p …")` 换成 `fs` 调用 + 自己写的 `remove_tree`
  （递归 + 先 `make_writable`）。
- `TAP_MODULE_PATH` 的分隔符按平台选（POSIX `:` / Windows `;`）。
- 临时目录在 Windows 上取 `TEMP`，不再是写死的 `/tmp`。
- path 依赖建不了符号链接时（普通 Windows 用户）**退回复制目录树**；复制时源的基准要跟
  软链接一致（相对 `packages/`），否则会复制到包外面。
- 产物名：`tap build` 现在在 Windows 上产出 `build/<包名>.exe`（`resolve_package_target`
  里补后缀），`tapm` 的 Makefile 和默认 `TAPM` 路径都跟着改了。
