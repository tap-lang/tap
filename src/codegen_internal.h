#ifndef CODEGEN_INTERNAL_H
#define CODEGEN_INTERNAL_H

// codegen 的六个 .c 之间的共享声明。
//
// 结构体 CodeGenContext 和所有 AST 类型都在公开头 codegen.h 里，所以这个头只放
// 「函数」——没有它就得在每个 .c 里重复一遍 extern 声明。
//
//     codegen.c            主体：语句、函数、模块的 IR 生成
//     codegen_expr.c       表达式求值：分发入口 + 各分支 + 类型/IR 原语
//     codegen_infer.c      类型推导：完整类型、可赋值性
//     codegen_ownership.c  所有权与析构：retain / release / drop / 搬走记账
//     codegen_debug.c      DWARF 行号表（-g）
//     codegen_validate.c   纯校验：返回形状、命名类型、按值递归
//
// 分区按职责命名，不按实现文件命名：表达式与语句互相递归，实现位置会随拆分
// 调整，绑死文件名只会让注释迅速过时。「谁实现」只在下面那组双向调用里标出。
//
// 对外面仍然只有 codegen.h 里那几个入口。这个头不进公开面。

#include "codegen.h"
#include "helpers.h"
#include "types.h"
#include "string_methods.h"
#include "format.h"

#include <stdint.h>

// String 运行时头部的 magic / static-refcount 标记，必须与
// runtime/src/runtime.c 的 TapStringHeader 布局一致。字面量构造（codegen.c）
// 和表达式生成（codegen_expr.c）都要写这两个常量，所以放在共享头。
#define TAP_STRING_MAGIC_CONST UINT32_C(0x74735452) /* "tStR" */
#define TAP_STRING_STATIC_REFCOUNT_CONST UINT32_C(0xFFFFFFFF)


// 类型错误上报原语。
//
// 约定见 codegen.c 顶部：报错点必须自己收尾成合法 IR，poisoned 只描述当前语句。
// 校验段在生成阶段之前跑，报完继续收集剩下的错误，所以也用这一对函数。
void codegen_error(CodeGenContext *context, const ASTNode *node,
                   const char *format, ...);
void codegen_error_at(CodeGenContext *context, const char *filename,
                      int line, int column, const char *format, ...);

// ---- 类型判定原语 ----
//
// 都是「看一眼 enum LiteralType 或 VarTypeNode 就出结论」的小函数。IR 生成里
// 到处在用（is_float_type 有十几处），所以统一放在共享头里。

// 未标注整数时用的默认整数种类（当前是 i32）。
enum LiteralType default_integer_type(void);

// 种类判定：整数 / 浮点 / 标量类型节点。
int is_float_type(enum LiteralType type);
int is_scalar_var_type(const VarTypeNode *type);
// 显式 `as` 转换允许的目标类型：标量，或裸数据指针 / 函数指针（不含借用 &T）。
int is_cast_target_type(const VarTypeNode *type);

// 二元运算的结果类型：两个操作数同族时取较宽的那个，跨族时由调用方先转浮点。
enum LiteralType common_float_type(enum LiteralType left, enum LiteralType right);
enum LiteralType common_integer_type(enum LiteralType left, enum LiteralType right);

// 标量之间能否直接赋值 / 传参（整数之间、浮点之间、以及整浮混用都算兼容）。
int scalar_types_compatible(enum LiteralType target, enum LiteralType source);

// 是不是 `null` 字面量。可赋值性检查要靠它区分「null 能进任何指针」。
int is_null_literal(ASTNode *expression);

// 把类型写成一句人能读的话，用于诊断（例如 "array of i32"）。
void describe_var_type(const VarTypeNode *type, char *buffer, size_t size);

// 符号查找与几个 AST 查询工具。
Symbol *find_symbol(CodeGenContext *context, const char *name);
VarDeclNode *find_global_constant(CodeGenContext *context, const char *name);
// 顶层变量（常量或可变全局）对应的 LLVM 全局地址；找不到返回 NULL。
LLVMValueRef global_variable_address(CodeGenContext *context, const char *name);
EnumNode *struct_tagged_enum(CodeGenContext *context, const char *struct_name);
int enum_variant_value(CodeGenContext *context, const char *name, uint64_t *value_out);

