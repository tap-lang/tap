#ifndef TAP_FORMAT_H
#define TAP_FORMAT_H

#include <stddef.h>

// printf 风格格式串的静态解析。
//
// 运行时 `__tap_printf` 直接转发给 `vfprintf`，格式串和实参对不上就是未定义行为：
// 实测 `print("%s", 42)` 段错误、`print("%d", "abc")` 把指针低 32 位当整数打出来、
// `print("%d %d", 1)` 读越界实参。这里把格式串拆成「每个占位符要什么类型的实参」，
// 让编译器在生成调用前比对一遍。

// 一个占位符期望的实参种类。
typedef enum {
    FORMAT_EXPECT_INT,     // d i o u x X c
    FORMAT_EXPECT_FLOAT,   // f F e E g G a A
    FORMAT_EXPECT_STRING,  // s
    FORMAT_EXPECT_POINTER  // p
} FormatExpectation;

// 格式串里一个消费变参的位置。宽度和精度的 `*` 也算一个（要整数实参）。
typedef struct {
    FormatExpectation expectation;
    // 占位符原文（不含前导 `%`，最长 `llu` 这种 7 字节），诊断里直接拼给用户看。
    char specifier[8];
    // 在格式串中的字节偏移，定位用。
    size_t offset;
} FormatSlot;

// 解析格式串，把每个消费变参的位置按出现顺序写进 slots，返回占位符个数。
//
// 返回 -1 表示格式串本身有问题（结尾孤零零的 `%`、未知转换字符、`%n` 等），
// error 里放可直接展示的诊断文本。空格式串返回 0。
int format_collect_slots(const char *data, size_t length,
                         FormatSlot *slots, int capacity,
                         char *error, size_t error_size);

// 一个花括号占位符。`{}` 按位置消费实参，`{name}` 从当前作用域取同名变量。
typedef struct {
    int is_named;   // 0 = `{}`，1 = `{name}`
    char name[64];  // 具名槽的标识符；位置槽为空串
} FormatBraceSlot;

// 把 `{}` 风格模板重写成 vfprintf 能消费的形态。
//
// Prelude 的 print 和 std.io 的 format 都用 `{}` / `{name}` 占位；C 风格的 `%d` / `%s`
// 归 printf / sprintf。这个函数负责在编译期完成转换，让这两个函数底层仍然可以是纯转发的
// 变参函数。
//
// function_name / counterpart 只用于诊断文本：前者是 `print` / `format`，后者是它对应的
// C 风格函数（`printf` / `sprintf`），写错转换符时用来指路。
//
//   `{}`       -> `%s`，按位置消费一个实参
//   `{name}`   -> `%s`，编译期从作用域取同名变量（Rust 的隐式捕获）
//   `{{`       -> `{`，`}}` -> `}`，都是字面量，不占实参
//   `%%`       -> `%%`，单独的 `%`（后面不是转换符）也转义成 `%%`，当普通字符输出
//   `%d` 这类 C 风格转换符 -> 报错并提示改用 printf / sprintf
//
// slots 按出现顺序写入每个占位符的信息，容量不够直接报错（不做静默截断 —— 少解析出来的
// 槽位会让实参和 `%s` 对不上，是运行时崩溃级别的错误）。
//
// 返回值：
//   -1        模板不合法，error 里是可展示的诊断
//   >= 0      进入重写语义；*out_data 是**新分配**的重写结果（调用方 free），返回值是槽位数。
//             `{{}}` 这种只有转义、没有槽位的串返回 0，但 *out_data 非空 —— 判断「是否重写」
//             要看 *out_data。
//   0 且 *out_data 为 NULL  纯文本（既没有 `{}` 也没有 `%`），不需要重写。
int format_rewrite_print_format(const char *function_name,
                                const char *counterpart,
                                const char *data, size_t length,
                                char **out_data, size_t *out_length,
                                FormatBraceSlot *slots, int capacity,
                                char *error, size_t error_size);

#endif // TAP_FORMAT_H
