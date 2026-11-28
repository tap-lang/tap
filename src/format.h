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

#endif // TAP_FORMAT_H
