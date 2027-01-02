#ifndef STRING_METHODS_H
#define STRING_METHODS_H

#include "ast.h"

// String 的内建方法。
//
// 这些方法不经过用户定义函数，由 Parser 把 `x.trim()` 降级成内部调用名，再由 Codegen
// 直接生成对 Runtime 的调用。公开名字、内部名字、参数个数和返回类型统一放在
// string_methods.c 的一张表里 —— Parser 和 Codegen 都从这里取，避免两边各写一份
// strcmp 链之后慢慢漂移（以前加一个方法要改 5 处，漏一处就是「方法找不到」）。
typedef enum {
    STRING_METHOD_NONE = 0,
    STRING_METHOD_LEN,
    STRING_METHOD_CHAR_COUNT,
    STRING_METHOD_BYTE_AT,
    STRING_METHOD_SLICE,
    STRING_METHOD_CONTAINS,
    STRING_METHOD_STARTS_WITH,
    STRING_METHOD_ENDS_WITH,
    STRING_METHOD_REPLACE,
    STRING_METHOD_IS_VALID_UTF8,
    STRING_METHOD_CHAR_AT,
    STRING_METHOD_CHAR_SLICE,
    STRING_METHOD_TRIM,
    STRING_METHOD_TRIM_START,
    STRING_METHOD_TRIM_END,
    STRING_METHOD_FIND,
    STRING_METHOD_FIND_FROM,
    STRING_METHOD_RFIND,
    STRING_METHOD_REPEAT,
    STRING_METHOD_REVERSE,
    STRING_METHOD_TO_UPPER_ASCII,
    STRING_METHOD_TO_LOWER_ASCII,
    STRING_METHOD_AS_BYTES,
} StringMethodKind;

typedef struct {
    const char *name;     // 公开方法名，例如 "trim"
    const char *internal; // Parser 降级后的内部调用名，例如 "__tap_builtin_string_trim"
    StringMethodKind kind;
    unsigned argument_count;    // 用户实参个数，不含接收者
    enum LiteralType return_type; // 纯标量返回类型；String 方法也是 LITERAL_STRING
} StringMethodSpec;

// 按公开方法名查找；不是内建字符串方法时返回 NULL。
const StringMethodSpec *string_method_find(const char *name);
// 按内部调用名查找；不是内建字符串方法时返回 NULL。
const StringMethodSpec *string_method_find_internal(const char *name);
// 诊断用的方法名；NONE 返回空串。
const char *string_method_name(StringMethodKind kind);
// 用户实参个数；NONE 返回 0。
unsigned string_method_argument_count(StringMethodKind kind);
// 返回类型；NONE 返回 LITERAL_VOID。切片返回类型（as_bytes）在表里用元素类型
// LITERAL_U8 占位，完整类型是 `&[u8]`，见 string_method_returns_slice。
enum LiteralType string_method_return_type(StringMethodKind kind);
// 返回类型是不是切片 `&[u8]`（目前只有 as_bytes）。
int string_method_returns_slice(StringMethodKind kind);

#endif
