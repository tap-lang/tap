# 模块导入

tap 使用 `import` 导入其他 `.tp` 源文件。每个导入在当前文件中建立名称空间，
模块由编译器在代码生成前解析并合并。

## 语法

模块名由点分隔的路径段组成，导入声明以分号结束。`import` **只能出现在文件顶层**，
写在函数体里会直接报错（它不是语句，是文件级的名称绑定）：

```text
import std.math;                 // 名称空间导入，按 math.square(5) 访问
import modules.helpers as helper; // 名称空间导入并改名
import std.math.*;               // 通配导入，pub 成员按裸名访问
import std.math.square;          // 单成员导入，按裸名 square(...) 访问
import std.math.square as sq;    // 单成员导入并改名，按 sq(...) 访问
import std.math.{self, square};  // 分组导入，等价于上面第一条 + 第四条

fn main(): i32 {
    return math.square(5);
}
```

这几种写法的详细语义见[通配导入与单成员导入](#通配导入与单成员导入)和[分组导入](#分组导入)。

模块路径段允许使用标识符形式的关键字，例如 `import std.match;`。
模块名中的 `.` 会转换为目录分隔符，并自动追加 `.tp`：

```text
std.math       -> std/math.tp
modules.helper -> modules/helper.tp
```

### 分组导入

同一个模块要同时拿名称空间和若干成员时，用花括号把条目收在一起：

```text
import std.vec.{self, Vec};
```

等价于两条独立的导入：

```text
import std.vec;      // 名称空间，按 vec.new(...) 访问
import std.vec.Vec;  // 单成员，按裸名 Vec 访问
```

- `self` 表示模块本身，裸名取模块名最后一段；可以写 `self as v` 改名。
- 其余标识符是单成员导入，可以 `X as Y` 改名。
- `*` 是通配导入，可以和 `self` 混用：`import std.math.{self, *};`。
- 允许尾逗号；空组 `{}` 报错（几乎肯定是手误）。
- `self` 在组内是保留名：模块里真有个叫 `self` 的成员时，组内拿不到它，
  得写单成员导入 `import a.b.self;`。

解析上分组导入**不引入新机制**：parser 把它展开成多条 `ImportNode`，后续的名称空间
绑定、冲突检查、模块去重全部沿用单条导入的逻辑。

## 可见性：pub

顶层声明默认是**模块私有**的，只有加了 `pub` 才能被其他模块导入：

```text
// std/math.tp
pub const PI: f64 = 3.141592653589793;
pub fn square<T>(value: T): T { ... }
```

```text
// main.tp
import std.math;

fn main(): i32 {
    return math.square(5);
}
```

`pub` 可以修饰函数、`extern fn`、常量和类型（`struct` / `enum`），也可以修饰 `impl`
块里的固有方法。顶层之外只有 `impl` 里那一处合法 —— `pub` 不能出现在 `impl` 块本身上。
访问没有 `pub` 的符号会被明确拦下，而不是报「找不到」：

```text
error: 'priv_fn' is private to module 'std.net'
```

### impl 方法的可见性

`pub` 也可以修饰 `impl` 块里的**固有方法**：

```text
// shapes.tp
pub struct Circle { r: i32 }

impl Circle {
    pub fn scale(&self, factor: i32): i32 { return self.r * factor; }  // 跨模块可调
    fn secret(&self): i32 { return self.r + 100; }                     // 模块私有
}
```

- **固有 impl**（`impl Type { }`）的方法默认模块私有，写 `pub` 才能跨模块调用。
- **trait impl**（`impl Trait for Type { }`）的方法是 trait 契约的一部分，可见性跟着
  trait 走 —— 那里写 `pub` 是冗余的，不写也一样对外可见（trait 本身得是 `pub`，
  否则导入方连 trait 名都看不到）。
- **Prelude 注入的函数**（`std/prelude.tp`）对所有文件可见，不受这条限制。

跨模块调用一个私有方法会被明确拦下，而不是报「类型没有这个方法」：

```text
error: method 'secret' of type 'Circle' is private; add 'pub' to its declaration
```

> 方法查找是「按接收者类型遍历全部函数」，不经过模块导出表 —— 所以这条可见性检查
> 是在 `find_method_function` 里单独做的（`method_visible_at`），判据是「定义处和
> 调用点不在同一个文件」：一个模块就是一个文件。

### 类型的可见性

- **所有类型都带模块前缀**（`__tap_module_N.Name`），pub 与否都一样。
- **`pub` 类型能从模块外引用**：写限定名（`a.Point`），或者先 `import a.Point;` 再写裸名，
  见「类型名的解析」。
- **非 `pub` 类型只在本模块内可见**，模块外部完全看不到。

所以**两个模块可以各自拥有同名的类型，pub 的也行**——名字各带各的模块前缀，撞不到一起。

```text
// modules/a.tp
pub struct Point { x: i32 }      // 外部写 a.Point，或 import a.Point; 后写 Point
struct Scratch { value: i32 }    // 只有 a 自己看得到

// modules/b.tp
pub struct Point { y: i32 }      // 和 a 的 Point 不冲突
struct Scratch { value: i32 }    // 和 a 的 Scratch 也不冲突
```

### 实现约定

- 非 `pub` 的顶层**函数和常量**同样会改名成 `__tap_module_N.name`。这样它们既不导出、
  也不占用全局名字，其他模块不会因为重名而冲突。
- **类型比它们更彻底：pub 与否一律改名**（`__tap_module_N.Name`）。pub 只决定「能不能从
  模块外引用」，不决定名字长什么样。引用处靠三级查找解析，见「类型名的解析」。
- `extern fn` 的符号名就是 C 符号名，加前缀会链接不到，所以它保持原名。代价是
  **模块里的 `extern` 声明会占住那个全局名字**：某个模块写了 `extern fn read(...)` 之后，
  导入它就不能再声明自己的 `read`，即使签名不同。要把它暴露出去，写 `pub extern fn`。
  标准库的底层能力统一走 `__tap_` 前缀的 Runtime 符号，所以不会占这类通用名。

## 名称空间与别名

默认名称空间是模块名的最后一段：

```text
import std.math;

fn main(): i32 {
    return math.square(5);
}
```

使用 `as` 可以为模块指定其他名称空间：

```text
import std.math as m;

fn main(): i32 {
    return m.square(5);
}
```

名称空间只在声明该 `import` 的文件中有效。模块自己的导入不会自动暴露给导入者，
模块内部调用依赖时也必须使用该模块文件中声明的名称空间。

同一模块可以使用多个别名导入，所有别名仍指向同一份编译结果：

```text
import modules.math;
import modules.math as calc;

fn main(): i32 {
    return math.double(2) + calc.double(3);
}
```

不同模块不能在同一文件中使用相同名称空间。入口文件的本地函数与模块导出函数可以同名：

```text
import modules.conflict;

fn conflict(): i32 {
    return 2;
}

fn main(): i32 {
    return conflict.conflict() + conflict();
}
```

## 通配导入与单成员导入

除了整模块的名称空间导入，还可以把模块成员直接引入当前文件，**调用时不用模块前缀**：

```text
import std.math.*;             // 通配导入：模块全部 pub 成员
import std.math.square;        // 单成员导入：只引入 square
import std.math.square as sq;  // 单成员导入并改名

fn main(): i32 {
    return square(3) + sq(4);  // 裸名调用，和本地函数一样
}
```

- **通配导入 `import mod.*`**：把模块所有 `pub` 成员引入当前文件，按裸名访问。没有 `pub`
  的成员不会进来（裸名调用会按普通未定义函数报错）。
- **单成员导入 `import mod.member`**：只引入一个 `pub` 成员，按成员名（裸名）访问。
- **单成员导入 + 别名 `import mod.member as name`**：以 `name` 绑定该成员。别名只影响
  本地名字，模块内部仍叫 `member`。

`member` 必须是 `pub` 的：非 `pub` 成员在导入处就报 `'x' is private to module 'y'`，
不存在则报 `module 'y' has no member 'x'`。

裸名必须唯一：通配/单成员导入引入的裸名不能和本文件（或本模块）自己的顶层函数、常量、
结构体、枚举重名，两条导入之间也不能引入同一个裸名 —— 重名一律**编译报错**，不静默偏向
任何一侧：

```text
error: import from module 'modules.math' brings in 'double', which is already defined or imported in this file
--> tests/compile-fail/modules/wildcard_local_conflict.tp:3:8
note: rename one of them, or import the module as a namespace and qualify the call
```

所以 `import modules.math.*` 的同时定义本地 `fn double` 会报错（而不是「本地定义优先」）；
两条通配导入都带 `double` 同样报错（而不是按导入顺序取一个）。名称空间导入不引入裸名，
`import modules.math;` 之后裸调用 `double(...)` 仍然按未定义函数报错。

三种形式可以混用，同一模块也可以既做名称空间导入又做成员导入：

```text
import std.math;         // 按 math.square(3) 访问
import std.math.square;  // 按 square(4) 访问
```

### 成员段与模块路径的区分

`import std.math.square` 里的 `square` 究竟是模块路径的一段还是成员名，语法上无法区分
（两者都是标识符）。编译器按文件系统解析：

- 整条点分路径能解析成模块 → 当作整模块导入（`import std.math` 就是模块 `std.math`）。
- 否则去掉最后一段、前缀能解析成模块 → 最后一段当成员名（`import std.math.square` →
  模块 `std.math` 的成员 `square`）。
- **两者都能解析成模块，并且前缀模块确实有这个成员 → 报歧义错误**，不静默偏向任何一侧。
- 两者都能解析成模块、但前缀模块**没有**这个成员 → 最后一段只能是模块路径的一段，按整
  模块导入。`import a.b.c;` 不会因为恰好存在一个 `a/b.tp` 就被挡住。

判据是成员的**存在性**，不是同名文件的存在性 —— 只有「两条路都真的能走通」才叫歧义。

```text
error: ambiguous import 'modules.ambig.inner': both module 'modules.ambig.inner' and member 'inner' of module 'modules.ambig' exist
--> tests/compile-fail/modules/ambiguous_member.tp:3:8
note: import the namespace form 'import modules.ambig;' and qualify the call, or rename one of them
```

也就是说，成员名和某个模块文件重名、**并且那个成员真的存在**时（例如模块 `std.math` 有
pub 成员 `square`，同时又存在模块文件 `std/math/square.tp`），`import std.math.square;`
会**编译报错**。消歧办法是改用
名称空间导入（`import std.math;` 后写 `math.square(...)`），或者给其中一个改名 —— 注意这种
重名下那个同名**模块**没有语法可以导入，只能改名。

## 名称空间使用说明

名称空间导入的 `pub` 成员一律按 `别名.名字` 访问：函数和常量如此，**类型也一样**。没有
`pub` 的符号是模块私有的，外部看不到。Prelude 函数和当前文件函数仍使用普通函数名调用。

命名空间导入**不引入任何裸名** —— 函数、常量、类型都是这个规则：

```text
import std.vec as vec;

let v: vec.Vec<i32> = vec.new();   // 类型也要带别名
let w: Vec<i32> = vec.new();       // error: type 'Vec' is not in scope
```

要裸写类型就显式导入它，和裸名调用函数是同一套做法：

```text
import std.vec as vec;
import std.vec.Vec;

let v: Vec<i32> = vec.new();       // 两行并存不冲突：一行给类型，一行给函数
```

## 类型名的解析

`pub` 类型和函数、常量不一样：它**也带模块前缀**（`__tap_module_N.Point`），所以两个包
各写 `pub struct Point` 不会撞车。引用处按固定的三级顺序把名字解析回来：

1. **限定名 `alias.Type`** —— 显式写出来的模块前缀（`a.Point`），优先级最高
2. **本模块自己声明的类型** —— pub 与否都在这一级
3. **裸名导入明确引入的类型** —— `import m.T;` / `import m.*;`

三级都不命中就是「类型不在作用域」。如果某个命名空间导入的模块正好导出这个名字，诊断
会把它列出来并给出两种改法（`VarTypeNode` 没有行列信息，所以只能把写法写进消息里）：

```text
error: type 'Point' is not in scope
note: module 'modules.clash_b' exports it, write 'b.Point'
note: module 'modules.clash_a' exports it, write 'a.Point'
note: or bring it into scope: `import modules.clash_b.Point;`
```

第①②③级之间、以及它们和本文件顶层定义之间的重名一律报错，和函数/常量的规则一致。

### 限定类型名 `alias.Type`

只有**命名空间导入**（`import std.vec as vec;`）的别名能当前缀用 —— 单成员导入和通配导入
已经把成员带进裸名作用域，没有前缀可用。写了前缀就按前缀找，不再走裸名那几级：

```text
import modules.clash_a as a;
import modules.clash_b as b;

let p: a.Point = a.Point { x: 3 };   // 类型标注 + 结构体字面量
let q: b.Point = b.Point { y: 4 };
let items: Vec<b.Point> = vec.new(); // 泛型实参
```

同一条解析路径覆盖四个位置：**类型标注**、**结构体字面量**、**泛型实参**、**match 模式里的
枚举名**（`a.Color.Red`，按最后一个点切成「枚举名 + 成员名」，所以枚举名可以带前缀）。
`impl` 的目标类型也能带前缀（`impl a.Point { }`）。

前缀认出来了但模块里没有这个类型，就直接报错，不回落到裸名查找——否则用户看到的是
codegen 的 `undefined struct type 'a.Piont'`，那个整串名字从来没在源码里出现过：

```text
error: module 'modules.clash_a' has no type 'Piont'
error: type 'Secret' is private to module 'modules.a'
error: 'make' in module 'modules.a' is not a type
```

这三条都**不带源码位置**（`VarTypeNode` 里没有行列信息），所以把模块名写进消息里。

用例见 [`pub_type_same_name.tp`](../tests/run-pass/modules/pub_type_same_name.tp)、
[`type_name_precedence.tp`](../tests/run-pass/modules/type_name_precedence.tp) 和
[`qualified_type_name.tp`](../tests/run-pass/modules/qualified_type_name.tp)。

顶层常量在模块外通过名称空间访问（`net.AF_INET`），在声明它的模块内部可以直接写裸名
（`AF_INET`）——导出时声明会被改写成内部唯一符号，模块内的引用也跟着改写。裸名改写只
匹配本模块导出的**常量**，函数名和类型名不在其中，所以 `with_capacity(capacity: uint)`
里的参数 `capacity` 不会和同名导出函数混淆。反过来说，如果某个局部变量或参数和本模块的
导出常量重名，它会被当成常量；常量用大写命名就不会撞车。
当函数第一个参数类型与结构体变量类型一致时，也可以使用 `value.method(...)` 形式调用；
语句形式下如果函数返回同一个结构体类型，返回值会自动写回接收者。

## 路径查找

**扩展名在每个搜索根内部判断**：同一个根里先试 `.tp` 再试 `.tap`，两者都有时以 `.tp` 为准。
这个顺序不跨根 —— 高优先级根的 `.tap` 胜过低优先级根的 `.tp`。早期实现是先把 `.tp`
在所有根上扫一遍，结果别处一个同名 `.tp` 就会悄悄抢走导入文件同目录的 `.tap`，而且
没有任何诊断。

普通模块按以下顺序查找：

1. `TAP_MODULE_PATH` 里的别名条目（`name=path`，见[根目录别名](#根目录别名)）——
   首段命中就**独占**，只在这个根下找
2. 导入声明所在文件的目录
3. `TAP_MODULE_PATH` 的普通根（支持多个，Unix 用 `:` 分隔，Windows 用 `;`）
4. 包根下的 `packages/`（从导入文件所在目录向上找到含 `package.toml` 的那一层，
   那一层就是包根；依赖装在这里，编译器自己认，不需要设环境变量）
5. 当前工作目录
6. 编译器可执行文件相邻的源码目录
7. 安装前缀下的 `share/tap`

```bash
env TAP_MODULE_PATH=/path/to/project:/another/root ./build/tap run app/main.tp
```

### 根目录别名

`TAP_MODULE_PATH` 里的条目可以写成 `name=path`，把模块名的**第一段**映射到任意目录：

```bash
env TAP_MODULE_PATH="util=libs:test=tests" ./build/tap run app/main.tp
```

```text
import util.helper;    ->  libs/helper.tp
import test.lib;       ->  tests/lib.tp
import test.lib.Case;  ->  tests/lib.tp 的成员 Case
```

规则：

- **只剥第一段**。`test.lib.Case` 剥掉 `test` 后在别名根下找 `lib/Case.tp`；整条路径
  解析不到时照常退一步把最后一段当成员名（单成员导入）。
- **只认首段**。`import a.test.lib` 里的 `test` 不触发别名，别名不会变成路径中任意位置的
  替换。
- **独占**。首段命中别名后只在这个根下找，不回退到其余搜索根。别名是显式映射，
  找不到就是 `module not found`，不会被同名的本地目录静默遮蔽。
- **别名条目不当普通根**。`test=tests` 不会让 `import lib` 命中 `tests/lib.tp` —— 否则
  同一个文件会有两个名字。两者都要就显式写两次：`tests:test=tests`。
- **单段不命中**。`import test;` 里 `test` 后面没有模块段，报 `module 'test' not found`。
- **`std` 保留**。`std.` 由标准库专用根接管，别名不能覆盖它。
- **名称空间不变**。`import test.lib;` 的名称空间仍是最后一段 `lib`，代码里写 `lib.case()`
  —— `test` 只是路径前缀，不是调用前缀。要改调用前缀用 `as`：`import test.lib as t;`。

目录名本身含 `=` 时（`/opt/foo=bar`）不会被误判成别名：`=` 必须出现在第一段且左边是
合法标识符。相对路径加 `./` 前缀也能强制按普通根处理（`./a=b`）。

包的 `package.toml` 可以声明 `[modules]` 段，但**编译器不解析 TOML** —— 由 `tapm` 把它
翻译成上面的 `name=path` 条目再交给编译器。目前 `tapm test` 会自动带上清单里的别名；
直接 `tap build` / `tap run` 不经过 tapm，需要自己设 `TAP_MODULE_PATH`。

### 包边界

**在每一个搜索根里**，解析会试两次：

1. 按原路径 → `<根>/foo/lib.tp`
2. 按包边界 → 若 `<根>/foo/package.toml` 存在，说明 `foo` 是一个包，源码在它的
   `src/` 下，于是试 `<根>/foo/src/lib.tp`

两条都命中时报歧义错（和「成员名与模块文件重名」的处理一致），诊断带 import 语句的
位置：`error: ambiguous module 'pkg.lib': both '.../pkg/lib.tp' and '.../pkg/src/lib.tp' exist`。
都没有的目录按原路径解析，行为不变。

**包边界只对第一段判定**：`import foo.internal.util` 里只有 `foo` 会去探测 `package.toml`，
`internal/util` 不再逐层探测。

有了这条规则，`<包根>/packages/foo/` 这样的布局里 `import foo.lib` 就能直接解析到
`packages/foo/src/lib.tp`。

### 包模式：`tap build` / `tap run` / `tap check` 不带文件时

```text
tap build               # 只编译不运行，产物写到 <包根>/build/<name>（Windows: <name>.exe）
tap run                 # 编译完接着运行
tap check               # 只检查，不产出任何文件，也不会创建 build/
tap run main.tp         # 文件模式：现有行为，完全不变
```

**无参数才走包模式**，给了文件就是文件级。包模式下：

- 从当前目录向上找到含 `package.toml` 的那一层，那一层就是包根
- 按 `[package]` 的 `entry` 定位入口文件，按 `name` 命名构建产物
- `<包根>/build` 目录由编译器自己创建 —— **`tap check` 例外**，它用只读的解析路径
  （`resolve_package_entry`），检查不该有副作用

**产物是永久的**：`tap run` 编译到 `<包根>/build/<name>`，跑完不会删掉它；
`tap run -o <路径>` 同理——`-o` 指定的文件会保留。只有**没给 `-o` 的文件模式**
才走临时文件并在运行后清理。

编译器读 `entry` **只做极简扫描**，不引入通用 TOML 解析器：

- 只在 `[package]` 段内查找 `entry`
- 只接受 `entry = "双引号字符串"` 这一种写法
- 注释、其他键、空行一律跳过
- 找不到时给出明确诊断，而不是静默回退

包的目录布局约定（`package.toml` / `src/` / `packages/`）见 tapm 仓库的
`docs/design.md`。

### `tap new`：转发给 `tapm`

```text
tap new demo           # 等价于 tapm new demo
```

`new` 是包管理器的活，编译器**只转发**——参数原样透传、退出码原样返回，模板也只有一份
（在 `tapm` 里）。放在参数解析之前拦截，所以 `new` 之后的参数不会被 tap 自己的选项规则
干扰（项目名不该因为长得像选项就被拒）。

**tapm 的查找顺序**：先看编译器自己旁边（安装布局下两者都在 `<prefix>/bin`），再按 `PATH`
找。都找不到时报错并提示「装上 tapm 并放进 PATH，或直接跑 `tapm new`」——而不是把
`spawn` 的失败原样抛给用户。

**这条依赖是单向的、软的**：`tap new` 需要 tapm，但**构建路径不需要**——`tap build` /
`tap run` 完全独立于 tapm，tapm 坏了也不影响构建自己的项目。

对于 `std.*` 模块，编译器会先尝试 `TAP_STD_PATH`，并去掉模块名开头的
`std.`。例如 `TAP_STD_PATH=/path/to/std` 时，`import std.math;` 会查找
`/path/to/std/math.tp`。

CMake 安装会把 `std` 下的 `.tp` 文件复制到 `share/tap/std`，因此安装后的
编译器不依赖源码仓库也能导入标准库模块。

## 加载流程

```text
入口源码
  -> Parser 生成 ImportNode
  -> Module Loader 解析模块路径
  -> 递归解析模块及其依赖
  -> 解析名称空间并改写为唯一内部符号
  -> 合并函数链表
  -> 加载 Prelude
  -> 泛型单态化
  -> LLVM Codegen
```

Module Loader 使用规范化绝对路径标识模块，并在解析模块前记录该路径。因此：

- 同一文件被多次导入时只加载一次。
- 不同相对路径指向同一文件时只加载一次。
- 循环导入不会无限递归。
- 递归导入中的函数最终只生成一份 LLVM 定义。
- 同一模块使用多个别名时不会复制函数定义。

模块文件使用与入口文件相同的 Lexer、Parser 和 AST。Codegen 不直接处理
`ImportNode` 或源代码中的名称空间，只接收完成名称解析和合并后的
`ProgramNode.functions`。内部函数名采用源语言无法声明的唯一名称，避免不同模块的
同名函数发生冲突。

模块导出的泛型函数与普通函数使用相同的名称空间规则。调用名称解析完成后，泛型单态化会根据
调用处的具体类型生成内部函数实例；未被调用的泛型模板不会进入 LLVM Codegen。

## 错误诊断

找不到模块时，错误指向导入声明中的模块名：

```text
error: module 'modules.missing' not found
--> tests/compile-fail/modules/missing.tp:1:8
```

两个模块使用同一名称空间时，错误包含两条导入的位置：

```text
error: namespace 'util' is already used for module 'modules.math'
--> tests/compile-fail/modules/alias_conflict.tp:2:8
note: namespace was first imported here
--> tests/compile-fail/modules/alias_conflict.tp:1:8
```

省略名称空间调用且当前文件、Prelude 中均不存在该函数时，会按普通未定义函数报错：

```text
error: undefined function 'double'
--> tests/compile-fail/modules/unqualified_call.tp:4:12
```

通配/单成员导入引入的裸名与本文件顶层定义（或其他导入）重名时报错，不静默偏向：

```text
error: import from module 'modules.math' brings in 'double', which is already defined or imported in this file
--> tests/compile-fail/modules/wildcard_local_conflict.tp:3:8
note: rename one of them, or import the module as a namespace and qualify the call
```

## 调试与测试

`-parse` 只打印指定文件中的 `ImportNode`，不会展开模块内容：

```bash
./build/tap -parse tests/run-pass/modules/imports.tp
```

普通编译、`run`、`-emit-llvm-ir` 和 `-run-lli` 都会实际加载模块。项目中的模块回归用例包括：

- [`group_import.tp`](../tests/run-pass/modules/group_import.tp)：分组导入
  `import a.b.{self, X as Y}`，含 `self` 和组内 `as`
- [`group_import_wildcard.tp`](../tests/run-pass/modules/group_import_wildcard.tp)：
  分组里的 `*` 通配
- [`group_import_empty.tp`](../tests/compile-fail/modules/group_import_empty.tp)：空组诊断
- [`alias_root.tp`](../tests/run-pass/modules/alias_root.tp)：`TAP_MODULE_PATH` 的根别名
  （`aliasmod=fixtures/aliasroot`），并验证别名独占、不被同名普通根抢先
- [`alias_not_plain_root.tp`](../tests/compile-fail/modules/alias_not_plain_root.tp)：
  别名条目不当普通根，`import only` 不命中别名根下的文件
- [`imports.tp`](../tests/run-pass/modules/imports.tp)：默认名称空间、`as`、多别名、递归导入和标准库模块
- [`wildcard_import.tp`](../tests/run-pass/modules/wildcard_import.tp)：通配导入 `import mod.*`
- [`member_import.tp`](../tests/run-pass/modules/member_import.tp)：单成员导入 `import mod.member`
- [`member_alias_import.tp`](../tests/run-pass/modules/member_alias_import.tp)：单成员导入 + 别名
- [`wildcard_local_conflict.tp`](../tests/compile-fail/modules/wildcard_local_conflict.tp)：通配导入与本地定义重名
- [`member_local_conflict.tp`](../tests/compile-fail/modules/member_local_conflict.tp)：单成员导入与本地定义重名
- [`wildcard_import_conflict.tp`](../tests/compile-fail/modules/wildcard_import_conflict.tp)：两条通配导入引入同名裸名
- [`cycle.tp`](../tests/run-pass/modules/cycle.tp)：循环导入
- [`missing.tp`](../tests/compile-fail/modules/missing.tp)：缺失模块诊断
- [`member_missing.tp`](../tests/compile-fail/modules/member_missing.tp)：单成员导入的成员不存在诊断
- [`member_private.tp`](../tests/compile-fail/modules/member_private.tp)：单成员导入私有成员诊断
- [`wildcard_private.tp`](../tests/compile-fail/modules/wildcard_private.tp)：通配导入不带私有成员
- [`ambiguous_member.tp`](../tests/compile-fail/modules/ambiguous_member.tp)：成员名与模块文件重名的歧义诊断
- [`ambiguous_disambiguated.tp`](../tests/run-pass/modules/ambiguous_disambiguated.tp)：重名时改用名称空间导入消歧
- [`qualified_type_name.tp`](../tests/run-pass/modules/qualified_type_name.tp)：限定类型名在标注、结构体字面量、泛型实参、match 模式四个位置的解析
- [`qualified_type_name_unknown.tp`](../tests/compile-fail/modules/qualified_type_name_unknown.tp)：限定名前缀认出来但模块里没有该类型
- [`ambiguous_pub_type.tp`](../tests/compile-fail/modules/ambiguous_pub_type.tp)：命名空间导入不带裸名，
  诊断列出每个模块各自的限定写法
- [`namespace_import_type_scope.tp`](../tests/run-pass/modules/namespace_import_type_scope.tp)：
  入口文件自己声明的类型不会被命名空间导入里的同名类型顶掉
- [`namespace.tp`](../tests/run-pass/modules/namespace.tp)：本地函数与模块函数同名隔离
- [`alias_conflict.tp`](../tests/compile-fail/modules/alias_conflict.tp)：名称空间别名冲突
- [`unqualified_call.tp`](../tests/compile-fail/modules/unqualified_call.tp)：未限定导入函数调用诊断
- [`unknown_namespace.tp`](../tests/compile-fail/modules/unknown_namespace.tp)：未导入名称空间诊断
- [`missing_export.tp`](../tests/compile-fail/modules/missing_export.tp)：模块导出函数不存在诊断
- [`self_import.tp`](../tests/compile-fail/modules/self_import.tp)：入口文件自导入诊断
- [`extension_precedence.tp`](../tests/run-pass/modules/extension_precedence.tp)：扩展名在搜索根
  内部判断，高优先级根的 `.tap` 不会被别处的 `.tp` 抢走
- [`member_name_collision_without_member.tp`](../tests/run-pass/modules/member_name_collision_without_member.tp)：
  同名模块文件存在、但前缀模块没有该成员时按整模块导入
- [`import_shadows_prelude.tp`](../tests/compile-fail/modules/import_shadows_prelude.tp)：
  通配导入的裸名不能盖住 Prelude
- [`import_inside_function.tp`](../tests/compile-fail/parser/import_inside_function.tp)：
  `import` 只能出现在文件顶层

完整的测试目录结构、用例格式和运行方式见[测试文档](test.md)。

## 当前限制

**命名空间与可见性**

- `pub` 的顶层函数、常量、类型一律按 `别名.名字` 访问，命名空间导入不引入裸名。`pub`
  **类型**也带模块前缀（和函数/常量一样改名成 `__tap_module_N.Name`），引用处按三级查找
  解析（见「类型名的解析」）——所以两个模块可以定义同名的 `pub` 结构体或枚举。限定类型名
  `别名.类型名` 只认命名空间导入的别名（单成员 / 通配导入没有前缀可用，它们给的是裸名）。
- 没有 `pub` 的顶层函数和常量会改名成 `__tap_module_N.name`，既不导出、也不占全局名字，
  模块之间不会因为重名而冲突。
- `extern fn` 是例外：符号名必须和 C 符号一致，所以它保持原名，**会占住那个全局名字**。
  某个模块写了 `extern fn read(...)` 之后，导入它就不能再声明自己的 `read`，即使签名不同。
  要把它暴露给其他模块，写 `pub extern fn`。标准库底层能力统一走 `__tap_` 前缀的 Runtime
  符号，因此不占这类通用名。
- 入口文件不是模块，它的顶层符号不受 `pub` 影响。
- 模块内引用自己导出的常量按裸名改写，所以局部变量和参数不要和导出常量重名（常量用大写命名可避开）。
- 顶层常量只能用字面量初始化，不能写成引用其他模块符号的表达式。
- 支持名称空间、通配（`mod.*`）和单成员（`mod.member [as name]`）三种导入；不支持模块再导出
  （模块不能把导入的符号转出去）。
- 成员名与模块文件重名、**且前缀模块确实导出该成员**时（`import a.b.c` 里 `a/b/c.tp` 和
  `a/b.tp` 同时存在，并且 `a.b` 有成员 `c`）报歧义错误，不静默偏向；这种重名下同名的那个
  **模块**没有导入语法，只能改名。若 `a.b` 没有成员 `c`，`import a.b.c;` 按整模块导入。
- 裸名重名检查覆盖「本文件顶层定义 + 其他通配/单成员导入 + **Prelude**」，**类型也算在内**。
  命名空间导入不参与这个检查：它不带任何裸名，撞不上。
- Prelude（`print` / `exit` / `panic` 等）的冲突**单独报**：`import mod.*;` 带进来一个和
  Prelude 同名的 `pub` 成员时，直接报
  `error: import from module 'mod' brings in 'print', which is already provided by the prelude`。
  Prelude 是隐式注入的，用户没写任何 import 就默认拥有这些名字，静默换掉它是语义变化 ——
  所以只报错，不提供「导入优先」的选项。名称空间导入不受影响（裸名仍然指 Prelude）。
- 名称空间目前只能用于限定函数调用，不能作为值传递。
- 入口文件不能把自身再次作为模块导入。

**诊断**

- 模块符号被改名成 `__tap_module_N.name` 之后，诊断里的**函数名**统一改用原名（`original_name`）
  显示，不再泄漏内部符号。仍可能看到内部名的是极少数没有 `FunctionNode` 可用的位置，例如
  结构体/枚举名走 `function_base_name` 剥前缀 —— 那一层输出的是源名，不是 `__tap_module_N.`。
- 两个模块定义同名的 `pub` 类型**不再报错**（类型现在也带模块前缀）。裸类型名有歧义时报
  `type name 'P' is exported by both 'a' and 'b'`，**不带位置信息**（`VarTypeNode` 没有行列）。
  `struct expression type mismatch` 同样没有位置信息（后者是通用问题，非模块特有）。
- 访问模块私有的**常量**只报 `error: 'X' is private to module 'Y'`，没有位置信息；
  访问私有的**函数**带位置。
- 入口文件引用了某个模块的传递依赖时，只报 `namespace 'b' was not imported`，不提示
  `b` 其实是 `a` 的依赖。

**其他**

- `TAP_MODULE_PATH` 支持多个根（Unix `:`、Windows `;`），每个根还可以是 `name=path` 形式的
  别名；`TAP_STD_PATH` 仍是单个目录——标准库天然只有一个根，且 `std.` 不能被别名覆盖。
- 模块文件后缀接受 `.tp` 和 `.tap`。扩展名在**每个搜索根内部**判断：同一个根里先试 `.tp`
  再试 `.tap`，两者都有时以 `.tp` 为准；这个顺序不跨根，高优先级根的 `.tap` 胜过低优先级
  根的 `.tp`。
- **Windows 上模块去重不区分大小写**：文件系统本身大小写不敏感，`import mod;` 和
  `import Mod;` 指向同一个 `mod.tp`，只装载一次、共用一个模块前缀。非 Windows 平台按
  字面路径比较（大小写敏感文件系统上它们是两个不同的文件）。
