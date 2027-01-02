# Runtime

tap Runtime 使用稳定的 C ABI 提供需要操作系统的能力。编译器支持无函数体的外部声明：

```text
extern fn __tap_sleep_ms(milliseconds: i32): i32;
```

普通程序不应直接使用 `__tap_` 前缀符号。[`std/io.tp`](../std/io.tp)、
[`std/prelude.tp`](../std/prelude.tp)、[`std/thread.tp`](../std/thread.tp) 和
[`std/env.tp`](../std/env.tp) 将它们封装为以下公共函数：

| 函数 | 行为 |
|---|---|
| `read_key(): i32` | 非阻塞读取一个真实键值；无按键或 stdin 不是终端时返回 `-1`；现由 `std.io` 提供，需显式导入 |
| `sleep_ms(milliseconds: i32): i32` | 休眠指定毫秒；成功返回 `0`，负数或系统错误返回 `-1`；现由 `std.thread` 提供，需显式导入 |
| `clear_screen(): i32` | 清空终端并将光标移到左上角；成功返回 `0`；现由 `std.io` 提供，需显式导入 |
| `random(maximum: i32): i32` | `maximum > 0` 时返回 `[0, maximum)`，否则返回 `0`；现由 `std.random` 提供，需显式导入 |
| `secure_bytes(count: uint): Bytes` | 用操作系统密码学随机源填 `count` 个字节；取不到随机源时 assert 终止；现由 `std.random` 提供，需显式导入 |
| `secure_hex(count: uint): String` | `count` 字节安全随机数据的十六进制串；现由 `std.random` 提供，需显式导入 |
| `secure_u64(): u64` | 安全随机的 64 位无符号整数；现由 `std.random` 提供，需显式导入 |
| `now(): i64` / `now_millis(): i64` | 当前 Unix 时间戳（UTC，秒 / 毫秒）；现由 `std.time` 提供，需显式导入 |
| `monotonic_millis(): i64` | 单调时钟毫秒数，只保证不回退；现由 `std.time` 提供，需显式导入 |
| `argc(): i32` | 返回命令行参数数量，包含程序路径自身 |
| `arg(index: i32): String` | 返回指定命令行参数；越界时返回空字符串 |
| `args(): Vec<String>` | 返回全部命令行参数；`Vec` 来自 `std.vec` |
| `var(name: String): String` | 返回指定环境变量的值；不存在时返回空字符串 |
| `varc(): i32` | 返回当前进程环境变量数量 |
| `vars(): Vec<String>` | 返回全部环境变量条目，格式为 `NAME=VALUE` |

说明：POSIX 终端方向键会在一次 read_key 调用中消费 ANSI 序列，并返回末尾方向字节 `65/66/67/68`；Windows 扩展方向键返回第二个 scan code，通常是 `72/80/77/75`。

## 构建与加载

- 静态 Runtime 用于链接原生可执行文件。
- 共享 Runtime 由 `-run-lli` 通过 `lli --load` 加载。
- 开发构建会在编译器同目录生成两种库。
- 安装后编译器会在相邻的 `../lib` 目录查找 Runtime。
- 可以用 `TAP_RUNTIME_PATH` 指定同时包含静态库和共享库的目录。

Runtime 的公开 ABI 声明位于 [`runtime/include/tap_runtime.h`](../runtime/include/tap_runtime.h)，
跨平台实现位于 [`runtime/src/runtime.c`](../runtime/src/runtime.c)。

## 底层字符串 ABI

`String` 在 C ABI 中对应 `struct String { const char *data; uint64_t length; }`。缓冲区目前仍保留
尾部 NUL 以兼容系统 API，但 Runtime 的字符串操作以 `length` 为准。
`c_string` 则直接对应 `const char *`。`String` 传入 `c_string` 参数时隐式提取 `data`；
`c_string` 转回 `String` 必须显式使用 `as String`，由 `__tap_string_from_c` 扫描长度。

### String 跨 C ABI 一律按指针传