// 变体名解析：`Color.Red` 的限定形式和裸 `Red` 形式各一个入口。
EnumNode *variant_reference(CodeGenContext *context, const char *name,
                            EnumVariantNode **variant_out);
EnumNode *bare_variant_reference(CodeGenContext *context, const char *name,
                                 EnumVariantNode **variant_out);

// 未定义名字的统一诊断（会按需要补充「是不是忘了 import」之类的提示）。
void report_undefined_name(CodeGenContext *context, const char *name,
                           const ASTNode *origin);

// 字符串内建方法与函数签名的查询。
StringMethodKind internal_string_method(const FunctionCallNode *call);
StringMethodKind named_string_method(const FunctionCallNode *call);
enum LiteralType function_return_type(FunctionNode *function);
const VarTypeNode *function_return_var_type(FunctionNode *function);

// 诊断里优先用改名前的原名，避免把 __tap_module_N. 内部符号名泄漏给用户。
const char *function_display_name(const FunctionNode *function);

// 解析一次调用真正落到哪个函数上（自由函数按名查，方法走接收者类型解析）。
FunctionNode *resolve_call_function(CodeGenContext *context,
                                    const FunctionCallNode *call);

// match 是不是表达式形式（有 arm 带值）。类型推导要区分语句 match 和表达式 match。
int match_is_expression(MatchStatementNode *match_node);

// ---- IR 生成原语 ----

// 类型到 LLVM 类型的映射。
LLVMTypeRef get_llvm_type(CodeGenContext *context, enum LiteralType type);
LLVMTypeRef get_llvm_var_type(CodeGenContext *context, const VarTypeNode *type);
LLVMTypeRef get_llvm_struct_type_by_name(CodeGenContext *context, const char *name);

// 调用一个 Runtime 函数（`__tap_string_retain` 之类），参数按值逐个传入。
LLVMValueRef call_runtime_function(CodeGenContext *context, const char *name,
                                   LLVMTypeRef return_type,
                                   LLVMValueRef *arguments,
                                   LLVMTypeRef *parameter_types,
                                   unsigned parameter_count);

// AST 查询工具。
EnumVariantNode *find_enum_variant(EnumNode *enumeration, const char *variant_name);
StructFieldNode *struct_field_at(StructNode *struct_node, unsigned index);
unsigned variant_payload_count(const EnumVariantNode *variant);
FunctionNode *find_method_function(CodeGenContext *context,
                                   const VarTypeNode *receiver_type,
                                   const char *method_name,
                                   const FunctionCallNode *call);
int method_name_matches(const char *function_name, const char *method_name);
const VarTypeNode *function_param_var_type(FunctionNode *function, unsigned index);

// 函数的 LLVM 符号名（main 会被改写成 __tap_user_main）。
const char *llvm_function_name(const FunctionNode *function);

// ---- 表达式求值入口 ----

// 表达式求值的唯一入口：按 AST 节点类型分派，兼做「此位置不合法」的基础拦截。
// 所有求值路径都从这里走；带目标类型的两个入口见下面「互相调用」分区。
LLVMValueRef generate_expression(CodeGenContext *context, ASTNode *expression);

// ---- 表达式各分支实现 ----

// 二元运算：整数 / 浮点 / 逻辑 / 字符串拼接与比较，各自一条路径。
LLVMValueRef generate_integer_binary(CodeGenContext *context, BinaryOpNode *binary,
                                     enum LiteralType operand_type);
LLVMValueRef generate_float_binary(CodeGenContext *context, BinaryOpNode *binary,
                                   enum LiteralType operand_type);
