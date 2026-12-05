#include "format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// printf 的 flag 字符。`'` 是 glibc 的千分位分组，写了就接受，不参与类型检查。
static int is_format_flag(char value) {
    return value == '-' || value == '+' || value == ' ' ||
           value == '#' || value == '0' || value == '\'';
}

static int is_digit(char value) {
    return value >= '0' && value <= '9';
}

// 记录一个消费实参的位置；容量不够时报错，避免静默截断后少检查几个参数。
//
// begin 到 end 是写进诊断的转换文本（如 "lld"、".3f"、"*"），end 含端点。
static int push_slot(FormatSlot *slots, int capacity, int *count,
                     const char *data, size_t begin, size_t end,
                     FormatExpectation expectation,
                     char *error, size_t error_size) {
    if (*count >= capacity) {
        snprintf(error, error_size,
                 "format string has more than %d conversions", capacity);
        return -1;
    }

    FormatSlot *slot = &slots[*count];
    slot->expectation = expectation;
    slot->offset = begin;

    size_t length = end - begin + 1;
    if (length >= sizeof(slot->specifier)) length = sizeof(slot->specifier) - 1;
    for (size_t i = 0; i < length; i++) slot->specifier[i] = data[begin + i];
    slot->specifier[length] = '\0';

    *count += 1;
    return 0;
}

// 把转换字符渲染成诊断里能看清的样子：可打印字符原样，控制字符写成 \xNN。
// 否则格式串里的 `%\n` 会让错误信息自己断成两行。
static void describe_conversion(char value, char *buffer, size_t size) {
    if (value >= 0x20 && value < 0x7f) {
        snprintf(buffer, size, "%%%c", value);
    } else {
        snprintf(buffer, size, "%%\\x%02x", (unsigned)(unsigned char)value);
    }
}

int format_collect_slots(const char *data, size_t length,
                         FormatSlot *slots, int capacity,
                         char *error, size_t error_size) {
    if (!data || !slots || capacity <= 0) return 0;
    if (!error) error_size = 0;

    int count = 0;
    size_t index = 0;
    while (index < length) {
        if (data[index] != '%') {
            index += 1;
            continue;
        }

        size_t start = index;
        index += 1;
        if (index >= length) {
            snprintf(error, error_size,
                     "format string ends with a lone '%s'; write '%s' for a literal percent",
                     "%", "%%");
            return -1;
        }
        // `%%` 不消费实参。
        if (data[index] == '%') {
            index += 1;
            continue;
        }

        // flags
        while (index < length && is_format_flag(data[index])) index += 1;

        // width：数字或 `*`（`*` 从实参里取，要整数）
        if (index < length && data[index] == '*') {
            if (push_slot(slots, capacity, &count, data, index, index,
                          FORMAT_EXPECT_INT, error, error_size) < 0) return -1;
            index += 1;
        } else {
            while (index < length && is_digit(data[index])) index += 1;
        }

        // precision：`.数字` 或 `.*`
        if (index < length && data[index] == '.') {
            index += 1;
            if (index < length && data[index] == '*') {
                if (push_slot(slots, capacity, &count, data, index, index,
                              FORMAT_EXPECT_INT, error, error_size) < 0) return -1;
                index += 1;
            } else {
                while (index < length && is_digit(data[index])) index += 1;
            }
        }

        if (index >= length) {
            snprintf(error, error_size,
                     "format string ends after '%%' at offset %llu",
                     (unsigned long long)start);
            return -1;
        }

        // 转换部分从这里开始（长度修饰符 + 转换字符），诊断里原样展示。
        size_t conversion_start = index;

        // 长度修饰符：hh h ll l j z t L q
        if (data[index] == 'h' || data[index] == 'l' ||
            data[index] == 'j' || data[index] == 'z' ||
            data[index] == 't' || data[index] == 'L' || data[index] == 'q') {
            char modifier = data[index];
            index += 1;
            if ((modifier == 'h' || modifier == 'l') &&
                index < length && data[index] == modifier) {
                index += 1;
            }
        }

        if (index >= length) {
            snprintf(error, error_size,
                     "format string ends after '%%' at offset %llu",
                     (unsigned long long)start);
            return -1;
        }

        char conversion = data[index];

        // `%n` 要一个可写的 int*，tap 这边给不出，而且它会写内存；直接拒绝。
        if (conversion == 'n') {
            snprintf(error, error_size, "format conversion '%%n' is not supported");
            return -1;
        }
        // glibc 的 `%m` 输出 strerror(errno)，不消费实参。
        if (conversion == 'm') {
            index += 1;
            continue;
        }

        FormatExpectation expectation;
        switch (conversion) {
            case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': case 'c':
                expectation = FORMAT_EXPECT_INT;
                break;
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            case 'a': case 'A':
                expectation = FORMAT_EXPECT_FLOAT;
                break;
            case 's':
                expectation = FORMAT_EXPECT_STRING;
                break;
            case 'p':
                expectation = FORMAT_EXPECT_POINTER;
                break;
            default: {
                char described[8];
                describe_conversion(conversion, described, sizeof(described));
                snprintf(error, error_size,
                         "unsupported conversion '%s' in format string", described);
                return -1;
            }
        }

        if (push_slot(slots, capacity, &count, data, conversion_start, index,
                      expectation, error, error_size) < 0) return -1;
        index += 1;
    }
    return count;
}