`String` 是 16 字节结构体。**Win64 的 C ABI 把这种大小的结构体参数按引用传（`byval`）、
返回值走 `sret` 隐藏指针**；而 LLVM 对 IR 里裸的 `{ ptr, i64 }` 聚合是按寄存器传的
（参数 `RCX:RDX`、返回 `RAX:RDX`）。C ABI 的 lowering 由前端负责，后端不会替裸聚合补
`byval`/`sret`。SysV（Linux x86-64）和 AAPCS64（macOS ARM64）上两者恰好一致，Win64 上
则对不上——返回的 `length` 是垃圾、参数被按值读，表现为乱码或段错误。

因此 Runtime 的 C ABI **一律按指针传 String**：

- 入参：`const String *value`
- 返回：`void f(String *out, ...)`，`out` 是第一个参数，**无条件写入**（失败写空串）

指针在所有目标 ABI 上都是同一个整数寄存器/槽位，所以这份 ABI 是可移植的。编译器只在
**extern 边界**做这个 lowering；tap 内部函数仍按值传结构体（两端都是 tap 生成的，LLVM
对裸聚合的处理自洽），`std/*.tp` 里的 `extern fn` 写法保持原样。

下面表格写的是 **tap 语言层面的签名**，对应的 C 声明按上面的规则转换，例如：

```c
// tap: extern fn __tap_string_concat(left: String, right: String): String;
void __tap_string_concat(String *out, const String *left, const String *right);
```

内建字符串方法、比较运算符和 `+` 拼接由编译器生成对以下 Runtime ABI 的调用：

| C ABI（tap 侧签名） | 行为 |
|---|---|
| `__tap_string_byte_at(value, index): u8` | 读取 UTF-8 原始字节；越界时终止程序 |
| `__tap_string_slice(value, start, end): String` | 复制 `[start, end)` 字节区间；无效边界时终止程序 |
| `__tap_string_compare(left, right): i32` | 按 UTF-8 无符号字节序返回 `-1`、`0` 或 `1` |
| `__tap_string_concat(left, right): String` | 按字节拼接两个字符串；结果是新分配，带 +1 引用 |
| `__tap_string_copy_bytes(value, destination, length): i32` | 把字符串字节批量复制到已有缓冲区 |
| `__tap_bytes_to_string(data, length): String` | 按给定长度复制字节并补尾部 NUL；允许内部 NUL |
| `__tap_string_char_count(value): u64` | 统计 UTF-8 码点数；非法字节各算一个字符 |
| `__tap_string_is_valid_utf8(value): i32` | 严格校验 UTF-8，拒绝过长编码、代理区和越界码点 |
| `__tap_string_char_at(value, index): u32` | 按码点下标取字符；非法字节返回 `U+FFFD`，越界时终止程序 |
| `__tap_string_char_slice(out, value, start, end): void` | 按码点下标复制区间；越界时终止程序 |
| `__tap_string_contains/starts_with/ends_with(value, needle): i32` | 按字节判断子串关系 |
| `__tap_string_find/rfind(value, needle): i64` | 子串首次 / 末次出现的字节偏移，找不到返回 `-1` |
| `__tap_string_find_from(value, needle, offset): i64` | 从 `offset` 开始向后查找的绝对字节偏移；负偏移或越界返回 `-1` |
| `__tap_string_trim(out, value, mode): void` | 去掉 ASCII 空白：`0` 两侧、`1` 开头、`2` 结尾 |
| `__tap_string_replace(out, value, from, to): void` | 把所有 `from` 替换为 `to`；`from` 为空串时返回副本 |
| `__tap_string_repeat(out, value, count): void` | 重复 `count` 次；`count <= 0` 时返回空串 |
| `__tap_string_reverse(out, value): void` | 按码点反转，不拆散多字节序列 |
| `__tap_string_to_upper_ascii / to_lower_ascii(out, value): void` | ASCII 大小写转换，其他字节原样保留 |
| `__tap_string_retain(value): void` | 增加一次引用；静态串与空值直接跳过 |
| `__tap_string_release(value): void` | 减少一次引用，归零时 free |
| `__tap_string_live_count(): u64` | 当前存活的缓冲区数量，仅供诊断和测试 |

