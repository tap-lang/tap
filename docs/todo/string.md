# 字符串能力待完善

本文记录 tap 当前字符串实现的能力边界、已知限制和后续建议。当前 `String` 主要面向
UTF-8 文本，不是可以保存任意字节的二进制字符串。

## 当前已经支持

- 字符串字面量、变量、常量、函数参数和返回值。
- `String` 固定长度数组以及 `Vec<String>`。
- `\\n`、`\\t`、`\\\\`、`\\"` 四种字面量转义。
- `.len()`：返回以 UTF-8 编码计算的字节长度。
- `.byte_at(index)`：按字节读取，返回 `u8`。
- `.slice(start, end)`：按字节偏移复制左闭右开区间。
- `==`、`!=`、`<`、`<=`、`>`、`>=` 内容比较。
- `+` 字符串拼接。
- `std.bytes.Bytes` 和 `std.string_builder.StringBuilder`。
- `std.parse` 中的整数/浮点解析和格式化。
- `std.json` 中的 JSON 字符串转义和反转义。
- 文件、环境变量、进程管道和 TCP 接口中的文本传递。

相关实现和说明：

- [字符串类型说明](../data-type-string.md)
- [Runtime 字符串 ABI](../runtime.md)
- [Bytes](../../std/bytes.tp)
- [StringBuilder](../../std/string_builder.tp)

## 主要缺口

### 1. 字符串表示和二进制数据

当前 Runtime 已使用携带长度的值表示 `String`：

```text
String = { data: *u8, length: i64 }
```

原来的小写 `string` 已更名为 `c_string`，表示 C 兼容的零结尾 `i8*`。底层缓冲区暂时
仍保留尾部 NUL，让 `String` 可以在 C ABI 参数位置隐式借出 `c_string`。已经解决：

- `String` 可以保存嵌入的 `\\0` 字节。
- `Bytes.to_string()` 按长度复制，允许 NUL。
- `.len()` 为 O(1)，比较、拼接、切片和文件写入按保存的长度处理。

仍然存在：

- `printf("%s")` 和路径、环境变量、shell 命令等 C API 仍受 NUL 结尾约定限制。
- 文件与管道都已提供 `Bytes` 接口（`fs.read_binary` / `write_binary` / `read_into` /
  `write_bytes`、`process.output_bytes`）；文本接口仍返回 `String`。
- `c_string as String` 会把 NULL 映射为空串，但裸 `c_string` 本身仍没有可空性类型检查。
- 拼接、切片、格式化等 Runtime 字符串会一直保留到进程退出，缺少单个字符串释放能力。 ✅ 已完成（2026-11-28 引用计数）

`Bytes` 类型已落地（`std.bytes`，原 `ByteVec` 正名）：拥有型可变字节缓冲区，带
`to_string_validated()` 做 UTF-8 校验、`spare_ptr()` / `commit()` / `as_ptr()` 给外部
写入和 C API 用。Socket 收发、文件读写和子进程输出都已切到 `Bytes`；剩下零拷贝的借用视图。

### 2. Unicode 和 UTF-8

**语言政策已定（2026-11-28）**：`String` 是「UTF-8 字节串」，字节语义和码点语义各有一组
明确命名的 API，不混用：

- 字节：`len()`、`byte_at()`、`slice()`、`find()` / `rfind()`（返回字节偏移）。
- 码点：`char_count()`、`char_at()`、`char_slice()`、`reverse()`。
- 合法性：`is_valid_utf8()`，按 Unicode 标准拒绝过长编码、代理区、超出 `U+10FFFF`
  的码点和截断序列。
- 非法字节的口径固定：码点视角里各算一个字符，`char_at()` 读成 `U+FFFD`，因此未校验
  的输入也不会让这些方法越界或死循环。

已完成（2026-11-28）：

- ✅ 码点读取和码点切片。
- ✅ UTF-8 合法性验证。
- ✅ 按码点反转（`reverse` 不会拆散多字节序列）。
- ✅ ASCII 大小写转换（`to_upper_ascii` / `to_lower_ascii`）。

仍然存在：

- `slice()` 仍可从多字节字符中间切开 —— 这是字节切片的既定语义，需要码点边界时用
  `char_slice()`；`is_valid_utf8()` 可用于事后校验外部输入。
- 没有 Unicode 空白识别、码点分类和大小写无关比较。
- 没有 Unicode 规范化（NFC / NFD）。
- 没有用户感知字符（grapheme cluster）处理，`reverse` 会打乱组合字符的字形簇顺序。

### 3. 常用字符串操作

**已完成（2026-11-28）**。查找、清理和变换都是内建方法，清单见 `src/string_methods.c`：

- ✅ 查找：`contains`、`find`、`rfind`、`starts_with`、`ends_with`。
- ✅ 清理：`trim`、`trim_start`、`trim_end`。
- ✅ 变换：`replace`、`repeat`、`reverse`、`to_upper_ascii`、`to_lower_ascii`。
- ✅ 分割和组合：`std.string` 的 `split`、`split_whitespace`、`lines`、`join`
  （返回集合的操作放在标准库，避免 Runtime 里出现 Vec 依赖）。

仍然没有：

- 字符串索引语法：只有 `.byte_at()` / `.char_at()`，没有 `text[index]`。
- 可变字节替换：只能通过 `Bytes` 或 `StringBuilder` 间接完成。

新增一个内建方法现在只需要改三处：`src/string_methods.c` 的表、Runtime 里对应的
`__tap_string_*` 实现、`runtime/include/tap_runtime.h` 的声明 —— Parser 的降级和 Codegen
的参数个数 / 返回类型推断都从那张表取。

