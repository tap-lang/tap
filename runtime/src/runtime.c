#include "runtime_internal.h"

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <conio.h>
// _mkdir 声明在 direct.h 里。MSVC 的 io.h 会顺带带进来，MinGW 不保证，显式包含。
#include <direct.h>
#include <io.h>
// winsock2.h 必须先于 windows.h：windows.h 会拉进老的 winsock.h，两者一起用会冲突。
#include <winsock2.h>
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

#ifdef _WIN32
extern char **_environ;
#define TAP_ENVIRON _environ
#else
extern char **environ;
#define TAP_ENVIRON environ
#endif

#ifndef _WIN32
// POSIX terminals stay in raw mode between polls and are restored at process exit.
static struct termios original_terminal;
static int terminal_is_raw = 0;

static void restore_terminal(void) {
    if (terminal_is_raw) {
        tcsetattr(STDIN_FILENO, TCSANOW, &original_terminal);
        terminal_is_raw = 0;
    }
}

static void restore_terminal_on_signal(int signal_number) {
    // Restore terminal state before forwarding termination to the default handler.
    restore_terminal();
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}

static int configure_terminal(void) {
    if (terminal_is_raw) return 0;
    if (!isatty(STDIN_FILENO) ||
        tcgetattr(STDIN_FILENO, &original_terminal) != 0) {
        return -1;
    }

    // Disable canonical input and echo so keys remain available between game frames.
    struct termios raw = original_terminal;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return -1;
    terminal_is_raw = 1;
    if (atexit(restore_terminal) != 0) {
        restore_terminal();
        return -1;
    }
    // Interactive termination must not leave the user's terminal in raw mode.
    if (signal(SIGINT, restore_terminal_on_signal) == SIG_ERR ||
        signal(SIGTERM, restore_terminal_on_signal) == SIG_ERR) {
        restore_terminal();
        return -1;
    }
    return 0;
}

static int read_terminal_byte_with_timeout(int timeout_ms) {
    fd_set input;
    FD_ZERO(&input);
    FD_SET(STDIN_FILENO, &input);
    struct timeval timeout = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (long)(timeout_ms % 1000) * 1000L
    };
    if (select(STDIN_FILENO + 1, &input, NULL, NULL, &timeout) <= 0) return -1;

    unsigned char key = 0;
    return read(STDIN_FILENO, &key, 1) == 1 ? (int)key : -1;
}

static int read_terminal_byte(void) {
    return read_terminal_byte_with_timeout(0);
}

static int read_escape_sequence_key(void) {
    int marker = read_terminal_byte_with_timeout(10);
    if (marker != '[' && marker != 'O') return 27;

    int key = read_terminal_byte_with_timeout(10);
    if (key == 'A' || key == 'B' || key == 'C' || key == 'D') return key;
    return 27;
}
#endif

static int32_t saved_argc = 0;
static char **saved_argv = NULL;

// ---- 字符串引用计数 ----
//
// 每个 Runtime 分配的字符串在字节内容前面带一个头，用来做引用计数。字符串字面量由
// Codegen 生成**同样布局的只读头**（refcount = STATIC），所以任意 String 的 data 往前
// 16 字节都是合法可读的。这是整套释放方案成立的前提：release 不需要知道某个值是自己
// 拥有的还是借来的，只看头。
//
// 约定：String 是值类型，赋值/传参是逐字节拷贝。每次拷贝由 Codegen 显式调用 retain，
// 每个存储位置销毁时调用 release，引用计数归零才真正 free。
#define TAP_STRING_MAGIC UINT32_C(0x74735452) /* "tStR" */
// 静态字符串（字面量、空串、true/false）永不释放。用全 1 而不是 0：0 留给「已释放」。
#define TAP_STRING_STATIC_REFCOUNT UINT32_C(0xFFFFFFFF)

typedef struct {
    uint32_t magic;
    uint32_t refcount;
    uint64_t capacity; // 预留：将来给 append / 缓冲区复用用
    char value[];
} TapStringHeader;

static TapStringHeader *string_header(const char *data) {
    return (TapStringHeader *)(data - offsetof(TapStringHeader, value));
}

// 存活缓冲区计数。只给诊断和测试用：泄漏在 RSS 曲线上要跑几十万次才显形，
// 有了计数器就能在单元测试里当场断言「作用域结束后回到基线」。
static size_t live_owned_strings = 0;

static String empty_string(void);

// 构造一个 String 视图。data 必须已经带合法头部（owned 或静态）。
static String string_view(const char *data, size_t length) {
    if (!data) return empty_string();
    String result = {data, (uint64_t)length};
    return result;
}

// 空串、true、false 都走静态头：它们会被 release，必须让 release 读到 STATIC 而直接返回。
static const struct {
    uint32_t magic;
    uint32_t refcount;
    uint64_t capacity;
    char value[1];
} static_empty_string = {
    TAP_STRING_MAGIC, TAP_STRING_STATIC_REFCOUNT, 0, {0}
};

static const struct {
    uint32_t magic;
    uint32_t refcount;
    uint64_t capacity;
    char value[5];
} static_true_string = {
    TAP_STRING_MAGIC, TAP_STRING_STATIC_REFCOUNT, 0, "true"
};

static const struct {
    uint32_t magic;
    uint32_t refcount;
    uint64_t capacity;
    char value[6];
} static_false_string = {
    TAP_STRING_MAGIC, TAP_STRING_STATIC_REFCOUNT, 0, "false"
};

static String empty_string(void) {
    return string_view(static_empty_string.value, 0);
}

// 把 C 的零结尾字符串转成**自己拥有**的 String。这里只有 C 边界允许调用 strlen；
// 进入 String 世界后所有操作都必须使用随值携带的 length，才能正确处理内嵌 NUL。
//
// 早先这里是零拷贝视图（借用 argv / environ / getenv 的缓冲区）。改成拷贝是引用计数
// 的前提：借来的指针前面没有头，release 会越界读。开销只落在 C 边界这一层。
static String string_from_c(const char *data) {
    if (!data) return empty_string();
    return tap_allocate_string_copy(data, strlen(data));
}

void __tap_string_from_c(String *out, const char *value) {
    *out = string_from_c(value);
}

// 系统 API 仍然接收 C 字符串。tap 字符串保留尾部 NUL，但内嵌 NUL 必须拒绝，
// 否则系统调用看到的内容会和 tap 的 length 不一致。
static const char *require_c_string(String value, const char *purpose) {
    if (!value.data || value.length > SIZE_MAX ||
        memchr(value.data, 0, (size_t)value.length) != NULL) {
        fprintf(stderr, "%s cannot contain NUL bytes\n", purpose);
        return NULL;
    }
    return value.data;
}

#ifdef _WIN32
// 文件系统这一层在 Windows 上全部走 W 版 API。A 版按系统代码页解释参数
// （简体中文 Windows 是 GBK），而 tap 的 String 是 UTF-8 —— 用 A 版会把
// 中文路径传成乱码，`tapm` 在中文目录下读不到自己的包。转码只在这里做一次。
wchar_t *tap_wide_from_utf8(const char *data, size_t length) {
    if (!data || length == 0) {
        wchar_t *empty = malloc(sizeof(wchar_t));
        if (!empty) {
            fprintf(stderr, "failed to allocate wide string\n");
            exit(1);
        }
        empty[0] = L'\0';
        return empty;
    }
    // 内嵌 NUL 会让宽字符串在中间截断，路径和实际文件就对不上了，直接拒绝。
    if (memchr(data, 0, length) != NULL) {
        fprintf(stderr, "path cannot contain NUL bytes\n");
        return NULL;
    }
    if (length > (size_t)INT_MAX) {
        fprintf(stderr, "path is too long\n");
        return NULL;
    }
    int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, data, (int)length, NULL, 0);
    if (needed <= 0) {
        fprintf(stderr, "path is not valid UTF-8\n");
        return NULL;
    }
    wchar_t *wide = malloc(sizeof(wchar_t) * ((size_t)needed + 1));
    if (!wide) {
        fprintf(stderr, "failed to allocate wide string\n");
        exit(1);
    }
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, data, (int)length, wide, needed) != needed) {
        free(wide);
        fprintf(stderr, "failed to convert path to UTF-16\n");
        return NULL;
    }
    wide[needed] = L'\0';
    return wide;
}

// UTF-16 → UTF-8，结果由 Runtime 持有。目录条目名走这条路。
String tap_string_from_wide(const wchar_t *data, size_t length) {
    if (!data || length == 0) return empty_string();
    if (length > (size_t)INT_MAX) return empty_string();
    int needed = WideCharToMultiByte(
        CP_UTF8, 0, data, (int)length, NULL, 0, NULL, NULL);
    if (needed <= 0) return empty_string();
    char *utf8 = malloc((size_t)needed + 1);
    if (!utf8) {
        fprintf(stderr, "failed to allocate utf-8 string\n");
        exit(1);
    }
    if (WideCharToMultiByte(
            CP_UTF8, 0, data, (int)length, utf8, needed, NULL, NULL) != needed) {
        free(utf8);
        return empty_string();
    }
    String result = tap_allocate_string_copy(utf8, (size_t)needed);
    free(utf8);
    return result;
}
#endif // _WIN32

// 分配带引用计数头的字符串缓冲区，返回字节区起始地址。
//
// 早先这里把所有分配串成一条全局链表、进程退出时统一释放。改成引用计数之后链表
// 没有必要了 —— 每个值由持有它的存储位置负责 release，进程退出时残留的分配交给
// 操作系统回收（真正的泄漏会在 RSS 曲线上暴露，不会再被「反正退出会释放」掩盖）。
static char *allocate_owned_string(size_t length) {
    TapStringHeader *allocation = malloc(sizeof(*allocation) + length + 1);
    if (!allocation) {
        fprintf(stderr, "failed to allocate runtime string\n");
        exit(1);
    }
    allocation->magic = TAP_STRING_MAGIC;
    allocation->refcount = 1;
    allocation->capacity = (uint64_t)length;
    allocation->value[length] = '\0';
    live_owned_strings++;
    return allocation->value;
}

// 复制精确的 length 个字节并补尾部 NUL。length 独立保存，所以中间出现 NUL 不会截断内容。
String tap_allocate_string_copy(const void *data, size_t length) {
    char *result = allocate_owned_string(length);
    if (length > 0) memcpy(result, data, length);
    result[length] = '\0';
    return string_view(result, length);
}

// 增加一次引用。静态字符串和空值直接跳过 —— 前者永不释放，后者没有缓冲区。
void __tap_string_retain(const String *value) {
    if (!value || !value->data) return;
    TapStringHeader *header = string_header(value->data);
    if (header->magic != TAP_STRING_MAGIC) return;
    if (header->refcount == TAP_STRING_STATIC_REFCOUNT) return;
    if (header->refcount == UINT32_C(0)) return;
    header->refcount++;
}

