# Tap 语言参考（单文件版）

> 目的：把这一个文件丢给 AI（或新人），读完就能写出、读懂、改对 Tap 代码。
> 内容按「词法 → 类型 → 顶层声明 → 语句 → 表达式 → 模块 → 语义 → 标准库 → 错误写法」
> 排列，规则全部对齐当前编译器实现（`src/lexer.c` / `src/parser.c` 为准）。
> Tap 是静态类型、编译到 LLVM IR 的语言，语法接近 Rust/Go 的混合体，但**不是**二者的子集。

## 1. 最小可运行程序

```tap
fn main(): i32 {
    print("Hello tap! 你好，世界！\n");
    return 0;
}
```

- 源文件扩展名 `.tp`（`.tap` 也接受）。
- 入口是 `main`：可以省略返回类型（等价于无返回值），也可以写 `: i32`。
- `print` 来自自动加载的 `std/prelude.tp`，不需要 import。

## 2. 词法

### 2.1 注释

```tap
// 行注释，到行尾
/* 块注释，
   可以跨行 */
```

### 2.2 标识符

`[A-Za-z_][A-Za-z0-9_]*`，区分大小写。**不支持中文/Unicode 标识符**（字符串里可以随便写）。

### 2.3 关键字（全部，共 46 个）

```text
alignof  as  asm  bool  break  char  const  continue  c_string  else  elseif  enum  extern
f32  f64  false  fn  for  i8  i16  i32  i64  i128  if  impl  import  int  let  match  mut
null  offsetof  pub  return  sizeof  String  struct  trait  true  u8  u16  u32  u64  u128
uint  while
```

`void` 不是关键字——**省略返回类型就是无返回值**。

### 2.4 数字字面量

| 写法 | 例子 | 说明 |
|---|---|---|
| 十进制 | `123`、`1_000_000` | `_` 只能夹在数字之间 |
| 十六进制 | `0xFF`、`0xff` | 前缀 `0x`/`0X` |
| 八进制 | `0o17` | 前缀 `0o`/`0O` |
| 二进制 | `0b1010` | 前缀 `0b`/`0B` |
| 浮点 | `1.5`、`1e10`、`1.5e-3`、`2E+8` | 有小数点或指数即浮点 |

- 没有类型后缀（没有 `1u8`、`1.0f64` 这种写法）。
- 整数字面量默认 `i32`；浮点字面量默认 `f32`。目标类型由声明位置/上下文决定，
  `let x: i64 = 1;` 里的 `1` 会按 `i64` 生成。
- 进制写法的值同样可以按上下文变宽，`0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF` 能当 `u128` 用。

### 2.5 其它字面量

```tap
true         false          // bool
null                       // 空指针，只能给指针类型
'a'  '中'  '😀'  '\n'       // char：单引号，恰好一个 Unicode 码点
"文本"                      // String
```

### 2.6 字符串转义

| 转义 | 含义 | 转义 | 含义 |
|---|---|---|---|
| `\n` | 换行 | `\\` | 反斜杠 |
| `\r` | 回车 | `\"` | 双引号 |
| `\t` | 制表符 | `\'` | 单引号 |
| `\b` | 退格 | `\/` | 斜杠（方便写 JSON） |
| `\f` | 换页 | `\xNN` | 1 字节，恰好两位十六进制 |
| `\v` | 垂直制表 | `\u{...}` | 1–6 位十六进制 Unicode 码点 |
| `\0` | NUL | `\` + 换行 | 续行：吞掉换行和下一行前导空白 |

- 未知转义（如 `\d`）是**编译错误**，不会被原样保留。
- `\u` 必须带花括号：`\u{4E2D}`；码点上限 `0x10FFFF`，代理区 `D800–DFFF` 报错。
- 字符串可以含内嵌 NUL（`\0`、`\x00`、`\u{0}`），长度按解码后的字节数记，不会被截断。
- 字符串本身支持直接写多行（换行就是换行字符）。

### 2.7 运算符

```text
+  -  *  /  %  ++  --  =  ==  !=  <  >  <=  >=  !  &&  ||  &  |  ^  ~
(  )  {  }  [  ]  ;  ,  :  .  =>  ?  ...
```

## 3. 类型

### 3.1 基本类型

| 类别 | 类型 |
|---|---|
| 有符号整数 | `i8` `i16` `i32` `i64` `i128`，`int`（= 指针宽度，64 位） |
| 无符号整数 | `u8` `u16` `u32` `u64` `u128`，`uint`（= 指针宽度） |
| 浮点 | `f32` `f64` |
| 其它标量 | `bool`、`char`（Unicode 码点，底层 u32） |
| 文本 | `String`（`{ ptr, len }` 值类型，UTF-8，不是 C 字符串）、`c_string`（C 的 `const char *`） |
| 空 | 省略返回类型即无返回值，没有 `void` 关键字 |

### 3.2 复合类型语法

```text
[T; N]              固定长度数组，N 必须是正整数字面量（`[i32; 4]`、`[i32; 0x4]`；N ≥ 1）
*T                  原始指针（`*i32`、`*u8`）
*fn(T1, T2): R      函数指针（省略 `: R` 表示无返回值；取值写 `&函数名`）
&T                  共享借用
&mut T              独占借用
&[T] / &mut [T]     切片：胖指针 `{ptr, len}`（元素指针 + 元素个数）；裸 `[T]` 不能单独作类型
Name                具名类型（struct / enum）
mod.Name            带模块前缀的具名类型（`vec.Vec`）
Name<T1, T2>        泛型实例（`Vec<i32>`、`Result<i64, String>`）
&&T                 等价于 `&(&T)`（词法把两个 `&` 合成 `&&`，类型位置会拆开）
```

### 3.3 类型转换

只有显式 `as` 一种写法，可链式。支持的方向就这几类：

| 方向 | 例子 |
|---|---|
| 整数 → 整数 | `n as i8`（窄化按位截断）、`wide as i32` |
| 整数 → 浮点 | `n as f64` |
| 浮点 → 浮点 | `x as f32` |
| 整数 → 指针 / 函数指针 | `0x3F8 as *u8`、`addr as *fn()`（先按符号扩展到指针宽度，再 `inttoptr`） |
| 指针 → 整数 | `ptr as u64`（`ptrtoint` 后按目标位宽截断/零扩展） |
| 指针 ↔ 指针 | `ptr as *u8`（不透明指针，恒等） |
| `null` → 指针 | `null as *u8` |
| 字符串字面量 → 指针 / `c_string` | `"hi" as *u8`、`"hi" as c_string`（直接取只读数据首地址） |
| String ↔ c_string | `s as c_string`（零拷贝取内部指针）、`c as String`（扫到第一个 NUL） |

指针/整数转换的边界：

- `&` 的优先级比 `as` 低，函数地址转整数要写括号：`(&handler) as u64`，不能写 `&handler as u64`。
- 整数字面量直接 `as` 成更宽的整数或指针时，按目标宽度从字面量原文构造常量（`0x0000deadbeef0000 as *u8`、`0x123456789abcdef0 as u64` 不会先截断成 i32）；非字面量表达式仍按自身类型扩展。
- 窄整数转指针时，无符号类型零扩展、有符号类型符号扩展；指针转窄整数按位截断。
- `c_string` 在类型系统里是标量，但底层是指针，同样参与上述转换（`addr as c_string`、`c as u64`）。

文本转数值不在 `as` 里：解析可能失败，而 `as` 没有错误通道。统一用 `std.parse` 的
`parse_i64` / `parse_u64` / `parse_bool` / `parse_f64`，失败通过 `Result.Err` 返回。

**不支持**的方向（会编译报错）：

```tap
let i = 1.5 as i32;      // error: cannot cast f64 to i32（浮点不能转整数）
let f = 1.5 as *u8;      // error: cannot cast f64 to pointer（浮点不能转指针）
let p = arr as *i32;     // error: cannot cast a non-scalar value to pointer（数组不是标量）
let f = "1.5" as f64;    // error: cannot cast String to f64 (parse text with std.parse.parse_f64)
let n = "42" as i32;     // error: cannot cast String to i32 (parse text with std.parse.parse_i64)
let ok = "true" as bool; // error: cannot cast String to bool (parse text with std.parse.parse_bool)
let x = null as i32;     // error: cannot cast null to i32
```

赋值/传参/返回时的隐式转换只允许：整数之间、浮点之间、int → float，以及 `String` → `c_string`、
`&[T; N]` → `&[T]`（数组引用降级为切片）、`&mut [T]` → `&[T]`（可变性收窄）。
`bool`、`char` 不参与隐式数值转换（`let x: i32 = true;` 是错误），`char` 与整数只能显式互转。

### 3.4 切片 `&[T]` / `&mut [T]`

切片是对一段连续元素的借用，底层是胖指针 `{ ptr, len }`（元素指针 + 元素个数）。
和 `&T` 的单指针表示不同：`&[T]` 的 `is_slice` 为 1、`is_pointer` 为 0。

```tap
fn sum(values: &[i32]): i32 {
    let total: i32 = 0;
    let i: uint = 0;
    while (i < values.len()) {
        total = total + values[i];
        i = i + 1;
    }
    return total;
}

