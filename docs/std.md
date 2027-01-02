# Standard Library

tap 标准库由两部分组成：

- `std/*.tp`：用 tap 编写的标准库源码。
- `runtime/`：用 C 实现的 Runtime ABI，提供需要操作系统支持的能力。

编译器会自动加载 `std/prelude.tp`。其他标准库模块通过 `import std.xxx;` 显式导入。
导入既可以是整模块（`import std.math;`，按 `math.square(...)` 访问），也可以是通配
（`import std.math.*;`）或单成员（`import std.math.square;` / `import std.math.square as sq;`），
后两种按裸名调用、不用模块前缀。详见[模块导入文档](module.md)。

## Prelude

`std/prelude.tp` 会在普通编译、`run`、`-emit-llvm-ir`、`-emit-obj`、`-run-lli`
流程中自动加载，用户源码无需导入即可调用其中的公共函数。

Prelude 里每个 tap 层的函数在源码中都显式写着 `pub fn`：它们对所有文件可见（不经过
模块导出表），而方法查找的可见性检查只看 `pub` 标志 —— 漏写一个，`parsed.is_ok()`
这类「拿自由函数当方法」的写法就会被判成模块私有。新加 Prelude 函数时照抄这个形态
（`extern fn` 是 Runtime 内部 ABI，不写 `pub`）。

当前 Prelude 导出：

| 函数 | 说明 |
| --- | --- |
| `panic(message: String): i32` | 打印 `panic: <message>` 到标准错误并以状态 `1` 终止；不会返回 |
| `exit(code: i32): i32` | 以状态码 `code` 终止程序；不打印任何东西，不会返回 |
| `print(template: String, ...): i32` | 写标准输出；模板用 `{}` / `{name}` 占位（见下），返回写出的字符数 |
| `Display` | 用户可读的文本表示；实现 `fn to_string(&self): String` 后 `print(value)` 会自动调用 |
| `Result<T, E>` | 可恢复错误的类型：`Ok(T)` 或 `Err(E)` |
| `is_ok(value): bool` / `is_err(value): bool` | 判断 `Result` 成功或失败；只读判别标签，**不消费**实参 |
| `unwrap_or(value, fallback): T` | 取成功值；失败时用 `fallback` |
| `unwrap(value): T` | 取成功值；失败时 `panic`（用 `Err` 的信息） |
| `expect(value, message): T` | 取成功值；失败时用 `message` `panic` |

休眠**不在** Prelude：`sleep_ms` 由 `std.thread` 提供，要 `import std.thread;` 之后按
`thread.sleep_ms(...)` 调用（见下面的模块表）。同理，随机数在 `std.random`，格式化输出和
终端控制（`read_key` / `clear_screen`）在 `std.io`，都不占 Prelude 的名字 —— Prelude 只留
「任何程序都躲不开」的 `print`、`panic`、`exit` 和 `Result` 一族。

`panic` 和 `exit` 都是终止程序的手段，分工在于**要不要说话**：

| | 输出 | 退出码 | 用途 |
| --- | --- | --- | --- |
| `panic(message)` | 标准错误打印 `panic: <message>` | 固定 `1` | 调用方无法合理恢复的情况 |
| `exit(code)` | 什么都不打印 | 由调用方决定 | 正常但需要提前结束，例如命令行参数不对时返回 `2` |

输出到**标准输出**用 `print`（零导入）；需要自己控制格式串时用 `std.io` 的 `printf`。
输出到**标准错误**用 `panic`（会终止）或 `std.io` 的 `eprintf`（只写不终止）。

两者都不会返回，都走 libc 的 `exit`，所以已经写进标准输出缓冲区、还没落盘的内容会被刷新出来。

### print 与 printf

分工是：`print` 用 `{}`，`printf` 用 C 风格。

| | 占位符 | 适用场合 |
| --- | --- | --- |
| `print` | `{}` / `{name}` | 日常输出、快速调试（零导入） |
| `printf` | `%d` / `%05.2f` / `%x` / `%%` | 需要精确控制宽度、精度、进制（要 `import std.io`） |

`print` 不接受 C 风格转换符，也不会静默降级：格式串里的 `%d` 直接报错并指向 `printf`。
格式串还必须是字面量 —— 运行时拼出来的串编译器看不到里面的 `{}`，同样报错。

```tap
print("{} of {}\n", 3, 4);          // 3 of 4
io.printf("%05.2f\n", 3.14159);     // 03.14
```

要把结果收进字符串而不是写出去，用同一套分工的另一半：`format` 收 `{}`、`sprintf` 收
`%`（都是 `std.io` 里的函数，见下文 Modules）。

标准输出有两条路，Runtime 侧也分了两个入口（内部都是 `vfprintf(stdout, ...)`）：

- **`print`**：在 Prelude 里，零导入，收 `{}` 模板 → `__tap_print`。
- **`printf`**：在 `std.io` 里，要 `import std.io;` 之后按 `io.printf(...)` 调用，收 C 格式串 → `__tap_printf`。

两个 `__tap_*` 的 extern 声明都放在 Prelude（`print` 必须总能转发到它），`std.io` 的 `printf`
直接引用那份声明。tap 侧都是「变参 + 一句纯转发」的普通函数，但转发目标不同：

```text
// std/prelude.tp
extern fn __tap_printf(format: c_string, ...): i32;
extern fn __tap_print(template: c_string, ...): i32;

fn print(template: String, ...): i32 {
    return __tap_print(template, ...);
}

// std/io.tp
pub fn printf(format: String, ...): i32 {
    return __tap_printf(format, ...);
}
```

两个入口的实现在 Runtime 里暂时相同，但语义不同：`__tap_print` 收到的模板已经被编译器
改写干净（`{}` → `%s`、实参转成 String），`__tap_printf` 收到的是调用方原样写的 C 格式串。
分成两个符号，是为了将来 `print` 做行缓冲或扩格式时不用动 `printf`。

`print` 不是编译器内建语句，而是 Prelude 里的普通函数，所以它有返回值（写出的字符数）、
也能出现在表达式位置（`let n = print("hi\n");` 是合法的）。不带格式串的 `print(value)`
是 `print("{}", value)` 的简写。

### `print` 的 `{}` 与 `{name}` 占位符

`print` 面向日常输出，模板里用 `{}` 或 `{name}`：

```tap
let name: String = "tap";
let count: i32 = 42;

print("{} rows from {}\n", count, name);   // 位置槽：按顺序消费实参
print("{count} rows from {name}\n");       // 具名槽：从作用域取同名变量
print("{} of {count}\n", count - 1);       // 混用
```

`{}` 按出现顺序消费一个实参；`{name}` **不占实参**，编译期直接在作用域里取同名变量。
具名槽能取到的是局部变量和函数参数，取不到模块常量。

每个占位符的值按类型转成文本：

| 值类型 | 转换方式 |
| --- | --- |
| `String` / `c_string` | 直接输出 |
| 整数 / 浮点 / `bool` / `char` | `as String`（`2.5` 不会补成 `2.500000`） |
| 实现了 `Display` 的 struct / enum | 调用 `to_string()` |
| 指针 / 数组 / 未实现 `Display` 的类型 | 编译错误 |

`{0}`、`{:?}` 这类写法不支持，报错会提示只接受 `{}` 和 `{name}`。

`{{` / `}}` 输出字面量花括号；单独的 `%`（后面不跟转换符）原样输出，所以 `"100% done"`
不用转义。模板**必须是字面量** —— 编译器要在编译期数出占位符、把对应值转成字符串；
运行时拼出来的串看不到内容，`{}` 和 `{name}` 都不会被替换。

这套规则对 `std.io` 的 `format(template, ...): String` 完全一致 —— 区别只在于结果是返回
一个 String 而不是写到标准输出。想把 `{}` 的输出收进字符串时用它，诊断文本里指向
`sprintf` 的地方也对应换成 `format`。

### Display 与自定义类型

`{}` 遇到具名类型（struct / enum）时，会查找 `to_string` 方法；找到就调用它，把返回的
字符串填进占位符。这个约定由 Prelude 的 `Display` trait 提供：

```text
pub trait Display {
    fn to_string(&self): String;
}
```

```tap
struct Point { x: i32, y: i32 }

impl Display for Point {
    fn to_string(&self): String {
        return "(" + (self.x as String) + ", " + (self.y as String) + ")";
    }
}

let p: Point = Point { x: 1, y: 2 };
print(p);               // (1, 2)
print("p={}\n", p);     // p=(1, 2)
```

`std.vec` 为 `Vec<T: Display>` 实现了 `to_string`，所以元素类型实现了 Display 的 Vec
也能直接打印：

```tap
let points: Vec<Point> = ...;
print(points);   // [(1, 2), (3, 4)]
```

边界：

- 内建标量、`bool`、`char`、`String` 由 `print` 自己处理，不需要也不能写
  `impl Display for i32`（parser 只接受具名类型作为 impl 目标）。
- `Option` / `Result` 是编译器内建的枚举，没有源码级 impl 入口，暂时不能直接打印。
- 因此 `Vec<i32>` 也不能直接打印：元素类型 `i32` 不满足 `Display`。先把元素转成
  String，或显式拼格式串。
- `print` 的改写发生在单态化阶段，所以 `to_string` 是泛型模板（`Vec<T>`、`Box<T>`）时
  也能正常实例化。
- `{}` 里直接写结构体字面量会报 `cannot resolve the receiver`：方法接收者要求可寻址，
  先绑定到变量再打印。

### `...` 与变参转发

`...` 声明变参，必须是参数列表的最后一项、前面至少有一个具名参数。多出来的实参按
**C 的默认实参提升规则**传递：

| 实参类型 | 传递时 |
| --- | --- |
| 位宽小于 32 的有符号整数（`i8` / `i16`） | 符号扩展成 `i32` |
| 位宽小于 32 的无符号整数（`u8` / `u16`）和 `bool` | 零扩展成 `i32`（`bool` 的 `i1` 变成 `0` / `1`） |
| `f32` | 提升成 `f64`，所以 `%f` 能直接吃 `f32` 变量 |
| `i32` 及以上整数、`f64`、指针 | 原样传递 |
| `String` | 提取 `data` 指针后传递，供 `%s` 使用 |
| `c_string` | 原样传递，供 C API 使用 |

`i64` 不提升，格式串要自己对齐（`%lld`）。`String` 本身是 `{data, length}`，但 C 变参
不认识这个结构，因此编译器只把 `data` 传给 `%s`。

**`extern` 函数**直接绑 C 的变参 ABI。**普通函数**也能声明变参，但函数体必须是
**一句纯转发** —— 实参按顺序正好是本函数的具名形参，末尾跟 `...`：

```text
extern fn printf(format: c_string, ...): i32;

fn log_line(prefix: String, ...): i32 {
    return printf(prefix, ...);
}
```

**转发的目标必须是一个真实的变参函数（extern）**：转发函数自己没有可供跳转的实体，所以不能
把另一个转发函数当目标（`return print(prefix, ...)` 会报 `undefined function`）。上面自己声明
一个 libc 的 `printf` 来转发是最常见的写法。