// 从 `%` 之后开始，跳过 flags / 宽度 / 精度 / 长度修饰符，判断这整段是不是一个
// C 风格转换。
//
// 之所以要扫完整段而不是只看下一个字符：`%05.2f` 的下一个字符是 '0'，只看一位会把
// 它误判成「普通百分号」静默转义，用户看到的是原样输出的 `%05.2f`，很难自己发现
// print 根本不支持这种写法。
static int looks_like_c_conversion(const char *data, size_t length, size_t index) {
    // 空格是 printf 的 flag（`% d` 表示正数前加空格），但它同时也是最常见的字面量场景：
    // `"100% done"`。两害相权取字面量 —— `% d` 这种写法极少见，而误报会让人莫名其妙。
    if (index < length && data[index] == ' ') return 0;

    size_t i = index;
    while (i < length && is_format_flag(data[i])) i += 1;

    if (i < length && data[i] == '*') {
        i += 1;
    } else {
        while (i < length && is_digit(data[i])) i += 1;
    }

    if (i < length && data[i] == '.') {
        i += 1;
        if (i < length && data[i] == '*') {
            i += 1;
        } else {
            while (i < length && is_digit(data[i])) i += 1;
        }
    }

    if (i < length && (data[i] == 'h' || data[i] == 'l' || data[i] == 'j' ||
                       data[i] == 'z' || data[i] == 't' || data[i] == 'L' ||
                       data[i] == 'q')) {
        char modifier = data[i];
        i += 1;
        if ((modifier == 'h' || modifier == 'l') && i < length && data[i] == modifier) {
            i += 1;
        }
    }

    if (i >= length) return 0;
    switch (data[i]) {
        case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': case 'c':
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
        case 'a': case 'A': case 's': case 'p': case 'n':
            return 1;
        default:
            return 0;
    }
}

// tap 的标识符：首字符是字母或下划线，后续是字母、数字、下划线。
static int is_identifier_start(char value) {
    return (value >= 'a' && value <= 'z') ||
           (value >= 'A' && value <= 'Z') || value == '_';
}

static int is_identifier_char(char value) {
    return is_identifier_start(value) || (value >= '0' && value <= '9');
}