fn fill(values: &mut [i32]) {
    let i: uint = 0;
    while (i < values.len()) {
        values[i] = 10;
        i = i + 1;
    }
}

fn main(): i32 {
    let a: [i32; 3] = [1, 2, 3];
    print("{}\n", sum(&a));   // `&[i32; 3]` 降级成 `&[i32]`，长度编译期填入
    fill(&mut a);
    let s: &[i32] = &a;
    return s.len() as i32;
}
```

- 裸 `[T]` 不是合法值类型，必须写成 `&[T]` / `&mut [T]`（裸写报
  `slice type '[T]' must be used behind a reference`）。
- 构造：`&数组` / `&mut 数组` 自动降级；`&mut [T]` 也能传给 `&[T]` 参数。
- 方法：`s.len()` 返回 `uint`（O(1)，读胖指针第 2 个字段）。
- 子切片：`s.slice(start, end)` 返回借用自 `s` 的 `&[T]` / `&mut [T]`（与接收者同
  可变性），范围按 `0 <= start <= end <= len` 做运行时检查，越界打印
  `Slice range out of bounds` 并退出。
- 下标：`s[i]` 读写都做运行时边界检查，越界打印 `Slice index out of bounds` 并退出。
- 泛型：`fn count<T>(values: &[T])` 按元素类型单态化，`&arr` 能匹配 `&[T]`。
- 标准库：`Vec.as_slice` / `Vec.as_mut_slice`、`Bytes.as_slice` / `Bytes.as_mut_slice`、
  `String.as_bytes()` 都返回切片。
- 借用：切片借用源数组 / 容器，切片存活期间源对象不能被改写、搬走或扩容。

## 4. 顶层声明

```text
程序     := { 顶层项 }
顶层项   := {属性} ['pub'] ( fn | extern_fn | struct | enum | const | let | trait | impl ) | import
```

- 顶层只有这几种：`import`、`fn`、`extern fn`、`struct`、`enum`、`const`、`let`（可变全局）、`trait`、`impl`。
  **没有** `mod` 块、没有 `use`、没有前置声明。
- `pub` 只能修饰 `fn` / `const` / `let` / `struct` / `enum` / `trait`；写 `pub import`、`pub impl` 是错误。
- 不写 `pub` 的顶层符号是**模块私有**：别的模块 import 不到，也不会占用全局名字。
- 函数可以调用后面才定义的函数，互相递归也没问题。

### 4.1 函数

```text
['pub'] 'fn' 名字 ['<' 类型参数 {',' 类型参数} '>'] '(' [参数表] ')' [':' 返回类型] 块
类型参数 := 标识符 [':' 约束 {'+' 约束}]
参数表   := 参数 {',' 参数} [',' '...']     // '...' 变参必须在最后
参数     := 标识符 [':' 类型]                // 省略类型 = i32（不推荐）
```

```tap
pub fn add(a: i64, b: i64): i64 {
    return a + b;
}

fn identity<T>(value: T): T {
    return value;
}

fn describe<T: Show>(value: T): String {   // 带 trait 约束
    return value.show();
}

fn copy_out<T: Copy>(values: &Vec<T>, index: uint): T {   // 内建的 Copy 约束
    return values.get(index);
}
```

`Copy` 是内建约束（不是 trait 声明）：标量、指针、借用、`String`、只由 Copy 字段拼成的
聚合满足它，实现了 `Drop` 的类型不满足。标准库用它把「按值拷贝」的接口限制在安全的类型上 ——
`Vec.get<T: Copy>` 就是这样：owned 元素要按值拷出来会变成两份都拥有同一块资源，
编译期直接报错，指向 `get_ref`。

`extern fn` 只有签名、没有函数体，结尾是分号。变参 `...` 只能出现在这种 C 声明里，
或者原样转发给另一个变参函数：

```tap
extern fn getchar(): i32;
extern fn printf(format: c_string, ...): i32;

