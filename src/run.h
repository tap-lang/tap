#ifndef RUN_H
#define RUN_H

#include "codegen.h"

// 用户从命令行传下来的链接参数，按出现顺序保存。
//
// 顺序有语义：静态链接的符号解析是单向的，`-l` 必须排在目标文件和 Runtime
// 静态库之后，`-L` 也必须排在依赖它的 `-l` 之前。所以这里不能用集合，只能保序。
typedef enum {
    LINK_ARG_LIBRARY,     // -l<名字>，只存库名，不含 -l 前缀
    LINK_ARG_SEARCH_DIR,  // -L<目录>，只存目录
    LINK_ARG_RAW          // -Wl,<参数>，只存 -Wl, 之后的部分，原样交给链接器
} LinkArgKind;

// 一条链接参数：kind 是类别，value 是去掉前缀后的内容（名字 / 目录 / 裸参数）。
typedef struct {
    LinkArgKind kind;
    char *value;
} LinkArg;

// 保序的链接参数表，容量按 2 倍增长。
typedef struct {
    LinkArg *items;
    int count;
    int capacity;
} LinkOptions;

// 置空表。栈上声明 LinkOptions 后先调用一次即可，不必 memset。
void link_options_init(LinkOptions *options);
// 追加一条参数，value 会被复制一份。内存不足时返回非 0。
int link_options_add(LinkOptions *options, LinkArgKind kind, const char *value);
// 表为空（或指针为空）时返回 1。各平台拼链接行前都先问这一句。
int link_options_is_empty(const LinkOptions *options);
// 释放所有参数并复位成空表，可重复调用。
void link_options_free(LinkOptions *options);

// `-v`：把 tap 实际执行的外部命令（链接、lli、运行产物）回显到 stderr。
//
// 用全局开关而不是逐层传参 —— 只有三个调用点需要它，而它们都在这个文件里。
// 输出走 stderr 是硬要求：`tap run -v prog.tp > out.txt` 时 out.txt 里必须只有
// 程序自己的输出。
void set_verbose_commands(int enabled);

// 根据编译器路径或 TAP_RUNTIME_PATH 解析 Runtime 库位置。
void configure_runtime(const char *compiler_path);

// 编译成可执行文件：临时目标文件写编译器自己的临时目录，产物落在 exe_file。
int compile_to_executable(CodeGenContext *context, const char *exe_file, int static_link,
                          const LinkOptions *link_options);

// 编译并立即执行。exe_file 为 NULL 时产物留在临时目录里，跑完即删。
int compile_and_run(CodeGenContext *context, const char *exe_file,
                    int program_argc, char **program_argv, int static_link,
                    const LinkOptions *link_options);

// 不经链接器：把模块写成临时 IR 交给 lli 解释执行，Runtime 动态库用 --load / --dlopen 加载。
int run_with_lli(CodeGenContext *context);

// 把 `tap new ...` 转发给 tapm。forwarded_argv[0] 是 "new"，其后是原样透传的参数。
// 返回 tapm 的退出码；找不到 tapm 时打印提示并返回 1。
int run_tapm(const char *compiler_path, int forwarded_argc, char **forwarded_argv);

#endif
