#ifndef TAP_RUNTIME_H
#define TAP_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

// tap 的内建 String ABI，字段顺序必须与编译器生成的 `{ i8*, i64 }` 完全一致。
// data 指向 UTF-8 字节缓冲区；length 是有效字节数，不包含为兼容 C API 保留的尾部 NUL。
// String 可以保存内嵌 NUL，因此普通字符串操作必须使用 length，不能改用 strlen。
// data 在 length == 0 时也必须指向可读的零结尾缓冲区。
// 注意：c_string 在 C ABI 中仍是裸 `const char *`，不是下面这个结构体。
typedef struct String {
    const char *data;
    uint64_t length;
} String;

// ---- String 跨 C ABI 的约定（必须遵守，否则 Windows 上会崩） ----
//
// String 是 16 字节结构体。Windows x64 的 C ABI 把这种大小的结构体**参数按引用传**
// （byval）、**返回值走 sret 隐藏指针**；而 LLVM 对 IR 里裸的 `{ ptr, i64 }` 聚合是
// 按寄存器传的（参数 RCX:RDX、返回 RAX:RDX）。C ABI 的 lowering 由前端负责，后端不会
// 替裸聚合补 byval/sret。SysV（Linux x86-64）和 AAPCS64（macOS ARM64）上两者恰好一致，
// Win64 上则完全对不上——2026-10 的 Windows CI 全红就是这么来的。
//
// 因此 Runtime 的 C ABI **一律按指针传 String**，不用按值结构体：
//   - 入参：`const String *value`
//   - 返回：`void f(String *out, ...)`，out 是第一个参数，**无条件写入**（失败写空串）
// 指针在所有目标 ABI 上都是同一个整数寄存器/槽位，所以这份 ABI 是可移植的。
// 编译器只在 extern 边界做这个 lowering；tap 内部函数仍按值传结构体（两端都是
// tap 生成的，LLVM 对裸聚合的处理自洽）。
//
// Shared-library builds export the stable C ABI on Windows.
#if defined(_WIN32) && defined(TAP_RUNTIME_SHARED)
#define TAP_RUNTIME_API __declspec(dllexport)
#else
#define TAP_RUNTIME_API
#endif

TAP_RUNTIME_API int32_t __tap_read_key(void);

TAP_RUNTIME_API int32_t __tap_sleep_ms(int32_t milliseconds);

TAP_RUNTIME_API int32_t __tap_clear_screen(void);

TAP_RUNTIME_API int32_t __tap_random(int32_t maximum);

// 操作系统密码学随机数：填满 buffer 的 length 个字节；成功返回 0，取不到随机源返回 -1。
TAP_RUNTIME_API int32_t __tap_secure_random(uint8_t *buffer, size_t length);

// 当前 Unix 时间戳（UTC，自 1970-01-01 起的毫秒数）；取不到时钟时返回 -1。
TAP_RUNTIME_API int64_t __tap_time_now_millis(void);

// 单调时钟毫秒数：起点未指定，只保证不回退；用于测量耗时。
TAP_RUNTIME_API int64_t __tap_monotonic_millis(void);

// 把 Windows 控制台切到 UTF-8 代码页，避免 UTF-8 输出被按 GBK 解释成乱码。
// 其他平台是空操作。由生成的入口 main 在最开始调用。
// TAP_RUNTIME_API void __tap_init_console(void);

TAP_RUNTIME_API void __tap_init_args(int32_t argc, char **argv);
TAP_RUNTIME_API int32_t __tap_argc(void);
TAP_RUNTIME_API void __tap_arg(String *out, int32_t index);

TAP_RUNTIME_API void __tap_env_var(String *out, const String *name);
TAP_RUNTIME_API int32_t __tap_envc(void);
TAP_RUNTIME_API void __tap_env(String *out, int32_t index);