fn log(fmt: c_string, ...): i32 {   // 普通函数的变参只能转发，不能自己解析
    return printf(fmt, ...);
}
```

### 4.2 struct

```text
['pub'] 'struct' 名字 ['<' 类型参数 '>'] '{' 字段 {',' 字段} [','] '}'
字段 := 标识符 ':' 类型
```

```tap
struct Point {
    x: i32,
    y: i32,
}
```

- 至少一个字段；**不支持默认字段值**、不支持字段省略初始化。
- struct 是值类型：赋值、传参、返回都是拷贝。
- 想让一个类型**拥有堆资源**（缓冲区、文件句柄……），就给它实现 Prelude 的 `Drop`
  trait（见 [4.5 的 `impl Drop`](#45-trait-与-impl)）。有了 `impl Drop`，它就不是拷贝
  类型而是**移动类型**：按值使用等于搬走，原变量之后不能再用，退出作用域时自动调用
  `drop`。详见[借用文档的「移动语义」](borrow.md#移动语义owned-类型)。
- **没有 `struct Foo owned` 这个写法了**（早期版本有）：所有权只由 `impl Drop` 声明，
  把 `owned` 写在结构体名后面会报
  ``error: `owned` is no longer a keyword; declare `impl Drop for <type>` instead``。

```tap
pub struct Vec<T> {
    data: *T,
    len: uint,
    cap: uint,
}

impl Drop for Vec<T> {     // 声明「Vec 握着那块缓冲区」
    fn drop(&mut self) {
        memory.free<T>(self.data);
    }
}

struct Point {             // 字段全是标量：默认是 Copy，按值传参就是复制
    x: i32,
    y: i32,
}
```

### 4.3 enum

```text
['pub'] 'enum' 名字 ['<' 类型参数 '>'] '{' 成员 {',' 成员} [','] '}'
成员 := 标识符 ['(' 类型 {',' 类型} ')']
```

```tap
enum Color {
    Red,
    Green,
    Custom(u8, u8, u8),    // 带载荷
}
```

- 至少一个成员；载荷类型可以是多个。
- 构造：`Color.Red`、`Color.Custom(1, 2, 3)`。
- **所有成员都没载荷**时，枚举值只能用 `==` / `!=` 比较，不能 `match`（见 §5.5）。
- 泛型枚举构造要能推出类型实参，推不出就显式写：`Result<i64, String>.Ok(1)`；
  否则报 `generic enum construction needs a type annotation`。

### 4.4 const

```tap
const MAX: i32 = 100;          // 顶层常量，类型必须显式写
pub const PI: f64 = 3.14;      // 跨模块可见
```

局部也可以用 `const`，规则相同（必须写类型、必须初始化）。

### 4.4.1 顶层可变全局 `let`

顶层 `let` 声明可变全局变量，**必须显式写类型**，`pub` 控制跨模块可见：

```tap
let GDT: [u64; 3] = [0, 0, 0];            // 可变全局数组
pub let CURRENT: *u8 = null;              // 跨模块可见的全局指针
let TICKS: u64 = 0;
```

- 初始化器必须是编译期常量表达式：字面量、算术/位运算/移位/比较/逻辑、`sizeof`、`as` 转换、引用其他 `const`、`null` 或常量 cast 出来的指针、字符串/指针/数组/结构体字面量（字段递归常量）。`String` 常量支持 `+` 拼接（两侧可以是字面量、其他 `String` 常量或嵌套拼接，编译期拼好落成一份静态字符串）：
  ```tap
  const GREETING: String = "hello" + ", " + NAME;
  ```
- 全局变量可以读写、取地址（`&GDT[1]`、`&TICKS`）、作为 `&mut` 借用传给函数；`const` 仍然禁止赋值和取可变地址。
- 可变全局可以包含 `String`：赋值时按引用计数 retain 新值、release 旧值（临时值直接接管）。
- 与顶层 `const` 共享同一套模块导出与可见性规则（`模块.名字`）。

### 4.5 trait 与 impl

```text
['pub'] 'trait' 名字 '{' { 'fn' 方法名 '(' 'self' 接收者... ')' [':' 返回类型] ';' } '}'

'impl' [trait名 'for'] 类型名 ['<' 类型参数列表 '>'] '{' { ['pub'] 'fn' ... 方法体 } '}'
```

```tap
trait Show {
    fn show(self): String;              // 接收者必须是 self / &self / &mut self
}

struct Point { x: i32, y: i32 }

impl Show for Point {                   // trait 实现
    fn show(self): String {
        return "point";
    }
}

impl Point {                            // 固有 impl（没有 trait）
    fn sum(&self): i32 {
        return self.x + self.y;
    }
    pub fn scale(&mut self, k: i32) {   // 固有 impl 的方法默认模块私有，pub 才跨模块
        self.x = self.x * k;
    }
}

struct Box<T> { value: T }

impl Show for Box<T> {                  // 泛型目标：一个 impl 覆盖所有实例
    fn show(self): String {
        return "box";
    }
}
```

- 方法体里接收者三种写法都行：`fn f(self)`（按值，拿到副本）、`fn f(&self)`、`fn f(&mut self)`；
  也可以照普通参数写成 `fn f(v: Point, ...)`，效果与 `self` 相同。
- trait 方法只能声明签名，不能有默认实现；trait 不支持关联类型、`dyn`、运行时多态。
- 同一个类型可以既有一个 trait impl，又有自己的固有 impl（方法名别撞）。
- `impl` 的目标类型可以带类型参数：`impl Show for Vec<T>` / `impl Vec<T> { }`，头里的 `<T>`
  会分发给块内每个方法，一个 impl 同时服务 `Vec<i32>` 和 `Vec<String>`。
- 不能为**具体实例**写 impl（`impl Show for Vec<i32>` 报
  `impl for a concrete generic type is not supported yet`）；它在语义上和模板 impl 重叠，
  要先有 coherence 判定。

#### 析构：`impl Drop`

`Drop` 声明在 Prelude 里（`pub trait Drop { fn drop(&mut self); }`），不用导入。实现它
同时得到两个效果，**这也是声明「这个类型握着资源」的唯一写法**：

- 类型变成**移动类型**：按值赋值 / 传参是搬走，原变量之后不能用（`error: use of moved
  value 'a'`）。
- 离开作用域时自动调用 `drop(&mut self)`：包括被覆写、退出嵌套作用域、作为字段被外层
  结构体递归析构。顺序是声明的逆序。

```tap
struct Conn { id: i32 }

