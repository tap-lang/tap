
## 9. 后续变更：`print` 支持 `{}` 占位符

用户随后要求支持 `print("points: {}\nboxed: {}\n", points, boxed)`，并明确 C 风格格式串
只留给 `printf`。实现在同一处（单态化阶段）扩展改写：

- `src/format.c` / `format.h` 新增 `format_rewrite_print_format`：扫描字面量格式串，
  `{}` → `%s`，`{{` / `}}` → 字面量花括号；输出串里的 `%` 全部转义成 `%%`，所以
  `"100% done"` 不用改写；遇到 `%d` / `%05.2f` 这类 C 转换符直接报错并提示改用 `printf`。
- `src/generics.c` 把 `rewrite_print_display` 拆成多条路径：首参是含花括号的字面量时走
  `rewrite_print_braces`，其余保持原来的「单参数自动 `%s`」行为。
- 参数包装 `wrap_print_argument`：`String` / `c_string` 原样，标量走 `as String`，
  具名类型走 `to_string()`，指针 / 数组 / 未实现 `Display` 的类型报错。

**最终形态**：`print` 只认 `{}`，C 风格转换符报错并指向 `printf`；运行时拼出来的格式串
也报错（编译器看不到其中的 `{}`）。过渡期曾保留 C 风格回退 —— 测试里有 767 处
`print("%d…")`，且 `%05.2f`、`%.15f` 这类精度 / 宽度写法 `{}` 表达不了。在把 std /
examples / tests 全部迁到 `printf` 之后，回退路径已关闭。

新增测试：`tests/run-pass/functions/print_braces.tp`、
`tests/compile-fail/functions/print_braces_{count,mixed,no_display}.tp`。
全量 native：**420 tests, 418 passed, 2 skipped, 0 failed**。

## 10. 后续变更：`std.io.format` 收 `{}` 模板

补齐 `{}` 归 `print` / `%` 归 `printf` 这条分工的另一半：格式化到字符串时，`format` 收
`{}`、`sprintf` 收 `%`，四者形成一张对称表。

| | 写出去 | 收进 String |
| --- | --- | --- |
| `{}` 模板 | `print`（Prelude） | `io.format` |
| C 风格 `%` | `io.printf` | `io.sprintf` |

- `std/io.tp` 新增 `extern fn __tap_format(template: c_string, ...): String` 与
  `pub fn format(template: String, ...): String`。
- `runtime` 新增 `__tap_format`；和 `__tap_sprintf` 共用内部 `tap_format_into(out, format, va_list)`，
  入口仍分开（语义不同，将来只改一条路不会牵动另一条）。
- `src/format.h/.c`：`format_rewrite_print_format` 增加 `function_name` / `counterpart` 两个
  参数，诊断文本按调用方显示（`print template ... belongs to printf` / `format ... belongs to sprintf`）。
- `src/generics.c`：新增 `brace_template_function`，按「函数名最后一段 + 源文件 basename」
  识别 Prelude 的 `print` 与 `std.io` 的 `format`，用户自定义同名函数不受影响；
  `rewrite_print_braces` / `rewrite_print_display` 参数化。`format` 没有单参自动转的便利 ——
  返回值本来就是 String，强制要求字面量模板。
- 两种调用形态都覆盖：`import std.io.format;` 后的裸名 `format(...)`，以及 `import std.io;`
  后的 `io.format(...)`（模块限定调用在 names 阶段不会被拆成 receiver，`call->name` 变成
  `__tap_module_N.format`，靠最后一段识别）。

### 顺带修掉的两个旧 bug

实现 `format` 时把两个一直存在、但被「`print(p)` 的单参路径 + Codegen 兜底」掩盖的问题挖了出来：

1. **嵌套调用会被改写两遍**。`print("{}\n", format("{}", 1))` 里，内层 `format` 会走两次：
   一次是外层 `wrap_print_argument` 推实参类型时，一次是 `process_call` 主体遍历实参时。
   第二遍看到的模板已经是 `%s`，被误判成「用户写了 C 风格转换符」直接报错。
   修法：`FunctionCallNode` 增加 `int template_rewritten`，`rewrite_print_display` 入口幂等跳过。
   （`calloc` 初始化，`free_ast` 不需要处理这个字段。）

2. **`find_non_generic_method` 匹配不上 `&self` 方法**。它拿 `function->param_types`
   （`&Point`）直接和 `receiver_type`（`Point`）比，恒不相等。`print(p)` 因为改写失败后
   「留给 Codegen」，而 Codegen 的查找口径更宽松，问题被掩盖；`print("{}", p)` 必须在单态化
   阶段确定实参类型，于是误报 `type 'Point' cannot be printed with `{}``。
   修法：两边都过 `receiver_core_type` 剥一层引用再比，与 `specialize_method_call` 的口径一致。

新增测试：`tests/run-pass/stdlib/io_format.tp`、
`tests/compile-fail/functions/format_{c_style,dynamic_template,template_count,no_display}.tp`；
`print_braces.tp` 补「具名类型直接进 `{}`」（原来只有 `Vec<Point>` / `Box<Point>` 走泛型模板，
正好绕过了第 2 个 bug），`io_format.tp` 补嵌套调用。
全量 native：**429 tests, 427 passed, 2 skipped, 0 failed**。