`slice`、`bytes_to_string` 以及所有返回 `String` 的字符串入口，结果都带 +1 引用，由编译器
插桩的 retain / release 接管（见下一节）。
普通程序不应直接调用这些符号。

## String 的所有权与引用计数

`String` 是值类型，赋值和传参都是 16 字节浅拷贝。Runtime 给每个缓冲区在字节内容前加了
16 字节的头：

```c
typedef struct {
    uint32_t magic;      // 0x74735452 "tStR"
    uint32_t refcount;   // 0xFFFFFFFF 表示静态串，永不释放
    uint64_t capacity;   // 预留：将来做 append / 缓冲区复用
    char value[];        // String.data 指的是这里
} TapStringHeader;
```

两条不变式：

1. **Runtime 分配返回 +1**，调用方（编译器生成的 IR）负责把它交给某个存储位置或释放。
2. **任意 `String.data` 往前 16 字节都是合法可读的头**：字符串字面量由 Codegen 生成同布局
   的只读全局（`{ i32, i32, i64, [n+1 x i8] }`），`refcount` 为 `0xFFFFFFFF`。因此 release
   不需要知道值是自己拥有的还是借来的，只看头；静态串和零值 `String` 都是 no-op。

Codegen 侧的插桩规则：

- 值被拷进存储位置（局部变量、形参、数组元素、结构体字段、枚举载荷）时 retain；存储位置
  销毁（作用域结束、return、循环迭代结束）时 release。聚合类型（数组、结构体、展平后的
  载荷枚举）递归到每个 `String` 字段，未激活变体的载荷为零值，release 天然跳过。
- 语句内产生的临时值（Runtime 调用与 tap 函数返回的 String / 含 String 的聚合）记在待处理
  清单里：被存储位置接管就转移所有权，没人接管则在语句末释放。
- `?` 和 `match` 自己接管内层值的所有权：它们的多个分支都在不同基本块里收尾，交给语句末
  的统一 flush 只会落在其中一条路径上。

## 数值格式化 ABI

`std.parse` 的 `format_f64` 下沉到 C 库的十进制转换：

| C ABI | 行为 |
|---|---|
| `__tap_format_f64(value: f64): String` | 渲染成最短的、能往返的十进制字符串；带 +1 引用 |

精确的十进制展开需要大整数算法，纯 tap 实现会引入难以察觉的精度偏差，因此这里选择调用
C 库：先用 `%.15g`，再逐步提高精度直到结果能往返，这样 `0.1` 输出 `0.1` 而不是
`0.10000000000000001`。非有限值输出 `inf` / `-inf` / `nan`。

NaN 的符号位被丢弃，正负一律输出 `nan`：各平台默认 NaN 的符号并不一致（x86-64 给 `-nan`，
ARM64 给 `nan`），而 C 的 `printf` 会原样暴露这个差异。归一化之后同一个程序在不同平台的
输出才相同。`inf` 的符号是有意义的，予以保留。

这是 `std.parse` 里唯一不纯 tap 的函数；其余解析和整数格式化都由 tap 自己实现。
返回值与其他 Runtime 字符串一样带着 +1 引用，由编译期插桩的 release 接管。

## 数学 ABI

| C ABI | 行为 |
|---|---|
| `__tap_pow_f64(base, exponent): f64` | 浮点幂，底层是 C 库的 `pow` |