// 从借用的 C 零结尾字符串构造 String；通过 strlen 计算长度，NULL 转为空字符串。
// 结果不复制缓冲区，调用方必须保证原始指针在 String 使用期间保持有效。
TAP_RUNTIME_API void __tap_string_from_c(String *out, const char *value);

// 按 UTF-8 原始字节读取字符串；越界时终止程序。
TAP_RUNTIME_API uint8_t __tap_string_byte_at(const String *value, int64_t index);
// 返回 UTF-8 字符数；合法 UTF-8 按 Unicode 码点计数，非法字节按一个字符计数。
TAP_RUNTIME_API uint64_t __tap_string_char_count(const String *value);
// 返回 [start, end) 字节区间的新字符串；非法边界时终止程序。
TAP_RUNTIME_API void __tap_string_slice(
    String *out, const String *value, int64_t start, int64_t end);
// 按 UTF-8 编码字节序比较两个字符串。
TAP_RUNTIME_API int32_t __tap_string_compare(
    const String *left, const String *right);
// 拼接两个字符串；结果由 Runtime 持有到进程退出。
TAP_RUNTIME_API void __tap_string_concat(
    String *out, const String *left, const String *right);
// 判断 value 是否包含 needle（按字节匹配）。needle 为空串时总是返回 1。
TAP_RUNTIME_API int32_t __tap_string_contains(
    const String *value, const String *needle);
// 判断 value 是否以 prefix 开头。prefix 长度超过 value 时返回 0。
TAP_RUNTIME_API int32_t __tap_string_starts_with(
    const String *value, const String *prefix);
// 判断 value 是否以 suffix 结尾。suffix 长度超过 value 时返回 0。
TAP_RUNTIME_API int32_t __tap_string_ends_with(
    const String *value, const String *suffix);
// 把 value 中所有 from 的出现替换为 to；结果由 Runtime 持有到进程退出。
// from 为空串时返回 value 的副本（不无限插入）。
TAP_RUNTIME_API void __tap_string_replace(
    String *out, const String *value, const String *from, const String *to);
// 判断整个字符串是否为合法 UTF-8；空串返回 1。
TAP_RUNTIME_API int32_t __tap_string_is_valid_utf8(const String *value);
// 按码点下标读取一个字符；非法字节返回 U+FFFD，下标越界时终止程序。
TAP_RUNTIME_API uint32_t __tap_string_char_at(const String *value, int64_t index);
// 按码点下标复制 [start, end) 区间；越界时终止程序。
TAP_RUNTIME_API void __tap_string_char_slice(
    String *out, const String *value, int64_t start, int64_t end);
// 去掉 ASCII 空白：mode 0 = 两侧，1 = 只有开头，2 = 只有结尾。
TAP_RUNTIME_API void __tap_string_trim(
    String *out, const String *value, int32_t mode);
// 按字节查找子串，返回字节偏移；找不到返回 -1。空 needle：find 返回 0，rfind 返回长度。
TAP_RUNTIME_API int64_t __tap_string_find(
    const String *value, const String *needle);
TAP_RUNTIME_API int64_t __tap_string_rfind(
    const String *value, const String *needle);
// 从给定字节偏移开始查找 needle 第一次出现的位置；负偏移或超过长度返回 -1，
// 空 needle 在 offset <= length 时返回 offset。
TAP_RUNTIME_API int64_t __tap_string_find_from(
    const String *value, const String *needle, int64_t offset);
// 重复 count 次；count <= 0 时返回空串。
TAP_RUNTIME_API void __tap_string_repeat(
    String *out, const String *value, int64_t count);
// 按字符（码点）反转，不会拆散多字节序列。
TAP_RUNTIME_API void __tap_string_reverse(String *out, const String *value);
// ASCII 大小写转换，非 ASCII 字节原样保留。
TAP_RUNTIME_API void __tap_string_to_upper_ascii(
    String *out, const String *value);
TAP_RUNTIME_API void __tap_string_to_lower_ascii(
    String *out, const String *value);
