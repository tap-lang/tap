#include "run_internal.h"
#include "helpers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// Runtime 路径由 main 初始化一次，之后所有输出模式复用。
char runtime_static_path[RUN_PATH_MAX];
char runtime_shared_path[RUN_PATH_MAX];

// tap.exe 自己所在的目录（规范化后），同样只算一次。
// 分发包里连接器、compiler-rt builtins、CRT 导入库都按这个位置摆放，
// 所以链接时要先在这里找，找不到才回头问 PATH 和注册表。
char compiler_install_dir[RUN_PATH_MAX];

// `-v` 的命令回显开关。见 run.h 里的说明。
int verbose_commands = 0;


// 打开 / 关闭 `-v` 的命令回显。命令行解析阶段调用一次，之后整趟编译都按这个值。
void set_verbose_commands(int enabled) {
    verbose_commands = enabled;
}

// 把 LinkOptions 置成空表。调用方不必先 memset，栈上直接声明就能用。
void link_options_init(LinkOptions *options) {
    options->items = NULL;
    options->count = 0;
    options->capacity = 0;
}

// 追加一条链接参数。value 会被复制一份，调用方可以立刻释放自己的字符串。
//
// kind 决定后面怎么展开：库（-l）、搜索目录（-L）、裸参数（-Wl,）三条路。
// 容量不够时按 2 倍扩容，和 LinkArgv 的做法一致。
int link_options_add(LinkOptions *options, LinkArgKind kind, const char *value) {
    if (options->count == options->capacity) {
        int capacity = options->capacity ? options->capacity * 2 : 8;
        LinkArg *items = realloc(options->items, sizeof(LinkArg) * (size_t)capacity);
        if (!items) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            return 1;
        }
        options->items = items;
        options->capacity = capacity;
    }

    char *copy = duplicate_string(value);
    if (!copy) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return 1;
    }

    options->items[options->count].kind = kind;
    options->items[options->count].value = copy;
    options->count++;
    return 0;
}

// 有没有用户指定的链接参数。空表时整趟链接走系统默认清单，各平台的
// push_link_options 都会先问这一句。
int link_options_is_empty(const LinkOptions *options) {
    return !options || options->count == 0;
}

// 释放 LinkOptions 并复位成空表，重复调用是安全的。
void link_options_free(LinkOptions *options) {
    if (!options) return;
    for (int i = 0; i < options->count; i++) free(options->items[i].value);
    free(options->items);
    link_options_init(options);
}

// 解析编译器可执行文件所在目录，兼容构建目录和安装目录布局。
static void compiler_directory(
    const char *compiler_path, char *directory, size_t directory_size) {
    char resolved[RUN_PATH_MAX];
    const char *path = compiler_path;

    // 优先问操作系统要可执行文件位置：靠 PATH 调用时 argv[0] 只是裸名字，
    // realpath 解析不出来，装到 <prefix>/bin 之后就找不到 ../lib。
    if (tap_executable_path(resolved, sizeof(resolved))) {
        path = resolved;
    } else {
#ifdef _WIN32
        if (_fullpath(resolved, compiler_path, sizeof(resolved))) path = resolved;
#else
        if (realpath(compiler_path, resolved)) path = resolved;
#endif
    }

    const char *separator = strrchr(path, '/');
#ifdef _WIN32
    const char *backslash = strrchr(path, '\\');
    if (!separator || (backslash && backslash > separator)) separator = backslash;
#endif
    if (!separator) {
        snprintf(directory, directory_size, ".");
        return;
    }

    size_t length = (size_t)(separator - path);
    if (length >= directory_size) length = directory_size - 1;
    memcpy(directory, path, length);
    directory[length] = '\0';
}

