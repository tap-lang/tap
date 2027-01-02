# 借用与引用

tap 有两种指向别处的类型：

| 类型 | 名字 | 承诺 | 检查 |
| --- | --- | --- | --- |
| `*T` | 裸指针 | 无 | 不检查。寿命、别名、非空全由调用方负责 |
| `&T` | 共享借用 | 借用期内源对象有效，且不会被写 | 编译期检查 |
| `&mut T` | 独占借用 | 借用期内源对象有效，且只有我能写 | 编译期检查 |

`*T` 面向 C 互操作和底层库（`std.memory`、`std.vec`），`&T` / `&mut T` 面向普通代码。
两者在机器码里是同一个指针 —— 借用检查是纯编译期的，不产生任何运行时开销。

```text
fn increment(value: &mut i32) {
    value[0] = value[0] + 1;
}

fn length_of(text: &String): uint {
    return text.len();
}

fn main(): i32 {
    let count: i32 = 41;
    increment(&mut count);
    print("{}\n", count);      // 42

    let name: String = "tap";
    print("{}\n", length_of(&name));
    return 0;
}
```

## 语法

取地址表达式和类型都带 `&`：

```text
&value          // 共享借用，类型 &T
&mut value      // 独占借用，类型 &mut T

let a: &i32 = &value;
let b: &mut i32 = &mut value;
```

`mut` 只出现在借用语法里，**不是变量修饰符** —— tap 的局部变量本来就可写，不需要
`let mut x`。

可以取地址的目标和 `*T` 一致：变量、结构体字段（`&point.x`）、数组或指针元素
（`&items[1]`）。`const` 常量不能取地址（没有只读存储）。

方法接收者也可以写成借用，`impl` 里用 `&self` / `&mut self` 代替「参数名: 类型」：

```text
trait Shape {
    fn area(&self): i32;          // 共享借用接收者
    fn grow(&mut self, d: i32);   // 独占借用接收者
}
```

## 转换规则

| 从 | 到 | 允许 | 说明 |
| --- | --- | --- | --- |
| `&mut T` | `&T` | 是 | 能力收窄：独占降级成共享 |
| `&[T; N]` | `&[T]` | 是 | 数组引用降级成切片，长度编译期填入胖指针 |
| `&mut [T]` | `&[T]` | 是 | 切片的可变性收窄，同上 |
| `&T` / `&mut T` | `*T` | 是 | **遗忘借用**：放弃检查，之后由调用方负责 |
| `*T` | `&T` / `&mut T` | 只允许写 `&*p` | 裸指针没有承诺，隐式转换仍然禁止；`&*p` 是显式升级，见下 |
| `&T` | `&mut T` | 否 | 共享借用的调用方没承诺独占 |

`&mut T → &T` 在**所有**位置都成立，不只是 `&mut x` 这种字面量：手里已经拿着一个
`&mut T` 变量时（函数参数最常见），一样能当 `&T` 用。

```text
fn read(point: &Point): i32 { return point.x; }

fn use_mut(point: &mut Point): i32 {
    let shared: &Point = point;   // 赋值：可以
    let a: i32 = read(point);     // 传参：可以
    let b: i32 = point.peek();    // 调 &self 方法：可以
    return a + b;
}
```

`&T` 退化成 `*T` 是显式的，写出来就是「我知道我在干什么」：

```text
let reference: &i32 = &value;
let raw: *i32 = reference;     // 从这一刻起编译器不再管它
```

反方向要写成 `&*p`，而且**只检查类型、不检查寿命**：

```text
let raw: *i32 = reference;
let back: &i32 = &*raw;        // 显式升级：类型要匹配（*i32 → &u8 直接拒绝）
```

这条规则的意义是「把裸指针拉回检查器视野」—— 之后 `&*p` 和别的借用一样参与别名
冲突检查，但**没有任何寿命承诺**：`p` 指向的东西还活不活着，编译器不问，也不该问
（它本来就是你手动管理的）。要真正确认安全，只能在 `p` 一定有效的局部范围内用。

嵌套引用（`&&T`、`&mut &T`）的写法见 [`data-types.md`](data-types.md) 的类型表。

切片 `&[T]` / `&mut [T]` 和引用一样参与借用检查，只是机器码表示是胖指针
`{ptr, len}`：

```text
let a: [i32; 3] = [1, 2, 3];
let s: &mut [i32] = &mut a;   // 借走整个数组
a[0] = 9;                     // 错误：'a[0]' is mutably borrowed
s[0] = 5;                     // 通过切片写可以
```

切片下标 `s[i]` 在左值解析里视同「穿过引用」：元素在切片指向的存储里，不在本帧，
所以 `return &values[0];` 这类写法按「借的是函数外」处理。`Vec.as_slice()` /
`Bytes.as_slice()` / `String.as_bytes()` 返回的切片借用自接收者，切片存活期间
接收者不能被改写、搬走或扩容。子切片 `s.slice(start, end)` 同样借用自 `s`：
`let sub = s.slice(0, 2);` 之后，`sub` 存活期间源数组不能被改写。

## 检查规则

规则实现见 [`src/borrow.c`](../src/borrow.c)，在 Sema 之后、Codegen 之前跑一遍，
只走 AST，不生成任何 IR。

### 1. 借用不能逃出本函数

```text
fn bad(): &i32 {
    let local: i32 = 7;
    return &local;             // error: cannot return a reference to a value
}                              //        that lives in this function
```

引用型参数指向的是函数外，可以原样返回：

```text
fn identity(value: &i32): &i32 {
    return value;              // 合法
}
```

借用藏进结构体字段之后，类型里就没有任何「谁借了谁」的信息（`Holder` 和 `i32`
毫不相干），所以这条规则在**返回结构体 / 数组字面量时逐字段递归检查**：

