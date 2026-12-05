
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
