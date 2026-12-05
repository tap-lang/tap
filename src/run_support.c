#include "run_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// 复制字符串。用自己的一份而不是 strdup：MSVC 下 strdup 是弃用符号，
// 要么带 _CRT_SECURE_NO_WARNINGS，要么换名，不值得为这个引入平台分支。
char *duplicate_string(const char *text) {
    size_t length = strlen(text) + 1;
    char *copy = malloc(length);
    if (!copy) return NULL;
    memcpy(copy, text, length);
    return copy;
}

// 判断 Runtime 候选文件是否存在且可读。
int runtime_file_exists(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    fclose(file);
    return 1;
}

// 拼接一个 Runtime 候选路径，只有文件存在时才写入输出缓冲区。
int find_runtime_file(
    char *output, size_t output_size, const char *directory, const char *filename) {
    int length = snprintf(output, output_size, "%s/%s", directory, filename);
    if (length < 0 || (size_t)length >= output_size || !runtime_file_exists(output)) {
        output[0] = '\0';
        return 0;
    }
    return 1;
}

// 根据临时目录生成 IR、目标文件和可执行文件路径。
static int build_temp_paths(TempWorkspace *workspace, const char *separator) {
    int ir_length = snprintf(workspace->ir_file, sizeof(workspace->ir_file),
                             "%s%sprogram.ll", workspace->directory, separator);
    int object_length = snprintf(workspace->object_file, sizeof(workspace->object_file),
                                 "%s%sprogram.o", workspace->directory, separator);
#ifdef _WIN32
    const char *executable_name = "program.exe";
#else
    const char *executable_name = "program";
#endif
    int executable_length = snprintf(workspace->executable_file,
        sizeof(workspace->executable_file), "%s%s%s", workspace->directory,
        separator, executable_name);

    if (ir_length < 0 || (size_t)ir_length >= sizeof(workspace->ir_file) ||
        object_length < 0 || (size_t)object_length >= sizeof(workspace->object_file) ||
        executable_length < 0 ||
            (size_t)executable_length >= sizeof(workspace->executable_file)) {
        fprintf(stderr, "temporary file path is too long\n"); // 中文：临时文件路径过长
        return 1;
    }
    return 0;
}