// 减少一次引用，归零时释放。
void __tap_string_release(const String *value) {
    if (!value || !value->data) return;
    TapStringHeader *header = string_header(value->data);
    if (header->magic != TAP_STRING_MAGIC) return;
    if (header->refcount == TAP_STRING_STATIC_REFCOUNT) return;
    if (header->refcount == UINT32_C(0)) return;
    if (--header->refcount == UINT32_C(0)) {
        // magic 清零让重复 release 退化成 no-op，而不是把已释放的内存当头部再读一遍。
        header->magic = UINT32_C(0);
        if (live_owned_strings > 0) live_owned_strings--;
        free(header);
    }
}

uint64_t __tap_string_live_count(void) {
    return (uint64_t)live_owned_strings;
}

// void __tap_init_console(void) {
// #ifdef _WIN32
//     // 控制台默认使用系统代码页（简体中文为 936），而 tap 源码里的字符串是 UTF-8 字节，
//     // 直接写出去会被按 GBK 解释成乱码。输出和输入代码页一并切到 UTF-8。
//     // 输出被重定向到文件或管道时本调用无副作用，写出的仍是原始 UTF-8 字节。
//     SetConsoleOutputCP(CP_UTF8);
//     SetConsoleCP(CP_UTF8);
// #endif
// }

void __tap_init_args(int32_t argc, char **argv) {
    saved_argc = argc;
    saved_argv = argv;
}

int32_t __tap_argc(void) {
    return saved_argc;
}

void __tap_arg(String *out, int32_t index) {
    if (index < 0 || index >= saved_argc || !saved_argv || !saved_argv[index]) {
        *out = empty_string();
        return;
    }
    *out = string_from_c(saved_argv[index]);
}

// 获取指定名称的环境变量；不存在时返回空字符串，方便 tap 侧直接当 String 使用。
void __tap_env_var(String *out, const String *name) {
    const char *name_data = require_c_string(*name, "environment variable name");
    if (!name_data || name->length == 0) {
        *out = empty_string();
        return;
    }
    const char *value = getenv(name_data);
    *out = value ? string_from_c(value) : empty_string();
}

// 返回当前进程环境变量数量。
int32_t __tap_envc(void) {
    int32_t count = 0;
    if (!TAP_ENVIRON) return 0;
    while (TAP_ENVIRON[count]) {
        count++;
    }
    return count;
}

// 按索引返回环境变量原始条目，格式为 NAME=VALUE；越界时返回空字符串。
void __tap_env(String *out, int32_t index) {
    if (index < 0 || !TAP_ENVIRON) {
        *out = empty_string();
        return;
    }
    for (int32_t current = 0; current <= index; current++) {
        if (!TAP_ENVIRON[current]) {
            *out = empty_string();
            return;
        }
    }
    *out = string_from_c(TAP_ENVIRON[index]);
}

// 按 UTF-8 原始字节读取；负数或超过 length 的索引均为错误。
uint8_t __tap_string_byte_at(const String *value, int64_t index) {
    if (index < 0 || (uint64_t)index >= value->length) {
        fprintf(stderr, "String byte index out of bounds: index=%lld, length=%llu\n",
                (long long)index, (unsigned long long)value->length);
        exit(1);
    }
    return (uint8_t)(unsigned char)value->data[index];
}

// 解码 offset 处的一个 UTF-8 字符。
//
// 返回 1 表示字节序列合法，*codepoint_out 是解出来的码点，*size_out 是它占的字节数
// （1..4）。返回 0 表示这一处不是合法序列：此时 *size_out 固定为 1，*codepoint_out
// 记 U+FFFD，调用方按「一个字节算一个字符」继续前进，既不会越界也不会陷入死循环。
//
// 合法性判定和 Unicode 标准一致：拒绝过长编码（E0 80..9F、F0 80..8F）、UTF-16 代理区
// （ED A0..BF）、超出 U+10FFFF 的码点（F4 90..BF）和孤立的续字节 / C0、C1、F5..FF。
static int utf8_decode(
    const unsigned char *bytes, size_t length, size_t offset,
    uint32_t *codepoint_out, size_t *size_out) {
    unsigned char first = bytes[offset];
    size_t remaining = length - offset;

    *codepoint_out = 0xFFFD;
    *size_out = 1;

    if (first < 0x80) {
        *codepoint_out = first;
        return 1;
    }

    if (first >= 0xC2 && first <= 0xDF) {
        if (remaining < 2 || (bytes[offset + 1] & 0xC0) != 0x80) return 0;
        *codepoint_out = ((uint32_t)(first & 0x1F) << 6) | (uint32_t)(bytes[offset + 1] & 0x3F);
        *size_out = 2;
        return 1;
    }

    if (first >= 0xE0 && first <= 0xEF) {
        if (remaining < 3 ||
            (bytes[offset + 1] & 0xC0) != 0x80 ||
            (bytes[offset + 2] & 0xC0) != 0x80) {
            return 0;
        }
        uint32_t codepoint = ((uint32_t)(first & 0x0F) << 12) |
                             ((uint32_t)(bytes[offset + 1] & 0x3F) << 6) |
                             (uint32_t)(bytes[offset + 2] & 0x3F);
        // 0x800 以下说明是多字节的过长编码；0xD800..0xDFFF 是代理区，不能独立出现。
        if (codepoint < 0x800 || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) return 0;
        *codepoint_out = codepoint;
        *size_out = 3;
        return 1;
    }

    if (first >= 0xF0 && first <= 0xF4) {
        if (remaining < 4 ||
            (bytes[offset + 1] & 0xC0) != 0x80 ||
            (bytes[offset + 2] & 0xC0) != 0x80 ||
            (bytes[offset + 3] & 0xC0) != 0x80) {
            return 0;
        }
        uint32_t codepoint = ((uint32_t)(first & 0x07) << 18) |
                             ((uint32_t)(bytes[offset + 1] & 0x3F) << 12) |
                             ((uint32_t)(bytes[offset + 2] & 0x3F) << 6) |
                             (uint32_t)(bytes[offset + 3] & 0x3F);
        // 0x10000 以下是过长编码；0x10FFFF 是 Unicode 的上界。
        if (codepoint < 0x10000 || codepoint > 0x10FFFF) return 0;
        *codepoint_out = codepoint;
        *size_out = 4;
        return 1;
    }

    // 孤立续字节、C0/C1 和 F5..FF 都是非法首字节。
    return 0;
}

// 统计 UTF-8 码点数量。遇到格式错误的字节时把它当作一个独立字符，
// 这样即使字符串来自未经校验的原始字节，也不会越界或陷入死循环。
uint64_t __tap_string_char_count(const String *value) {
    const unsigned char *bytes = (const unsigned char *)value->data;
    size_t length = (size_t)value->length;
    size_t offset = 0;
    uint64_t count = 0;
    while (offset < length) {
        uint32_t codepoint = 0;
        size_t sequence_length = 1;
        utf8_decode(bytes, length, offset, &codepoint, &sequence_length);
        offset += sequence_length;
        count++;
    }
    return count;
}

// 复制半开区间 [start, end)，结果由 Runtime 持有到进程退出。
void __tap_string_slice(
    String *out, const String *value, int64_t start, int64_t end) {
    if (start < 0 || end < start || (uint64_t)end > value->length) {
        fprintf(stderr,
                "String slice out of bounds: start=%lld, end=%lld, length=%llu\n",
                (long long)start, (long long)end, (unsigned long long)value->length);
        exit(1);
    }

    size_t slice_length = (size_t)(end - start);
    *out = tap_allocate_string_copy(value->data + start, slice_length);
}

// 按无符号 UTF-8 字节序比较；共同前缀相同时短串排在前面。
int32_t __tap_string_compare(const String *left, const String *right) {
    size_t common = (size_t)(left->length < right->length ? left->length : right->length);
    int result = common > 0 ? memcmp(left->data, right->data, common) : 0;
    if (result == 0) {
        result = left->length < right->length ? -1 : left->length > right->length ? 1 : 0;
    }
    return result < 0 ? -1 : result > 0 ? 1 : 0;
}

// 拼接两个以 NUL 结尾的字符串；结果由 Runtime 持有到进程退出。
void __tap_string_concat(
    String *out, const String *left, const String *right) {
    size_t left_length = (size_t)left->length;
    size_t right_length = (size_t)right->length;
    if (left_length > SIZE_MAX - 1 ||
        right_length > SIZE_MAX - 1 - left_length) {
        fprintf(stderr, "string concatenation is too long\n");
        exit(1);
    }

    size_t length = left_length + right_length;
    char *result = allocate_owned_string(length);
    memcpy(result, left->data, left_length);
    memcpy(result + left_length, right->data, right_length);
    result[length] = '\0';
    *out = string_view(result, length);
}

// 判断 value 是否包含 needle。needle 为空串时总返回 1。
// 按字节匹配，不涉及 UTF-8 码点边界。
int32_t __tap_string_contains(const String *value, const String *needle) {
    if (needle->length == 0) return 1;
    if (needle->length > value->length) return 0;
    size_t limit = (size_t)(value->length - needle->length);
    for (size_t i = 0; i <= limit; i++) {
        if (memcmp(value->data + i, needle->data, (size_t)needle->length) == 0)
            return 1;
    }
    return 0;
}

// 判断 value 是否以 prefix 开头。
int32_t __tap_string_starts_with(const String *value, const String *prefix) {
    if (prefix->length > value->length) return 0;
    if (prefix->length == 0) return 1;
    return memcmp(value->data, prefix->data, (size_t)prefix->length) == 0 ? 1 : 0;
}

// 判断 value 是否以 suffix 结尾。
int32_t __tap_string_ends_with(const String *value, const String *suffix) {
    if (suffix->length > value->length) return 0;
    if (suffix->length == 0) return 1;
    return memcmp(value->data + (value->length - suffix->length),
                  suffix->data, (size_t)suffix->length) == 0 ? 1 : 0;
}

// 把 value 中所有 from 的出现替换为 to。from 为空串时返回 value 的副本。
// 结果由 Runtime 持有到进程退出。
void __tap_string_replace(
    String *out, const String *value, const String *from, const String *to) {
    // from 为空串：直接复制 value，避免无限循环。
    if (from->length == 0) {
        *out = tap_allocate_string_copy(value->data, (size_t)value->length);
        return;
    }

    // 先扫描一遍统计替换次数，算出结果长度，避免反复 realloc。
    size_t from_len = (size_t)from->length;
    size_t to_len = (size_t)to->length;
    size_t match_count = 0;
    size_t pos = 0;
    while (pos + from_len <= (size_t)value->length) {
        if (memcmp(value->data + pos, from->data, from_len) == 0) {
            match_count++;
            pos += from_len;
        } else {
            pos++;
        }
    }

    size_t result_length = (size_t)value->length + match_count * (to_len - from_len);
    char *result = allocate_owned_string(result_length);
    size_t written = 0;
    pos = 0;
    while (pos < (size_t)value->length) {
        if (pos + from_len <= (size_t)value->length &&
            memcmp(value->data + pos, from->data, from_len) == 0) {
            memcpy(result + written, to->data, to_len);
            written += to_len;
            pos += from_len;
        } else {
            result[written++] = value->data[pos++];
        }
    }
    result[result_length] = '\0';
    *out = string_view(result, result_length);
}