impl Drop for Conn {
    fn drop(&mut self) {
        self.id = 0;              // &mut self：析构后值仍占着存储，可以改
        print("closed\n");
    }
}
```

- 泛型同理：`impl Drop for Box<T>` 会被单态化成 `drop$Box$i32`，每个实例一份。
- `drop` 的返回值被忽略；签名必须是 `fn drop(&mut self)`（写 `&self` 报
  `method 'drop' takes '&Handle' as its receiver, but trait 'Drop' declares '&mut self'`）。
- **分工：非 String 资源归析构函数，String 字段归编译器**。缓冲区 / 句柄要在 `drop` 里
  自己还；`String` 字段的引用计数由编译器在 `drop` 返回之后统一 release（tap 侧没有
  release API，用户放不掉那份引用）。
- 枚举暂不支持（`impl Drop is not supported for enum 'Shape' yet` 报错），目标类型不存在时报
  `no type named 'NoSuchType' for impl Drop`。
- std 里的老写法 `free` / `close` 仍然有效：自动析构按 `drop` → `free` → `close` 的顺序
  找析构函数。新写的类型用 `impl Drop`。

### 4.6 import

```text
'import' 模块路径 ['as' 别名] ';'
模块路径 := 标识符 {'.' 标识符} ['.' '*']
```

```tap
import std.vec;                 // 绑定模块名 vec
import std.vec as v;            // 改名
import std.vec.Vec;             // 直接绑定成员名 Vec
import std.vec.*;               // 通配，不绑定裸名
```

- `import` 只能出现在顶层；写在函数体里是语法错误。
- 路径里的点先整条当模块名找，找不到再把最后一段当成员名（所以 `std.vec.Vec` 成立）。

### 4.7 声明属性 `#[...]`

```text
属性   := '#' '[' 属性名 [ '(' 参数 ')' ] ']'
属性名 := 'used' | 'packed' | 'section' | 'align'
```

属性写在声明**前面**，可以连写多个；支持 4 个属性：

| 属性 | 参数 | 可用位置 | 作用 |
| --- | --- | --- | --- |
| `#[used]` | 无 | 顶层/局部 `let`/`const`、顶层 `fn`、`impl` 方法 | 即使没人引用也保留（写入 LLVM `@llvm.used`） |
| `#[section("段名")]` | 非空字符串字面量 | 顶层/局部 `let`/`const`、顶层 `fn`、`impl` 方法 | 指定生成的段（全局变量 / 函数） |
| `#[align(N)]` | 2 的幂（`1..2^30`） | 顶层/局部 `let`/`const`、`struct` | 指定对齐字节数 |
| `#[packed]` | 无 | `struct` | 结构体按 1 字节对齐紧密排列 |

```tap
#[used]
#[section(".boot.data")]
#[align(32)]
const BOOT_MAGIC: u64 = 0x1234;

#[section(".text.entry")]
fn entry() { }

#[packed]
struct Packet {
    tag: u8,
    value: u32,
}

#[packed]
#[align(8)]
struct AlignedPacked {
    a: u8,
    b: u64,
}
```

规则：

- 属性写在 `pub` **前面**：`#[used] pub fn f()`；写 `pub #[used] fn f()` 报
  `attributes must be placed before 'pub'`。
- 同一个属性不能重复（`duplicate attribute 'used'`）；不认识的属性名报 `unknown attribute`。
- 位置限制：`#[packed]` 只能用于 `struct`；`#[align]` 只能用于 `let` / `const` / `struct`；
  `#[section]` / `#[used]` 只能用于 `let` / `const` / `fn`；`enum` / `trait` / `impl` /
  `import` 不支持属性，字段上也不能写属性。
- `#[used]` 和 `#[section]` 也可以写在函数内的局部 `let` / `const` 上：这种局部变量会被提升成
  内部静态全局（类似 C 的 `static` 局部变量），初始化只做一次，跨调用保留状态。
- 结构体的 `#[packed]` 与 `#[align(N)]` 可以同时使用：字段间不加自然填充，整体按 `N` 对齐。
- 结构体布局：普通结构体仍是 C ABI 布局；`#[align]` 结构体在字段间/尾部显式填充到指定对齐，
  嵌套时也会按有效对齐排布；`#[packed]` 结构体的字段读写使用非对齐访问（`align 1`）。
- 属性会在泛型实例化时保留（泛型结构体 / 泛型函数 / 泛型里的局部变量）。
- 错误消息：`#[section] requires a string literal`、`#[section] requires a non-empty string`、
  `#[align] requires an integer literal`、`#[align] requires a power-of-two integer`、
  `#[align] value is too large`、`#[used] takes no arguments` 等。

## 5. 语句

```text
语句 := let | const | return | if | while | for | match
      | break | continue | 赋值 | 自增自减 | 调用 | 块
```

- 语句之间用 `;` 结束（`if` / `for` / `while` / `match` / 块本身不加 `;`）。
- 花括号是**真作用域**，可以嵌套、可以遮蔽同名变量。

### 5.1 变量

```tap
let x = 1;              // 类型可推断
let y: i64 = 2;         // 显式类型
let z: [i32; 3] = [1, 2, 3];
const LIMIT: i32 = 10;  // 局部常量也要写类型
```

没有 `mut` 修饰符——**局部变量天然可写**，`mut` 只出现在借用语法 `&mut T` 里。

标注省略时编译器从右值推断（结构体 / 枚举 / 指针 / 数组，含函数与方法调用的返回值）。
推断结果也会写回声明供**借用检查**使用，所以 `let a = Conn { .. }; let b = a;` 这种
没写标注的写法，搬走之后再用 `a` 照样报 `use of moved value`。

### 5.2 赋值

```tap
x = 5;           // 标识符
arr[0] = 5;      // 下标
p.x = 5;         // 字段（接收者可以是任意可寻址表达式：make().x、a.b.c）
*p = 5;          // 解引用写，等价于 p[0] = 5
i++;  i--;       // 只能用于标识符（不是表达式，没有 ++i）
```