// 引用计数。String 是值类型，每次拷贝由 Codegen 显式 retain；存储位置销毁时 release，
// 归零才真正 free。字符串字面量带只读头（refcount = STATIC），两个入口都是 no-op。
// 参数按本文件顶部的 String ABI 约定传指针（Codegen 侧的调用点自动降级）。
TAP_RUNTIME_API void __tap_string_retain(const String *value);
TAP_RUNTIME_API void __tap_string_release(const String *value);
// 当前仍然存活的 Runtime 字符串缓冲区数量。只用于诊断和测试：泄漏在 RSS 上要跑很久
// 才看得出来，计数器能当场断言「作用域结束后回到基线」。
TAP_RUNTIME_API uint64_t __tap_string_live_count(void);
// 当前仍然存活的堆块数量（只统计 __tap_malloc / __tap_realloc / __tap_free 这条路，
// 也就是 tap 侧 memory.malloc 分配的缓冲区）。同样是给测试做泄漏断言用的。
TAP_RUNTIME_API uint64_t __tap_live_alloc_count(void);
// 当前还开着的目录 / 套接字数量。堆块计数看不出这两类资源（Dir 的句柄是 Runtime 私有
// 结构，Socket 只是一枚 fd），所以各自单独计数给测试断言用。
TAP_RUNTIME_API uint64_t __tap_live_dir_count(void);
TAP_RUNTIME_API uint64_t __tap_live_socket_count(void);
// 把标量格式化为 Runtime 管理的字符串。
TAP_RUNTIME_API void __tap_format_i64(String *out, int64_t value);
TAP_RUNTIME_API void __tap_format_u64(String *out, uint64_t value);
// 128 位整数通过高、低两个 64 位无符号半部传递，保持 Windows/Cygwin ABI 可移植。
TAP_RUNTIME_API void __tap_format_i128(String *out, uint64_t low, uint64_t high);
TAP_RUNTIME_API void __tap_format_u128(String *out, uint64_t low, uint64_t high);
TAP_RUNTIME_API void __tap_format_bool(String *out, int32_t value);
// 把 Unicode 码点编码为 UTF-8 字符串；非法码点会终止程序。
TAP_RUNTIME_API void __tap_format_char(String *out, uint32_t value);
// 把字符串的指定字节数复制到调用方提供的缓冲区；调用方保证两端空间足够。
TAP_RUNTIME_API int32_t __tap_string_copy_bytes(
    const String *value, uint8_t *destination, size_t length);
// 把指定长度的字节复制为 Runtime 管理的字符串并补尾部 NUL；允许内容包含 NUL。
TAP_RUNTIME_API void __tap_bytes_to_string(
    String *out, const uint8_t *data, size_t length);
// 把 double 渲染成最短的、能往返的十进制字符串；结果由 Runtime 管理。
// 非有限值输出 "inf" / "-inf" / "nan"。
TAP_RUNTIME_API void __tap_format_f64(String *out, double value);
// 把 float 渲染成最短的、能往返的十进制字符串。
TAP_RUNTIME_API void __tap_format_f32(String *out, float value);

// 打开文件；失败返回 NULL。mode 与 C 的 fopen 一致，调用方应带 b，
// 否则 Windows 上会把 \n 翻译成 \r\n。
TAP_RUNTIME_API void *__tap_file_open(const String *path, const String *mode);
// 句柄是否有效；句柄为 NULL 时返回 0。
TAP_RUNTIME_API int32_t __tap_file_is_open(void *handle);
// 读取最多 count 个字节；返回 Runtime 管理的字符串，末尾或失败时为空串。
TAP_RUNTIME_API void __tap_file_read(String *out, void *handle, uint64_t count);
// 读取最多 count 个字节写进调用方缓冲区（不经过字符串分配）；
// 返回实际读到的字节数，已到末尾或读取失败返回 0，句柄无效返回 -1。
TAP_RUNTIME_API int64_t __tap_file_read_into(void *handle, uint8_t *buffer, uint64_t count);
// 写入字符串的全部字节；返回实际写入的字节数，失败返回 -1。
TAP_RUNTIME_API int64_t __tap_file_write(void *handle, const String *data);
// 写入裸字节缓冲区（不要求 NUL 结尾）；返回实际写入的字节数，失败返回 -1。
TAP_RUNTIME_API int64_t __tap_file_write_bytes(void *handle, const uint8_t *data, uint64_t length);
// 关闭文件；成功返回 0。
TAP_RUNTIME_API int32_t __tap_file_close(void *handle);
// 是否已读到文件末尾；句柄无效时返回 0。
TAP_RUNTIME_API int32_t __tap_file_eof(void *handle);
// 删除文件；成功返回 0。
TAP_RUNTIME_API int32_t __tap_file_remove(const String *path);

