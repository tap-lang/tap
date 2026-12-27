#ifndef CODEGEN_H
#define CODEGEN_H

#include "ast.h"

// Forward declaration of Symbol struct
// typedef struct Symbol Symbol;

// 在现有头文件包含部分添加以下内容
#include <llvm-c/Core.h>
#include <llvm-c/ExecutionEngine.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h> 
#include <llvm-c/Analysis.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/IRReader.h>      
#include <llvm-c/Transforms/PassBuilder.h>

// 符号表条目
typedef struct Symbol {
    char *name;
    LLVMValueRef value;
    enum LiteralType type;
    const VarTypeNode *declared_type; // 符号借用 AST 中的完整声明类型
    const VarTypeNode *array_type; // 数组符号借用 AST 中的递归类型
    int is_const;
    // 槽里是否已经放过一个「归这个变量所有」的值。没有初始化的声明
    // （`let s: String;`）在赋值之前是 0，释放时必须跳过，否则读的是未初始化的栈内存。
    int owns_value;
    // 这个变量的值是否已经被搬走（按值传参 / 赋给别的变量 / return）。
    //
    // Codegen 不像 borrow.c 那样做完整的数据流，只按生成顺序打标记：分支里搬走的
    // 变量在汇合点仍算「已搬走」，另一条分支上就会漏一次释放 —— 方向选在
    // 「泄漏优于重复释放」。没有这个标记，`vec.free(v)` 之后作用域退出的自动析构
    // 会把同一块缓冲区 free 两遍。
    int moved_away;
    // 只有 owned 那部分被搬走了，String 引用还归自己。
    //
    // `match (result) { Ok(v) => ... }` 把载荷拷进分支绑定，被匹配变量手里那份就成了
    // 空壳：它的 owned 字段（Vec 的缓冲区、文件句柄）已经归绑定/结果所有，再析构就是
    // double free；但同一条类型里的 String 载荷仍各自持有一份引用，漏掉就泄漏。
    // 析构时按这个标记跳过「自己的析构函数」，只递归释放 String。
    //
    // 现在只作为「整值搬走」的补充标记保留：`match` 改用下面的 moved_fields 精确到字段。
    int moved_owned;
    // 聚合值里哪些**顶层字段**已经搬走（按字段下标置 1，NULL 表示一个都没搬）。
    //
    // match 的载荷绑定逐字段复制之后，被匹配变量剩下的空壳只该跳过那些字段：
    // 跳过整个值的析构会漏掉其它字段（`Holder { name: String, items: Vec }` 的 items），
    // 全都不跳过则会和绑定重复释放（name 的引用计数被减两次）。
    unsigned char *moved_fields;
    struct Symbol *next;
} Symbol;

typedef struct LoopContext {
    LLVMBasicBlockRef continue_block;
    LLVMBasicBlockRef break_block;
    // 进入循环体时的符号表位置。break / continue 会跳过块末尾的析构点，
    // 所以跳转前要按这个分界把循环体内的变量先释放掉。
    struct Symbol *symbol_mark;
    struct LoopContext *parent;
} LoopContext;

// 一条「当前语句里新产生、还没被任何存储位置接管」的 String 值。
//
// 引用计数规则：Runtime 每分配一个字符串返回 +1 引用，谁把它存进变量 / 字段 / 元素 /
// 返回值就由谁 retain（目标持有一份）；语句结束时把没被接管的临时值统一 release。
// 漏登记只会泄漏（安全），多登记会悬垂，所以登记点只放在「确定产生新分配」的出口：
// call_runtime_function 返回 String、函数调用返回 String。
typedef struct PendingOwned PendingOwned;
struct PendingOwned {
    LLVMValueRef value;        // 待释放的值（String 或含 String 的聚合）
    // 值的完整类型，用于递归找 String 字段。登记时深拷贝一份：调用方可能给的是
    // 只给这一句用的临时类型节点（`create_var_type` 出来、生成完就还掉），而这份
    // 清单要活到语句末的 flush，借用的话就成了野指针。
    VarTypeNode *type;
    PendingOwned *next;
};