LLVMValueRef generate_logical_binary(CodeGenContext *context, BinaryOpNode *binary);
LLVMValueRef generate_string_concat(CodeGenContext *context, BinaryOpNode *binary);
LLVMValueRef generate_string_comparison(CodeGenContext *context, BinaryOpNode *binary);
LLVMValueRef generate_null_comparison(CodeGenContext *context, BinaryOpNode *binary);

// 一元与地址计算。
LLVMValueRef generate_reference(CodeGenContext *context, ReferenceNode *reference);
LLVMValueRef generate_dereference(CodeGenContext *context, DereferenceNode *dereference);
LLVMValueRef generate_cast_expression(CodeGenContext *context, CastNode *cast);
LLVMValueRef expression_address(CodeGenContext *context, ASTNode *expression);

// 下标地址。element_type_out 回填元素类型（借用，不归调用方）。
LLVMValueRef generate_index_address(CodeGenContext *context,
                                    IndexExpressionNode *index_expression,
                                    const VarTypeNode **element_type_out);

// 调用生成。
LLVMValueRef generate_function_call(CodeGenContext *context, FunctionCallNode *call);
int call_returns_no_value(CodeGenContext *context, FunctionCallNode *call);
// 指针内建方法（read_volatile / write_volatile / atomic_*）的分类：
// 1 = 返回值（元素类型），2 = 无返回值（语句），0 = 不是内建方法。
int pointer_builtin_method_kind(const FunctionCallNode *call);

// 值构造的小工具：整数字面量、String 值、全局字符串数据。
LLVMValueRef integer_constant(CodeGenContext *context, LiteralNode *literal,
                              enum LiteralType type);
LLVMValueRef string_value(CodeGenContext *context, LLVMValueRef data,
                          LLVMValueRef length, const char *name);
LLVMValueRef string_constant_data(CodeGenContext *context, const char *text,
                                  size_t length, size_t *length_out);

// 二元运算符分类与整数种类判定。
int is_bitwise_operator(enum BinaryOpType op);
int is_integer_type(enum LiteralType type);

// ---- 表达式层与主体层互相调用的实现 ----
//
// 把表达式生成整体搬进 codegen_expr.c 之后，依赖是双向的（tap 的表达式和语句
// 本来就互相递归）：codegen.c 的语句/函数生成要调表达式入口与各种原语，
// codegen_expr.c 反过来也要调 codegen.c 的守卫和函数签名辅助。
//
// 下面按职责分组，不标实现文件：表达式与语句互相递归，函数归属会随拆分
// 调整，绑死文件名只会让注释迅速过时。找函数时按「它是干什么的」定位。

// ---- 带目标类型的求值入口 ----
LLVMValueRef generate_expression_for_type(CodeGenContext *context,
                                          ASTNode *expression,
                                          const VarTypeNode *target_type);
LLVMValueRef generate_expression_as(CodeGenContext *context, ASTNode *expression,
                                    enum LiteralType target);

// match / try 的表达式形式（要拿到目标类型才能给每个分支定值）。
LLVMValueRef generate_match_expression(CodeGenContext *context,
                                       MatchStatementNode *match_node,
                                       const VarTypeNode *target_type);
LLVMValueRef generate_try_expression(CodeGenContext *context, TryNode *try_node,
                                     const VarTypeNode *target_type);

// 数组 / 载荷枚举的值构造，以及方法调用解析。
void generate_array_initializer(CodeGenContext *context, LLVMValueRef storage,
                                const VarTypeNode *array_type,
                                ArrayLiteralNode *literal);
LLVMValueRef generate_array_value(CodeGenContext *context, ASTNode *expression,
                                  const VarTypeNode *expected_type);
LLVMValueRef generate_variant_value(CodeGenContext *context,
                                    const char *struct_name, EnumNode *enum_node,
                                    EnumVariantNode *variant, ASTNode *arguments,
                                    const char *filename, int line, int column);
LLVMValueRef generate_method_call(CodeGenContext *context, FunctionCallNode *call,
                                  FunctionNode *function, int write_back_receiver);
FunctionNode *resolve_method_call(CodeGenContext *context,
                                  const FunctionCallNode *call,
                                  char **receiver_name_out);