原因是 LLVM 没有「把当前函数的变参原样传给被调用者」这种指令，函数体里根本看不见那些
实参。编译器于是只接受这一种写法，并在编译期把对 `log_line` 的调用整个合并到目标函数
上，所以转发是**零开销**的。写成别的形态（比如 `return first + 1;`）会报：

```text
error: variadic function 'sum' must forward its arguments in a single call, ...
```

```text
import std.io;

fn main(): i32 {
    let name: String = "tap";
    let small: i8 = -3;
    io.printf("name=%s small=%d hex=%x\n", name, small, 255);
    // 同样的格式串语义，结果收进字符串而不是流。
    let text: String = io.sprintf("%d/%s", small, name);
    print("{}\n", text);
    // {} 风格：模板规则和 print 一样，只是把结果返回。
    let line: String = io.format("{} -> {}\n", name, small);
    print("{}", line);
    return 0;
}
```

`printf` / `sprintf` 收 C 风格 `%`，`format` 收 `{}` —— 和 Prelude 里 `print` 的分工完全对称：

| | 写出去 | 收进 String |
| --- | --- | --- |
| `{}` 模板 | `print`（Prelude，零导入） | `io.format` |
| C 风格 `%` | `io.printf` | `io.sprintf` |

`format` 的模板同样是**字面量**要求：`{}` 在编译期就要换成 `%s`、实参要转成 String，运行时
拼出来的串看不到内容，会直接报错并提示改用 `sprintf`。模板里出现 `%d` 这类 C 转换符也报错，
指向 `sprintf`。

覆盖用例见 [`printf.tp`](../tests/run-pass/stdlib/printf.tp)（各类型的提升结果，用 `io.printf`）和
[`print.tp`](../tests/run-pass/stdlib/print.tp)（`print` 的两种形态）；自己声明变参
`extern` 的写法见 [`variadic_extern.tp`](../tests/run-pass/types/variadic_extern.tp)，
自己写变参包装函数的写法见 [`variadic_forward.tp`](../tests/run-pass/types/variadic_forward.tp)。

64 位整数要自己挑对格式符：`i64` 用 `%lld`，`u64` 用 `%llu`。**不要用 `%ld` / `%lu`** ——
Windows 是 LLP64（`long` 只有 4 字节），同一份源码在 macOS/Linux 上打印正确，到 Windows 上
会静默截断成低 32 位（`18446744073709551615` 打成 `4294967295`）。格式串的语义完全由 libc
决定，编译器不做跨平台归一化，所以这条只能靠调用方保证。

`-lex` 和 `-parse` 只处理传入的源文件，不加载 Prelude —— 也就是说这两个模式下 `print`
只是个普通标识符，只有完整编译流程才会把它解析成 Prelude 里的函数。

Prelude 中的函数名会进入全局函数集合。用户源码不能重复定义同名函数，
否则编译器会报重复定义错误。

## Modules

非 Prelude 标准库模块需要显式导入。模块导入使用点分隔路径，默认名称空间为
最后一段模块名：

```text
import std.math;

fn main(): i32 {
    return math.square(5);
}
```

当前标准库模块：