```text
struct Holder { src: &i32 }

fn make(): Holder {
    let local: i32 = 7;
    return Holder { src: &local };   // error: field 'src' of the returned struct
}                                    //        borrows a value that lives in this function
```

借自引用参数的字段不受限制 —— 那层存储不在本帧，跟着返回没问题：

```text
fn view(pair: &Pair): Holder {
    return Holder { src: &pair.left };   // 合法
}
```

检查只走「值确实由这些字段拼出来」的位置：结构体字段、数组元素。**不进函数调用实参**
（`return wrap(Holder { src: &local })` 里借用能不能逃出去取决于 `wrap` 拿它做什么），
也没有跨语句的追踪 —— 先把结构体存进变量、再返回变量，目前不报（见
[`todo/borrow.md`](todo/borrow.md)）。

### 2. 借用不能比被借的值活得久

```text
let held: &i32 = &first;
if (first == 1) {
    let second: i32 = 2;
    held = &second;            // error: borrowed value does not live long enough
}
```

### 3. 独占借用期间，源对象不能被碰

```text
let exclusive: &mut i32 = &mut value;
let other: &mut i32 = &mut value;   // error: already mutably borrowed
print("{}\n", value);               // error: mutably borrowed and cannot be used
```

共享借用之间可以并存，但和独占借用互斥：

```text
let a: &i32 = &value;
let b: &i32 = &value;               // 合法
let c: &mut i32 = &mut value;       // error: already borrowed
```

同一条**语句**里也一样 —— 实参位置的借用不活到语句之外，但彼此之间仍然互斥：

```text
swap(&mut x, &mut x);               // error: 'x' is already mutably borrowed
compare(&x, &mut x);                // error: 'x' is already borrowed
f(&mut x, &mut y);                  // 合法：不同变量
g(&x, &x);                          // 合法：两个共享借用
```

实现上，语句内的临时借用单独记一份标记、语句边界清空，不和「活到作用域结束」的
持久借用混在一起。

### 借用的粒度是字段路径，不是整个变量

`&mut pair.left` 只占住 `pair.left`。判定方式是「两条路径有没有前缀关系」：
`/left` 和 `/right` 不相干，`/inner` 和 `/inner/value` 有（前者是后者的前缀，指向
同一块存储），而空路径（整个对象）是所有路径的前缀。

```text
let left: &mut i32 = &mut pair.left;
pair.right = 5;                         // 合法：兄弟字段
let right: &mut i32 = &mut pair.right;  // 合法：两条不相交的路径

let x: i32 = pair.left;                 // error: 这条路径已被独占借用
let whole: Pair = pair;                 // error: 整个对象是所有路径的前缀
```

数组下标也算一段路径。**常量**下标按具体元素比较：

```text
let first: &mut i32 = &mut items[0];
items[1] = 7;                           // 合法
items[i] = 7;                           // error：i 不是常量，只能按重叠算
```

下标不是常量（或不是字面量）时统一记成通配段 —— 判断不了是不是同一个元素，保守
按冲突处理。

路径穿过**引用**时（`p` 是 `&mut Point`，写 `p.x`）目标不在本帧，但**同一个引用变量
上的两次访问仍然会互相比较**：`let a = &mut p.x;` 之后写 `p.x` 会报错，写 `p.y` 不会。

```text
fn touch(p: &mut Point) {
    let left: &mut i32 = &mut p.x;
    p.x = 8;                          // error: p 上的 /x 已借出
    p.y = 9;                          // 合法：兄弟字段
}
```

穿过**裸指针**（`*T`）就不比了 —— 那是「遗忘借用」的出口，本来就不查。两个**不同**的
引用参数之间也不比：它们可能在运行时指向同一块内存，静态判断不了，和以前一样。

只放宽「互不相交的兄弟路径」这一侧，另一侧照旧：

```text
let whole: &mut Inner = &mut point.inner;
let part: &mut i32 = &mut point.inner.value;   // error: 父路径已借出
```

多级字段取地址（`&mut point.inner.value`）走的是同一套路径：`names.c` 把字段链变成
`NODE_FIELD_ACCESS` 之后，`generate_reference` 逐层求地址，层数不影响语义。

通过共享引用写也是禁止的 —— 那是 `&T` 唯一的承诺：

```text
fn peek(value: &i32) {
    value[0] = 5;                    // error: cannot write through a shared reference
}

let left: &mut i32 = &mut pair.left; // pair 是 &Pair 时报错：
                                     // cannot take a mutable borrow through a shared reference
```

### 4. 返回借用的函数必须只有一个引用参数

函数体是单独检查的，调用方看不到函数内部用了哪个参数，所以需要一条**签名约定**。
tap 采用 Rust 省略规则的子集：**返回借用时，函数必须恰好有一个引用型参数，返回值就
借自它。**

```text
fn first(values: &Vec<i32>): &i32 {
    return &values.data[0];      // 借自 values
}

fn pick(left: &i32, right: &i32): &i32 {
    return left;                 // error: 两个引用参数，无法确定借自哪个
}
```

调用点据此把借用的寿命继续传下去，所以穿过函数调用也一样会被查出来：

```text
fn relay(values: &Vec<i32>): &i32 {
    return first(values);        // 合法：仍然借自 values
}

fn bad(values: &Vec<i32>): &i32 {
    let numbers: Vec<i32> = vec.new();
    return first(&numbers);      // error: 返回的是局部变量的借用
}
```

调用点据此把借用登记到那个引用实参上，所以「拿着返回的引用去改源对象」会被拦下：