// 格式化输出到标准输出 / 标准错误（内部是 vfprintf(stdout/stderr, ...)）；
// 返回写出的字符数，出错为负。变参 ABI 与 printf 一致，格式串和实参的对应关系由调用方保证。
// 流固定在 Runtime 侧：tap 拿不到 libc 的 FILE*，而变参转发又插不进取流句柄的调用。
TAP_RUNTIME_API int32_t __tap_printf(const char *format, ...);
TAP_RUNTIME_API int32_t __tap_eprintf(const char *format, ...);

// Prelude 的 print 专用入口。
//
// 和 __tap_printf 的区别在**调用方**，不在实现：print 的模板在编译期就被改写成 `%s` 序列
// （`{}` 逐个替换、实参转成 String），运行时拿到的已经是 C 格式串。分两个符号是为了让 ABI
// 上能区分两条路径 —— printf 收原始 C 格式串，print 只收编译器改写过的模板；将来 print
// 要做行缓冲或更宽的格式支持时，只改这里，不动 printf。
TAP_RUNTIME_API int32_t __tap_print(const char *template, ...);

// 把格式化结果写进一个新字符串并返回（等价于把 printf 的输出收进 String）。
//
// 和 __tap_printf 共用同一套格式串语义；返回值经 sret（第一个参数）传出，tap 侧声明成
// `extern fn __tap_sprintf(format: c_string, ...): String`。
TAP_RUNTIME_API void __tap_sprintf(String *out, const char *format, ...);

// 同上，但收的是编译器改写过的 `{}` 模板（已换成 `%s`、实参已转成 String），供 std.io 的
// format 使用。和 __tap_sprintf 分成两个入口，理由与 __tap_print / __tap_printf 相同：
// 语义不同，将来只改一条路径时不会互相牵动。
TAP_RUNTIME_API void __tap_format(String *out, const char *template, ...);

// 目录遍历：打开时读入全部条目名并排序（不含 "." 和 ".."）。
// 名字由 Runtime 持有，__tap_dir_close 之后失效。
TAP_RUNTIME_API void *__tap_dir_open(const String *path);
TAP_RUNTIME_API void __tap_dir_next(String *out, void *handle);
TAP_RUNTIME_API int32_t __tap_dir_is_open(void *handle);
TAP_RUNTIME_API int32_t __tap_dir_close(void *handle);

// path 是不是目录；不存在或不是目录都返回 0。
TAP_RUNTIME_API int32_t __tap_path_is_directory(const String *path);

// path 是不是符号链接（Windows 上包括目录联接），不跟随链接本身；不存在返回 0。
// 递归删除目录树之前先问它：is_dir 跟随链接，不查会把链接目标里的文件删掉。
TAP_RUNTIME_API int32_t __tap_path_is_symlink(const String *path);

// 建符号链接 link_path -> target；成功返回 0。
// Windows 需要管理员权限或开发者模式，失败时调用方应回退到复制。
TAP_RUNTIME_API int32_t __tap_symlink(
    const String *target, const String *link_path);

// 建目录；已存在且确实是目录也算成功。同名路径是普通文件时返回 -1。
TAP_RUNTIME_API int32_t __tap_make_directory(const String *path);