// 判断整个字符串是不是合法的 UTF-8。空串算合法。
int32_t __tap_string_is_valid_utf8(const String *value) {
    const unsigned char *bytes = (const unsigned char *)value->data;
    size_t length = (size_t)value->length;
    size_t offset = 0;
    while (offset < length) {
        uint32_t codepoint = 0;
        size_t sequence_length = 1;
        if (!utf8_decode(bytes, length, offset, &codepoint, &sequence_length)) return 0;
        offset += sequence_length;
    }
    return 1;
}

// 按码点下标读取一个字符。合法序列返回码点，非法字节返回 U+FFFD（和 char_count
// 把它们各算一个字符的口径一致）；下标越界时终止程序，和 byte_at 的行为对齐。
uint32_t __tap_string_char_at(const String *value, int64_t index) {
    if (index < 0) {
        fprintf(stderr, "String char index out of bounds: index=%lld\n", (long long)index);
        exit(1);
    }
    const unsigned char *bytes = (const unsigned char *)value->data;
    size_t length = (size_t)value->length;
    size_t offset = 0;
    int64_t current = 0;
    while (offset < length) {
        uint32_t codepoint = 0;
        size_t sequence_length = 1;
        utf8_decode(bytes, length, offset, &codepoint, &sequence_length);
        if (current == index) return codepoint;
        offset += sequence_length;
        current++;
    }
    fprintf(stderr,
            "String char index out of bounds: index=%lld, length=%llu\n",
            (long long)index, (unsigned long long)__tap_string_char_count(value));
    exit(1);
}

// 按码点下标复制半开区间 [start, end)。start/end 是**码点**下标，不是字节偏移；
// 越界（包括 end 超过 char_count）时终止程序，和 slice 的行为对齐。
//
// 边界落在合法字符上，所以结果不会出现半个多字节字符。原文里本来就有非法字节时，
// 每个非法字节按一个字符处理，照样原样复制出去。
void __tap_string_char_slice(
    String *out, const String *value, int64_t start, int64_t end) {
    const unsigned char *bytes = (const unsigned char *)value->data;
    size_t length = (size_t)value->length;

    if (start < 0 || end < start) {
        fprintf(stderr,
                "String char slice out of bounds: start=%lld, end=%lld\n",
                (long long)start, (long long)end);
        exit(1);
    }

    size_t offset = 0;
    int64_t current = 0;
    size_t byte_start = 0;
    size_t byte_end = length;
    int have_start = start == 0;
    while (offset < length) {
        if (current == start && !have_start) {
            byte_start = offset;
            have_start = 1;
        }
        if (current == end) {
            byte_end = offset;
            break;
        }
        uint32_t codepoint = 0;
        size_t sequence_length = 1;
        utf8_decode(bytes, length, offset, &codepoint, &sequence_length);
        offset += sequence_length;
        current++;
    }
    if (!have_start || current < end) {
        fprintf(stderr,
                "String char slice out of bounds: start=%lld, end=%lld, length=%llu\n",
                (long long)start, (long long)end,
                (unsigned long long)__tap_string_char_count(value));
        exit(1);
    }
    *out = tap_allocate_string_copy(value->data + byte_start, byte_end - byte_start);
}

// 判断一个字节是否算「空白」：只认 ASCII 的 space、\t、\n、\r、\v、\f。
// Unicode 空白（比如 U+3000 全角空格、U+00A0 不换行空格）不在这个范围内 ——
// 要做 Unicode 级别的裁剪得先有码点分类表，这里刻意保持可预测的字节语义。
static int is_ascii_space(unsigned char byte) {
    return byte == ' ' || byte == '\t' || byte == '\n' ||
           byte == '\r' || byte == '\v' || byte == '\f';
}

// 去掉首尾或单侧的 ASCII 空白；mode：0 = 两侧，1 = 只有开头，2 = 只有结尾。
// 结果由 Runtime 持有到进程退出。
void __tap_string_trim(String *out, const String *value, int32_t mode) {
    const char *data = value->data;
    size_t start = 0;
    size_t end = (size_t)value->length;
    if (mode == 0 || mode == 1) {
        while (start < end && is_ascii_space((unsigned char)data[start])) start++;
    }
    if (mode == 0 || mode == 2) {
        while (end > start && is_ascii_space((unsigned char)data[end - 1])) end--;
    }
    *out = tap_allocate_string_copy(data + start, end - start);
}

// 从 offset 开始查找 needle 第一次出现的位置；找不到返回 -1，needle 为空串时返回 offset。
static int64_t string_find_from(
    const String *value, const String *needle, size_t offset) {
    size_t length = (size_t)value->length;
    size_t needle_length = (size_t)needle->length;
    if (needle_length == 0) return offset <= length ? (int64_t)offset : -1;
    if (offset > length || needle_length > length - offset) return -1;
    for (size_t i = offset; i + needle_length <= length; i++) {
        if (memcmp(value->data + i, needle->data, needle_length) == 0) return (int64_t)i;
    }
    return -1;
}

// 返回 needle 第一次出现的**字节**偏移；找不到返回 -1。按字节匹配，不要求落在码点边界上。
int64_t __tap_string_find(const String *value, const String *needle) {
    return string_find_from(value, needle, 0);
}

// 从 offset 开始找 needle 第一次出现的位置；负偏移或越界返回 -1。
int64_t __tap_string_find_from(const String *value, const String *needle,
                               int64_t offset) {
    if (offset < 0) return -1;
    return string_find_from(value, needle, (size_t)offset);
}

// 返回 needle 最后一次出现的字节偏移；找不到返回 -1。空串按 Rust 的口径返回 length。
int64_t __tap_string_rfind(const String *value, const String *needle) {
    size_t length = (size_t)value->length;
    size_t needle_length = (size_t)needle->length;
    if (needle_length == 0) return (int64_t)length;
    if (needle_length > length) return -1;
    for (size_t i = length - needle_length + 1; i > 0; i--) {
        size_t position = i - 1;
        if (memcmp(value->data + position, needle->data, needle_length) == 0) {
            return (int64_t)position;
        }
    }
    return -1;
}

// 把字符串重复 count 次；count <= 0 时返回空串。结果由 Runtime 持有到进程退出。
void __tap_string_repeat(String *out, const String *value, int64_t count) {
    if (count <= 0 || value->length == 0) {
        *out = empty_string();
        return;
    }
    size_t unit = (size_t)value->length;
    if ((uint64_t)count > SIZE_MAX / unit) {
        fprintf(stderr, "repeated string is too long\n");
        exit(1);
    }
    size_t length = unit * (size_t)count;
    char *result = allocate_owned_string(length);
    for (size_t index = 0; index < (size_t)count; index++) {
        memcpy(result + index * unit, value->data, unit);
    }
    result[length] = '\0';
    *out = string_view(result, length);
}

// 按**字符**反转：多字节字符整体搬到新位置，不会把 UTF-8 序列拆散。
// 原文里的非法字节各占一个字符，按字节原样倒序复制。
void __tap_string_reverse(String *out, const String *value) {
    const unsigned char *bytes = (const unsigned char *)value->data;
    size_t length = (size_t)value->length;
    if (length == 0) {
        *out = empty_string();
        return;
    }
    char *result = allocate_owned_string(length);

    // 正向走一遍记下每个字符的起始偏移，再倒序复制 —— 比在 UTF-8 里反向解码安全得多。
    size_t *starts = malloc(sizeof(size_t) * (length + 1));
    if (!starts) {
        fprintf(stderr, "failed to allocate runtime string\n");
        exit(1);
    }
    size_t count = 0;
    size_t offset = 0;
    while (offset < length) {
        starts[count++] = offset;
        uint32_t codepoint = 0;
        size_t sequence_length = 1;
        utf8_decode(bytes, length, offset, &codepoint, &sequence_length);
        offset += sequence_length;
    }
    starts[count] = length;

    size_t written = 0;
    for (size_t index = count; index > 0; index--) {
        size_t from = starts[index - 1];
        size_t to = starts[index];
        memcpy(result + written, bytes + from, to - from);
        written += to - from;
    }
    free(starts);
    result[length] = '\0';
    *out = string_view(result, length);
}

// ASCII 大小写转换；upper 非 0 转大写，否则转小写。
// 非 ASCII 字节原样保留 —— 完整的 Unicode 大小写映射需要逐码点的大小写表，标准库后续再补。
static void string_ascii_case(String *out, const String *value, int upper) {
    size_t length = (size_t)value->length;
    char *result = allocate_owned_string(length);
    for (size_t index = 0; index < length; index++) {
        unsigned char byte = (unsigned char)value->data[index];
        if (upper && byte >= 'a' && byte <= 'z') {
            result[index] = (char)(byte - 'a' + 'A');
        } else if (!upper && byte >= 'A' && byte <= 'Z') {
            result[index] = (char)(byte - 'A' + 'a');
        } else {
            result[index] = (char)byte;
        }
    }
    result[length] = '\0';
    *out = string_view(result, length);
}

void __tap_string_to_upper_ascii(String *out, const String *value) {
    string_ascii_case(out, value, 1);
}

void __tap_string_to_lower_ascii(String *out, const String *value) {
    string_ascii_case(out, value, 0);
}

// 把有符号整数格式化为 Runtime 管理的十进制字符串。
void __tap_format_i64(String *out, int64_t value) {
    char buffer[32];
    int length = snprintf(buffer, sizeof(buffer), "%lld", (long long)value);
    if (length < 0 || (size_t)length >= sizeof(buffer)) {
        fprintf(stderr, "failed to format integer\n");
        exit(1);
    }
    *out = tap_allocate_string_copy(buffer, (size_t)length);
}

// 把无符号整数格式化为 Runtime 管理的十进制字符串。
void __tap_format_u64(String *out, uint64_t value) {
    char buffer[32];
    int length = snprintf(buffer, sizeof(buffer), "%llu", (unsigned long long)value);
    if (length < 0 || (size_t)length >= sizeof(buffer)) {
        fprintf(stderr, "failed to format integer\n");
        exit(1);
    }
    *out = tap_allocate_string_copy(buffer, (size_t)length);
}

// 128 位无符号数的四个 32 位小端 limb。手工实现十进制除法和乘法，
// 不依赖编译器的 __int128 扩展，因此 MSVC、MinGW 和 Cygwin 都使用同一份代码。
static void u128_from_halves(uint64_t low, uint64_t high, uint32_t limbs[4]) {
    limbs[0] = (uint32_t)low;
    limbs[1] = (uint32_t)(low >> 32);
    limbs[2] = (uint32_t)high;
    limbs[3] = (uint32_t)(high >> 32);
}