// 变参转发映射。tap 的普通函数没法在函数体里转发变参（LLVM 没有对应的指令），
// 所以「变参 + 函数体恰好是一句纯转发」的函数在编译期就被合并到目标函数上：
// 它不生成 LLVM 函数体，调用点直接按目标的签名生成代码。
// 典型例子是 Prelude 里的 `fn print(format: String, ...) { return __tap_printf(format, ...); }`。
typedef struct VariadicForward {
    const char *from;         // 包装函数名，例如 print
    FunctionNode *owner;      // 包装函数自身的节点：诊断里报它的源语言名，避免泄漏 __tap_ 内部符号
    FunctionNode *target;     // 真正干活的变参函数，例如 __tap_printf
    int auto_format;          // 单实参时按实参类型自动挑格式串（语言给 print 保留的便利行为）
    struct VariadicForward *next;
} VariadicForward;

// DIFile 缓存条目。同一个源文件只建一份 DIFile —— 函数可能来自主文件、被 import 的模块
// 或 Prelude，不缓存就会为每个函数重复建一份。
typedef struct DebugFileEntry DebugFileEntry;

// 代码生成器上下文
typedef struct {
    LLVMModuleRef module;           // LLVM模块，用于存储生成的代码
    char *target_triple;            // 目标三元组（malloc 分配，NULL 表示尚未配置）
    LLVMBuilderRef builder;         // LLVM构建器，用于生成LLVM IR
    LLVMExecutionEngineRef engine;  // LLVM执行引擎，用于执行生成的代码
    LLVMContextRef context;         // LLVM上下文，用于存储LLVM值
    Symbol *symbols;                // 符号表，用于存储变量和它们对应的LLVM值
    LLVMValueRef printf_func;       // printf函数引用
    LLVMTypeRef printf_type;        // printf函数类型
    LLVMValueRef exit_func;
    LLVMTypeRef exit_type;
    ProgramNode *program;           // 当前正在生成的AST，不拥有其内存
    enum LiteralType current_return_type;
    const VarTypeNode *current_return_var_type;
    // 刚刚生成的那条语句报过类型错误。报错的语句必须自己收尾成合法 IR
    // （补零值，或者整条跳过），generate_statement_list 在每条语句开头把它清掉 ——
    // 毒化不外溢，所以同一个函数里的多处类型错误能一次报全。
    int poisoned;
    // 整份程序报过的类型错误条数。poisoned 每个函数都会重置，所以「要不要继续
    // 写文件 / 链接」得看这个累计值。
    int errors_reported;
    LoopContext *current_loop;
    VariadicForward *variadic_forwards; // 变参转发映射表
    // 当前语句里产生、尚未被存储位置接管的 owned 值（见 PendingOwned）。
    PendingOwned *pending_owned;
    // 复用的 `String` 完整类型节点：登记临时值要带类型，逐次 create/free 没必要。
    VarTypeNode *string_type_node;
    // ---- 调试信息（-g）----
    // 未开启时 di_builder 为 NULL，所有 debug_* 入口都是空操作。
    int debug_info;                 // 是否生成 DWARF
    // ---- 裸机模式（--freestanding）----
    // 跳过包装 main / __tap_init_args，用户函数保持外部链接（由链接器指定入口）。
    int freestanding;
    // ---- 目标机代码生成选项（-fno-pic / -mcmodel=<model>）----
    LLVMRelocMode reloc;            // 默认 LLVMRelocPIC；-fno-pic 时为 LLVMRelocStatic
    LLVMCodeModel code_model;       // 默认 LLVMCodeModelDefault
    int no_red_zone;                // -mno-red-zone：给生成的函数加 no-red-zone 属性
    // --no-runtime-checks：不生成编译器插入的运行时守卫（数组越界、空指针、除零、
    // 移位越界、空函数指针），也不生成 String 的 retain/release 调用。
    int no_runtime_checks;
    // 优化级别：0 = 不优化（-O0，默认，仅做 DCE）；1/2/3 = -O1/-O2/-O3；4 = -Os。
    // 非 0 时在 generate_code 末尾对模块跑 LLVM 默认优化管线，再补跑 DCE。
    int opt_level;
    // -mgeneral-regs-only（x86_64 内核用）：不给函数分配 XMM/x87 等浮点/向量寄存器。
    // 内核中断入口不保存 SSE 状态，内核代码里出现向量指令会被中断处理踩坏；
    // 打开后优化管线不会向量化，代码生成也只使用通用寄存器。
    int general_regs_only;
    char *source_file;              // 主源文件路径（malloc），DIFile 与 DICompileUnit 用它
    LLVMDIBuilderRef di_builder;
    LLVMMetadataRef di_compile_unit;
    LLVMMetadataRef di_subroutine_type; // 所有函数共用：不描述形参，只提供行号
    LLVMMetadataRef di_current_scope;   // 当前函数的 DISubprogram
    // 当前函数的起始行/列。语句没有位置信息（loc.line == 0）时用它兜底，
    // 避免在有 DISubprogram 的函数里出现没有 !dbg 的调用指令（IR 校验不允许）。
    unsigned di_function_line;
    unsigned di_function_column;
    DebugFileEntry *di_files;           // 按路径缓存的 DIFile
    // ---- 声明属性 ----
    // `#[used]` 收集到的全局/函数，函数体生成完之后统一写进 @llvm.used。
    LLVMValueRef *used_values;
    unsigned used_value_count;
    unsigned used_value_capacity;
    // 带 `#[section]` / `#[used]` 的局部声明会提升成内部全局，用它生成唯一名字。
    unsigned static_local_counter;
    // LLVMValueRef puts_func;         // puts函数引用
    // LLVMTypeRef puts_type;          // puts函数类型
} CodeGenContext;