// 缓存 Runtime 静态库和动态库路径，避免后续编译重复扫描文件系统。
void configure_runtime(const char *compiler_path) {
    runtime_static_path[0] = '\0';
    runtime_shared_path[0] = '\0';

    char compiler_dir[RUN_PATH_MAX];
    compiler_directory(compiler_path, compiler_dir, sizeof(compiler_dir));
    snprintf(compiler_install_dir, sizeof(compiler_install_dir), "%s", compiler_dir);
    const char *configured_dir = getenv("TAP_RUNTIME_PATH");
    const char *directories[3] = {
        configured_dir && *configured_dir ? configured_dir : compiler_dir,
        compiler_dir,
        NULL
    };
    char installed_dir[RUN_PATH_MAX];
    snprintf(installed_dir, sizeof(installed_dir), "%s/../lib", compiler_dir);
    directories[2] = installed_dir;

#ifdef _WIN32
    const char *static_names[] = {"libtap_runtime.a", "tap_runtime.lib", NULL};
    const char *shared_names[] = {"tap_runtime.dll", "libtap_runtime.dll", NULL};
#elif defined(__APPLE__)
    const char *static_names[] = {"libtap_runtime.a", NULL};
    const char *shared_names[] = {"libtap_runtime.dylib", NULL};
#elif defined(__CYGWIN__)
    // CMake 在 Cygwin 平台按约定给共享库加 cyg 前缀，产出 cygtap_runtime.dll；
    // Makefile 在继承 Windows_NT 环境变量时会命名成 tap_runtime.dll，
    // 也有旧构建命名成 libtap_runtime.so。三种构建方式的名字都接受。
    const char *static_names[] = {"libtap_runtime.a", NULL};
    const char *shared_names[] = {
        "cygtap_runtime.dll", "tap_runtime.dll", "libtap_runtime.so", NULL
    };
#else
    const char *static_names[] = {"libtap_runtime.a", NULL};
    const char *shared_names[] = {"libtap_runtime.so", NULL};
#endif

    // 按配置目录、开发目录、安装目录的优先级搜索 Runtime。
    for (size_t directory_index = 0; directory_index < 3; directory_index++) {
        const char *directory = directories[directory_index];
        if (!runtime_static_path[0]) {
            for (size_t name_index = 0; static_names[name_index]; name_index++) {
                if (find_runtime_file(runtime_static_path, sizeof(runtime_static_path),
                                      directory, static_names[name_index])) {
                    break;
                }
            }
        }
        if (!runtime_shared_path[0]) {
            for (size_t name_index = 0; shared_names[name_index]; name_index++) {
                if (find_runtime_file(runtime_shared_path, sizeof(runtime_shared_path),
                                      directory, shared_names[name_index])) {
                    break;
                }
            }
        }
    }
}

// 把 `tap new ...` 转发给 tapm。
//
// tap 自己不实现脚手架——那是包管理器的活，模板也只该有一份（在 tapm 里）。
// 这里只做转发：参数原样透传、退出码原样返回，所以 `tap new demo` 和
// `tapm new demo` 完全等价。
//
// tapm 是独立安装的二进制，没装是最可能的失败，所以提前把查找做完，好给出
// 「装什么、放哪」这种能照着做的提示，而不是一句看不出所以然的 spawn 失败。
int run_tapm(const char *compiler_path, int forwarded_argc, char **forwarded_argv) {
    char program[RUN_PATH_MAX];
    program[0] = '\0';

    // 先看编译器自己旁边：安装布局下两个可执行文件都在 <prefix>/bin。
    char directory[RUN_PATH_MAX];
    directory[0] = '\0';
    compiler_directory(compiler_path, directory, sizeof(directory));
    if (directory[0]) {
        char beside[RUN_PATH_MAX];
        int written = snprintf(
            beside, sizeof(beside), "%s/%s", directory, TAPM_PROGRAM_NAME);
        if (written > 0 && (size_t)written < sizeof(beside) &&
            is_executable_file(beside)) {
            snprintf(program, sizeof(program), "%s", beside);
        }
    }

    // 再看 PATH。
    if (!program[0]) {
        find_program_on_path(TAPM_PROGRAM_NAME, program, sizeof(program));
    }

    if (!program[0]) {
        fprintf(stderr,
            "error: cannot find `%s`; `tap new` is provided by the tapm package manager\n", // 中文：找不到 tapm
            TAPM_PROGRAM_NAME);
        fprintf(stderr,
            "install tapm and put it on PATH, or run `tapm new` directly\n"); // 中文：装上 tapm 并放进 PATH
        return 1;
    }

    char **argv = malloc(sizeof(char *) * ((size_t)forwarded_argc + 2));
    if (!argv) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return 1;
    }
    argv[0] = program;
    for (int i = 0; i < forwarded_argc; i++) {
        argv[i + 1] = forwarded_argv[i];
    }
    argv[forwarded_argc + 1] = NULL;

    int result = run_process(argv);
    free(argv);
    return result;
}

// 把已经生成好的模块写到 object_file，再链接成 exe_file。
//
// 两个临时产物都由调用方管：本函数只负责写文件、拼链接命令、报错，失败时
// 把原因打在 stderr 上，返回非 0。
static int compile_with_temp_object(CodeGenContext *context, const char *exe_file,
                                    const char *object_file, int static_link,
                                    const LinkOptions *link_options) {
    // 目标文件由 LLVM 在本进程里直接写出，没有外部编译命令。`-v` 下把路径打出来，
    // 需要 nm / otool / objdump 检查时能直接拿到文件（此时临时目录会保留）。
    if (verbose_commands) {
        fprintf(stderr, "tap: object: %s (emitted in-process, no external command)\n",
                object_file);
    }

    if (write_object_to_file(context, object_file) != 0 ||
        link_object_file(object_file, exe_file, static_link, link_options) != 0) {
        fprintf(stderr, "failed to generate executable\n"); // 中文：生成可执行文件失败
        return 1;
    }

#ifndef _WIN32
    if (chmod(exe_file, 0755) != 0) {
        fprintf(stderr, "failed to set executable permissions: %s\n", exe_file); // 中文：设置可执行权限失败
        return 1;
    }
#endif

    return 0;
}