// 创建一次编译/运行使用的临时工作目录。
int create_temp_workspace(TempWorkspace *workspace) {
    memset(workspace, 0, sizeof(*workspace));

#ifdef _WIN32
    char temp_path[RUN_PATH_MAX];
    DWORD path_length = GetTempPathA(sizeof(temp_path), temp_path);
    if (path_length == 0) {
        fprintf(stderr, "failed to resolve temporary directory: Windows error %lu\n",
                (unsigned long)GetLastError());
        return 1;
    }
    if (path_length >= sizeof(temp_path)) {
        fprintf(stderr, "temporary directory path is too long\n");
        return 1;
    }

    // CreateDirectory 是原子的。这样能避开 GetTempFileName + DeleteFile 的竞态：
    // 多个编译器进程同时创建临时目录时，后者不会抢到同一个路径。
    DWORD process_id = GetCurrentProcessId();
    ULONGLONG timestamp = GetTickCount64();
    DWORD create_error = ERROR_ALREADY_EXISTS;
    int directory_created = 0;
    for (unsigned int attempt = 0; attempt < 128; attempt++) {
        int name_length = snprintf(
            workspace->directory, sizeof(workspace->directory),
            "%stap-%lu-%llu-%u", temp_path, (unsigned long)process_id,
            (unsigned long long)timestamp, attempt);
        if (name_length < 0 || (size_t)name_length >= sizeof(workspace->directory)) {
            fprintf(stderr, "temporary directory path is too long\n");
            workspace->directory[0] = '\0';
            return 1;
        }
        if (CreateDirectoryA(workspace->directory, NULL)) {
            directory_created = 1;
            break;
        }
        create_error = GetLastError();
        if (create_error != ERROR_ALREADY_EXISTS && create_error != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (!directory_created) {
        fprintf(stderr, "failed to create temporary directory: Windows error %lu\n",
                (unsigned long)create_error);
        workspace->directory[0] = '\0';
        return 1;
    }
    if (build_temp_paths(workspace, "\\") != 0) {
        RemoveDirectoryA(workspace->directory);
        return 1;
    }
#else
    const char *temp_root = getenv("TMPDIR");
    if (!temp_root || !*temp_root) temp_root = "/tmp";

    const char *separator = temp_root[strlen(temp_root) - 1] == '/' ? "" : "/";
    int path_length = snprintf(workspace->directory, sizeof(workspace->directory),
                               "%s%stap-XXXXXX", temp_root, separator);
    if (path_length < 0 || (size_t)path_length >= sizeof(workspace->directory) ||
        !mkdtemp(workspace->directory)) {
        fprintf(stderr, "failed to create temporary directory: %s\n", strerror(errno)); // 中文：创建临时目录失败
        workspace->directory[0] = '\0';
        return 1;
    }
    if (build_temp_paths(workspace, "/") != 0) {
        rmdir(workspace->directory);
        workspace->directory[0] = '\0';
        return 1;
    }
#endif

    return 0;
}

// 删除单个临时文件；文件不存在视为成功。
static int remove_temp_file(const char *path) {
    if (!path[0] || remove(path) == 0 || errno == ENOENT) return 0;
    fprintf(stderr, "failed to delete temporary file: %s: %s\n", path, strerror(errno)); // 中文：删除临时文件失败
    return 1;
}

// 清理临时工作目录和其中的中间产物。
int cleanup_temp_workspace(TempWorkspace *workspace) {
    // `-v` 下保留中间产物：回显出来的链接命令里带着目标文件路径，删掉之后
    // 那条命令就没法照着跑一遍了 —— 而照着跑一遍正是 `-v` 的主要用途。
    if (verbose_commands) {
        fprintf(stderr, "tap: keeping temporary files in %s\n", workspace->directory);
        return 0;
    }

    int result = 0;
    result |= remove_temp_file(workspace->ir_file);
    result |= remove_temp_file(workspace->object_file);
    result |= remove_temp_file(workspace->executable_file);

    if (workspace->directory[0]) {
#ifdef _WIN32
        if (!RemoveDirectoryA(workspace->directory)) {
            fprintf(stderr, "failed to delete temporary directory: %s\n", workspace->directory); // 中文：删除临时目录失败
            result = 1;
        }
#else
        if (rmdir(workspace->directory) != 0 && errno != ENOENT) {
            fprintf(stderr, "failed to delete temporary directory: %s: %s\n", // 中文：删除临时目录失败
                    workspace->directory, strerror(errno));
            result = 1;
        }
#endif
    }
    return result;
}

#ifdef _WIN32
// 按 MSVC 运行库的解析规则给一个参数加引号。
//
// 规则和 CommandLineToArgv 的逆运算一致：反斜杠只有在引号前才需要成对加倍，
// 参数结尾的反斜杠要翻倍后再补收尾引号。
static char *quote_windows_argument(const char *argument) {
    size_t argument_length = strlen(argument);
    if (argument_length > (((size_t)-1) - 3) / 2) return NULL;

    char *quoted = malloc(argument_length * 2 + 3);
    if (!quoted) return NULL;

    char *output = quoted;
    const char *cursor = argument;
    *output++ = '"';
    while (*cursor) {
        size_t backslash_count = 0;
        while (*cursor == '\\') {
            backslash_count++;
            cursor++;
        }

        if (*cursor == '"') {
            for (size_t i = 0; i < backslash_count * 2 + 1; i++) *output++ = '\\';
            *output++ = *cursor++;
        } else if (!*cursor) {
            for (size_t i = 0; i < backslash_count * 2; i++) *output++ = '\\';
        } else {
            for (size_t i = 0; i < backslash_count; i++) *output++ = '\\';
            *output++ = *cursor++;
        }
    }
    *output++ = '"';
    *output = '\0';
    return quoted;
}
#endif

// 启动子进程并返回其退出码。
int run_process(char *const argv[]) {
    fflush(NULL);

#ifdef _WIN32
    size_t argument_count = 0;
    while (argv[argument_count]) argument_count++;
    if (argument_count > (((size_t)-1) / sizeof(char *)) - 1) {
        fprintf(stderr, "too many process arguments\n");
        return 1;
    }

    char **quoted_argv = calloc(argument_count + 1, sizeof(char *));
    if (!quoted_argv) {
        fprintf(stderr, "Out of memory\n");
        return 1;
    }
    for (size_t i = 0; i < argument_count; i++) {
        quoted_argv[i] = quote_windows_argument(argv[i]);
        if (!quoted_argv[i]) {
            for (size_t j = 0; j < i; j++) free(quoted_argv[j]);
            free(quoted_argv);
            fprintf(stderr, "Out of memory\n");
            return 1;
        }
    }

    intptr_t result = _spawnvp(
        _P_WAIT, argv[0], (const char *const *)quoted_argv);
    int spawn_error = errno;
    for (size_t i = 0; i < argument_count; i++) free(quoted_argv[i]);
    free(quoted_argv);
    if (result == -1) {
        fprintf(stderr, "failed to start program: %s: %s\n",
                argv[0], strerror(spawn_error)); // 中文：启动程序失败
        return 1;
    }
    return (int)result;
#else
    pid_t pid;
    int spawn_result = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
    if (spawn_result != 0) {
        fprintf(stderr, "failed to start program: %s: %s\n", argv[0], // 中文：启动程序失败
                strerror(spawn_result));
        return 1;
    }

    int status;
    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR) {
            fprintf(stderr, "failed to wait for program: %s\n", strerror(errno)); // 中文：等待程序结束失败
            return 1;
        }
    }

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
#endif
}

