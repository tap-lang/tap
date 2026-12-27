#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "lexer.h"
#include "parser.h"
#include "module.h"
#include "prelude.h"
#include "tagged.h"
#include "generics.h"
#include "names.h"
#include "sema.h"
#include "borrow.h"
#include "codegen.h"
#include "run.h"
#include "helpers.h"
#include "version.h"
#include "lsp_dump.h"

// 帮助信息的语言跟环境变量走。优先级和 POSIX 的 locale 一致：
// LC_ALL > LC_MESSAGES > LANG，第一个非空值说了算；只有 `zh*` 用中文，
// 其余（`C` / `POSIX` / 未设置 / 其他语言）一律英文。
// 注意这里不能只读 LANG：CI 和不少容器会设 `LC_ALL=C` 来钉死输出，
// 那时即使 LANG=zh_CN.UTF-8 也应该按英文走。
static int help_wants_chinese(void) {
    static const char *const vars[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
    for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
        const char *value = getenv(vars[i]);
        if (value == NULL || value[0] == '\0') continue;
        return (value[0] == 'z' || value[0] == 'Z') && (value[1] == 'h' || value[1] == 'H');
    }
    return 0;
}

// 打印用法（中文）
static void print_usage_zh(void) {
    printf("用法: tap [选项] <源文件>\n");
    printf("      tap run [选项] <源文件> [-- 程序参数...]\n");
    printf("      tap check [选项] <源文件>\n");
    printf("命令:\n");
    printf("  run               编译为本地可执行文件并运行\n");
    printf("  check             只做编译期检查（词法/语法/类型/借用），不产出、不链接\n");
    printf("选项:\n");
    printf("  -h, --help        显示此帮助信息\n");
    printf("  -o <文件>         指定输出文件\n");
    printf("  -static           静态链接生成的本地可执行文件\n");
    printf("  -emit-llvm-ir     生成LLVM IR代码\n");
    printf("  -emit-obj         生成目标文件\n");
    printf("  -emit-wasm        生成WebAssembly目标文件\n");
    printf("  --target <triple> 指定目标三元组（如 x86_64-unknown-none）\n");
    printf("  --freestanding    裸机模式：不注入 prelude、不生成包装 main，入口由链接器指定\n");
    printf("  -fno-pic          关闭位置无关代码（内核用静态重定位）\n");
    printf("  -mcmodel=<模型>   代码模型：small / kernel / medium / large\n");
    printf("  -mno-red-zone     禁用 System V 红区（内核中断使用同一内核栈时必须关闭）\n");
    printf("  -mgeneral-regs-only 禁用 XMM/x87 等浮点/向量寄存器（x86_64 内核用，配合 -O2）\n");
    printf("  --no-runtime-checks 关闭运行时检查（越界/空指针/除零等）与 String 引用计数插桩\n");
    printf("  -O0/-O1/-O2/-O3/-Os 优化级别（-O 等价 -O2，默认 -O0 不优化）\n");
    printf("  -l<名字>          链接库；可重复，顺序即命令行顺序\n");
    printf("  -L<目录>          追加库搜索路径；可重复\n");
    printf("  -Wl,<参数>        把参数透传给链接器，逗号分隔多个\n");
    printf("  -lex              只输出词法分析结果\n");
    printf("  -parse            只输出语法分析结果\n");
    printf("  --dump-symbols    把符号声明导出为 JSON（供 LSP 使用）\n");
    printf("  -g                生成调试信息（DWARF 行号表），可用 gdb / lldb 调试\n");
    printf("  -run-lli          生成LLVM IR并使用lli运行程序\n");
    printf("  -v, --verbose     把实际执行的链接/运行命令回显到 stderr\n");
    printf("  -V, --version     显示版本号\n");
}