// limbs /= 10，返回余数。
static uint32_t u128_div10(uint32_t limbs[4]) {
    uint64_t remainder = 0;
    for (int index = 3; index >= 0; index--) {
        uint64_t current = (remainder << 32) | limbs[index];
        limbs[index] = (uint32_t)(current / 10);
        remainder = current % 10;
    }
    return (uint32_t)remainder;
}

static int u128_is_zero(const uint32_t limbs[4]) {
    return limbs[0] == 0 && limbs[1] == 0 && limbs[2] == 0 && limbs[3] == 0;
}

static void u128_twos_complement(uint32_t limbs[4]) {
    uint64_t carry = 1;
    for (int index = 0; index < 4; index++) {
        uint64_t current = (uint64_t)(~limbs[index]) + carry;
        limbs[index] = (uint32_t)current;
        carry = current >> 32;
    }
}

static String format_u128_limbs(const uint32_t input[4], int negative) {
    uint32_t limbs[4];
    memcpy(limbs, input, sizeof(limbs));
    char reversed[40]; // ceil(log10(2^128)) == 39
    size_t length = 0;
    do {
        reversed[length++] = (char)('0' + u128_div10(limbs));
    } while (!u128_is_zero(limbs));

    size_t total = length + (negative ? 1 : 0);
    char *result = allocate_owned_string(total);
    size_t offset = 0;
    if (negative) result[offset++] = '-';
    while (length > 0) result[offset++] = reversed[--length];
    result[offset] = '\0';
    return string_view(result, total);
}

void __tap_format_u128(String *out, uint64_t low, uint64_t high) {
    uint32_t limbs[4];
    u128_from_halves(low, high, limbs);
    *out = format_u128_limbs(limbs, 0);
}

void __tap_format_i128(String *out, uint64_t low, uint64_t high) {
    uint32_t limbs[4];
    u128_from_halves(low, high, limbs);
    int negative = (limbs[3] & UINT32_C(0x80000000)) != 0;
    if (negative) u128_twos_complement(limbs);
    *out = format_u128_limbs(limbs, negative);
}

// 把布尔值格式化为 `true` 或 `false`。
void __tap_format_bool(String *out, int32_t value) {
    *out = value ? string_view(static_true_string.value, 4)
                 : string_view(static_false_string.value, 5);
}

// 把 Unicode 码点编码为 Runtime 管理的 UTF-8 字符串。
void __tap_format_char(String *out, uint32_t value) {
    if (value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        fprintf(stderr, "invalid Unicode code point U+%04X\n", value);
        exit(1);
    }
    size_t length = value <= 0x7F ? 1 : value <= 0x7FF ? 2 : value <= 0xFFFF ? 3 : 4;
    char *result = allocate_owned_string(length);
    if (length == 1) {
        result[0] = (char)value;
    } else if (length == 2) {
        result[0] = (char)(0xC0 | (value >> 6));
        result[1] = (char)(0x80 | (value & 0x3F));
    } else if (length == 3) {
        result[0] = (char)(0xE0 | (value >> 12));
        result[1] = (char)(0x80 | ((value >> 6) & 0x3F));
        result[2] = (char)(0x80 | (value & 0x3F));
    } else {
        result[0] = (char)(0xF0 | (value >> 18));
        result[1] = (char)(0x80 | ((value >> 12) & 0x3F));
        result[2] = (char)(0x80 | ((value >> 6) & 0x3F));
        result[3] = (char)(0x80 | (value & 0x3F));
    }
    result[length] = '\0';
    *out = string_view(result, length);
}

// Bytes.extend 的批量复制入口；调用方保证源长度和目标容量均足够。
int32_t __tap_string_copy_bytes(
    const String *value, uint8_t *destination, size_t length) {
    if ((uint64_t)length > value->length) return -1;
    memcpy(destination, value->data, length);
    return 0;
}

// 复制 Bytes 的有效字节并补兼容 C API 的尾部 NUL；length 仍保留内嵌 NUL。
void __tap_bytes_to_string(String *out, const uint8_t *data, size_t length) {
    *out = tap_allocate_string_copy(data, length);
}

// 把 double 渲染成十进制字符串。先用 %.15g，再逐步提高精度直到结果能往返：
// 这样 0.1 输出 "0.1"，而圆周率输出 "3.141592653589793"。
// 精确的十进制展开需要大整数算法，交给 C 库的转换更可靠。
// 非有限值输出 "inf" / "-inf" / "nan"，调用方需要自行处理（JSON 没有这些写法）。
void __tap_format_f64(String *out, double value) {
    char buffer[64];

    // NaN 的符号位没有意义，而且各平台 0.0/0.0 产生的默认 NaN 符号并不一致
    //（x86-64 给 -nan，ARM64 给 nan）。统一成 "nan"，输出才可移植。
    // 这里用 value != value 判断，避免因为引入 math.h 而牵扯 libm 链接。
    if (value != value) {
        snprintf(buffer, sizeof(buffer), "nan");
    } else {
        for (int precision = 15; precision <= 17; precision++) {
            snprintf(buffer, sizeof(buffer), "%.*g", precision, value);
            if (strtod(buffer, NULL) == value) break;
        }
    }

    size_t length = strlen(buffer);
    *out = tap_allocate_string_copy(buffer, length);
}

// 与 f64 版本相同，但按 float 的有效精度寻找最短往返表示，避免
// `3.14 as String` 先提升成 double 后暴露出 f32 的二进制尾数。
void __tap_format_f32(String *out, float value) {
    char buffer[64];
    if (value != value) {
        snprintf(buffer, sizeof(buffer), "nan");
    } else {
        for (int precision = 6; precision <= 9; precision++) {
            snprintf(buffer, sizeof(buffer), "%.*g", precision, (double)value);
            if (strtof(buffer, NULL) == value) break;
        }
    }
    size_t length = strlen(buffer);
    *out = tap_allocate_string_copy(buffer, length);
}

// 当前仍然存活的堆块数量，供测试断言「作用域结束后回到基线」。
//
// 只统计经由 __tap_malloc / __tap_realloc / __tap_free 的块 —— 也就是 tap 侧
// `memory.malloc` 那条路（Vec / Bytes / StringBuilder 的缓冲区）。Runtime 内部
// 的临时缓冲区不进这个计数，所以断言不会被无关分配干扰。
static uint64_t tap_live_allocations = 0;

// 分配堆内存；size 为 0 时仍申请 1 字节，避免不同 C 库对 malloc(0) 的差异。
void *__tap_malloc(size_t size) {
    void *pointer = malloc(size == 0 ? 1 : size);
    if (pointer) tap_live_allocations++;
    return pointer;
}

// 调整堆内存大小；size 为 0 时仍保留 1 字节，调用者可用返回 NULL 判断失败。
void *__tap_realloc(void *pointer, size_t size) {
    void *result = realloc(pointer, size == 0 ? 1 : size);
    // realloc(NULL, n) 等价于 malloc：从「没有块」变成「有一个块」。
    if (result && !pointer) tap_live_allocations++;
    return result;
}

// 释放由 tap Runtime 分配的堆内存；NULL 指针安全无操作，返回 0 方便 tap 调用。
int32_t __tap_free(void *pointer) {
    if (pointer) {
        if (tap_live_allocations > 0) tap_live_allocations--;
    }
    free(pointer);
    return 0;
}

// 当前活跃的堆块数。只用于诊断和测试：泄漏要跑很久才在 RSS 上显现，
// 计数器能让「每个作用域都释放干净」当场断言。
uint64_t __tap_live_alloc_count(void) {
    return tap_live_allocations;
}

// 当前还开着的目录 / 套接字数量。目录和套接字各自有独立的生命周期，堆块计数看不
// 出来（Dir 的句柄是 Runtime 私有的 calloc，Socket 只是一枚 fd），所以单独计数，
// 供测试断言「离开作用域之后真的关掉了」。
static uint64_t tap_live_directories = 0;
static uint64_t tap_live_sockets = 0;

uint64_t __tap_live_dir_count(void) {
    return tap_live_directories;
}

uint64_t __tap_live_socket_count(void) {
    return tap_live_sockets;
}

int32_t __tap_read_key(void) {
#ifdef _WIN32
    // Windows arrow and function keys use a prefix byte followed by a scan code.
    if (!_kbhit()) return -1;
    int key = _getch();
    if (key != 0 && key != 224) return (int32_t)key;

    return (int32_t)_getch();
#else
    // Non-interactive stdin has no terminal state and therefore no key event.
    if (configure_terminal() != 0) return -1;

    int key = read_terminal_byte();
    if (key != 27) return (int32_t)key;
    return (int32_t)read_escape_sequence_key();
#endif
}

int32_t __tap_sleep_ms(int32_t milliseconds) {
    if (milliseconds < 0) return -1;

#ifdef _WIN32
    // Sleep accepts milliseconds directly on Windows.
    Sleep((DWORD)milliseconds);
#else
    // Retry nanosleep when a signal interrupts the requested delay.
    struct timespec remaining = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (long)(milliseconds % 1000) * 1000000L
    };
    while (nanosleep(&remaining, &remaining) != 0) {
        if (errno != EINTR) return -1;
    }
#endif
    return 0;
}

