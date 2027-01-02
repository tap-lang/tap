#include "run_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Linux / Cygwin 的工具链探测靠 glob 展开候选路径（CRT、libgcc、动态链接器），
// 这些位置随发行版和 GCC 版本变化，只能按模式去匹配。
#if defined(__linux__) || defined(__CYGWIN__)
#include <glob.h>
#endif

#if defined(__APPLE__)
// 执行外部查询命令并读取首行输出。
static int read_command_line(const char *command, char *output, size_t output_size) {
    FILE *pipe = popen(command, "r");
    if (!pipe) {
        fprintf(stderr, "failed to run command: %s\n", command); // 中文：执行命令失败
        return 1;
    }
    if (!fgets(output, (int)output_size, pipe)) {
        pclose(pipe);
        fprintf(stderr, "failed to read command output: %s\n", command); // 中文：读取命令输出失败
        return 1;
    }
    int status = pclose(pipe);
    if (status != 0) {
        fprintf(stderr, "command failed: %s\n", command); // 中文：命令执行失败
        return 1;
    }
    output[strcspn(output, "\r\n")] = '\0';
    if (!output[0]) {
        fprintf(stderr, "command output is empty: %s\n", command); // 中文：命令输出为空
        return 1;
    }
    return 0;
}

// 优先读取测试进程预先查询的 SDK 信息，避免批量链接时重复启动 xcrun。
static int macos_sdk_value(
    const char *environment_name, const char *command,
    char *output, size_t output_size) {
    const char *configured = getenv(environment_name);
    if (!configured || !*configured) {
        return read_command_line(command, output, output_size);
    }
    int length = snprintf(output, output_size, "%s", configured);
    if (length < 0 || (size_t)length >= output_size) {
        fprintf(stderr, "%s is too long\n", environment_name);
        return 1;
    }
    return 0;
}
#endif

// 链接器 argv 的动态构建器。
//
// 以前每个平台都是一份定长的 `char *const argv[] = {...}`。加了 -l / -L / -Wl,
// 之后参数个数在编译期未知，只能动态拼。条目一律复制一份：object_file / exe_file /
// runtime 路径都是借用的，混在一起会让释放逻辑变成猜谜。
typedef struct {
    char **items;
    size_t count;
    size_t capacity;
    int failed;
} LinkArgv;

#if defined(__CYGWIN__)
// Cygwin 直连 ld.lld 时要用的工具链路径。
//
// Cygwin 的目标是 PE/COFF，ld.lld 走 COFF 模式。它的库搜索只认 .lib 和
// lib*.dll.a，不认 Cygwin 的裸 .a（libc.a / libcygwin.a / w32api 下的
// libadvapi32.a），所以库名得自己展开成完整路径。
typedef struct {
    char lld[RUN_PATH_MAX];        // ld.lld 可执行文件
    char lib_dir[RUN_PATH_MAX];    // /usr/lib：crt0.o / libc.a / libcygwin.a / libm.a
    char gcc_dir[RUN_PATH_MAX];    // /usr/lib/gcc/<target>/<ver>：crtbegin.o / libgcc.a
    char w32api_dir[RUN_PATH_MAX]; // /usr/lib/w32api：libadvapi32.a 等 Windows 导入库
} CygwinLinkTools;
#endif

// 初始化链接器 argv 构建器。栈上声明后直接调用，不必先 memset。
static void link_argv_init(LinkArgv *argv) {
    argv->items = NULL;
    argv->count = 0;
    argv->capacity = 0;
    argv->failed = 0;
}

// 往 argv 末尾追加一个参数，内部复制一份。
//
// 一旦扩容或复制失败就把 failed 置位，后续 push 直接短路返回 —— 链接参数是几十个
// 连续 push 拼出来的，中途出错没必要逐层上报，等拼完统一看 failed 即可。
static int link_argv_push(LinkArgv *argv, const char *argument) {
    if (argv->failed) return 1;

    // +2：末尾要留 NULL 终结符，push 之后立刻写。
    if (argv->count + 2 > argv->capacity) {
        size_t capacity = argv->capacity ? argv->capacity * 2 : 16;
        char **items = realloc(argv->items, sizeof(char *) * capacity);
        if (!items) {
            argv->failed = 1;
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            return 1;
        }
        argv->items = items;
        argv->capacity = capacity;
    }

    char *copy = duplicate_string(argument);
    if (!copy) {
        argv->failed = 1;
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return 1;
    }

    argv->items[argv->count++] = copy;
    argv->items[argv->count] = NULL;
    return 0;
}

// 追加「前缀 + 值」，用于 -l<名字>、-L<目录>、/LIBPATH:<目录> 这类拼在一起的参数。
static int link_argv_push_joined(LinkArgv *argv, const char *prefix, const char *value) {
    size_t length = strlen(prefix) + strlen(value) + 1;
    char *joined = malloc(length);
    if (!joined) {
        argv->failed = 1;
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return 1;
    }
    snprintf(joined, length, "%s%s", prefix, value);
    int result = link_argv_push(argv, joined);
    free(joined);
    return result;
}

// 释放 argv 里的每条参数和数组本身，结构体复位成可再次 init 的状态。
static void link_argv_free(LinkArgv *argv) {
    for (size_t i = 0; i < argv->count; i++) free(argv->items[i]);
    free(argv->items);
    argv->items = NULL;
    argv->count = 0;
    argv->capacity = 0;
}

// 把 `-Wl,a,b` 里逗号分隔的裸参数逐个压进 argv。
//
// 只对「直接调链接器」的路径成立（macOS 的 ld、MinGW 的 ld.lld）：它们是链接器本身，
// 不认驱动前缀。走 cc / gcc / clang 驱动时整串原样透传，驱动自己会拆。
static int link_argv_push_raw_split(LinkArgv *argv, const char *value) {
    for (const char *segment = value; *segment;) {
        const char *comma = strchr(segment, ',');
        size_t length = comma ? (size_t)(comma - segment) : strlen(segment);
        if (length > 0) {
            char *part = malloc(length + 1);
            if (!part) {
                argv->failed = 1;
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                return 1;
            }
            memcpy(part, segment, length);
            part[length] = '\0';
            link_argv_push(argv, part);
            free(part);
        }
        if (!comma) break;
        segment = comma + 1;
    }
    return 0;
}

// 直接调用 ld 系列（macOS 的 ld、MinGW 下的 ld.lld）时的参数展开。
//
// `-Wl,` 是驱动的前缀，ld 自己不认识，所以裸参数要拆成逗号分隔的多个参数；
// `-l` / `-L` 两种写法 ld 和驱动都认，原样拼上就行。
static void push_link_options_direct_ld(LinkArgv *argv, const LinkOptions *options) {
    if (link_options_is_empty(options)) return;

    for (int i = 0; i < options->count; i++) {
        const LinkArg *argument = &options->items[i];
        switch (argument->kind) {
        case LINK_ARG_LIBRARY:
            link_argv_push_joined(argv, "-l", argument->value);
            break;
        case LINK_ARG_SEARCH_DIR:
            link_argv_push_joined(argv, "-L", argument->value);
            break;
        case LINK_ARG_RAW:
            // `-Wl,-rpath,/usr/local/lib` 在 ld 下是 `-rpath /usr/local/lib` 两个参数。
            link_argv_push_raw_split(argv, argument->value);
            break;
        }
    }
}

// 工具链目录探测的三个小工具。Linux 和 Cygwin 共用：两边都要在没有驱动的情况下
// 自己找出 CRT 启动文件、libgcc 和系统库在哪。
#if (defined(__linux__) && !defined(__CYGWIN__)) || defined(__CYGWIN__)
// 目录里有没有这个文件。
static int link_tool_has(const char *directory, const char *name) {
    char path[RUN_PATH_MAX];
    int written = snprintf(path, sizeof(path), "%s/%s", directory, name);
    return written > 0 && (size_t)written < sizeof(path) && runtime_file_exists(path);
}

// 把「目录 + 文件名」拼成一个路径压进 argv。
static void link_argv_push_path(LinkArgv *argv, const char *directory, const char *name) {
    char path[RUN_PATH_MAX];
    int written = snprintf(path, sizeof(path), "%s/%s", directory, name);
    if (written > 0 && (size_t)written < sizeof(path)) {
        link_argv_push(argv, path);
    } else {
        argv->failed = 1;
    }
}