// 打印用法（英文，默认）
static void print_usage_en(void) {
    printf("Usage: tap [options] <source file>\n");
    printf("       tap run [options] <source file> [-- program args...]\n");
    printf("       tap check [options] <source file>\n");
    printf("Commands:\n");
    printf("  run               compile to a native executable and run it\n");
    printf("  check             compile-time checks only (lex/parse/type/borrow); writes\n");
    printf("                    nothing and does not link\n");
    printf("Options:\n");
    printf("  -h, --help        show this help\n");
    printf("  -o <file>         set the output file\n");
    printf("  -static           link the native executable statically\n");
    printf("  -emit-llvm-ir     emit LLVM IR\n");
    printf("  -emit-obj         emit an object file\n");
    printf("  -emit-wasm        emit a WebAssembly object file\n");
    printf("  --target <triple> set the target triple (e.g. x86_64-unknown-none)\n");
    printf("  --freestanding    bare-metal mode: no prelude, no main wrapper; entry set by linker\n");
    printf("  -fno-pic          disable position-independent code (static relocations for kernels)\n");
    printf("  -mcmodel=<model>  code model: small / kernel / medium / large\n");
    printf("  -mno-red-zone     disable the System V red zone (required for kernel stacks on interrupt)\n");
    printf("  -mgeneral-regs-only keep generated code on general-purpose registers (no XMM/x87; x86_64 kernels)\n");
    printf("  --no-runtime-checks disable runtime checks (bounds/null/div-zero) and String refcount calls\n");
    printf("  -O0/-O1/-O2/-O3/-Os set optimization level (-O means -O2; default -O0)\n");
    printf("  -l<name>          link a library; repeatable, order follows the command line\n");
    printf("  -L<dir>           add a library search directory; repeatable\n");
    printf("  -Wl,<arg>         pass <arg> through to the linker, comma-separated\n");
    printf("  -lex              print the lexer output only\n");
    printf("  -parse            print the parser output only\n");
    printf("  --dump-symbols    export symbol declarations as JSON (for LSP)\n");
    printf("  -g                emit debug info (DWARF line table) for gdb / lldb\n");
    printf("  -run-lli          generate LLVM IR and run it with lli\n");
    printf("  -v, --verbose     echo the link/run commands actually executed to stderr\n");
    printf("  -V, --version     print the version\n");
}

// 打印用法：按环境变量里的语言选中文或英文。
static void print_usage(void) {
    if (help_wants_chinese()) {
        print_usage_zh();
    } else {
        print_usage_en();
    }
}

// 把 -mcmodel=<模型> 的取值映射到 LLVM 的代码模型枚举。不认识返回 0。
static int parse_code_model(const char *value, LLVMCodeModel *out) {
    if (strcmp(value, "default") == 0) { *out = LLVMCodeModelDefault; return 1; }
    if (strcmp(value, "tiny") == 0) { *out = LLVMCodeModelTiny; return 1; }
    if (strcmp(value, "small") == 0) { *out = LLVMCodeModelSmall; return 1; }
    if (strcmp(value, "kernel") == 0) { *out = LLVMCodeModelKernel; return 1; }
    if (strcmp(value, "medium") == 0) { *out = LLVMCodeModelMedium; return 1; }
    if (strcmp(value, "large") == 0) { *out = LLVMCodeModelLarge; return 1; }
    return 0;
}