```text
let r: &i32 = first(&values);
values.data[0] = 5;              // error: 'values' is borrowed and cannot be assigned here
```

**两种调用写法判定一致。** `values.first()` 和 `first(&values)` 是同一个函数，
登记的也是同一件事 —— 以前只有接收者形态会登记，实参形态整条漏掉。

**粒度跟着实参走。** 实参是字段（`first(&pair.left)`）时借的只是那个字段，写
`pair.right` 不报；实参是整对象时按「整个对象被借走」算（`let r = first(&pair);`
之后写 `pair.right` 也会报）—— 签名里没有「返回的引用指向哪个字段」的信息，方向保守。

### 5. 方法调用也是一次借用

调方法时接收者要满足方法声明的借用方式：

| 接收者写法 | 对接收者的要求 |
| --- | --- |
| `&self` | 没有被 `&mut` 借走（共享借用之间可以共存） |
| `&mut self` | 没有被任何借用占着 |
| 按值接收 `self` | 没有被任何借用占着 —— 值被整个拿走，调用方手里的引用会悬垂 |

```text
let held: &Vec<i32> = &values;
values.free();          // error: cannot call method 'free' on 'values'
                        //        while it is borrowed

let w: &i32 = r.width();
r.grow(1);              // error: 'r' is borrowed and cannot be assigned here

let p: Point = Point { x: 1 };
let r: &i32 = p.peek();
p.reset();              // error: 'p' is already borrowed, so it cannot be
                        //        borrowed mutably
```

接收者写在 AST 里（`FunctionCallNode.receiver`），所以「接收者」不限于变量 ——
`board.left.bump()`、`list.get(0).peek()` 都按同一套规则判。粒度跟着接收者的路径走：

```text
let held: &mut Point = &mut board.left;
board.right.bump();     // 合法：兄弟字段
board.left.bump();      // error: 'board' is already mutably borrowed
```

方法返回借用时，这次借用会登记到接收者身上（`let r = p.peek()` 之后 `p` 就被借走了）。
**只对返回值是引用的方法生效** —— 否则 `let n = vec.len()` 会让后面所有
`vec.data[i] = x` 全部误报。

登记的路径是**整个接收者**：方法签名里没有「返回的引用指向哪个字段」的信息，所以
`let r = p.peek()` 之后连 `p.right = x` 也会报。要精确到字段得等生命周期参数。

注意：从**裸指针**绕出去的借用不受这条保护（`&values.data[0]` 里的 `data` 是 `*T`），
那是显式的「遗忘借用」，规则 2 也管不到它。

### 「在栈帧里」是怎么判定的

规则 1 需要区分 `&local.field`（栈帧）和 `&param.field`（别处）。判据是**左值路径
有没有穿过指针或引用**：

```text
fn left_of(pair: &Pair): &i32 {
    return &pair.left;           // 合法：pair 是借用，字段在别处
}

fn bad(pair: &Pair): &i32 {
    let local: Pair = Pair { left: 1, right: 2 };
    return &local.left;          // error: 字段就在本函数的栈帧里
}

fn bad_array(values: &i32): &i32 {
    let items: [i32; 3] = [1, 2, 3];
    return &items[0];            // error: 数组元素在栈帧里
}
```

同样地，`&values.data[0]`（`data` 是 `*T`）算作函数外 —— 元素在堆上，`Vec` 活着
就一直有效。

## 移动语义：`owned` 类型

借用检查回答「引用会不会悬垂」，移动检查回答另一个问题：**值还在不在原地**。

```text
let a: Vec<i32> = vec.new();
a.push(1);
let b: Vec<i32> = a;     // a 的值搬进 b
print("{}\n", a.len());   // error: use of moved value 'a'
```

以前 `let b = a;` 只是把 `{data, len, cap}` 逐字节复制一份，两个变量指向同一块
缓冲区；两份都 `free` 就是 `double free`，只留一份又不知道哪份才算数。现在这类值
按值使用等于**搬走**：搬完之后原变量空了，再用就是编译错误。

### 哪些类型会被搬走

结构体通过实现 `Drop` 声明「这个类型拥有堆上的资源」：

```text
pub struct Vec<T> {
    data: *T,
    len: uint,
    cap: uint,
}

impl Drop for Vec<T> {
    fn drop(&mut self) {
        // 归还缓冲区
    }
}
```

`impl Drop` 是唯一的声明点：它同时说明「我不是 Copy」和「退出作用域时做什么」。
早期版本还有 `struct Vec<T> owned` 这个写法，现在已删除——两个地方声明同一件事时，
漏写一处就会得到「能复制两份、各自都认为自己拥有资源」的类型，而这正是最容易写出
double free 的形态。

判定是递归的（见 `src/types.c` 的 `tap_type_is_copy`）：

| 类型 | 语义 | 说明 |
| --- | --- | --- |
| 标量、`*T`、`&T`、`&mut T`、函数指针 | Copy | 复制句柄不产生第二个主人 |
| `String` | Copy | 引用计数：复制只是把计数 +1 |
| 定长数组 `[T; N]` | 跟元素走 | 元素是 Move 就整体 Move |
| 实现了 `Drop` 的结构体 | Move | 显式声明拥有资源 |
| 含这种字段的结构体 / 枚举 | Move | 有一个字段是 Move 就整体 Move（`StringBuilder` 里的 `Bytes` 就是这样） |
| 其余结构体 / 枚举 | Copy | 只由 Copy 字段拼成 |

标准库里的 `Vec` / `Bytes` / `File` / `Dir` / `Socket` 都实现了 `Drop`（`StringBuilder`
没有自己的 `Drop`，它的 `Bytes` 字段替它兜住）。它们的读操作收 `&T`（看一眼不动
所有权），关闭 / 释放收 `&mut T`（原地把句柄置空）或者按值收（彻底吃掉）。