// 符号表与作用域：语句生成进出块时要成对使用。
void insert_symbol(CodeGenContext *context, const char *name, LLVMValueRef value,
                    enum LiteralType type, int is_const);
void insert_typed_symbol(CodeGenContext *context, const char *name,
                         LLVMValueRef value, const VarTypeNode *type, int is_const);
Symbol *symbol_scope_mark(CodeGenContext *context);
void pop_symbols_to(CodeGenContext *context, Symbol *mark);
LLVMValueRef create_entry_alloca(CodeGenContext *context, LLVMTypeRef type,
                                 const char *name);
LLVMValueRef zero_var_value(CodeGenContext *context, const VarTypeNode *type,
                            enum LiteralType scalar_type);
LLVMValueRef condition_value(CodeGenContext *context, ASTNode *condition);

// 函数签名辅助：创建 LLVM 函数类型、查变参转发映射时要用。
unsigned function_param_count(FunctionNode *function);
enum LiteralType function_param_type(FunctionNode *function, unsigned index);
LLVMTypeRef function_tap_param_type(CodeGenContext *context,
                                    FunctionNode *function, unsigned index);
VariadicForward *find_variadic_forward(CodeGenContext *context, const char *name);

// 整数类型判定、字面量取值与常用转换。
unsigned integer_type_bits(enum LiteralType type);
int is_unsigned_type(enum LiteralType type);
uint64_t literal_integer_value(const LiteralNode *literal);
LLVMValueRef cast_integer(CodeGenContext *context, LLVMValueRef value,
                          enum LiteralType source, enum LiteralType target);
int array_element_type_compatible(enum LiteralType expected,
                                  enum LiteralType actual);

// 下标与 match 的辅助查询。
const char *index_base_name(ASTNode *expression);
EnumNode *matched_payload_enum(CodeGenContext *context,
                               MatchStatementNode *match_node,
                               const VarTypeNode **matched_type_out);
void validate_match_statement(CodeGenContext *context,
                              MatchStatementNode *match_node);

// ---- 运行期守卫与函数签名 ----

// 整数除零 / 移位越界 / 空指针解引用的运行期守卫。
void emit_integer_guard(CodeGenContext *context, LLVMValueRef condition,
                        const char *format, LLVMValueRef argument,
                        unsigned argument_count);
void emit_null_guard(CodeGenContext *context, LLVMValueRef pointer,
                     const ASTNode *node);

// 函数签名（LLVM 层）与带目标类型的求值入口。
LLVMTypeRef function_tap_return_type(CodeGenContext *context,
                                     FunctionNode *function);

// ---- codegen_infer.c ----
//
// 下面这些由类型推导文件实现，codegen.c 在生成 IR 时反过来调用它们。

// 表达式的完整类型（标量也给）。返回的节点归调用方所有，用完要 free_ast。
VarTypeNode *expression_full_type(CodeGenContext *context, ASTNode *expression);

// 只取标量种类。给算术、强转这类只看种类的场景用，比完整类型快。
enum LiteralType expression_type(CodeGenContext *context, ASTNode *expression);

// 下标 / 索引结果的元素类型（借用，不归调用方）。容器不是数组/指针时返回 NULL。
const VarTypeNode *indexed_value_type(CodeGenContext *context, ASTNode *expression);

// 源表达式能否写进目标声明类型。let / 赋值 / 传参 / return 共用这一条。
int expression_assignable_to(CodeGenContext *context, ASTNode *expression,
                             const VarTypeNode *target_type);

// 取地址表达式的目标类型是否与指针元素类型一致（返回推导出的借用类型，用完要释放）。
VarTypeNode *infer_reference_type(CodeGenContext *context, const ReferenceNode *reference);

// `let` 声明不写类型时走的推断入口。
VarTypeNode *infer_expression_var_type(CodeGenContext *context, ASTNode *expression);