// 判断一个参数在 shell 里能不能原样写出来。
//
// 用白名单而不是黑名单：链接命令行里出现的都是路径和选项，除了这几十个字符
// 之外一律加引号。`~` 故意不在白名单里 —— 它在词首会被 shell 展开成家目录。
static int argument_needs_quoting(const char *argument) {
    if (!argument[0]) return 1;
    for (const char *cursor = argument; *cursor; cursor++) {
        unsigned char character = (unsigned char)*cursor;
        if ((character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9')) {
            continue;
        }
        if (strchr("-_./=:+,@%", character)) continue;
        return 1;
    }
    return 0;
}

// 按各自平台的引号规则打印一个参数，让 `-v` 的输出能直接复制粘贴到终端。
static void print_command_argument(const char *argument) {
    if (!argument_needs_quoting(argument)) {
        fputs(argument, stderr);
        return;
    }

#ifdef _WIN32
    char *quoted = quote_windows_argument(argument);
    if (!quoted) {
        fputs(argument, stderr);
        return;
    }
    fputs(quoted, stderr);
    free(quoted);
#else
    fputc('\'', stderr);
    for (const char *cursor = argument; *cursor; cursor++) {
        // POSIX shell 里单引号内部不能出现单引号，只能闭合再拼一个转义过的。
        if (*cursor == '\'') {
            fputs("'\\''", stderr);
        } else {
            fputc(*cursor, stderr);
        }
    }
    fputc('\'', stderr);
#endif
}

// 回显一条实际执行的外部命令，格式 `tap: <标签>: <命令>`。
void print_command_line(const char *label, char *const argv[]) {
    if (!verbose_commands) return;

    fprintf(stderr, "tap: %s:", label);
    for (int i = 0; argv[i]; i++) {
        fputc(' ', stderr);
        print_command_argument(argv[i]);
    }
    fputc('\n', stderr);
}

// path 是不是可直接执行的文件。
int is_executable_file(const char *path) {
#ifdef _WIN32
    return _access(path, 0) == 0;
#else
    return access(path, X_OK) == 0;
#endif
}

// 在 PATH 里找可执行文件；找到返回 1 并把完整路径写进 output。
int find_program_on_path(const char *name, char *output, size_t output_size) {
    const char *path = getenv("PATH");
    if (!path || path[0] == '\0') return 0;

    const char *start = path;
    for (;;) {
        const char *end = strchr(start, PATH_LIST_SEPARATOR);
        size_t length = end ? (size_t)(end - start) : strlen(start);
        if (length > 0) {
            char candidate[RUN_PATH_MAX];
            int written = snprintf(
                candidate, sizeof(candidate), "%.*s/%s", (int)length, start, name);
            if (written > 0 && (size_t)written < sizeof(candidate) &&
                is_executable_file(candidate)) {
                snprintf(output, output_size, "%s", candidate);
                return 1;
            }
        }
        if (!end) return 0;
        start = end + 1;
    }
}