指数是小数或负数时没法用快速幂算，必须走 libm。**这是 Runtime 里唯一需要 `-lm` 的符号**：
macOS 的 `ld -lSystem` 里含 libm，不用额外标志；Linux 的链接命令显式带了 `-lm`
（放在目标文件之后），因为 glibc 2.34 之前 libm 是独立的。Cygwin 直连 `ld.lld` 时给的是
`/usr/lib/libm.a` 完整路径（COFF 模式不认 `-lfoo`），回退到 cc 驱动时是 `-lm`。
Windows 的 msvcrt/UCRT 自带
`pow`，MSVC（clang-cl）和 MinGW（`ld.lld` 或回退的 gcc）都不需要 `-lm`；MinGW 额外要
`-lws2_32` 提供 winsock 符号，MSVC 则是 `ws2_32.lib`。

## 编译器辅助符号（替掉 libgcc）

MinGW 下链接不再经过 gcc 驱动，也就没有 libgcc 了。LLVM 后端和 CRT 会无条件引用下面几个
符号，所以 Runtime 自己提供一份。守卫是
`(defined(_WIN32) && !defined(_MSC_VER)) || defined(__CYGWIN__)` —— 注意 Cygwin 的编译器
**不定义 `_WIN32`**（只定义 `__CYGWIN__`），所以它得在守卫里单独列出来，否则这份实现
在 Cygwin 上根本不编译，i128 除法会崩。

| C ABI | 行为 |
|---|---|
| `__main(): void` | 空实现。MinGW 的 `crt2.o` 无条件引用它，GCC 那边它本来就是空的 |
| `___chkstk_ms(): void` | 栈帧超过 4KB 时 LLVM 插入的栈探测，x86_64 内联汇编按 Win64 ABI 逐页 touch |
| `__divti3` / `__udivti3` / `__modti3` / `__umodti3` | i128 除法/取模的 libcall，约定按 Win64 的「byval 指针 + XMM0 返回」 |

`-lgcc_eh` 不需要：tap 生成的代码没有 C++ 异常表。

## 标准流输出 ABI

| C ABI | 行为 |
|---|---|
| `__tap_printf(format, ...): i32` | 格式化输出到标准输出（内部是 `vfprintf(stdout, ...)`）；返回写出的字符数。收调用方的 C 格式串 |
| `__tap_print(template, ...): i32` | 同上是标准输出；收的是编译器改写过的模板（`{}` 已换成 `%s`），供 Prelude 的 `print` 使用 |
| `__tap_sprintf(out, format, ...): void` | 把格式化结果写进 `*out`（String 经 sret 传出），语义同 `__tap_printf`，不输出。收调用方的 C 格式串 |
| `__tap_format(out, template, ...): void` | 同上但不输出；收的是编译器改写过的 `{}` 模板，供 `std.io` 的 `format` 使用 |
| `__tap_eprintf(format, ...): i32` | 格式化输出到标准错误（内部是 `vfprintf(stderr, ...)`）；返回写出的字符数 |

`__tap_printf` 由 `std.io` 的 `printf` 使用，`__tap_print` 由 Prelude 的 `print` 使用，
`__tap_sprintf` / `__tap_format` 由 `std.io` 的 `sprintf` / `format` 封装，`__tap_eprintf`
由 `std.io` 的 `eprintf` 封装。同名对的实现暂时共用一份内部函数（`tap_format_into`），但入口
分开：`*_print` / `*_format` 拿到的模板在编译期就被改写干净，`*_printf` / `*_sprintf` 收到的是
调用方原样写的格式串。将来两条路要分叉（比如 `{}` 加上短的格式说明符）时不用互相牵制。

**流固定在 Runtime 侧是有原因的**：`stdout` / `stderr` 是 libc 的 `FILE *`
全局量，tap 里拿不到；而 tap 的变参转发要求「一句纯转发、实参正好是具名形参」，中间插不进一个
取流句柄的调用。把流放在 Runtime 里，tap 侧就只剩一句干净的转发。

`__tap_printf` / `__tap_print` 的 extern 声明都放在 Prelude —— `print` 是自动注入的，必须总能
转发到对应的入口；`std.io` 的 `printf` 直接引用 `__tap_printf` 那份声明而不重复声明（全局函数名
唯一，同一个 extern 符号只能有一处声明）。

