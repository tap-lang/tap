#include "helpers.h"

#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

// ---------------------------------------------------------------------------
// 致命错误恢复点（声明与用法见 helpers.h）
// ---------------------------------------------------------------------------

static jmp_buf *recovery_frame = NULL;

void tap_recovery_install(jmp_buf *frame) { recovery_frame = frame; }

void tap_recovery_remove(void) { recovery_frame = NULL; }

int tap_recovery_active(void) { return recovery_frame != NULL; }

void tap_bail(void) {
    if (recovery_frame) {
        jmp_buf *frame = recovery_frame;
        // 先摘掉再跳：恢复点只能接住一次致命错误，跳回去之后调用方要么装新的，
        // 要么就不再受保护。留着旧指针会让第二次 longjmp 跳进已返回的栈帧。
        recovery_frame = NULL;
        longjmp(*frame, 1);
    }
    exit(1);
}

// 取当前可执行文件的绝对路径，成功返回 1。
//
// 不能用 argv[0]：靠 PATH 调用时它只是裸文件名，realpath 解析不出来，
// 装到 <prefix>/bin 之后编译器就找不到 <prefix>/share/tap/std。
// 只有问操作系统才知道真实位置。
int tap_executable_path(char *buffer, size_t size) {
    if (!buffer || size == 0) return 0;
#ifdef _WIN32
    DWORD length = GetModuleFileNameA(NULL, buffer, (DWORD)size);
    if (length == 0 || (size_t)length >= size) return 0;
    return 1;
#elif defined(__APPLE__)
    uint32_t capacity = (uint32_t)size;
    if (_NSGetExecutablePath(buffer, &capacity) != 0) return 0;
    // 这里可能给出相对路径或带 .. 的路径，再解析一次。
    char resolved[PATH_MAX];
    if (realpath(buffer, resolved)) {
        snprintf(buffer, size, "%s", resolved);
    }
    return 1;
#else
    // Linux 和 Cygwin 都有 /proc/self/exe。
    ssize_t length = readlink("/proc/self/exe", buffer, size - 1);
    if (length <= 0 || (size_t)length >= size - 1) return 0;
    buffer[length] = '\0';
    return 1;
#endif
}

char *get_basename_no_ext(const char *input_file) {
    const char *filename = input_file;
    const char *slash = strrchr(input_file, '/');
    const char *backslash = strrchr(input_file, '\\');
    if (slash || backslash) {
        const char *separator = !slash || (backslash && backslash > slash) ? backslash : slash;
        filename = separator + 1;
    }

    const char *extension = strrchr(filename, '.');
    size_t length = extension && extension != filename
        ? (size_t)(extension - filename)
        : strlen(filename);

    char *name = malloc(length + 1);
    if (!name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return NULL;
    }
    memcpy(name, filename, length);
    name[length] = '\0';
    return name;
}

char *read_source_file(const char *filename) {
    FILE *file = fopen(filename, "r");
    if (!file) {
        fprintf(stderr, "failed to open file: %s\n", filename); // 中文：无法打开文件
        return NULL;
    }

    size_t capacity = 4096;
    size_t length = 0;
    char *buffer = (char *)malloc(capacity + 1);
    if (!buffer) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        fclose(file);
        return NULL;
    }

    for (;;) {
        size_t bytes_read = fread(buffer + length, 1, capacity - length, file);
        length += bytes_read;

        if (length < capacity) break;

        capacity *= 2;
        char *expanded = (char *)realloc(buffer, capacity + 1);
        if (!expanded) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            free(buffer);
            fclose(file);
            return NULL;
        }
        buffer = expanded;
    }

    if (ferror(file)) {
        fprintf(stderr, "failed to read file: %s\n", filename); // 中文：无法读取文件
        free(buffer);
        fclose(file);
        return NULL;
    }

    buffer[length] = '\0';
    fclose(file);
    return buffer;
}

static int decimal_width(int value) {
    int width = 1;
    while (value >= 10) {
        value /= 10;
        width++;
    }
    return width;
}

