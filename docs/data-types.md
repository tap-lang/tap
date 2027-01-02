## 数据类型

### 整数类型
| 类型 | 描述 |
| --- | --- |
| `int` | 32/64位有符号整数(根据架构决定) |
| `uint` | 32/64位无符号整数(根据架构决定) |
| `i32` | 32位有符号整数 |
| `u32` | 32位无符号整数 |
| `i64` | 64位有符号整数 |
| `u64` | 64位无符号整数 |
| `i8` | 8位有符号整数 |
| `u8` | 8位无符号整数 |
| `i16` | 16位有符号整数 |
| `u16` | 16位无符号整数 |
| `i128` | 128位有符号整数 |
| `u128` | 128位无符号整数 |

以上整数类型已经支持用于变量声明、函数参数和函数返回值。实现约定如下：

- `int` 和 `uint` 使用当前目标架构的指针位宽；在 64 位目标上对应 LLVM `i64`。
- 无类型标注的整数字面量默认为 `i32`，赋值、传参或返回时会转换到目标类型。
- 整数字面量支持三种进制前缀：`0x`/`0X` 十六进制、`0o`/`0O` 八进制、`0b`/`0B` 二进制。
  前缀字母大小写等价；前缀后至少要有一位数字，且不能出现该进制以外的字符，
  否则当场报 `hexadecimal literal needs at least one digit` 或
  `invalid digit '2' in binary literal`。单独的 `0` 仍是十进制零。
- 整数字面量的文本在解析期归一化成十进制，所以 `0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF`
  这种超过 64 位的写法可以直接构造 `i128/u128` 常量，不会截断成 `ULLONG_MAX`。
- 数字之间可以插 `_` 分隔符提高可读性：`1_000_000`、`0xFFFF_FFFF`、`0b1010_0000`、
  `0o7_777` 都合法，值不变。`_` 只能夹在两个数字之间：`1_`、`1__0` 报
  `digit separator '_' in decimal literal must be followed by a digit`，
  `0x_FF` 报 `digit separator '_' cannot start a hexadecimal literal`。
- 运算宽度由表达式自身的操作数类型决定，与目标类型无关。写入更窄的目标类型时先按表达式
  类型求值，再按 LLVM 整数截断规则处理：`let digit: u8 = wide % 10;` 中的 `wide % 10`
  仍按 `wide` 的类型求值，不会降级成 `u8` 运算。
- 整数之间可以隐式转换，按目标类型的位宽和符号做扩展或截断；`bool` 不参与隐式数值转换。
- 无符号类型使用无符号除法和无符号大小比较；等于和不等于比较不区分符号。
- **有符号和无符号混算按 C 的 `usual arithmetic conversions`**：同号取位宽较大的；混号时
  `unsigned` 位宽 ≥ `signed` 位宽才用 unsigned，否则 signed 更宽、能表示更窄 unsigned 的
  全部值，用 signed。所以 `i64 / u32` 是 **signed** 除法（`-8 / 2 = -4`），`i32 / u32` 是
  **unsigned**（`-8 / 2 = 2147483644`）。
  **不做整型提升**，所以两边都比 `int` 窄时按较宽的那个窄类型算：`i8 / u8` 是 `u8` 无符号
  除法（C 会先把两边提升到 `int` 再算）。混号**不报诊断**——这是 C 的既定语义，
  想避开就显式转换。用例见
  [`mixed_signedness.tp`](../tests/run-pass/operators/mixed_signedness.tp)。
- **除零、`MIN / -1`、移位量 ≥ 位宽会在运行时检查并报错退出**，和数组越界同一套处理。
  这三者在 LLVM 里都是未定义行为，不检查的话同一份程序在不同架构上行为不同：arm64 上
  `1 / 0` 返回 `0`、`1 << 32` 返回 `1`，x86 上除零直接 `SIGFPE`。消息分别是
  `Division by zero` / `Integer modulo by zero` / `Integer overflow in division` /
  `Shift amount out of range in '<<': amount=32`，退出码 1。
  代价是每次除法/取模/移位多一次比较和分支。
- 当前没有整数字面量后缀，类型由声明位置或表达式上下文确定。

整数支持以下位运算符：

| 运算符 | 含义 | 说明 |
| --- | --- | --- |
| `~` | 按位取反 | 一元 |
| `<<` | 左移 | |
| `>>` | 右移 | 有符号补符号位（算术），无符号补零（逻辑） |
| `&` | 按位与 | 一元位置是取地址，按语法位置区分 |
| `^` | 按位异或 | |
| `\|` | 按位或 | |

- 优先级从高到低：`~` → `* / %` → `+ -` → `<< >>` → 比较 → `&` → `^` → `\|` →
  `&&` → `||`。即 `1 \| 2 & 3` 是 `1 \| (2 & 3)`，`1 << 2 + 1` 是 `1 << (2 + 1)`。
- 位运算只对整数有意义。操作数含浮点时报
  `error: bitwise operators require integer operands`。
- 窄类型先做整数提升再运算，结果落在提升后的宽度上（与 C 一致）：
  `let byte: u8 = 240;` 时 `~byte` 得到 `-241`，显式赋回 `u8` 才截断为 `15`。

```text
let flags: i32 = 12;
let low: i32 = flags & 15;    // 12
let high: i32 = flags >> 2;   // 3
let mask: i32 = ~flags;       // -13
```

用例见 [`bitwise.tp`](../tests/run-pass/operators/bitwise.tp)，
浮点操作数的诊断见 [`bitwise_on_float.tp`](../tests/compile-fail/types/bitwise_on_float.tp)。

### 常量声明

常量使用 `const NAME: Type = value;` 声明。常量必须显式写出类型，并且初始化后不能再次赋值；数组常量也不能修改其中的元素。

```text
const ANSWER: i32 = 42;
const VALUES: [i32; 4] = [0; 4];
const GREETING: String = "hello, tap";
```

顶层常量在**模块外**按 `别名.名字` 访问（`conf.GREETING`），在声明它的模块内部直接写裸名。
字符串常量是完整的一等值：能比较、能传参、能当字符串方法的接收者
（`GREETING.len()`、`conf.GREETING.len()` 都行）。
用例见 [`string_constants.tp`](../tests/run-pass/types/string_constants.tp)。

顶层 `const` / 顶层 `let` 的初始化器都按**常量表达式**求值（编译期完成，不生成运行时代码）：

- 整数/浮点算术、取模、位运算、移位、比较、`&&` / `||`、一元负号；
- `sizeof(T)`、`alignof(T)`、`offsetof(T, field)`、显式 `as` 转换（整数↔整数/浮点、整数→指针、`null` → 指针）；
- 引用前面声明过的 `const`（含数组/结构体/字符串常量），循环引用、除零、移位越界都会在编译期报错；
- 指针字面量（`0x1000 as *u8`、`"hi" as *u8`）、字符串、`c_string`、数组字面量（含 `[v; N]`）、
  结构体字面量（字段递归常量）。