`stderr` 按 C 标准默认不带全缓冲，所以这里不需要额外的 flush。

## 目录 ABI

| C ABI | 行为 |
|---|---|
| `__tap_dir_open(path): *void` | 打开目录，**读入全部条目名并排序**；失败返回 NULL |
| `__tap_dir_next(handle): String` | 取下一条目名；已到末尾返回空串 |
| `__tap_dir_is_open(handle): i32` | 句柄是否有效 |
| `__tap_dir_close(handle): i32` | 关闭句柄 |
| `__tap_path_is_directory(path): i32` | 路径是不是目录 |
| `__tap_path_is_symlink(path): i32` | 路径是不是符号链接（Windows 上含目录联接），不跟随链接；不存在返回 `0` |

**打开时就排序**：`readdir` 的顺序是未定义的，排序后调用方拿到的结果才稳定——
包管理这类工具要靠它做可复现的输出。

**`__tap_dir_close` 不释放条目名本身**：它们已经通过 `__tap_dir_next` 交给了 tap 侧
（可能被存进 `Vec`），释放会让调用方拿到悬空指针。这些名字随后按引用计数规则释放 ——
`Vec` 析构还不会碰元素，所以存进容器的那份仍然要靠容器自己的生命周期管。

Windows 走 `FindFirstFileW`，其余平台走 `opendir` / `readdir`。

**Windows 侧整条 fs 链路都走 W 版 API**（`_wfopen` / `_wremove` / `_wmkdir` /
`GetFileAttributesW` / `CreateSymbolicLinkW` / `FindFirstFileW`）：A 版按系统代码页
（简体中文 Windows 是 GBK）解释参数，而 tap 的 `String` 是 UTF-8，中文路径会直接传错。
转码只在 `tap_wide_from_utf8` / `tap_string_from_wide` 这两个函数里做（`runtime/src/process.c`
与 `runtime.c` 共用），字符串里出现内嵌 NUL 会被拒绝而不是静默截断。

## 文件系统 ABI

| C ABI | 行为 |
|---|---|
| `__tap_make_directory(path): i32` | 建目录；已存在且确实是目录也算成功，同名路径是普通文件时返回 `-1` |
| `__tap_symlink(target, link_path): i32` | 建符号链接；Windows 需要开发者模式 |
| `__tap_remove_entry(path): i32` | 删除文件或空目录 |
| `__tap_make_writable(path): i32` | 去掉只读属性；路径不存在返回 `-1` |

`__tap_make_directory` 的 `EEXIST` 不能直接当成功：同名路径可能是普通文件，再 `stat`
一次确认是目录才算成功，否则 `make_dir_all` 会在「被文件挡住」的地方假装建好了。

`__tap_path_is_symlink` 是给递归删除用的：`is_dir` 走 `stat`、会跟随链接，删目录树时若不
先问一句，一个指向别处的链接就会把链接目标里的文件全删掉。POSIX 侧是 `lstat` +
`S_ISLNK`，Windows 侧看 `FILE_ATTRIBUTE_REPARSE_POINT`（目录联接也算）。

`__tap_make_writable` 是为「递归删除目录树」准备的：Git for Windows 会把
`.git/objects` 里的松散对象设成只读，不先清属性，删到一半就会「拒绝访问」。
POSIX 侧对应给所有者加写位，本来就可写时是空操作。

符号链接在 Windows 上要先试 `SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE`，
失败再退回不带该标志（老系统不认）。`tapm` 靠它把 path 依赖接进 `packages/`。

## 终止 ABI

| C ABI | 行为 |
|---|---|
| `__tap_panic(message): i32` | 打印 `panic: <message>` 到标准错误并 `exit(1)`；不会返回 |
| `__tap_exit(code): i32` | 以状态码 `code` 终止程序，不打印任何东西；不会返回 |