int32_t __tap_clear_screen(void) {
#ifdef _WIN32
    // Enable ANSI escape processing for modern Windows terminals when possible.
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (output != INVALID_HANDLE_VALUE && GetConsoleMode(output, &mode)) {
        SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
#endif

    // ANSI clear-screen and cursor-home sequences also work on POSIX terminals.
    if (fputs("\x1b[2J\x1b[H", stdout) == EOF) return -1;
    return fflush(stdout) == 0 ? 0 : -1;
}

int32_t __tap_random(int32_t maximum) {
    static uint32_t state = 0;
    if (maximum <= 0) return 0;

    // Seed once, then use xorshift32 to avoid platform-specific libc random symbols.
    if (state == 0) {
        state = (uint32_t)time(NULL) ^ (uint32_t)clock() ^ UINT32_C(0x9e3779b9);
        if (state == 0) state = UINT32_C(0x6d2b79f5);
    }
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return (int32_t)(state % (uint32_t)maximum);
}

// 用操作系统密码学随机源填满 buffer 的 length 个字节；成功返回 0，取不到随机源返回 -1。
// 与上面的 __tap_random（xorshift，种子来自时间，可预测）不同：这里的数据可用作
// 盐、会话令牌和密钥材料。安全用途下取不到随机源必须失败，绝不能退回伪随机。
int32_t __tap_secure_random(uint8_t *buffer, size_t length) {
    if (length == 0) return 0;
    if (!buffer) return -1;
#ifdef _WIN32
    // 动态解析 bcrypt!BCryptGenRandom，不新增链接库；Windows Vista 起系统自带 bcrypt.dll。
    // BCryptGenRandom 的 cbBuffer 是 32 位 ULONG，一次最多喂 0x7fffffff 字节。
    typedef LONG(WINAPI * tap_bcrypt_gen_random_fn)(void *, unsigned char *, unsigned long, unsigned long);
    static tap_bcrypt_gen_random_fn generator = NULL;
    static int resolved = 0;
    if (!resolved) {
        HMODULE module = LoadLibraryA("bcrypt.dll");
        if (module) {
            generator = (tap_bcrypt_gen_random_fn)(void *)GetProcAddress(module, "BCryptGenRandom");
        }
        resolved = 1;
    }
    if (!generator) return -1;
    uint64_t done = 0;
    while (done < (uint64_t)length) {
        uint64_t remaining = (uint64_t)length - done;
        unsigned long chunk = remaining > 0x7fffffffULL ? 0x7fffffffUL : (unsigned long)remaining;
        // 0x00000002 是 BCRYPT_USE_SYSTEM_PREFERRED_RNG：算法句柄传 NULL，用系统首选随机源。
        if (generator(NULL, buffer + done, chunk, 0x00000002UL) != 0) return -1;
        done += (uint64_t)chunk;
    }
    return 0;
#else
    // POSIX 上直接读 /dev/urandom：Linux / macOS / BSD 都有，不用区分 getrandom / getentropy。
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < length) {
        ssize_t got = read(fd, buffer + done, length - done);
        if (got < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (got == 0) {
            close(fd);
            return -1;
        }
        done += (size_t)got;
    }
    close(fd);
    return 0;
#endif
}

// 当前 Unix 时间戳的毫秒数（UTC）。POSIX 用 clock_gettime(CLOCK_REALTIME)，
// Windows 的 FILETIME 是 1601-01-01 起的 100ns 刻度，减去两历元之差再换算。
int64_t __tap_time_now_millis(void) {
#ifdef _WIN32
    FILETIME file_time;
    GetSystemTimeAsFileTime(&file_time);
    uint64_t ticks = ((uint64_t)file_time.dwHighDateTime << 32) | (uint64_t)file_time.dwLowDateTime;
    // 1601-01-01 到 1970-01-01 相差 11644473600 秒 = 116444736000000000 个 100ns 刻度。
    int64_t delta = (int64_t)(ticks - UINT64_C(116444736000000000));
    return delta / 10000;
#else
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return -1;
    return (int64_t)now.tv_sec * 1000 + (int64_t)(now.tv_nsec / 1000000L);
#endif
}

// 单调时钟（毫秒）：只保证不回退，起点未指定，用来测耗时而不是当日期。
int64_t __tap_monotonic_millis(void) {
#ifdef _WIN32
    LARGE_INTEGER counter;
    static LARGE_INTEGER frequency;
    static int has_frequency = 0;
    if (!has_frequency) {
        if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) return -1;
        has_frequency = 1;
    }
    if (!QueryPerformanceCounter(&counter)) return -1;
    uint64_t ticks = (uint64_t)counter.QuadPart;
    uint64_t per_second = (uint64_t)frequency.QuadPart;
    return (int64_t)((ticks / per_second) * 1000 + ((ticks % per_second) * 1000) / per_second);
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
    return (int64_t)now.tv_sec * 1000 + (int64_t)(now.tv_nsec / 1000000L);
#endif
}

// tap 的 struct 是值类型，close() 拿到的是副本，没法把调用方手里的句柄置空；
// 而 fclose 之后指针值本身不变，再读写就是 use-after-close。
// 这张登记表让已关闭（或从未打开）的句柄被判定为无效，把崩溃变成安全的空结果。
#define TAP_OPEN_FILE_CAPACITY 64
static FILE *open_files[TAP_OPEN_FILE_CAPACITY];

static int file_slot_of(FILE *file) {
    if (!file) return -1;
    for (int index = 0; index < TAP_OPEN_FILE_CAPACITY; index++) {
        if (open_files[index] == file) return index;
    }
    return -1;
}

static int file_register(FILE *file) {
    if (!file) return -1;
    for (int index = 0; index < TAP_OPEN_FILE_CAPACITY; index++) {
        if (open_files[index] == NULL) {
            open_files[index] = file;
            return 0;
        }
    }
    return -1;
}

static void file_unregister(FILE *file) {
    int slot = file_slot_of(file);
    if (slot >= 0) open_files[slot] = NULL;
}

// 打开文件；失败返回 NULL。mode 与 C 的 fopen 一致，调用方应带 b
//（"rb" 读 / "wb" 写 / "ab" 追加），否则 Windows 会把 \n 翻译成 \r\n。
void *__tap_file_open(const String *path, const String *mode) {
    const char *mode_data = require_c_string(*mode, "file mode");
    if (!mode_data) return NULL;
#ifdef _WIN32
    wchar_t *wide_path = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide_path) return NULL;
    wchar_t *wide_mode = tap_wide_from_utf8(mode_data, strlen(mode_data));
    if (!wide_mode) {
        free(wide_path);
        return NULL;
    }
    FILE *file = _wfopen(wide_path, wide_mode);
    free(wide_path);
    free(wide_mode);
#else
    const char *path_data = require_c_string(*path, "file path");
    if (!path_data) return NULL;
    FILE *file = fopen(path_data, mode_data);
#endif
    if (!file) return NULL;
    if (file_register(file) != 0) {
        fclose(file);
        fprintf(stderr, "too many open files (limit %d)\n", TAP_OPEN_FILE_CAPACITY);
        return NULL;
    }
    return file;
}

// 判断句柄是否有效；句柄为 NULL 或已关闭时返回 0。
int32_t __tap_file_is_open(void *handle) {
    return file_slot_of((FILE *)handle) >= 0;
}

// 读取最多 count 个字节，返回 Runtime 管理的字符串。
// 已到末尾、句柄无效或读取失败时返回空字符串，用 __tap_file_eof 区分。
void __tap_file_read(String *out, void *handle, uint64_t count) {
    FILE *file = (FILE *)handle;
    // 传空串而不是 NULL：长度为 0 时 bytes_to_string 仍会走一次 memcpy。
    if (file_slot_of(file) < 0) {
        __tap_bytes_to_string(out, (const uint8_t *)"", 0);
        return;
    }

    uint8_t *buffer = malloc((size_t)count + 1);
    if (!buffer) {
        fprintf(stderr, "failed to allocate read buffer\n");
        exit(1);
    }
    size_t received = fread(buffer, 1, (size_t)count, file);
    __tap_bytes_to_string(out, buffer, received);
    free(buffer);
}

// 读取最多 count 个字节，直接写进调用方给的缓冲区（不经过字符串分配）。
// 返回实际读到的字节数；已到末尾或读取失败返回 0，句柄无效返回 -1。
int64_t __tap_file_read_into(void *handle, uint8_t *buffer, uint64_t count) {
    FILE *file = (FILE *)handle;
    if (file_slot_of(file) < 0) return -1;
    if (count == 0) return 0;

    size_t received = fread(buffer, 1, (size_t)count, file);
    return (int64_t)received;
}

// 写入字符串的全部字节，返回实际写入的字节数；句柄无效或失败返回 -1。
int64_t __tap_file_write(void *handle, const String *data) {
    FILE *file = (FILE *)handle;
    if (file_slot_of(file) < 0 || !data->data) return -1;

    size_t length = (size_t)data->length;
    if (length == 0) return 0;
    size_t written = fwrite(data->data, 1, length, file);
    if (written != length) return -1;
    return (int64_t)written;
}

// 写入裸字节缓冲区，返回实际写入的字节数；句柄无效或失败返回 -1。
// 和 __tap_file_write 的区别是不要求内容以 NUL 结尾，也不做任何字符串转换。
int64_t __tap_file_write_bytes(void *handle, const uint8_t *data, uint64_t length) {
    FILE *file = (FILE *)handle;
    if (file_slot_of(file) < 0 || (!data && length > 0)) return -1;

    if (length == 0) return 0;
    size_t written = fwrite(data, 1, (size_t)length, file);
    if (written != length) return -1;
    return (int64_t)written;
}

// 关闭文件；成功返回 0，句柄无效或关闭失败返回 -1。
int32_t __tap_file_close(void *handle) {
    FILE *file = (FILE *)handle;
    if (file_slot_of(file) < 0) return -1;
    file_unregister(file);
    return fclose(file) == 0 ? 0 : -1;
}

// 是否已经读到文件末尾；句柄无效时返回 0。
int32_t __tap_file_eof(void *handle) {
    FILE *file = (FILE *)handle;
    if (file_slot_of(file) < 0) return 0;
    return feof(file) != 0;
}

// 删除文件；成功返回 0，失败返回 -1。
int32_t __tap_file_remove(const String *path) {
#ifdef _WIN32
    wchar_t *wide = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide) return -1;
    int result = _wremove(wide);
    free(wide);
    return result == 0 ? 0 : -1;
#else
    const char *path_data = require_c_string(*path, "file path");
    if (!path_data) return -1;
    return remove(path_data) == 0 ? 0 : -1;
#endif
}

// popen / pclose 在严格 POSIX 模式下（glibc 不设 _POSIX_C_SOURCE 时）不会通过 <stdio.h>
// 暴露。Windows 使用带下划线的 CRT 名称；统一映射到下面的 Runtime 实现，避免把平台
// 差异泄露给 tap 标准库。
#ifdef _WIN32
#define TAP_POPEN _popen
#define TAP_PCLOSE _pclose
#else
// 直接声明一次即可覆盖严格的 feature-test 宏组合；和 libc 的声明保持相同签名，
// 不需要为了暴露这两个 POSIX/XSI 符号而修改全局宏。
extern FILE *popen(const char *command, const char *mode);
extern int pclose(FILE *stream);
#define TAP_POPEN popen
#define TAP_PCLOSE pclose
#endif

// 运行一条 shell 命令，返回 wait status。0 表示命令成功退出；非 0 表示命令不存在、
// 非零退出或被信号打断。调用方判断「成不成功」用 `status != 0`。
// （POSIX 下是被 << 8 编码过的 wait status，Windows 下是直接退出码。）
int32_t __tap_system(const String *command) {
    const char *command_data = require_c_string(*command, "system command");
    if (!command_data) return -1;
    return (int32_t)system(command_data);
}

// 打开管道，返回不透明句柄（只读 "r" / 只写 "w"）；失败返回 NULL。
void *__tap_popen(const String *command, const String *mode) {
    const char *command_data = require_c_string(*command, "popen command");
    const char *mode_data = require_c_string(*mode, "popen mode");
    if (!command_data || !mode_data) return NULL;
    return TAP_POPEN(command_data, mode_data);
}

// 关闭管道并等待子进程，返回 wait status（语义同 __tap_system）。
int32_t __tap_pclose(void *stream) {
    if (!stream) return -1;
    return (int32_t)TAP_PCLOSE((FILE *)stream);
}