| 模块 | 函数 | 说明 |
| --- | --- | --- |
| `std.random` | `random(maximum: i32): i32` | 返回 `[0, maximum)`，否则返回 `0`；底层走 Runtime 的 `__tap_random`（xorshift 伪随机，可预测），使用前需 `import std.random` |
| `std.random` | `secure_bytes(count: uint): Bytes` | 用操作系统密码学随机源填 `count` 个字节；取不到随机源时 assert 终止 |
| `std.random` | `secure_hex(count: uint): String` | `count` 字节安全随机数据的十六进制串（长度 `2 * count`），适合盐、会话令牌、随机文件名 |
| `std.random` | `secure_u64(): u64` | 一个安全随机的 64 位无符号整数 |
| `std.thread` | `sleep_ms(milliseconds: i32): i32` | 让当前线程休眠指定毫秒；成功返回 `0`，负数或系统错误返回 `-1`；底层走 Runtime 的 `__tap_sleep_ms`，使用前需 `import std.thread` |
| `std.time` | `now(): i64` / `now_millis(): i64` | 当前 Unix 时间戳（UTC，秒 / 毫秒） |
| `std.time` | `monotonic_millis(): i64` | 单调时钟毫秒数（起点未指定、只保证不回退），测耗时用 |
| `std.time` | `from_unix(seconds: i64): DateTime` / `to_unix(dt: DateTime): i64` | Unix 时间戳 ↔ UTC 日历字段 |
| `std.time` | `DateTime` | `year/month/day/hour/minute/second/weekday/yearday`，均为 `i32`；`weekday` 是 ISO（1=周一…7=周日） |
| `std.time` | `format(seconds): String` / `format_iso(seconds): String` / `format_millis(millis): String` | 格式化成 `YYYY-MM-DD HH:MM:SS`、`YYYY-MM-DDTHH:MM:SSZ`、`YYYY-MM-DD HH:MM:SS.mmm`（UTC） |
| `std.time` | `parse(text): Result<i64, String>` / `parse_millis(text): Result<i64, String>` | 解析 ISO 8601 风格文本到 Unix 秒 / 毫秒 |
| `std.time` | `is_leap_year(year): bool` / `days_in_month(year, month): i32` | 闰年判断 / 指定年月的天数（非法月份返回 `0`） |
| `std.env` | `argc(): i32` | 返回当前程序的命令行参数数量，包含程序路径自身 |
| `std.env` | `arg(index: i32): String` | 返回指定位置的命令行参数；越界时返回空字符串 |
| `std.env` | `args(): Vec<String>` | 返回全部命令行参数；用完要 `vec.free` |
| `std.env` | `var(name: String): String` | 返回指定环境变量的值；不存在时返回空字符串 |
| `std.env` | `varc(): i32` | 返回当前进程环境变量数量 |
| `std.env` | `vars(): Vec<String>` | 返回全部环境变量条目（`NAME=VALUE`）；用完要 `vec.free` |
| `std.math` | `PI: f64` | 圆周率常量，值为 `3.141592653589793` |
| `std.math` | `square<T>(value: T): T` | 返回平方值；`T` 由实参推断，也可显式写 `square<f64>(...)` |
| `std.math` | `abs<T>(value: T): T` | 返回绝对值；无符号类型原样返回 |
| `std.math` | `pow<T>(base: T, exponent: u32): T` | 整数次幂，快速幂；指数必须是非负整数 |
| `std.math` | `pow_f64(base: f64, exponent: f64): f64` | 浮点幂，指数可为小数或负数 |
| `std.memory` | `malloc<T>(size: uint): *T` | 分配指定字节数的堆内存 |
| `std.memory` | `realloc<T>(pointer: *T, size: uint): *T` | 调整已有堆内存大小 |
| `std.memory` | `free<T>(pointer: *T): i32` | 释放堆内存，成功返回 `0` |
| `std.memory` | `__tap_drop_elements<T>(data, length)` / `__tap_drop_ptr<T>(data, index)` | 编译器内建：逐元素 / 单槽位析构，供容器释放元素用（没有函数体） |
| `std.vec` | `Vec<T>` | 可扩容的泛型动态数组 |
| `std.vec` | `new<T>()/with_capacity<T>(capacity)` | 创建空动态数组 |
| `std.vec` | `len/capacity/reserve/push/get/set/clear` | 容量管理、追加、读写和清空元素（`set` / `clear` 会析构旧元素） |
| `std.vec` | `as_slice/as_mut_slice(vec): &[T] / &mut [T]` | 把全部元素借成切片（存活期间容器不能改写或扩容） |
| `std.vec` | `free<T>(vec): i32` | 逐个析构元素后释放内部缓冲区 |
| `std.hashmap` | `HashMap<V>` | String 键的哈希表（开放寻址 + 墓碑删除）；值要求 `Copy`（String、数字、bool、指针） |
| `std.hashmap` | `new<V>()/with_capacity<V>(expected)` | 创建空表；`with_capacity` 按预期元素数一次性把槽位备够 |
| `std.hashmap` | `insert(map, key, value): bool` / `remove(map, key): bool` | 插入或覆盖（键原本存在返回 `false`）/ 删除（键存在返回 `true`） |
| `std.hashmap` | `get_or(map, key, fallback): V` / `contains(map, key): bool` | 取值（键不存在返回 `fallback`，不 panic）/ 键是否存在 |
| `std.hashmap` | `len/is_empty/clear(map)` | 键值对数量 / 是否为空 / 清空（保留槽位） |
| `std.hashmap` | `keys(map): Vec<String>` | 全部键；顺序是槽位顺序（不排序也不是插入顺序），用完 `vec.free` |
| `std.hashmap` | `free<V>(map): i32` | 释放全部槽位；不写也会在离开作用域时自动回收（字段 `Vec` 的析构） |
| `std.hashset` | `HashSet` | String 键的哈希集合（去重） |
| `std.hashset` | `new()/with_capacity(expected)` | 创建空集合 |
| `std.hashset` | `insert(set, key): bool` / `remove(set, key): bool` / `contains(set, key): bool` | 加入（新元素返回 `true`）/ 删除（存在返回 `true`）/ 是否存在 |
| `std.hashset` | `len/is_empty/clear(set)` / `items(set): Vec<String>` | 元素数量 / 是否为空 / 清空 / 全部元素（槽位顺序，用完 `vec.free`） |
| `std.hashset` | `free(set): i32` | 释放全部槽位 |
| `std.bytes` | `Bytes` | 拥有型可变字节缓冲区，任意二进制数据（文件、管道、Socket、图像、协议） |
| `std.bytes` | `new()/with_capacity(capacity)` | 创建字节缓冲区 |
| `std.bytes` | `push/extend/get/set/clear` | 追加（单个字节 / `String`）、读写和清空字节 |
| `std.bytes` | `extend_slice(bytes, data: &[u8])` / `extend_bytes(bytes, other: &Bytes)` | 在末尾追加字节切片 / 另一个 `Bytes` 的全部内容（原样复制，可含 NUL） |
| `std.bytes` | `from_string(value): Bytes` / `from_slice(data: &[u8]): Bytes` | 复制文本 / 字节切片为独立字节缓冲区 |
| `std.bytes` | `find(bytes, needle: &Bytes): i64` / `find_slice(bytes, needle: &[u8]): i64` | 子串首次出现的字节偏移，找不到为 `-1`（空 needle 返回 `0`，按字节匹配） |
| `std.bytes` | `to_string(): String` | 复制有效字节为 Runtime 管理的字符串（不校验 UTF-8） |
| `std.bytes` | `to_string_validated(): Result<String, String>` | 转成字符串并校验 UTF-8，非法字节返回 `Err` |
| `std.bytes` | `to_hex(bytes: &Bytes): String` | 按小写十六进制编码全部有效字节（每字节两位，空输入得到空串） |
| `std.bytes` | `spare_capacity/spare_ptr/commit/as_ptr` | 外部写入（如 socket recv）和 C API 需要的指针与长度管理 |
| `std.bytes` | `as_slice/as_mut_slice(bytes): &[u8] / &mut [u8]` | 把有效字节借成切片（存活期间容器不能改写或扩容） |
| `String` | `as_bytes()` | 返回借自缓冲区的 `&[u8]` 切片（存活期间字符串不能被改写或搬走） |
| `String` | `len()` | 返回 UTF-8 原始字节长度 |
| `String` | `byte_at(index)` / `slice(start, end)` | 按字节读取和切片（`find` / `rfind` 也返回字节偏移） |
| `String` | `char_count()` | 返回 UTF-8 字符（Unicode 码点）数量 |
| `String` | `char_at(index)` / `char_slice(start, end)` | 按码点读取和切片，不会切出半个字符 |
| `String` | `is_valid_utf8()` | 整个串是否为合法 UTF-8 |
| `String` | `contains/starts_with/ends_with` | 子串判定，按字节匹配 |
| `String` | `find(needle)` / `rfind(needle)` | 子串首次 / 末次出现的字节偏移，找不到为 `-1` |
| `String` | `find_from(needle, offset): i64` | 从字节偏移 `offset` 开始向后查找，返回绝对偏移；找不到 / `offset` 为负或越界为 `-1` |
| `String` | `trim()` / `trim_start()` / `trim_end()` | 去掉 ASCII 空白 |
| `String` | `replace(from, to)` / `repeat(count)` / `reverse()` | 替换、重复、按码点反转 |
| `String` | `to_upper_ascii()` / `to_lower_ascii()` | ASCII 大小写转换，其他字节原样保留 |
| `std.string` | `split(text, separator): Vec<String>` / `split_whitespace(text): Vec<String>` / `lines(text): Vec<String>` | 文本切分：保留空段的按分隔符切分、按空白切分、按行切分（支持 CRLF） |
| `std.string` | `join(parts: &Vec<String>, separator: String): String` | 把若干段用分隔符拼回一个字符串 |
| `std.string` | `equals_ignore_case(left, right): bool` | ASCII 大小写不敏感比较：只折叠 `A-Z` / `a-z`，其他字节逐字节比较 |
| `std.string` | `url_decode(value): String` | URL 解码：`%XX` 还原成字节、`+` 还原成空格；坏的 `%` 转义原样保留 |
| `std.string` | `url_encode(value): String` | URL 编码（RFC 3986）：只放过 `A-Z a-z 0-9 - . _ ~`，其余字节写成 `%XX`（大写），空格写成 `%20` |
| `std.string` | `url_encode_form(value): String` | 表单式 URL 编码：同 `url_encode`，但空格写成 `+`，和 `url_decode` 严格配对 |
| `std.base64` | `encode(data: &Bytes): String` | Base64 编码（RFC 4648 标准字母表 `+` `/`，带 `=` 填充，不折行）；空缓冲区编码成空串 |
| `std.base64` | `encode_text(text: String): String` | 按 UTF-8 字节编码文本 |
| `std.base64` | `decode(text: String): Result<Bytes, String>` | Base64 解码：忽略 ASCII 空白，填充可省略，末尾多余填充位不校验；非法字符、填充位置/数量不对、落单字符返回 `Err` |
| `std.sha256` | `hash(data: &Bytes): String` / `hash_text(text: String): String` | SHA-256 摘要，64 位小写十六进制 |
| `std.sha256` | `digest(data: &Bytes): Bytes` / `digest_text(text: String): Bytes` | SHA-256 原始 32 字节摘要 |
| `std.sha256` | `hmac(key: &Bytes, message: &Bytes): Bytes` | HMAC-SHA256（RFC 2104）原始 32 字节认证标签 |
| `std.sha256` | `hmac_hex(key: &Bytes, message: &Bytes): String` / `hmac_text(key: String, message: String): String` | HMAC-SHA256 认证标签，64 位小写十六进制 |
| `std.string_builder` | `StringBuilder` | 基于 `Bytes` 的可增量字符串构建器 |
| `std.string_builder` | `append<T>/append_byte/clear(builder: &mut StringBuilder, ...)` | 追加字符串或可转换为字符串的值并复用容量 |
| `std.string_builder` | `to_string(builder: &StringBuilder): String` / `len(builder: &StringBuilder): uint` | 获取与后续 Builder 修改无关的字符串快照、已写字节数 |
| `std.parse` | `parse_i64(text: String): Result<i64, String>` | 解析十进制整数，失败返回 `Err` |
| `std.parse` | `parse_u64(text: String): Result<u64, String>` | 解析无符号十进制整数，失败返回 `Err` |
| `std.parse` | `parse_i128(text: String): Result<i128, String>` | 解析十进制 128 位有符号整数，失败返回 `Err` |
| `std.parse` | `parse_u128(text: String): Result<u128, String>` | 解析十进制 128 位无符号整数，失败返回 `Err` |
| `std.parse` | `parse_bool(text: String): Result<bool, String>` | 解析布尔文本（`true` / `false` / `1` / `0`），失败返回 `Err` |
| `std.parse` | `parse_f64(text: String): Result<f64, String>` | 解析十进制浮点，失败返回 `Err` |
| `std.parse` | `format_i64(value: i64): String` | 把整数格式化为十进制字符串 |
| `std.parse` | `format_f64(value: f64): String` | 把浮点数格式化为最短可往返的十进制字符串 |
| `std.json` | `escape(text: String): String` | 转义为 JSON 字符串内容，不含两侧引号 |
| `std.json` | `escape_quoted(text: String): String` | 转义并补上两侧引号，结果可直接放进 JSON |
| `std.json` | `append_escaped(builder: &mut StringBuilder, text)` | 把转义结果追加进构建器，不含两侧引号 |
| `std.json` | `append_quoted(builder: &mut StringBuilder, text)` | 追加转义结果并补上两侧引号 |
| `std.json` | `unescape(text: String): Result<String, String>` | 反转义 JSON 字符串内容，非法转义返回 `Err` |
| `std.json` | `parse(text: String): Result<Document, String>` | 解析 JSON 文本；失败返回 `"<原因> at offset <字节偏移>"` |
| `std.json` | `Document` | 解析结果；`root` 是根节点下标，节点用下标（`i64`）互相引用，用下面的函数读取 |
| `std.json` | `kind(doc, node): i32` / `is_null(doc, node): bool` | 节点种类（`KIND_NULL`…`KIND_OBJECT`，无效下标返回 `-1`）/ 是否 JSON null |
| `std.json` | `as_string` / `as_i64` / `as_f64` / `as_bool`(doc, node): `Result<T, String>` | 按类型取值；种类不符、下标无效或数字转换失败返回 `Err` |
| `std.json` | `get(doc, node, key): i64` / `at(doc, node, index): i64` | 对象的键 / 数组的下标取节点下标；没有返回 `-1`（重复键取最后一个） |
| `std.json` | `len(doc, node): uint` / `key_at(doc, node, index): String` / `member_value(doc, node, index): i64` | 数组元素数或对象成员数（标量返回 `0`）/ 对象第 index 个键 / 第 index 个成员的值下标 |
| `std.json` | `free(doc: Document): i32` | 释放文档的四张表；不写也会在离开作用域时自动回收 |
| `std.json` | `builder(): Builder` | 创建流式 JSON 构建器 |
| `std.json` | `begin_object` / `end_object` / `begin_array` / `end_array`(builder) | 开 / 关容器；逗号自动补，`begin` / `end` 不配对时 assert |
| `std.json` | `key(builder, name)` | 写对象键（自动转义）；后面必须跟一个值 |
| `std.json` | `string` / `number_i64` / `number_f64` / `boolean` / `null_value`(builder, ...) | 写各种值；字符串自动转义，`number_f64` 遇到 NaN / 无穷会 assert |
| `std.json` | `to_string(builder: &Builder): String` | 取文本快照；还有容器没闭合时 assert |
| `std.fs` | `File` | 已打开文件的句柄（`handle` 是不透明指针） |
| `std.fs` | `open(path, mode): File` | 打开文件；`mode` 与 C 的 `fopen` 一致，务必带 `b`（`rb` / `wb` / `ab`） |
| `std.fs` | `is_open(file: &File): bool` | 句柄是否有效；已关闭或打开失败时返回 `false` |
| `std.fs` | `read(file: &File, count): String` | 读取最多 `count` 个字节；到末尾或失败返回空字符串 |
| `std.fs` | `write(file: &File, data): i64` | 写入 `data` 的全部字节，返回写入数；失败返回 `-1` |
| `std.fs` | `read_bytes(file: &File, count): Bytes` | 读取最多 `count` 个字节，返回新 `Bytes`；到末尾或失败返回空缓冲区 |
| `std.fs` | `read_into(file: &File, buffer: &mut Bytes): i64` | 读取并**追加**到 `Bytes` 末尾，容量满时按倍数扩容；`0` 表示到末尾或失败，`-1` 句柄无效 |
| `std.fs` | `write_bytes(file: &File, data: &Bytes): i64` | 写入 `Bytes` 的全部字节，返回写入数；失败返回 `-1` |
| `std.fs` | `read_all(file: &File): String` | 读到末尾，把剩余内容拼成一个字符串 |
| `std.fs` | `read_all_bytes(file: &File): Bytes` | 读到末尾，把剩余内容收进一个 `Bytes` |
| `std.fs` | `eof(file: &File): bool` | 是否已经读到文件末尾 |
| `std.fs` | `close(file: &mut File): i32` | 关闭文件并把句柄置空，成功返回 `0` |
| `std.fs` | `remove(path): i32` | 删除文件，成功返回 `0` |
| `std.fs` | `read_text(path): Result<String, String>` | 整个文件读成字符串，打不开返回 `Err` |
| `std.fs` | `read_dir(path): Result<Vec<String>, String>` | 列出目录条目名，不含 `.` / `..`，**按名字排序**；打不开返回 `Err` |
| `std.fs` | `is_dir(path): bool` | 路径是不是目录 |
| `std.fs` | `open_dir` / `is_dir_open(&Dir)` / `next_entry(&mut Dir)` / `close_dir(&mut Dir)` | 目录遍历的流式版本 |
| `std.fs` | `drop(directory: &mut Dir): i32` | `Dir` 的析构入口，离开作用域时由编译器调用（转发 `close_dir`） |
| `std.fs` | `live_dir_count(): uint` | 诊断用：Runtime 里还开着的目录数量 |
| `std.fs` | `make_dir(path): i32` | 建目录（已存在且是目录算成功）；同名路径是普通文件时返回 `-1` |
| `std.fs` | `make_dir_all(path): i32` | 递归建目录：缺的中间层级一起补上，已存在的跳过；`""`、被普通文件挡住、无权限都返回 `-1` |
| `std.fs` | `is_symlink(path): bool` | 路径是不是符号链接（Windows 上含目录联接），不跟随链接本身 |
| `std.fs` | `symlink(target, link_path): i32` | 建符号链接；Windows 需开发者模式 |
| `std.fs` | `remove_entry(path): i32` | 删除文件或空目录 |
| `std.fs` | `remove_dir_all(path): i32` | 递归删除目录树（含只读文件/目录）；符号链接只删链接本身；路径不存在或有一项删不掉返回 `-1` |
| `std.fs` | `make_writable(path): i32` | 去掉只读属性；递归删目录树前用（Git for Windows 把 `.git/objects` 设成只读） |
| `std.fs` | `write_text(path, data): i64` | 覆盖写入，返回写入字节数；打不开返回 `-1` |
| `std.fs` | `append_text(path, data): i64` | 追加到末尾，返回写入字节数；打不开返回 `-1` |
| `std.fs` | `read_binary(path): Result<Bytes, String>` | 整个文件读成 `Bytes`，打不开返回 `Err` |
| `std.fs` | `write_binary(path, data: &Bytes): i64` | 覆盖写入 `Bytes`，返回写入字节数；打不开返回 `-1` |
| `std.fs` | `append_binary(path, data: &Bytes): i64` | 追加 `Bytes` 到末尾，返回写入字节数；打不开返回 `-1` |
| `std.fs` | `exists(path): bool` | 能否以只读方式打开；不存在或无权限返回 `false` |
| `std.io` | `printf(format, ...): i32` | 格式化输出到标准输出，格式串语义同 libc `printf`；返回写出的字符数 |
| `std.io` | `sprintf(format, ...): String` | 格式化到字符串并返回，格式串语义同 `printf`；结果不输出 |
| `std.io` | `format(template, ...): String` | `{}` 风格格式化到字符串，模板规则同 `print`；结果不输出 |
| `std.io` | `eprintf(format, ...): i32` | 格式化输出到标准错误，格式串语义同 `printf`；返回写出的字符数 |
| `std.io` | `read_key(): i32` | 非阻塞读取真实键值；无按键或 stdin 不是终端时返回 `-1` |
| `std.io` | `clear_screen(): i32` | 清空终端并将光标移动到左上角；成功返回 `0` |
| `std.net` | `Socket` | TCP 套接字句柄；`fd` 小于 `0` 表示已关闭或创建失败 |
| `std.net` | `parse_ipv4(host): Result<[u8; 4], String>` | 解析 `a.b.c.d` 字面量；不做 DNS，格式非法返回 `Err` |
| `std.net` | `build_address(host, port): Result<[u8; 16], String>` | 构造 16 字节 `sockaddr_in`，端口按大端拆字节 |
| `std.net` | `listen_on(host, port, backlog): Result<Socket, String>` | 创建、绑定并监听；`port` 传 `0` 由内核分配 |
| `std.net` | `connect_to(host, port): Result<Socket, String>` | 阻塞连接服务器，失败返回 `Err` |
| `std.net` | `accept_from(server): Result<Socket, String>` | 取一个已完成握手的连接，阻塞等待 |
| `std.net` | `local_port(socket): u16` | 返回实际绑定的端口；句柄无效或查询失败返回 `0` |
| `std.net` | `receive(socket, buffer, capacity): i64` | 收数据写入调用方的缓冲区；`0` 表示对端关闭，`-1` 出错 |
| `std.net` | `receive_into(socket, buffer: &mut Bytes): i64` | 收数据并**追加**到 `Bytes` 末尾，按需扩容；返回值语义同 `receive` |
| `std.net` | `send_text(socket, data): i64` | 发送字符串，返回实际发出的字节数 |
| `std.net` | `send_bytes(socket, data: &Bytes): i64` | 发送 `Bytes` 里的全部字节；和 `receive_into` 配对 |
| `std.net` | `close_socket(socket: &mut Socket): i32` | 关闭并把 `fd` 置成 `-1`，成功返回 `0` |
| `std.net` | `drop(socket: &mut Socket): i32` | `Socket` 的析构入口，离开作用域时由编译器调用（转发 `close_socket`） |
| `std.net` | `live_socket_count(): uint` | 诊断用：Runtime 里还开着的套接字数量 |
| `std.net` | `is_open(socket: &Socket): bool` | 句柄是否有效；创建失败或关闭后返回 `false` |
| `std.net` | `AF_INET` / `SOCK_STREAM` / `ADDRESS_LENGTH` | 地址族、套接字类型常量和 `sockaddr_in` 长度 |
| `std.sys` | `system(command: String): i32` | 通过 shell 执行命令；成功返回 `0`，否则返回非零 wait status |
| `std.sys` | `popen(command, mode): *i8` | 打开命令管道；`mode` 使用 `"r"` 或 `"w"`，失败返回空指针 |
| `std.sys` | `read_stream(stream, count): String` | 从 `popen` 管道读取最多 `count` 字节；到末尾返回空字符串 |
| `std.sys` | `pclose(stream): i32` | 关闭管道并等待子进程，返回 wait status |
| `std.sys` | `exit_code(status): i32` | 从 `system` / `pclose` 状态中取退出码；被信号终止或状态无效时返回 `-1` |
| `std.sys` | `was_signaled(status): bool` | 判断进程是否被信号终止；Windows 始终返回 `false` |
| `std.sys` | `is_open(stream): bool` | 判断管道句柄是否为非空指针 |
| `std.sys` | `capture(command): String` | 执行命令并捕获标准输出；单次最多读取 1 MiB |
| `std.sys` | `is_windows(): bool` | 当前平台是不是 Windows（tap 没有条件编译，平台分支只能运行时判断） |
| `std.process` | `Command` / `Output` / `OutputBytes` | 子进程描述符（程序名、参数表、环境变量、工作目录）与捕获结果（`status` / `stdout` / `stderr`；`OutputBytes` 的输出是 `Bytes`） |
| `std.process` | `new(program): Command` | 构造；`program` 按 `PATH` 查找（execvp 语义），不经过 shell |
| `std.process` | `arg(cmd, value)` / `args(cmd, values)` | 追加一个参数 / 一组参数（`Vec<String>`），逐项传给系统 API |
| `std.process` | `env(cmd, key, value)` | 设置环境变量（覆盖已有值，父进程其余变量保留） |
| `std.process` | `current_dir(cmd, path)` | 子进程的工作目录；相对路径按当前目录解析，两平台一致 |
| `std.process` | `output(cmd): Result<Output, String>` | 执行并等待，分别捕获 stdout / stderr；命令不存在返回 `Ok` 且 `status` 为 `127` |
| `std.process` | `output_bytes(cmd): Result<OutputBytes, String>` | 同 `output`，但 stdout / stderr 是原始 `Bytes`（含 NUL 或非法 UTF-8 不丢数据） |
| `std.process` | `status_inherit(cmd): Result<i32, String>` | 执行并等待，继承标准流以实时显示子进程输出，返回退出码 |
| `std.process` | `status(cmd): Result<i32, String>` | 执行并等待，丢弃输出，只返回退出码 |