Prelude 的 `panic()` / `exit()` 就是它们的一层包装，`std.result` 的 `unwrap` / `expect`
也建在 `panic` 之上。前缀用 `panic: ` 和编译期诊断的 `error: ` 区分开；输出到标准错误，
和标准库的越界诊断（走标准输出）不同。

`__tap_exit` 除了给 Prelude 用，Codegen 的越界和 `assert` 失败路径也直接调它——**刻意不用
libc 的 `exit`**，因为那会占住 LLVM 模块里的 `exit` 符号，和 Prelude 的同名函数 `exit`
撞车（类型不同，LLVM 会把后者改名成 `exit.1`，函数体还会生成到错误的位置）。

## 文件 ABI

`std.fs` 的流式读写底层是以下 Runtime ABI：

| C ABI | 行为 |
|---|---|
| `__tap_file_open(path, mode): *i8` | 打开文件；失败返回 `NULL`。`mode` 与 `fopen` 一致 |
| `__tap_file_is_open(handle): i32` | 句柄是否在打开登记表里；`NULL` 或已关闭返回 `0` |
| `__tap_file_read(handle, count): String` | 读取最多 `count` 字节；末尾或失败返回空串 |
| `__tap_file_read_into(handle, buffer, count): i64` | 读取最多 `count` 字节写进调用方缓冲区；返回实际读到的字节数，末尾或失败返回 `0`，句柄无效返回 `-1` |
| `__tap_file_write(handle, data): i64` | 写入全部字节并返回写入数；失败返回 `-1` |
| `__tap_file_write_bytes(handle, data, length): i64` | 写入裸字节缓冲区（不要求 NUL 结尾）；返回写入数，失败返回 `-1` |
| `__tap_file_close(handle): i32` | 关闭并从登记表移除；成功返回 `0` |
| `__tap_file_eof(handle): i32` | 是否已到末尾；句柄无效返回 `0` |
| `__tap_file_remove(path): i32` | 删除文件；成功返回 `0` |

**登记表是兜底，不是主防线**：`std.fs.close` 收 `&mut File`，关完把 `handle` 置成 null，
所以在 tap 侧关闭后的句柄本来就是空的。但裸指针可以绕过这层写回（`File` 实现了 `Drop`，
`let f2 = f;` 会被编译器拦住，`*i8` 之类的原始指针却不行），而 `fclose` 之后指针值不变，
再读写就是 use-after-close。Runtime 因此记录当前打开的句柄（上限 64，超出时 `open` 失败），
把已关闭的句柄判定为无效，于是误用只会得到空结果或 `-1`，而不是崩溃。

## 进程与管道 ABI

`std.sys` 将执行 shell 命令和 C 的 `popen` 管道封装为 tap API：

| C ABI | 行为 |
|---|---|
| `__tap_system(command): i32` | 通过 shell 执行命令；成功返回 `0`，否则返回非零 wait status |
| `__tap_popen(command, mode): *void` | 打开命令管道；`mode` 通常为 `"r"` 或 `"w"`，失败返回 `NULL` |
| `__tap_stream_read(stream, count): String` | 从管道读取最多 `count` 字节；到末尾或失败返回空字符串 |
| `__tap_pclose(stream): i32` | 关闭管道并等待子进程，返回 wait status |
| `__tap_ptr_is_null(pointer): i32` | `NULL` 返回 `1`，非空返回 `0` |
| `__tap_process_exit_code(status): i32` | 提取退出码；被信号终止或状态无效时返回 `-1` |
| `__tap_process_was_signaled(status): i32` | 被信号终止返回 `1`，否则返回 `0` |

管道句柄是不透明的 `*i8`，不能交给 `std.fs` 的文件 API；必须用 `std.sys.read_stream` 读取，
并在使用完毕后调用 `std.sys.pclose`。POSIX 使用 `popen` / `pclose`，Windows 使用 `_popen` /
`_pclose`，平台差异隐藏在 Runtime 中。`capture` 是读取标准输出的一次性便捷封装，最多读取
1 MiB。

## 子进程 ABI