// 从一个已打开的流读取最多 count 字节，返回 Runtime 管理的字符串。
// 和 __tap_file_read 的区别：不做 open_files 表登记校验，因为 popen 返回的
// FILE* 没进过表；POSIX/Cygwin 直接对底层描述符做一次 read，Windows 用 fread，
// 管道读取专用。读取失败或到末尾时返回空串。
void __tap_stream_read(String *out, void *stream, uint64_t count) {
    FILE *file = (FILE *)stream;
    if (!file) {
        __tap_bytes_to_string(out, (const uint8_t *)"", 0);
        return;
    }

    // fread() is allowed to wait until all requested elements are available.
    // That behavior is particularly troublesome for Cygwin pipes: a command
    // that has produced a short line can leave a large fread request waiting
    // for EOF. Use the descriptor directly on POSIX platforms so this API
    // really means "read once" and returns whatever the pipe currently gives
    // us. The stream has not been touched through stdio yet, so mixing the
    // descriptor read with pclose/fclose is safe here.

    uint8_t *buffer = malloc((size_t)count + 1);
    if (!buffer) {
        fprintf(stderr, "failed to allocate read buffer\n");
        exit(1);
    }
    size_t received = 0;
#ifdef _WIN32
    received = fread(buffer, 1, (size_t)count, file);
#else
    int descriptor = fileno(file);
    if (descriptor >= 0) {
        ssize_t result = read(descriptor, buffer, (size_t)count);
        if (result > 0) received = (size_t)result;
    }
#endif
    __tap_bytes_to_string(out, buffer, received);
    free(buffer);
}

// 句柄是否为空指针：NULL 返回 1，否则 0。popen 失败时调用方用它判断。
int32_t __tap_ptr_is_null(void *pointer) {
    return pointer == NULL ? 1 : 0;
}

// 把 system / pclose 返回的状态码转换成跨平台的退出码。
// POSIX 状态码由 wait macros 解码；Windows 的 _pclose 直接返回退出码。
int32_t __tap_process_exit_code(int32_t status) {
    if (status < 0) return -1;
#ifdef _WIN32
    return status;
#else
    if (!WIFEXITED(status)) return -1;
    return (int32_t)WEXITSTATUS(status);
#endif
}

// 判断子进程是否因信号终止。system / pclose 失败时返回 0，退出码由上面的函数返回 -1。
int32_t __tap_process_was_signaled(int32_t status) {
    if (status < 0) return 0;
#ifdef _WIN32
    (void)status;
    return 0;
#else
    return WIFSIGNALED(status) ? 1 : 0;
#endif
}

// 浮点幂：base 的 exponent 次方。指数可以是小数或负数，靠 C 库的 pow 实现
//（需要 libm，链接时要带 -lm）。定义域外的输入按 C 的规则得到 nan 或 inf。
double __tap_pow_f64(double base, double exponent) {
    return pow(base, exponent);
}

// 格式化输出到标准输出，格式串语义和 printf 完全一致（内部是 vfprintf(stdout, ...)）。
// 返回写出的字符数，出错时为负数。
//
// 和 __tap_eprintf 对称：标准流的 FILE* 只在 C 侧拿得到，而 tap 的变参转发要求「一句纯转发、
// 实参正好是具名形参」，中间插不进一个取流句柄的调用，所以流固定在 Runtime 侧。
//
// 之所以不直接让 tap 绑 libc 的 printf：std.io 模块要导出名为 printf 的公开函数，而同一个
// 模块里不能再有一个同名的 extern 声明（全局函数名唯一）。用 __tap_ 前缀两边都干净。
int32_t __tap_printf(const char *format, ...) {
    if (!format) return -1;
    va_list arguments;
    va_start(arguments, format);
    int written = vfprintf(stdout, format, arguments);
    va_end(arguments);
    return written;
}

// Prelude 的 print 专用入口。
//
// 当前实现和 __tap_printf 一致，但两者是**不同语义的入口**：printf 收调用方写的 C 格式串，
// print 收的是编译器改写过的模板（`{}` 已换成 `%s`、实参已转成 String）。分成两个符号，
// 是为了让这层区别落在 ABI 上而不是只写在注释里 —— 将来 print 要做行缓冲、要支持更宽的
// 格式，或者要把 `{}` 的展开挪到运行时，改这里就行，printf 的行为不受影响。
//
// 实现上仍走 vfprintf：print 的模板在编译期已经是合法的 C 格式串。
int32_t __tap_print(const char *template, ...) {
    if (!template) return -1;
    va_list arguments;
    va_start(arguments, template);
    int written = vfprintf(stdout, template, arguments);
    va_end(arguments);
    return written;
}

// sprintf / format 共用的实现：把 vsnprintf 的结果收进一个新 String。
//
// 先量长度再分配：vsnprintf 传 NULL/0 会返回「写出完整结果需要多少字节」，据此一次分配
// 到位，比自己倍增缓冲少一轮拷贝。
//
// 编码错误（返回负值）时给空串而不是 panic：调用方拿到的一定是合法 String，和 printf
// 「出错返回负数」的宽松约定保持一致的风格。
static void tap_format_into(String *out, const char *format, va_list arguments) {
    if (!format) {
        *out = tap_allocate_string_copy("", 0);
        return;
    }

    va_list measure;
    va_copy(measure, arguments);
    int length = vsnprintf(NULL, 0, format, measure);
    va_end(measure);
    if (length < 0) {
        *out = tap_allocate_string_copy("", 0);
        return;
    }

    char *buffer = (char *)malloc((size_t)length + 1);
    if (!buffer) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    vsnprintf(buffer, (size_t)length + 1, format, arguments);

    *out = tap_allocate_string_copy(buffer, (size_t)length);
    free(buffer);
}

// 把 C 风格格式串的格式化结果写进一个新字符串并返回，语义和 __tap_printf 一致，
// 只是不输出到流。收的是调用方原写的 `%d` / `%s`。
void __tap_sprintf(String *out, const char *format, ...) {
    if (!out) return;
    va_list arguments;
    va_start(arguments, format);
    tap_format_into(out, format, arguments);
    va_end(arguments);
}

// 同上，但收的是编译器改写过的模板（`{}` 已换成 `%s`、实参已转成 String）。
//
// 和 __tap_sprintf 分成两个入口而不是共用：语义不同 —— 一个吃 C 格式串、一个吃 `{}` 模板。
// 现在实现一样，将来 format 要做转义策略调整（比如 `{}` 里支持简短格式说明符）只动这边，
// 不影响 sprintf。Prelude 的 print / std.io 的 printf 也是这么分的。
void __tap_format(String *out, const char *template, ...) {
    if (!out) return;
    va_list arguments;
    va_start(arguments, template);
    tap_format_into(out, template, arguments);
    va_end(arguments);
}

// 格式化输出到标准错误，格式串语义和 printf 完全一致（内部是 vfprintf(stderr, ...)）。
// 返回写出的字符数，出错时为负数。
//
// 单独放在 Runtime 而不是让 tap 侧直接绑 libc 的 fprintf：stderr 是 libc 的 FILE* 全局量，
// tap 里拿不到；而 tap 的变参转发要求「一句纯转发、实参正好是具名形参」，没法在中间插一个
// 取流句柄的调用。这里把流固定在 Runtime 侧，tap 侧就只剩一句干净的转发。
//
// stderr 按 C 标准默认不带全缓冲，所以不需要额外 flush。
int32_t __tap_eprintf(const char *format, ...) {
    if (!format) return -1;
    va_list arguments;
    va_start(arguments, format);
    int written = vfprintf(stderr, format, arguments);
    va_end(arguments);
    return written;
}

// ---------------------------------------------------------------------------
// 目录遍历
//
// 打开时把条目名一次性读进内存并排序：readdir 的顺序是未定义的，排序之后调用方
// 拿到的结果才稳定（包管理这类工具要靠它做可复现的输出）。
// 句柄就是下面这个结构体，通过不透明指针传给 tap 侧。
// ---------------------------------------------------------------------------

typedef struct {
    char **names;
    int32_t count;
    int32_t index;
} TapDirectory;

static int compare_directory_names(const void *left, const void *right) {
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

// 释放目录句柄。keep_names 为真时保留条目名本身：它们已经通过 __tap_dir_next
// 交给了 tap 侧（可能被存进 Vec），释放会让调用方拿到悬空指针。
// 和 tap 其他 Runtime 字符串一样，这些名字活到进程结束。
static void free_directory(TapDirectory *directory, int keep_names) {
    if (!directory) return;
    if (!keep_names) {
        for (int32_t index = 0; index < directory->count; index++) {
            free(directory->names[index]);
        }
    }
    free(directory->names);
    free(directory);
}

static int directory_append(
    TapDirectory *directory, int32_t *capacity, const char *name) {
    if (directory->count == *capacity) {
        int32_t next = (*capacity) * 2;
        char **grown = realloc(directory->names, sizeof(char *) * (size_t)next);
        if (!grown) return -1;
        directory->names = grown;
        *capacity = next;
    }

    size_t length = strlen(name);
    char *copy = malloc(length + 1);
    if (!copy) return -1;
    memcpy(copy, name, length + 1);
    directory->names[directory->count++] = copy;
    return 0;
}

// 打开目录准备遍历；失败返回 NULL。条目里不含 "." 和 ".."。
void *__tap_dir_open(const String *path) {
    TapDirectory *directory = calloc(1, sizeof(TapDirectory));
    if (!directory) return NULL;

    int32_t capacity = 8;
    directory->names = malloc(sizeof(char *) * (size_t)capacity);
    if (!directory->names) {
        free(directory);
        return NULL;
    }

#ifdef _WIN32
    wchar_t *directory_path = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!directory_path) {
        free_directory(directory, 0);
        return NULL;
    }
    size_t wide_length = wcslen(directory_path);
    // 末尾已经带分隔符时不再补一个，否则会拼出 "...\\*" 这种双分隔符。
    int needs_separator = wide_length == 0 ||
        (directory_path[wide_length - 1] != L'\\' &&
         directory_path[wide_length - 1] != L'/');
    wchar_t *pattern = malloc(sizeof(wchar_t) * (wide_length + 3));
    if (!pattern) {
        free(directory_path);
        free_directory(directory, 0);
        return NULL;
    }
    memcpy(pattern, directory_path, sizeof(wchar_t) * wide_length);
    free(directory_path);
    if (needs_separator) pattern[wide_length++] = L'\\';
    pattern[wide_length++] = L'*';
    pattern[wide_length] = L'\0';

    WIN32_FIND_DATAW entry;
    HANDLE handle = FindFirstFileW(pattern, &entry);
    free(pattern);
    if (handle == INVALID_HANDLE_VALUE) {
        free_directory(directory, 0);
        return NULL;
    }
    do {
        if (wcscmp(entry.cFileName, L".") == 0 ||
            wcscmp(entry.cFileName, L"..") == 0) {
            continue;
        }
        String name = tap_string_from_wide(
            entry.cFileName, wcslen(entry.cFileName));
        if (name.length == 0 ||
            directory_append(directory, &capacity, name.data) != 0) {
            FindClose(handle);
            free_directory(directory, 0);
            return NULL;
        }
    } while (FindNextFileW(handle, &entry));
    FindClose(handle);
#else
    const char *path_data = require_c_string(*path, "directory path");
    if (!path_data) {
        free_directory(directory, 0);
        return NULL;
    }
    DIR *handle = opendir(path_data);
    if (!handle) {
        free_directory(directory, 0);
        return NULL;
    }
    struct dirent *entry;
    while ((entry = readdir(handle)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (directory_append(directory, &capacity, entry->d_name) != 0) {
            closedir(handle);
            free_directory(directory, 0);
            return NULL;
        }
    }
    closedir(handle);
#endif

    if (directory->count > 1) {
        qsort(directory->names, (size_t)directory->count, sizeof(char *),
              compare_directory_names);
    }
    tap_live_directories++;
    return directory;
}

// 取下一条目名；已到末尾返回空字符串。名字由 Runtime 持有，调用方不要释放。
void __tap_dir_next(String *out, void *handle) {
    TapDirectory *directory = (TapDirectory *)handle;
    if (!directory || directory->index >= directory->count) {
        *out = empty_string();
        return;
    }
    *out = string_from_c(directory->names[directory->index++]);
}

// 句柄是否有效。tap 没有空指针字面量，有效性只能由 Runtime 判断。
int32_t __tap_dir_is_open(void *handle) {
    return handle != NULL ? 1 : 0;
}

// 关闭目录句柄并释放条目名；成功返回 0。
int32_t __tap_dir_close(void *handle) {
    if (!handle) return -1;
    if (tap_live_directories > 0) tap_live_directories--;
    free_directory((TapDirectory *)handle, 1);
    return 0;
}

// path 是不是目录；不存在或不是目录都返回 0。
int32_t __tap_path_is_directory(const String *path) {
#ifdef _WIN32
    wchar_t *wide = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide) return 0;
    DWORD attributes = GetFileAttributesW(wide);
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) return 0;
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0;
#else
    const char *path_data = require_c_string(*path, "path");
    if (!path_data) return 0;
    struct stat info;
    if (stat(path_data, &info) != 0) return 0;
    return S_ISDIR(info.st_mode) ? 1 : 0;