// 函数声明
// target_triple 为 NULL 时使用宿主默认目标；非 NULL 时按该三元组配置模块的
// target triple 与 DataLayout（交叉编译）。三元组无法识别时返回 NULL 并报错。
CodeGenContext *create_codegen_context(const char *module_name, const char *target_triple);
// 打开/关闭 DWARF 生成。必须在 generate_code 之前调用（它只在生成开始时读这个开关）。
void set_codegen_debug_info(CodeGenContext *context, int enabled);
// 打开/关闭裸机模式（--freestanding）。必须在 generate_code 之前调用：不生成包装 main，
// 不要求存在 main，用户函数保持外部链接以便链接器按入口符号取用。
void set_codegen_freestanding(CodeGenContext *context, int enabled);
// 目标机代码生成选项：重定位模型（默认 PIC，-fno-pic 切静态）与代码模型（默认 Default）。
void set_codegen_reloc(CodeGenContext *context, LLVMRelocMode reloc);
void set_codegen_code_model(CodeGenContext *context, LLVMCodeModel code_model);
// 禁用 System V 红区（-mno-red-zone）：内核中断使用同一内核栈时，红区会被中断帧覆盖。
void set_codegen_no_red_zone(CodeGenContext *context, int enabled);
// 关闭编译器插入的运行时检查与 String 引用计数插桩（--no-runtime-checks）。
void set_codegen_no_runtime_checks(CodeGenContext *context, int enabled);
// 优化级别：0 = 不优化（-O0，默认）；1/2/3 = -O1/-O2/-O3；4 = -Os。
// 非 0 时在生成完 IR 后运行 LLVM 默认优化管线（default<O1/O2/O3/Os>）并补跑 DCE。
void set_codegen_opt_level(CodeGenContext *context, int level);
// -mgeneral-regs-only：禁止使用 XMM/x87 等浮点/向量寄存器（x86_64 裸机内核用）。
void set_codegen_general_regs_only(CodeGenContext *context, int enabled);
void generate_code(CodeGenContext *context, ProgramNode *program);
// 本次生成里是否报过类型错误。报过之后调用方不能再写文件 / 链接 / 运行。
int codegen_had_error(const CodeGenContext *context);
void free_codegen_context(CodeGenContext *context);

// 执行生成的代码
int execute_code(CodeGenContext *context, const char *function_name);

// 写入IR到文件
int write_ir_to_file(CodeGenContext *context, const char *filename);

// 写入目标代码到文件
int write_object_to_file(CodeGenContext *context, const char *filename);
int write_wasm_to_file(CodeGenContext *context, const char *filename);

#endif // CODEGEN_H