`std.process`（[`std/process.tp`](../std/process.tp)，不带 shell 地起进程、分别捕获
stdout / stderr）不再自己绑 `fork` / `execvp`，改用下面这组 ABI。实现分别在
`runtime/src/process.c` 的两个分支里（POSIX 用 `fork` + `execvp` + `poll`，Windows 用
`CreateProcessW` + `CreatePipe` + `PeekNamedPipe`），`.tp` 侧没有平台分支。

| C ABI | 行为 |
|---|---|
| `__tap_process_run(program, arguments, env, working_dir, mode): *void` | 起进程并等它结束；只有「无法建立进程」返回 `NULL` |
| `__tap_process_status(handle): i32` | 退出码：`0..255` / 被信号或异常终止 `-1` / 程序不存在 `127` |
| `__tap_process_stdout(handle): String` | 捕获到的标准输出；继承模式或句柄无效时为空串 |
| `__tap_process_stderr(handle): String` | 捕获到的标准错误 |
| `__tap_process_stdout_length(handle): u64` | 捕获到的标准输出字节数；句柄无效返回 `0` |
| `__tap_process_stderr_length(handle): u64` | 捕获到的标准错误字节数；句柄无效返回 `0` |
| `__tap_process_stdout_into(handle, buffer, capacity): u64` | 把标准输出复制进调用方缓冲区，返回实际复制的字节数 |
| `__tap_process_stderr_into(handle, buffer, capacity): u64` | 把标准错误复制进调用方缓冲区，返回实际复制的字节数 |
| `__tap_process_free(handle): i32` | 释放整份结果 |
| `__tap_platform(): i32` | `0` = POSIX，`1` = Windows（`std.sys.is_windows` 的底层） |

`arguments` / `env` 都是 **`'\0'` 分隔的扁平 String**，不是 `Vec<String>`——C 侧没有
「String 数组」这种 ABI，而扁平表可以直接用 `StringBuilder` 拼、按 `length` 走字节
（`String` 允许内嵌 NUL）。约定：每个元素后面补一个 `'\0'`，末尾那个空段不计入，
所以 `"a\0"` 是一个参数、`"a\0\0"` 才是两个（第二个是空串）。

`mode` 为 `0` 时走管道捕获，为 `1` 时子进程直接继承标准流（`status_inherit` 用它做实时的
进度输出）。三个平台差异点值得记住：

- **程序不存在统一报 127**。POSIX 是子进程 `execvp` 失败后 `_exit(127)`；Windows 的
  `CreateProcess` 失败发生在父进程，必须手工对齐，否则同一段 tap 代码两端行为不同。
- **`CREATE_UNICODE_ENVIRONMENT` 不能省**。传了宽字符环境块却不带这个标志，Win32 会把
  它按 ANSI 解释，环境块立刻变成畸形数据，`CreateProcessW` 直接失败。
- **`lpCurrentDirectory` 只接受绝对路径**。POSIX 的 `chdir` 接受相对路径，所以 Windows
  侧先用 `GetFullPathNameW` 解析成绝对路径，`git -C <相对路径>` 这类用法才和 POSIX 一致。

## 套接字 ABI

`std.net` 的 TCP 套接字底层是以下 Runtime ABI：

| C ABI | 行为 |
|---|---|
| `__tap_socket_create(): i64` | 创建 TCP 套接字；返回句柄，失败返回 `-1` |
| `__tap_socket_bind(handle, address, length): i32` | 绑定 16 字节 `sockaddr_in`；成功返回 `0` |
| `__tap_socket_listen(handle, backlog): i32` | 开始监听；成功返回 `0` |
| `__tap_socket_accept(handle): i64` | 取一个已完成握手的连接；失败返回 `-1` |
| `__tap_socket_connect(handle, address, length): i32` | 阻塞连接；成功返回 `0` |
| `__tap_socket_getsockname(handle, address, length): i32` | 查询本地地址；成功返回 `0` |
| `__tap_socket_recv(handle, buffer, length): i64` | 收数据；返回字节数（`0` 表示对端关闭），失败返回 `-1` |
| `__tap_socket_send(handle, buffer, length): i64` | 发裸字节；返回字节数，失败返回 `-1` |
| `__tap_socket_send_text(handle, data): i64` | 发字符串全部字节；返回字节数，失败返回 `-1` |
| `__tap_socket_close(handle): i32` | 关闭套接字；成功返回 `0` |