// 从 glob 命中的 ".../<file>" 里截出目录部分。
static int link_tool_directory_of(const char *path, char *out, size_t out_size) {
    const char *slash = strrchr(path, '/');
    if (!slash) return 0;
    size_t length = (size_t)(slash - path);
    if (length == 0 || length >= out_size) return 0;
    memcpy(out, path, length);
    out[length] = '\0';
    return 1;
}
#endif

// 把用户链接参数展开成当前平台链接器认识的 argv 片段。
//
// 按平台只保留一份实现：
//   - 驱动（cc / gcc / clang）：-l / -L / -Wl, 三种写法驱动都认，原样透传
//   - macOS 的 ld / Linux 直连的 ld.lld：直接调链接器，见 push_link_options_direct_ld
//   - MSVC 的 clang-cl：库按 .lib 习惯当输入文件，其余走 /link 交给 link.exe
//
// Linux 特殊：默认直连 ld.lld，但工具链探测失败会回退 cc 驱动，两种写法要同时
// 编进同一份二进制，所以下面把驱动写法单独留成一个函数给回退路径调用。
#if !defined(__APPLE__) && !(defined(_WIN32) && !defined(__MINGW32__))
// 驱动写法：cc / gcc / clang 认得 -l、-L、-Wl, 三种前缀，原样透传即可，
// 不拆逗号也不换算库名。Linux / Cygwin 探测失败回退到驱动时也调这个。
static void push_link_options_driver(LinkArgv *argv, const LinkOptions *options) {
    if (link_options_is_empty(options)) return;

    for (int i = 0; i < options->count; i++) {
        const LinkArg *argument = &options->items[i];
        switch (argument->kind) {
        case LINK_ARG_LIBRARY:
            link_argv_push_joined(argv, "-l", argument->value);
            break;
        case LINK_ARG_SEARCH_DIR:
            link_argv_push_joined(argv, "-L", argument->value);
            break;
        case LINK_ARG_RAW:
            // 驱动会把 -Wl, 后面的整串按逗号切开转给链接器，原样带前缀就行。
            link_argv_push_joined(argv, "-Wl,", argument->value);
            break;
        }
    }
}
#endif

#if defined(__APPLE__)
// macOS 直接调 ld，没有驱动那一层，`-Wl,` 要拆成裸参数。
static void push_link_options(LinkArgv *argv, const LinkOptions *options) {
    push_link_options_direct_ld(argv, options);
}
#elif defined(_WIN32) && !defined(__MINGW32__)
// 后缀比较忽略大小写：`-lSQLITE3.LIB` 不该被拼成 `SQLITE3.LIB.lib`。
static int has_suffix_ignore_case(const char *text, const char *suffix) {
    size_t text_length = strlen(text);
    size_t suffix_length = strlen(suffix);
    if (text_length < suffix_length) return 0;

    const char *tail = text + (text_length - suffix_length);
    for (size_t i = 0; i < suffix_length; i++) {
        char left = tail[i];
        char right = suffix[i];
        if (left >= 'A' && left <= 'Z') left = (char)(left - 'A' + 'a');
        if (right >= 'A' && right <= 'Z') right = (char)(right - 'A' + 'a');
        if (left != right) return 0;
    }
    return 1;
}

// 给值补上后缀再 push，用于 `-lsqlite3` → `sqlite3.lib` 的换算。
// 只在确认值里还没有该后缀时调用，见 push_link_options() 的 has_suffix_ignore_case 判断。
static int link_argv_push_suffixed(LinkArgv *argv, const char *value, const char *suffix) {
    size_t value_length = strlen(value);
    size_t suffix_length = strlen(suffix);
    char *joined = malloc(value_length + suffix_length + 1);
    if (!joined) {
        argv->failed = 1;
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return 1;
    }
    memcpy(joined, value, value_length);
    memcpy(joined + value_length, suffix, suffix_length + 1);
    int result = link_argv_push(argv, joined);
    free(joined);
    return result;
}

// MSVC 分支的参数展开（clang-cl 驱动）。
//
// 库要换算成 .lib 文件名当输入文件直接给；搜索目录和裸参数 clang-cl 不认识，
// 必须放在 `/link` 之后原样交给 link.exe。
static void push_link_options(LinkArgv *argv, const LinkOptions *options) {
    if (link_options_is_empty(options)) return;

    // 库：MSVC 体系里 `-lsqlite3` 对应的文件名是 sqlite3.lib。
    int needs_linker_section = 0;
    for (int i = 0; i < options->count; i++) {
        const LinkArg *argument = &options->items[i];
        if (argument->kind == LINK_ARG_LIBRARY) {
            if (has_suffix_ignore_case(argument->value, ".lib")) {
                link_argv_push(argv, argument->value);
            } else {
                link_argv_push_suffixed(argv, argument->value, ".lib");
            }
        } else {
            needs_linker_section = 1;
        }
    }

    // 搜索路径和裸参数只能交给 link.exe 自己解释。/link 之后的一切都归它，
    // 所以这一段必须放在 clang-cl 自己的选项之后。
    if (!needs_linker_section) return;

    link_argv_push(argv, "/link");
    for (int i = 0; i < options->count; i++) {
        const LinkArg *argument = &options->items[i];
        if (argument->kind == LINK_ARG_SEARCH_DIR) {
            link_argv_push_joined(argv, "/LIBPATH:", argument->value);
        } else if (argument->kind == LINK_ARG_RAW) {
            // 这里的裸参数要按 link.exe 的写法给，例如 -Wl,/DEBUG
            link_argv_push(argv, argument->value);
        }
    }
}

// 直接调用 lld-link 时的参数展开：没有 clang-cl 那一层，也就没有 `/link` 分隔符，
// 库和 /LIBPATH: 都是 lld-link 自己的参数。
static void push_link_options_lld_link(LinkArgv *argv, const LinkOptions *options) {
    if (link_options_is_empty(options)) return;

    for (int i = 0; i < options->count; i++) {
        const LinkArg *argument = &options->items[i];
        switch (argument->kind) {
        case LINK_ARG_LIBRARY:
            if (has_suffix_ignore_case(argument->value, ".lib")) {
                link_argv_push(argv, argument->value);
            } else {
                link_argv_push_suffixed(argv, argument->value, ".lib");
            }
            break;
        case LINK_ARG_SEARCH_DIR:
            link_argv_push_joined(argv, "/LIBPATH:", argument->value);
            break;
        case LINK_ARG_RAW:
            // lld-link 和 link.exe 的参数写法一致，原样给。
            link_argv_push(argv, argument->value);
            break;
        }
    }
}
#elif defined(__linux__) && !defined(__CYGWIN__)
// Linux 直连 ld.lld：没有驱动那一层，`-Wl,` 前缀要拆成裸参数。
// 探测失败时回退 cc，那条路径改用 push_link_options_driver()。
static void push_link_options(LinkArgv *argv, const LinkOptions *options) {
    push_link_options_direct_ld(argv, options);
}
#elif defined(__CYGWIN__)
// Cygwin 直连 ld.lld：没有驱动那一层，`-Wl,` 前缀要拆成裸参数；但 LLD 的 COFF
// 模式不认 Cygwin 的裸 .a，库名得展开成完整路径 —— 见 push_link_options_cygwin()。
// 探测失败时回退 cc，那条路径用 push_link_options_driver()。
static void push_link_options_cygwin(LinkArgv *argv, const LinkOptions *options,
                                      const CygwinLinkTools *tools);
#else
// 其余 Unix 平台一律走 cc 驱动，参数由驱动自己拆。
static void push_link_options(LinkArgv *argv, const LinkOptions *options) {
    push_link_options_driver(argv, options);
}
#endif

#if defined(_WIN32)
// 取路径的父目录。这里不能用 compiler_directory —— 它会去问操作系统
// 「当前可执行文件在哪」，对 ld.lld / lld-link 这种外部程序来说问错了对象。
static int split_parent_directory(
    const char *path, char *directory, size_t directory_size) {
    const char *separator = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    if (!separator || (backslash && backslash > separator)) separator = backslash;
    if (!separator) return 0;

    size_t length = (size_t)(separator - path);
    if (length == 0 || length >= directory_size) return 0;
    memcpy(directory, path, length);
    directory[length] = '\0';
    return 1;
}
#endif