### 哪些动作算搬走

| 位置 | 例子 | 搬走的是 |
| --- | --- | --- |
| `let` 绑定 | `let b = a;` | 右值里的变量 |
| 赋值 | `a = b;` | 右值里的变量（左值槽重新变成「有值」） |
| 按值传参 | `consume(v)` / `v.consume()` | 实参 / 接收者 |
| 按值返回 | `return v;` | 返回的变量 |
| `match` 的匹配值 | `match (v) { ... }` | 被匹配的变量 |

**类型从哪来**：`let b = a;` 要判断 `a` 是不是 Move，靠的是声明的类型。没写标注时，
Sema 会在借用检查**之前**把右值的类型推断出来写回声明——结构体字面量、方法调用的
返回类型（按接收者查实现）、字段访问、数组字面量、`&x` 都在覆盖范围内。所以下面
两种写法在移动检查眼里完全一样：

```text
let a: Conn = Conn { name: "db" };
let a = Conn { name: "db" };
```

推断只填**非纯标量**类型（结构体 / 枚举 / 指针 / 数组 / 函数指针）：标量声明仍然留给
Codegen 的标量路径，`let x = 42;` 的代码形态和行为不变。标注了 `*T` 的裸指针仍按
「遗忘借用」处理，但推断出来的指针类型不享受这个待遇（`VarDeclNode.type_inferred`
记录这个区别）。

搬走之后再读、取地址、调方法、或者再搬一次，都会报 `use of moved value`。
**重新赋值可以恢复**：

```text
let a: Vec<i32> = vec.new();
let b: Vec<i32> = a;    // a 空了
a = vec.new();          // 槽里又有值了
a.push(1);              // 合法
```

### 搬走期间不能有活的借用

搬走会把存储里的指针交给别人，所有指向它的引用都会悬垂，所以借用还活着时不能搬：

```text
let a: Buffer = Buffer { data: null, length: 3 };
let view: &Buffer = &a;
let b: Buffer = a;          // error: cannot move out of 'a' because it is borrowed
```

这条比写入更严格：写入只和 `&mut` 冲突，搬走和**任何**借用都冲突 —— 共享借用的
调用方也握着一个即将失效的地址。

### 控制流汇合

- **分支取并集**：一条路搬走了、另一条没搬，汇合后按「已搬走」处理。宁可要求重新
  赋值，也不让悬垂值从没走的那条路溜出去。
- **以 `return` / `break` / `continue` 结束的分支不参与合并**：那条路不会走到汇合点，
  所以 `if (x) { return parts; } ... return parts;` 是合法的。
- **循环体**：循环可能一次都不执行，所以退出循环后的状态 = 进入前 ∪ 执行后。在循环里
  搬走一个循环外声明的变量，循环之后再用就会报错。

### 粒度是字段路径

搬走 `value.items` 之后，`value.keys` 照常能用，但读整个 `value` 就不行了 ——
里面缺了一块：

```text
let items: Vec<Json> = value.items;      // 只搬走 items
let keys: Vec<String> = value.keys;      // 合法：兄弟字段还在
print("{}\n", value.kind);              // 合法：标量字段没被动过
let copy: Json = value;                  // error: use of partially moved value 'value'
```

重新写回那个字段（`value.items = vec.new();`）就把这块存储标回「有值」，可以继续
整体使用。

`match` 的载荷绑定是新的变量，不受被匹配值的搬走状态影响。
- `is_ok` / `is_err` 是**只读判别标签的内建**（自由调用 `is_err(r)` 与方法形式
  `r.is_err()` 都算），不消费实参：判完态后原来的 `Result` 照样能 `match`，载荷是
  `Drop` 类型也不会被搬走。
- `unwrap` / `unwrap_or` / `expect` 仍**按值**收 `Result`（和 Rust 的 `unwrap(self)`
  一致），所以「先 `is_ok` 再 `unwrap`」在 `unwrap` 那步会报搬走 —— 用 `match` 一次
  拿到底，或者先 `let value = ...` 再传 `&value`。

### 离开作用域自动析构

搬到新主人手里的资源不会自己消失，所以拥有资源的类型退出作用域时，Codegen 会调用它
自己的析构函数。声明方式是 Prelude 里的 `Drop` trait：

```text
struct Conn { id: i32 }

impl Drop for Conn {
    fn drop(&mut self) {
        print("close {}\n", self.id);
    }
}
```

std 里的类型都改成了 `impl Drop`，所以查找析构函数的第一站就是 `drop` 方法；为了兼容
早期只写了自由函数的代码，查找仍然按 `drop` → `free` → `close` 三个名字依次尝试：

| 类型 | 析构实现 | 做什么 |
| --- | --- | --- |
| `Vec<T>` / `Bytes` | `impl Drop` | 先逐元素析构，再还缓冲区（和显式 `free` 做的事一样） |
| `StringBuilder` | 没有自己的 `Drop` | 字段 `Bytes` 退出时递归析构 |
| `File` | `impl Drop` → `close` | 关句柄并置空，重复关闭安全 |
| `Dir` | `impl Drop` → `close_dir` | 关目录句柄并置空 |
| `Socket` | `impl Drop` → `close_socket` | 关 fd 并置 -1 |

`drop` / `free` / `close` 这套名字匹配是**给老代码留的兼容层**：`free` 按值收（调用即
代表用完了），`close` 收 `&mut`（关完把句柄置空）。新代码一律写 `impl Drop` —— 声明点
和实现点在同一处，不用再靠函数名去猜，也不用担心有人把 `drop` 改名成 `close_dir` 之后
自动析构悄悄失效（这正是 std 早期给 `Dir` / `Socket` 各补一个 `drop` 转发的原因）。