`std.random` 示例：

```text
import std.random;         // 也可以 import std.random.*; 或 import std.random.random;
                           // 那样就能按裸名 random(100) 调用，不用模块前缀。
fn main(): i32 {
    // random 已不在 Prelude，必须显式导入。
    let value: i32 = random.random(100);
    print("{}\n", value);
    return 0;
}
```

`std.thread` 示例：

```text
import std.thread;           // 也可以 import std.thread.*; 或 import std.thread.sleep_ms;
                             // 那样就能按裸名 sleep_ms(16) 调用。
fn main(): i32 {
    // sleep_ms 已不在 Prelude，必须显式导入。
    print("{}\n", thread.sleep_ms(16));
    return 0;
}
```

`std.env` 示例：

```text
import std.env as env;
import std.vec as vec;
import std.vec.Vec;

fn main(): i32 {
    let values: Vec<String> = env.args();
    print("{}\n", env.argc());
    print("{}\n", values.get(1));
    print("{}\n", env.var("PATH"));

    let entries: Vec<String> = env.vars();
    print("{}\n", entries.get(0));

    // 容器在堆上，用完要自己释放。
    vec.free(values);
    vec.free(entries);
    return 0;
}
```

使用 `run` 传递被编译程序的参数时，用 `--` 分隔编译器参数和程序参数：

```sh
tap run app.tp -- alpha beta
```

`std.memory` 示例：

```text
import std.memory as memory;

fn main(): i32 {
    // 显式指定 T 为 String。
    let values: *String = memory.malloc<String>(16);
    values[0] = "hello";
    values = memory.realloc(values, 32);
    values[1] = "tap";

    // 根据变量的 *i32 类型推断 T。
    let numbers: *i32 = memory.malloc(8);

    memory.free(values);
    return memory.free(numbers);
}
```

泛型类型实参直接写在函数名后的尖括号中，不使用 `::`。`malloc` 可以通过
`memory.malloc<i32>(8)` 显式指定元素类型，也可以根据变量声明中的 `*i32` 推断类型。
`realloc` 和 `free` 会从传入的指针推断类型。分配大小和扩容大小的单位都是字节，调用方需要
按元素大小正确计算容量；释放后不能继续访问原指针。

`std.vec` 示例：

```text
import std.vec as vec;
import std.vec.Vec;

fn main(): i32 {
    let values: Vec<i32> = vec.new();
    values.push(10);
    values.push(20);
    values.set(1, 22);
    print("{} {}\n", values.len(), values.get(1));
    return values.free();
}
```

`Vec<T>` 的 `len` 和 `capacity` 使用 `uint`，索引也使用 `uint`。`get()` 和 `set()` 会在
索引越界时终止程序。`clear()` 把长度归零、保留容量，并析构所有元素；`free()` 先逐个
析构元素，再释放自己的缓冲区。

构造也可以写成关联函数形态 `Vec.new<T>()`（和自由函数 `vec.new<T>()` 等价，泛型实参可以
显式写，也可以由变量声明的目标类型推断）：

```text
let a: Vec<i32> = Vec.new();      // 目标类型推 T = i32
let b = Vec.new<String>();        // 显式泛型实参
```

「析构元素」是按元素类型展开的：元素是 `String` 就减引用计数，是内层 `Vec` 就释放它的
缓冲区，是自定义结构就按字段递归。所以 `Vec<Vec<i32>>` / `Vec<String>` / `Vec<Row>` 都
能一路放到底，不需要手写循环。`set()` 覆写旧元素前同样先析构旧值。

`get()` 按值返回元素，所以要求 `T: Copy`：标量、`String`、只由 Copy 字段拼成的聚合
都可以，实现了 `Drop` 的类型（`Vec` / `File` / `Socket` ……）不行。方法形态（`v.get(0)`）和
自由函数形态（`vec.get(&v, 0)`）都查同一条约束 —— 拷一份出来就是两份都
认为自己拥有同一块资源，运行时 double free。要读这类元素用 `get_ref()`：

```text
let outer: Vec<Vec<i32>> = vec.new<Vec<i32>>();
let inner: &Vec<i32> = outer.get_ref(0);       // 合法
let copy: Vec<i32> = outer.get(0);             // error: type 'Vec<i32>' is not Copy ...
```

**读操作接收 `&Vec<T>`，写操作接收 `&mut Vec<T>`**：

| 函数 | 接收者 | 说明 |
| --- | --- | --- |
| `len` / `capacity` | `&Vec<T>` | 只读 |
| `get` | `&Vec<T>` | 返回元素副本 |
| `get_ref` | `&Vec<T>` | 返回 `&T`，不拷贝 |
| `as_slice` | `&Vec<T>` | 返回借自缓冲区的 `&[T]` 切片 |
| `as_mut_slice` | `&mut Vec<T>` | 返回 `&mut [T]` 切片，可改元素 |
| `push` / `set` / `clear` / `reserve` | `&mut Vec<T>` | 就地修改，不返回新结构体 |
| `free` | `Vec<T>`（按值） | 用完即弃 |