#if defined(_WIN32) && defined(__MINGW32__)
// 在 MinGW 下找「能直接调用的 ld.lld」和它配套的 CRT 目录。
//
// 为什么要绕开 gcc：gcc 驱动除了拼链接行什么都不做，却顺带把 libgcc 拖了进来。
// Runtime 已经自带 __main / ___chkstk_ms / i128 的除法辅助符号，链接行里不再需要
// -lgcc，于是可以省掉 gcc 这一层依赖（没装 gcc 的机器也能链接）。
//
// crt2.o、crtbegin.o、libmingw32.a 等都在同一个 lib 目录里，但不同发行版相对 bin
// 的位置不一样：MSYS2 是 <prefix>/lib，w64devkit 是 <prefix>/x86_64-w64-mingw32/lib。
// 所以按 ld.lld 和 gcc 各自的 bin 目录反推，逐个探测到 crt2.o 为止。
static int find_mingw_link_tools(char *linker_path, size_t linker_path_size,
                                 char *crt_directory, size_t crt_directory_size) {
    char lld_path[RUN_PATH_MAX];
    int found_lld = 0;

    // ① tap.exe 同目录的 ld.lld.exe（分发包布局：bin\ld.lld.exe + lib\ 里的 CRT）。
    if (compiler_install_dir[0]) {
        char beside[RUN_PATH_MAX];
        int written = snprintf(beside, sizeof(beside), "%s/ld.lld.exe", compiler_install_dir);
        if (written > 0 && (size_t)written < sizeof(beside) && is_executable_file(beside)) {
            snprintf(lld_path, sizeof(lld_path), "%s", beside);
            found_lld = 1;
        }
    }

    // ② PATH 上的 ld.lld.exe（装了 MSYS2 / LLVM 的机器）。
    if (!found_lld && !find_program_on_path("ld.lld.exe", lld_path, sizeof(lld_path))) return 0;

    char roots[2][RUN_PATH_MAX];
    int root_count = 0;
    char root[RUN_PATH_MAX];
    if (split_parent_directory(lld_path, root, sizeof(root))) {
        snprintf(roots[root_count++], RUN_PATH_MAX, "%s", root);
    }
    // ld.lld 可能来自独立的 LLVM 安装，跟 MinGW 的 lib 目录不在一棵树上，
    // 所以 gcc 所在目录也当一个候选根（探测不到 crt2.o 时自然会被跳过）。
    char gcc_path[RUN_PATH_MAX];
    if (find_program_on_path("gcc.exe", gcc_path, sizeof(gcc_path)) &&
        split_parent_directory(gcc_path, root, sizeof(root))) {
        int duplicate = 0;
        for (int i = 0; i < root_count; i++) {
            if (strcmp(roots[i], root) == 0) duplicate = 1;
        }
        if (!duplicate && root_count < 2) snprintf(roots[root_count++], RUN_PATH_MAX, "%s", root);
    }

    static const char *const layouts[] = {
        "%s/../lib", "%s/../x86_64-w64-mingw32/lib", NULL
    };
    for (int root_index = 0; root_index < root_count; root_index++) {
        for (int layout_index = 0; layouts[layout_index]; layout_index++) {
            char candidate[RUN_PATH_MAX];
            int length = snprintf(candidate, sizeof(candidate), layouts[layout_index],
                                  roots[root_index]);
            if (length <= 0 || (size_t)length >= sizeof(candidate)) continue;

            char crt_path[RUN_PATH_MAX];
            length = snprintf(crt_path, sizeof(crt_path), "%s/crt2.o", candidate);
            if (length <= 0 || (size_t)length >= sizeof(crt_path)) continue;
            if (!runtime_file_exists(crt_path)) continue;

            // 路径里带 .. 也能用，但写进命令和报错信息里很难看，顺手规范化一次。
            char normalized[RUN_PATH_MAX];
            if (_fullpath(normalized, candidate, sizeof(normalized))) {
                snprintf(crt_directory, crt_directory_size, "%s", normalized);
            } else {
                snprintf(crt_directory, crt_directory_size, "%s", candidate);
            }
            snprintf(linker_path, linker_path_size, "%s", lld_path);
            return 1;
        }
    }
    return 0;
}
#endif

#if defined(_WIN32) && !defined(__MINGW32__)
// compiler-rt builtins 里的架构名（库文件名是 clang_rt.builtins-<arch>.lib）。
static const char *msvc_builtins_arch(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "aarch64";
#elif defined(_M_IX86) || defined(__i386__)
    return "i386";
#else
    return "x86_64";
#endif
}

// lld-link 的 /machine 参数。
static const char *msvc_machine_option(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "/machine:arm64";
#elif defined(_M_IX86) || defined(__i386__)
    return "/machine:x86";
#else
    return "/machine:x64";
#endif
}

// 在 MSVC 环境下找「能直接调用的 lld-link」和它配套的 compiler-rt builtins。
//
// 为什么要绕开 clang-cl：和 MinGW 那边同理 —— clang-cl 只是个参数翻译器，真正的
// 链接器是 lld-link（或 link.exe）。直接调就少一层依赖，链接行也完全看得见。
//
// 代价是 clang-cl 平时替我们补的默认清单要自己给：libcmt（/MT 的静态 CRT）、
// oldnames（旧名兼容符号）、/subsystem、/machine。i128 的 __divti3 等仍然只能来自
// compiler-rt —— cl.exe 不支持 __int128，Runtime 编不出那四个助手。
//
// builtins 的位置是 <llvm>/lib/clang/<ver>/lib/windows/clang_rt.builtins-<arch>.lib，
// 版本号随 LLVM 版本变，所以从 lld-link 所在目录反推、遍历版本目录。
//
// 查找顺序：先看 tap.exe 旁边（分发包把 lld-link.exe 和 tap.exe 一起放在 bin\，
// builtins 放在 lib\compiler-rt\），再走 PATH + 目录反推。分发包要能在没装 LLVM
// 的机器上工作，这一步不能少。
static int find_msvc_lld_link(char *linker_path, size_t linker_path_size,
                              char *builtins_path, size_t builtins_path_size) {
    char lld_path[RUN_PATH_MAX];
    int found_lld = 0;

    // ① tap.exe 同目录的 lld-link.exe（分发包布局）。
    if (compiler_install_dir[0]) {
        char beside[RUN_PATH_MAX];
        int written = snprintf(beside, sizeof(beside), "%s/lld-link.exe", compiler_install_dir);
        if (written > 0 && (size_t)written < sizeof(beside) && is_executable_file(beside)) {
            snprintf(lld_path, sizeof(lld_path), "%s", beside);
            found_lld = 1;
        }
    }

    // ② PATH 上的 lld-link.exe（装了 LLVM 的机器）。
    if (!found_lld && !find_program_on_path("lld-link.exe", lld_path, sizeof(lld_path))) return 0;

    // 分发包的 builtins 位置是固定的，不必再按 LLVM 版本目录去猜。
    if (compiler_install_dir[0]) {
        char bundled[RUN_PATH_MAX];
        int written = snprintf(bundled, sizeof(bundled),
                               "%s/../lib/compiler-rt/clang_rt.builtins-%s.lib",
                               compiler_install_dir, msvc_builtins_arch());
        if (written > 0 && (size_t)written < sizeof(bundled) && runtime_file_exists(bundled)) {
            if (!_fullpath(builtins_path, bundled, builtins_path_size)) {
                snprintf(builtins_path, builtins_path_size, "%s", bundled);
            }
            snprintf(linker_path, linker_path_size, "%s", lld_path);
            return 1;
        }
    }

    char bin_dir[RUN_PATH_MAX];
    if (!split_parent_directory(lld_path, bin_dir, sizeof(bin_dir))) return 0;

    char clang_root[RUN_PATH_MAX];
    int length = snprintf(clang_root, sizeof(clang_root), "%s/../lib/clang", bin_dir);
    if (length <= 0 || (size_t)length >= sizeof(clang_root)) return 0;

    char pattern[RUN_PATH_MAX];
    length = snprintf(pattern, sizeof(pattern), "%s/*", clang_root);
    if (length <= 0 || (size_t)length >= sizeof(pattern)) return 0;

    WIN32_FIND_DATAA entry;
    HANDLE handle = FindFirstFileA(pattern, &entry);
    if (handle == INVALID_HANDLE_VALUE) return 0;

    const char *arch = msvc_builtins_arch();
    int found = 0;
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (entry.cFileName[0] == '.') continue;

        char candidate[RUN_PATH_MAX];
        length = snprintf(candidate, sizeof(candidate),
                          "%s/%s/lib/windows/clang_rt.builtins-%s.lib",
                          clang_root, entry.cFileName, arch);
        if (length <= 0 || (size_t)length >= sizeof(candidate)) continue;
        if (!runtime_file_exists(candidate)) continue;

        // 路径里带 .. 也能用，但写进命令和报错信息里很难看，顺手规范化一次。
        char normalized[RUN_PATH_MAX];
        if (_fullpath(normalized, candidate, sizeof(normalized))) {
            snprintf(builtins_path, builtins_path_size, "%s", normalized);
        } else {
            snprintf(builtins_path, builtins_path_size, "%s", candidate);
        }
        found = 1;
        break;
    } while (FindNextFileA(handle, &entry));
    FindClose(handle);

    if (!found) return 0;
    char normalized_lld[RUN_PATH_MAX];
    if (_fullpath(normalized_lld, lld_path, sizeof(normalized_lld))) {
        snprintf(linker_path, linker_path_size, "%s", normalized_lld);
    } else {
        snprintf(linker_path, linker_path_size, "%s", lld_path);
    }
    return 1;
}
#endif