**分工：非 String 资源归析构函数，String 字段归编译器**。找到自己的析构函数之后，
编译器不再逐字段递归释放 —— 缓冲区、句柄要在 `drop` 里自己还。`String` 字段是例外：
它的引用计数由编译器在 `drop` 返回后统一 release 一次（retain / release 是编译器私有的，
用户放不掉那份引用）。所以析构函数自己把字段置空、或改成字面量，都不会重复释放。

配套规则：

- **搬走的值不再析构**：`vec.free(v)` 之后 `v` 是空壳，作用域退出时不会再 free 一次。
- **String 走引用计数**：`String` 是 Copy，离开作用域只 release 一份引用，和 owned
  析构是两条独立的路；聚合里的 String 字段被递归 release。
- **覆写旧值先析构旧值**：`v = vec.new();` 的前一行相当于 `vec.free(v)`。
- **`break` / `continue` 先析构**：跳转前把循环体里已声明的变量还掉，否则每跳一次漏一块。
- **`return` 与 `?` 都先析构**：`?` 的失败路径和 `return` 走同一套收尾，所以
  `let buffer = vec.new(); let text = f()?;` 在失败时不会漏掉 buffer。
- **`match` 的载荷绑定是新主人**：绑走的是句柄类载荷时，由绑定在分支结束时释放；
  被匹配变量只剩空壳 —— 跳过它的 owned 析构、只放 String 引用，否则两边各释放一次。
- **枚举构造按搬走处理**：`E.Item(v)` 之后 `v` 不能再用了（`use of moved value`），
  载荷里只留一份所有权。
- **枚举按 tag 析构**：`Result<File, String>` 这类值离开作用域时只析构**激活变体**的
  载荷。降级后的枚举是「tag + 所有变体载荷展平」，未激活变体的字段是零值占位 —— 一律
  遍历会把零值当真句柄：`Socket.fd == 0` 看着是个有效 fd，一关就把 stdin 关了。
- **字段搬走按变量粒度处理**：`let items = value.items;` 之后整个 `value` 不再析构，
  兄弟字段的资源会漏一次（泄漏优于重复释放）。
- **容器递归析构元素**：`Vec.free` / `Vec.clear` / `Vec.set` 都先按元素类型析构旧值
  （见下面「容器怎么知道元素怎么释放」）。
- **`match` 载荷按字段交接**：绑定接管**整个**载荷（含 String 的引用计数），被匹配
  值记下「哪些顶层字段已经搬走」，析构时只跳过那些字段。`Holder { name: String,
  items: Vec<i32> }` 作载荷时 String 和缓冲区各释放一次，不多不少。
- **返回值只交一份**：`return holder;` 把变量那一份直接搬成调用者的，不再多 retain
  一次；`return E.Item(holder);` 的载荷同样带着自己那份进变体，构造值本身登记成
  「没人接管就释放」的临时值。
- **覆写旧值先析构旧值（确定的槽位）**：`p.field = 新值`、`arr[i] = 新值` 都会先
  释放旧值；只处理「栈上的结构体字段」和「本地数组元素」，指针目标位置另说。

### 容器怎么知道元素怎么释放

`Vec<T>` 的缓冲区在堆上，元素什么时候析构只有容器知道 —— 但 std 是 tap 写的，
写不出「对任意 `T` 调一次析构」。所以 `std.memory` 里有两个**只声明、由 Codegen
在调用点展开**的钩子：

```text
pub fn __tap_drop_elements<T>(data: *T, length: uint) { }   // 逐元素
pub fn __tap_drop_ptr<T>(data: *T, index: uint) { }          // 单个槽位
```

写这两个名字时编译期就知道 `T` 是什么，于是展开成一段循环（或一次）调用元素类型的
析构：元素是 String 就减引用计数，是 Vec 就 free 它的缓冲区，是自定义结构就按字段
递归。`Vec<Vec<i32>>` 因此能一路释放到底，`Vec<String>` 也不会留下字符串字节。

### 还没做的

- **指针目标位置的覆写不释放**：`p.field = 新值`（`p` 是指针 / 引用）、`p[i] = 新值`
  （`p` 是 `malloc` 出来的缓冲区）不析构旧值 —— 那块内存可能还没写入过，从里面读
  出来的指针是垃圾，析构它就是随机 free。要精确支持得给每个槽位配 drop flag。
- **drop 标记**：Rust 用 drop flag 处理「某个分支里才初始化」的变量，这里按「可能
  未初始化就跳过」+「泄漏优于重复释放」取舍。

## 借用的寿命到「最后一次使用」为止（NLL）

`&mut x` 绑定到变量之后，独占 `x` 到**这个引用最后一次被使用**的那条语句为止，
之后 `x` 就能重新读写：

```text
let exclusive: &mut i32 = &mut value;
exclusive[0] = 1;
print("{}\n", value);      // 合法：exclusive 之后不再使用
```

反过来，只要后面还会用到引用，源对象就不能碰：

```text
let exclusive: &mut i32 = &mut value;
print("{}\n", value);      // error: mutably borrowed and cannot be used here
exclusive[0] = 1;          // 这句还要用 exclusive
```

判定方式是「引用变量最后一次出现在哪条语句」：编译期先扫一遍函数体，给每条语句
编号、记下每个名字的最后一个使用点，再把借用的失效点设成那个编号。同一句里的使用
也算在内 —— `print("{} {}\n", value, exclusive[0])` 仍然冲突。

### 什么时候不放宽

引用变量出现在「指针可能活过这条语句」的位置时，借用仍然活到作用域结束：