赋值是**语句**，没有返回值的写法（`let a = b = 1;` 不合法）。

### 5.3 条件

```tap
if (x > 0) {          // 括号必须有
    ...
} else if (x == 0) {  // `else if` 与 `elseif` 完全等价，随便用
    ...
} elseif (x < -10) {
    ...
} else {
    ...
}
```

条件表达式必须是 `bool`（`if (1)` 是错误）。`if` 不是表达式，不能写 `let a = if ...`。

### 5.4 循环

```tap
while (i < 10) {
    i++;
}

for (let i = 0; i < 10; i++) {   // 三段都可以省略：for (;;) { }
    print("{}\n", i);
}

for (; index < size; index = index + 1) { ... }   // 更新部分也可以是一条语句
```

`break;` / `continue;` 只能出现在循环体内，否则是语法错误。
**没有** `loop`、`for x in arr`、迭代器语法。

### 5.5 match

```tap
match (color) {
    Color.Red => { print("red\n"); }
    Color.Custom(r, g, b) => { print("{}\n", r); }   // 绑定载荷
    _ => { print("other\n"); }
}
```

- 目标必须写在括号里：`match (expr) { ... }`。
- **只能 match「带载荷的枚举」**（至少一个成员写成 `Variant(T)`）。纯 C 风格的枚举
  （所有成员都没有载荷）会报 `match requires a value of a payload enum type`，
  这种情况直接用 `==` 比较：`if (c == Color.Red) { ... }`。
- 模式只有两种：`Enum.Variant`（可带载荷绑定）和 `_`；枚举名可以带模块前缀（`a.Color.Red`）。
- 分支体可以是块，也可以是单条语句（`Color.Red => print("x\n");`）。
- 作为**表达式**用时每个分支产出值（或提前离开），需要目标类型上下文：

```tap
let name: String = match (color) {
    Color.Red => "red",
    _ => "other",
};
```

表达式形式的分支也可以写块：块里照常写语句，末尾留一个表达式就是该分支的值；
以 `return` / `break` / `continue` 结束的块不产出值（用来提前离开）：

```tap
let size: i32 = match (shape) {
    Shape.Dot(p) => { return p.x * 2; },      // 提前离开，不产出分支值
    Shape.Empty => {
        print("empty\n");
        0                                     // 块末尾表达式作为分支值
    }
};
```

块分支没有值又没以 `return` / `break` / `continue` 结束时报
`match arm block must produce a value or end with return, break or continue`。

### 5.6 内联汇编 `asm!`

```tap
asm!("cli");
asm!("nop; pause");
asm!("hlt");

let result: i32 = 0;
asm!("mov {1}, {0}; add {2}, {0}",
     out(reg) result, in(reg) a, in(reg) b);

let value: i32 = 10;
asm!("add {1}, {0}", inout(reg) value, const 5);

let out_val: u8 = 0;
asm!("inb {1}, {0}", out("a") out_val, in("Nd") port);

let slot: i32 = 0;
let ptr: *i32 = &slot;
asm!("movl {1}, ({0})", in(reg) ptr, in(reg) 99, clobber("memory"));

// AArch64 模板：i32 操作数用 `w` 修饰符取 32 位寄存器，u64 用 `x`。
let sum: i32 = 0;
asm!("add {0:w}, {1:w}, {2:w}", out(reg) sum, in(reg) a, in(reg) b);
let wide_in: u64 = 42;
let wide: u64 = 0;
asm!("mov {0:x}, {1:x}", out(reg) wide, in(reg) wide_in);
```

- 语法：`asm!("模板" [, 操作数...]);`，**语句**形式，模板必须是字符串字面量。
- 模板使用**目标相关**的汇编语法（x86_64 为 AT&T，AArch64 为 ARM 语法），可写多条以 `;` 分隔的指令，字符串转义照常生效（`\n` 等）。跨架构用例用测试的 `.arch` 指令限定只在本架构运行。
- 模板里的 `$` 会被编译器自动转义（LLVM 内联汇编中 `$` 是操作数占位符），所以 AT&T 立即数照常写：
  `asm!("mov $1, %eax")`。有操作数时用 `{}` / `{N}` 引用操作数（`{}` 按操作数书写顺序依次取
  0、1、2…，`{N}` 取第 N 个），`{N:修饰符}` 把 LLVM 的操作数修饰符原样透传（如 AArch64 的
  `{0:w}` / `{0:x}`，x86 的 `{0:b}`），`{{` / `}}` 表示字面花括号。
  注意 AArch64 上不带修饰符的 `r` 约束会打印 64 位 `x` 寄存器，i32 操作数应显式写 `{N:w}`。
- 操作数类别：
  - `in(约束) 表达式`：输入值（只读）。
  - `out(约束) 左值`：输出写回变量 / 字段 / 数组元素（左值）。
  - `inout(约束) 左值`：读入初值，执行后写回同一左值。
  - `const 表达式`：编译期整数常量，约束为 `"i"`（不能是变量）。
  - `clobber("名字")`：声明被破坏的寄存器或内存（如 `clobber("memory")`、`clobber("cc")`）。
    在 x86 上编译器还会自动补上 `~{dirflag},~{fpsr},~{flags}`。
- 约束写法：`reg`（= `"r"`）、`mem`（= `"m"`）、`imm`（= `"i"`），或字符串字面量直接写
  目标约束（如 `"a"`、`"b"`、`"Nd"`、`"rm"`）。x86 上单字母固定寄存器约束 `a/b/c/d/S/D`
  会按 GCC 习惯映射到对应寄存器（`al/ax/eax/rax` 等），`g` 展开为 `imr`；这些单字母映射
  只在 x86 目标生效，其他架构（如 AArch64）请用 `reg` / `mem` / `imm` 或该架构自己的约束
  字符串。输出约束必须是寄存器。
- 多个输出会按顺序打包成一个结构体再拆回各自左值；输出/输入/绑定输入的约束顺序由编译器安排。
- 生成带副作用的 `call ... asm sideeffect`：优化器不会删除或重排。
- 用例见 [`inline_asm.tp`](../tests/run-pass/types/inline_asm.tp)、
  [`inline_asm_operands.tp`](../tests/run-pass/types/inline_asm_operands.tp)（x86_64）与
  [`inline_asm_aarch64.tp`](../tests/run-pass/types/inline_asm_aarch64.tp)（aarch64）。