// 输出文件打不开写权限？最常见的两种原因：Windows 上 exe 正在运行（映像被锁住、
// 不允许覆盖），或者文件是只读的。链接器只会丢一句 cannot open output file，
// 这里补一条能照着做的提示。返回 1 表示打印了提示。
static int report_locked_output_file(const char *path) {
    if (!path || !path[0]) return 0;
    FILE *probe = fopen(path, "r+b");
    if (probe) {
        fclose(probe);
        return 0;
    }
#ifdef _WIN32
    int locked = errno == EACCES;
#else
    // Windows 不允许覆盖运行中的 exe；POSIX 一般允许替换正在运行的可执行文件，
    // 写一个被映射为可执行映像的文件会得到 ETXTBSY。
    int locked = errno == EACCES || errno == ETXTBSY;
#endif
    if (!locked) return 0;
    fprintf(stderr,
        "note: output file '%s' cannot be written; it may be in use by a running process\n",
        path); // 中文：输出文件写不进去，可能正被运行中的进程占用
    fprintf(stderr,
        "note: close the program using it (or check its permissions) and build again\n");
    return 1;
}

// 链接失败时补一句能照着做的提示。链接器自己只会说 `cannot find -lsqlite3`，
// 不会告诉你下一步该干什么。
static void report_link_failure(int status, const LinkOptions *link_options,
                                const char *exe_file) {
    fprintf(stderr, "link failed with linker exit code: %d\n", status); // 中文：链接失败，链接器退出码

    if (report_locked_output_file(exe_file)) return;
    if (link_options_is_empty(link_options)) return;

    int has_library = 0;
    for (int i = 0; i < link_options->count; i++) {
        if (link_options->items[i].kind == LINK_ARG_LIBRARY) has_library = 1;
    }
    if (!has_library) return;

    fprintf(stderr, "note: requested libraries:");
    for (int i = 0; i < link_options->count; i++) {
        const LinkArg *argument = &link_options->items[i];
        if (argument->kind == LINK_ARG_LIBRARY) {
            fprintf(stderr, " -l%s", argument->value);
        }
    }
    fprintf(stderr, "\n");
    fprintf(stderr,
        "note: check that the library is installed and that -L points at the directory "
        "containing it\n"); // 中文：检查库是否已安装，-L 是否指向库所在目录
}

// 工具链整个不在 PATH 上时的提示。
//
// 直接 spawn 只会得到 `clang-cl: No such file or directory` —— 从这行看不出缺的是
// 「编译器」还是「链接器」，也看不出该装什么。分发出去的 tap 只带 LLVM-C.dll 和
// Runtime，本来就不含工具链，所以这条提示必须自己说清楚缺什么、怎么补。
//
// macOS 走的是自带 cc 驱动的路径，全平台唯一的「工具链缺失」出口不经过这里，
// 所以按调用点所在的条件编译区域一起包起来，免得在 Apple 上变成未使用函数。
#if defined(_WIN32) || defined(__CYGWIN__) || defined(__linux__)
static int report_missing_linker(const char *tried, const char *hint) {
    fprintf(stderr, "error: no linker toolchain found (tried: %s)\n", tried); // 中文：找不到可用的链接工具链
    fprintf(stderr, "note: %s\n", hint);
    fprintf(stderr, "note: run with -v to see the full link command\n"); // 中文：加 -v 可查看完整链接命令
    return 1;
}
#endif

#if defined(__linux__) && !defined(__CYGWIN__)
// Linux 直连 ld.lld：cc 驱动平时偷偷补上的东西得自己给 —— CRT 启动文件、
// PT_INTERP、libgcc / libc 的搜索路径。这些位置随发行版、架构和 GCC 版本变化，
// 所以按候选路径 + glob 探测，而不是把某一台机器的路径写死。
typedef struct {
    char lld[RUN_PATH_MAX];
    char crt_dir[RUN_PATH_MAX];   // crt1.o / crti.o / crtn.o
    char gcc_dir[RUN_PATH_MAX];   // crtbegin*.o / crtend.o / libgcc*.a
    char interp[RUN_PATH_MAX];    // 动态链接器（PT_INTERP）
} LinuxLinkTools;

// 找 CRT 启动文件所在目录（crt1.o / crti.o / crtn.o 三个都在才算数）。
// 找到返回 1 并写入 out，否则返回 0。
static int find_linux_crt_dir(char *out, size_t out_size) {
    // Debian/Ubuntu 把 CRT 放在 multiarch 目录里，Arch/Fedora 直接在 /usr/lib(64)。
    const char *patterns[] = {
        "/usr/lib/*-linux-gnu/crt1.o", "/lib/*-linux-gnu/crt1.o", NULL
    };
    for (int pattern = 0; patterns[pattern]; pattern++) {
        glob_t matches;
        if (glob(patterns[pattern], 0, NULL, &matches) != 0) continue;
        int found = 0;
        for (size_t i = 0; i < matches.gl_pathc && !found; i++) {
            char directory[RUN_PATH_MAX];
            if (link_tool_directory_of(matches.gl_pathv[i], directory, sizeof(directory)) &&
                link_tool_has(directory, "crti.o") && link_tool_has(directory, "crtn.o")) {
                snprintf(out, out_size, "%s", directory);
                found = 1;
            }
        }
        globfree(&matches);
        if (found) return 1;
    }
    const char *candidates[] = {"/usr/lib64", "/lib64", "/usr/lib", "/lib", NULL};
    for (int i = 0; candidates[i]; i++) {
        if (link_tool_has(candidates[i], "crt1.o") &&
            link_tool_has(candidates[i], "crti.o") &&
            link_tool_has(candidates[i], "crtn.o")) {
            snprintf(out, out_size, "%s", candidates[i]);
            return 1;
        }
    }
    return 0;
}

// 找 GCC 的私有目录（/usr/lib/gcc/<target>/<ver>），crtbegin.o / crtend.o /
// libgcc.a 都在里面。GCC 版本号随发行版变，所以按 glob 枚举而不是写死路径。
static int find_linux_gcc_dir(char *out, size_t out_size) {
    const char *patterns[] = {
        "/usr/lib/gcc/*/*/crtbegin.o", "/usr/lib64/gcc/*/*/crtbegin.o", NULL
    };
    for (int pattern = 0; patterns[pattern]; pattern++) {
        glob_t matches;
        if (glob(patterns[pattern], 0, NULL, &matches) != 0) continue;
        int found = 0;
        for (size_t i = 0; i < matches.gl_pathc && !found; i++) {
            char directory[RUN_PATH_MAX];
            if (!link_tool_directory_of(matches.gl_pathv[i], directory, sizeof(directory))) {
                continue;
            }
            if (link_tool_has(directory, "crtend.o") &&
                link_tool_has(directory, "libgcc.a")) {
                snprintf(out, out_size, "%s", directory);
                found = 1;
            }
        }
        globfree(&matches);
        if (found) return 1;
    }
    return 0;
}