#endif
}

// 建符号链接：link_path 指向 target。成功返回 0。
// Windows 上需要管理员权限或开启开发者模式，失败时调用方应回退到复制。
int32_t __tap_symlink(const String *target, const String *link_path) {
#ifdef _WIN32
    wchar_t *wide_target = tap_wide_from_utf8(
        target->data ? target->data : "", (size_t)target->length);
    wchar_t *wide_link = tap_wide_from_utf8(
        link_path->data ? link_path->data : "", (size_t)link_path->length);
    if (!wide_target || !wide_link) {
        free(wide_target);
        free(wide_link);
        return -1;
    }
    // Windows 的参数顺序和 POSIX 相反，目录链接还要额外标志。
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    DWORD attributes = GetFileAttributesW(wide_target);
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    }
    int32_t result = CreateSymbolicLinkW(wide_link, wide_target, flags) ? 0 : -1;
    // 老系统不认 ALLOW_UNPRIVILEGED_CREATE，退回不带该标志再试一次。
    if (result != 0) {
        result = CreateSymbolicLinkW(
            wide_link, wide_target,
            flags & ~SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) ? 0 : -1;
    }
    free(wide_target);
    free(wide_link);
    return result;
#else
    const char *target_data = require_c_string(*target, "symlink target");
    const char *link_data = require_c_string(*link_path, "symlink path");
    if (!target_data || !link_data) return -1;
    return symlink(target_data, link_data) == 0 ? 0 : -1;
#endif
}

// 建目录（已存在且确实是目录算成功）。成功返回 0。
//
// EEXIST 不能直接当成功：同名路径可能是普通文件，那种情况下 make_dir 必须报 -1，
// 否则 make_dir_all 会在「文件挡住目录」的地方假装成功。判据是再 stat 一次看类型。
int32_t __tap_make_directory(const String *path) {
#ifdef _WIN32
    wchar_t *wide = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide) return -1;
    int created = _wmkdir(wide);
    if (created == 0) {
        free(wide);
        return 0;
    }
    int32_t result = -1;
    if (errno == EEXIST) {
        DWORD attributes = GetFileAttributesW(wide);
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            result = 0;
        }
    }
    free(wide);
    return result;
#else
    const char *path_data = require_c_string(*path, "directory path");
    if (!path_data) return -1;
    if (mkdir(path_data, 0755) == 0) return 0;
    if (errno != EEXIST) return -1;
    struct stat info;
    if (stat(path_data, &info) != 0) return -1;
    return S_ISDIR(info.st_mode) ? 0 : -1;
#endif
}

// path 是不是符号链接或等价物（Windows 的目录联接也是重解析点），不跟随链接本身。
// 不存在返回 0。
//
// 存在的理由是递归删除：is_dir 走的是 stat、会跟随链接，删目录树时若不先问一句，
// 一个指向别处的链接就会把链接目标里的文件全删掉。
int32_t __tap_path_is_symlink(const String *path) {
#ifdef _WIN32
    wchar_t *wide = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide) return 0;
    DWORD attributes = GetFileAttributesW(wide);
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) return 0;
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ? 1 : 0;
#else
    const char *path_data = require_c_string(*path, "path");
    if (!path_data) return 0;
    struct stat info;
    if (lstat(path_data, &info) != 0) return 0;
    return S_ISLNK(info.st_mode) ? 1 : 0;
#endif
}

// 去掉只读属性，方便调用方递归删除目录树。成功返回 0。
//
// 存在的理由很具体：Git for Windows 会把松散对象（.git/objects/**）设成只读，
// 于是删一个 clone 会在中途报「拒绝访问」，`tapm` 清理旧依赖就卡在这里。
// POSIX 侧对应的动作是给所有者加写位。
int32_t __tap_make_writable(const String *path) {
#ifdef _WIN32
    wchar_t *wide = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide) return -1;
    DWORD attributes = GetFileAttributesW(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        free(wide);
        return -1;
    }
    int32_t result = 0;
    if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        result = SetFileAttributesW(wide, attributes & ~FILE_ATTRIBUTE_READONLY)
                     ? 0 : -1;
    }
    free(wide);
    return result;
#else
    const char *path_data = require_c_string(*path, "path");
    if (!path_data) return -1;
    struct stat info;
    if (stat(path_data, &info) != 0) return -1;
    // 只在缺少写位时才改，避免无谓地把 setuid / 执行位一起改掉。
    if ((info.st_mode & S_IWUSR) != 0) return 0;
    return chmod(path_data, info.st_mode | S_IWUSR) == 0 ? 0 : -1;
#endif
}

// 删除一个条目：文件用 remove，空目录也能删掉。成功返回 0。
int32_t __tap_remove_entry(const String *path) {
#ifdef _WIN32
    wchar_t *wide = tap_wide_from_utf8(
        path->data ? path->data : "", (size_t)path->length);
    if (!wide) return -1;
    if (RemoveDirectoryW(wide)) {
        free(wide);
        return 0;
    }
    int result = _wremove(wide);
    free(wide);
    return result == 0 ? 0 : -1;
#else
    const char *path_data = require_c_string(*path, "path");
    if (!path_data) return -1;
    return remove(path_data) == 0 ? 0 : -1;
#endif
}

// 打印错误信息并以状态 1 终止程序，用于调用方无法合理恢复的情况。
// 前缀用 `panic: ` 和编译期诊断的 `error: ` 区分开。
// 函数不会返回；返回值只是为了让 tap 侧能把它当普通调用使用。
int32_t __tap_panic(const String *message) {
    fprintf(stderr, "panic: %.*s\n",
            message->length > INT_MAX ? INT_MAX : (int)message->length,
            message->data ? message->data : "(no message)");
    exit(1);
    return 0;
}

// 以调用方给的状态码终止程序。和 __tap_panic 的区别是这里不打印任何东西，
// 退出码也由调用方决定。走 libc 的 exit，所以标准库缓冲区会被正常刷新——
// 用 _exit 的话已经写进缓冲区但还没落盘的输出会丢。
// 函数不会返回；返回值只是为了让 tap 侧能把它当普通调用使用。
int32_t __tap_exit(int32_t code) {
    exit((int)code);
    return 0;
}

// 当前平台：0 = POSIX（含 Cygwin），1 = Windows。
// tap 源码没有条件编译，需要区分平台的调用方只能问 Runtime。
int32_t __tap_platform(void) {
#ifdef _WIN32
    return 1;
#else
    return 0;
#endif
}

// ---------------------------------------------------------------------------
// TCP 套接字（IPv4）
//
// 这一层存在的唯一理由是跨平台：POSIX 直接把 int fd 交给 libc 的 BSD socket；
// Windows 的 winsock 必须先 WSAStartup、句柄是 64 位 SOCKET、关闭要用 closesocket。
// tap 没有条件编译，所以平台差异只能落在这里。
//
// 句柄统一成 int64：POSIX 的 fd 原样放进去（负值即无效），Windows 的 SOCKET 也是
// 小整数，而 INVALID_SOCKET 恰好等于 -1，所以「负值 = 无效」两边都成立。

#ifdef _WIN32
// winsock 必须先初始化。惰性做一次，避免给不用网络的程序加启动开销。
static int winsock_ready = 0;

static int ensure_winsock(void) {
    if (winsock_ready) return 0;
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return -1;
    winsock_ready = 1;
    return 0;
}

// Windows 的 recv / send 长度参数是 int，超长时截断到 INT32_MAX。
static int clamp_length(uint64_t length) {
    return length > (uint64_t)INT32_MAX ? INT32_MAX : (int)length;
}
#endif

int64_t __tap_socket_create(void) {
#ifdef _WIN32
    if (ensure_winsock() != 0) return -1;
    SOCKET handle = socket(AF_INET, SOCK_STREAM, 0);
    if (handle == INVALID_SOCKET) return -1;
    tap_live_sockets++;
    return (int64_t)handle;
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    tap_live_sockets++;
    return (int64_t)fd;
#endif
}

int32_t __tap_socket_bind(int64_t handle, const uint8_t *address, uint32_t length) {
    if (handle < 0 || !address) return -1;
#ifdef _WIN32
    return bind((SOCKET)handle, (const struct sockaddr *)address, (int)length) == 0 ? 0 : -1;
#else
    return bind((int)handle, (const struct sockaddr *)address, (socklen_t)length) == 0 ? 0 : -1;
#endif
}

int32_t __tap_socket_listen(int64_t handle, int32_t backlog) {
    if (handle < 0) return -1;
#ifdef _WIN32
    return listen((SOCKET)handle, backlog) == 0 ? 0 : -1;
#else
    return listen((int)handle, backlog) == 0 ? 0 : -1;
#endif
}

