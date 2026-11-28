#include "format.h"

#include <stdio.h>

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