```text
const PAGE: u64 = 4096;
const STACK: u64 = PAGE * 4;
const MASK: u32 = (1 << 8) | 3;
const SIZE: u64 = sizeof(u64) * 2;
const IS_BIG: bool = STACK > PAGE;
const RAW: *u8 = "hi" as *u8;
```

用例见 [`const_expressions.tp`](../tests/run-pass/types/const_expressions.tp)。

### 顶层可变全局变量

顶层 `let` 声明可变全局变量，必须显式写类型；`pub` 控制跨模块可见：

```text
let COUNTER: i32 = 0;
pub let TABLE: [i32; 4] = [0; 4];
let POINT: Point = Point { x: 1, y: 2 };
let CURSOR: *u8 = null;
```

- 初始化器必须是编译期常量表达式（规则同上一节 `const`）：字面量、算术/位运算/移位/比较、
  `sizeof` / `alignof` / `offsetof`、`as` 转换、引用其他 `const`、`null` 或常量 cast 出来的指针、数组字面量、结构体字面量。
  可变全局不能在常量表达式里被引用（`cannot use mutable global 'X' in a constant expression`）。
- 全局变量可读写、可取地址（`&TABLE[1]`、`&POINT.x`）、可传 `&mut` 借用；
  整个数组不能整体赋值（`TABLE = [...]` 报错），要逐元素改。
- 可变全局可以包含 `String`（含结构体字段里的 `String`）：赋值时新值先 retain / 接管临时值，再放掉旧值；全局本身持有的那份引用在程序结束前不释放（一次性）。
- 和 `const` 一样按模块可见性导出：模块外用 `别名.名字`，模块内用裸名。
- 用例见 [`global_variables.tp`](../tests/run-pass/types/global_variables.tp)。

### 变量声明

`let` 声明局部变量，可以带类型标注，也可以省略、由初始化表达式推断：

```text
let count: i32 = 0;             // 显式标注
let label = "tap";              // 推断成 String
let point = make_point(1);      // 推断成 Point（结构体）
```

推断覆盖右值表达式能确定的高层类型——结构体、枚举、指针、数组；函数返回值（含方法调用）、
结构体字面量、数组字面量、数组元素和跨模块的 pub 类型都能推出来：

```text
let origin = make_point(0);            // Point
let copy = origin;                     // 结构体拷贝，类型同样是 Point
let rect = geometry.make_rect(3, 4);   // 跨模块返回的 pub 结构体
let numbers = [1, 2, 3];               // [i32; 3]，元素类型由第一个元素决定
let points = [make_point(0), make_point(1)];   // [Point; 2]
let alias = numbers;                   // 数组拷贝
```

**泛型结构体字面量**能从字段值反推类型实参，和显式写出等价：

```text
struct Box<T> { value: T }

let number = Box { value: 42 };                 // Box<i32>
let nested = Box { value: Box { value: 9 } };   // Box<Box<i32>>
```

标量同样能推断（`let x = 42;` 是 `i32`）。这几处必须写标注，因为编译器拿不到目标类型：

- **`match` 表达式和 `?` 传播**：`let value: i32 = match (...) { ... };`
- **泛型枚举构造**：`let x: Option<i32> = Option.Some(42);` —— 写成
  `let x = Option<i32>.Some(42);` 会报 `generic enum construction needs a type annotation`
- **空数组**：`let values = [];` 没有元素可以反推元素类型，仍然要写 `[T; N]`。

### 声明属性

声明前可以写 `#[...]` 属性，支持 4 个：

```text
#[used]                      // 保留，不被优化删除（全局/局部 let、const、fn）
#[section(".my_section")]    // 指定段名（全局/局部 let、const、fn）
#[align(32)]                 // 指定对齐（let、const、struct）
#[packed]                    // 结构体紧密排列，字段按 1 字节对齐（struct）
```

```text
#[used]
#[section(".boot.data")]
#[align(32)]
const BOOT_MAGIC: u64 = 0x1234;

#[packed]
struct Packet {
    tag: u8,
    value: u32,
}
```

- 属性写在声明前、`pub` 前；可连写多个；同名属性不能重复；属性不支持写在字段上，
  也不支持 `enum` / `trait` / `impl` / `import`。
- 局部 `let` / `const` 上的 `#[section]` / `#[used]` 会把变量提升为内部静态全局
  （类似 C 的 `static` 局部变量），跨调用保留状态。
- `#[packed]` 与 `#[align(N)]` 可以同时用于结构体。`#[packed]` 结构体的字段访问使用
  非对齐访问；`#[align(N)]` 结构体按 N 字节对齐并插入必要填充。