// 删除文件或空目录；成功返回 0。
TAP_RUNTIME_API int32_t __tap_remove_entry(const String *path);

// 去掉只读属性；成功返回 0，路径不存在返回 -1。
// 递归删除目录树之前要调它：Git for Windows 把 .git/objects 里的文件设成只读，
// 不清掉属性会在中途「拒绝访问」。
TAP_RUNTIME_API int32_t __tap_make_writable(const String *path);

// 打印 `panic: <message>` 并以状态 1 终止；不会返回。
TAP_RUNTIME_API int32_t __tap_panic(const String *message);
// 以指定状态码终止程序；不会返回。走 libc 的 exit，标准库缓冲区会被刷新。
TAP_RUNTIME_API int32_t __tap_exit(int32_t code);

// ---- 进程 / 子命令 ----
//
// 薄包装 libc 的 system / popen / pclose。句柄是 FILE*（跨模块用 void* 表示）。
// 注意：popen 返回的 FILE* **没有**登记进 open_files 表，所以 __tap_file_read
// 读不到内容——它按 slot 表校验句柄。读管道输出用下面的 __tap_stream_read，
// 它不做登记、直接对传入的 FILE* 做 fread。

// 运行一条 shell 命令，返回 wait status：0 表示命令成功退出，非 0 表示命令不存在、
// 非零退出或被信号打断。判断「成不成功」用 `status != 0`。
// （POSIX 下是被 << 8 编码过的 wait status，Windows 下是直接退出码。）
TAP_RUNTIME_API int32_t __tap_system(const String *command);
// 打开管道，返回不透明句柄（只读 "r" / 只写 "w"）；失败返回 NULL。
TAP_RUNTIME_API void *__tap_popen(const String *command, const String *mode);
// 关闭管道并等待子进程，返回 wait status（语义同 __tap_system）。
TAP_RUNTIME_API int32_t __tap_pclose(void *stream);
// 从一个已打开的流（popen 返回的管道）读取最多 count 字节；不做 slot 表登记。
// POSIX/Cygwin 直接对底层描述符做一次 read，Windows 使用 fread；空句柄、读失败
// 或到末尾时返回空串。
TAP_RUNTIME_API void __tap_stream_read(String *out, void *stream, uint64_t count);
// 句柄是否为空指针：NULL 返回 1，否则 0。popen 失败时用来判断。
TAP_RUNTIME_API int32_t __tap_ptr_is_null(void *pointer);
// 把 system / pclose 的状态码转换为进程退出码；进程被信号终止或状态无效时返回 -1。
TAP_RUNTIME_API int32_t __tap_process_exit_code(int32_t status);
// 判断进程是否被信号终止；Windows 或状态无效时返回 0。
TAP_RUNTIME_API int32_t __tap_process_was_signaled(int32_t status);

// ---- 直接 spawn 子进程（跨平台） ----
//
// 和上面的 system / popen 不同，这条路径**不经过 shell**：程序名和参数逐项交给
// 平台 API（POSIX 的 fork+execvp、Windows 的 CreateProcessW），所以空格、引号、
// 中文路径都不需要调用方操心。平台差异全部收在 runtime/src/process.c。
//
// arguments / env 都是 '\0' 分隔的扁平 String（元素内的 NUL 无法表达，C 侧接不了
// 「String 数组」）：tap 每追加一个元素就补一个 '\0'，末尾那个不计入。
//   arguments = "-c\0echo hi\0"   → argv = [program, "-c", "echo hi"]
//   env       = "K=V\0"           → 在父进程环境之上覆盖 K
// mode：0 = 捕获 stdout/stderr，1 = 继承父进程标准流（实时显示）。
// 返回不透明结果句柄；只有无法建立进程（内存 / 管道失败）时返回 NULL。
TAP_RUNTIME_API void *__tap_process_run(const String *program,
                                        const String *arguments,
                                        const String *env,
                                        const String *working_dir,
                                        int32_t mode);
