# 字符串

本文档描述 tap 当前已经实现的 `String` 类型，包括字符串字面量、变量、函数传递、
字节访问、切片、内容比较、拼接、输出和字符串数组。尚未实现的能力集中列在
[当前限制](#当前限制)中。

`String` 是 Tap 的文本类型。原来的小写 `string` 已更名为 `c_string`，只用于 C ABI
边界；它不是 `String` 的别名。

## 字符串字面量

字符串字面量使用双引号包围：

```text
let message: String = "Hello, tap!";
```

当前支持以下转义序列：

| 转义序列 | 含义 |
| --- | --- |
| `\n` | 换行（0x0A） |
| `\r` | 回车（0x0D） |
| `\t` | 制表符（0x09） |
| `\b` | 退格（0x08） |
| `\f` | 换页（0x0C） |
| `\v` | 垂直制表（0x0B） |
| `\0` | NUL（0x00） |
| `\\` | 反斜杠 |
| `\"` | 双引号 |
| `\'` | 单引号 |
| `\/` | 斜杠（JSON 兼容写法，等价于 `/`） |
| `\xNN` | 一个字节，`NN` 是恰好两位十六进制（`\x41` 是 `A`） |
| `\u{...}` | Unicode 码点，1 到 6 位十六进制，按 UTF-8 展开 |
| `\` + 换行 | 续行：吞掉换行和下一行开头的空白 |

例如：

```text
print("line 1\nline 2\n");
print("tab:\tquote:\" slash:\\\n");
print("\x1b[31mred\x1b[0m\n");      // ANSI 颜色要这样写，没有 \e
print("中 = \u{4E2D}\n");            // 码点按 UTF-8 编码，占 3 字节
print("emoji = \u{1F600}\n");        // 占 4 字节
```

`\xNN` 和 `\u{...}` 都能产出 NUL。`String` 自带长度，所以 `"a\x00b".len()` 是 3，
内容不会被截断；但把它转成 `c_string` 时会在第一个 NUL 处结束。

`\u{...}` 拒绝代理区（`U+D800`..`U+DFFF`）和超过 `U+10FFFF` 的值 —— 它们不是合法码点，
UTF-8 里不该出现它们的编码。

**未列出的转义序列是编译错误**，不是「原样保留字符」。以前 `"\d"` 会静默变成 `"d"`、
`"\x1b"` 会静默变成 `"x1b"`，写错了完全看不出来，所以现在一律报
`unknown escape sequence`。诊断消息里的写法就是可直接替换的正确答案。

源文件中的 UTF-8 文本会按原始字节保存在字符串中，因此可以直接书写中文等 Unicode
文本：

```text
print("你好，世界！\n");
```

## 变量与常量

字符串可以显式声明为 `String`，也可以从字符串表达式推断类型：

```text
let greeting: String = "Hello";
let name = "tap";

greeting = "Hi";
print("{}, {}!\n", greeting, name);
```

字符串常量必须显式标注类型，初始化后不能重新赋值：

```text
const LANGUAGE: String = "tap";
```

## 函数参数与返回值

`String` 可以用作函数参数和返回值：

```text
fn echo(value: String): String {
    return value;
}

fn main(): i32 {
    let value = echo("Hello");
    print("{}\n", value);
    return 0;
}
```

参数传递、返回和赋值会复制 `{data, length}` 两个机器字，不会复制字符串内容。

## 获取长度

使用 `.len()` 获取字符串在 UTF-8 编码下的字节长度。该方法不接收参数，返回类型为
架构宽度的无符号整数 `uint`：

```text
let s: String = "hello";
let length = s.len();
print(length);
```

空字符串的长度为 `0`，结尾的空字节不计入长度：

```text
let empty: String = "";
let length: uint = empty.len();
```

`.len()` 可以用于字符串变量、字符串字面量、返回字符串的函数调用和字符串数组元素：

```text
let values: [String; 2] = ["one", "four"];
print(values[1].len());
print("hello".len());
```

长度按字节计算，不按 Unicode 字符或用户感知字符计算。例如 UTF-8 源文件中的
`"你好".len()` 返回 `6`，而不是 `2`。长度直接保存在值中，因此时间复杂度为 O(1)。

## 字节访问

`byte_at(index)` 按 UTF-8 原始字节读取字符串，返回 `u8`：

```text
let value: String = "hello";
let first: u8 = value.byte_at(0); // 104
```

下标从 `0` 开始，必须是最多 64 位的整数。负数或大于等于 `.len()` 的下标会输出
越界错误并以状态 `1` 终止程序。多字节 Unicode 字符需要读取多个字节；例如
`"你".byte_at(0)` 返回 `228` (`0xE4`)。

## 字节切片

`slice(start, end)` 返回左闭右开区间 `[start, end)` 的新字符串：

```text
let value: String = "hello";
let part: String = value.slice(1, 4); // "ell"
```

`start` 和 `end` 都是 UTF-8 字节偏移，必须满足 `0 <= start <= end <= value.len()`。
边界非法时程序会输出错误并以状态 `1` 终止。为了保持有效 UTF-8，调用者应确保
两个偏移都位于字符边界（或改用按码点工作的 `char_slice`）。切片结果是一份新的
分配，按引用计数自动释放（见「内存释放」）。

`String` **没有** `[]` 下标语法，`text[0]` 会报编译错误并提示改用
`text.byte_at(0)`（字节）或 `text.char_at(0)`（码点）。

## 码点访问

`char_count()`、`char_at(index)` 和 `char_slice(start, end)` 按 **Unicode 码点**工作，
和按字节工作的 `len()`、`byte_at()`、`slice()` 互为补充：

```text
let text: String = "你好🙂abc";
print(text.char_count());       // 6
print(text.char_at(1));         // 22909（U+597D「好」）
print(text.char_slice(1, 3));   // "好🙂"
```

`char_at` 返回 `char`（32 位无符号码点），可以显式转成整数或 `String`：

```text
print(text.char_at(0) as u32);      // 20320
print(text.char_at(0) as String);   // "你"
assert(text.char_at(1) == '好');
```

下标从 0 开始按码点计数。负数或大于等于 `char_count()` 的下标会输出越界错误并以状态
`1` 终止程序；`char_slice` 的边界规则和 `slice` 相同（`0 <= start <= end <= char_count()`），
区别只在单位是码点。两个方法的边界都落在完整字符上，所以不会切出半个 UTF-8 序列。

`len()` 仍然返回字节长度，`slice()` 仍然是字节切片 —— 这两者的语义没有变。

## UTF-8 合法性

`is_valid_utf8()` 按 Unicode 标准检查整个字符串：

```text
assert("你好".is_valid_utf8());
assert(!("a\xFFb".is_valid_utf8()));
```

校验拒绝过长编码（`E0 80..9F`、`F0 80..8F`）、UTF-16 代理区（`ED A0..BF`）、超出
U+10FFFF 的码点（`F4 90..BF`）以及截断的序列和孤立续字节。字符串字面量支持 `\xNN`
字节转义，所以非法 UTF-8 是能构造出来的；从文件、网络读入的文本也应当先过一遍校验。

码点视角的方法对非法字节有固定口径：每个非法字节各算一个字符，`char_count()` 计入 1，
`char_at()` 把它读成 U+FFFD（65533）。这样未经校验的输入也不会让这些方法越界或死循环。

## 查找子串

`find(needle)` 和 `rfind(needle)` 返回**字节**偏移，找不到返回 `-1`；`find_from(needle, offset)`
从给定字节偏移开始往后找，返回绝对偏移（不分配新字符串，适合循环切成多段）：

```text
let text: String = "abcabc";
print(text.find("bc"));          // 1
print(text.rfind("bc"));         // 4
print(text.find("z"));           // -1
print(text.find_from("bc", 2));  // 4
print(text.find_from("bc", 5));  // -1
```

空 `needle` 的约定和 Rust 一致：`find("")` 返回 `0`，`rfind("")` 返回 `len()`；
`find_from("", offset)` 在 `offset <= len()` 时返回 `offset`，否则 `-1`。`offset` 为负
或超过 `len()` 时 `find_from` 返回 `-1`。匹配按字节进行，不要求落在码点边界上；只判断
有没有出现时用 `contains()`。

## 去除空白

`trim()`、`trim_start()`、`trim_end()` 去掉 ASCII 空白（space、`\t`、`\n`、`\r`、
`\v`、`\f`），返回新字符串：

```text
assert("  hi  ".trim() == "hi");
assert("  hi  ".trim_start() == "hi  ");
assert("  hi  ".trim_end() == "  hi");
```

全角空格 U+3000、不换行空格 U+00A0 等 Unicode 空白**不**在范围内：语言目前只承诺
可预测的字节语义，Unicode 空白分类需要码点表，留给后续的标准库。

## 重复与反转

```text
assert("ab".repeat(3) == "ababab");
assert("ab".repeat(0) == "");
assert("你好abc🙂".reverse() == "🙂cba好你");
```

`repeat` 的次数是整数，`<= 0` 时返回空串。`reverse` 按**码点**反转，不会拆散多字节
序列；组合字符（combining mark）不保持字形簇顺序。

## ASCII 大小写转换

```text
assert("Tap 2".to_upper_ascii() == "TAP 2");
assert("Tap 2".to_lower_ascii() == "tap 2");
```

只转换 `A-Z` / `a-z`，其他字节原样保留。名字带 `_ascii` 后缀是刻意的：完整的 Unicode
大小写映射（土耳其语 i、希腊语终结 sigma 这类特例）需要逐码点的大小写表，当前还没有。

## 切分与拼接

需要返回集合的操作在 `std.string` 里，不在内建方法中：

```text
import std.string as text;
import std.vec.Vec;

let parts: Vec<String> = text.split("a,bb,c", ",");
print(parts.len());               // 3
print(text.join(&parts, "-"));    // "a-bb-c"

let words: Vec<String> = text.split_whitespace("  a \t b ");
let lines: Vec<String> = text.lines("a\r\nb\n");
```

`split` 保留空段，`split_whitespace` 丢弃空段，`lines` 同时支持 LF / CRLF 且不把末尾
换行算成额外空行。详见[标准库文档](std.md)。

## 内容比较

`==`、`!=`、`<`、`<=`、`>` 和 `>=` 均按字符串内容比较，不比较指针地址。
顺序比较使用 UTF-8 编码的无符号字节序：

```text
let copied: String = "hello".slice(0, 5);
assert(copied == "hello");
assert("apple" < "banana");
```

## 输出字符串

`print` 的第一个参数永远是格式字符串（它转发到 Runtime 的标准输出）。用 `%s` 输出
字符串变量、函数返回值或字符串数组元素：

```text
let value: String = "Hello";
print("{}\n", value);
```

格式占位符必须与后续参数类型和数量匹配。格式串是字面量时编译器会在编译期检查：
占位符个数要和变参个数相等，`%s` 只接受 `String`、`c_string`（以及 `*u8` / `*i8`），
`%d` 系列只接受整数，`%f` 系列只接受浮点，`%p` 只接受指针；不匹配直接报错，不会等到
运行时踩未定义行为。格式串是运行时拼出来的变量时无法静态检查，仍由调用者保证匹配。
写 `%%` 输出一个百分号。单实参
`print("{}", value)` 直接把字符串填进占位符；单实参的 `print(value)` 是它的简写：

```text
print("name={}", value);
```

需要精确控制格式（宽度、精度、进制）时改用 `std.io` 的 `printf`（要 `import std.io;`）：

```text
import std.io;

io.printf("name=%-8s hex=%06x\n", value, 255);
```

分工详见[标准库文档](std.md#print-与-printf)。

`assert` 的可选消息也支持字符串，但当前必须是字符串字面量：

```text
assert(result == 0, "result must be zero");
```

## 与标准库的关系

`String` 是内建语言类型，无需导入模块即可使用。`len`、`byte_at`、`slice`、`char_at`、
`char_slice`、`trim`、`find`、`repeat`、`is_valid_utf8` 等都是内建方法，不属于标准库
函数；方法清单见 `src/string_methods.c`。字符串 `+` 同样是语言内建运算。

需要返回集合的操作（`split`、`lines`、`join`、`split_whitespace`）在 `std.string`；
文本与数值的相互转换由 `std.parse` 提供（`as` 只做不会失败的数值 / 位模式转换，不支持
`String` 到数值），增量拼接用 `std.string_builder`。标准库的现状见
[标准库文档](std.md#current-limits)。

## 字符串拼接

两个 `String` 可以使用 `+` 按 UTF-8 字节拼接，结果仍然是 `String`：

```text
let greeting: String = "Hello, " + "tap!";
let name: String = "tap";
let message: String = "Hello, " + name + "!";
```

`+` 要求两边都是 `String`，不负责数值转字符串；需要把数字格式化后再拼接时，先使用
`std.parse.format_i64` / `format_f64`，或者使用 `std.string_builder`。拼接结果由 Runtime
统一管理，程序退出时释放。

## 字符串数组

固定长度数组可以使用 `String` 作为元素类型。数组长度必须写在类型中，初始化元素数量
必须与声明长度一致：

```text
let names: [String; 3] = ["Alice", "Bob", "Carol"];
print("{} {} {}\n", names[0], names[1], names[2]);
```

可以通过下标读取或替换单个元素：

```text
names[1] = "David";
print("{}\n", names[1]);
```

重复初始化语法同样适用于字符串数组：

```text
let values: [String; 3] = ["empty"; 3];
```

字符串数组遵循普通固定长度数组的规则：

- 下标必须是整数表达式，并在运行时检查上下界。
- `const` 字符串数组不能替换其中的元素。
- 可以声明多维固定长度字符串数组，并逐层索引到字符串元素。
- 当前不能对整个数组或子数组赋值。
- 当前不能把内建数组作为函数参数或返回值；需要动态长度字符串数组时，用 `Vec<String>`。

更多通用数组规则见[数据类型文档](data-types.md#固定长度数组)。

## 动态字符串数组

动态长度字符串数组直接用泛型容器 `std.vec` 的 `Vec<String>`：

```text
import std.vec.{self as vec, Vec};

fn main(): i32 {
    let values: Vec<String> = vec.new();
    values.push("Alice");
    values.push("Bob");
    print("{}\n", values.get(1));
    values.free();
    return 0;
}
```

`Vec<T>` 内部用 `*T` 和 Runtime 内存函数实现，元素大小取 `sizeof(T)`。`push` 和 `set`
接收 `&mut Vec<T>`，直接改调用方那个容器；使用完后调用 `values.free()` 释放内部缓冲区。

## 实现模型

字符串字面量的数据在 LLVM IR 中生成为以空字节结尾的全局字节数组，`String` 值表示为
`{ i8* data, i64 length }`。尾部 NUL 只用于兼容 C API，不计入 `length`；字符串可以通过
`Bytes.to_string()` 保存内嵌 NUL。字符串变量和数组元素保存这个二字段值，因此：

- 字符串字面量的生命周期覆盖整个程序运行期。
- 给字符串变量或数组元素赋值会替换数据指针和长度，不会修改原字符串内容。
- 当前没有修改字符串内部字节或字符的语法。
- `print` 的 `%s` 仍使用 C 字符串约定，遇到内嵌 NUL 会提前停止；`.len()`、比较、切片、
  拼接和文件写入使用保存的长度。

## 内存释放（引用计数）

`String` 是值类型，赋值和传参都是 16 字节的浅拷贝。如果没人管这份拷贝，要么全部泄漏、
要么重复释放，所以运行时给每个字符串缓冲区配了一个 16 字节的头，紧挨在字节内容之前：

```text
[ magic (u32) | refcount (u32) | capacity (u64) | UTF-8 字节 ... | NUL ]
                                                  ^ String.data 指这里
```

- `magic` 用来识别「这确实是一个带头部的字符串」，`refcount` 归零时置 0，让重复释放
  退化成 no-op 而不是把已经还给分配器的内存再读一遍。
- 字符串字面量由编译器生成**同样布局的只读头**，`refcount` 是 `0xFFFFFFFF`（永不释放）。
  所以任意 `String.data` 往前 16 字节都是可读的，释放逻辑不需要区分「自己的」和「借来的」，
  只看头。
- 编译器在 IR 里插桩：值被拷进某个存储位置（局部变量、形参、数组元素、结构体字段、
  枚举载荷）时 retain，存储位置销毁时 release，归零即 free。语句里产生、但没有被任何
  存储位置接管的临时值，在语句结束时释放。

因此下面这段循环不会一直涨内存——每轮结束时上一轮的值就还回去了：

```text
let total: i64 = 0;
for (let i: i32 = 0; i < 5000000; i++) {
    let s = "hello world".slice(0, 5);
    total = total + s.len() as i64;
}
```

实测 500 万次 `slice` 的峰值 RSS 约 2 MB（旧实现把所有字符串挂在一条全局链上等进程退出，
同样代码峰值 158 MB）。

已知的两处「安全方向的泄漏」（只漏不崩）：

- 覆写结构体字段或数组元素时，旧值不会被释放。新元素所在的槽可能是刚扩容出来的未初始化
  内存，盲目 release 会读到垃圾指针，所以在容器析构机制到位之前保守处理。
- `Vec<String>` 的 `free` 只还缓冲区，不会逐个释放元素里的字符串。

## 与 C 字符串转换

`c_string` 是兼容 C 的零结尾 `i8*`。`String` 的缓冲区保留尾部 NUL，因此传给声明为
`c_string` 的 C 函数时可以隐式借出 `data` 指针：

```text
extern fn strlen(value: c_string): uint;
let text: String = "hello";
let length: uint = strlen(text);
```

反方向必须显式写 `raw as String`，转换时扫描到第一个 NUL 来计算长度。该转换借用原指针，
不会复制数据；调用方必须保证指针非空、所指缓冲区以 NUL 结尾，并且在 `String` 使用期间有效。
由于 C 字符串没有独立长度，内嵌 NUL 后的内容无法通过这种转换保留。

## 当前限制

当前语言和标准库尚未提供以下字符串能力：

- 字符串插值；逐步构建字符串可使用 `std.string_builder`。
- Unicode 空白识别和码点分类（`trim` 只认 ASCII 空白）。
- Unicode 大小写映射（只有 `to_upper_ascii` / `to_lower_ascii`）。
- 用户感知字符（grapheme cluster）级别的下标和反转。
- 可变字符串；替换需要 `Bytes` 或 `StringBuilder`。
- 手动的字符串释放或 `drop` API：释放由引用计数自动完成，见上一节。
- 可恢复的越界处理：`byte_at` / `slice` / `char_at` / `char_slice` 越界都会终止进程。

## 测试

字符串行为由以下运行测试覆盖：

- [`tests/run-pass/types/strings.tp`](../tests/run-pass/types/strings.tp)：变量、类型推断、
  赋值、函数参数、返回值和转义序列。
- [`tests/run-pass/types/string_arrays.tp`](../tests/run-pass/types/string_arrays.tp)：数组
  初始化、下标读取、元素替换和重复初始化。
- [`tests/run-pass/types/string_length.tp`](../tests/run-pass/types/string_length.tp)：字节长度、
  返回类型、空字符串、UTF-8 字符串和不同形式的接收者。
- [`tests/run-pass/types/string_methods.tp`](../tests/run-pass/types/string_methods.tp)：字节访问、
  切片、UTF-8 偏移和六种内容比较运算符。
- [`tests/run-pass/types/string_concat.tp`](../tests/run-pass/types/string_concat.tp)：字符串 `+`
  拼接、链式拼接、空字符串、Unicode 字符串和函数参数/返回值。
- [`tests/run-pass/types/c_string.tp`](../tests/run-pass/types/c_string.tp)：C ABI 调用、双向转换、
  全局 `c_string` 常量以及两种类型的大小。
- [`tests/run-pass/stdlib/string_embedded_nul.tp`](../tests/run-pass/stdlib/string_embedded_nul.tp)：
  内嵌 NUL 的长度、字节访问、切片和拼接。
- [`tests/run-pass/types/string_text_ops.tp`](../tests/run-pass/types/string_text_ops.tp)：
  `trim` 系、`find` / `rfind`、`repeat`、ASCII 大小写和按字符反转。
- [`tests/run-pass/types/string_utf8.tp`](../tests/run-pass/types/string_utf8.tp)：
  `is_valid_utf8`、`char_at` / `char_slice`、非法字节、过长编码、代理区和截断序列。
- [`tests/run-pass/stdlib/string_split_join.tp`](../tests/run-pass/stdlib/string_split_join.tp)：
  `std.string` 的 `split` / `split_whitespace` / `lines` / `join`。
- [`tests/run-pass/types/string_refcount_scope.tp`](../tests/run-pass/types/string_refcount_scope.tp)：
  循环体与函数作用域结束时存活缓冲回到基线（用 `__tap_string_live_count()` 断言，不靠量 RSS）。
- [`tests/run-pass/types/string_refcount_aggregate.tp`](../tests/run-pass/types/string_refcount_aggregate.tp)：
  结构体字段、定长数组、枚举载荷、`Result` 与 `?` 的生命周期。

可以只运行这些测试：

```bash
TEST_FILTER=types/strings.tp sh tests/run-tests.sh build/tap
TEST_FILTER=types/string_arrays.tp sh tests/run-tests.sh build/tap
TEST_FILTER=types/string_length.tp sh tests/run-tests.sh build/tap
TEST_FILTER=types/string_methods.tp sh tests/run-tests.sh build/tap
TEST_FILTER=types/string_concat.tp sh tests/run-tests.sh build/tap
```
