#include "string_methods.h"

#include <string.h>

// 唯一的字符串内建方法清单。
//
// 新增一个方法时只改这里：Parser 的降级、Codegen 的参数个数检查、返回类型推断和
// 「忘了写括号」的提示都从这张表取。Runtime 里对应的 `__tap_string_*` 实现仍然要自己写。
//
// 命名约定：`byte_*` / `len` / `slice` 按**字节**工作，`char_*` 按**码点**工作，
// `*_ascii` 明确只处理 ASCII，避免让人以为做了完整的 Unicode 处理。
static const StringMethodSpec string_methods[] = {
    {"len",               "__tap_builtin_string_len",             STRING_METHOD_LEN,               0, LITERAL_UINT},
    {"char_count",        "__tap_builtin_string_char_count",      STRING_METHOD_CHAR_COUNT,        0, LITERAL_UINT},
    {"byte_at",           "__tap_builtin_string_byte_at",         STRING_METHOD_BYTE_AT,           1, LITERAL_U8},
    {"slice",             "__tap_builtin_string_slice",           STRING_METHOD_SLICE,             2, LITERAL_STRING},
    {"contains",          "__tap_builtin_string_contains",        STRING_METHOD_CONTAINS,          1, LITERAL_BOOL},
    {"starts_with",       "__tap_builtin_string_starts_with",     STRING_METHOD_STARTS_WITH,       1, LITERAL_BOOL},
    {"ends_with",         "__tap_builtin_string_ends_with",       STRING_METHOD_ENDS_WITH,         1, LITERAL_BOOL},
    {"replace",           "__tap_builtin_string_replace",         STRING_METHOD_REPLACE,           2, LITERAL_STRING},
    {"is_valid_utf8",     "__tap_builtin_string_is_valid_utf8",   STRING_METHOD_IS_VALID_UTF8,     0, LITERAL_BOOL},
    {"char_at",           "__tap_builtin_string_char_at",         STRING_METHOD_CHAR_AT,           1, LITERAL_CHAR},
    {"char_slice",        "__tap_builtin_string_char_slice",      STRING_METHOD_CHAR_SLICE,        2, LITERAL_STRING},
    {"trim",              "__tap_builtin_string_trim",            STRING_METHOD_TRIM,              0, LITERAL_STRING},
    {"trim_start",        "__tap_builtin_string_trim_start",      STRING_METHOD_TRIM_START,        0, LITERAL_STRING},
    {"trim_end",          "__tap_builtin_string_trim_end",        STRING_METHOD_TRIM_END,          0, LITERAL_STRING},
    {"find",              "__tap_builtin_string_find",            STRING_METHOD_FIND,              1, LITERAL_I64},
    {"find_from",         "__tap_builtin_string_find_from",       STRING_METHOD_FIND_FROM,         2, LITERAL_I64},
    {"rfind",             "__tap_builtin_string_rfind",           STRING_METHOD_RFIND,             1, LITERAL_I64},
    {"repeat",            "__tap_builtin_string_repeat",          STRING_METHOD_REPEAT,            1, LITERAL_STRING},
    {"reverse",           "__tap_builtin_string_reverse",         STRING_METHOD_REVERSE,           0, LITERAL_STRING},
    {"to_upper_ascii",    "__tap_builtin_string_to_upper_ascii",  STRING_METHOD_TO_UPPER_ASCII,    0, LITERAL_STRING},
    {"to_lower_ascii",    "__tap_builtin_string_to_lower_ascii",  STRING_METHOD_TO_LOWER_ASCII,    0, LITERAL_STRING},
    // 返回 `&[u8]`（胖指针 `{ptr, i64}`）；return_type 填元素类型占位，完整类型由
    // string_method_returns_slice 标明。
    {"as_bytes",          "__tap_builtin_string_as_bytes",        STRING_METHOD_AS_BYTES,          0, LITERAL_U8},
};

static const size_t string_method_count =
    sizeof(string_methods) / sizeof(string_methods[0]);

const StringMethodSpec *string_method_find(const char *name) {
    if (!name) return NULL;
    for (size_t index = 0; index < string_method_count; index++) {
        if (strcmp(string_methods[index].name, name) == 0) return &string_methods[index];
    }
    return NULL;
}

const StringMethodSpec *string_method_find_internal(const char *name) {
    if (!name) return NULL;
    for (size_t index = 0; index < string_method_count; index++) {
        if (strcmp(string_methods[index].internal, name) == 0) return &string_methods[index];
    }
    return NULL;
}

const char *string_method_name(StringMethodKind kind) {
    for (size_t index = 0; index < string_method_count; index++) {
        if (string_methods[index].kind == kind) return string_methods[index].name;
    }
    return "";
}

unsigned string_method_argument_count(StringMethodKind kind) {
    for (size_t index = 0; index < string_method_count; index++) {
        if (string_methods[index].kind == kind) return string_methods[index].argument_count;
    }
    return 0;
}

enum LiteralType string_method_return_type(StringMethodKind kind) {
    for (size_t index = 0; index < string_method_count; index++) {
        if (string_methods[index].kind == kind) return string_methods[index].return_type;
    }
    return LITERAL_VOID;
}

int string_method_returns_slice(StringMethodKind kind) {
    return kind == STRING_METHOD_AS_BYTES;
}