- 装进结构体 / 数组（`Holder { src: r }`、`[r, s]`）；
- 作为函数实参传出去（调用方可能把它存起来）；
- 作为返回值；
- 赋给别的变量。

**方法调用的接收者不算逃逸**：`&self` / `&mut self` 只在调用期间借用，tap 没有全局
状态，方法没地方把接收者存到调用之后。所以 `held.len()` / `held.to_string()` 可以
作为借用的收尾：

```text
let held: &Vec<i32> = &values;
print("{}\n", held.len());
values.push(2);            // 合法：held 最后一次使用就是上一句
```

```text
let r: &i32 = &p;
consume(r);                // 传出去了，之后 p 仍算被借用
p = 2;                     // error: 'p' is borrowed and cannot be assigned here
```

`let s = r;` 是别名复制，不算逃逸，但 `s` 的活跃期会并到 `r` 上 —— `s` 还在用，
`r` 的借用就不算结束：

```text
let r: &mut i32 = &mut value;
let s: &mut i32 = r;
print("{}\n", value);      // error：s 后面还要写 value
s[0] = 9;
```

另外两种情况也保持保守：

- 一次都没用过的引用（`let r = &mut x;` 之后完全不提 r）仍然独占 `x` 到作用域结束 ——
  没找到使用点就不敢断定它真的不再使用；
- 预扫描遇到它不认识的语法节点时，**整个函数**退回词法语义。

### 一个已知的近似：分支按书写顺序编号

语句号是**线性**的，`if` 的两个分支按书写顺序排队，所以互斥的两条路径会被算成
先后发生：

```text
if (flag) {
    value = 2;             // 编号在前
} else {
    r[0] = 3;              // 编号在后 → r 被当成「活到这一句」
}
```

这两句永远不会同时执行，严格说不冲突，但检查器会报 `value` 被独占借用。方向是
**多报**：不会放过真正的悬垂，只是偶尔需要把借用收进更小的块。

**循环按「活到循环结尾」处理**：循环体内的使用会被提升到循环结束的编号 —— 循环体
可能执行多轮，本轮最后一次使用之后、循环结尾之前的写入在下一轮还会被读到：

```text
let s: &[i32] = &a;
while (i < 3) {
    print("{}\n", s[0]);
    a[0] = 9;              // error：下一轮还要读 s
    i++;
}
a[0] = 9;                  // 合法：循环已经结束
```

反过来，循环体内每轮重新声明的引用（`while (...) { let s = &a; ... }`）也会被保守
地当成活到循环结尾 —— 这是「提升到循环结尾」的代价，方向同样是多报。

`TAP_BORROW_LEXICAL=1` 强制退回词法语义（借用一律活到作用域结束），用来对比行为、
排查误报。

**临时借用不受影响。** 直接传给函数、不当变量保存的借用，在语句结束时就消失：

```text
increment(&mut count);     // 借用到此为止
print("{}\n", count);      // 合法
```

## 什么时候用哪个

- 普通函数参数、需要「借来看一眼」或「借来改一下」——用 `&T` / `&mut T`。
- 返回值需要指向参数内部（`fn first(v: &Vec<T>): &T`）——用 `&T`，见规则 4。
- 方法要读写 `self` 本身、或者要返回借用——接收者写 `&self` / `&mut self`，见下节。
- 结构体要长期保存指针、需要自己管寿命——用 `*T`。
- 和 C 打交道——用 `*T` 或 `c_string`。

## 方法接收者：`&self` / `&mut self`

trait 方法的接收者有三种写法，`&self` 让「方法返回借用」变得可能：

```text
trait Shape {
    fn area(&self): i32;
    fn grow(&mut self, delta: i32);
    fn width(&self): &i32;
}

impl Shape for Rect {
    fn area(&self): i32 { return self.width * self.height; }
    fn grow(&mut self, delta: i32) { self.width = self.width + delta; }
    fn width(&self): &i32 { return &self.width; }   // 借自 self
}
```

实现上 `&self` 被脱糖成「名字是 `self`、类型是 `&T`」的普通参数，所以：

- 方法体里的 `self.x` 和引用变量的字段访问走同一条路径，没有特例；
- `self` 是**引用型参数**，`pointee_rank` 是 -1（指向函数外），所以 `&self.width`
  可以原样返回，而 `&local` 不行；
- `&self` 方法里写 `self.x` 会报 `cannot write through a shared reference 'self'`；
- 规则 4 对方法同样适用：`fn get(&self): &T` 里接收者就是那「唯一的一个引用参数」。

方法调用同时也是对接收者的一次借用，所以下面两行都会报错：

```text
let w: &i32 = r.width();
r.grow(1);              // error: 'r' is borrowed and cannot be assigned here

let p: Point = Point { x: 1 };
let r: &i32 = p.peek();
p.reset();              // error: 'p' is already borrowed, so it cannot be borrowed mutably
```

## 诊断：一次报完

借用检查是**报完继续查**的，一个文件里的多处借用错误会一次全报：

```tap
fn main(): i32 {
    let x: i32 = 1;
    let a = &mut x;
    let b = &mut x;   // error: 'x' is already mutably borrowed
    let c = &x;       // error: 'x' is mutably borrowed, so it cannot be borrowed again
    x = 2;            // error: 'x' is mutably borrowed and cannot be assigned here
    return 0;
}
```

三条诊断、各带位置，退出码 1。报够 10 条就停（`error: too many errors (10), stopping
now`），免得一个系统性错误刷屏。