// 找动态链接器（ld.so），它的路径要写进产物的 PT_INTERP。
//
// 这个名字随架构和发行版两头变（ld-linux-x86-64.so.2 / ld-linux-aarch64.so.1 …），
// 所以先按当前架构列候选，再退一步按名字 glob。
static int find_linux_interp(char *out, size_t out_size) {
#if defined(__x86_64__)
    const char *candidates[] = {
        "/lib64/ld-linux-x86-64.so.2",
        "/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2",
        "/usr/lib64/ld-linux-x86-64.so.2", NULL
    };
#elif defined(__aarch64__)
    const char *candidates[] = {
        "/lib/ld-linux-aarch64.so.1",
        "/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1", NULL
    };
#elif defined(__i386__)
    const char *candidates[] = {"/lib/ld-linux.so.2", "/lib32/ld-linux.so.2", NULL};
#elif defined(__riscv) && __riscv_xlen == 64
    const char *candidates[] = {
        "/lib/ld-linux-riscv64-lp64d.so.1",
        "/lib/ld-linux-riscv64-lp64.so.1", NULL
    };
#else
    const char *candidates[] = {NULL};
#endif
    for (int i = 0; candidates[i]; i++) {
        if (runtime_file_exists(candidates[i])) {
            snprintf(out, out_size, "%s", candidates[i]);
            return 1;
        }
    }
    // 兜底：发行版把它挪到别的 lib 目录时按名字找。
    const char *patterns[] = {
        "/lib*/ld-linux*.so.*", "/usr/lib*/ld-linux*.so.*", NULL
    };
    for (int pattern = 0; patterns[pattern]; pattern++) {
        glob_t matches;
        if (glob(patterns[pattern], 0, NULL, &matches) != 0) continue;
        int found = 0;
        for (size_t i = 0; i < matches.gl_pathc && !found; i++) {
            if (runtime_file_exists(matches.gl_pathv[i])) {
                snprintf(out, out_size, "%s", matches.gl_pathv[i]);
                found = 1;
            }
        }
        globfree(&matches);
        if (found) return 1;
    }
    return 0;
}

// Linux 直连链接所需的整套工具链探测：ld.lld、CRT 目录、动态链接器、GCC 目录。
//
// 前三项缺一不可，任一项探测失败就整个返回 0，由调用方回退 cc 驱动。GCC 目录是
// 可选的（musl 或精简系统可能没有 crtbegin.o），缺了只置空、不判失败。
static int find_linux_link_tools(LinuxLinkTools *tools) {
    if (!find_program_on_path("ld.lld", tools->lld, sizeof(tools->lld))) return 0;
    if (!find_linux_crt_dir(tools->crt_dir, sizeof(tools->crt_dir))) return 0;
    if (!find_linux_interp(tools->interp, sizeof(tools->interp))) return 0;
    if (!find_linux_gcc_dir(tools->gcc_dir, sizeof(tools->gcc_dir))) {
        tools->gcc_dir[0] = '\0';
    }
    return 1;
}
#endif

#if defined(__CYGWIN__)
// ---------------------------------------------------------------------------
// Cygwin：直连 ld.lld
// ---------------------------------------------------------------------------
//
// Cygwin 的 clang 驱动平时替我们做了这些事：挑 CRT 启动文件、给 -Bdynamic、
// 按 cyg 前缀找 DLL、串好 libgcc / libc / libcygwin / w32api 这一串库。
// 直连链接器就得自己来。
//
// 目标格式是 PE/COFF，所以直连的是 ld.lld 的 COFF 模式（Cygwin 打包的 LLD
// 自带 COFF 支持）。它的库搜索规则和 GNU ld 不一样：只认 .lib、lib*.dll.a
// 和直接给的 .a/.obj 输入文件，**不认 `-lfoo` 这种名字** —— Cygwin 的系统库
// 全是裸 .a（libc.a / libcygwin.a / libm.a / w32api/libadvapi32.a），所以
// 库名必须自己展开成完整路径。
//
// 找不到 ld.lld、或者 CRT 不在已知位置时回退 cc 驱动，行为和引入直连之前一致。

// ld.lld 在 Cygwin 上是 ld.lld.exe（Windows 可执行文件带后缀），Linux 上没有后缀。
static int find_cygwin_lld(char *out, size_t out_size) {
    const char *names[] = {"ld.lld", "ld.lld.exe", NULL};
    for (int i = 0; names[i]; i++) {
        if (find_program_on_path(names[i], out, out_size)) return 1;
    }
    return 0;
}

// GCC 目录：/usr/lib/gcc/<target>/<ver>/，里面是 crtbegin.o / crtend.o / libgcc.a。
// 版本号随 Cygwin 的 GCC 版本变，所以按 glob 找，不写死。
static int find_cygwin_gcc_dir(char *out, size_t out_size) {
    const char *patterns[] = {
        "/usr/lib/gcc/*/*/crtbegin.o", "/usr/lib/gcc/*/crtbegin.o", NULL
    };
    for (int pattern = 0; patterns[pattern]; pattern++) {
        glob_t matches;
        if (glob(patterns[pattern], 0, NULL, &matches) != 0) continue;
        int found = 0;
        for (size_t i = 0; i < matches.gl_pathc && !found; i++) {
            char directory[RUN_PATH_MAX];
            if (!link_tool_directory_of(matches.gl_pathv[i], directory, sizeof(directory))) {
                continue;
            }
            if (link_tool_has(directory, "crtend.o") &&
                link_tool_has(directory, "libgcc.a")) {
                snprintf(out, out_size, "%s", directory);
                found = 1;
            }
        }
        globfree(&matches);
        if (found) return 1;
    }
    return 0;
}

// Cygwin 直连链接所需的工具链探测：ld.lld、/usr/lib 里的 crt0.o、GCC 目录、
// w32api 导入库目录。
//
// ld.lld 和 crt0.o 缺一个就返回 0（没有入口点或没有链接器都没法直连）；GCC 目录和
// w32api 是可选的，缺了置空，后面拼参数时按空值跳过。
static int find_cygwin_link_tools(CygwinLinkTools *tools) {
    memset(tools, 0, sizeof(*tools));
    if (!find_cygwin_lld(tools->lld, sizeof(tools->lld))) return 0;
    // CRT 启动文件在 /usr/lib：crt0.o 带入口点（WinMainCRTStartup）。
    if (!link_tool_has("/usr/lib", "crt0.o")) return 0;
    snprintf(tools->lib_dir, sizeof(tools->lib_dir), "%s", "/usr/lib");
    // GCC 目录给 crtbegin.o / crtend.o / libgcc.a。
    if (!find_cygwin_gcc_dir(tools->gcc_dir, sizeof(tools->gcc_dir))) {
        tools->gcc_dir[0] = '\0';
    }
    // w32api 是 Windows API 的导入库目录（libadvapi32.a / libkernel32.a ...）。
    if (link_tool_has("/usr/lib/w32api", "libkernel32.a")) {
        snprintf(tools->w32api_dir, sizeof(tools->w32api_dir), "%s", "/usr/lib/w32api");
    }
    return 1;
}