- 完整规则与错误消息见 [`tap-syntax.md` §4.7](tap-syntax.md#47-声明属性-)。

### 浮点数类型
| 类型 | 描述 |
| --- | --- |
| `f32` | 32位单精度浮点数 |
| `f64` | 64位双精度浮点数 |

以上浮点类型已经支持用于变量声明、函数参数和函数返回值，也支持固定长度数组元素和结构体字段。
实现约定如下：

- 字面量支持小数写法 `1.5` 和指数写法 `1e10`、`1.5e-3`、`2E+8`；带小数点或指数的数字一律
  解析为浮点，字面量默认类型是 `f32`。整数部分、小数部分和指数部分都可以用 `_` 分组：
  `1_000.5`、`1.5e1_0`。
- `f32` 与 `f64` 之间可以隐式转换：拓宽到 `f64` 使用 `FPExt`，收窄到 `f32` 使用 `FPTrunc`。
- 整数可以隐式转换为浮点，例如 `let value: f64 = 3;`。反方向不会隐式发生，
  `let count: i32 = 1.5;` 会报类型不匹配。
- 四则运算 `+`、`-`、`*`、`/` 和取模 `%` 都按浮点语义执行；两侧类型不同时提升到 `f64`。
- 比较运算符按浮点语义求值。NaN 参与比较时六种运算符的结果都是 `false`。
- 输出浮点值用 `{}`（最短表示，`2.5`）或 `%f`（固定 6 位小数，`2.500000`），例如
  `print("{}\n", value)`。`print` / `printf` 这类变参调用都会按 C 的默认实参提升规则
  处理实参：`f32` 提升为 `double`，位宽小于 32 的整数提升为 `i32`（`bool` 的 `i1`
  零扩展成 `0` / `1`）。分工见[标准库文档](std.md#print-与-printf)。
- 当前没有浮点类型后缀，类型由声明位置或表达式上下文确定。

浮点行为由以下运行测试覆盖：

- [`float_literals.tp`](../tests/run-pass/types/float_literals.tp)：指数记法、隐式 `int → float`、`f32` 到 `f64` 拓宽。
- [`float_arithmetic.tp`](../tests/run-pass/types/float_arithmetic.tp)：四则运算、取模和一元负号。
- [`float_comparisons.tp`](../tests/run-pass/types/float_comparisons.tp)：六种比较运算符。
- [`float_containers.tp`](../tests/run-pass/types/float_containers.tp)：浮点数组、结构体字段和函数参数返回值。

### 字符串类型
| 类型 | 描述 |
| --- | --- |
| `String` | UTF-8 数据指针与字节长度 |
| `c_string` | C ABI 使用的零结尾 `i8*` |

字符串支持字面量、变量、常量、函数参数与返回值、`.len()`、`.byte_at()`、
`.slice()`、内容比较运算符和固定长度字符串数组。转义序列、输出方式和边界规则见
[字符串文档](data-type-string.md)。

`String` 可以隐式传给 `c_string` 参数；`c_string` 转回 `String` 必须显式写
`raw as String`。小写 `string` 不再是类型关键字。

### 字符类型

| 类型 | 描述 |
| --- | --- |
| `char` | 一个 Unicode 码点，底层使用 32 位整数表示 |

字符字面量使用单引号，必须包含一个 Unicode 码点；字符串仍使用双引号：

```text
let c: char = 'a';
let zh: char = '中';
let emoji: char = '😀';
print(c);                 // a
print("{}", zh as String); // 中
```

`char` 在赋值和传参时不与整数类型隐式转换；需要数值转换时使用 `as`。

### 布尔类型
| 类型 | 描述 |
| --- | --- |
| `bool` | 布尔值，`true`或`false` |

### 复合类型
| 类型 | 描述 |
| --- | --- |
| `[T; N]` | 固定长度数组 |
| `*T` | 指向 `T` 的裸指针 |
| `&T` | 指向 `T` 的共享借用（借用检查） |
| `&mut T` | 指向 `T` 的独占借用（借用检查） |
| `&&T` / `&mut &T` | 嵌套引用，`&` 可以叠任意层；紧凑写法和 `& &T` 等价 |
| `struct` | 结构体 |
| `enum` | 枚举 |
| `tuple` | 元组 |

### 类型大小

`sizeof(T)` 是编译期表达式，返回类型为 `uint`，表示 `T` 在输出目标 ABI 下占用的字节数。
`alignof(T)` 返回 `T` 的对齐字节数（含 `#[align]` 结构体与嵌套字段的有效对齐）；
`offsetof(T, field)` 返回结构体字段 `field` 相对结构体起始的字节偏移。两者同样是编译期
`uint` 常量，可用于 `const` 初始化、数组长度之外的所有常量表达式场景。
`T` 可以是标量、`String`、`c_string`、指针、固定长度数组、枚举、结构体或泛型类型参数：

```text
import std.memory as memory;

fn type_size<T>(): uint {
    return sizeof(T);
}

fn main(): i32 {
    print("{} {}\n", sizeof(i32), sizeof([u16; 3]));
    let values: *i32 = memory.malloc(sizeof(i32) * 8);
    return memory.free(values);
}
```

数组大小包含全部元素，结构体大小包含字段对齐产生的填充。`String` 保存数据指针和字节长度，
因此在 64 位目标上 `sizeof(String)` 为 16，`sizeof(c_string)` 为 8。`sizeof(T)` 不创建值，
也不会分配运行时内存。

### 结构体类型

结构体使用 `struct Name { ... }` 声明字段，字段通过 `value.field` 访问。结构体是值类型，
可以用于局部变量、函数参数和函数返回值。泛型结构体在名称后声明类型参数。

结构体默认是**拷贝类型**：按值赋值、传参、返回都只是逐字节复制。想声明「这个类型握着
堆资源」（缓冲区、文件句柄……），就给它写一个 `impl Drop` —— 有了它，类型变成**移动
类型**，按值使用等于搬走，原变量之后不能再用，退出作用域时还会自动调用 `drop`。见下面
的[析构与 owned](#析构与-ownedimpl-drop)；判定规则和标准库里的清单见
[借用文档的「移动语义」](borrow.md#移动语义owned-类型)。

结构体本身没有别的所有权关键字：`struct Foo { ... }` 就是全部语法，`impl Drop` 是唯一
声明点。早期版本有一个 `struct Foo owned` 写法，现在已删除，`owned` 出现在那个位置会
报错并提示改成 `impl Drop`。

```text
struct Point {
    x: i32,
    y: i32
}

fn move(point: Point): Point {
    return Point { x: point.x + 1, y: point.y + 1 };
}

struct Box<T> {
    value: T,
}

let number: Box<i32> = Box<i32> { value: 42 };
```

- 结构体字面量使用 `TypeName { field: value, ... }`。
- 初始化时必须提供所有字段，字段名不能重复，也不能写不存在的字段。
- 可对非 `const` 结构体的字段赋值，例如 `point.x = 10;`、`point.inner.v = 1;`。目标的接收者
  可以是任意可寻址表达式：变量、引用参数（`point.x = 1` 里的 `&mut Point`）、`&mut self`、
  数组元素（`points[0].x = 1`）、指针解引用（`ptr[0].x = 1`）。写和读共用同一套地址计算，
  所以多级字段和单层字段的行为一致。
- 字段访问和方法调用的接收者都可以是任意表达式：变量、索引（`points[0].x`）、字段链
  （`outer.inner.v`、`board.origin.bump()`）、函数返回值（`make().x`、`make().shift(1)`），
  也可以链式接下去（`list.get(0).peek()`）。接收者在 AST 里是 `FunctionCallNode.receiver`，
  codegen 用同一套地址计算求值，所以「能求地址的都能当接收者」。
- 泛型结构体的类型实参能从字段值反推（`Box { value: 42 }` 就是 `Box<i32>`），也可以显式写出；
  编译器按实际使用的类型组合生成具体结构体。
- 字段类型可以是标量、`String`、`c_string`、指针、函数指针、枚举、结构体、泛型参数，也可以
  **是固定长度数组**（含多维和结构体元素）：`struct Buf { data: [i32; 4] }` 可以用
  `Buf { data: [1, 2, 3, 4] }` 或 `Buf { data: arr }` 初始化，也能整体赋值 `b.data = arr`
  和逐元素写 `b.data[0] = 9`。
- **结构体支持 `==` / `!=`**：逐字段、逐数组元素递归比较（嵌套结构体、数组字段、浮点、指针字段
  都支持；浮点按 ordered 比较，NaN 时 `==` 为 false、`!=` 为 true）。
  含 `String` 字段、`owned` 类型字段或载荷枚举字段的结构体仍然不能直接比较，会报
  `struct values cannot be compared directly; compare their fields one by one`；
  比较两个不同的结构体类型报 `cannot compare values of different struct types`。
  用例见 [`struct_equality.tp`](../tests/run-pass/types/struct_equality.tp)。
- **布局遵循 C ABI**：字段按声明顺序排列、按自然对齐插入填充、末尾补齐到最大字段对齐；
  布局按目标 DataLayout 计算，所以 `--target x86_64-unknown-none` 与宿主上一致（x86_64 SysV）。
  `sizeof(T)` 给出完整大小；字段偏移可以用 `((&s.field) as u64) - ((&s) as u64)` 验证。
  用例见 [`struct_layout.tp`](../tests/run-pass/types/struct_layout.tp)。
  `#[packed]` 关闭自然填充（字段按 1 字节对齐），`#[align(N)]` 强制结构体按 N 字节对齐；
  详见上面的[声明属性](#声明属性)。
- **按值递归不成立**：字段不能直接或间接（含经由数组）包含自身，否则类型大小无限，
  编译期报 `recursive type 'Node' has infinite size; field 'next' must be a pointer ('*Node')`。
  用 `*Node` 或 `&Node` 打断这条环就可以，这也是链表 / 树的常规写法。
- 方法写在 `impl Type { }` 块里，不在结构体体内，也不支持默认字段值。模块级函数也可以用
  结构体作为首个参数，之后通过 `value.method(...)` 调用；`impl` 方法脱糖后就是这种函数
  （见下面的 [trait 与类型约束](#trait-与类型约束)）。模块中的结构体可以被导入，类型名既能
  写裸名，也能写限定名 `alias.TypeName`（见 [`module.md`](module.md#限定类型名-aliastype)）。

### 枚举类型

枚举使用 `enum Name { ... }` 声明。成员可以不带载荷，也可以带一个或多个载荷类型，后者即
tagged union。

不带载荷的枚举在后端按 `i32` 表示，成员按声明顺序从 `0` 开始递增，因此可以用 `%d` 打印，
也可以用于比较、函数参数和函数返回值：

```text
enum Direction {
    Up,
    Down,
    Left,
    Right
}

fn turn(value: Direction): Direction {
    if (value == Direction.Left) {
        return Direction.Right;
    }
    return Direction.Up;
}
```

- 成员通过 `EnumName.MemberName` 访问，例如 `Direction.Left`。
- 成员列表支持可选尾逗号。
- 不支持自定义成员值；`Direction.Up` 为 `0`，`Direction.Right` 为 `3`。

### 带载荷枚举

成员可以携带载荷类型，同一个枚举里可以混用带载荷和不带载荷的成员：

```text
enum Shape {
    Circle(f64),
    Rect(f64, f64),
    Empty,
}

enum Message {
    Quit,
    Move(i32, i32),
    Write(String),
    ChangeColor(i32, i32, i32),
}
```

**构造**使用 `EnumName.MemberName(值...)`；不带载荷的成员不写括号：

```text
let circle: Shape = Shape.Circle(1.5);
let rect: Shape = Shape.Rect(3.0, 4.0);
let empty: Shape = Shape.Empty;
```

**解构**使用 `match`。每个分支匹配一个成员，圆括号里按顺序绑定该成员的载荷；分支体可以是
代码块，也可以是单条语句：

```text
match (shape) {
    Shape.Circle(radius) => {
        print("circle {}\n", radius);
    }
    Shape.Rect(width, height) => {
        print("rect {}\n", width * height);
    }
    Shape.Empty => {
        print("empty\n");
    }
}
```

通配分支用 `_`，它不绑定任何值：

```text
match (message) {
    Message.Move(x, y) => print("move {},{}\n", x, y);
    _ => print("other\n");
}
```

把分支放进函数里，每个分支 `return` 出自己的结果：

```text
fn area(shape: Shape): f64 {
    match (shape) {
        Shape.Circle(radius) => {
            return 3.141592653589793 * radius * radius;
        }
        Shape.Rect(width, height) => {
            return width * height;
        }
        Shape.Empty => {
            return 0.0;
        }
    }
    return 0.0;
}
```

`match` 已经覆盖全部成员，编译器据此认定函数的所有路径都返回值，所以末尾那句
`return 0.0;` 其实执行不到，删掉同样能通过检查（对比之下，`if` 少一个分支就会报
`may exit without returning a value`）。

**表达式形式**：分支写成 `模式 => 值` 时，整个 `match` 求出一个值。分支之间可以用逗号分隔，
也可以不写：

```text
let value: i32 = match (result) {
    Result.Ok(number) => number,
    Result.Err(message) => 0,
};
```

分支值可以是结构体，表达式本身也能直接用在 `return` 上，还可以嵌套：

```text
fn origin(shape: Shape): Point {
    return match (shape) {
        Shape.Dot(point) => point,
        Shape.Empty => Point { x: 0, y: 0 },
    };
}
```

表达式形式**必须写出目标类型**（变量声明的类型标注、返回值类型等），这一点和结构体字面量
一致。没有目标类型时编译器不知道按什么类型求每个分支的值，会直接报错——否则类型被猜错后
分支值会被静默截断。

约束与语义：

- `match` 的被匹配值必须是带载荷枚举类型的变量或表达式；不带载荷的枚举继续用 `==` 比较。
  表达式可以是函数调用（`match (pick())`）、下标（`match (arr[0])`）、字段访问
  （`match (canvas.shape)`、`match (frame.canvas.shape)`），也可以经由指针（`match (p[0].shape)`）。
- 分支必须覆盖全部成员，或者包含一个 `_` 通配分支，否则编译报错。
- 同一成员不能出现在两个分支里；绑定数量必须与成员的载荷数量一致。
- 载荷绑定的作用域是它所在的分支。
- 带载荷枚举是值类型，可以用作变量、函数参数和返回值，也支持 `sizeof`。
- 枚举值不能作为整体读取或比较，只能通过构造和 `match` 访问。具体内存布局是编译器的内部
  实现细节。

枚举可以声明类型参数，成员载荷里就能引用它们：

```text
enum Option<T> {
    Some(T),
    None,
}

enum Result<T, E> {
    Ok(T),
    Err(E),
}
```

构造时类型实参由目标类型推断，也可以显式写出来：

```text
let present: Option<i32> = Option.Some(42);
let absent: Option<i32> = Option.None;
let ok: Result<i32, String> = Result.Ok(200);

// 显式写法，和上面完全等价
let explicit: Option<i32> = Option<i32>.Some(42);
let absent_explicit: Option<i32> = Option<i32>.None;
```

两种写法生成的类型完全相同。显式写法多两项检查：类型实参数量要和枚举声明一致，每一项也要和
推断出的结果相符，所以写错了会直接报错而不是被静默忽略。实例化始终由目标类型驱动，因此
**没有目标类型时显式实参也帮不上忙**——`let x = Option<i32>.Some(42);` 会报
`generic enum construction needs a type annotation`，和结构体字面量一样需要类型标注。

`match` 的用法和非泛型一样，载荷绑定的类型由实例化后的成员载荷决定：

```text
fn unwrap_or(value: Option<i32>, fallback: i32): i32 {
    match (value) {
        Option.Some(inner) => {
            return inner;
        }
        Option.None => {
            return fallback;
        }
    }
    return fallback;
}
```

同一个泛型枚举的不同实例化（例如 `Option<i32>` 和 `Option<String>`）可以共存，实例化后的类型
也可以嵌套（`Option<Result<i32, String>>`）。类型实参数量不匹配、或者泛型枚举漏写类型实参，
都会编译报错。

带载荷枚举在编译器内部展开成一个同名结构体：字段 `0` 是 `i32` 判别标签，之后按声明顺序
展平各成员的载荷。因此 `sizeof(Shape)` 是所有载荷之和加上标签，而不是最大载荷的大小；这个
布局后续可能改得更紧凑。泛型枚举按实参实例化出各自的结构体，例如 `Option<i32>` 对应
`Option$i32`。

当前限制：

- 不支持递归载荷枚举：成员载荷不能是它自己，按值展开会导致无限大小。
- `match` 作为表达式时必须写出目标类型；作为语句时分支体可以是代码块或单条语句。
  表达式形式和语句形式不能混用——表达式形式的每个分支都必须给出值。
- 分支还不是完整的模式：`Shape.Dot(Point { x: 0, y: 0 })` 这类嵌套模式、以及分支守卫都
  还没有实现。
- 不支持嵌套模式和分支守卫。
- 构造时类型实参只能由目标类型推断或显式写出，没有目标类型时不能省略类型标注。

### 固定长度数组

数组是同类型、固定长度、栈上分配的局部变量，元素类型可以继续是数组：

```text
let values: [i32; 4] = [10, 20, 30, 40];
let zeros: [i32; 4] = [0; 4];
values[1] = 99;
print("{}\n", values[1]);

let matrix: [[i32; 3]; 2] = [[1, 2, 3], [4, 5, 6]];
matrix[1][0] = 40;
print("{}\n", matrix[1][0]);
```

- 数组字面量能推断时不必写标注：`let values = [10, 20, 30, 40];` 推成 `[i32; 4]`，元素类型
  由第一个元素决定（可以是结构体字面量或泛型调用的结果）。**空数组**没有元素可推，仍然要写
  每层元素类型和长度。`[value; N]` 可用于将同一个值重复初始化为长度为 `N` 的数组。
- 长度位置是整数字面量，`0x`/`0o`/`0b` 写法同样有效（`[i32; 0x4]`、`[0xFF; 0b10]`）。
- 嵌套字面量的每一层必须与声明形状一致；显式写出类型时逐层标注，例如
  `let matrix: [[i32; 3]; 2] = [[1, 2, 3], [4, 5, 6]];`。
- 下标可以是最多 64 位的整数表达式，每一维都会在运行时检查上下界。
- 多维数组只有索引到最终标量元素后才能用于表达式或赋值。
- 当前不支持整个数组**变量**或子数组赋值、数组参数和动态长度。函数可以返回固定长度数组，
  返回值可用于数组变量初始化、继续返回或索引表达式。
- 数组字面量可以直接出现在**要求数组值**的位置：`return [1, 2];`、结构体字段
  （`Buf { data: [1, 2, 3, 4] }`）、枚举载荷实参（`E.V([1, 2])`）。结构体的数组字段还能
  整体赋值（`b.data = arr`）。

### 指针类型

`*T` 表示指向 `T` 的裸指针，主要用于 Runtime ABI、引用传参和标准库容器。指针可以作为
变量、函数参数和函数返回值使用，也可以通过下标读写元素。`&value` 取得可写变量的地址并
产生 `*T`：

```text
import std.memory as memory;

fn increment(value: *i32): i32 {
    value[0] = value[0] + 1;
    return 0;
}

fn main(): i32 {
    let count: i32 = 0;
    increment(&count);

    let values: *String = memory.malloc(64);
    values[0] = "hello";
    values[1] = "tap";
    print("{} {}\n", values[0], values[1]);

    values = memory.realloc(values, 128);
    return memory.free(values);
}
```

目前可以对变量、结构体字段和数组/指针元素取地址，例如 `&value`、`&point.x` 和
`&values[index]`；`let value_ref = &value;` 可以自动推断出对应的指针类型。因为尚未实现
只读指针类型，`const` 常量不能取地址。**指针下标不会自动检查边界**，调用方必须保证容量
足够；但**空指针会检查** —— `*p`、`p[i]`、`p.field` 三条解引用路径都插了运行时守卫，
空指针时打印 `Null pointer dereference at 文件:行:列` 并以状态 1 退出，不会崩在 SIGSEGV。
普通程序优先使用标准库封装，例如 `std.memory` 和 `std.vec`，只有编写底层库、引用传参
或对接 C ABI 时才建议直接使用 `*T`。

**写「指针指向的那个值」用 `*p = v`。** 读写两个方向都支持：

```text
let count: i32 = 0;
let p: *i32 = &count;
*p = 5;                 // 等价于 C 的 *p = 5
print("{}\n", *p);      // 5
```

`p[0]` 是等价的写法（就是 `*(p + 0)`），两种都能用。`*p = v` 在解析期脱糖成 `p[0] = v`，
所以走的是同一条 codegen 路径。指向**结构体**的指针/引用还可以直接 `p.field = v`，不用
先解引用；整体赋值写 `*p = Point { ... }`。

下标是**指针算术**，不限于 0：`p[1]` 是 `*(p + 1)`，指向 `p` 后面的那个 `i32`。对单个值
的指针来说那是越界写，**编译器不检查也不会报错**（和 C 一样，`*T` 是「我自己负责」的
出口）。唯一会拦的是空指针：`*p`、`p[i]`、`p.field` 都插了运行时守卫，空指针时打印
`Null pointer dereference at 文件:行:列` 并退出。**引用 `&T` / `&mut T` 有更严的下标限制，见下一节。**

**指针与整数互转**用显式 `as`：`addr as *u8` 得到指针，`p as u64` 得到地址；
`0x3F8 as *u8` 可以直接访问物理地址。指针之间 `p as *u8` 是恒等转换（LLVM 不透明指针）。
`null as *T` 得到空指针。注意 `&` 优先级低于 `as`，函数地址转整数要写 `(&handler) as u64`。
浮点不能转指针。详见 [tap-syntax.md](tap-syntax.md) 3.3 节。

**指针算术与比较**：裸数据指针 `*T`（不含 `&T` 借用和函数指针）支持

- `p + n`、`n + p`、`p - n`：按元素大小缩放（`*i32 + 1` 前进 4 字节，`*u64 + 1` 前进 8 字节），
  `n` 必须是有符号/无符号整数；结果仍是 `*T`；
- `p - q`：同类型指针之差，返回 `i64` 的元素个数（`*T` 为 0 大小时报错）；
- `== != < > <= >=`：同类型指针按地址做无符号比较；指针和非指针比较、不同类型指针比较、
  `p + p`、整数减指针都会报错。

```text
let arr: [i32; 4] = [10, 20, 30, 40];
let p: *i32 = &arr[0];
let q: *i32 = p + 2;       // q[0] == 30
let d: i64 = q - p;        // 2
```

字符串字面量可以直接 `as` 成指针 / `c_string`：`let bytes: *u8 = "hi" as *u8;`
指向只读数据首地址（和 `"hi" as c_string` 一样，不复制）。用例见
[`pointer_arithmetic.tp`](../tests/run-pass/types/pointer_arithmetic.tp)。

**`volatile` 读写**（MMIO、寄存器、DMA 缓冲区）用指针内建方法：

```text
let uart: *u8 = 0x3F8 as *u8;
uart.write_volatile(0x41);          // store volatile i8
let byte: u8 = uart.read_volatile(); // load volatile i8
```

`p.read_volatile()` 返回 `*p` 类型的值，`p.write_volatile(v)` 是语句（不能当值用）。
底层生成带 `volatile` 标记的 `load`/`store`，优化器不会合并、消除或重排这些访问。
结构体字段可以先算地址再转成对应类型的指针：

```text
let field: *u64 = ((&POINT) as u64 + 8) as *u64;
field.write_volatile(42);
```

**原子操作**同样是指针内建方法，面向多核同步（自旋锁、计数器）：

```text
let lock: *u32 = ...;
if (lock.atomic_compare_exchange(0, 1, "acq_rel", "acquire") == 0) {
    // 拿到锁
    lock.atomic_store(0, "release");
}
atomic_fence("seq_cst");
```

`atomic_load` / `atomic_store` / `atomic_fetch_add/sub/and/or/xor` / `atomic_exchange` /
`atomic_compare_exchange` 支持 8/16/32/64 位整数元素，内存序用字符串字面量指定；
`atomic_compare_exchange` 返回操作前的旧值。完整清单与内存序约束见
[tap-syntax.md](tap-syntax.md) 5.7 节，用例见 [`atomics.tp`](../tests/run-pass/types/atomics.tp)。

### 借用类型 `&T` / `&mut T`

除了裸指针，tap 还提供两种**受检查**的引用：

```text
fn increment(value: &mut i32) {
    *value = *value + 1;
}

fn length_of(text: &String): uint {
    return text.len();
}

fn main(): i32 {
    let count: i32 = 41;
    increment(&mut count);        // 独占借用，借用期内 count 不能被别处读写
    print("{}\n", length_of(&count));
    return 0;
}
```

- `&T` 是共享借用：可以同时存在多个，但借出去之后源对象不能写。
- `&mut T` 是独占借用：借用期内源对象不能再被读、写或再借。
- 两者在机器码里和 `*T` 完全一样，检查全在编译期，没有运行时开销。
- `&mut T` 可以隐式退化成 `&T`（赋值、传参、方法接收者一律成立）；`&T` / `&mut T` 可以
  显式写成 `*T`（遗忘借用，此后不再检查）；裸指针要回到借用得显式写 `&*p`，只查类型、
  不查寿命（见 [`borrow.md`](borrow.md#转换规则)）。
- `mut` 只用于借用语法，不是变量修饰符。

**引用可以嵌套。** `&&T` 就是「指向 `&T` 的共享借用」，多层照样用下标逐层解：
`b[0]` 是 `&T`，`b[0][0]` 才是 `T`。词法层把两个 `&` 合并成 `&&`（表达式里它是逻辑与），
类型位置会自己拆开，所以 `&&T` 和 `& &T` 完全等价；`&&mut T` 表示外层共享、内层独占，
只能读不能写，要一路写进去得写 `&mut &mut T`。

```text
let x: i32 = 41;
let a: &i32 = &x;
let b: &&i32 = &a;
print("{}\n", b[0][0]);        // 41

let m: &mut i32 = &mut x;
let w: &mut &mut i32 = &mut m;
w[0][0] = 7;                   // 两层都是独占，可以写
```

**引用的下标规则和裸指针不同。** `&T` / `&mut T` 承诺「指向恰好一个 T」，所以：

- 指向**单个**对象（`&i32`、`&mut Point`…）时，下标只能是 `[0]`（等价于解引用）。
  写 `r[1]`、`r[i]` 直接报错 —— 指针下标没有边界检查，非零下标就是越界访问，
  会静默写坏内存。要读写那个对象用 `*r`。
- 指向**数组**（`&[T; N]`、`&mut [T; N]`）时，下标按**元素**算（先解引用一层），
  并且带运行时边界检查 —— `r[i]` 就是 `arr[i]`。

```text
let value: i32 = 1;
let r: &mut i32 = &mut value;
*r = 7;                 // 合法
print("{}\n", r[0]);    // 合法：等价于 *r
r[1] = 5;               // error: a reference to a single value can only be indexed with [0]

let arr: [i32; 3] = [1, 2, 3];
let ar: &mut [i32; 3] = &mut arr;
ar[1] = 9;              // 合法：写的是 arr[1]，越界会 panic
```

`*T` 不受这条限制：`p[i]` 就是 `*(p + i)`，越界与否由调用方保证（`std.memory` /
`std.vec` 的 `values[i]` 都靠这个）。

完整的检查规则、词法语义和当前限制见[借用与引用](borrow.md)。

### 函数返回值

写了 `: T` 的函数必须在所有路径返回值，否则报
`function 'f' may exit without returning a value`。

**省略 `: T` 表示无返回值**（void）。tap 没有 `void` 关键字，省略就是唯一的写法：

```tap
// 无返回值：落到末尾就是 ret void
fn report(label: c_string) {
    print("{}\n", label);
}

// 无返回值函数可以写裸 return; 提前退出，但不能带值
fn classify(value: i32) {
    if (value > 0) {
        print("positive\n");
        return;
    }
    print("non-positive\n");
}
```

无返回值函数的调用**只能作语句**。把它当值用会报
`function 'report' returns no value and cannot be used in an expression`：

```tap
let text: String = report("x");   // 错误
report("x");                      // 正确
```

有返回值的函数不能写裸 `return;`，报 `function must return a value`。
函数指针类型沿用同一套规则，见 `extern.md` §3.3。

### 泛型函数

函数名后使用 `<T>` 声明类型参数，调用时可以显式指定类型，也可以由函数实参或目标返回类型
推断。类型实参直接写成 `identity<i32>(value)`，不需要 `::`：

```text
fn identity<T>(value: T): T {
    return value;
}

fn first<T, U>(left: T, right: U): T {
    return left;
}

fn main(): i32 {
    let inferred: i32 = identity(42);
    let explicit: String = identity<String>("tap");
    let selected: String = first("left", 10);
    return inferred;
}
```

编译器会在 LLVM Codegen 前按实际类型为每组调用生成具体函数，即编译期单态化；运行时不保存
泛型类型信息。同一个泛型参数在一次调用中必须推断为兼容类型，无法推断或显式类型实参数量
不匹配时会报错。泛型结构体使用相同的尖括号语法，例如 `Box<i32>`。类型约束见下面的
[trait 与类型约束](#trait-与类型约束)；当前不支持默认类型实参。

### trait 与类型约束

`trait` 声明一组方法签名，用来约束泛型类型参数；`impl` 为具体类型提供实现：

```text
trait Show {
    fn show(self): String;
    fn label(self, prefix: String): String;
}

struct Point { x: i32 }

impl Show for Point {
    fn show(value: Point): String { return "point"; }
    fn label(value: Point, prefix: String): String { return prefix; }
}

fn describe<T: Show>(value: T): String {
    return value.show();
}
```

- **`self` 是接收者标记**（不带类型标注），trait 方法必须带它；其余参数照常写 `name: type`。
- **`impl` 里的方法就是普通的顶层函数**，第一个参数是接收者。编译器在解析时给方法名加上类型
  后缀（`show` → `show$Point`），避免多个类型实现同一 trait 时撞名；`value.show()` 走的仍然是
  普通的方法查找，没有新增分派机制。
- **约束在单态化时检查**：`describe<Point>(p)` 会检查「Point 实现了 Show 吗」，没有就报
  `type 'Point' does not implement trait 'Show' required by 'T'`。多个约束用 `+` 分隔
  （`T: Show + Clone`）。
- **签名在模块加载完统一校验**：每个 `impl` 块都要满足 trait 声明 —— trait 里的方法一个都不能
  少，且参数个数（含接收者）、每个参数类型、返回类型、以及接收者类型（必须是 impl 的目标类型）
  都要对得上。trait 和 impl 分属不同模块时同样能比对。诊断示例：

  ```text
  error: method 'label' parameter 2 has type 'i32', but trait 'Show' declares 'String'
  error: method 'show' returns 'i32', but trait 'Show' declares 'String'
  error: method 'show' has 2 parameters, but trait 'Show' declares 1
  error: method 'render' is not a member of trait 'Show'
  error: method 'show' takes 'Circle' as its receiver, but impl is for 'Point'
  error: impl of trait 'Show' for 'Point' is missing method 'label'
  ```

- trait 名和 impl 在整个程序里可见（trait 名不参与模块私有改名）。

#### Display：print 的文本表示

Prelude 里有一个 `Display` trait，只有一个方法：

```text
pub trait Display {
    fn to_string(&self): String;
}
```

实现它之后，`print(value)` 和 `print("v={}", value)` 都会调用 `to_string()`；`std.vec`
也为 `Vec<T: Display>` 提供了实现。规则和边界见[标准库](std.md#display-与自定义类型)。

```tap
struct Point { x: i32, y: i32 }

impl Display for Point {
    fn to_string(&self): String {
        return "point";
    }
}
```

#### 借用接收者 `&self` / `&mut self`

接收者有三种写法，语义完全不同：

| 写法 | impl 里首参类型 | 调用时发生什么 |
| --- | --- | --- |
| `self` | `T` | 传一份副本，方法改不到调用方 |
| `&self` | `&T` | 传地址，只读（方法体里写 `self.x` 会报错） |
| `&mut self` | `&mut T` | 传地址，可写，且要求接收者当前没有别的借用 |

impl 里直接写 `self` 即可，**不用重复类型**——它的类型就是 impl 的目标类型：

```text
impl Api for Counter {
    fn value(self): i32 { return self.value; }     // 按值
    fn scaled(self, factor: i32): i32 {            // 按值 + 普通参数
        return self.value * factor;
    }
    fn label(&self): String { ... }                // 共享借用
}
```

按值接收改的是副本：`counter.bump()` 里写 `self.value = ...` 不会影响调用方的 `counter`。
想改到调用方就用 `&mut self`。

```text
trait Shape {
    fn area(&self): i32;
    fn grow(&mut self, delta: i32);
    fn width(&self): &i32;
}

impl Shape for Rect {
    fn area(&self): i32 { return self.width * self.height; }
    fn grow(&mut self, delta: i32) { self.width = self.width + delta; }
    fn width(&self): &i32 { return &self.width; }
}

let r: Rect = Rect { width: 3, height: 4 };
r.grow(1);                    // 直接改 r 本身，没有写回
let w: &i32 = r.width();      // 方法返回借用
```

几条要点：

- **脱糖成一个普通参数**：`&self` 就是「名字叫 `self`、类型是 `&T` 的参数」。所以方法体里的
  `self.x` 和任何引用变量的字段访问走同一条路径，不需要为它开特例。
- **调用点自动取地址**：方法要 `&T`、接收者是 `T` 时，编译器补一个取地址；接收者本身已经是
  `&T` 时直接沿用，是 `&mut T` 时按能力收窄当 `&T` 用。裸指针 `*T` 不参与自动取地址 ——
  没有借用承诺的指针不能直接当借用传。
- **接收者模式必须和 trait 声明一致**，`&self` 与 `&mut self` 不能互相顶替：
  `error: method 'peek' takes '&Point' as its receiver, but trait 'Peek' declares '&mut self'`
- **方法可以返回借用**（`fn width(&self): &i32`），借的是 `self` 指向的存储。这要求函数签名
  满足[借用规则](borrow.md#4-返回借用的函数必须只有一个引用参数)：返回引用的函数必须恰好有
  一个引用参数 —— 对 `&self` 方法来说，接收者就是那一个。
- **借用会跟着方法调用走**：`let w = r.width();` 之后 `r` 就被借走了，改 `r` 或调 `&mut self`
  方法都会报错，直到 `w` 离开作用域。

#### 固有 impl（没有 trait 的 impl）

想给一个类型加方法，不必先造一个只用一次的单方法 trait —— 直接写 `impl Type { }`：

```text
struct Counter { value: i32 }

impl Counter {
    fn get(&self): i32 { return self.value; }
    fn bump(&mut self, delta: i32) { self.value = self.value + delta; }
}
```

- **脱糖结果和 trait impl 完全一样**：`bump` 变成 `bump$Counter` 这个顶层函数，所以方法查找、
  借用检查、Codegen 一条特例都没有。`impl` 后面那个名字后面跟 `for` 才是 trait 实现，不跟就是
  目标类型。
- **它不满足任何 trait 约束**：`fn f<T: Peek>(v: &T)` 要求的是 `impl Peek for T`，光有
  `impl Point { fn peek }` 不算，调用处报
  `error: type 'Point' does not implement trait 'Peek' required by 'T'`。
- **同名冲突直接报错**：固有 impl 和 trait impl 定义了同名方法时会撞成同一个符号，报
  `error: duplicate function definition 'peek$Point'`（并给出前一处定义的位置）。v1 不做
  「固有优先」的消歧。
- **目标类型必须存在**：固有 impl 没有 trait 声明可以对照，所以这里额外查一次类型名 ——
  `impl Piont { }` 报 `error: no type named 'Piont' for inherent impl`，不会让方法一声不响
  地变成谁都调不到的 `get$Piont`。
- **方法默认模块私有**：写 `pub fn get(...)` 才跨模块可调，跨模块调用私有方法报
  `error: method 'get' of type 'Counter' is private; add 'pub' to its declaration`。
  trait impl 的方法不需要 `pub` —— 那是 trait 契约的一部分，可见性跟着 trait 走。
  详见 [module.md 的「impl 方法的可见性」](module.md#impl-方法的可见性)。

**关联函数（没有接收者）**：`impl` 里不写 `self` 的函数是关联函数，用 `类型名.函数名(实参)` 调用，
不带隐式接收者：

```text
impl Point {
    fn origin(): Point { return Point { x: 0, y: 0 }; }
    fn at(x: i32, y: i32): Point { return Point { x: x, y: y }; }
}

let a: Point = Point.origin();
let b: Point = Point.at(3, 4);
```

- 调用点按「调用名里的类型名 + 函数名」匹配脱糖后的 `函数名$类型名`，参数个数必须等于实参个数
  （没有 self 可传）；跨模块同样受 `pub` 可见性约束。
- 类型名可以带模块限定（`http.Response.new()`），取最后一段和 impl 的目标类型比较。
- 泛型 impl 的关联函数同样支持（`impl Vec<T> { pub fn new(): Vec<T> }`）：调用点按
  显式泛型实参（`Vec.new<i32>()` 或 `Vec<i32>.new()`）或期望类型 / 实参推断 `T`，
  单态化成 `new$Vec$i32`。两种显式写法不能同时出现。
  标准库的 `Vec` 提供关联函数形态的 `Vec.new<T>()`，和自由函数 `vec.new<T>()` 等价。
  约束与普通泛型函数一致（推断不出 `T` 时报 `cannot infer generic type parameter`）。

**v1 的边界**：没有关联类型、默认方法、`dyn` / 运行时多态和运算符重载；trait 方法自身不能是泛型
（impl 的方法可以，见下）；方法接收者只能是结构体（枚举当接收者会报
`error: undefined struct type`，trait impl 和固有 impl 都一样）。

`impl` 的目标类型可以带**类型参数**（`impl Show for Vec<T>` / `impl Vec<T>`）：头里的 `<T>`
在解析时被并进块内每个方法的类型参数，脱糖出来的 `show$Vec` 由单态化按实参改成
`show$Vec$i32`，和结构体实例名（`Vec$i32`）共用同一套后缀。所以一个 impl 能同时服务
`Vec<i32>` 和 `Vec<String>`，`&self` 简写也会补成完整的 `&Vec<T>`。**具体实例的 impl**
（`impl Show for Vec<i32>`）还不支持，它会和模板 impl 重叠，需要先做 coherence 判定。

#### 析构与 owned：`impl Drop`

`Drop` 声明在 Prelude 里，不需要导入：

```text
pub trait Drop {
    fn drop(&mut self);
}
```

为一个结构体实现它，等于**同时**声明了两件事：

- **类型成为移动类型**：按值赋值 / 传参是搬走，原变量之后不能再读
  （`error: use of moved value 'a'`）。少了这一半，复制出来的两份会在退出作用域时各
  析构一次，同一份资源释放两遍。
- **离开作用域时自动调用 `drop(&mut self)`**：包括被覆写、退出嵌套作用域，以及作为
  字段被外层结构体递归析构。顺序是声明的逆序。

```text
struct Conn {
    id: i32,
}

impl Drop for Conn {
    fn drop(&mut self) {
        print("close {}\n", self.id);
    }
}
```

- **这是唯一的所有权声明**：没有 `struct T owned` 那样的第二个关键字，写了 `impl Drop`
  就等于 owned。没写 `impl Drop` 的结构体也不会漏——它的字段里只要有一个 String 或
  另一个 owned 类型，编译器照样会递归析构（`StringBuilder { buffer: Bytes }` 就是靠
  字段这一层释放的）。只有「字段全是标量/指针、自己握着 malloc 出来的内存」的类型才
  必须显式实现 `Drop`。
- **泛型同理**：`impl Drop for Box<T>` 会被单态化成 `drop$Box$i32`（和 `Box$i32` 共用后缀），
  `Box<i32>` 与 `Box<String>` 各自一份析构。
- **收 `&mut self` 而不是 `self`**：析构之后值仍占着那块存储，拿到可变借用才能把句柄
  置空 —— `File` / `Socket` 靠这一点做到「关闭后重复关闭安全」。写 `&self` 会被签名校验
  拒绝：`method 'drop' takes '&Handle' as its receiver, but trait 'Drop' declares '&mut self'`。
- **分工：非 String 资源归析构函数，String 字段归编译器**。找到自己的析构函数之后，
  编译器不再逐字段递归释放 —— 缓冲区、句柄这些要在 `drop` 里自己还（std 的 `free` /
  `close` 就是这么写的）。唯一的例外是 `String` 字段：它是引用计数值，而 retain / release
  是编译器私有的（tap 侧没有 API 能放掉一份引用），所以 `drop` 返回之后编译器会统一
  release 一遍字段里的 String。
- **枚举暂不支持**：`impl Drop for Shape`（枚举）报
  `error: impl Drop is not supported for enum 'Shape' yet`；目标类型不存在时报
  `error: no type named 'NoSuchType' for impl Drop`，不会让 impl 一声不响地失效。
- **跨模块同样生效**：类型和 impl 写在模块里，使用方只拿类型来用，析构调用点由 Codegen 在
  使用方的函数里插入。
- **move 检查对省略标注的 `let` 同样生效**：`let c: Conn = ...` 和 `let c = Conn { ... }`
  都会拦「搬走之后再读」—— Sema 在借用检查之前就把推断出来的类型写回声明，不写标注
  不会让这层检查失效。

### 泛型动态数组

标准库通过 `std.vec.Vec<T>` 提供泛型动态数组：

```text
import std.vec.{self as vec, Vec};

fn main(): i32 {
    let values: Vec<String> = vec.new();
    values.push("hello");
    values.push("tap");
    print("{}\n", values.get(1));
    values.free();
    return 0;
}
```

`Vec<T>` 通过堆内存保存元素，`push` 会在容量不足时自动扩容。`get` 和 `set` 会检查索引
是否小于 `len`，越界时终止程序。

写操作接收 `&mut Vec<T>`，直接改调用方那个容器，不再需要「返回新结构体再写回」；
`get_ref` 返回 `&T`，拿到引用后容器在引用存活期间不能再改（扩容会让它悬垂）。
详见[标准库文档](std.md)。

### 动态字节与字符串构建

`std.bytes.Bytes` 提供拥有型可变字节缓冲区，用于任意二进制数据（文件、管道、Socket、
图像、协议报文），支持追加字符串或单个 `u8`、按下标读写、清空并复用容量，以及复制为
`String`（`to_string_validated()` 会校验 UTF-8）。`String.len()` 返回 UTF-8 原始字节长度，
`String.char_count()` 返回 Unicode 码点数量。`std.string_builder.StringBuilder` 在它之上提供面向
字符串构建的 `append()` 和 `append_byte()`。两个容器都持有堆内存，使用结束后应调用
`free()`（或交给 `Drop` 自动回收）；详细 API 和示例见[标准库文档](std.md)。