// `s[i]` 里 s 是 String 时提前报错（没有下标语法），带源码位置。
void reject_string_index_target(CodeGenContext *context, const ASTNode *blame,
                                ASTNode *target);

// 字段访问失败（字段不存在 / 接收者不是结构体）的统一诊断。
void report_field_access_error(CodeGenContext *context, const ASTNode *node);

// 这个字段访问（含嵌套链）是否落在 `#[packed]` 结构体里：是的话字段 load/store
// 必须显式写 align 1，避免 LLVM 按标量自然对齐生成可能错位的指令。
int field_access_is_packed(CodeGenContext *context, ASTNode *expression);

// 表达式的地址是否可能来自 packed 结构体内部（字段或字段数组的元素）。
int expression_address_may_be_unaligned(CodeGenContext *context, ASTNode *expression);

// 对 String 做下标 / 字段访问时的致命诊断，直接终止编译。
TAP_NORETURN void report_string_indexing(const ASTNode *node, const char *name);

// 完整类型缓存的命中统计，`-v` 下打印命中率。定义在 codegen_infer.c。
extern unsigned type_cache_hits;
extern unsigned type_cache_misses;

// ---- 所有权与析构（codegen_ownership.c）----
//
// 这一层只管「还账」：什么时候 retain / release、作用域退出和函数返回时怎么收尾。
// 「哪些表达式产生了 owned 值」由生成阶段判断，通过下面两个钩子登记进来。
//
// 注意 emit_drop_slot_ex 的两个开关：skip_owned 表示类型自己的析构函数已经因为
// 载荷被搬走而跳过，只剩余 String 引用要放；moved_fields 按字段下标标出搬走的顶层字段。

// 类型里是否含 String（含嵌套字段）。决定要不要生成 retain / release 调用。
int type_contains_string(CodeGenContext *context, const VarTypeNode *type);

// 对 SSA 值（String 或含 String 的聚合）递归 retain / release 一次。
void emit_retain_value(CodeGenContext *context, LLVMValueRef value,
                       const VarTypeNode *type);
void emit_release_value(CodeGenContext *context, LLVMValueRef value,
                        const VarTypeNode *type);

// 对存储位置上的值 retain 一次（读出来，按类型递归）。
void emit_retain_slot(CodeGenContext *context, LLVMValueRef address,
                      const VarTypeNode *type);

// 作用域退出时释放存储位置上的资源：String 引用计数 + owned 结构体的析构调用。
void emit_drop_slot(CodeGenContext *context, LLVMValueRef address,
                    const VarTypeNode *type);
void emit_drop_slot_ex(CodeGenContext *context, LLVMValueRef address,
                       const VarTypeNode *type, int skip_owned,
                       const unsigned char *moved_fields);

// 调用完类型自己的析构函数之后，补一次字段里 String 引用的 release。
void emit_release_string_fields(CodeGenContext *context, LLVMValueRef address,
                                const VarTypeNode *type);

// 这个类型离开作用域时是否有东西要还（含嵌套字段）。
int type_is_droppable(CodeGenContext *context, const VarTypeNode *type);

// 这个类型的值是否需要寄存器维护（按值传递时要不要 retain）。
int binding_takes_ownership(CodeGenContext *context, const VarTypeNode *type);

// 逐条生成语句列表（遇到已终结的基本块就停）。codegen_expr.c 的 match 表达式块分支也要用。
void generate_statement_list(CodeGenContext *context, ASTNode *statement);

// 记录「这个表达式把一个 owned 变量的值搬走了」（按值传参 / 赋值 / 返回值 / 字面量字段）。
int note_expression_moved(CodeGenContext *context, ASTNode *expression,
                          const VarTypeNode *target_type);

// 登记当前语句里新产生的 owned 值；语句结束由 flush_owned_temporaries 统一释放。
void note_owned_temporary(CodeGenContext *context, LLVMValueRef value,
                          const VarTypeNode *type);

// 把某个临时值从清单里摘出来：它的那份 +1 引用被存储位置接管了。
int take_pending_owned(CodeGenContext *context, LLVMValueRef value);

