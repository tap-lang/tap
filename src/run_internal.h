#ifndef RUN_INTERNAL_H
#define RUN_INTERNAL_H

// run 模块的内部接口：三个 .c 之间的共享声明。
//
// run.c 原本是 2023 行的单文件，按「入口 / 进程与临时文件 / 链接」切成三块：
//
//     run.c          入口：Runtime 配置、tapm 转发、编译与运行
//     run_support.c  工具：临时目录、进程执行、PATH 查找、命令行回显
//     run_link.c     链接：链接器参数拼装、工具链探测、link_object_file
//
// 对外仍然只有 run.h 里那几个函数。这个头文件只给这三个 .c 用，不进公开面。

#include "run.h"

// 平台相关的路径长度、路径分隔符和 tapm 可执行文件名。
//
// 三个 .c 都要用，放这里免得各自重复一遍平台判断。注意 RUN_PATH_MAX 决定了一堆
// 栈上缓冲的大小，不能随手改小。
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <windows.h>
#define RUN_PATH_MAX MAX_PATH
#define PATH_LIST_SEPARATOR ';'
#define TAPM_PROGRAM_NAME "tapm.exe"
#else
#include <limits.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define RUN_PATH_MAX PATH_MAX
#define PATH_LIST_SEPARATOR ':'
#define TAPM_PROGRAM_NAME "tapm"
extern char **environ;
#endif

// Runtime 路径由 configure_runtime 初始化一次，之后所有输出模式复用。
extern char runtime_static_path[RUN_PATH_MAX];
extern char runtime_shared_path[RUN_PATH_MAX];

// tap 自己所在的目录（规范化后），同样只算一次。分发包里连接器、compiler-rt
// builtins、CRT 导入库都按这个位置摆放，链接时先在这里找。
extern char compiler_install_dir[RUN_PATH_MAX];

// `-v` 的命令回显开关。定义在 run.c，由 set_verbose_commands 设置。
extern int verbose_commands;

// 本次编译 / 运行产生的临时文件路径集合。
typedef struct {
    char directory[RUN_PATH_MAX];       // 临时目录
    char ir_file[RUN_PATH_MAX];         // 临时 LLVM IR
    char object_file[RUN_PATH_MAX];     // 临时目标文件
    char executable_file[RUN_PATH_MAX]; // 临时可执行文件
} TempWorkspace;

// ---- run_support.c ----

// 复制字符串。不用 strdup：MSVC 下它是弃用符号。
char *duplicate_string(const char *text);

// 文件存在且可读。
int runtime_file_exists(const char *path);

// 拼接 Runtime 候选路径，只有文件存在时才写入 output。
int find_runtime_file(char *output, size_t output_size,
                      const char *directory, const char *filename);

// 建一个本次编译专用的临时目录，并算好 IR / 目标文件 / 可执行文件的路径。
int create_temp_workspace(TempWorkspace *workspace);
// 删除中间产物和临时目录。`-v` 下只打印路径、不删（回显出来的命令还要能照着跑）。
int cleanup_temp_workspace(TempWorkspace *workspace);

// 执行外部命令，返回它的退出码。
int run_process(char *const argv[]);

// `-v` 时把要执行的命令回显到 stderr。
void print_command_line(const char *label, char *const argv[]);

// path 是不是可执行文件。
int is_executable_file(const char *path);

// 在 PATH 里找程序；找到时把完整路径写进 output。
int find_program_on_path(const char *name, char *output, size_t output_size);

// ---- run_link.c ----

// 把目标文件和 Runtime 静态库链接成可执行文件。
int link_object_file(const char *object_file, const char *exe_file, int static_link,
                     const LinkOptions *link_options);

#endif // RUN_INTERNAL_H