### 4. 字面量和转义

**已完成（2026-11-11）**。字符串字面量现在支持：

- 短形式 `\n` `\r` `\t` `\b` `\f` `\v` `\0` `\\` `\"` `\'` `\/`。
- `\xNN` 字节转义（恰好两位十六进制）。
- `\u{...}` Unicode 转义（1 到 6 位十六进制，按 UTF-8 展开，拒绝代理区和
  超出 `U+10FFFF` 的值）。
- `\` + 换行的续行写法（吞掉换行和下一行开头的空白）。
- 未知转义现在是**词法错误**（`unknown escape sequence`），不再静默去掉反斜杠。
- 转义可以产出 NUL：`Token` / `LiteralNode` 都带 `string_length`，下游不再用 `strlen`
  量长度，`"a\x00b".len()` 是 3。

仍未提供：

- 原始字符串（`r"..."` 之类）和明确的多行字符串语法。
- `\e`（ESC 请写 `\x1b`）和 `\NNN` 八进制转义 —— 需要时再加，现在的 `\0` 只覆盖 NUL。


### 5. 格式化和类型转换

当前数值转换主要由 `std.parse.format_i64` 和 `format_f64` 提供，仍缺少：

- `bool`、其他整数宽度和枚举的统一转字符串 API。
- `StringBuilder.append_i64`、`append_f64`、`append_bool` 等类型化追加函数。
- 字符串插值，例如 `"name={name}"`。
- 通用格式化接口，替代手工创建格式串。
- ✅ 已完成（2026-11-28）`print`/`printf` 格式占位符与参数的静态检查：格式串是字面量时
  校验占位符个数与实参类型（`%s` 要 String / c_string / `*u8`，`%d` 系列要整数，`%f`
  系列要浮点，`%p` 要指针），未知转换和 `%n` 直接报错。见 `src/format.c`。运行时拼出来
  的格式串仍然无法静态检查。

格式串是字面量时已由编译器静态校验（见上面的 ✅ 条目）；运行时拼出来的格式串仍由调用者
保证匹配，否则 `%s` 与非字符串参数不匹配依旧是未定义行为。

### 6. 错误处理和安全性

`.byte_at()`、`.slice()`、`.char_at()` 和 `.char_slice()` 的越界行为都是打印错误并终止
进程，不能由调用者恢复。需要区分：

- 程序员错误：可以继续使用当前的终止行为。
- 外部输入导致的边界错误：更适合提供 `Result` 或 `Option` 版本。

建议增加安全变体，例如 `try_byte_at`、`try_slice`，或者明确规定所有字符串边界错误都属于
不可恢复错误并保持现状。

还需要补充 NULL 指针、超大字符串、长度/容量溢出和无效 UTF-8 的统一处理策略。

### 7. 性能和内存

当前实现存在以下性能特点：

- `.len()` 已是 O(1)，比较也使用保存的长度。
- 每次 `.slice()` 都复制内容。
- 链式 `+` 会产生多次临时字符串分配。
- ~~Runtime 字符串统一延迟到进程退出时释放，长时间运行程序会持续增长。~~ ✅ 已完成（2026-11-28 引用计数：500 万次 slice 峰值 2MB）
- 没有字符串视图（`data + start + length`）或容量复用机制。

可以按优先级逐步增加：保存长度、提供字符串视图、为 Builder 提供格式化追加，以及在
明确所有权模型后增加引用计数或显式释放。

## 建议实现顺序

### 第一阶段：不改变现有 ABI

1. 修正未知转义的处理，并补齐常用的 `\\r`、`\\b`、`\\f`、`\\0` 转义。 ✅ 已完成
2. 增加 `contains`、`find`、`starts_with`、`ends_with`、`trim`、`split`、`join`、`replace`。 ✅ 已完成（2026-11-28）
3. 增加 `StringBuilder` 的整数、浮点和布尔追加接口。  ✅ 已完成
4. 增加 UTF-8 校验和码点读取 API，明确 `.len()` 继续表示字节长度。 ✅ 已完成（2026-11-28）
5. 为越界和无效 UTF-8 增加回归测试及可恢复 API。（回归测试已完成，可恢复 API 未做）

### 第二阶段：完善文本模型

1. 增加 `char` 类型及码点级索引、切片。
2. 增加 Unicode 大小写、分类和规范化支持。
3. 增加字符串视图，减少切片复制。
4. 增加格式化和字符串插值。

### 第三阶段：支持二进制和长期运行

1. 引入长度携带的 `String` 表示。 ✅ 已完成
2. 引入 `Bytes`，让二进制 I/O 不再借用文本类型。 ✅ 已完成（2026-12-29：`std.bytes` 落地，Socket、文件、管道均已提供 `Bytes` 接口）
3. 让文件、管道和 Socket 的字节 API 不再依赖 NUL 结尾。 ✅ 已完成（2026-12-29：Socket、文件、管道都有 `Bytes` 接口）
4. 设计明确的字符串所有权、借用和释放规则。 ✅ 已完成（2026-11-28 引用计数）
5. 在 ABI 稳定后优化分配和拼接性能。

## 建议补充的测试

- 含 `\\0` 的字节串和 `Bytes` 转换行为。
- 非法 UTF-8、四字节 UTF-8、代理项和码点边界。
- `slice()` 切在多字节字符中间时的行为。
- 空字符串、极长字符串、拼接溢出和容量扩展。
- 未知转义、各类转义和多行字符串。
- NULL 外部字符串返回值。
- 文件和管道中包含二进制 NUL 的数据。
- `print` 格式串与字符串参数类型不匹配时的诊断。
