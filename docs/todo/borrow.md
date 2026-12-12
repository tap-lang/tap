# 借用检查：还没做的

[`../borrow.md`](../borrow.md) 写的是**已经能用**的部分。本文记还没做的，每条都给出
「现在什么表现」「为什么现在不行」「改起来多大」。文中所有「现在什么表现」都在
2026-11-06 用 `build/tap` 实测过，不是推测。

已经落地的还有**移动语义（2026-11-28）**：实现了 `Drop` 的结构体按值使用等于搬走，
搬走之后再用就报 `use of moved value`；`Vec` / `ByteVec` / `StringBuilder` /
`File` / `Dir` / `Socket` 都已实现 `Drop`，标准库的句柄接口跟着改成 `&T` / `&mut T`。
同一天接上了**自动析构**：这类类型离开作用域自动调用 `drop`（老写法按 `free` /
`close` 名字找），搬走的值不再析构，`match` 搬走载荷后被匹配变量只放 String 引用。
收尾又补了五处「资源没登记所有权」的漏洞：`match` 的载荷绑定现在是载荷的新主人、
`?` 的失败路径跑和 `return` 同一套清理、`Dir` / `Socket` 的关闭函数叫 `close_dir` /
`close_socket`（不在名字白名单里，当时各补了一个 `drop` 转发）、枚举载荷构造
`E.Item(v)` 也记搬走、枚举值按 tag 只析构激活变体的载荷（否则零值占位会被当成
`fd 0` 关掉）。2026-12-02 起 `struct T owned` 关键字已删除，`impl Drop` 成为唯一
声明点，`Dir` / `Socket` 的 `drop` 转发也随之消失。见
[`../borrow.md`](../borrow.md#移动语义owned-类型)。

2026-11-28 又补了**容器递归析构**：`std.memory` 加了两个 Codegen 内建
（`__tap_drop_elements` / `__tap_drop_ptr`），`Vec.free` / `clear` / `set` 按元素类型
逐个析构旧值；`match` 载荷改成按字段交接（含 String 的 owned 类型不再漏句柄）；
栈上结构体字段和本地数组元素的覆写也先析构旧值；顺带修了「返回值多 retain 一份」、
「`T: Copy` 约束在方法形态下不生效」（`examples/json_poc.tp` 因此每跑必 double free）
和 `&String` 当 String 值用导致编译器 segfault 三个缺陷。

已经落地的：L0（`&T` / `&mut T` + 词法作用域检查）、L1（跨函数借用签名）、
`&self` / `&mut self` 接收者、`&mut T → &T` 收窄、语句内临时借用互斥、
`std.vec` / `std.byte_vec` 的 `&` / `&mut` 接口、**1c（返回结构体字面量时逐字段检查
借用是否指向本帧）**、**2（NLL：借用到最后一次使用为止）**、**8/9/10（见下表下方）**、
**4（`Vec<&T>` / `Vec<&mut T>` 的类型推断）**、**12（自由函数返回借用时调用点登记来源）**、
**5（嵌套引用 `&&T` 与脱掉裸指针的 `&*p`）**、**13（「值里藏着本帧借用」的变量状态：
经变量中转返回、枚举载荷构造都堵住；诊断消息带字段路径）**、**24（无类型标注的 `let`
也参与移动检查：类型推断提前到借用检查之前）**。

## 缺口一览

| # | 缺口 | 现在什么表现 | 收益 | 代价 |
|---|---|---|---|---|
| 1 | 结构体存借用不查寿命 | 字面量 + 经变量中转 + 枚举载荷都已挡住；**进 `Vec`、跨函数传递、抽字段引用**仍能带出悬垂 | 高 | 大 |
| 2 | ~~没有 NLL~~ | ✅ 已实现（2026-11-08），见下 | 中 | 中 |
| 3 | ~~借用粒度是变量，不是字段~~ | ✅ 已细化到字段路径（2026-11-07） | 中 | 中 |
| 4 | ~~`Vec<&T>` 推不出类型实参~~ | ✅ 已打通（2026-11-08），见下 | 低 | 中 |
| 5 | ~~不支持 `&&T`~~ | ✅ 已支持（2026-11-09），连 `&*p` 一起 | 低 | 小 |
| 6 | 多引用参数不能返回借用 | 报「两个引用参数，无法确定借自哪个」 | 中 | 大（等于 1） |
| 7 | ~~`StringBuilder` 仍是按值接口~~ | ✅ 已迁移到 `&` / `&mut`（2026-11-07） | 中 | 小 |
| 8 | ~~引用参数上的别名不查~~ | ✅ 同根路径比较（2026-11-08） | 高 | 小 |
| 9 | ~~引用重新赋值不登记借用~~ | ✅ `r = &mut y;` 也登记（2026-11-08） | 中 | 小 |
| 10 | ~~NLL 把方法接收者当逃逸~~ | ✅ 不再算逃逸（2026-11-08） | 中 | 小 |
| 11 | 两个引用参数互不比较 | `f(a: &mut P, b: &mut P)` 里 `a.x` / `b.x` 不算冲突 | 低 | 大（等于 1） |
| 12 | ~~自由函数返回借用，调用点不登记来源~~ | ✅ 实参形态也登记（2026-11-09），见下 | 高 | 小 |
| 14 | ~~`owned` 类型没有自动析构~~ | ✅ 已实现（2026-11-28）：按名字找 `drop` / `free` / `close`；搬走 / 覆写 / `break` / `continue` / `match` 载荷都处理了。`Vec.free` / `clear` / `set` 现在逐元素析构（2026-11-28 收尾） | 高 | 中 |
| 17 | `Vec.get` 对 owned 元素会浅拷贝 | ✅ 已收紧（2026-11-28）：`get<T: Copy>`，owned 元素编译期报错并指向 `get_ref` | 高 | 小 |
| 15 | ~~部分移动不支持~~ | ✅ 已按字段路径跟踪（2026-11-28）：搬走 `s.items` 之后 `s.keys` 照常可用，整体读 `s` 才报 | 低 | 中 |
| 16 | ~~`?` 与 `owned` 组合没处理~~ | ✅ 已实现（2026-11-28）：`?` 的失败路径跑和 `return` 同一套收尾，Ok 载荷按搬走接管，`let v = f()?;` 不再漏 | 低 | 小 |
| 18 | ~~`match` 载荷是「带 String 的 owned 类型」~~ | ✅ 已修（2026-11-28）：绑定接管整个载荷，被匹配值按**字段**记录哪些已经搬走；`Holder { name: String, items: Vec }` 不再漏句柄 | 中 | 中 |
| 19 | ~~字段 / 下标覆写旧值不释放~~ | ✅ 已修（2026-11-28）：栈上结构体字段、本地数组元素覆写前先析构。**指针 / 引用目标位置**仍不释放（可能未初始化），见 21 | 中 | 中 |
| 20 | 枚举构造搬走没检查 | ✅ 已补（2026-11-28）：`E.Item(v)` 之后再用 `v` 报 `use of moved value`，之前这里能编过、运行期 double free | 高 | 小 |
| 21 | 指针 / 引用目标上的覆写不释放 | `p.field = 新值`（`p` 是 `*T` / `&mut T`）、`p[i] = 新值`（缓冲区可能是刚扩容的未初始化槽）不析构旧值 | 中 | 中（要 drop flag） |
| 23 | ~~`T: Copy` 约束在方法形态下不生效~~ | ✅ 已修（2026-11-28）：`list.get(0)` 以前绕过约束把 owned 元素按值拷出来（`examples/json_poc.tp` 就是这么 double free 的），现在和 `vec.get(&list, 0)` 报同一条错 | 高 | 小 |
| 22 | 返回值多 retain 一份 | ✅ 已修（2026-11-28）：`return holder;`、`return E.Item(holder);`、`match` 分支把绑定交出去，都改成「搬走就不再 retain」，之前每调用一次漏一个字符串块 | 中 | 小 |
| 24 | ~~不写类型标注的 `let` 绕过 move 检查~~ | ✅ 已修（2026-12-02）：Sema 在借用检查**之前**把推断出来的高层类型写回声明（`VarDeclNode.type_inferred` 记住「这是推断的」），并把方法调用的返回类型也纳入推断（`vec.new()` 要按接收者找实现）。`let a = Conn { .. }; let b = a; print(a.id);` 现在报 `use of moved value 'a'` | 高 | 中 |

8/9/10 是 2026-11-08 做 NLL 复盘时实测发现的三条，当时文档里没有：

- **8**：`apply_indirection` 一穿过引用就把 `base` 清空，`let a = &mut p.x;` 之后
  `p.x = 8;` 一路畅通（`&mut self` 方法里很常见）。改成穿过**引用**时记下
  `alias_root`，冲突判定在同一个根下比路径；穿过**裸指针**仍然不查。
- **9**：`NODE_ASSIGNMENT` 只更新 `pointee_rank`，不建持久借用记录，所以
  `r = &mut y;` 之后写 `y` 不报。补上 `mark_persistent_borrow` + NLL 收窄。
- **10**：NLL 预扫描把方法接收者按「指针逃逸」记 `leaks=1`，导致
  `held.len()` / `held.to_string()` 之后借用不解封。tap 没有全局状态，`&self` 方法
  没地方存接收者，改成 `leaks=0`。

**11** 是 8 的必然结果：同一个引用参数内的路径能比了，但**不同**的引用参数之间
没法知道是否指向同一块内存，只能按不同根处理。真要做到位得给参数加「不别名」信息
（Rust 的 `&mut` 语义），和 1b 一起。

**12** 是 2026-11-09 复查时实测发现的漏报，方向**不安全**（该报的没报）：
`mark_method_receiver_borrow` 只处理 `call->receiver` 非空的调用，也就是 `p.peek()`
这种接收者形态；同一个函数写成自由调用 `peek(&p)` 时 `call->receiver` 是 NULL，
函数直接返回，借用根本没登记。于是：

```text
let r: &i32 = peek(&p);     // 实参形态
p.left = 5;                 // 以前不报；换成 p.peek() 就报
```

改成 `mark_return_borrow`：recevier 为空时按规则 4 找出那个引用参数（
`borrow_source_parameter`），取对应实参的左值作为借用来源。实参本身就有 `&` 节点，
冲突检查和诊断在遍历实参时已经做过，这条路只补 `mark_persistent_borrow` 登记，
避免同一个错误报两条。实参是 `&p.left` 时登记路径 `/left`，写 `p.right` 不受影响；
实参是整对象时路径为空，按「整个对象被借走」算。

用例：[`return_borrow_from_free_call.tp`](../../tests/compile-fail/borrow/return_borrow_from_free_call.tp)、
[`return_borrow_source.tp`](../../tests/run-pass/types/return_borrow_source.tp)。
全量 322 tests：321 passed, 1 skipped, 0 failed。

## 1. L2：结构体存借用的寿命

> **1c 已经落地（2026-11-07）。** 返回结构体 / 数组字面量时按字段递归检查，字段里的借用
> 只要指向本帧就报 `field 'src' of the returned struct borrows a value that lives in this
> function`，见 [`../borrow.md`](../borrow.md#1-借用不能逃出本函数)。下面「现在什么表现」
> 描述的是**当时**的状态，保留下来当作 1b 的动机。
>
> **2026-11-09 补了 1c 的另一半**：`let` / 赋值时记「值里藏着本帧借用」的标记，于是
> 「先装进变量再返回」和「枚举载荷构造 `Maybe.Some(&local)`」都堵住了（后者以前完全没查
> —— 它在 AST 里是普通调用，1c 的字面量检查覆盖不到）。还漏的是：**存进 `Vec` 再带出去**、
> 跨函数传递、以及从聚合值里抽一根引用再返回（`return h.src;`）。那几条要 1b 的生命周期
> 参数。

### 现在什么表现（1c 之前）

能编译，能跑，返回的是悬垂指针：

```text
struct Holder { src: &i32 }

fn make(): Holder {
    let local: i32 = 7;
    return Holder { src: &local };   // 编译通过
}
```

`tap -emit-llvm-ir` 退出码 0，无任何诊断。现在这一条会报错，但下面这种仍然漏：

```text
fn sneaky(): Holder {
    let local: i32 = 7;
    let h: Holder = Holder { src: &local };
    return h;                        // 目前不报：借用是经变量转手出去的
}
```

### 为什么现在不行

借用检查只在**单个函数体内**维护「栈帧秩」：`storage_rank` 是符号在符号表里的深度，
`pointee_rank` 是引用指向的东西在哪个帧（`-1` 表示函数外）。跨函数只知道一条约定 ——
「返回借用的函数恰好有一个引用参数，返回值借自它」（规则 4）。

结构体把借用藏进字段之后，类型里**没有寿命信息**，`Holder` 和 `i32` 的关系在类型系统
里根本不存在，调用方无从判断。

### 三条路线

**a. 直接禁止**（`struct Holder { src: &i32 }` 报错）

```text
error: struct field cannot hold a reference; use a raw pointer instead
```

改动最小：`sema` 或 `borrow.c` 里扫一遍结构体字段类型，见到 `is_reference` 就报。
代价是砍掉合法用法（「函数内临时组装一个持有借用的视图结构体」是很自然的写法）。

**b. 生命周期参数**（`struct Holder<'a> { src: &'a i32 }`）

Rust 的路线，要做对必须连单态化一起改：**单态化的 key 从「类型」变成「类型 + 区域」**，
`substitute_type` / `unify_type` / impl 表查找全都要带上区域变量。改动量大概是 L0+L1
的总和，且会渗透到 `generics.c` 的每一处。

**c. 折中：允许存，但禁止从函数返回**（✅ 已实现，2026-11-07）

规则改成「结构体字面量里的借用，其源必须来自本函数的参数（`pointee_rank < 0`）」：

```text
fn view(pair: &Pair): Holder {
    return Holder { src: &pair.left };   // 合法：借自参数
}

fn bad(): Holder {
    let local: i32 = 7;
    return Holder { src: &local };       // error: 结构体把本帧的借用带出了函数
}
```

实现上不需要改类型系统：`borrow.c` 已经能算「这个借用来自本帧还是别处」（规则 1 用的
就是这套判定），只要在**返回结构体字面量**时对每个字段递归检查一遍即可。能挡住
`make(): Holder` 这类最常见、也最危险的悬垂，代价小一个数量级。

落在 `src/borrow.c` 的 `check_escaping_borrow`，从 `NODE_RETURN` 进来；递归走结构体
字段和数组元素，**不进函数调用实参**（`wrap(Holder { src: &local })` 里借用会不会逃出去
取决于 `wrap` 做什么，静态判断只会误报）。用例：
[`return_struct_holding_local_borrow.tp`](../../tests/compile-fail/borrow/return_struct_holding_local_borrow.tp)
（最基本的 `make()`）、
[`return_nested_struct_holding_local_borrow.tp`](../../tests/compile-fail/borrow/return_nested_struct_holding_local_borrow.tp)
（第二层字段 + 穿过返回引用的调用）、
[`struct_borrow.tp`](../../tests/run-pass/types/struct_borrow.tp)（不该报的三种写法）。

剩下的洞（把借用装进结构体后，结构体活得比源长）仍然存在，但那种情况通常需要显式
存到别的变量里再跨作用域，比「函数直接返回」少见得多。**下一步要真想堵住它，可以给
`BorrowSymbol` 加一个「持有本帧借用」的状态，跟着 `let` / 赋值传播** —— 但赋值、字段
赋值、按值传参都要跟着维护，误报风险明显高于 1c，所以单独做。

## 2. 没有 NLL（✅ 已完成，2026-11-08）

> 已按下面的「改法」落地，实现在 `src/borrow.c` 的「NLL：活跃性预扫描」一节：
>
> 1. `BorrowRecord` 增加 `dead_at`（借用在第几条语句之后失效，`INT_MAX` = 作用域结束）。
> 2. `prepare_nll()` 在每个函数正式遍历**之前**跑一趟预扫描：按和 `walk_statement`
>    **完全相同的顺序**给语句编号（1 起），记下每个名字最后一次出现在哪条语句
>    （`LastUseEntry.last_stmt`）以及它是否出现在「指针可能活过这条语句」的位置
>    （`leaks`）。
> 3. `let r = ...` 建立持久借用时，`apply_borrow_lifetime()` 把刚建的记录 `dead_at`
>    设成 `last_use(r)`；冲突判定（`collect_overlapping_borrows`）跳过 `dead_at`
>    已经过去的记录。
>
> 落地时的取舍（都是往保守方向）：
>
> - **`leaks` 就不收窄**：引用装进结构体/数组、作为调用实参、作为返回值、赋给别的
>   变量 —— 指针可能活过这条语句，寿命仍是整个作用域。
> - **一次都没用过的引用也不收窄**：没找到使用点就不敢断定它真的不再使用。
> - **预扫描遇到不认识的节点 → 整个函数退回词法语义**。语句编号一旦和正式遍历错位，
>   `last_use` 就会偏小、借用提前失效（= 漏报悬垂），所以宁可整函数放弃。
> - **`let s = r;` 按别名处理**：`s` 的活跃期并到 `r` 上（`AliasEdge` + 不动点传播），
>   否则 `let r = &mut x; let s = r; use(s); x = 1;` 会让 r 的借用提前结束。
> - **`TAP_BORROW_LEXICAL=1` 退回词法语义**，方便对比和排查误报。
>
> 后续（2026-11-08）又调了三处，见缺口表 8/9/10：方法接收者不再算「逃逸」
> （否则 `held.len()` 之后借用解不开）、引用重新赋值也登记持久借用、
> 引用参数上的字段借用按同根比路径。
>
> 已知近似：语句号是线性的，`if` 两个分支按书写顺序编号，互斥分支会多报一次。
> 方向保守，写在 [`../borrow.md`](../borrow.md) 的 NLL 一节里。
>
> 用例：`tests/run-pass/types/borrow_last_use.tp`（独占/共享借用失效、字段粒度、
> 方法返回的借用、循环体内）；三个 compile-fail 守边界：
> `conflict_before_last_use.tp`、`alias_copy_keeps_borrow_alive.tp`、
> `argument_leak_keeps_borrow_alive.tp`。全量 299 tests：298 passed, 1 skipped, 0 failed。
>
> 下面保留原来的分析和改法，作为设计记录。

### 当初什么表现

```text
let value: i32 = 1;
let exclusive: &mut i32 = &mut value;
exclusive[0] = 7;
print("%d\n", value);      // error: 'value' is mutably borrowed and cannot be used here
```

`exclusive` 在上一行之后就没再用过，但 `value` 依然被独占借到作用域结束。

### 为什么现在不行

检查器是**作用域秩**模型：`&mut x` 一旦绑到变量，就留下一条 `BorrowRecord`（带建立时
的作用域秩），出作用域才清。没有「最后一次使用」的概念，也就没有活跃点分析。

### 改法

给每个引用符号记一个 `last_use_stmt`（遍历 AST 时给每条语句编号，任何读取该符号的地方
都刷新它），冲突判定从「借用秩 >= 当前秩」改成「借用秩 >= 当前秩 **且** last_use >= 当前语句」。

代价是要在 `borrow.c` 里加一趟编号 + 一遍活跃性扫描（现在的实现是单趟前向遍历）。
副作用是**报错位置会漂移**：以前错误固定落在 `&mut` 所在作用域，之后会落在第一次冲突的
语句上 —— 这正是 `borrow.md` 里说的「有意的保守」被放弃的部分。

### 建议

先只对 `&mut` 做（`&` 共享借用的冲突本来就少），并且保留一个开关（`TAP_BORROW_LEXICAL=1`）
回到词法语义，方便对比排查。

## 3. 借用粒度是变量，不是字段（✅ 已完成，2026-11-07）

> 已按下面的「改法」落地：`BorrowSymbol` 上的两个 `*_borrow_rank` 整数换成挂在
> `BorrowContext` 上的 `BorrowRecord` 链表，每条记录带 `base + path`。路径的段写成
> `/left`、`/left/next`（字段链）、`/items/#0`（常量下标）、`/items/*`（非常量下标，
> 通配），空串表示整个对象。冲突判定改成 `paths_overlap()`（两条路径互为前缀即重叠）。
> 新用例：[`run-pass/types/borrow_field_granularity.tp`](../tests/run-pass/types/borrow_field_granularity.tp)、
> [`compile-fail/borrow/borrow_parent_while_child_borrowed.tp`](../tests/compile-fail/borrow/borrow_parent_while_child_borrowed.tp)、
> [`compile-fail/borrow/use_whole_while_field_borrowed.tp`](../tests/compile-fail/borrow/use_whole_while_field_borrowed.tp)。
> 全量 289 tests：288 passed, 1 skipped, 0 failed。
>
> 落地时的两个取舍：
>
> 1. **路径穿过引用/指针就不跟踪**（`base` 置空，记录根本不参与比较）。这样
>    「两个引用参数可能指向同一块内存」那个风险自动消失 —— 不是「保守按冲突算」，
>    而是「这两处都不归本帧管」。
> 2. **方法返回借用的登记仍然是整个接收者**（路径为空）。方法签名里没有「返回的
>    引用指向哪个字段」的信息，`let r = p.peek()` 之后 `p.right = x` 照样报。
>
> 顺带发现的 Codegen 缺口（`&mut a.b.c` 多级字段取地址报 `pointer expression type
> mismatch`）后来在**名字归一**那次一起修掉了：字段链变成 `NODE_FIELD_ACCESS` 之后，
> `generate_reference` 直接走 `expression_address`，多级和一级是同一条路。

### 当初什么表现

```text
struct Pair { left: i32, right: i32 }

let p: Pair = Pair { left: 1, right: 2 };
let a: &i32 = &p.left;
let b: &mut i32 = &mut p.right;   // error: 'p' is already borrowed,
                                  //        so it cannot be borrowed mutably
p.right = 5;                      // error: 'p' is borrowed and cannot be assigned here
```

读 `p.right` 是允许的（`check_plain_use` 只拦 `&mut` 借出时的独占冲突），但**写另一个
字段**被拦。两个字段在内存上完全不重叠，这里报错是纯保守。

### 为什么当时不行

`BorrowSymbol` 只存 `mutable_borrow_rank` / `shared_borrow_rank` 两个整数，记的是
「这个**变量**被借走了」，没有记「被借走的是哪个字段」。

### 当时的改法

把两个秩换成一张「借用路径」小表：每条借用记 `base 符号 + 字段/下标链`（例如
`p.left`、`items[2].x`）。冲突判定从「同一个符号」改成「路径有前缀关系」：

- `p` 和 `p.left` → 冲突（前者包含后者）
- `p.left` 和 `p.right` → 不冲突
- `p.left` 和 `p.left` → 冲突

判定逻辑直接复用 `borrow.c` 里已有的 `resolve_lvalue` 那套「左值路径」遍历。

## 4. `Vec<&T>` 推不出类型实参（✅ 已完成，2026-11-08）

> 实际根因**不是**当初猜的「`unify_type` 不认模板参数 vs 引用类型」——那条路一直是通的
> （接收者 `Vec<&i32>` 能正常把 `T` 绑成 `&i32`）。真正卡住的是**实参那一侧**：
> `&a` 这种取地址表达式在 `process_expression` 里只能给出 `*T`（取地址的结果在机器码
> 层面就是指针），于是一个 `T` 被推断成两种类型 —— `&i32`（来自容器声明）和 `*i32`
> （来自实参），`bind_type` 判定冲突。
>
> 改了两处（`generics.c`）：
>
> 1. `bind_type` 遇到「只差引用/裸指针一层」的两种类型时视作同族，并**保留引用那一侧**
>    （引用多一层「借自哪、能不能写」的信息，换成裸指针会让实例化出来的签名退化成
>    不受检查的版本）；
> 2. `type_key` 把引用和裸指针的单态化键分开（`r_i32` / `rm_i32` / `p_i32`）。原来
>    `&i32` 和 `*i32` 都映射成 `p_i32`，`Vec<&i32>` 和 `Vec<*i32>` 会撞进同一个实例 ——
>    这在放开第 1 条之后立刻变成真 bug。
>
> 放宽的只是「能不能绑到同一个 `T`」，**传参规则没动**：`&T` 传不进 `&mut T` 参数、
> 裸指针也升不成引用，两条都有 compile-fail 用例守着
> （[`reference_element_mutability.tp`](../tests/compile-fail/types/reference_element_mutability.tp)、
> [`reference_element_from_raw_pointer.tp`](../tests/compile-fail/types/reference_element_from_raw_pointer.tp)）。
>
> 现在可以写 `let refs: Vec<&i32> = vec.new(); refs.push(&a);`，`get` / 显式
> `push<&i32>` / `Vec<&mut i32>` 原地写回都通。用例：
> [`run-pass/types/vec_reference_element.tp`](../tests/run-pass/types/vec_reference_element.tp)。
>
> **注意**：`Vec<&i32>` 能构造之后，「借用存在堆上的容器里，容器比源活得久 / 源在容器
> 还存着引用时被改」这类悬垂就变成**可达代码**了 —— 它属于第 1 项（L2），没有因此
> 变好。`refs.push(&a); a = 5;` 仍然不报。

### 当初什么表现

```text
let a: i32 = 1;
let refs: Vec<&i32> = vec.new();   // 这一行没问题
refs.push(&a);                     // error: cannot infer compatible generic arguments for 'push'
```

显式写 `refs.push<&i32>(&a)` 也一样报错。

### 当初的判断（后来被证伪）

P2 为了修 `values.push2(10)`（接收者是 `Vec2<i32>`、模板首参是 `&mut Vec2<T>`），在
`generics.c` 加了 `receiver_core_type()`，**只在接收者位置**两边各剥一层引用，于是当时
以为「普通实参的类型统一仍然要求引用与非引用严格相等」。实际上 `unify_type_params`
在模板参数位置**永远**先走 `bind_type`，那一步对引用类型没有限制；问题出在实参表达式
只给出 `*T`，见上面的完成说明。

## 5. 不支持 `&&T`（✅ 已完成，2026-11-09）

> 落地情况：两处都通了，改动比预估还小 —— 类型系统本来就支持嵌套，卡住的只是词法。
>
> 1. **`&&T`**：`parse_type` 的 `&` 分支一直是递归的，所以 `& &T`（带空格）早就能编。
>    真正挡住紧凑写法的是**词法层**：`&&` 被合并成 `TOKEN_AND`（表达式里它是逻辑与），
>    类型位置收到的是一个逻辑与 token。修法是在 `parse_type` 里把 `TOKEN_AND` 拆成两层
>    引用 —— 外层固定共享，`mut` 归内层（`&&mut T` = `&(&mut T)`）。
> 2. **`&*p`**：解析和借用检查都没拦（`resolve_lvalue` 对解引用返回空左值，等价于
>    「不归本帧管」），拦的是 Codegen 两处 —— `reference_assignable_to` 不认
>    `NODE_DEREFERENCE` 目标，`generate_reference` 也没有这个分支。现在按「解引用再取
>    地址在机器码上是恒等」直接返回 `p`，并保留空指针检查（`&*null` 和 `*null` 一样是 UB）。
>
> 这两个写法绑在一起才有意义：`&&T` 让「引用的引用」能表达，`&*p` 让裸指针能回到检查器
> 视野，两者都是 1b（生命周期参数）的前置语法。用例：
> [`run-pass/types/nested_reference.tp`](../../tests/run-pass/types/nested_reference.tp)、
> [`compile-fail/types/ref_of_raw_element_mismatch.tp`](../../tests/compile-fail/types/ref_of_raw_element_mismatch.tp)。

### 当初什么表现

```text
let a: &i32 = &x;
let b: &&i32 = &a;      // error: expected type
```

`parse_type` 里 `&` 之后只接受 `mut` 或类型名，不接受第二个 `&`。

顺带一提：反方向也没有「把裸指针包回受检查借用」的语法。现在只允许 `&T → *T`（遗忘
借用），想写 `&*raw` 把 `*T` 显式升级成 `&T`（仍然不验证寿命，但至少进检查器视野）
没有语法支持。

## 6. 多引用参数不能返回借用

```text
fn pick(left: &i32, right: &i32): &i32 {
    return left;      // error: 两个引用参数，无法确定借自哪个
}
```

这是规则 4 的直接后果。要解决只有两条路：

- **显式生命周期参数**：`fn pick<'a>(left: &'a i32, right: &'a i32): &'a i32` —— 就是 1b；
- **调用点推断**：每个调用点按实参的秩决定返回借用的秩，等于给每个调用点单独特化 ——
  和「单态化 key 是类型」的现状冲突，实际上也退化成 1b。

所以这条**不建议单独做**，跟着 1 一起。

## 7. `StringBuilder` 迁移到引用接口（✅ 已完成，2026-11-07）

> 已按下面的「改法」整体迁移：`append` / `append_byte` / `clear` 收 `&mut StringBuilder`
> 且返回 `void`，`len` / `to_string` 收 `&StringBuilder`，`free` 保持按值。`std.json`、
> `std.fs`、`std.parse`、`examples/json_poc.tp`、测试和 `docs/std.md` 同步改完；
> 现在的用法是一句 `builder.append(x);`，不再有 `builder = sb.append(builder, x);`。
> 顺带验证了「`&mut StringBuilder` 参数里再取 `&mut builder.buffer`」这条路径
> （`std.string_builder` 的实现就得这么写）。全量测试 0 failed；迁移之后
> `builder.append(...)` 是一次真实的独占借用，`tests/compile-fail/borrow/builder_append_while_shared.tp`
> 守着「手上还攥着 `&StringBuilder` 时不能追加」这条。

P2 把 `Vec` / `ByteVec` 改成了 `&` / `&mut`，但 `StringBuilder` 没动：

```text
pub fn append<T>(builder: StringBuilder, value: T): StringBuilder {
    let text: String = value as String;
    bytes.extend(&mut builder.buffer, text);
    return builder;                    // 每次都要返回、每次都要写回
}
```

`std/json.tp` 里有 **32 处** `sb.append(builder, ...)` / `builder.append(builder, ...)`
的写回式调用。

### 改法

```text
pub fn append<T>(builder: &mut StringBuilder, value: T) { ... }
pub fn append_byte(builder: &mut StringBuilder, value: u8) { ... }
pub fn len(builder: &StringBuilder): uint { ... }
pub fn to_string(builder: &StringBuilder): String { ... }
pub fn free(builder: StringBuilder): i32 { ... }   // 保持按值，同 Vec
```

调用点从 `builder = sb.append(builder, x);` 变成 `builder.append(x);`，`std.json` 里
每个 `append_escaped_byte` 之类的辅助函数也要跟着改签名（它们现在靠返回值串起来）。

### 收益

- 少一次结构体拷贝（`StringBuilder` 只有一个 `ByteVec` 字段，拷贝本身便宜，但写回是
  每个字符一次）；
- 借用检查能拦住「拿着 builder 的借用再 append」（现在按值接收者只在**调用**那一刻
  要求没被借走，写回之后新结构体是另一份）。

### 风险

`StringBuilder` 是 `pub` API，`docs/std.md` 里的示例要同步改。没有外部用户，风险低。

## 建议顺序

按「收益 / 代价」排，前面几条做完再考虑后面：

| 顺序 | 项目 | 理由 |
|---|---|---|
| ~~1~~ | ~~**1c 结构体借用禁止出函数**~~ | ✅ 已完成（2026-11-07） |
| ~~2~~ | ~~**7 `StringBuilder` 迁移**~~ | ✅ 已完成（2026-11-07） |
| ~~3~~ | ~~**3 借用粒度到字段**~~ | ✅ 已完成（2026-11-07） |
| ~~4~~ | ~~**2 NLL**~~ | ✅ 已完成（2026-11-08） |
| ~~5~~ | ~~**8 / 9 / 10 引用参数别名、重新赋值、接收者逃逸**~~ | ✅ 已完成（2026-11-08） |
| ~~6~~ | ~~**4 `Vec<&T>` 类型推断**~~ | ✅ 已完成（2026-11-08） |
| ~~7~~ | ~~**12 自由函数返回借用的来源登记**~~ | ✅ 已完成（2026-11-09），复查时发现的漏报 |
| ~~8~~ | ~~**5 `&&T` 与 `&*raw`**~~ | ✅ 已完成（2026-11-09） |
| 1 | **1b 生命周期参数** | 真正的 L2；1（结构体存借用）、6（多引用参数）、11（参数间别名）的唯一出路 |

到这里 L1（单函数体内的借用检查）和它的语法口子都补完了，只剩 1b。

到这里 L1（单函数体内的借用检查）能做的都做完了。剩下的共同点是**类型里没有
「借自哪」**：1 是结构体存借用、6 是返回借用来自多个参数、11 是两个参数是否别名，
本质是同一个缺口的三张脸。动它们就要把单态化的 key 从「类型」变成「类型 + 区域」，
所以下一期应该整体做 1b，而不是再拆着补。

## 24. 不写类型标注的 `let` 绕过 move 检查

### 现在什么表现

```text
struct Conn { id: i32 }
impl Drop for Conn { fn drop(&mut self) { print("close\n"); } }

fn main(): i32 {
    let a = Conn { id: 1 };   // 没有 `: Conn`
    let b = a;
    print("%d\n", a.id);      // 能编过，也能跑
    return 0;
}
```

写法对上就会拦住：

```text
error: use of moved value 'a'
```

### 为什么

借用检查在符号表里记的是 `declaration->type` 这个**声明上的**类型
（`borrow.c` 的 `insert_symbol`），不是从表达式推出来的类型。不写标注时它是 NULL，
而 `lvalue_is_move_source` 用 `tap_type_is_copy(context->program, info->type)` 判定，
`NULL` 被当成 Copy —— 于是「搬走」这件事根本没记录，后面再读 `a` 也就没人拦。

### 改法

需要一趟 **Codegen 之前**的类型推断：给没有标注的 `let` 补出类型。难点是它不能
依赖 Codegen 的推断结果（那已经是最后一步），表达式类型要从 AST + 符号表推 ——
字面量、变量、字段访问、方法调用、泛型调用都得覆盖。可以先只做「结构体字面量 /
函数调用 / 变量」这三类最常见的形态，剩下的保持现在的宽松行为，逐步收紧。

顺带一条：这个缺口对 `owned` / `impl Drop` 的**实际风险**比看上去大 —— 用户写
`let v = vec.new();` 时不会写标注，`let w = v;` 之后再用 `v` 就是两份所有权。

## 怎么验证

临时探针（`-emit-llvm-ir` 会跑完整流水线但跳过链接，最快的全量检查）：

```bash
build/tap -emit-llvm-ir -o /dev/null probe.tp
```

改完 `borrow.c` 之后跑借用相关用例：

```bash
TEST_FILTER=borrow/ sh tests/run-tests.sh build/tap
TEST_FILTER=types/reference sh tests/run-tests.sh build/tap
TEST_FILTER=types/borrow sh tests/run-tests.sh build/tap
TEST_FILTER=traits/self sh tests/run-tests.sh build/tap
```

`TAP_NO_BORROW=1` 跳过整个借用检查，用来确认某段代码到底是被借用检查还是别的阶段
拦下的。`TAP_BORROW_LEXICAL=1` 关掉 NLL、退回词法语义，用来判断「这条报错是不是
NLL 没收窄造成的」。