### 5.7 原子操作与内存屏障

指针内建方法提供原子读改写；内存序用字符串字面量给出（编译期常量）：

```tap
let counter: u32 = 0;
let p: *u32 = &counter;

p.atomic_store(10, "release");
let v: u32 = p.atomic_load("acquire");

let old: u32 = p.atomic_fetch_add(1, "acq_rel");   // 返回修改前的值
p.atomic_fetch_sub(1, "relaxed");
p.atomic_fetch_and(0xFF, "relaxed");
p.atomic_fetch_or(0x1, "relaxed");
p.atomic_fetch_xor(0x1, "relaxed");
let prev: u32 = p.atomic_exchange(100, "acq_rel"); // 返回旧值

// CAS：返回操作前内存里的旧值，等于 expected 表示成功。
let before: u32 = p.atomic_compare_exchange(100, 200, "acq_rel", "acquire");

atomic_fence("seq_cst");                           // 自由函数，无返回值
```

| 方法 | 参数 | 返回值 |
|---|---|---|
| `atomic_load(order)` | 内存序 | 元素值 |
| `atomic_store(value, order)` | 新值、内存序 | 无（语句） |
| `atomic_fetch_add/sub/and/or/xor(delta, order)` | 操作数、内存序 | 修改前的旧值 |
| `atomic_exchange(value, order)` | 新值、内存序 | 旧值 |
| `atomic_compare_exchange(expected, desired, success_order, failure_order)` | 期望值、新值、成功/失败内存序 | 操作前的旧值（等于 `expected` 即成功） |
| `atomic_fence(order)` | 内存序 | 无（自由函数） |

- 元素类型必须是 8/16/32/64 位整数（`i8`…`u64`）；指针元素不支持原子方法，可先转成 `u64` 指针。
- 内存序取值：`"relaxed"`（同 `monotonic`）、`"acquire"`、`"release"`、`"acq_rel"`、`"seq_cst"`。
  `atomic_load` 不能用 `release`/`acq_rel`；`atomic_store` 不能用 `acquire`/`acq_rel`；
  `atomic_fence` 不能用 `relaxed`；CAS 的失败内存序不能是 `release`/`acq_rel`，也不能强于成功内存序。
- 生成 `load atomic` / `store atomic` / `atomicrmw` / `cmpxchg` / `fence` LLVM 指令。
- 用例见 [`atomics.tp`](../tests/run-pass/types/atomics.tp)。

## 6. 表达式

### 6.1 优先级（低 → 高）

| 级别 | 运算符 | 结合性 |
|---|---|---|
| 1 | `\|\|` | 左 |
| 2 | `&&` | 左 |
| 3 | `\|` | 左 |
| 4 | `^` | 左 |
| 5 | `&` | 左 |
| 6 | `==` `!=` `<` `>` `<=` `>=` | 左 |
| 7 | `<<` `>>` | 左 |
| 8 | `+` `-` | 左 |
| 9 | `*` `/` `%` | 左 |
| 10 | 前缀 `&` `&mut` `*` `-` `!` `~`，后缀 `?` `[i]` `.f` `.m()` `as T` | — |

> 注意 `&` 有两义：一元位置是取地址，二元位置（优先级 5）是按位与。`<<`/`>>` 只用于整数移位。
>
> 比较运算符不能连续写：`a < b > c` 会编译报错，组合条件用 `a < b && b > c`；需要比较
> 比较结果时加括号：`(a < b) > (c)`。另外 `a < b > (c)` 的 token 序列和泛型调用
> `a<b>(c)` 相同，会被解析成泛型调用并报 `not generic`，同样要用括号消歧。

### 6.2 基本表达式

```tap
42                 // 整数字面量（默认 i32）
1.5                // 浮点字面量（默认 f32）
"text"             // String
'c'                // char
true  false        // bool
null               // 指针空值
name               // 标识符
obj.field          // 字段访问
arr[index]         // 下标
f(a, b)            // 函数调用
f<T>(a)            // 显式泛型实参
obj.method(a)      // 方法调用（语法与字段+调用相同）
Enum.Variant       // 无载荷枚举值
Enum.Variant(a)    // 带载荷
Enum<T>.Variant(a) // 显式类型实参的泛型枚举
sizeof(i64)        // 编译期大小，结果类型 uint
alignof(i64)       // 编译期类型对齐（字节），结果类型 uint
offsetof(Point, y) // 编译期结构体字段偏移（字节），结果类型 uint
(x + 1)            // 括号
```

### 6.3 复合字面量

```tap
Point { x: 1, y: 2 }            // 结构体字面量，字段逗号分隔，允许尾逗号
let p: Point = Point { x: 1, y: 2 };
[1, 2, 3]                       // 数组字面量，元素类型由第一个元素决定
[0; 10]                         // 重复初始化：10 个 0
```

- 结构体字面量必须写出**全部**字段，顺序无所谓；没有 `..default` 展开。
- 泛型结构体字面量能从字段反推类型实参（`Box { value: 3 }`），也可以显式写 `Box<i64> { value: 4 }`。
- 数组字面量在需要数组的位置可以直接写（`return [1, 2];`、结构体字段里）。
- 数组长度至少为 1，所以**没有空数组**（`[i32; 0]` 会报
  `array length must be between 1 and INT64_MAX`）。

### 6.4 一元与后缀

```tap
&value            // 共享借用
&mut value        // 独占借用
&function_name    // 取函数指针（类型要写成 *fn(...): R）
*pointer          // 解引用（读）
-value            // 取负（降级为 0 - value）
!flag             // 逻辑非（降级为 flag == false）
~bits             // 按位取反（降级为 bits ^ -1）
result?           // Result 传播：失败时从当前函数提前返回 Err
value as i64      // 类型转换，可链式：n as i64 as f64
```

函数指针只能通过 `&函数名` 取得（直接写函数名是类型错误）：

```tap
fn double(v: i32): i32 { return v * 2; }

fn apply(cb: *fn(i32): i32, value: i32): i32 {
    return cb(value);
}

let r = apply(&double, 5);   // 10
```

`?` 绑定最紧（`a?[0]` 是 `(a?)[0]`），只能用在返回 `Result` 的函数里。

### 6.5 字符串操作