// 将当前模块编译为可执行文件。
int compile_to_executable(CodeGenContext *context, const char *exe_file, int static_link,
                          const LinkOptions *link_options) {
    TempWorkspace workspace;
    if (create_temp_workspace(&workspace) != 0) return 1;

    int result = compile_with_temp_object(
        context, exe_file, workspace.object_file, static_link, link_options);
    if (cleanup_temp_workspace(&workspace) != 0 && result == 0) result = 1;
    return result;
}

// 执行已生成的可执行文件，并转发用户程序参数。
static int execute_file(const char *exe_file, int program_argc, char **program_argv) {
    char *relative_path = NULL;
    const char *exec_path = exe_file;

#ifndef _WIN32
    // POSIX 执行当前目录下的文件时需要显式加 "./"，否则会按 PATH 查找。
    if (!strchr(exe_file, '/')) {
        size_t path_size = strlen(exe_file) + 3;
        relative_path = malloc(path_size);
        if (!relative_path) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            return 1;
        }
        snprintf(relative_path, path_size, "./%s", exe_file);
        exec_path = relative_path;
    }
#endif

    // argv[0] 是程序路径，后续元素原样转发给 tap 程序。
    char **argv = malloc(sizeof(char *) * ((size_t)program_argc + 2));
    if (!argv) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        free(relative_path);
        return 1;
    }
    argv[0] = (char *)exec_path;
    for (int i = 0; i < program_argc; i++) {
        argv[i + 1] = program_argv[i];
    }
    argv[program_argc + 1] = NULL;
    print_command_line("run", argv);
    int result = run_process(argv);
    free(argv);
    free(relative_path);
    return result;
}

// 编译当前模块并立即执行生成的程序。
int compile_and_run(CodeGenContext *context, const char *exe_file,
                    int program_argc, char **program_argv, int static_link,
                    const LinkOptions *link_options) {
    TempWorkspace workspace;
    if (create_temp_workspace(&workspace) != 0) return 1;

    const char *run_file = exe_file ? exe_file : workspace.executable_file;
    int compile_result = compile_with_temp_object(
        context, run_file, workspace.object_file, static_link, link_options);
    int result = compile_result;
    if (compile_result == 0) {
        result = execute_file(run_file, program_argc, program_argv);
    }

    // 不删除 exe_file：它是调用方明确要的产物——`-o` 指定的路径，或包模式下的
    // `<包根>/build/<name>`。没给 exe_file 时产物在临时目录里，由下面统一清理。
    if (cleanup_temp_workspace(&workspace) != 0 && result == 0) result = 1;
    return result;
}

// 使用 lli 解释执行临时 IR，并加载 Runtime 动态库解析 extern 符号。
int run_with_lli(CodeGenContext *context) {
    TempWorkspace workspace;
    if (create_temp_workspace(&workspace) != 0) return 1;

    int result = write_ir_to_file(context, workspace.ir_file);
    if (result != 0) {
        fprintf(stderr, "failed to write temporary IR file\n"); // 中文：写入临时 IR 文件失败
        result = 1;
    } else if (!runtime_shared_path[0]) {
        fprintf(stderr,
            "error: tap Runtime shared library not found; set TAP_RUNTIME_PATH\n"); // 中文：找不到 tap Runtime 共享库；请设置 TAP_RUNTIME_PATH
        result = 1;
    } else {
        // lli 通过加载 Runtime 动态库向 extern 声明暴露符号。
        // LLVM 22 起 lli 的 --load= 更名为 --dlopen=（ORC JIT 改造），
        // 按 LLVM 版本选参数名，21 与 22+ 都能用。
        char load_option[RUN_PATH_MAX + 16];
#if defined(LLVM_VERSION_MAJOR) && LLVM_VERSION_MAJOR >= 22
        snprintf(load_option, sizeof(load_option), "--dlopen=%s", runtime_shared_path);
#else
        snprintf(load_option, sizeof(load_option), "--load=%s", runtime_shared_path);
#endif
        char *const argv[] = {"lli", load_option, workspace.ir_file, NULL};
        print_command_line("lli", argv);
        result = run_process(argv);
    }

    if (cleanup_temp_workspace(&workspace) != 0 && result == 0) result = 1;
    return result;
}