`get_ref` 拿到的引用会让整个容器在它存活期间不能再改 —— 扩容会重新分配缓冲区，
旧引用立刻悬垂，这条规则正是拦这个的：

```text
let held: &i32 = values.get_ref(0);
values.push(1);      // error: 'values' is already borrowed, so it cannot be borrowed mutably
```

字符串动态数组直接用 `Vec<String>`：

```text
import std.vec as vec;
import std.vec.Vec;

fn main(): i32 {
    let values: Vec<String> = vec.new();
    values.push("hello");
    values.push("tap");

    print("{}\n", values.len());
    print("{} {}\n", values.get(0), values.get(1));

    values.free();
    return 0;
}
```

`Vec` 实现了 `Drop`（拥有缓冲区）：写操作收 `&mut`，直接改调用方那个容器，不需要写回；按值传参
（比如 `vec.free(v)`）等于把缓冲区交出去，之后 `v` 不能再用 —— 编译器会拦住「两份都
free」这种 double free。`free` 只还缓冲区，不会清空原结构体字段。

`std.hashmap` 示例（String 键，值要求 `Copy`）：

```text
import std.hashmap.{self as hm, HashMap};

fn main(): i32 {
    let headers: HashMap<String> = hm.new();
    hm.insert(&mut headers, "host", "example.com");
    hm.insert(&mut headers, "accept", "text/plain");

    print("{}\n", headers.len());
    print("{}\n", headers.get_or("host", ""));     // 没有这个键时给 ""
    print("{}\n", headers.contains("accept"));
    headers.remove("accept");                        // 方法形式和 hm.remove(&mut headers, ...) 等价

    hm.free(headers);
    return 0;
}
```

设计上的三条约束：

- **键固定为 `String`**。tap 的 `impl` 只能写给具名类型，内置的 `String` 没法实现
  `Hash` / `Eq` trait，所以没有 `HashMap<K: Hash + Eq, V>` 这种完全泛型的写法；HTTP
  头、查询参数、cookie、配置项这些实际场景都是 String 键，先固定它。
- **值要求 `V: Copy`**（String、数字、bool、指针都行）。取出是按值拷贝，和 `Vec.get`
  同一个口径；`Vec` / `File` 这类拥有资源的类型不能当值。
- **没有 Option，所以取值用 `get_or(map, key, fallback)`**：键不在时返回 `fallback`，
  不 panic；先用 `contains` 判断也行。`insert` 返回「是否新键」，`remove` 返回「是否
  真的删掉了」，都可以直接当布尔口径用。

实现是**开放寻址（线性探测）+ 墓碑删除**，槽位数始终是 2 的幂（`new` 从 16 起，
`with_capacity` 按预期元素数向上取整），`used * 4 >= 槽位 * 3`（负载 3/4）时槽位翻倍
并重建，墓碑在这一步清掉。`keys()` / `items()` 返回的是槽位顺序，不保证插入顺序，
也不排序。`HashMap<V>` / `HashSet` 没有自己的 `impl Drop` —— 槽位字段是 `Vec<...>`，
离开作用域时由它的析构把缓冲区还掉，显式 `free` 和自动析构都不漏。

`std.hashset` 是 `HashMap<String → bool>` 的薄包装：`insert` / `remove` / `contains` /
`len` / `is_empty` / `clear` / `items(set): Vec<String>` / `free`。

`std.bytes` 示例：

```text
import std.bytes as bytes;
import std.bytes.Bytes;

fn main(): i32 {
    let buffer: Bytes = bytes.with_capacity(4);
    buffer.extend("hello");
    buffer.push(33);
    print("{}\n", buffer.to_string());
    return buffer.free();
}
```

`Bytes` 容量不足时按倍数扩容。`clear()` 只将长度置零并保留容量；
`from_slice` / `extend_slice` / `extend_bytes` 接收任意字节（可含 NUL / 非 UTF-8），
`find` / `find_slice` 按字节查找、返回 `i64` 偏移（找不到 `-1`，空 needle `0`），与
`String.find` 的口径一致；
`free()` 后不能继续访问容器。`to_string()` 会复制当前字节，因此之后清空或修改
`Bytes` 不会改变已返回的字符串。`to_string()` 按 `Bytes.len` 复制内容，所以包含 `0`
字节的缓冲区也能转换；但用 C 风格 `%s` 输出时仍会在第一个 NUL 处停止。

`Bytes` 不假设内容是文本：它没有 `char_at` / `is_valid_utf8` 这类字符方法。需要当文本
用时显式转换，`to_string_validated()` 会校验 UTF-8 并在非法时返回 `Err`。外部写入
（如 `net.receive_into`）走 `spare_capacity()` / `spare_ptr()` / `commit()`，给 C API
的裸缓冲区走 `as_ptr()`。`as_slice()` / `as_mut_slice()` 把有效字节借成 `&[u8]` /
`&mut [u8]` 切片，切片存活期间容器不能被改写或扩容。

`std.string_builder` 示例：

```text
import std.string_builder as builder;
import std.string_builder.StringBuilder;

fn main(): i32 {
    let output: StringBuilder = builder.new();
    output.append("{\"name\":\"");
    output.append("tap");
    output.append("\"}");
    print("{}\n", output.to_string());
    return output.free();
}
```

`StringBuilder` 内部使用 `Bytes`，接口和 `Vec` / `Bytes` 一样分读写：
`append()` / `append_byte()` / `clear()` 收 `&mut StringBuilder`，**写完不用再赋回变量**；
`len()` / `to_string()` 收 `&StringBuilder`。泛型 `append<T>()` 会把整数、浮点数和 bool
转成文本后追加，`to_string()` 返回独立快照。`free()` 仍然按值收 —— 它把内部缓冲区交还给
分配器，之后这个构建器不该再被使用。

`std.parse` 示例：

```text
import std.parse;

fn main(): i32 {
    let parsed: Result<i64, String> = parse.parse_i64("-456");
    print("value={} text={}\n",
        unwrap_or(parsed, 0), parse.format_i64(unwrap_or(parsed, 0)));

    let ratio: Result<f64, String> = parse.parse_f64("1.5e-3");
    print("ratio={}\n", unwrap_or(ratio, 0.0));

    let flag: Result<bool, String> = parse.parse_bool("true");
    print("flag={}\n", unwrap_or(flag, false));

    // format_f64 取最短的、能往返的表示，不补齐到固定小数位。
    let tenth: Result<f64, String> = parse.parse_f64("0.1");
    print("text={}\n", parse.format_f64(unwrap_or(tenth, 0.0)));
    return 0;
}
```

文本转数值统一走 `std.parse`，编译器不再提供 `String` 到整数 / bool / 浮点的 `as` 转换
（`as` 没有错误通道，解析失败只能由 `Result` 表达）。`parse_i64` 接受可选正负号，
`parse_u64` 只接受无符号十进制（可选前导 `+`），`parse_i128` / `parse_u128` 覆盖完整的
128 位范围，`parse_bool` 接受 `true` / `false` / `1` / `0`，
`parse_f64` 额外接受小数部分和 `e` / `E` 指数。这几个解析函数都要求整个输入被完整消费：
空串、只有符号、含有非数字字符或末尾有多余字符时返回 `Err`，错误信息说明原因；整数超出
对应类型（`i64` / `u64` / `i128` / `u128`）的范围也返回 `Err`，不会回绕。浮点的数字要求
与 C 的 `strtod` 一致，整数部分和小数部分至少一侧要有数字，因此 `.5` 和 `1.` 都合法；
结果溢出到 `±inf`（或中间产生 NaN）时返回 `Err`，下溢到 `0` 则视为合法结果。

不想处理分支时用 `result.unwrap_or` 给个兜底值：

```text
let parsed: Result<i64, String> = parse.parse_i64(text);
print("{}\n", unwrap_or(parsed, 0));
```

`format_f64` 取最短的、能往返的表示：`0.1` 输出 `0.1`，圆周率输出 `3.141592653589793`，
极大或极小的值用指数形式。它不提供定点位数、宽度或对齐控制。`inf` / `-inf` / `nan` 直接
输出字面文本——JSON 没有这三种写法，需要写出 JSON 的调用方要自行处理。NaN 的符号位会被
丢弃（各平台默认 NaN 的符号不一致），正负都输出 `nan`。