能做到这一点是因为借用检查是**纯 AST 走查**：不生成 IR、不碰 LLVM，报错之后继续走最坏
只是多几条诊断。Codegen 那边要麻烦得多（它一边检查一边生成 IR，报完继续会拿着不一致的
类型去调 `LLVMBuild*`），做法是让报错的语句自己收尾成合法 IR，见
[`src.md`](src.md#类型错误的语句级隔离codegen)。

两条实现上的注意点（改这里容易踩）：

- **一条语句只报一条。** `check_write_target` 里「被独占借用」「被共享借用」两个分支
  报完要 `return`，否则 `&x` 和 `&mut x` 同时挂着时同一行会出两条。
- **`let r = &mut x;` 的冲突检查只做一次。** 遍历表达式时已经检查过（位置是 `&mut x`
  本身，比整条语句精确），绑定之后再检查一遍就会为同一个错误报两条 —— 现在后者只调
  `mark_persistent_borrow` 登记状态、不报诊断。

报过错之后 `check_borrows` 返回 1，`main.c` 直接返回，**不进 Codegen** —— 有错时的 AST
状态不再可信。

## 当前限制（L1 的边界）

这些是**明确没做**的，不是 bug：

- **引用参数最多一个**才能返回借用。需要「借自哪个参数」更细粒度时得等生命周期参数。
- **结构体存借用：只检查「从函数里带出去」这一种情况，寿命本身仍然不跟踪。**
  `struct Holder { src: &i32 }` 是合法的（引用在机器码里就是指针），返回时逐字段检查
  挡住最常见、也最危险的那种悬垂：

  ```text
  struct Holder { src: &i32 }

  fn make(): Holder {
      let local: i32 = 7;
      return Holder { src: &local };   // error: field 'src' of the returned struct
  }                                    //        borrows a value that lives in this function
  ```

  借用**先装进变量再返回**同样拦得住 —— `let` / 赋值时会记一个「值里藏着本帧借用」
  的标记，跟着变量走（拷贝、整体重新赋值都会更新）：

  ```text
  fn make(): Holder {
      let local: i32 = 7;
      let h: Holder = Holder { src: &local };
      return h;                        // error: the returned value borrows something
  }                                    //        that lives in this function
  ```

  同一个标记也覆盖数组字面量、枚举载荷构造（`Maybe.Some(&local)`）以及它们的变量形态。
  判据只看**值整体**，所以 `return h.value;`（i32 字段）、`return r[0];`（解引用取值）
  不会被误报 —— 那两条返回的是拷贝，里面没有指针。

  但类型里没有寿命参数，所以「结构体活得比源长」的其他路径仍然漏：**存进 `Vec` 再
  带出去**、跨函数传递、以及从聚合值里抽一根引用再返回（`return h.src;`）。要做对需要
  生命周期参数（L2），代价是单态化的 key 从「类型」变成「类型 + 区域」。在那之前，
  **别让结构体长期持有借用**，需要带出函数时用 `*T` 并自己管寿命。
- **容器里的引用元素只保证「存得进去」，寿命仍不跟踪。** `Vec<&i32>` / `Vec<&mut T>`
  现在能正常构造和读取（`refs.push(&a)`、`refs.get(0)[0]`），但元素借的是谁、容器活多久，
  类型里没有信息 —— 和上一条是同一个洞：

  ```text
  let a: i32 = 1;
  let refs: Vec<&i32> = vec.new();
  refs.push(&a);
  a = 5;                    // 不报错，容器里那个引用照样指向 a
  ```

  想做对同样要等生命周期参数。用在局部、确保源比容器活得久是调用方的责任。
- **接收者只能是 `&self` / `&mut self` 这一层。** `&&self`、按值 + 借用的组合都不支持；
  方法签名里也不能出现生命周期标注。
- **借用只在「引用变量最后一次使用」之前有效（NLL）**，但遇到「指针可能逃出这条语句」
  的位置就退回作用域语义。循环体内的使用提升到循环结尾；`if` 两个分支按书写顺序
  编号（多报方向）。见上一节。
- **两个不同的引用参数之间不互相比较。** `fn f(a: &mut Point, b: &mut Point)` 里
  `a.x` 和 `b.x` 可能在运行时是同一块存储，静态判断不了，所以按「不同根」处理。
  同一个引用参数上的不同路径（`p.x` / `p.y`）照常区分。
- **自动 drop 只管实现了 `Drop` 的类型和 String。** 这类类型离开作用域时调它自己的
  析构函数（`drop` 方法，或老写法的 `free` / `close` 自由函数），容器顺着元素类型递归；
  String 走 Runtime 的引用计数，由编译器在 IR 里插桩 retain / release。裸指针不放，
  `drop` 也不处理「某个分支里才初始化」的变量（见 [`todo/borrow.md`](todo/borrow.md) 的 19 / 21）。

## 测试

- [`references.tp`](../tests/run-pass/types/references.tp)：`&x` 传给 `*T` 参数（遗忘借用）。
- [`reference_borrows.tp`](../tests/run-pass/types/reference_borrows.tp)：`&mut` 参数、
  共享借用、结构体字段借用、降级成裸指针。
- [`reference_scopes.tp`](../tests/run-pass/types/reference_scopes.tp)：借用随作用域结束，
  之后可以重新借用。
- [`borrow_last_use.tp`](../tests/run-pass/types/borrow_last_use.tp)：NLL —— 独占/共享
  借用都在最后一次使用之后失效（读源对象、写源对象、字段粒度、方法返回的借用、循环体内）。
- [`borrow_through_reference.tp`](../tests/run-pass/types/borrow_through_reference.tp)：
  引用参数上的字段借用按同根比路径（借 `p.x` 不挡 `p.y`），方法调用可以作借用收尾。
- [`borrow_return.tp`](../tests/run-pass/types/borrow_return.tp)：返回借用的函数
  （`fn first(v: &Vec<T>): &T`）、借用穿过函数调用、`&param.field`。
- [`reference_narrowing.tp`](../tests/run-pass/types/reference_narrowing.tp)：
  `&mut T` 当 `&T` 用的三条路径（赋值、传参、调 `&self` 方法）。
- [`struct_borrow.tp`](../tests/run-pass/types/struct_borrow.tp)：结构体保存借用
  （借自引用参数可以返回、函数内临时使用、降级成裸指针带出去）。
- [`self_reference.tp`](../tests/run-pass/traits/self_reference.tp)：`&self` / `&mut self`
  接收者、方法返回借用。
- [`self_by_value.tp`](../tests/run-pass/traits/self_by_value.tp)：impl 里裸 `self`
  （按值接收者，改的是副本）。
- [`self_reference_generic.tp`](../tests/run-pass/traits/self_reference_generic.tp)：
  泛型约束下的 `&self` 调用、引用接收者、方法互相调用。
- [`borrow_field_granularity.tp`](../tests/run-pass/types/borrow_field_granularity.tp)：
  借用粒度到字段 —— 借一个字段时写/借兄弟字段、常量下标互不相干。
- [`method_call_receivers.tp`](../tests/run-pass/types/method_call_receivers.tp)：
  方法接收者是任意表达式 —— 调用结果、字段链、数组元素、泛型容器字段。
- [`vec_reference_element.tp`](../tests/run-pass/types/vec_reference_element.tp)：
  容器装引用 —— `Vec<&i32>` 的 `push` / `get` / 传 `&Vec<&T>`、`Vec<&mut i32>` 原地写回、
  `&mut` 收窄成 `&`、以及与 `Vec<*i32>` 的实例隔离。
- `tests/compile-fail/borrow/` 和 `tests/compile-fail/traits/` 下每条规则一个用例；
  [`multiple_errors.tp`](../tests/compile-fail/borrow/multiple_errors.tp) 断言三处错误
  一次全报，[`error_limit.tp`](../tests/compile-fail/borrow/error_limit.tp) 断言第 10 条
  之后停下，[`return_nested_struct_holding_local_borrow.tp`](../tests/compile-fail/borrow/return_nested_struct_holding_local_borrow.tp)
  断言结构体字面量的字段检查会按层递归、也能穿过返回引用的调用，
  [`borrow_parent_while_child_borrowed.tp`](../tests/compile-fail/borrow/borrow_parent_while_child_borrowed.tp)
  和 [`use_whole_while_field_borrowed.tp`](../tests/compile-fail/borrow/use_whole_while_field_borrowed.tp)
  守住路径前缀关系的另一侧（借了父路径/整个对象就不能再借子路径或整体使用）。
  [`method_on_borrowed_field.tp`](../tests/compile-fail/borrow/method_on_borrowed_field.tp)
  守住「方法接收者按字段路径判借用」（兄弟字段可以调，被借走的那侧不行）。
  NLL 的三条边界各有一个用例：[`conflict_before_last_use.tp`](../tests/compile-fail/borrow/conflict_before_last_use.tp)
  （最后一次使用之前读源对象仍报错）、
  [`alias_copy_keeps_borrow_alive.tp`](../tests/compile-fail/borrow/alias_copy_keeps_borrow_alive.tp)
  （`let s = r;` 的别名把活跃期并过去）、
  [`argument_leak_keeps_borrow_alive.tp`](../tests/compile-fail/borrow/argument_leak_keeps_borrow_alive.tp)
  （引用作为实参传出去就不放宽寿命）。
  [`write_borrowed_field_through_reference.tp`](../tests/compile-fail/borrow/write_borrowed_field_through_reference.tp)
  断言引用参数上的字段借用也拦得住「绕过借用直接写」，
  [`reassign_reference_registers_borrow.tp`](../tests/compile-fail/borrow/reassign_reference_registers_borrow.tp)
  断言 `r = &mut y;` 之后新借的那边同样登记成持久借用，
  [`branch_reassign_keeps_borrow.tp`](../tests/compile-fail/borrow/branch_reassign_keeps_borrow.tp)
  断言分支里给外层引用重新赋值后借用记录不随块退出被清掉，
  [`loop_borrow_live_across_iteration.tp`](../tests/compile-fail/borrow/loop_borrow_live_across_iteration.tp)
  断言循环体内的使用提升到循环结尾（下一轮还会读，本轮不能写），
  [`slice_mut_borrow_conflict.tp`](../tests/compile-fail/borrow/slice_mut_borrow_conflict.tp)、
  [`slice_escape.tp`](../tests/compile-fail/borrow/slice_escape.tp)、
  [`slice_subslice_borrow.tp`](../tests/compile-fail/borrow/slice_subslice_borrow.tp)
  覆盖切片的借用登记。
- [`borrow_loop_after_loop.tp`](../tests/run-pass/types/borrow_loop_after_loop.tp)：
  循环结束后 NLL 释放借用（循环内最后一次使用提升到循环结尾，循环外可以写源数组）。

只跑借用相关的用例：

```bash
TEST_FILTER=borrow/ sh tests/run-tests.sh build/tap
TEST_FILTER=types/reference sh tests/run-tests.sh build/tap
TEST_FILTER=types/borrow sh tests/run-tests.sh build/tap
TEST_FILTER=traits/self sh tests/run-tests.sh build/tap
```

`TAP_NO_BORROW=1` 可以跳过整个借用检查，用来确认某段代码到底是被借用检查还是别的
阶段拦下的。`TAP_BORROW_LEXICAL=1` 把 NLL 关掉、退回词法语义，用来对比「这条报错
是不是 NLL 造成的」。