// 语句结束时释放没被接管的临时值。
void flush_owned_temporaries(CodeGenContext *context);

// 只释放 mark 之后（更新）登记的那部分临时值，清单截回 mark。
// 用于短路 `&&` / `||` 的右侧：临时值只在右侧基本块里有定义。
void flush_owned_temporaries_since(CodeGenContext *context, PendingOwned *mark);

// 释放单个待释放条目（释放清单本身用）。
void free_pending_owned(PendingOwned *entry);

// 函数退出前的收尾：返回值拿一份给调用者、清掉临时值、释放所有活跃局部变量。
// transferred 表示返回值就是那个被搬走的局部变量本身，不能再 retain 一次。
void emit_function_exit_cleanup(CodeGenContext *context, LLVMValueRef return_value,
                                int has_value, int transferred);

// break / continue 前手动补析构：跳转走不到的块末尾析构点由这里顶上。
void drop_scope_symbols(CodeGenContext *context, Symbol *stop);

// 当前 IR 块是否已经终止（终止后不能再往里加指令）。
int current_block_terminated(CodeGenContext *context);

// match 把哪些顶层字段搬走了（按字段下标，1 表示已搬走）。返回的数组归调用方所有。
unsigned char *compute_moved_payload_fields(MatchStatementNode *match_node,
                                            StructNode *structure, EnumNode *enum_node);

// 这个函数是不是某个类型的 drop glue（`impl Drop` 生成的析构），以及是哪一种析构内建。
int function_is_drop_glue(const FunctionNode *function);
int drop_intrinsic_kind(const FunctionNode *function);
// 组装切片胖指针的内建种类：1 = &[T]，2 = &mut [T]，0 = 不是。
int slice_intrinsic_kind(const FunctionNode *function);

// ---- codegen_debug.c ----

// 建 DIBuilder 和编译单元。context->debug_info 为真时才调用。
void debug_info_initialize(CodeGenContext *context);

// 给一个 LLVM 函数挂上 DISubprogram，并把它设为后续指令的作用域。
void debug_info_begin_function(CodeGenContext *context, LLVMValueRef llvm_function,
                               const char *name, const char *file_path,
                               unsigned line, int is_local_to_unit);

// 把后续指令的调试位置设为某一行 / 某个节点自带的位置。
void debug_set_location_at(CodeGenContext *context, unsigned line, unsigned column);
void debug_set_location(CodeGenContext *context, const ASTNode *node);

// 收尾：把 DI 写进模块。必须在生成完所有函数、且模块校验之前调用。
void debug_info_finalize(CodeGenContext *context);

// 释放 DIBuilder 和 DIFile 缓存。
void debug_info_dispose(CodeGenContext *context);

// ---- codegen_validate.c ----

// 校验一个类型引用里的命名类型是否存在，并把解析期暂存的 enum_name 归一化。
// 生成阶段也会调它（例如处理 `sizeof(T)`、字段声明），所以不是一次性前置检查。
void validate_var_type(CodeGenContext *context, VarTypeNode *type);

// 类型的实际对齐（字节），包含 `#[align(N)]` 结构体与嵌套字段/数组元素。
unsigned tap_type_alignment(CodeGenContext *context, const VarTypeNode *type);
// 取结构体字段的字节偏移。成功返回 1 并写入 *offset_out；类型不是结构体或字段
// 不存在时报错（不返回）。供 offsetof 的常量求值与运行期生成共用。
int tap_struct_field_offset(CodeGenContext *context, VarTypeNode *type,
                            const char *field_name, const ASTNode *blame,
                            uint64_t *offset_out);

// 全程序校验：重复声明、未知类型、按值递归导致的无限大小。
void validate_user_types(CodeGenContext *context, ProgramNode *program);

// 返回形状校验：有返回类型的函数所有路径都要 return，无返回类型的函数不能带值返回。
void validate_return_shapes(CodeGenContext *context, ProgramNode *program);

#endif // CODEGEN_INTERNAL_H