```tap
let s = "hello";
s.len()               // 字节长度，uint
s.char_count()        // Unicode 码点数
s.byte_at(0)          // 取单字节，u8
s.slice(1, 3)         // 子串（按字节下标，左闭右开）
s.char_at(0)          // 码点，char
s.char_slice(1, 3)    // 按码点下标取子串
s.is_valid_utf8()     // 整个串是否合法 UTF-8
s.contains("ell")     // bool
s.starts_with("he")
s.ends_with("lo")
s.find("l")           // 字节偏移，找不到为 -1
s.find_from("l", 3)   // 从字节偏移 3 开始找，返回绝对偏移
s.rfind("l")
s.replace("l", "L")
s.trim()              // 去掉两端 ASCII 空白，另有 trim_start / trim_end
s.repeat(2)           // "hellohello"
s.reverse()           // 按码点反转
s.to_upper_ascii()    // 只转换 A-Z / a-z
s.to_lower_ascii()
"a" + "b"             // 拼接，结果是新 String
"s" == "t"            // 按内容比较
```

这些是编译器内建方法（不是 std 里的函数），只对 `String` 生效；清单和参数个数在
`src/string_methods.c`。`len` / `byte_at` / `slice` / `find` 都是**字节**语义，
`char_count` / `char_at` / `char_slice` / `reverse` 是**码点**语义。
切分与拼接这类返回集合的操作在 `std.string`（`split` / `split_whitespace` / `lines` / `join`）。

## 7. 模块与可见性

- 一个 `.tp` 文件就是一个模块；模块名就是文件名（`std/vec.tp` → `std.vec`）。
- 引用别的模块的符号：`import` 后写 `别名.符号`（`vec.push(...)`），或直接 import 成员名。
- 只有 `pub` 的顶层 `fn` / `const` / `struct` / `enum` / `trait` 能被外部使用；
  固有 impl 的方法要写 `pub fn` 才跨模块。
- 标准库自动加载 `std/prelude.tp`，其余按需 import。

```tap
import std.vec;
import std.vec.Vec;

fn main(): i32 {
    let mut_ish: Vec<i32> = vec.new<i32>();   // 变量本身不需要 mut
    vec.push(&mut_ish, 1);
    return 0;
}
```

## 8. 语义要点（写代码前必读）

1. **函数无前置声明**：直接调用后面定义的函数即可，编译器自己收齐。
2. **值语义**：struct、数组、`String` 赋值/传参都是拷贝；要避免拷贝就传 `&T`。
   实现了 `Drop` 的类型（`Vec`、`File`、`Socket`……）例外：它们按值传参是**搬走**，
   之后原变量不能再用。自己写的类型靠 `impl Drop` 加入这一行列。
3. **借用检查**：`&T` 共享借用、`&mut T` 独占借用，同一作用域内二者不能同时存在；
   需要修改时函数签名要写 `&mut T`，调用处写 `&mut value`。借用检查在编译期完成（NLL 风格）。
4. **`?` 传播**：只能用在返回 `Result<T, E>` 的函数里，`Option` 式的空值不适用。
5. **整数默认 i32**：`let n = 10;` 的 `n` 是 `i32`；与 `i64` 混算需要显式 `as i64`。
6. **没有隐式 float→int**：`let i: i32 = 1.5;` 是错误，必须 `1.5 as i32`。
7. **`match` 分支需要目标类型**（表达式形式），变量声明处写类型标注即可。
8. **字符串不可变**：没有 `push_str`、索引赋值；拼接用 `+`，构造用 `StringBuilder`/`Vec`。
9. **没有**：运算符重载、函数重载、默认参数、闭包/lambda、`goto`、多返回值、
   异常、`try/catch`、`async`。（裸指针 `*T` 支持 `p ± n`、`p - q` 和比较，见 `data-types.md`。）
10. **编译错误是报位置的**：`error: ...` + `--> 文件:行:列`，按提示改即可。

## 9. 标准库速查

自动加载（`prelude`）：

```text
print(template: String, ...): i32        // 格式化输出，{} 占位符见下
panic(message: String): i32
exit(code: i32): i32
is_ok<T, E>(r: Result<T, E>): bool
is_err<T, E>(r: Result<T, E>): bool
unwrap_or<T, E>(r: Result<T, E>, fallback: T): T
unwrap<T>(r: Result<T, String>): T
expect<T>(r: Result<T, String>, message: String): T

enum Result<T, E> { Ok(T), Err(E) }    // prelude 内声明，全程序可见
```

`read_key` / `clear_screen` 不在 Prelude：它们在 `std.io` 里，用之前要 `import std.io;`
（按 `io.read_key()` 调用），或 `import std.io.read_key;` 之后写裸名。
`sleep_ms` 同理，在 `std.thread` 里。

`print` 用 `{}` 或 `{name}` 占位：`{}` 按出现顺序消费一个实参，`{name}` 不占实参、直接
从作用域取同名变量（两者可混用）。每个占位符按值的类型转成文本：`String` / `c_string`
直接输出；整数 / 浮点 / `bool` / `char` 走 `as String`；实现了 `Display` 的 struct / enum
调用 `to_string()`。`{{` / `}}` 输出字面量花括号。模板必须是字面量 —— 编译器按位置槽
`{}` 的个数检查实参数量，对不上直接报错。

C 风格的 `%d` / `%05.2f` / `%x` 归 `printf`（要 `import std.io;`）。`print` 里出现这些
转换符直接报错；运行时拼出来的格式串也不接受 —— 编译器看不到里面的 `{}`。

同样的 `{}` 模板也能格式化到字符串：`std.io` 的 `format(template, ...): String` 规则与
`print` 完全一致，只是把结果返回而不是写出去（对应 C 风格的 `sprintf`）。

按需 import 的模块：