// 把 `-lfoo` 展开成完整路径。
//
// LLD 的 COFF 模式不认 Cygwin 的裸 .a，所以按 Cygwin 的命名习惯找：
// lib<name>.a（libc.a / libcygwin.a / libm.a）、lib<name>.dll.a（libgcc_s.dll.a），
// 以及 LLD 自己也认的 <name>.lib。找不到就原样留 -lname，让 lld 按它自己的
// 规则找 —— 用户指的可能就是个 .lib。
static int resolve_cygwin_library(const char *name, const LinkOptions *options,
                                  const CygwinLinkTools *tools,
                                  char *out, size_t out_size) {
    const char *directories[8];
    size_t directory_count = 0;

    // 搜索顺序：用户给的 -L 目录 → GCC 目录 → /usr/lib → w32api。
    for (int i = 0; i < options->count && directory_count < 4; i++) {
        if (options->items[i].kind == LINK_ARG_SEARCH_DIR) {
            directories[directory_count++] = options->items[i].value;
        }
    }
    if (tools->gcc_dir[0]) directories[directory_count++] = tools->gcc_dir;
    directories[directory_count++] = tools->lib_dir;
    if (tools->w32api_dir[0]) directories[directory_count++] = tools->w32api_dir;

    for (size_t d = 0; d < directory_count; d++) {
        char file_name[RUN_PATH_MAX];
        for (int pattern = 0; pattern < 3; pattern++) {
            if (pattern == 0) {
                snprintf(file_name, sizeof(file_name), "lib%s.a", name);
            } else if (pattern == 1) {
                snprintf(file_name, sizeof(file_name), "lib%s.dll.a", name);
            } else {
                snprintf(file_name, sizeof(file_name), "%s.lib", name);
            }
            char candidate[RUN_PATH_MAX];
            int written = snprintf(candidate, sizeof(candidate), "%s/%s",
                                   directories[d], file_name);
            if (written > 0 && (size_t)written < sizeof(candidate) &&
                runtime_file_exists(candidate)) {
                snprintf(out, out_size, "%s", candidate);
                return 1;
            }
        }
    }
    return 0;
}

// Cygwin 直连 ld.lld 时的参数展开。
//
//   - `-lfoo`：库名展开成完整路径（LLD 的 COFF 模式不认 Cygwin 的裸 .a）。
//   - `-L dir`：LLD 认，原样给。
//   - `-Wl,...`：没有驱动那一层，逗号拆成裸参数。
static void push_link_options_cygwin(LinkArgv *argv, const LinkOptions *options,
                                      const CygwinLinkTools *tools) {
    if (link_options_is_empty(options)) return;

    for (int i = 0; i < options->count; i++) {
        const LinkArg *argument = &options->items[i];
        switch (argument->kind) {
        case LINK_ARG_LIBRARY: {
            char resolved[RUN_PATH_MAX];
            if (resolve_cygwin_library(argument->value, options, tools,
                                       resolved, sizeof(resolved))) {
                link_argv_push(argv, resolved);
            } else {
                link_argv_push_joined(argv, "-l", argument->value);
            }
            break;
        }
        case LINK_ARG_SEARCH_DIR:
            link_argv_push_joined(argv, "-L", argument->value);
            break;
        case LINK_ARG_RAW:
            link_argv_push_raw_split(argv, argument->value);
            break;
        }
    }
}
#endif

// 参数拼完之后统一回显、执行、报错。Linux 直连分支和驱动分支共用这一段。
static int finish_link(LinkArgv *argv, const LinkOptions *link_options,
                       const char *exe_file) {
    int failed = argv->failed;
    int link_status = 1;
    if (!failed) {
        print_command_line("link", argv->items);
        link_status = run_process(argv->items);
    }
    link_argv_free(argv);
    if (failed) return 1;
    if (link_status != 0) {
        report_link_failure(link_status, link_options, exe_file);
        return 1;
    }
    return 0;
}