int main(int argc, char *argv[]) {

#ifdef _WIN32
    // Windows 控制台默认用系统代码页（简体中文为 936），而编译器和源码都按 UTF-8
    // 输出中文，字节被按 GBK 解释就会显示成乱码。这里把控制台切到 UTF-8 代码页。
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    // 不带任何参数就是「想看看怎么用」：直接打帮助、正常退出。
    // 这和「给了选项但漏了源文件」（`tap -o out`）不同，那种仍然是错误。
    if (argc == 1) {
        print_usage();
        return 0;
    }

    // `new` 是包管理器 tapm 的命令，tap 不再转发。
    if (argc >= 2 && strcmp(argv[1], "new") == 0) {
        fprintf(stderr, "error: `tap new` has been removed; use `tapm new`\n"); // 中文：改用 tapm new
        return 1;
    }

    char *input_file = NULL;       
    char *output_file = NULL;   
    const char *target_triple = NULL;
    int freestanding = 0;
    int static_reloc = 0;
    int no_red_zone = 0;
    int no_runtime_checks = 0;
    int opt_level = 0; // 0 = -O0；1/2/3 = -O1/-O2/-O3；4 = -Os
    int general_regs_only = 0;
    LLVMCodeModel code_model = LLVMCodeModelDefault;
    int emit_ir = 0;        
    int emit_obj = 0;
    int emit_wasm = 0;
    int run_lli = 0;
    int run_native = 0;
    int static_link = 0;
    int lex_only = 0;
    int parse_only = 0;
    int dump_symbols = 0;
    int debug_info = 0;
    int verbose = 0;
    int build_package = 0;
    int check_only = 0;
    int program_argc = 0;
    char **program_argv = NULL;

    // 链接参数按出现顺序收集，最终原样交给 link_object_file()。
    LinkOptions link_options;
    link_options_init(&link_options);

    // 解析命令行参数
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            program_argc = argc - i - 1;
            program_argv = &argv[i + 1];
            break;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        } else if (strcmp(argv[i], "-o") == 0) {
            if (i + 1 < argc) {
                output_file = argv[++i];
            } else {
                fprintf(stderr, "error: -o requires an output file\n"); // 中文：-o 选项需要指定输出文件
                print_usage();
                return 1;
            }
        } else if (strcmp(argv[i], "-static") == 0) {
            static_link = 1;
        } else if (strcmp(argv[i], "-emit-llvm-ir") == 0) {
            emit_ir = 1;
        } else if (strcmp(argv[i], "-emit-obj") == 0) {
            emit_obj = 1;
        } else if (strcmp(argv[i], "-emit-wasm") == 0) {
            emit_wasm = 1;
        } else if (strcmp(argv[i], "--target") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: --target requires a triple\n"); // 中文：--target 选项需要指定目标三元组
                print_usage();
                return 1;
            }
            target_triple = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            if (!argv[i][9]) {
                fprintf(stderr, "error: --target requires a triple\n"); // 中文：--target 选项需要指定目标三元组
                print_usage();
                return 1;
            }
            target_triple = argv[i] + 9;
        } else if (strcmp(argv[i], "--freestanding") == 0) {
            freestanding = 1;
        } else if (strcmp(argv[i], "-fno-pic") == 0) {
            static_reloc = 1;
        } else if (strcmp(argv[i], "-mno-red-zone") == 0) {
            no_red_zone = 1;
        } else if (strcmp(argv[i], "-mgeneral-regs-only") == 0) {
            general_regs_only = 1;
        } else if (strcmp(argv[i], "--no-runtime-checks") == 0) {
            no_runtime_checks = 1;
        } else if (strcmp(argv[i], "-O") == 0) {
            opt_level = 2;
        } else if (strcmp(argv[i], "-O0") == 0) {
            opt_level = 0;
        } else if (strcmp(argv[i], "-O1") == 0) {
            opt_level = 1;
        } else if (strcmp(argv[i], "-O2") == 0) {
            opt_level = 2;
        } else if (strcmp(argv[i], "-O3") == 0) {
            opt_level = 3;
        } else if (strcmp(argv[i], "-Os") == 0) {
            opt_level = 4;
        } else if (strncmp(argv[i], "-O", 2) == 0) {
            fprintf(stderr, "error: unknown optimization level '%s' (expected -O0, -O1, -O2, -O3 or -Os)\n", argv[i]); // 中文：未知优化级别
            return 1;
        } else if (strncmp(argv[i], "-mcmodel=", 9) == 0) {
            if (!parse_code_model(argv[i] + 9, &code_model)) {
                fprintf(stderr, "error: unknown code model '%s' (expected small, kernel, medium or large)\n", argv[i] + 9); // 中文：未知代码模型
                return 1;
            }
        } else if (strcmp(argv[i], "-mcmodel") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: -mcmodel requires a value\n"); // 中文：-mcmodel 需要指定模型
                print_usage();
                return 1;
            }
            if (!parse_code_model(argv[++i], &code_model)) {
                fprintf(stderr, "error: unknown code model '%s' (expected small, kernel, medium or large)\n", argv[i]); // 中文：未知代码模型
                return 1;
            }
        } else if (strcmp(argv[i], "-run-lli") == 0) {
            run_lli = 1;
        } else if (strcmp(argv[i], "-lex") == 0) {
            lex_only = 1;
        } else if (strcmp(argv[i], "-parse") == 0) {
            parse_only = 1;
        } else if (strcmp(argv[i], "--dump-symbols") == 0) {
            dump_symbols = 1;
        } else if (strcmp(argv[i], "-g") == 0) {
            debug_info = 1;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "-l") == 0) {
            // `-l foo` 和 `-lfoo` 两种写法都认，和 cc 的惯例一致。
            if (i + 1 >= argc) {
                fprintf(stderr, "error: -l requires a library name\n"); // 中文：-l 选项需要指定库名
                print_usage();
                return 1;
            }
            if (link_options_add(&link_options, LINK_ARG_LIBRARY, argv[++i]) != 0) return 1;
        } else if (strncmp(argv[i], "-l", 2) == 0) {
            if (link_options_add(&link_options, LINK_ARG_LIBRARY, argv[i] + 2) != 0) return 1;
        } else if (strcmp(argv[i], "-L") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: -L requires a directory\n"); // 中文：-L 选项需要指定目录
                print_usage();
                return 1;
            }
            if (link_options_add(&link_options, LINK_ARG_SEARCH_DIR, argv[++i]) != 0) return 1;
        } else if (strncmp(argv[i], "-L", 2) == 0) {
            if (link_options_add(&link_options, LINK_ARG_SEARCH_DIR, argv[i] + 2) != 0) return 1;
        } else if (strncmp(argv[i], "-Wl,", 4) == 0) {
            if (!argv[i][4]) {
                fprintf(stderr, "error: -Wl, requires a linker argument\n"); // 中文：-Wl, 需要指定链接器参数
                print_usage();
                return 1;
            }
            if (link_options_add(&link_options, LINK_ARG_RAW, argv[i] + 4) != 0) return 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "error: unknown option %s\n", argv[i]); // 中文：未知选项
            print_usage();
            return 1;
        } else if (strcmp(argv[i], "run") == 0 && !input_file && !run_native &&
                   !build_package && !check_only) {
            run_native = 1;
        } else if (strcmp(argv[i], "check") == 0 && !input_file && !run_native &&
                   !build_package && !check_only) {
            check_only = 1;
        } else if (strcmp(argv[i], "build") == 0 && !input_file && !build_package &&
                   !check_only) {
            build_package = 1;
        } else if (!input_file &&
                   (strcmp(argv[i], "run") == 0 || strcmp(argv[i], "check") == 0 ||
                    strcmp(argv[i], "build") == 0)) {
            // 走到这里说明上面三个分支都没接住 —— 也就是已经给过命令了。
            // 不拦的话 `tap check run` 会把 "run" 当成文件名去打开。
            fprintf(stderr,
                "error: only one command can be given ('run', 'check', 'build')\n"); // 中文：只能给一个命令
            print_usage();
            return 1;
        } else if (!input_file) {
            input_file = argv[i];
        } else {
            fprintf(stderr, "error: multiple input files\n"); // 中文：多个输入文件
            print_usage();
            return 1;
        }
    }

    // 包模式（读清单、解析 entry/name、映射依赖包）由 tapm 负责；编译器只编译单个
    // 入口文件，不再读取任何清单。
    if (build_package) {
        if (input_file) {
            fprintf(stderr,
                "error: `build` takes no file argument; use `tap <file> -o <out>` for single-file builds\n"); // 中文：build 不接受文件参数
        } else {
            fprintf(stderr,
                "error: `tap build` has been replaced by `tapm build` (tap no longer reads manifests)\n"); // 中文：包构建已移到 tapm
        }
        return 1;
    }

    // 检查输入文件
    if (!input_file) {
        fprintf(stderr, "error: no input file specified\n"); // 中文：未指定输入文件
        print_usage();
        return 1;
    }

    if (run_native && (emit_ir || emit_obj || emit_wasm || run_lli || lex_only || parse_only)) {
        fprintf(stderr, "error: run cannot be combined with other output or execution modes\n"); // 中文：run 命令不能与其他输出或运行模式组合使用
        return 1;
    }
    if (!run_native && program_argc > 0) {
        fprintf(stderr, "error: program arguments can only be used with run\n"); // 中文：程序参数只能与 run 命令一起使用
        return 1;
    }
    if (static_link && (emit_ir || emit_obj || emit_wasm || run_lli || lex_only || parse_only)) {
        fprintf(stderr, "error: -static can only be used when generating or running a native executable\n"); // 中文：-static 只能用于生成或运行本地可执行文件
        return 1;
    }
    // DWARF 是本地目标的格式，wasm 的调试信息是另一套（source map / DWARF-in-wasm），
    // 现在没实现，直接拒掉而不是生成一份没人认的元数据。
    if (debug_info && emit_wasm) {
        fprintf(stderr, "error: -g cannot be combined with -emit-wasm\n"); // 中文：-g 不能与 -emit-wasm 组合
        return 1;
    }
    // 优化管线按模块的 target triple 建目标机器；wasm 在写出时才改 triple，暂不组合。
    if (opt_level > 0 && emit_wasm) {
        fprintf(stderr, "error: -O cannot be combined with -emit-wasm\n"); // 中文：-O 不能与 -emit-wasm 组合
        return 1;
    }
    // 自定义目标三元组目前只支持「只编译不按宿主方式链接」的模式：
    // 目标文件 / IR / check / 词法 / 语法。交叉链接（含 --kernel）留给后续阶段。
    if (target_triple) {
        if (emit_wasm) {
            fprintf(stderr, "error: --target cannot be combined with -emit-wasm\n"); // 中文：--target 不能与 -emit-wasm 组合
            return 1;
        }
        if (run_native || run_lli) {
            fprintf(stderr, "error: --target cannot be combined with run or -run-lli\n"); // 中文：--target 不能与 run / -run-lli 组合
            return 1;
        }
        if (!emit_ir && !emit_obj && !check_only && !lex_only && !parse_only && !dump_symbols) {
            fprintf(stderr,
                "error: cross-target linking is not supported yet; use -emit-obj, -emit-llvm-ir or check\n"); // 中文：暂不支持交叉目标链接，请使用 -emit-obj、-emit-llvm-ir 或 check
            return 1;
        }
    }
    // --freestanding 目前只支持「只编译不按宿主方式链接」的模式（裸机链接在 --kernel 里）。
    if (freestanding) {
        if (run_native || run_lli) {
            fprintf(stderr, "error: --freestanding cannot be combined with run or -run-lli\n"); // 中文：--freestanding 不能与 run / -run-lli 组合
            return 1;
        }
        if (!emit_ir && !emit_obj && !emit_wasm && !check_only && !lex_only && !parse_only && !dump_symbols) {
            fprintf(stderr,
                "error: linking is not supported with --freestanding yet; use -emit-obj, -emit-llvm-ir or check\n"); // 中文：--freestanding 暂不支持直接链接，请使用 -emit-obj、-emit-llvm-ir 或 check
            return 1;
        }
    }
    // check 只检查不产出，所以任何「要写出东西」或「要执行」的选项都不能和它同用。
    // `-v` 不算：它只影响回显，检查过程照样能打外部命令。
    if (check_only &&
        (emit_ir || emit_obj || emit_wasm || run_lli || lex_only || parse_only ||
         static_link || output_file)) {
        fprintf(stderr,
            "error: check cannot be combined with output or execution modes\n"); // 中文：check 不能与其他输出或执行模式组合
        return 1;
    }
    // --dump-symbols 只导出符号、不产出任何文件，不能和编译/运行/检查模式混用。
    if (dump_symbols &&
        (emit_ir || emit_obj || emit_wasm || run_lli || lex_only || parse_only ||
         static_link || output_file || check_only || run_native || build_package)) {
        fprintf(stderr,
            "error: --dump-symbols cannot be combined with other modes\n"); // 中文：--dump-symbols 不能与其他模式组合
        return 1;
    }

    // Runtime 库只解析一次，确保本地链接和 lli 使用一致的 ABI。
    configure_runtime(argv[0]);

    // `-v` 只影响外部命令的回显，和任何输出模式都不冲突。放在这里统一打开，
    // 后面的链接 / lli / 运行三处都读这个开关。
    set_verbose_commands(verbose);

    // --dump-symbols 是自成一体的导出模式：目录走跨文件索引，文件走单文件导出。
    // 必须在 create_lexer 之前拦截 —— 这两种模式都由 lsp_dump 自己建 lexer/parser，
    // 因为它们需要装错误恢复点（一个文件坏了不能带崩整份 JSON）。
    if (dump_symbols) {
        if (lsp_is_directory(input_file)) return dump_workspace_json(input_file);
        return dump_file_json(input_file);
    }

    // 1. 词法分析（在 create_lexer 内读入源文件）
    Lexer *lexer = create_lexer(input_file);
    if (!lexer) {
        return 1;
    }

    if (lex_only) {
        print_lexer(lexer);
        free_lexer(lexer);
        return 0;
    }

    // 2. 语法分析
    Parser *parser = create_parser(lexer);
    if (!parser) {
        free_lexer(lexer);
        return 1;
    }

    ProgramNode *program = parse_program(parser);

    // 语法错误是「恢复后继续解析」的，所以 parse_program 会正常返回一棵**残缺**的 AST。
    // 这时候不能往下走：后续阶段看到的是少了语句的程序，只会报出一串假错误。
    // `-parse` 例外 —— 它本来就是给人看 AST 的，把残缺的树打出来反而有助于排查，
    // 只是退出码仍然要给 1。
    int syntax_errors = parser_had_error(parser);

    if (parse_only) {
        print_ast(program);
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return syntax_errors ? 1 : 0;
    }

    // 符号导出已经在上面交给 lsp_dump 处理（它在解析阶段自己装了错误恢复点，
    // 语法错误时导出带 parseError 的残缺树，不会把 JSON 断在半截）。
    if (syntax_errors) {
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 1;
    }

    // TAP_NO_SEMA=1 跳过语义分析，用于对照实验：确认 Codegen 的缓存命中确实来自 Sema，
    // 而不是 Codegen 自己的缓存。排查「某个类型问题是不是 Sema 引入的」时也用它。
    const char *skip_sema = getenv("TAP_NO_SEMA");

    // Prelude 的名字要在模块绑定**之前**拿到：通配/单成员导入的裸名一旦盖住
    // `print` 这类名字，编译能过、行为却变了。Prelude 本身仍然等模块合并完再注入
    // （注入顺序决定「裸名解析到谁」，不能提前）。
    // --freestanding 不注入 prelude：没有 print / panic / Result，也没有 Drop/Display trait。
    PreludeNames *prelude_names = freestanding ? NULL : collect_prelude_names(argv[0]);

    if (load_modules(program, input_file, argv[0], prelude_names) != 0 
        || (!freestanding && load_prelude(program, argv[0]) != 0)
        // impl 签名校验和 owned 标记都要等到 Prelude 注入之后：`Drop` 的 trait 声明
        // 就在 Prelude 里，早一步跑，`impl Drop for T` 会因为查不到 trait 被整条跳过。
        || validate_impl_signatures(program) != 0
        || mark_drop_impls_owned(program) != 0
        || lower_payload_enums(program) != 0
    ) {
        prelude_names_free(prelude_names);
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 1;
    }
    prelude_names_free(prelude_names);

    // 名字归一：把「根是局部变量」的点号标识符改写成字段访问 / 字段赋值 / 方法调用节点。
    //
    // 必须在模块装载之后 —— import 可以写在文件末尾，模块别名这时才齐全。
    //
    // 放在**单态化之前**：泛型方法要知道接收者的类型（`board.points.push(x)` 的 T 来自
    // `board.points` 的类型），而接收者的类型只能从 AST 节点推，不能从名字字符串推。
    // 单态化出来的实例是模板的克隆，克隆会带上已改写的节点，所以不需要再跑一遍。
    //
    // 这一步之后，下游不再需要「按字符串拆点号」的那套实现（codegen 和 borrow 里的
    // 旧分支已经删掉），所以它没有开关：跳过它编译不过字段访问。
    // TAP_TRACE_NAMES=1 打印每一处改写。
    normalize_qualified_names(program);

    if (specialize_generics(program) != 0
        || (!(skip_sema && skip_sema[0]) && analyze_program(program) != 0)
    ) {
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 1;
    }

    // 借用检查紧跟在 Sema 之后：它只看 AST 和类型标注，不依赖 Codegen 的推断结果，
    // 所以放在生成任何 IR 之前就能给出诊断。TAP_NO_BORROW=1 可以跳过，
    // 用来确认「某段代码编不过」到底是借用检查还是别的阶段拦下的。
    //
    // 借用检查会**报完继续查**（一个文件里的多处借用错误一次全报），所以它返回
    // 状态而不是直接退出；报过错之后 AST 的状态不再可信，不能继续进 Codegen。
    const char *skip_borrow = getenv("TAP_NO_BORROW");
    if (!(skip_borrow && skip_borrow[0]) && check_borrows(program)) {
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 1;
    }

    // 3. 代码生成
    CodeGenContext *codegen_context = create_codegen_context(input_file, target_triple);
    if (!codegen_context) {
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 1;
    }

    set_codegen_debug_info(codegen_context, debug_info);
    set_codegen_freestanding(codegen_context, freestanding);
    if (static_reloc) set_codegen_reloc(codegen_context, LLVMRelocStatic);
    set_codegen_code_model(codegen_context, code_model);
    set_codegen_no_red_zone(codegen_context, no_red_zone);
    set_codegen_no_runtime_checks(codegen_context, no_runtime_checks);
    set_codegen_opt_level(codegen_context, opt_level);
    set_codegen_general_regs_only(codegen_context, general_regs_only);
    generate_code(codegen_context, program);

    // 类型检查长在 Codegen 里，现在也是「报完继续查」：同一个文件里的多处类型错误
    // 会一次全报。报过错之后 IR 只是勉强能过验证，绝不能拿去写文件、链接或运行。
    if (codegen_had_error(codegen_context)) {
        link_options_free(&link_options);
        free_codegen_context(codegen_context);
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 1;
    }

    // `check` 到此为止：诊断已经全部产出（类型检查在 Codegen 里，IR 校验也在
    // generate_code 内部跑过），剩下的写文件、链接、运行一律跳过。
    // 这就是 `-emit-llvm-ir -o /dev/null` 想干的事，只是不写文件、不打「已写入」的提示。
    if (check_only) {
        link_options_free(&link_options);
        free_codegen_context(codegen_context);
        free_ast((ASTNode *)program);
        free_parser(parser);
        free_lexer(lexer);
        return 0;
    }

    int result = 0;

    // 输出生成的LLVM IR
    if (emit_ir) {
        char *ir_file = output_file ? output_file : "output.ll";
        if (write_ir_to_file(codegen_context, ir_file) != 0) {
            fprintf(stderr, "failed to write IR file\n"); // 中文：写入 IR 文件失败
            result = 1;
        } else {
            printf("wrote LLVM IR to %s\n", ir_file);
        }
    } else if (emit_obj) {
        char *obj_file = output_file ? output_file : "output.o";
        if (write_object_to_file(codegen_context, obj_file) != 0) {
            fprintf(stderr, "failed to write object file\n"); // 中文：写入目标文件失败
            result = 1;
        } else {
            printf("wrote object file to %s\n", obj_file);
        }
    } else if (emit_wasm) {
        char *wasm_file = output_file ? output_file : "output.wasm";
        if (write_wasm_to_file(codegen_context, wasm_file) != 0) {
            fprintf(stderr, "failed to write WebAssembly file\n"); // 中文：写入 WebAssembly 文件失败
            result = 1;
        } else {
            printf("wrote WebAssembly file to %s\n", wasm_file);
        }
    } else if (run_lli) {
        result = run_with_lli(codegen_context);
    } else {
        // 默认行为生成可执行文件；run命令会在编译成功后执行它。
        char *default_exe_file = NULL;
        char *exe_file = output_file;
        if (!exe_file && !run_native) {
            default_exe_file = get_basename_no_ext(input_file);
            exe_file = default_exe_file;
        }

        if (!run_native && !exe_file) {
            result = 1;
        } else {
            result = run_native
                ? compile_and_run(codegen_context, exe_file, program_argc, program_argv,
                                  static_link, &link_options)
                : compile_to_executable(codegen_context, exe_file, static_link, &link_options);
        }
        free(default_exe_file);
    }

    // 清理资源
    link_options_free(&link_options);
    free_codegen_context(codegen_context);
    free_ast((ASTNode *)program);
    free_parser(parser);
    free_lexer(lexer);

    return result;
}