**平台差异全部收在这一层**：POSIX 直接把 `int fd` 交给 libc 的 BSD socket；Windows 的
winsock 必须先 `WSAStartup`（惰性初始化一次）、句柄是 64 位 `SOCKET`、关闭要用
`closesocket`。tap 没有条件编译，所以这层适配只能写在 C 侧 —— 这也是 `std.net` 唯一需要
Runtime 的地方。

句柄统一是 `int64`：POSIX 的 `fd` 原样放进去，Windows 的 `SOCKET` 也是小整数，而
`INVALID_SOCKET` 恰好等于 `-1`，于是「负值 = 无效」在两平台都成立。地址缓冲区是调用方给的
16 字节 `sockaddr_in`（两平台的 family / port / addr 字节布局一致），Runtime 不分配内存。

Windows 下 `ws2_32.lib` 必须参与链接：CMake 给静态 Runtime 声明了 `PUBLIC ws2_32`（依赖会
传给最终链接方）、给共享 Runtime 直接链进去；编译器 `run` 模式调用的 `clang-cl` 也会显式
带上 `ws2_32.lib`。

## 时间 ABI

| C ABI（tap 侧签名） | 行为 |
|---|---|
| `__tap_time_now_millis(): i64` | 当前 Unix 时间戳的毫秒数（UTC）；POSIX 用 `clock_gettime(CLOCK_REALTIME)`，Windows 用 `GetSystemTimeAsFileTime`（FILETIME 的 100ns 刻度减去 1601→1970 的差值） |
| `__tap_monotonic_millis(): i64` | 单调时钟毫秒数，只保证不回退；POSIX 用 `CLOCK_MONOTONIC`，Windows 用 `QueryPerformanceCounter`。用来测耗时，不是日历时间 |

## 随机数 ABI

| C ABI（tap 侧签名） | 行为 |
|---|---|
| `__tap_random(maximum: i32): i32` | xorshift32 伪随机，返回 `[0, maximum)`；种子来自时钟，可预测（`std.random.random`） |
| `__tap_secure_random(buffer: *u8, length: uint): i32` | 用操作系统密码学随机源填满 `length` 字节，成功返回 `0`，取不到随机源返回 `-1`；Windows 动态加载 `bcrypt!BCryptGenRandom`（不新增链接库），POSIX 读 `/dev/urandom` |

## 底层内存 ABI

Runtime 还提供堆内存管理函数，供后续指针类型、可变数组或容器标准库使用：

| C ABI | 行为 |
|---|---|
| `__tap_malloc(size): *T` | 分配堆内存；`size == 0` 时按 1 字节处理 |
| `__tap_realloc(pointer, size): *T` | 调整堆内存大小；`size == 0` 时按 1 字节处理 |
| `__tap_free(pointer): i32` | 释放堆内存；`NULL` 指针安全无操作；返回 `0` |
| `__tap_live_alloc_count(): u64` | 当前存活的堆块数量，仅供诊断和测试（`memory.live_alloc_count()`） |
| `__tap_live_dir_count(): u64` | 当前还开着的目录数量，仅供诊断和测试（`fs.live_dir_count()`） |
| `__tap_live_socket_count(): u64` | 当前还开着的套接字数量，仅供诊断和测试（`net.live_socket_count()`） |

这些函数由 `std.memory` 封装，底层 ABI 声明不需要出现在普通程序或其他容器模块中。
需要直接管理堆内存时使用 `memory.malloc/realloc/free`；业务代码仍应优先使用
`std.vec` 这类容器，避免直接管理裸指针和容量。