// 把目标文件和 Runtime 静态库链接成可执行文件。
int link_object_file(const char *object_file, const char *exe_file, int static_link,
                            const LinkOptions *link_options) {
    if (!runtime_static_path[0]) {
        fprintf(stderr,
            "error: tap Runtime static library not found; set TAP_RUNTIME_PATH\n"); // 中文：找不到 tap Runtime 静态库；请设置 TAP_RUNTIME_PATH
        return 1;
    }

    LinkArgv argv;
    link_argv_init(&argv);

#if defined(_WIN32) && defined(__MINGW32__)
    // MinGW-w64（目标三元组 x86_64-w64-windows-gnu）：优先用 ld.lld 直接链接。
    //
    // 不用 clang-cl —— 它按 MSVC 目标去找 MSVC 的 CRT 和 .lib，和 MinGW 的
    // msvcrt/UCRT 体系对不上。也不首选 gcc 驱动 —— 它会把 libgcc 拖进来，而 Runtime
    // 已经自带 __main / ___chkstk_ms / i128 的除法辅助符号，链接行里根本不需要 -lgcc。
    // 直接调 ld.lld 就少了一层对 gcc 的依赖。
    // 找不到 ld.lld（老工具链、只有 gcc 的环境）时退回 gcc，行为跟以前一致。
    char lld_path[RUN_PATH_MAX];
    char crt_dir[RUN_PATH_MAX];
    if (find_mingw_link_tools(lld_path, sizeof(lld_path), crt_dir, sizeof(crt_dir))) {
        link_argv_push(&argv, lld_path);
#if defined(__x86_64__)
        // ld.lld 默认能按输入文件的机器类型自己判断，显式给出更稳。
        link_argv_push(&argv, "-m");
        link_argv_push(&argv, "i386pep");
#endif
        link_argv_push(&argv, static_link ? "-Bstatic" : "-Bdynamic");
        link_argv_push(&argv, "-o");
        link_argv_push(&argv, exe_file);
        // crt2.o 必须在最前面：它带入口点，并且引用 __main（由 Runtime 提供）。
        link_argv_push_joined(&argv, crt_dir, "/crt2.o");
        link_argv_push_joined(&argv, crt_dir, "/crtbegin.o");
        link_argv_push_joined(&argv, "-L", crt_dir);
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        // 用户库排在 Runtime 之后、系统库之前：静态链接的符号解析是单向的。
        push_link_options_direct_ld(&argv, link_options);
        // 系统库。ws2_32 提供 winsock 符号；其余是 MinGW 的启动代码和 CRT 例程，
        // 顺序照抄 gcc 的默认链接行。
        link_argv_push(&argv, "-lws2_32");
        link_argv_push(&argv, "-lmingw32");
        link_argv_push(&argv, "-lmingwex");
        link_argv_push(&argv, "-lmsvcrt");
        link_argv_push(&argv, "-lkernel32");
        link_argv_push(&argv, "-lpthread");
        link_argv_push(&argv, "-ladvapi32");
        link_argv_push(&argv, "-lshell32");
        link_argv_push(&argv, "-luser32");
        // 默认清单让生成的 exe 带上清单资源（高 DPI、UCRT 依赖都靠它）；
        // 有些工具链没这个文件，缺了也不影响运行。crtend.o 必须收在所有目标文件之后。
        char manifest[RUN_PATH_MAX];
        int manifest_length = snprintf(manifest, sizeof(manifest), "%s/default-manifest.o", crt_dir);
        if (manifest_length > 0 && (size_t)manifest_length < sizeof(manifest) &&
            runtime_file_exists(manifest)) {
            link_argv_push(&argv, manifest);
        }
        link_argv_push_joined(&argv, crt_dir, "/crtend.o");
    } else {
        // 退回 gcc 驱动：i128 的 __divti3 等符号由 libgcc 提供；MinGW 没有独立的
        // libm（pow 在 CRT 里）。
        const char *linker = "gcc";
        char gcc_path[RUN_PATH_MAX];
        if (!find_program_on_path("gcc.exe", gcc_path, sizeof(gcc_path))) {
            link_argv_free(&argv);
            return report_missing_linker("ld.lld, gcc",
                "install a MinGW-w64 toolchain (it provides gcc and ld) and put its bin "
                "directory on PATH");
        }
        link_argv_push(&argv, linker);
        if (static_link) link_argv_push(&argv, "-static");
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        link_argv_push(&argv, "-o");
        link_argv_push(&argv, exe_file);
        // 用户库排在 Runtime 之后、系统库之前：静态链接的符号解析是单向的。
        push_link_options(&argv, link_options);
        link_argv_push(&argv, "-lws2_32");
    }
#elif defined(_WIN32)
    // MSVC 目标：优先直接调 lld-link，找不到时退回 clang-cl。
    //
    // 两条路的差别只在「谁拼默认清单」：
    //   - lld-link：我们自己给 /subsystem、/machine、compiler-rt 的 builtins；
    //     CRT 靠 Runtime 里的 .drectve（`/DEFAULTLIB:LIBCMT` / `OLDNAMES`），
    //     所以 /MT 与 /MTd 都不用在这里写死，Debug 构建会自动对
    //   - clang-cl：它替我们补这些，链接器默认是 link.exe（`-fuse-ld=lld` 时是 lld-link）
    (void)static_link;
    char lld_link_path[RUN_PATH_MAX];
    char builtins_path[RUN_PATH_MAX];
    if (find_msvc_lld_link(lld_link_path, sizeof(lld_link_path),
                           builtins_path, sizeof(builtins_path))) {
        char out_option[RUN_PATH_MAX + 8];
        int out_length = snprintf(out_option, sizeof(out_option), "/out:%s", exe_file);
        if (out_length < 0 || (size_t)out_length >= sizeof(out_option)) {
            fprintf(stderr, "output file path is too long\n");
            return 1;
        }
        link_argv_push(&argv, lld_link_path);
        link_argv_push(&argv, "/nologo");
        link_argv_push(&argv, msvc_machine_option());
        // 入口点由 CRT 提供：/subsystem:console 时 lld-link 去默认库里找
        // mainCRTStartup（libcmt 里），和 link.exe 的规则一致。
        link_argv_push(&argv, "/subsystem:console");
        link_argv_push(&argv, out_option);
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        // ws2_32 提供 Runtime 里 winsock 的符号（WSAStartup / socket / closesocket）。
        link_argv_push(&argv, "ws2_32.lib");
        // 用户库排在 Runtime 之后、builtins 之前：静态链接的符号解析是单向的。
        push_link_options_lld_link(&argv, link_options);
        // i128 的 __divti3 / __udivti3 / __modti3 / __umodti3 只能来自这里：
        // cl.exe 不支持 __int128，Runtime 编不出这四个助手。
        link_argv_push(&argv, builtins_path);
    } else {
        char output_option[RUN_PATH_MAX + 4];
        int output_length = snprintf(output_option, sizeof(output_option), "/Fe%s", exe_file);
        if (output_length < 0 || (size_t)output_length >= sizeof(output_option)) {
            fprintf(stderr, "output file path is too long\n");
            return 1;
        }
        const char *linker = "clang-cl";
        // 走到这里说明 lld-link 那条路没通（PATH 上没有 lld-link.exe，或有它但找不到
        // 配套的 compiler-rt builtins）。clang-cl 也没有就真的是没有工具链了。
        char clang_cl_path[RUN_PATH_MAX];
        if (!find_program_on_path("clang-cl.exe", clang_cl_path, sizeof(clang_cl_path))) {
            link_argv_free(&argv);
            return report_missing_linker("lld-link, clang-cl",
                "tap needs a linker toolchain: install LLVM (provides lld-link) or the MSVC "
                "build tools, then put its bin directory on PATH");
        }
        // clang-cl 默认按 MSVC 目标链接，不会自动加入 compiler-rt 的 builtins。i128 的
        // 除法/取模会生成 __divti3/__modti3，显式选择 compiler-rt 才能让这些符号在 Windows
        // LLVM 安装中被解析；否则普通的 i128 测试会在最终链接阶段失败。
        // ws2_32.lib 提供 Runtime 里 winsock 的符号（WSAStartup / socket / closesocket 等）。
        link_argv_push(&argv, linker);
        link_argv_push(&argv, "/nologo");
        link_argv_push(&argv, "/MT");
        link_argv_push(&argv, "/clang:-rtlib=compiler-rt");
        // 退路也尽量用 lld-link：clang-cl 只做参数翻译，链接器换成 LLVM 的 lld。
        char fallback_lld_path[RUN_PATH_MAX];
        if (find_program_on_path("lld-link.exe", fallback_lld_path, sizeof(fallback_lld_path))) {
            link_argv_push(&argv, "-fuse-ld=lld");
        }
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        link_argv_push(&argv, output_option);
        link_argv_push(&argv, "ws2_32.lib");
        // 库直接当输入文件；-L 和裸参数由 push_link_options 补 /link 段。
        push_link_options(&argv, link_options);
    }
#elif defined(__APPLE__)
    if (static_link) {
        fprintf(stderr,
            "error: -static is not supported on macOS because libSystem is only available as a dynamic library\n"); // 中文：macOS 不支持完整静态链接
        link_argv_free(&argv);
        return 1;
    }
    // macOS 直接调用 ld 时必须显式传入 SDK、架构和平台版本。
    char sdk_path[RUN_PATH_MAX];
    char sdk_version[64];
    if (macos_sdk_value(
            "TAP_MACOS_SDK_PATH", "xcrun --sdk macosx --show-sdk-path",
            sdk_path, sizeof(sdk_path)) != 0 ||
        macos_sdk_value(
            "TAP_MACOS_SDK_VERSION", "xcrun --sdk macosx --show-sdk-version",
            sdk_version, sizeof(sdk_version)) != 0) {
        link_argv_free(&argv);
        return 1;
    }
#if defined(__aarch64__)
    const char *arch = "arm64";
#elif defined(__x86_64__)
    const char *arch = "x86_64";
#else
    const char *arch = "arm64";
#endif
    link_argv_push(&argv, "ld");
    link_argv_push(&argv, "-o");
    link_argv_push(&argv, exe_file);
    link_argv_push(&argv, object_file);
    link_argv_push(&argv, runtime_static_path);
    push_link_options(&argv, link_options);
    link_argv_push(&argv, "-lSystem");
    link_argv_push(&argv, "-syslibroot");
    link_argv_push(&argv, sdk_path);
    link_argv_push(&argv, "-arch");
    link_argv_push(&argv, arch);
    link_argv_push(&argv, "-platform_version");
    link_argv_push(&argv, "macos");
    link_argv_push(&argv, sdk_version);
    link_argv_push(&argv, sdk_version);
#else
#if defined(__linux__) && !defined(__CYGWIN__)
    // Linux：优先直接调 ld.lld（链接行里没有 cc）。探测不到工具链时回退 cc 驱动，
    // 让驱动自己找 CRT / PT_INTERP / 默认库 —— 行为和引入直连之前一致。
    LinuxLinkTools tools;
    if (!find_linux_link_tools(&tools)) {
        // 没装 lld 包（PATH 上没有 ld.lld），或 CRT / 动态链接器不在已知位置
        // （例如 musl 发行版）都会走到这里。
        char cc_path[RUN_PATH_MAX];
        if (!find_program_on_path("cc", cc_path, sizeof(cc_path))) {
            link_argv_free(&argv);
            return report_missing_linker("ld.lld + CRT startup files, cc",
                "install the lld package (provides ld.lld) or a C compiler driver "
                "(cc) with the C development files (crt1.o / crtbegin.o / libc)");
        }
        if (verbose_commands) {
            fprintf(stderr, "tap: note: ld.lld / CRT / dynamic linker not found; "
                            "falling back to the cc driver\n");
        }
        link_argv_push(&argv, "cc");
        if (static_link) link_argv_push(&argv, "-static");
        link_argv_push(&argv, "-no-pie");
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        link_argv_push(&argv, "-o");
        link_argv_push(&argv, exe_file);
        // 驱动写法：`-Wl,` 必须保留前缀，不能按直连那样拆成裸参数。
        push_link_options_driver(&argv, link_options);
        link_argv_push(&argv, "-lm");
        return finish_link(&argv, link_options, exe_file);
    }
    // 直连路径：CRT 启动文件、PT_INTERP、libgcc / libc 的搜索路径都由
    // find_linux_link_tools() 探测后显式给出。
    link_argv_push(&argv, tools.lld);
    link_argv_push(&argv, "-o");
    link_argv_push(&argv, exe_file);
    // cc 驱动默认会加这三个；缺了不影响运行，但产物和驱动链出来的更一致。
    link_argv_push(&argv, "--build-id");
    link_argv_push(&argv, "--eh-frame-hdr");
    link_argv_push(&argv, "--hash-style=gnu");
    if (static_link) {
        link_argv_push(&argv, "-static");
    } else {
        link_argv_push(&argv, "-dynamic-linker");
        link_argv_push(&argv, tools.interp);
    }
    // 启动文件：crt1.o 带 _start；crtbegin/crtend 由 GCC 提供（.init/.fini 钩子、
    // .eh_frame 注册），-static 下配套的是 crtbeginT.o。
    link_argv_push_path(&argv, tools.crt_dir, "crt1.o");
    link_argv_push_path(&argv, tools.crt_dir, "crti.o");
    if (tools.gcc_dir[0]) {
        const char *begin = "crtbegin.o";
        if (static_link && link_tool_has(tools.gcc_dir, "crtbeginT.o")) begin = "crtbeginT.o";
        link_argv_push_path(&argv, tools.gcc_dir, begin);
    }
    // 库搜索路径：libc / libm 在 CRT 目录或 /usr/lib(64)，libgcc 在 gcc_dir。
    link_argv_push_joined(&argv, "-L", tools.crt_dir);
    if (tools.gcc_dir[0]) link_argv_push_joined(&argv, "-L", tools.gcc_dir);
    link_argv_push(&argv, "-L/usr/lib");
    link_argv_push(&argv, "-L/lib");
    link_argv_push(&argv, "-L/usr/lib64");
    link_argv_push(&argv, "-L/lib64");
    link_argv_push(&argv, object_file);
    link_argv_push(&argv, runtime_static_path);
    // 用户库排在 Runtime 之后、系统库之前：静态链接的符号解析是单向的。
    push_link_options(&argv, link_options);
    link_argv_push(&argv, "-lm"); // 必须在目标文件和静态库之后，否则老 glibc 上 pow 未定义
    if (static_link) {
        link_argv_push(&argv, "--start-group");
        link_argv_push(&argv, "-lgcc");
        if (tools.gcc_dir[0] && link_tool_has(tools.gcc_dir, "libgcc_eh.a")) {
            link_argv_push(&argv, "-lgcc_eh");
        }
        link_argv_push(&argv, "-lc");
        link_argv_push(&argv, "--end-group");
    } else {
        // 照抄 cc 驱动的默认库组：i128 除法的 __divti3 来自 libgcc。
        link_argv_push(&argv, "-lgcc");
        link_argv_push(&argv, "--as-needed");
        link_argv_push(&argv, "-lgcc_s");
        link_argv_push(&argv, "--no-as-needed");
        link_argv_push(&argv, "-lc");
        link_argv_push(&argv, "-lgcc");
        link_argv_push(&argv, "--as-needed");
        link_argv_push(&argv, "-lgcc_s");
        link_argv_push(&argv, "--no-as-needed");
    }
    if (tools.gcc_dir[0]) link_argv_push_path(&argv, tools.gcc_dir, "crtend.o");
    link_argv_push_path(&argv, tools.crt_dir, "crtn.o");
    return finish_link(&argv, link_options, exe_file);
#elif defined(__CYGWIN__)
    // Cygwin：优先直接调 ld.lld（Cygwin 打包的 LLD 自带 COFF 模式），找不到时回退 cc。
    //
    // 不用驱动的原因和 MinGW 一样：驱动只是拼参数，却顺手把 libgcc 拖进来。Cygwin 的
    // libgcc 里的 __divti3 是 GCC 约定，和 LLVM Win64 后端的 libcall 约定（i128 按 byval
    // 指针传、返回值走 XMM0）对不上 —— 一做 i128 除法就崩。Runtime 自带了按 compiler-rt
    // 约定实现的 __divti3 / __udivti3 / __modti3 / __umodti3，链接时优先取我们那份。
    //
    // 静态链接（-static）先走 cc 驱动：直连要换一整套库组（libgcc_s.dll.a → libgcc.a、
    // 去掉 --as-needed、还得自己处理 cygwin1.dll 的静态版），收益不大。
    CygwinLinkTools tools;
    if (!static_link && find_cygwin_link_tools(&tools)) {
        link_argv_push(&argv, tools.lld);
        link_argv_push(&argv, "-m");
        link_argv_push(&argv, "i386pep");
        link_argv_push(&argv, "--tsaware");
        link_argv_push(&argv, "-o");
        link_argv_push(&argv, exe_file);
        // CRT 启动文件：crt0.o 带入口点（WinMainCRTStartup），crtbegin / crtend 由
        // GCC 提供（.init/.fini 钩子、.eh_frame 注册）。
        link_argv_push_path(&argv, tools.lib_dir, "crt0.o");
        if (tools.gcc_dir[0]) link_argv_push_path(&argv, tools.gcc_dir, "crtbegin.o");
        // 搜索路径：libgcc 在 GCC 目录，libc / libcygwin / libm 在 /usr/lib，
        // Windows API 的导入库在 w32api。
        if (tools.gcc_dir[0]) link_argv_push_joined(&argv, "-L", tools.gcc_dir);
        link_argv_push_joined(&argv, "-L", tools.lib_dir);
        if (tools.w32api_dir[0]) link_argv_push_joined(&argv, "-L", tools.w32api_dir);
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        // 用户库排在 Runtime 之后、系统库之前：静态链接的符号解析是单向的。
        push_link_options_cygwin(&argv, link_options, &tools);
        // 和 clang 驱动的默认链接行保持一致。
        link_argv_push(&argv, "--disable-high-entropy-va");
        link_argv_push(&argv, "--disable-nxcompat");
        // 系统库。libgcc 给编译器辅助符号；libc 是 C 运行时；libcygwin 是 Cygwin 的
        // POSIX 层（fork / signal / 路径转换都在里面，socket 也走它）；libm 要显式给，
        // Cygwin 的 pow 在 libm.a 里。
        if (tools.gcc_dir[0]) {
            link_argv_push_path(&argv, tools.gcc_dir, "libgcc.a");
            link_argv_push_path(&argv, tools.gcc_dir, "libgcc_s.dll.a");
        }
        link_argv_push_path(&argv, tools.lib_dir, "libc.a");
        link_argv_push_path(&argv, tools.lib_dir, "libcygwin.a");
        link_argv_push_path(&argv, tools.lib_dir, "libm.a");
        // w32api：Windows API 的导入库。
        const char *w32api_libs[] = {
            "libadvapi32.a", "libshell32.a", "libuser32.a", "libkernel32.a"
        };
        for (size_t i = 0; i < sizeof(w32api_libs) / sizeof(w32api_libs[0]); i++) {
            if (tools.w32api_dir[0]) {
                link_argv_push_path(&argv, tools.w32api_dir, w32api_libs[i]);
            }
        }
        if (tools.gcc_dir[0]) link_argv_push_path(&argv, tools.gcc_dir, "crtend.o");
    } else {
        // 回退 cc 驱动：PATH 上没有 ld.lld，或 CRT / 库不在已知位置时走这里。
        // `-lm` 必须放在目标文件和静态库之后，否则 Cygwin 上 pow 会报未定义符号。
        char cc_path[RUN_PATH_MAX];
        if (!find_program_on_path("cc", cc_path, sizeof(cc_path))) {
            link_argv_free(&argv);
            return report_missing_linker("ld.lld + Cygwin CRT startup files, cc",
                "install the Cygwin lld package (provides ld.lld) or a C compiler driver "
                "(cc) with the C development files (crt0.o / crtbegin.o / libc.a)");
        }
        if (verbose_commands) {
            fprintf(stderr, "tap: note: ld.lld / Cygwin CRT files not found; "
                            "falling back to the cc driver\n");
        }
        link_argv_push(&argv, "cc");
        if (static_link) link_argv_push(&argv, "-static");
        link_argv_push(&argv, object_file);
        link_argv_push(&argv, runtime_static_path);
        link_argv_push(&argv, "-o");
        link_argv_push(&argv, exe_file);
        // 驱动写法：`-Wl,` 必须保留前缀，不能按直连那样拆成裸参数。
        push_link_options_driver(&argv, link_options);
        link_argv_push(&argv, "-lm");
    }
#else
    // 其他 Unix（非 Linux、非 Cygwin、非 macOS）：由 C 编译器驱动选择 CRT、动态链接器
    // 和默认库。`-lm` 必须放在目标文件和静态库之后：glibc 2.34 起 libm 并入了 libc，
    // 但更早的发行版仍需显式链接，否则 Runtime 里的 pow 会报未定义符号。
    link_argv_push(&argv, "cc");
    if (static_link) link_argv_push(&argv, "-static");
    link_argv_push(&argv, "-no-pie");
    link_argv_push(&argv, object_file);
    link_argv_push(&argv, runtime_static_path);
    link_argv_push(&argv, "-o");
    link_argv_push(&argv, exe_file);
    push_link_options(&argv, link_options);
    link_argv_push(&argv, "-lm");
#endif
#endif

    return finish_link(&argv, link_options, exe_file);
}

// 先写出临时目标文件，再链接为指定可执行文件。