// 退出码：正常退出是 0..255，被信号 / 异常终止是 -1，
// 程序不存在是 127（两平台一致）。
TAP_RUNTIME_API int32_t __tap_process_status(void *handle);
// 捕获到的 stdout / stderr；继承模式或句柄无效时返回空串。
TAP_RUNTIME_API void __tap_process_stdout(String *out, void *handle);
TAP_RUNTIME_API void __tap_process_stderr(String *out, void *handle);
// 捕获到的 stdout / stderr 的字节数；句柄无效返回 0。
TAP_RUNTIME_API uint64_t __tap_process_stdout_length(void *handle);
TAP_RUNTIME_API uint64_t __tap_process_stderr_length(void *handle);
// 把捕获到的 stdout / stderr 复制进调用方缓冲区，返回实际复制的字节数。
TAP_RUNTIME_API uint64_t __tap_process_stdout_into(void *handle, uint8_t *buffer, uint64_t capacity);
TAP_RUNTIME_API uint64_t __tap_process_stderr_into(void *handle, uint8_t *buffer, uint64_t capacity);
// 释放整份结果；句柄随即可失效。成功返回 0。
TAP_RUNTIME_API int32_t __tap_process_free(void *handle);

// 当前平台：0 = POSIX，1 = Windows。tap 没有条件编译，需要平台分支时只能靠它。
TAP_RUNTIME_API int32_t __tap_platform(void);

// 浮点幂，指数可为小数或负数；底层是 C 库的 pow（需要 libm）。
TAP_RUNTIME_API double __tap_pow_f64(double base, double exponent);

// 分配堆内存；size 为 0 时 Runtime 会按 1 字节处理。
TAP_RUNTIME_API void *__tap_malloc(size_t size);
// 调整堆内存大小；size 为 0 时 Runtime 会按 1 字节处理。
TAP_RUNTIME_API void *__tap_realloc(void *pointer, size_t size);
// 释放 Runtime 分配的堆内存；NULL 指针安全无操作，返回 0。
TAP_RUNTIME_API int32_t __tap_free(void *pointer);

// ---- TCP 套接字（IPv4） ----
//
// 平台差异（POSIX 的 BSD socket / Windows 的 winsock）全部收在这一层：winsock 要先
// WSAStartup、句柄是 64 位 SOCKET、关闭要用 closesocket，而 tap 没有条件编译。
//
// 句柄统一是 int64：POSIX 下是 int fd，Windows 下是 SOCKET；**负值表示无效**。
// 地址缓冲区是调用方提供的 16 字节 sockaddr_in（两平台的 family / port / addr
// 字节布局一致），Runtime 不分配内存。
// 约定：0 表示成功、-1 表示失败；recv / send 返回字节数（0 表示对端已关闭），-1 表示失败。

TAP_RUNTIME_API int64_t __tap_socket_create(void);
TAP_RUNTIME_API int32_t __tap_socket_bind(
    int64_t handle, const uint8_t *address, uint32_t length);
TAP_RUNTIME_API int32_t __tap_socket_listen(int64_t handle, int32_t backlog);
TAP_RUNTIME_API int64_t __tap_socket_accept(int64_t handle);
TAP_RUNTIME_API int32_t __tap_socket_connect(
    int64_t handle, const uint8_t *address, uint32_t length);
TAP_RUNTIME_API int32_t __tap_socket_getsockname(
    int64_t handle, uint8_t *address, uint32_t *length);
TAP_RUNTIME_API int64_t __tap_socket_recv(
    int64_t handle, uint8_t *buffer, uint64_t length);
TAP_RUNTIME_API int64_t __tap_socket_send(
    int64_t handle, const uint8_t *buffer, uint64_t length);
// 发送字符串的全部字节（不含结尾 NUL）。
TAP_RUNTIME_API int64_t __tap_socket_send_text(
    int64_t handle, const String *data);
TAP_RUNTIME_API int32_t __tap_socket_close(int64_t handle);

#endif