int format_rewrite_print_format(const char *function_name,
                                const char *counterpart,
                                const char *data, size_t length,
                                char **out_data, size_t *out_length,
                                FormatBraceSlot *slots, int capacity,
                                char *error, size_t error_size) {
    if (out_data) *out_data = NULL;
    if (out_length) *out_length = 0;
    if (!data) return 0;
    if (!error) error_size = 0;
    if (!slots) capacity = 0;
    // 两个名字只进诊断文本；调用方一定传，这里兜一层空指针免得 snprintf 崩。
    if (!function_name) function_name = "print";
    if (!counterpart) counterpart = "printf";

    // 纯文本（没有花括号、也没有百分号）不需要重写，直接交给 vfprintf 原样输出。
    // 只要出现 `{` / `}` / `%` 就进入重写：`{}` 转成 `%s`，`%` 一律转义，C 转换符报错。
    int needs_rewrite = 0;
    for (size_t i = 0; i < length; i++) {
        if (data[i] == '{' || data[i] == '}' || data[i] == '%') {
            needs_rewrite = 1;
            break;
        }
    }
    if (!needs_rewrite) return 0;

    // 最坏情况每个字节都要写成两个字节（`%` -> `%%`），再多留一个结尾 NUL。
    char *out = (char *)malloc(length * 2 + 1);
    if (!out) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    size_t used = 0;
    int slot_count = 0;
    size_t index = 0;
    while (index < length) {
        char current = data[index];

        if (current == '{') {
            if (index + 1 < length && data[index + 1] == '{') {
                out[used++] = '{';
                index += 2;
                continue;
            }
            if (slot_count >= capacity) {
                snprintf(error, error_size,
                         "%s template has more than %d placeholders",
                         function_name, capacity);
                free(out);
                return -1;
            }
            // `{}`：按位置消费一个实参。
            if (index + 1 < length && data[index + 1] == '}') {
                slots[slot_count].is_named = 0;
                slots[slot_count].name[0] = '\0';
                slot_count += 1;
                out[used++] = '%';
                out[used++] = 's';
                index += 2;
                continue;
            }
            // `{name}`：编译期从作用域取同名变量。
            if (index + 1 >= length || !is_identifier_start(data[index + 1])) {
                snprintf(error, error_size,
                         "%s only supports `{}` or `{name}` placeholders; "
                         "write `{{` for a literal brace", function_name);
                free(out);
                return -1;
            }
            size_t name_start = index + 1;
            size_t cursor = name_start;
            while (cursor < length && is_identifier_char(data[cursor])) cursor += 1;
            if (cursor >= length || data[cursor] != '}') {
                snprintf(error, error_size,
                         "unterminated `{...}` in %s template; "
                         "only `{}` and `{name}` are supported", function_name);
                free(out);
                return -1;
            }
            size_t name_length = cursor - name_start;
            if (name_length >= sizeof(slots[0].name)) {
                snprintf(error, error_size,
                         "placeholder name in %s template is too long",
                         function_name);
                free(out);
                return -1;
            }
            slots[slot_count].is_named = 1;
            memcpy(slots[slot_count].name, data + name_start, name_length);
            slots[slot_count].name[name_length] = '\0';
            slot_count += 1;
            out[used++] = '%';
            out[used++] = 's';
            index = cursor + 1;
            continue;
        }

        if (current == '}') {
            if (index + 1 < length && data[index + 1] == '}') {
                out[used++] = '}';
                index += 2;
                continue;
            }
            snprintf(error, error_size,
                     "unmatched '}' in print format string; "
                     "write `}}` for a literal brace");
            free(out);
            return -1;
        }

        if (current == '%') {
            if (index + 1 < length && data[index + 1] == '%') {
                out[used++] = '%';
                out[used++] = '%';
                index += 2;
                continue;
            }
            if (looks_like_c_conversion(data, length, index + 1)) {
                // 找到真正那个转换字符，诊断里把它拼成 `%d` / `%05.2f` 的样子。
                size_t step = index + 1;
                while (step < length && !strchr("diouxXcfFeEgGaAspn", data[step])) {
                    step += 1;
                }
                char described[8];
                describe_conversion(step < length ? data[step] : '?',
                                    described, sizeof(described));
                snprintf(error, error_size,
                         "%s uses `{}` placeholders; "
                         "C-style '%s' belongs to %s",
                         function_name, described, counterpart);
                free(out);
                return -1;
            }
            // 后面不是转换符（`100%` 结尾、`50% off` 这类）：当普通字符输出。
            out[used++] = '%';
            out[used++] = '%';
            index += 1;
            continue;
        }

        out[used++] = current;
        index += 1;
    }

    out[used] = '\0';
    if (out_data) {
        *out_data = out;
    } else {
        free(out);
    }
    if (out_length) *out_length = used;
    return slot_count;
}