注意 tap 的浮点字面量默认是 `f32`（见[数据类型](data-types.md#标量类型)），所以
`format_f64(0.1)` 会先把 `0.1` 按 `f32` 取近似、再放宽到 `f64`，输出
`0.10000000149011612`。要拿到 `f64` 精度的输入，用 `f64` 类型的变量、运算结果，或者
`parse.parse_f64("0.1")` 的 `value`。

`std.json` 示例：

```text
import std.json;
import std.string_builder as sb;
import std.string_builder.StringBuilder;

fn main(): i32 {
    // 输出：转义并补上两侧引号，结果可以直接放进 JSON
    print("{}\n", json.escape_quoted("say \"hi\"\n"));

    // 增量拼接时用 append_quoted，省掉每段字符串的临时对象
    let out: StringBuilder = sb.new();
    json.append_quoted(&mut out, "key");
    out.append(":");
    json.append_quoted(&mut out, "va\\lue");
    print("{}\n", out.to_string());

    // 输入：反转义，非法转义序列通过 ok 报告
    let decoded: Result<String, String> = json.unescape("a\\u0041\\uD83D\\uDE00b");
    // 字段访问要先绑定到变量，不能在字段链上直接调方法。
    let text: String = unwrap_or(decoded, "");
    print("len={}\n", text.len());
    return 0;
}
```

输出侧转义 `"`、`\` 以及所有小于 `0x20` 的字符：`\b` `\f` `\n` `\r` `\t` 用短形式，其余控制
字符写成 `\u00XX`。`0x7F` 及以上不是控制字符，按 UTF-8 字节原样透传。

输入侧识别 `\"` `\\` `\/` `\b` `\f` `\n` `\r` `\t` 和 `\uXXXX`。相邻的高/低代理对会合成一个
码点再按 UTF-8 编码；孤立代理、被截断的 `\uXXXX`、未知转义和结尾的裸反斜杠都让 `ok` 为
`false`，此时 `text` 是出错前已经解出的部分。

`escape` 和 `unescape` 都不含两侧引号——引号由 `escape_quoted` / `append_quoted` 补上。

### JSON 文档解析与构建

`std.json` 还带一个只读文档解析器（`parse` / `Document`）和一个流式构建器（`builder` / `Builder`），
都是纯 tap 实现，不新增 Runtime ABI。

解析示例：

```text
import std.json as json;

fn main(): i32 {
    let parsed: Result<json.Document, String> =
        json.parse("{\"name\":\"tap\",\"tags\":[\"a\",\"b\"],\"ok\":true}");

    match (parsed) {
        Result.Ok(doc) => {
            let root: i64 = doc.root;
            let name: String = unwrap_or(json.as_string(&doc, json.get(&doc, root, "name")), "");
            let tags: i64 = json.get(&doc, root, "tags");
            print("{} {} {}\n", name, json.len(&doc, tags), json.kind(&doc, tags));
            json.free(doc);
        }
        Result.Err(message) => {
            print("bad json: {}\n", message);
        }
    }
    return 0;
}
```

构建示例（逗号、引号、转义自动补）：

```text
import std.json as json;

fn main(): i32 {
    let b: json.Builder = json.builder();
    b.begin_object();
    b.key("name"); b.string("tap");
    b.key("tags"); b.begin_array(); b.string("a"); b.string("b"); b.end_array();
    b.key("count"); b.number_i64(2);
    b.key("none"); b.null_value();
    b.end_object();
    print("{}\n", json.to_string(&b));
    return 0;
}
```

**`Document` 的形状**。节点存在一张扁平表里，`parse` 返回节点下标（`i64`）而不是嵌套对象；
`Document.root` 是根节点下标，其余字段是内部存储，通过上面的函数读取。

- **没有 Option**：容器查找用 `-1` 表示「没有」——`get`（键不存在）、`at`（越界或不是数组）、
  `member_value`（越界或不是对象）都返回 `-1`；`key_at` 返回空串；`kind` 对无效下标返回 `-1`，
  `len` 对非容器返回 `0`。这些函数拿到的下标无效时不崩，照常走「没有」的分支。
- 类型取值走 `Result`：`as_string` / `as_i64` / `as_f64` / `as_bool` 在种类不符（或下标无效、
  数字转换失败）时返回 `Err("expected string, found number")` 这样的原因，不会 panic。
- **数字保留原文**：`1.0` 不会变成 `1`，超长整数不丢位数，指数写法原样留着。`as_i64` 只接受
  纯整数写法（`1.0`、`1e3` 返回 `Err`），`as_f64` 接受 JSON 的全部数字写法。
- **字符串**按 `unescape` 的规则解码进文档自己的表（含 `\uXXXX` 代理对），文档不引用输入文本；
  非 ASCII 字节原样透传，不校验 UTF-8。
- 对象的成员按输入顺序全部保留：重复键都在（`len` 计入、`key_at` / `member_value` 能看到每一个），
  `get` 取**最后一个**——和常见 JSON 实现「后者覆盖前者」的读法一致。

**严格程度**：按 RFC 8259 校验——不接受注释、尾随逗号、单引号字符串、`NaN` / `Infinity`、
前导零（`01`）或前导 `+`、未转义的控制字符，也不跳过 UTF-8 BOM。整段文本只允许一个顶层值，
前后可以有空格 / `\t` / `\r` / `\n`。嵌套上限是 `json.MAX_DEPTH`（128 层），超过报
`nesting too deep`——解析是递归下降，不设上限时几 KB 的 `[[[[...` 就能把调用栈撑爆。
错误信息统一是 `"<原因> at offset <字节偏移>"`，偏移是出错字符在输入里的下标，例如
`unexpected character '}' at offset 5`、`trailing comma in array at offset 3`、
`invalid string escape: unknown escape sequence at offset 0`。

**回收**：`Document` 的四张表都是 `Vec`，不写 `json.free(doc)` 也会在离开作用域时自动析构；
`free` 只是给「想马上还回去」的场合用。

**构建器**是流式的，按调用顺序直接写出文本，只有一层容器栈（`Vec<Frame>`）：

- `begin_object` / `end_object`、`begin_array` / `end_array` 成对调用；数组元素和对象成员的
  逗号自动补，字符串的引号和转义自动做（和 `escape_quoted` 同一套规则）。
- 对象里先 `key(name)` 再写一个值；连续两个 key、数组里调 `key`、对象里没写 key 就写值、
  容器没关就 `to_string`，这些调用顺序错误都会 assert 终止——它们是调用方的编码错误，
  不是可以恢复的输入错误。
- JSON 没有 NaN 和无穷：`number_f64` 遇到这两种值直接 assert，不会写出非法 JSON；
  数值只有 `number_i64` 和 `number_f64` 两种写法，分别用 `format_i64` / `format_f64` 渲染。
- 顶层可以写一个任意值（不一定非要对象 / 数组），但只允许一个。

`std.fs` 示例：

```text
import std.fs as fs;
import std.fs.File;

fn main(): i32 {
    let out: File = fs.open("notes.txt", "wb");
    if (!fs.is_open(&out)) {
        print("cannot open\n");
        return 1;
    }
    fs.write(&out, "hello tap\n");
    fs.close(&mut out);

    let input: File = fs.open("notes.txt", "rb");
    let first: String = fs.read(&input, 5);
    let rest: String = fs.read_all(&input);
    print("{}|{} eof={}\n", first, rest, fs.eof(&input));
    print("close={}\n", fs.close(&mut input));
    return fs.remove("notes.txt");
}
```

两件必须知道的事：

- **`File` 实现了 `Drop`**：按值传参等于把句柄交出去，原变量之后不能再用（编译器会拦）。
  读取类函数都收 `&File`；`close` 收 `&mut File` 并把句柄置空，所以关闭之后 `is_open`
  返回 `false`，重复 close 也安全。Runtime 侧另有一张打开句柄的登记表（上限 64）兜底，
  避免任何漏关变成 use-after-close。
- **`mode` 务必带 `b`**（`rb` / `wb` / `ab`）。少了 `b`，Windows 上会把 `\n` 翻译成 `\r\n`，
  文本和二进制都会出错。

`File` 和 `Dir` 都会在离开作用域时自动关闭（编译器按 `drop` / `free` / `close` 三个名字
找析构函数：`File` 走 `close`，`Dir` 走 `drop` 转发的 `close_dir`），所以不写显式 `close`
也不会漏句柄。显式关闭仍然推荐 —— 它能让你在一个明确的点上知道句柄没了，而不是等到作用域
结束：

```text
let handle: File = fs.open("notes.txt", "rb");
// ... 用完什么都不写也可以
let listing: Dir = fs.open_dir(".");
// ...
```

想确认「真的关了」，可以用 `fs.live_dir_count()`（诊断用，返回 Runtime 里还开着的目录数）
配合 `memory.live_alloc_count()` 断言作用域结束后回到基线。

`read` 到末尾和出错都返回空字符串，用 `eof` 区分。

`read_text` / `write_text` / `append_text` / `exists` 是流式接口的组合，没有额外 Runtime ABI。
`read_text` 返回带 `ok` 的结构体而不是空字符串——否则「文件打不开」和「文件是空的」就分不
开了：

```text
let loaded: Result<String, String> = fs.read_text("notes.txt");
let notes: String = unwrap_or(loaded, "");
```

处理任意二进制数据（图片、压缩包、协议报文）用 `Bytes` 版本：`read_binary` / `write_binary` /
`append_binary` 是路径级接口，`read_into` / `read_bytes` / `read_all_bytes` / `write_bytes`
是流式接口。它们直接读写裸字节，不经过字符串转换，所以内容里含 NUL 或非法 UTF-8 都没问题；
需要当文本用时再显式 `bytes.to_string_validated()`。`read_text` / `write_text` 保持原样，
不校验 UTF-8。

`make_dir` / `remove_entry` 和 C 的 `mkdir` / `rmdir` 一样只管一层：目录里还有东西就删不掉。
要整棵树的操作就用 `make_dir_all` / `remove_dir_all`。两者都在 tap 侧用单层原语拼出来，
只多了一个 `is_symlink` 查询 —— 这个必须问 Runtime，因为 `is_dir` 会跟随链接。

```text
fs.make_dir_all("build/cache/tmp");   // 中间缺的层级一起补，已存在的跳过
fs.write_text("build/cache/tmp/a.txt", "x");
fs.remove_dir_all("build/cache");     // 文件、子目录、只读项一起清掉
```

几个约定：

- `make_dir_all` 在 `""`、被普通文件挡住、无权限时返回 `-1`。`make_dir` 也改了同样的口径：
  `EEXIST` 只有当那个路径**确实是目录**才算成功（同名文件返回 `-1`），否则
  `make_dir_all` 会在被文件挡住的地方假装建好了。
- `remove_dir_all` 对路径不存在返回 `-1`（和 `remove` / `remove_entry` 一致），先
  `fs.exists(p)` 再删即可。删除过程中某一项失败不会中途放弃 —— 剩下能删的照删，最后返回 `-1`。
- **符号链接只删链接本身**，不会跟进去删目标。`is_dir` 走 `stat`、会跟随链接（指向目录的
  链接也算目录），所以删除路径上先问 `is_symlink`；Windows 上目录联接同样算链接。
  `remove_dir_all(link)` 等价于 `remove_entry(link)`。
- 删之前会先 `make_writable`（Git for Windows 把 `.git/objects` 里的对象设成只读，属性不
  清掉会删到一半报「拒绝访问」）。

常用编解码在 `std.string`（URL）和 `std.base64`（Base64），都纯 tap 实现、不新增 Runtime ABI：

```text
let encoded: String = text.url_encode("a b?q=中");     // a%20b%3Fq%3D%E4%B8%AD
let form: String = text.url_encode_form("a b");        // a+b
let back: String = text.url_decode(form);              // a b
let token: String = base64.encode_text("user:pass");   // dXNlcjpwYXNz
let raw: Result<Bytes, String> = base64.decode(token); // Ok(Bytes("user:pass"))
```

`url_encode` 只保留 RFC 3986 的 unreserved 字符（`A-Z a-z 0-9 - . _ ~`），其余字节逐字节写成
大写 `%XX`，空格写 `%20`（按 UTF-8 字节编码，非 ASCII 字符也是这样展开）；`url_encode_form`
只差一处：空格写 `+`，正好和 `url_decode` 是一对。Base64 编码不折行、带 `=` 填充；解码宽松
（忽略 ASCII 空白、`=` 可省略、末尾多余填充位不校验），但非法字符、填充出现在中间、填充数量
和剩余字符对不上、落单 1 个字符都返回 `Err`。

SHA-256 与 HMAC-SHA256 在 `std.sha256`（纯 tap 实现，不新增 Runtime ABI），安全随机在
`std.random`（走操作系统随机源）：

```text
import std.sha256 as sha;
import std.random as random;

fn main(): i32 {
    // 口令存储：每个用户一个随机盐，存 salt + ":" + 摘要
    let salt: String = random.secure_hex(16);        // 32 位十六进制盐
    let stored: String = salt + ":" + sha.hash_text(salt + "secret");
    print("{}\n", stored.len());                    // 32 + 1 + 64 = 97

    // 会话令牌 / 随机文件名：直接取随机十六进制串
    let token: String = random.secure_hex(16);

    // 签名：HMAC-SHA256 的十六进制标签
    let tag: String = sha.hmac_text("server-key", token);
    print("{}\n", tag.len());                       // 64
    return 0;
}
```

`hash` / `hash_text` 输出 64 位小写十六进制；`digest` / `digest_text` 返回 32 字节原始摘要。
`hmac_hex` 接 `&Bytes`，`hmac_text` 直接接两个 `String`；密钥超过 64 字节时先做一次 SHA-256。
SHA-256 是快速哈希，适合内容指纹、签名和加盐口令；如果在意离线爆破成本，需要 bcrypt /
argon2 这类慢 KDF，本库不提供。`random.secure_*` 取自操作系统随机源（Windows 的
`BCryptGenRandom`、POSIX 的 `/dev/urandom`），和 `random.random(maximum)` 的 xorshift
伪随机完全分开：后者可预测，只适合作演示性打散。`bytes.to_hex` 可以把任意 `Bytes` 编成
小写十六进制串。

日期时间在 `std.time`，按 UTC 计算（不做本地时区转换），只有「现在几点」和单调时钟走 Runtime：

```text
import std.time as time;

fn main(): i32 {
    let current: i64 = time.now();                   // Unix 秒
    let expires: i64 = current + 7 * 24 * 3600;      // 会话 7 天后过期

    print("{}\n", time.format(current));             // 2027-01-02 22:21:41
    print("{}\n", time.format_iso(current));         // 2027-01-02T22:21:41Z

    let dt: time.DateTime = time.from_unix(expires);
    print("{} {} {}\n", dt.year, dt.month, dt.day);  // 年月日拆开取

    // 解析带时区的 ISO 时间戳（+08:00 会换算成 UTC）
    let parsed: Result<i64, String> = time.parse("2027-01-02T22:21:41+08:00");
    match (parsed) {
        Result.Ok(value) => { print("{}\n", time.format_iso(value)); }
        Result.Err(reason) => { print("bad time: {}\n", reason); }
    }
    return 0;
}
```

`parse` 接受 `YYYY-MM-DD`、`YYYY-MM-DD HH:MM:SS`、`YYYY-MM-DDTHH:MM:SS`，可带小数秒（按毫秒截断，
第 4 位起忽略）和 `Z` / `±HH:MM` / `±HHMM` 时区后缀；没有后缀时按 UTC。`parse_millis` 保留小数秒
前三位，`format_millis` 输出三位毫秒。`DateTime.weekday` 是 ISO 编号（1 = 周一 … 7 = 周日），
`yearday` 从 1 起算；`to_unix` 只看年月日时分秒，忽略 `weekday` / `yearday`。负时间戳（1970 年
之前）也按 floor 正确拆分，例如 `-500` 毫秒是 `1969-12-31 23:59:59.500`。解析错误信息形如
`invalid month`、`invalid day`、`invalid timezone offset`、`unexpected characters after 'Z'`。

模块导入、别名、递归加载和错误规则见 [module.md](module.md)。

`std.io` 示例（标准输出、标准错误和终端控制）：

```text
import std.io;

fn main(): i32 {
    // print 在 Prelude 里，零导入，格式串用 {} 占位符。
    print("processing {} item(s)...\n", 1);
    // 需要 C 风格格式（宽度、精度、进制）时用 io.printf，语义和 libc 的 printf 一致。
    io.printf("value=%d ratio=%.3f\n", 42, 1.5);
    // 诊断信息走标准错误。
    io.eprintf("warning: %s is missing, using default %d\n", "config", 0);

    // 交互式终端：清屏 + 非阻塞读一次键（没有按键就是 -1）。
    io.clear_screen();
    let key: i32 = io.read_key();
    io.printf("key=%d\n", key);
    return 0;
}
```

`std.io` 里的函数都只做一层薄转发：`printf` / `eprintf` 的格式串语义和 libc 的 `printf`
一样，`...` 的实参按 C 的默认实参提升规则传递，返回写出的字符数；`read_key` /
`clear_screen` 是 Runtime 终端 ABI 的包装。

- **`read_key()` 不会等键**：轮询式主循环每帧调一次即可，没按键返回 `-1`。它返回 Runtime
  读到的真实键值，不会把方向键映射为 WASD；POSIX 方向键会在一次调用中消费 ANSI 序列并
  返回末尾方向字节 `65/66/67/68`，Windows 方向键通常返回 `72/80/77/75`。需要方向键可用，
  就自己对着返回的键值做映射（见 `examples/snake.tp`）。
- **`clear_screen()` 走 ANSI 序列**（`ESC[2J ESC[H`），Windows 上会先尝试打开
  `ENABLE_VIRTUAL_TERMINAL_PROCESSING`。输出被重定向到文件时转义序列会原样写进去，
  管道里的程序不要调用它。

- **`printf` 不在 Prelude**，要显式导入。标准输出零导入的那条是 `print`，格式串用 `{}`：
  每个 `{}` 按类型自动转成文本（标量走 `as String`，具名类型走 `Display` 的 `to_string`）。
  日常输出用 `print`，需要精确控制格式（`%05d`、`%.3f`、`%x`）用 `io.printf`。
- **`eprintf` 只写不终止**——要「报告并终止」用 `panic`（补 `panic: ` 前缀、退出码固定 `1`），
  要「可恢复的错误」仍应优先用 `Result` 交给调用方。

为什么叫 `eprintf` 而不是 `printf`：全局函数名必须唯一，同一个模块里不能再有一个叫 `printf`
的函数。用名称空间导入（`io.printf(...)` / `io.eprintf(...)`）或单成员导入
（`import std.io.printf;` 后写裸名 `printf(...)`）都可以。

`std.net` 示例（回环上自连自收）：

```text
import std.net as net;
import std.net.Socket;
import std.bytes as bytes;
import std.bytes.Bytes;

fn main(): i32 {
    // 端口 0 交给内核挑一个空闲的，再用 local_port 取回来。
    let server: Socket = unwrap(net.listen_on("127.0.0.1", 0, 8));
    let port: u16 = net.local_port(&server);

    let client: Socket = unwrap(net.connect_to("127.0.0.1", port));
    let peer: Socket = unwrap(net.accept_from(&server));

    net.send_text(&client, "ping");
    let buffer: Bytes = bytes.new();
    let count: i64 = net.receive_into(&peer, &mut buffer);
    print("got {} bytes\n", count);

    // 关闭是原地写回：fd 变成 -1，之后 is_open 立刻返回 false。
    net.close_socket(&mut client);
    net.close_socket(&mut peer);
    net.close_socket(&mut server);
    return 0;
}
```

`std.net` 的 socket 原语收在 Runtime 的 `__tap_socket_*` 里：POSIX 走 libc 的 BSD socket，
Windows 走 winsock（要先 `WSAStartup`、句柄是 64 位 `SOCKET`、关闭用 `closesocket`）。tap
没有条件编译，所以平台差异只能由 C 侧的 Runtime 承担 —— 这是本模块唯一需要 Runtime 的地方，
换来的是 macOS / Linux / Cygwin 和原生 Windows（MSVC / MinGW）都能用。底层 ABI 见
[Runtime 文档的套接字 ABI](runtime.md#套接字-abi)。

四件必须知道的事：

- **`Socket` 实现了 `Drop`**：按值传参等于把句柄交出去，原变量之后不能再使用（编译器
  会拦）。所以读取类函数（`is_open` / `local_port` / `accept_from` / `receive` /
  `receive_into` / `send_text` / `send_bytes`）统一收 `&Socket`；`close_socket` 收 `&mut Socket` 并把
  `fd` 置成 `-1`，关闭之后 `is_open` 立刻返回 false，重复关闭也安全。不写显式 close 也
  不会漏 fd：`Socket` 离开作用域时编译器会调用 `drop`（转发到 `close_socket`）。
  `net.live_socket_count()` 是配套的诊断接口，测试里用它断言句柄回到基线。
- **全程阻塞，没有超时**。`accept_from` / `connect_to` / `receive` 都会一直等下去，
  需要超时得自己配非阻塞模式，本模块还没做。
- **只认 IPv4 字面量，没有 DNS**。`"localhost"` 之类的域名会直接返回 `Err`。
- **公开 API 用 `listen_on` / `accept_from` / `connect_to` / `receive` / `receive_into` /
  `send_text` / `close_socket`，刻意避开 `listen` / `accept` / `connect` / `recv` / `send` /
  `close` 这些通用名**，用户自己的代码仍能自由使用这些名字。

`receive` 收到的是裸字节，直接写进调用方给的缓冲区，不经过 Runtime 的「字节转字符串」，
所以内容里含 NUL 也不会终止程序；配 `send_bytes` 就能把收到的内容原样回显或转发。要发
字符串用 `send_text`。两者都不保证把数据一次发完，返回值小于请求长度时调用方要自己接着发
剩下的部分（`send_bytes` 目前没有提供自动重发的 `send_all`，调用方可以用指针算术
`buf + sent` 切出后半段继续发）。

`receive_into` 是 `Bytes` 版本：收到的字节追加到缓冲区末尾，容量不够自动扩容，调用方
不用自己准备定长数组。`send_bytes` 收 `&Bytes`，和 `receive_into` 配对即可原样回显。

`std.process` 示例（不带 shell 起子进程，分别捕获 stdout / stderr）：

```text
import std.process as process;
import std.process.Command;
import std.process.Output;

fn main(): i32 {
    let cmd: Command = process.new("sh");
    cmd = process.arg(cmd, "-c");
    cmd = process.arg(cmd, "echo out; echo err >&2; exit 3");
    cmd = process.env(cmd, "LC_ALL", "C");
    cmd = process.current_dir(cmd, ".");

    let result: Result<Output, String> = process.output(cmd);
    match (result) {
        Result.Ok(value) => {
            print("exit={}\n", value.status);
            print("out={}", value.stdout);
            print("err={}", value.stderr);
        }
        Result.Err(reason) => {
            print("failed: {}\n", reason);
        }
    }
    return 0;
}
```

注意写法是 `process.arg(cmd, "-c")` 而不是 `cmd.arg("-c")`：tap 目前不支持在表达式上
调用方法，只有标识符接收者可以（`arr.push(x)` 行，`obj.field.push(x)` 不行）。

`std.sys` 与 `std.process` 的分工：`std.sys` 的 `system` / `popen` 经过 shell、只能单向
拿一条流；`std.process` 把程序名和参数逐项交给系统 API（空格、引号、中文路径不用自己拼），
stdout / stderr 分成两路同时读回（任意一路超过管道容量也不会死锁），还能单独设置环境变量
和工作目录。`Result.Err` 只覆盖**启动失败**（管道 / 内存这类基础设施错误）；命令不存在
不算 Err —— 约定退出码是 `127`，会出现在 `status` 里。

`Output` 有三个字段：`status: i32`（退出码）、`stdout: String`、`stderr: String`。
不支持 stdin 重定向，子进程继承父进程的 stdin。被信号 / 异常终止的进程 `status` 返回
`-1`（tap 没有 Option）；Windows 把异常 NTSTATUS 也归一化成 `-1`，但 MSYS / Cygwin
程序自己模拟信号退出，那边是普通退出码。底层 ABI 见
[Runtime 文档的子进程 ABI](runtime.md#子进程-abi)。

## 错误处理约定

标准库统一用 `Result<T, E>` 表示**可恢复错误**。`E` 实践中多用 `String`，用来说明失败原因。
`Result` 和下面几个辅助函数都在 Prelude 里，**不需要导入**。

| 场景 | 做法 |
|---|---|
| 可恢复错误（解析、文件打开、转义非法） | 返回 `Result<T, String>`，调用方自行处理或给兜底值 |
| 程序员错误（索引越界、字符串越界） | 打印诊断并终止程序，不返回 `Result` |

区分这类的标准是**能不能在调用处合理恢复**：文件不存在是运行环境的正常情况，调用方能换路径
或用默认值；而 `get(i)` 越界几乎总是逻辑错误，返回 `Result` 只会让每次随机访问都变啰嗦。

**向上传播**用后缀 `?`：内层求值为 `Result`，成功时整个表达式取载荷，失败时从当前函数
提前返回 `Err`，错误信息原样带出、不做包装。它要求所在函数的返回类型也是载荷枚举：

```text
fn pipeline(value: i32): Result<i32, String> {
    let a: i32 = step1(value)?;
    let b: i32 = step2(a)?;
    return Result<i32, String>.Ok(step3(b)?);
}
```

没有 `?` 时每个调用点都要「声明结果变量 + 占位变量 + match 两个分支 + 判失败 + 提前返回」，
三步链要 29 行；有了它是 6 行。`?` 用在 `return` 里、函数实参、`match` 分支、泛型函数里
都可以。

和 `match` 表达式、结构体字面量一样，`?` **需要目标类型**（变量声明的类型标注、返回值类型
等）。没有目标类型时编译器不知道成功那条路按什么类型取载荷，会直接报错。注意 `main` 不能
返回结构体，所以 `main` 里用不了 `?`——在辅助函数里传播，最后在 `main` 处理。

就地取值用 `match` 的表达式形式，或者用 `unwrap_or` 给兜底值：

```text
let parsed: Result<i64, String> = parse.parse_i64(text);
let value: i64 = match (parsed) {
    Result.Ok(number) => number,
    Result.Err(message) => 0,
};
print("{}\n", unwrap_or(parsed, 0));
```

**失败就终止**用 `panic`（Prelude 提供，无需导入）：打印 `panic: <message>` 到标准错误，
并以状态 `1` 结束进程。它不会返回。

`Result` 上有两个顺势 panic 的快捷方式，只在 `Result<T, String>` 上可用——tap 还没有
「把任意类型转成字符串」的手段，所以错误类型必须是 `String` 才报得出有用的信息：

```text
let number: Result<i64, String> = parse.parse_i64(text);
print("{}\n", unwrap(number));                       // 失败时 panic，用 Err 的信息
print("{}\n", expect(number, "config must be int")); // 失败时 panic，用指定的信息
```

辅助函数也可以写成**方法调用**：它们在 Prelude 里是无限定名的，而接收者类型匹配第一个
参数，所以 `parsed.is_ok()` 会解析到 `is_ok(parsed)`。

```text
print("{}\n", parsed.is_ok());
print("{}\n", parsed.unwrap_or(0));
print("{}\n", parsed.unwrap());
```

`is_ok` / `is_err` 在 Codegen 里按内建展开（只看判别标签），不把实参记成搬走，所以判完态
后还能继续 `match` 同一个 `Result`；`unwrap` / `unwrap_or` / `expect` 则按值取走 `Result`。

注意 `unwrap` / `expect` 只对 `Result<T, String>` 生效；其他错误类型请自己 `match`。

另外 `assert(condition, message)` 是**内建语句**（不是 Prelude 函数）：失败时打印
`Assertion failed at 文件:行:列: message` 并终止，比 `panic` 多了位置信息。

## Runtime ABI

Runtime 提供 Prelude 无法用纯 tap 表达的能力。Runtime 函数使用 `__tap_`
前缀，避免和用户函数或 libc 符号冲突：

```text
extern fn __tap_read_key(): i32;
extern fn __tap_sleep_ms(milliseconds: i32): i32;
extern fn __tap_clear_screen(): i32;
extern fn __tap_random(maximum: i32): i32;
extern fn __tap_secure_random(buffer: *u8, length: uint): i32;
extern fn __tap_time_now_millis(): i64;
extern fn __tap_monotonic_millis(): i64;
extern fn __tap_argc(): i32;
extern fn __tap_arg(index: i32): String;
extern fn __tap_env_var(name: String): String;
extern fn __tap_envc(): i32;
extern fn __tap_env(index: i32): String;
// 字符串 ABI 由内建方法和比较运算符调用。
extern fn __tap_string_byte_at(value: String, index: i64): u8;
extern fn __tap_string_slice(value: String, start: i64, end: i64): String;
extern fn __tap_string_compare(left: String, right: String): i32;
extern fn __tap_string_copy_bytes(value: String, destination: *u8, length: uint): i32;
extern fn __tap_bytes_to_string(data: *u8, length: uint): String;
extern fn __tap_malloc(size: uint): *i8;
extern fn __tap_realloc(pointer: *i8, size: uint): *i8;
extern fn __tap_free(pointer: *i8): i32;
// 内存 ABI 由 std.memory 统一声明和封装。
```

普通程序应使用内建字符串操作、Prelude 封装后的 `print` / `panic` / `exit`，以及
`std.io` 封装后的 `printf` / `eprintf` / `read_key` / `clear_screen`、`std.thread` 封装后的
`sleep_ms`、`std.random` 封装后的 `random` / `secure_*`、`std.time` 封装后的 `now` / `now_millis` / `monotonic_millis`、`std.env`、`std.memory`、`std.process`
封装后的函数，不要直接调用 `__tap_` 前缀函数。

Runtime 的 C ABI 声明位于
[`runtime/include/tap_runtime.h`](../runtime/include/tap_runtime.h)，实现位于
[`runtime/src/runtime.c`](../runtime/src/runtime.c)。构建与加载细节见
[runtime.md](runtime.md)。

## Lookup Paths

编译器查找标准库时按以下顺序定位 `std` 目录：

1. 环境变量 `TAP_STD_PATH`。
2. 当前工作目录下的 `std`。
3. 编译器可执行文件相邻的源码目录或安装目录。

原生可执行文件链接 Runtime 静态库；`-run-lli` 运行临时 IR 时加载 Runtime
共享库。Runtime 库目录可以通过 `TAP_RUNTIME_PATH` 指定。

## Adding APIs

新增标准库 API 时优先使用 tap 源码实现：

1. 如果函数可以用现有语言能力表达，放入 `std/*.tp`。
2. 如果函数应默认可用，放入 `std/prelude.tp`。
3. 如果函数需要操作系统、终端、时间、随机数、文件、内存等底层能力，先在
   Runtime 中增加 `__tap_` 前缀 C ABI，再在 Prelude 或模块中提供公共包装。
4. 如果该能力在 libc 里已经有稳定符号，可以直接用 `extern fn` 绑定；但**跨平台差异
   （Windows 的 winsock、句柄宽度、初始化要求等）没法在 tap 侧用条件编译处理**，所以
   需要跨平台的底层能力（socket 之类）仍应下沉到 Runtime。`std.net` 就是例子：公开 API
   是纯 tap，socket 原语放在 Runtime 里分平台实现。

新增或修改标准库函数后，需要同步：

- 相关 `.tp` 源文件。
- `docs/std.md` 和必要时的 `docs/runtime.md`。
- `tests/run-pass/stdlib/` 或对应失败测试。

想新增的是 **`String` 上的内建方法**（`s.xxx()` 形式）时，路径不一样：

1. 在 `src/string_methods.c` 的表里加一行（公开名、内部名、参数个数、返回类型）。
2. 在 `runtime/src/runtime.c` 里实现 `__tap_string_*`，并在
   `runtime/include/tap_runtime.h` 声明；String 出参走 `void f(String *out, ...)` 约定。
3. 在 `src/codegen.c` 的 `generate_string_method` 里加对应的调用生成分支。
4. 补 `tests/run-pass/types/` 和 `tests/compile-fail/types/` 用例。

Parser 的降级和「忘了写括号」的诊断都从那张表取，不用再改 parser.c。

## Current Limits

- 大部分标准库函数仍只覆盖 `i32` 相关能力；`std.parse` 使用 `i64` 和 `f64`。
- `String` 已提供内建的长度、字节/码点访问、切片、查找、`trim`、`repeat`、`reverse`、
  UTF-8 校验、ASCII 大小写、内容比较、`+` 拼接和 `as_bytes()`（返回借自缓冲区的
  `&[u8]` 切片）；切分与拼接在 `std.string`，动态构建用
  `std.string_builder`，字符串与数值互转用 `std.parse`。仍缺 Unicode 空白识别、Unicode
  大小写、规范化和 grapheme cluster 处理。
- `std.parse` 只解析十进制，不识别十六进制、下划线分隔符或 `inf` / `nan`。
- 密码学只有 `std.sha256`（SHA-256 / HMAC-SHA256）和 `std.random` 的操作系统随机源；
  没有 bcrypt / argon2 / scrypt 这类慢口令哈希，也没有对称 / 非对称加解密。
  `std.random.random` 是 xorshift 伪随机，不可用于安全用途。
- `std.time` 只按 UTC 计算，没有本地时区转换与时区数据库，也没有日历加减（如「下个月同日」）
  或持续时间类型；解析只接受 `YYYY-MM-DD` 开头的 ISO 8601 风格文本（四位年份 0000-9999），
  不识别 RFC 2822 / HTTP 日期格式，闰秒 `:60` 按非法值拒绝。
- `std.json` 的解析器一次性把整段文本读进内存，没有流式 / 增量解析；`Document` 是只读的，
  要输出 JSON 得用 `Builder` 重新构建，不能把文档直接写回去。
- `format_f64` 通过 Runtime 调用 C 库的十进制转换（`__tap_format_f64`），是 `std.parse`
  里唯一不纯 tap 的函数：精确的十进制展开需要大整数算法。
- 内建数组是固定长度类型，没有动态数组字面量；需要可变长度容器请用 `std.vec`（泛型）
  或 `std.bytes`。函数参数要接收任意长度的连续元素用切片 `&[T]` / `&mut [T]`，
  `&arr` 会自动降级；`Vec.as_slice()` / `Bytes.as_slice()` / `String.as_bytes()`
  返回切片。字符串数组用 `Vec<String>`，`std.env.args()` / `vars()` 就返回它。
- 拥有资源的类型（`impl Drop`）离开作用域会自动析构（按 `drop` / `free` / `close` 找析构函数），
  `Vec` / `Bytes` / `File` / `Dir` / `Socket` 都实现了 `Drop`，不必手写 `free`。
  `Vec.free` 会逐个析构元素，`Vec<String>` / `Vec<Vec<T>>` 不会留下内层缓冲区。
- `std.net` 只有 TCP over IPv4，且全程阻塞、没有超时；域名解析、UDP、非阻塞模式和
  `send_all` 都还没有。
- `std.process` 不支持 stdin 重定向，也没有超时 / 强制终止；被信号终止的进程 `status`
  在 POSIX 上返回 `-1`（tap 没有 Option）。
- 模块会导出顶层常量、结构体、枚举和函数，但没有可见性控制；导入的类型名当前进入全局类型命名空间。
- Prelude 是自动注入的全局函数集合，不支持按需选择导入。