| 模块 | 主要符号 |
|---|---|
| `std.vec` | `Vec<T>`、`new<T>()`、`with_capacity<T>(uint)`、`len`、`capacity`、`reserve`、`push`、`get`、`get_ref`、`set`、`clear`、`free` |
| `std.bytes` | `Bytes`、`new`、`with_capacity`、`from_string`、`len`、`capacity`、`spare_capacity`、`push(&mut, u8)`、`extend(&mut, String)`、`get`、`set`、`clear`、`spare_ptr(&mut)`、`commit(&mut, uint)`、`as_ptr`、`to_string`、`to_string_validated`、`to_hex`、`free` |
| `std.string_builder` | `StringBuilder`、`new`、`with_capacity`、`len`、`append<T>`、`append_byte`、`clear`、`to_string`、`free` |
| `std.fs` | `File`、`open`、`read`、`write`、`close`、`eof`、`read_text`、`write_text`、`append_text`、`exists`、`remove`、`Dir`、`open_dir`、`next_entry`、`read_dir`、`make_dir`、`is_dir` |
| `std.io` | `printf`、`eprintf`（format + 变参）、`read_key(): i32`、`clear_screen(): i32` |
| `std.env` | `argc()`、`arg(i)`、`args()`、`var(name)`、`vars()` |
| `std.sys` | `system(cmd)`、`capture(cmd)`、`popen`、`pclose`、`read_stream`、`exit_code`、`is_windows` |
| `std.parse` | `parse_i64(String): Result<i64, String>`、`parse_u64`、`parse_i128`、`parse_u128`、`parse_bool`、`parse_f64`、`format_i64`、`format_f64` |
| `std.math` | `PI`、`square<T>`、`pow<T>`、`pow_f64`、`abs<T>` |
| `std.memory` | `malloc<T>(uint): *T`、`realloc<T>`、`free<T>` |
| `std.random` | `random(max: i32): i32`、`secure_bytes(count: uint): Bytes`、`secure_hex(count: uint): String`、`secure_u64(): u64` |
| `std.time` | `now(): i64`、`now_millis(): i64`、`monotonic_millis(): i64`、`DateTime`、`from_unix(i64): DateTime`、`to_unix(DateTime): i64`、`format(i64): String`、`format_iso(i64): String`、`format_millis(i64): String`、`parse(String): Result<i64, String>`、`parse_millis(String): Result<i64, String>`、`is_leap_year(i32): bool`、`days_in_month(i32, i32): i32` |
| `std.thread` | `sleep_ms(ms: i32): i32` |
| `std.json` | `escape`、`escape_quoted`、`unescape`、`append_escaped`、`append_quoted`、`parse`、`Document`、`kind`、`as_string`、`as_i64`、`as_f64`、`as_bool`、`get`、`at`、`len`、`key_at`、`member_value`、`free`、`builder`、`Builder`、`begin_object`、`end_object`、`begin_array`、`end_array`、`key`、`string`、`number_i64`、`number_f64`、`boolean`、`null_value`、`to_string` |
| `std.sha256` | `hash(&Bytes): String`、`hash_text(String): String`、`digest(&Bytes): Bytes`、`digest_text(String): Bytes`、`hmac(&Bytes, &Bytes): Bytes`、`hmac_hex(&Bytes, &Bytes): String`、`hmac_text(String, String): String` |
| `std.net` | `Socket`、`parse_ipv4`、`build_address`、`listen_on`、`connect_to`、`accept_from`、`receive`、`send_text`、`send_bytes`、`close_socket`、`is_open`、`local_port` |

约定：读操作收 `&T`、写操作收 `&mut T`、`free` 收值本身（消费掉）。

## 10. 常见非法写法

```tap
let x = 1                 // 缺分号
if x > 0 { }              // if 的条件必须加括号：if (x > 0)
let mut x = 1;            // 没有 mut 变量修饰符
for x in arr { }          // 没有 for-in，只能 for (init; cond; update)
fn f() -> i32 { }         // 返回类型用冒号：fn f(): i32
struct P { x: i32 };      // struct 结尾不写分号
struct P owned { x: i32 } // owned 已删除，改用 impl Drop for P { fn drop(&mut self) { } }
impl Show for Vec<i32> { }  // 不能为具体实例实现，只能写 impl Show for Vec<T>
let a = b = 1;            // 赋值没有值，不能链式
x += 1;                   // 没有复合赋值，写 x = x + 1 或 x++
let c = s[0];             // String 不能下标：variable 's' is not an array or pointer
let e: [i32; 0] = [];     // 数组长度至少 1，没有零长数组
let i = 1.5 as i32;       // 浮点不能转整数
let n = "42" as i32;      // 文本转数值走 std.parse，不用 as
let c = a < b > c;        // 比较运算符不能连续写，用 && 或加括号
let p = a as *i32;        // 数组/指针不能互转
let p = &1;               // 不能借用字面量：reference target is not addressable
match (color) { .. }      // 纯 C 风格枚举（无载荷）不能 match，用 == 比较
match (*e) { .. }         // match 目标不能直接是解引用，先绑定到局部变量
```

## 11. 完整示例

```tap
import std.vec;
import std.vec.Vec;

trait Describe {
    fn describe(self): String;
}

struct Point {
    x: i32,
    y: i32,
}

impl Describe for Point {
    fn describe(self): String {
        return "point";
    }
}

impl Point {
    fn sum(&self): i32 {
        return self.x + self.y;
    }
    fn shift(&mut self, dx: i32, dy: i32) {
        self.x = self.x + dx;
        self.y = self.y + dy;
    }
}

enum Shape {
    Dot,
    Rect(i32, i32),
}

const SCALE: i32 = 2;

fn area(shape: Shape): i32 {
    match (shape) {
        Shape.Dot => { return 0; }
        Shape.Rect(w, h) => { return w * h * SCALE; }
        _ => { return -1; }
    }
}

fn main(): i32 {
    let p: Point = Point { x: 1, y: 2 };
    print("{} sum={}\n", p.describe(), p.sum() * SCALE);

    let q = p;              // 值拷贝
    q.shift(1, 1);
    print("p={} q={}\n", p.sum(), q.sum());

    let n = area(Shape.Rect(3, 4));
    print("area={}\n", n);

    let values: Vec<i32> = vec.new<i32>();
    vec.push(&mut values, 10);
    vec.push(&mut values, 20);
    for (let i = 0; i < vec.len(&values); i++) {
        print("{} ", vec.get(&values, i));
    }
    print("\n");

    let chars = "tap😀";
    print("bytes={} chars={}\n", chars.len(), chars.char_count());
    return 0;
}
```

---

**给 AI 的三条使用建议**：① 写新代码前先看 §4/§5/§6 的骨架，别套 Rust 语法；
② 类型不确定就显式标注（`let x: i64 = ...`），Tap 不做很多隐式推断；
③ 涉及借用/修改时先确认签名里的 `&` 还是 `&mut`，这是最常见的编译错误来源。