int64_t __tap_socket_accept(int64_t handle) {
    if (handle < 0) return -1;
#ifdef _WIN32
    SOCKET peer = accept((SOCKET)handle, NULL, NULL);
    return peer == INVALID_SOCKET ? -1 : (int64_t)peer;
#else
    int fd = accept((int)handle, NULL, NULL);
    return fd < 0 ? -1 : (int64_t)fd;
#endif
}

int32_t __tap_socket_connect(int64_t handle, const uint8_t *address, uint32_t length) {
    if (handle < 0 || !address) return -1;
#ifdef _WIN32
    return connect((SOCKET)handle, (const struct sockaddr *)address, (int)length) == 0 ? 0 : -1;
#else
    return connect((int)handle, (const struct sockaddr *)address, (socklen_t)length) == 0 ? 0 : -1;
#endif
}

int32_t __tap_socket_getsockname(int64_t handle, uint8_t *address, uint32_t *length) {
    if (handle < 0 || !address || !length) return -1;
#ifdef _WIN32
    int native_length = (int)*length;
    if (getsockname((SOCKET)handle, (struct sockaddr *)address, &native_length) != 0) return -1;
    *length = (uint32_t)native_length;
    return 0;
#else
    socklen_t native_length = (socklen_t)*length;
    if (getsockname((int)handle, (struct sockaddr *)address, &native_length) != 0) return -1;
    *length = (uint32_t)native_length;
    return 0;
#endif
}

int64_t __tap_socket_recv(int64_t handle, uint8_t *buffer, uint64_t length) {
    if (handle < 0 || !buffer) return -1;
#ifdef _WIN32
    int received = recv((SOCKET)handle, (char *)buffer, clamp_length(length), 0);
    return received < 0 ? -1 : (int64_t)received;
#else
    ssize_t received = recv((int)handle, buffer, (size_t)length, 0);
    return received < 0 ? -1 : (int64_t)received;
#endif
}

int64_t __tap_socket_send(int64_t handle, const uint8_t *buffer, uint64_t length) {
    if (handle < 0 || !buffer) return -1;
#ifdef _WIN32
    int sent = send((SOCKET)handle, (const char *)buffer, clamp_length(length), 0);
    return sent < 0 ? -1 : (int64_t)sent;
#else
    ssize_t sent = send((int)handle, buffer, (size_t)length, 0);
    return sent < 0 ? -1 : (int64_t)sent;
#endif
}

// 发送字符串的全部字节（不含结尾 NUL）；返回实际发出的字节数，失败返回 -1。
int64_t __tap_socket_send_text(int64_t handle, const String *data) {
    if (handle < 0 || !data->data) return -1;
    return __tap_socket_send(handle, (const uint8_t *)data->data, data->length);
}

int32_t __tap_socket_close(int64_t handle) {
    if (handle < 0) return -1;
    if (tap_live_sockets > 0) tap_live_sockets--;
#ifdef _WIN32
    return closesocket((SOCKET)handle) == 0 ? 0 : -1;
#else
    return close((int)handle) == 0 ? 0 : -1;
#endif
}

// ---------------------------------------------------------------------------
// Windows（非 MSVC）下的 128 位整数除法 / 取模运行时助手
// ---------------------------------------------------------------------------
// 背景：tap 的 i128/u128 除法在 IR 层是 `sdiv i128` / `udiv i128`，LLVM 的 x86-64
// 后端会把它降级成对 `__divti3` / `__udivti3` / `__modti3` / `__umodti3` 的 libcall。
// 这和 clang 自己编译 C 的 `__int128 a / b` 生成的调用**完全一致**（都用 LLVM 的
// Win64 libcall 约定：i128 实参按 byval 指针传、返回值走 XMM0），所以 tap 侧无需改。
//
// 问题在这个 libcall 约定只和 compiler-rt 匹配，不和 libgcc 匹配：
//   - MSVC：run.c 用 clang-cl + `-rtlib=compiler-rt` 链接，拿到约定一致的
//     compiler-rt 版本，正常。
//   - Cygwin：clang 自动链的是 Cygwin libgcc 的 `__divti3`（GCC 约定），和上面那套
//     按指针传参 / XMM0 返回对不上 → 一旦程序做 i128 除法就崩（段错误、且崩在第一次
//     输出之前，因为除法在 print 之前求值）。回归点：tests/run-pass/operators/
//     mixed_signedness.tp 是唯一做 i128 除法的用例，所以只有它红。
//
// 修法：在本 Runtime 里自带这四个助手。生成的 .o 引用 __divti3 时，链接器优先从
// 本 Runtime 的静态库取到我们这份，盖过 libgcc 里约定可能不符的那份。
//
// 算法：恢复余数法（restoring division），逐位从高到低，只用常量移位和加减比较，
// 不触发任何二次 libcall。正确性已在 macOS 上和原生 `__int128 /`、`%` 对拍
// ~220 万随机 + 边界用例，0 失败（算法是纯 C、与目标平台无关）。
//
// 守卫：Windows 且非 MSVC 全编译（MinGW 的 gcc / clang），**外加 Cygwin**。
// 注意 Cygwin 的编译器不定义 _WIN32（只定义 __CYGWIN__），所以它得单独列出来 ——
// 少了这一条，Cygwin 上就只能用 libgcc 里那份 GCC 约定的 __divti3，一做 i128
// 除法就崩（回归点 tests/run-pass/operators/mixed_signedness.tp）。
// 以前只在 clang 下编译，是为了让 MinGW+gcc 继续用 libgcc 里那份；现在链接侧改成
// 优先走 ld.lld 且不再依赖 libgcc，必须由本 Runtime 自给自足，否则 i128 除法直接
// 报 undefined symbol。
//   - MSVC 的 clang-cl：不编译，继续走 compiler-rt（本来就正常，不添乱）。
//   - macOS / Linux：不编译，行为零变化。
#if (defined(_WIN32) && !defined(_MSC_VER)) || defined(__CYGWIN__)

typedef unsigned __int128 tap_u128;
typedef __int128 tap_i128;

// 无符号 128/128 恢复余数除法；除零返回 0（tap 的除法守卫会在调用前拦下并退出，
// 这里返回 0 只是防御性兜底，避免死循环）。
static tap_u128 tap_udivti3(tap_u128 a, tap_u128 b) {
    tap_u128 quotient = 0;
    tap_u128 remainder = 0;
    if (b == 0) return 0;
    for (int i = 0; i < 128; i++) {
        remainder = (remainder << 1) | (a >> 127); // 把 a 当前最高位移进余数
        a <<= 1;
        quotient <<= 1;
        if (remainder >= b) {
            remainder -= b;
            quotient |= 1;
        }
    }
    return quotient;
}

static tap_u128 tap_umodti3(tap_u128 a, tap_u128 b) {
    tap_u128 remainder = 0;
    if (b == 0) return 0;
    for (int i = 0; i < 128; i++) {
        remainder = (remainder << 1) | (a >> 127);
        a <<= 1;
        if (remainder >= b) remainder -= b;
    }
    return remainder;
}

// 取 i128 的绝对值（按无符号位模式）。INT128_MIN 也能正确处理（不减一溢出）。
static tap_u128 tap_i128_abs(tap_i128 value) {
    if (value < 0) return (tap_u128)(-(value + 1)) + 1;
    return (tap_u128)value;
}

unsigned __int128 __udivti3(unsigned __int128 a, unsigned __int128 b) {
    return tap_udivti3(a, b);
}

unsigned __int128 __umodti3(unsigned __int128 a, unsigned __int128 b) {
    return tap_umodti3(a, b);
}

__int128 __divti3(__int128 a, __int128 b) {
    int negative = 0;
    if (a < 0) negative ^= 1;
    if (b < 0) negative ^= 1;
    tap_u128 quotient = tap_udivti3(tap_i128_abs(a), tap_i128_abs(b));
    __int128 result = (__int128)quotient;
    return negative ? -result : result;
}

__int128 __modti3(__int128 a, __int128 b) {
    int negative = 0;
    if (a < 0) negative = 1; // C 语义：余数符号跟随被除数
    tap_u128 remainder = tap_umodti3(tap_i128_abs(a), tap_i128_abs(b));
    __int128 result = (__int128)remainder;
    return negative ? -result : result;
}

#endif // defined(_WIN32) && !defined(_MSC_VER)

// ---------------------------------------------------------------------------
// Windows（MinGW）下原本由 libgcc 提供的两个符号
// ---------------------------------------------------------------------------
// tap 的链接侧优先用 LLVM 自带的 ld.lld，并且**不再链接 libgcc** —— 这样只装了
// LLVM、没装 GCC 的机器也能把 .tp 编成可执行文件。代价是 libgcc 里那两个被引用的
// 符号必须由本 Runtime 提供：
//
//   __main          MinGW 的 crt2.o 无条件引用它（GCC 那边它在 libgcc 里，作用是跑
//                   C++ 静态构造函数）。tap 不生成任何构造函数，空实现即可。
//   ___chkstk_ms    栈帧超过 4 KB 的函数由 LLVM 插入调用，逐页触碰栈页以便 Windows
//                   提交新页。除了 tap 自己的大栈帧，libmingw32.a 的 pseudo-reloc.o
//                   也无条件引用它，所以哪怕程序很小也躲不掉。
//
// Cygwin 排除在外：它仍然经 clang 驱动链接，libgcc 一直在，这两个符号本来就有，
// 没必要去动一条在这里测不到的路径。
#if defined(_WIN32) && !defined(_MSC_VER) && !defined(__CYGWIN__)

void __main(void) {
    // tap 没有静态构造函数，无需运行任何东西。
}

#if defined(__x86_64__)
// 约定：进入时 RAX = 需要分配的字节数，函数负责把 RSP 调整好再返回。
// 逐页用 `orq $0,(%rcx)` 触碰，跳过的那一页会被 Windows 的栈增长机制提交。
// 必须写成文件作用域的汇编：放在函数体里编译器会自己插栈帧调整，语义就乱了。
__asm__(
    ".text\n"
    ".globl ___chkstk_ms\n"
    ".def ___chkstk_ms; .scl 2; .type 32; .endef\n"
    "___chkstk_ms:\n"
    "    push %rcx\n"
    "    push %rax\n"
    "    cmp $0x1000, %rax\n"
    "    lea 24(%rsp), %rcx\n"
    "    jb 2f\n"
    "1:  sub $0x1000, %rcx\n"
    "    orq $0, (%rcx)\n"
    "    sub $0x1000, %rax\n"
    "    cmp $0x1000, %rax\n"
    "    ja 1b\n"
    "2:  sub %rax, %rcx\n"
    "    orq $0, (%rcx)\n"
    "    pop %rax\n"
    "    pop %rcx\n"
    "    ret\n");
#endif // defined(__x86_64__)

#endif // defined(_WIN32) && !defined(_MSC_VER)