// 统一输出诊断消息、源码位置，以及错误行上下各三行的代码上下文。
void vprint_diagnostic(FILE *output, const char *level, const char *filename,
                      int line, int column, const char *format, va_list arguments) {
    fprintf(output, "%s: ", level);
    vfprintf(output, format, arguments);
    fprintf(output, "\n");

    // 没有位置信息时不打印 `--> <unknown>:0:0` —— 那比不打印更难看，也没有信息量。
    // 诊断要么给出真实位置，要么只给一句话。
    if (!filename || line <= 0) return;

    fprintf(output, "--> %s:%d:%d\n", filename, line, column);

    char *source_code = read_source_file(filename);
    if (source_code) {
        print_code_line(output, source_code, line, 3);
        free(source_code);
    }
}

void print_diagnostic(FILE *output, const char *level, const char *filename,
                      int line, int column, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vprint_diagnostic(output, level, filename, line, column, format, arguments);
    va_end(arguments);
}

void print_node_diagnostic(FILE *output, const char *level,
                           const ASTNode *node, const char *format, ...) {
    const char *file = node ? node->loc.file : NULL;
    int line = node ? (int)node->loc.line : 0;
    int column = node ? (int)node->loc.column : 0;

    va_list arguments;
    va_start(arguments, format);
    vprint_diagnostic(output, level, file, line, column, format, arguments);
    va_end(arguments);
}

// 把节点上的位置摊平成三个值，省得每个诊断出口各写一遍 `node ? ... : ...`。
static void node_position(const ASTNode *node, const char **file, int *line,
                          int *column) {
    *file = node ? node->loc.file : NULL;
    *line = node ? (int)node->loc.line : 0;
    *column = node ? (int)node->loc.column : 0;
}

void report_error(const ASTNode *node, const char *format, ...) {
    const char *file = NULL;
    int line = 0;
    int column = 0;
    node_position(node, &file, &line, &column);

    va_list arguments;
    va_start(arguments, format);
    vprint_diagnostic(stderr, "error", file, line, column, format, arguments);
    va_end(arguments);

    tap_bail();
}

void report_error_at(const char *filename, int line, int column,
                     const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vprint_diagnostic(stderr, "error", filename, line, column, format, arguments);
    va_end(arguments);

    tap_bail();
}

// 累积诊断的计数器。全局的：一条错误不管来自哪个阶段都算一条。
static int reported_errors = 0;

int tap_error_count(void) { return reported_errors; }

void tap_error_reset(void) { reported_errors = 0; }

void report_error_limit(void) {
    fprintf(stderr, "error: too many errors (%d), stopping now\n",
            TAP_MAX_ERRORS); // 中文：错误太多，停止编译
    tap_bail();
}

// 报一条，然后计数；到上限就终止。返回之后调用方继续检查下一条 ——
// 所以只在「报完还能安全继续」的地方用。
static void count_reported_error(void) {
    reported_errors++;
    if (reported_errors >= TAP_MAX_ERRORS) report_error_limit();
}

void vreport_error_soft(const ASTNode *node, const char *format,
                        va_list arguments) {
    const char *file = NULL;
    int line = 0;
    int column = 0;
    node_position(node, &file, &line, &column);

    vprint_diagnostic(stderr, "error", file, line, column, format, arguments);

    count_reported_error();
}

void vreport_error_at_soft(const char *filename, int line, int column,
                           const char *format, va_list arguments) {
    vprint_diagnostic(stderr, "error", filename, line, column, format, arguments);

    count_reported_error();
}

void report_error_soft(const ASTNode *node, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vreport_error_soft(node, format, arguments);
    va_end(arguments);
}

void report_error_at_soft(const char *filename, int line, int column,
                          const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vreport_error_at_soft(filename, line, column, format, arguments);
    va_end(arguments);
}

// 打印代码当前行以及上下各context_lines行
void print_code_line(FILE *output, const char *source_code, int line, int context_lines) {
    if (!output || !source_code || line < 1 || context_lines < 0) return;

    int start_line = line > context_lines ? line - context_lines : 1;
    int end_line = line + context_lines;
    int line_number_width = decimal_width(end_line);
    int current_line = 1;
    const char *line_start = source_code;

    while (*line_start != '\0' && current_line <= end_line) {
        const char *line_end = strchr(line_start, '\n');
        size_t line_length = line_end
            ? (size_t)(line_end - line_start)
            : strlen(line_start);

        if (current_line >= start_line && current_line <= end_line) {
            fprintf(output, "%s %*d  %.*s\n",
                   current_line == line ? "->" : "  ",
                   line_number_width,
                   current_line,
                   (int)line_length,
                   line_start);
        }

        if (!line_end) break;
        line_start = line_end + 1;
        current_line++;
    }
}
