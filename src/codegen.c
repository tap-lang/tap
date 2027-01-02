#include "codegen_internal.h"
#include "format.h"
#include "string_methods.h"
#include "helpers.h"
#include "types.h"

#include <limits.h>
#include <stdlib.h>

// 定义在后面（set_codegen_general_regs_only 附近），优化管线与目标文件写出会先用。
static const char *general_regs_features(const CodeGenContext *context,
                                         const char *target_triple);

// ============================ Codegen 主体 ============================
//
// 语句生成（赋值 / if / for / match / return …）、函数与模块级生成、入口点，
// 以及错误上报和几处被表达式层反向调用的运行期守卫 / 函数签名辅助。
//
// 表达式求值的完整实现在 codegen_expr.c；类型推导、所有权析构、DWARF、
// 纯校验各在一个独立文件。它们之间共享的声明都在 codegen_internal.h。
// 表达式和语句互相递归，所以本文件与 codegen_expr.c 是双向调用的 —— 这不是
// 拆得不干净，是语言结构本身如此：match 的分支里是语句，语句里又是表达式。

// ---------------------------------------------------------------------------
// 累积类型错误：报一条，并把当前函数标成「毒化」
// ---------------------------------------------------------------------------
//
// 类型检查长在 Codegen 里，而 Codegen 是一边走 AST 一边建 IR，所以「报完继续走」
// 比语法/借用检查危险得多：报错点后面的代码原本靠 report_error 不返回来保证永远
// 不会被执行。这里的约定是：
//   * 报错的那个点必须自己收尾成合法 IR（补零值、跳过这条语句），
//   * 毒化标记只描述当前这条语句，generate_statement_list 逐条清掉，
//   * 所以同一个函数里的多处类型错误能一次报出来，模块仍然能通过 LLVMVerifyModule。
// 每个转成 soft 的位置都得单独想清楚「报完这一句，IR 还合法吗」—— 想不清楚就别转。
void codegen_error(CodeGenContext *context, const ASTNode *node,
                          const char *format, ...) {
    context->poisoned = 1;
    context->errors_reported++;
    va_list arguments;
    va_start(arguments, format);
    vreport_error_soft(node, format, arguments);
    va_end(arguments);
}

// 整份程序里是否报过类型错误。
int codegen_had_error(const CodeGenContext *context) {
    return context && context->errors_reported > 0;
}

// 计算两个浮点操作数共同提升后的类型；任一侧为 f64 时整体提升到 f64。
enum LiteralType common_float_type(enum LiteralType left, enum LiteralType right) {
    if (left == LITERAL_F64 || right == LITERAL_F64) return LITERAL_F64;
    return LITERAL_F32;
}

// 定义在文件后部：drop glue 要用它取已注册函数的 LLVM 类型。
static LLVMTypeRef create_function_type(CodeGenContext *context, FunctionNode *function);

// ---------------------------------------------------------------------------
// 声明属性：对齐计算、局部静态存储、@llvm.used 收集
// ---------------------------------------------------------------------------

// 把一个 LLVM 全局 / 函数登记进 @llvm.used，避免 GlobalDCE 和链接器 --gc-sections
// 把它删掉。真正的 @llvm.used 数组在 generate_code 末尾统一生成。
static void mark_value_used(CodeGenContext *context, LLVMValueRef value) {
    if (!value) return;
    if (context->used_value_count == context->used_value_capacity) {
        unsigned capacity = context->used_value_capacity
            ? context->used_value_capacity * 2 : 8;
        LLVMValueRef *grown = realloc(
            context->used_values, sizeof(LLVMValueRef) * capacity);
        if (!grown) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        context->used_values = grown;
        context->used_value_capacity = capacity;
    }
    context->used_values[context->used_value_count++] = value;
}

static uint64_t align_up_u64(uint64_t value, unsigned alignment) {
    if (alignment <= 1) return value;
    uint64_t mask = (uint64_t)alignment - 1;
    return (value + mask) & ~mask;
}

// 类型的实际对齐：在 LLVM ABI 对齐基础上叠加 `#[align(N)]` 结构体（含嵌套字段 /
// 数组元素）的要求。结构体对齐必须自己算 —— LLVM 具名结构体类型没有显式对齐
// 属性，`#[align]` 是通过显式填充字段 + 全局/局部 alloca 的 align 实现的。
static unsigned type_effective_alignment(CodeGenContext *context,
                                         const VarTypeNode *type, int depth);
static unsigned struct_effective_alignment(CodeGenContext *context,
                                           const StructNode *structure,
                                           int depth);

static unsigned struct_effective_alignment(CodeGenContext *context,
                                           const StructNode *structure,
                                           int depth) {
    if (!structure || depth > 64) return 1;
    unsigned alignment = 1;
    if (!tap_struct_is_packed(structure)) {
        for (ASTNode *node = structure->fields; node; node = node->next) {
            unsigned field_alignment = type_effective_alignment(
                context, ((StructFieldNode *)node)->field_type, depth + 1);
            if (field_alignment > alignment) alignment = field_alignment;
        }
    }
    unsigned explicit_alignment = tap_align_attribute(structure->attributes);
    if (explicit_alignment > alignment) alignment = explicit_alignment;
    return alignment ? alignment : 1;
}

static unsigned type_effective_alignment(CodeGenContext *context,
                                         const VarTypeNode *type, int depth) {
    if (!type || depth > 64) return 1;
    if (type->is_array) {
        return type_effective_alignment(context, type->element_type, depth + 1);
    }
    if (type->struct_name && !type->is_pointer && !type->is_reference &&
        !type->is_function_pointer) {
        StructNode *structure =
            tap_find_struct(context->program, type->struct_name);
        if (structure) {
            return struct_effective_alignment(context, structure, depth + 1);
        }
    }
    LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
    unsigned alignment = LLVMABIAlignmentOfType(
        LLVMGetModuleDataLayout(context->module), llvm_type);
    return alignment ? alignment : 1;
}

static unsigned declaration_alignment(CodeGenContext *context,
                                      const VarTypeNode *type,
                                      const AttributeNode *attributes) {
    unsigned alignment = type ? type_effective_alignment(context, type, 0) : 1;
    unsigned explicit_alignment = tap_align_attribute(attributes);
    if (explicit_alignment > alignment) alignment = explicit_alignment;
    return alignment ? alignment : 1;
}

// alignof(T) 的公开入口：按 tap 的有效对齐计算（含 #[align] 结构体与嵌套字段）。
unsigned tap_type_alignment(CodeGenContext *context, const VarTypeNode *type) {
    if (!context || !type) return 1;
    return type_effective_alignment(context, type, 0);
}

// offsetof(T, field) 的共用实现：校验类型、查字段、按实际 LLVM 布局取偏移。
// 结构体的 #[align] 填充已经作为显式字段写进 LLVM 类型，LLVMOffsetOfElement 给出的
// 偏移就是最终偏移；packed 结构体同理。
int tap_struct_field_offset(CodeGenContext *context, VarTypeNode *type,
                            const char *field_name, const ASTNode *blame,
                            uint64_t *offset_out) {
    validate_var_type(context, type);
    int is_struct = type && type->struct_name && !type->is_pointer &&
                    !type->is_reference && !type->is_array &&
                    !type->is_function_pointer;
    StructNode *structure = is_struct
        ? tap_find_struct(context->program, type->struct_name) : NULL;
    if (!structure) {
        report_error(blame, "offsetof requires a struct type");
    }
    StructFieldNode *field =
        tap_find_struct_field(structure, field_name, NULL);
    if (!field) {
        report_error(blame, "struct '%s' has no field '%s'",
                     tap_strip_module_prefix(structure->name), field_name);
    }
    LLVMTypeRef struct_type =
        get_llvm_struct_type_by_name(context, type->struct_name);
    *offset_out = LLVMOffsetOfElement(
        LLVMGetModuleDataLayout(context->module), struct_type,
        field->llvm_index);
    return 1;
}

// 类型在我们生成的 LLVM 结构体布局里的字节数。命名结构体自己算，避免在
// declare_struct_types 里对尚未填充 body 的前向引用结构体调用 LLVMStoreSizeOfType。
static uint64_t type_storage_size(CodeGenContext *context,
                                  const VarTypeNode *type, int depth);
static unsigned type_natural_alignment(CodeGenContext *context,
                                       const VarTypeNode *type, int depth);

static uint64_t struct_desired_size(CodeGenContext *context,
                                    const StructNode *structure, int depth) {
    if (!structure || depth > 64) return 0;
    int packed = tap_struct_is_packed(structure);
    uint64_t offset = 0;
    for (ASTNode *node = structure->fields; node; node = node->next) {
        const VarTypeNode *field_type = ((StructFieldNode *)node)->field_type;
        if (!packed) {
            offset = align_up_u64(
                offset, type_effective_alignment(context, field_type, depth + 1));
        }
        offset += type_storage_size(context, field_type, depth + 1);
    }
    return align_up_u64(
        offset, struct_effective_alignment(context, structure, depth + 1));
}

static uint64_t type_storage_size(CodeGenContext *context,
                                  const VarTypeNode *type, int depth) {
    if (!type || depth > 64) return 0;
    if (type->is_array) {
        return type_storage_size(context, type->element_type, depth + 1) *
               type->array_length;
    }
    if (type->struct_name && !type->is_pointer && !type->is_reference &&
        !type->is_function_pointer) {
        StructNode *structure =
            tap_find_struct(context->program, type->struct_name);
        if (structure) return struct_desired_size(context, structure, depth + 1);
    }
    return LLVMStoreSizeOfType(LLVMGetModuleDataLayout(context->module),
                               get_llvm_var_type(context, type));
}

static unsigned struct_natural_alignment(CodeGenContext *context,
                                         const StructNode *structure,
                                         int depth) {
    if (!structure || depth > 64) return 1;
    if (tap_struct_is_packed(structure)) return 1;
    unsigned alignment = 1;
    for (ASTNode *node = structure->fields; node; node = node->next) {
        unsigned field_alignment = type_natural_alignment(
            context, ((StructFieldNode *)node)->field_type, depth + 1);
        if (field_alignment > alignment) alignment = field_alignment;
    }
    return alignment ? alignment : 1;
}

static unsigned type_natural_alignment(CodeGenContext *context,
                                       const VarTypeNode *type, int depth) {
    if (!type || depth > 64) return 1;
    if (type->is_array) {
        return type_natural_alignment(context, type->element_type, depth + 1);
    }
    if (type->struct_name && !type->is_pointer && !type->is_reference &&
        !type->is_function_pointer) {
        StructNode *structure =
            tap_find_struct(context->program, type->struct_name);
        if (structure) {
            return struct_natural_alignment(context, structure, depth + 1);
        }
    }
    unsigned alignment = LLVMABIAlignmentOfType(
        LLVMGetModuleDataLayout(context->module),
        get_llvm_var_type(context, type));
    return alignment ? alignment : 1;
}

// 设置目标段名。tap 源码里的 #[section] 按 ELF 习惯只写一个段名（如 ".boot.data"），
// 而 Mach-O 要求 "segment,section" 两段式。Apple 目标下按用途补默认段：函数放
// __TEXT、数据放 __DATA，并去掉 ELF 风格的前导点；函数段还必须带
// regular,pure_instructions 标志，否则链接器和 lli 都会把带栈展开信息的代码段
// 当成非代码段（ld 警告，ORC JIT 直接崩溃）。已经带逗号的视为用户手动写了
// Mach-O 段名，原样透传。
static void set_section_name(CodeGenContext *context, LLVMValueRef value,
                             const char *section, int is_function) {
    if (!section) return;
    const char *triple = context->target_triple;
    int mach_o = triple && (strstr(triple, "apple") || strstr(triple, "darwin"));
    if (!mach_o || strchr(section, ',')) {
        LLVMSetSection(value, section);
        return;
    }
    const char *name = section[0] == '.' ? section + 1 : section;
    const char *segment = is_function ? "__TEXT" : "__DATA";
    const char *flags = is_function ? ",regular,pure_instructions" : "";
    size_t size = strlen(segment) + 1 + strlen(name) + strlen(flags) + 1;
    char *mach_o_section = malloc(size);
    if (!mach_o_section) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    snprintf(mach_o_section, size, "%s,%s%s", segment, name, flags);
    LLVMSetSection(value, mach_o_section);
    free(mach_o_section);
}

// 为局部声明分配存储：普通局部走栈上 alloca；带 `#[section]` / `#[used]` 的局部
// 提升成内部全局（类似 C 的 static 局部），这样段和保留语义才有地方落。
static LLVMValueRef create_declaration_storage(CodeGenContext *context,
                                               VarDeclNode *declaration,
                                               LLVMTypeRef llvm_type) {
    const char *section = tap_section_attribute(declaration->attributes);
    int used = find_attribute(declaration->attributes, "used") != NULL;
    unsigned alignment =
        declaration_alignment(context, declaration->type, declaration->attributes);
    LLVMValueRef storage;
    if (section || used) {
        char name[256];
        snprintf(name, sizeof(name), "__tap_static_%u_%s",
                 context->static_local_counter++, declaration->name);
        storage = LLVMAddGlobal(context->module, llvm_type, name);
        LLVMSetLinkage(storage, LLVMInternalLinkage);
        LLVMSetInitializer(storage, LLVMConstNull(llvm_type));
        set_section_name(context, storage, section, 0);
        if (used) mark_value_used(context, storage);
    } else {
        storage = create_entry_alloca(context, llvm_type, declaration->name);
    }
    if (alignment > 1) LLVMSetAlignment(storage, alignment);
    return storage;
}

// 生成 @llvm.used：把带 #[used] 的全局 / 函数指针放进 appending 元数据数组。
static void finalize_used_values(CodeGenContext *context) {
    if (context->used_value_count == 0) return;
    LLVMTypeRef pointer_type =
        LLVMPointerType(LLVMInt8TypeInContext(context->context), 0);
    LLVMTypeRef array_type = LLVMArrayType2(
        pointer_type, context->used_value_count);
    LLVMValueRef initializer = LLVMConstArray2(
        pointer_type, context->used_values, context->used_value_count);
    LLVMValueRef used = LLVMAddGlobal(context->module, array_type, "llvm.used");
    LLVMSetInitializer(used, initializer);
    LLVMSetLinkage(used, LLVMAppendingLinkage);
    LLVMSetSection(used, "llvm.metadata");
}

// 生成字符串常量的字节数组（显式长度 + 尾部 NUL）并返回首元素指针。
// 定义在文件后半段，这里先声明 —— 字符串字面量表达式要用它。

// 诊断里显示的函数名，优先用改名前的原名。定义在文件后部。

// 根据位宽和符号信息选择最小可承载的整数类型。
static enum LiteralType integer_type_for(unsigned bits, int is_unsigned) {
    if (bits <= 8) return is_unsigned ? LITERAL_U8 : LITERAL_I8;
    if (bits <= 16) return is_unsigned ? LITERAL_U16 : LITERAL_I16;
    if (bits <= 32) return is_unsigned ? LITERAL_U32 : LITERAL_I32;
    if (bits <= 64) return is_unsigned ? LITERAL_U64 : LITERAL_I64;
    return is_unsigned ? LITERAL_U128 : LITERAL_I128;
}

// 计算两个整数操作数共同提升后的整数类型 —— 按 **C 的 usual arithmetic conversions**。
//
// tap 不做 C 的整型提升（窄类型就按窄宽度求值，见 docs/data-types.md 的「运算宽度」），
// 所以这里只处理「位宽对齐 + 有无符号」这一步：
//
//   - 同号：取位宽较大的那个。
//   - 一 signed 一 unsigned：
//       · unsigned 的位宽 >= signed 的位宽 → 结果 unsigned（C 里比的是「秩」，
//         这里位宽和秩一致）
//       · 否则（signed 更宽）→ 结果 signed —— 更宽的 signed 一定能表示更窄 unsigned
//         的全部值，C 就是这么定的
//
// 所以 `i64 / u32` 是 **signed** 除法（i64 装得下全部 u32），而 `i32 / u32` 是 unsigned
// （同宽，unsigned 胜）。早先的实现是「只要有一边 unsigned 就 unsigned」，比 C 激进：
// `i64 / u32`、`i32 / u8` 都会被当成无符号，负数会被重新解释成巨大值。
enum LiteralType common_integer_type(enum LiteralType left, enum LiteralType right) {
    unsigned left_bits = integer_type_bits(left);
    unsigned right_bits = integer_type_bits(right);
    unsigned bits = left_bits > right_bits ? left_bits : right_bits;

    int left_unsigned = is_unsigned_type(left);
    int right_unsigned = is_unsigned_type(right);
    if (left_unsigned == right_unsigned) {
        return integer_type_for(bits, left_unsigned);
    }

    unsigned unsigned_bits = left_unsigned ? left_bits : right_bits;
    unsigned signed_bits = left_unsigned ? right_bits : left_bits;
    return integer_type_for(bits, unsigned_bits >= signed_bits);
}

// 插入数组符号，并记录完整数组类型信息。
static void insert_array_symbol(CodeGenContext *context, const char *name,
                                LLVMValueRef value, const VarTypeNode *array_type,
                                int is_const) {
    insert_typed_symbol(context, name, value, array_type, is_const);
}

// 释放当前函数生成过程中使用的局部符号表。
static void free_symbols(Symbol *symbols) {
    while (symbols) {
        Symbol *next = symbols->next;
        free(symbols->name);
        free(symbols->moved_fields);
        free(symbols);
        symbols = next;
    }
}

// tap 的普通函数没法在函数体里转发变参：LLVM 没有「把当前函数的变参原样传给被调用者」
// 这种指令，函数体里根本看不见那些实参。所以变参的普通函数只允许写成一句纯转发，
// 由编译期把它整个合并到目标函数上。
//
// 判定形态，三条必须同时成立：
//   1. 函数体恰好一条 `return <call>;`
//   2. <call> 带 `...` 转发标记，且实参按顺序正好是本函数的具名形参
//   3. 目标函数存在，而且它也是变参函数
// 满足时把目标函数写进 *target_out 并返回 1，否则返回 0。
static int variadic_forward_target(
    CodeGenContext *context, FunctionNode *function, FunctionNode **target_out) {
    if (!function->is_variadic || function->is_extern) return 0;

    ASTNode *body = function->body;
    if (!body || body->next || body->type != NODE_RETURN) return 0;

    ASTNode *value = ((ReturnNode *)body)->expression;
    if (!value || value->type != NODE_FUNCTION_CALL) return 0;

    FunctionCallNode *call = (FunctionCallNode *)value;
    if (!call->forwards_variadic || call->type_arguments) return 0;

    // 实参必须按顺序对应本函数的具名形参，否则转发出去的根本不是传进来的那些值。
    ASTNode *argument = call->arguments;
    for (ASTNode *param = function->params; param; param = param->next) {
        if (!argument || argument->type != NODE_IDENTIFIER) return 0;
        if (strcmp(((IdentifierNode *)argument)->name,
                   ((IdentifierNode *)param)->name) != 0) {
            return 0;
        }
        argument = argument->next;
    }
    if (argument) return 0;

    FunctionNode *target =
        call->receiver ? NULL : tap_find_function(context->program, call->name);
    if (!target || !target->is_variadic) return 0;

    *target_out = target;
    return 1;
}

// 收集所有变参转发函数并建立映射表。变参的普通函数如果不是纯转发形态就直接报错——
// 那种函数没法生成出正确的代码。
static void collect_variadic_forwards(CodeGenContext *context) {
    if (!context->program) return;
    for (ASTNode *node = context->program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        if (!function->is_variadic || function->is_extern) continue;

        FunctionNode *target = NULL;
        if (!variadic_forward_target(context, function, &target)) {
            report_error_at(function->filename,
                            function->line, function->column,
                            "variadic function '%s' must forward its arguments in a single call, "
                            "for example `return printf(format, ...);`",
                            function_display_name(function)); // 中文：变参函数体必须是一句纯转发
        }

        VariadicForward *forward = malloc(sizeof(VariadicForward));
        if (!forward) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        forward->from = function->name;
        forward->owner = function;
        forward->target = target;
        // print 是语言保留的便利名字：单实参时按实参类型自动挑格式串。
        forward->auto_format = strcmp(function->name, "print") == 0;
        forward->next = context->variadic_forwards;
        context->variadic_forwards = forward;
    }
}

// 结构体 / 枚举 / 字段的查找统一在 types.c（单态化也用同一份）。

// 解析 Enum.Member 形式的枚举成员，并返回成员的判别序号。
// 只对无载荷枚举成立：带载荷的成员必须写成 Enum.Member(...) 构造。
int enum_variant_value(CodeGenContext *context, const char *name, uint64_t *value_out) {
    EnumVariantNode *variant = NULL;
    EnumNode *enum_node = variant_reference(context, name, &variant);
    if (!enum_node || enum_node->has_payload) return 0;
    if (value_out) *value_out = variant->tag;
    return 1;
}

// 返回函数的标量返回类型；未声明返回类型即**无返回值**（LITERAL_VOID）。
//
// 早期这里返回默认整数类型（i32），函数末尾隐式 `return 0`，只是为了兼容
// `fn main() { ... }` 这种写法。现在「省略返回类型」统一表示 void，和
// 函数指针签名的 `*fn(...)`（`codegen.c` 的 llvm_function_pointer_signature 里
// return_type 为 NULL 时同样按 void 处理）保持一致。
enum LiteralType function_return_type(FunctionNode *function) {
    // 找不到函数时沿用旧的默认整数类型：真正的诊断是「未定义函数」，
    // 不该在这里被伪装成「无返回值」而报成类型不匹配。
    if (!function) return default_integer_type();
    return function->return_type ? function->return_type->type : LITERAL_VOID;
}

// 返回 LLVM 中使用的函数名；用户 main 会重命名为内部入口。
const char *llvm_function_name(const FunctionNode *function) {
    return function && !function->is_extern && strcmp(function->name, "main") == 0
        ? "__tap_user_main"
        : function->name;
}

// 查找结构体字面量中的初始化字段。
static StructInitFieldNode *find_struct_init_field(
    StructLiteralNode *literal, const char *name) {
    for (ASTNode *field = literal->fields; field; field = field->next) {
        StructInitFieldNode *init = (StructInitFieldNode *)field;
        if (strcmp(init->name, name) == 0) return init;
    }
    return NULL;
}

// 字段类型是不是本结构体的泛型类型参数（模板里的 `T`）。
//
// 代码生成阶段拿到的本该是特化后的具体类型，这里只是兜底：真拿 `T` 去和实际值比较会
// 一律不等，把合法的泛型结构体字面量误判成类型不匹配。
static int is_generic_type_parameter(
    const StructNode *struct_node, const VarTypeNode *type) {
    if (!struct_node || !type || !type->struct_name) return 0;
    for (ASTNode *node = struct_node->type_params; node; node = node->next) {
        if (strcmp(((IdentifierNode *)node)->name, type->struct_name) == 0) return 1;
    }
    return 0;
}

// 校验结构体字面量字段是否完整、无重复、无未知字段，以及**初始化值的类型**。
static void validate_struct_literal_fields(
    CodeGenContext *context, StructNode *struct_node, StructLiteralNode *literal) {
    for (ASTNode *init_node = literal->fields; init_node; init_node = init_node->next) {
        StructInitFieldNode *init = (StructInitFieldNode *)init_node;
        StructFieldNode *field = tap_find_struct_field(struct_node, init->name, NULL);
        if (!field) {
            report_error((const ASTNode *)init_node, "struct '%s' has no field '%s'",
                    tap_strip_module_prefix(struct_node->name), init->name); // 中文：结构体没有该字段
        }
        // 初始化值必须和字段类型匹配。不查的话宽度不符的值会按错误布局写进去，**静默冲掉
        // 相邻字段**：`struct P { x: i32, y: i32 }` 写 `P { x: "hello", y: 7 }`，
        // 8 字节的指针塞进 4 字节的 x，把 y 从 7 变成 1。
        // 位置报在字段名上（parse_struct_literal 会给 StructInitFieldNode 盖章），
        // 比指到值那边更清楚是哪个字段出的问题。
        if (field->field_type && !is_generic_type_parameter(struct_node, field->field_type) &&
            !expression_assignable_to(context, init->expression, field->field_type)) {
            report_error((const ASTNode *)init_node, "struct '%s' field '%s' type mismatch",
                    tap_strip_module_prefix(struct_node->name), init->name); // 中文：结构体字段类型不匹配
        }
        for (ASTNode *other = init_node->next; other; other = other->next) {
            if (strcmp(init->name, ((StructInitFieldNode *)other)->name) == 0) {
                report_error((const ASTNode *)literal, "duplicate struct initializer field '%s'",
                        init->name); // 中文：重复的结构体初始化字段
            }
        }
    }

    for (ASTNode *field_node = struct_node->fields; field_node; field_node = field_node->next) {
        StructFieldNode *field = (StructFieldNode *)field_node;
        if (!find_struct_init_field(literal, field->name)) {
            report_error((const ASTNode *)literal, "missing initializer for field '%s.%s'",
                    struct_node->name, field->name); // 中文：缺少结构体字段初始化
        }
        validate_var_type(context, field->field_type);
    }
}

// 生成结构体字面量的 LLVM 聚合值。
static LLVMValueRef generate_struct_literal_value(
    CodeGenContext *context, StructLiteralNode *literal, const VarTypeNode *target_type) {
    if (!target_type || !target_type->struct_name ||
        strcmp(literal->struct_name, target_type->struct_name) != 0) {
        report_error((const ASTNode *)literal, "struct initializer type mismatch"); // 中文：结构体初始化类型不匹配
    }

    StructNode *struct_node = tap_find_struct(context->program, literal->struct_name);
    if (!struct_node) {
        report_error((const ASTNode *)literal, "undefined struct type '%s'",
                literal->struct_name); // 中文：未定义的结构体类型
    }
    validate_struct_literal_fields(context, struct_node, literal);

    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, literal->struct_name);
    LLVMValueRef value = LLVMGetUndef(struct_type);
    for (ASTNode *field_node = struct_node->fields;
         field_node; field_node = field_node->next) {
        StructFieldNode *field = (StructFieldNode *)field_node;
        StructInitFieldNode *init = find_struct_init_field(literal, field->name);
        LLVMValueRef field_value =
            generate_expression_for_type(context, init->expression, field->field_type);
        // 字段初始化按值收：`Holder { inner: v }` 把 v 的值搬进了结构体。
        note_expression_moved(context, init->expression, field->field_type);
        value = LLVMBuildInsertValue(
            context->builder, value, field_value, field->llvm_index, "struct_insert");
    }
    return value;
}

// 校验构造上显式写的类型实参（`Enum<T>.Member(...)`）。
// 实例化始终由目标类型驱动，显式实参起的是断言作用：数量要和枚举声明一致，每一项也要和
// 推断出的实参相符。这样写错了会直接报错，而不是被静默忽略。
// 类型实参在泛型单态化阶段已经解析过，这里可以直接比较。
static void validate_variant_type_arguments(
    CodeGenContext *context, const EnumNode *enum_node,
    ASTNode *explicit_arguments, const VarTypeNode *target_type) {
    (void)context;
    if (!explicit_arguments) return;

    unsigned declared = 0;
    for (ASTNode *node = enum_node->type_params; node; node = node->next) declared++;
    unsigned given = 0;
    for (ASTNode *node = explicit_arguments; node; node = node->next) given++;
    if (declared != given) {
        fprintf(stderr,
            "error: enum '%s' takes %u type argument(s), but %u were given\n",
            enum_node->name, declared, given); // 中文：枚举类型实参数量不匹配
        exit(1);
    }

    // 目标类型不是同一个泛型枚举的实例化时无从比较，到此为止。
    if (!target_type || !target_type->type_arguments) return;

    ASTNode *explicit_node = explicit_arguments;
    ASTNode *inferred_node = target_type->type_arguments;
    unsigned index = 1;
    for (; explicit_node && inferred_node;
         explicit_node = explicit_node->next, inferred_node = inferred_node->next) {
        if (!tap_type_equal((VarTypeNode *)explicit_node,
                            (VarTypeNode *)inferred_node)) {
            fprintf(stderr,
                "error: type argument %u of enum '%s' does not match the target type\n",
                index, enum_node->name); // 中文：显式类型实参与目标类型不符
            exit(1);
        }
        index++;
    }
}

// 根据完整目标类型生成表达式，结构体和数组保留高层类型信息。
LLVMValueRef generate_expression_for_type(
    CodeGenContext *context, ASTNode *expression, const VarTypeNode *target_type) {
    // match 的表达式形式要在这里处理：它必须拿到目标类型才知道每个分支按什么类型求值。
    if (expression && expression->type == NODE_MATCH_STATEMENT &&
        match_is_expression((MatchStatementNode *)expression)) {
        if (!target_type) {
            fprintf(stderr,
                "error: match expression needs a target type"
                " (add a type annotation)\n");
            exit(1); // 中文：match 表达式需要目标类型（补上类型标注）
        }
        return generate_match_expression(
            context, (MatchStatementNode *)expression, target_type);
    }
    // `expr?` 同样要有目标类型，才知道成功那条路按什么类型取载荷。
    if (expression && expression->type == NODE_TRY) {
        if (!target_type) {
            fprintf(stderr,
                "error: `?` needs a target type (add a type annotation)\n");
            exit(1); // 中文：? 需要目标类型（补上类型标注）
        }
        return generate_try_expression(
            context, (TryNode *)expression, target_type);
    }
    if (!target_type) return generate_expression(context, expression);
    if (target_type->is_array) {
        return generate_array_value(context, expression, target_type);
    }
    if (target_type->is_slice) {
        if (!expression_assignable_to(context, expression, target_type)) {
            codegen_error(context, (const ASTNode *)expression,
                          "slice expression type mismatch"); // 中文：切片表达式类型不匹配
            return LLVMConstNull(get_llvm_var_type(context, target_type));
        }
        // 数组降级成切片：`&arr` / `&mut arr` → `{数组地址, 长度}`。
        // 长度是编译期常量，直接填进胖指针的第 1 个字段。
        if (expression && expression->type == NODE_REFERENCE) {
            VarTypeNode *source_type = expression_full_type(context, expression);
            if (source_type && source_type->is_reference &&
                source_type->element_type && source_type->element_type->is_array) {
                uint64_t length = source_type->element_type->array_length;
                free_ast((ASTNode *)source_type);
                LLVMValueRef pointer = generate_reference(
                    context, (ReferenceNode *)expression);
                LLVMTypeRef slice_type = get_llvm_var_type(context, target_type);
                LLVMValueRef value = LLVMGetUndef(slice_type);
                value = LLVMBuildInsertValue(context->builder, value, pointer, 0,
                                             "slice_ptr");
                LLVMValueRef length_value = LLVMConstInt(
                    LLVMInt64TypeInContext(context->context), length, 0);
                return LLVMBuildInsertValue(context->builder, value, length_value,
                                            1, "slice_len");
            }
            free_ast((ASTNode *)source_type);
        }
        return generate_expression(context, expression);
    }
    if (target_type->is_function_pointer) {
        if (is_null_literal(expression)) {
            return LLVMConstNull(get_llvm_var_type(context, target_type));
        }
        if (!expression_assignable_to(context, expression, target_type)) {
            codegen_error(context, (const ASTNode *)expression,
                          "function pointer expression type mismatch"); // 中文：函数指针表达式类型不匹配
            // 类型对不上就别再按目标类型用它，交个空指针让上层指令保持合法。
            return LLVMConstNull(get_llvm_var_type(context, target_type));
        }
        return generate_expression(context, expression);
    }
    if (target_type->is_pointer) {
        // null 按目标指针类型生成零值。
        if (is_null_literal(expression)) {
            return LLVMConstNull(get_llvm_var_type(context, target_type));
        }
        if (!expression_assignable_to(context, expression, target_type)) {
            codegen_error(context, (const ASTNode *)expression,
                          "pointer expression type mismatch"); // 中文：指针表达式类型不匹配
            return LLVMConstNull(get_llvm_var_type(context, target_type));
        }
        return generate_expression(context, expression);
    }
    if (target_type->struct_name) {
        if (!expression_assignable_to(context, expression, target_type)) {
            codegen_error(context, (const ASTNode *)expression,
                          "struct expression type mismatch"); // 中文：结构体表达式类型不匹配
            // 结构体零值：整条语句的值类型仍然对得上，IR 保持合法。
            return LLVMConstNull(get_llvm_var_type(context, target_type));
        }
        if (expression && expression->type == NODE_STRUCT_LITERAL) {
            return generate_struct_literal_value(
                context, (StructLiteralNode *)expression, target_type);
        }
        if (expression && expression->type == NODE_FUNCTION_CALL) {
            // 载荷枚举构造只在有目标类型时才成立，这里负责真正生成值。
            FunctionCallNode *call = (FunctionCallNode *)expression;
            EnumVariantNode *variant = NULL;
            EnumNode *enum_node = variant_reference(context, call->name, &variant);
            if (enum_node && enum_node->has_payload) {
                validate_variant_type_arguments(
                    context, enum_node, call->enum_type_arguments, target_type);
                LLVMValueRef constructed = generate_variant_value(
                    context, target_type->struct_name, enum_node, variant,
                    call->arguments, call->filename, call->line, call->column);
                // 构造值本身就是「一份还没被谁接管的值」：登记之后，赋值 / 返回 /
                // 当作 match 的被匹配值都能直接转移所有权，不必再 retain 一次。
                // 没人接管的（`Kind.None;` 这种裸表达式）由语句末统一释放。
                note_owned_temporary(context, constructed, target_type);
                return constructed;
            }
        }
        if (expression && expression->type == NODE_IDENTIFIER) {
            // 载荷枚举的无载荷成员：Shape.Empty 直接构造只带标签的值。
            IdentifierNode *identifier = (IdentifierNode *)expression;
            EnumVariantNode *bare = NULL;
            EnumNode *bare_enum = bare_variant_reference(
                context, identifier->name, &bare);
            if (bare_enum) {
                validate_variant_type_arguments(
                    context, bare_enum, identifier->enum_type_arguments, target_type);
                return generate_variant_value(context, target_type->struct_name,
                    bare_enum, bare, NULL, NULL, 0, 0);
            }
        }
        // 剩下的都交给不带目标类型的路径：字段访问已经是 NODE_FIELD_ACCESS 链，
        // 由 expression_address + GEP 处理，不再有「拆带点名字」这一支。
        return generate_expression(context, expression);
    }
    return generate_expression_as(context, expression, target_type->type);
}

// 插入一个运行时守卫：condition 为假时打印 format 并退出。
//
// 整数除零、有符号 MIN / -1、移位量越界在 LLVM 里都是**未定义行为**：arm64 上 `1 / 0`
// 返回 0、`1 << 32` 返回 1，x86 上除零触发 SIGFPE；常量折叠时还可能折出完全不同的值
// （`let x: i32 = 1; x << 32` 会折成 644870）。同一份程序的行为取决于架构和优化方式，
// 这不能接受，所以这里插检查 —— 和数组越界、字符串越界同一套处理。
//
// 真正的运算只在 pass 块里生成，失败块直接 exit，不会执行到那条未定义指令。
// `argument` 为 NULL 时 `argument_count` 传 0。
void emit_integer_guard(
    CodeGenContext *context, LLVMValueRef condition, const char *format,
    LLVMValueRef argument, unsigned argument_count) {
    if (context->no_runtime_checks) return;
    LLVMValueRef function =
        LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef pass_block = LLVMAppendBasicBlockInContext(
        context->context, function, "int_guard_pass");
    LLVMBasicBlockRef fail_block = LLVMAppendBasicBlockInContext(
        context->context, function, "int_guard_fail");
    LLVMBuildCondBr(context->builder, condition, pass_block, fail_block);

    LLVMPositionBuilderAtEnd(context->builder, fail_block);
    LLVMValueRef printf_arguments[2] = {
        LLVMBuildGlobalStringPtr(context->builder, format, "int_guard_format"),
        argument
    };
    LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                   printf_arguments, argument_count + 1, "int_guard_printf");
    LLVMValueRef exit_argument =
        LLVMConstInt(LLVMInt32TypeInContext(context->context), 1, 0);
    LLVMBuildCall2(context->builder, context->exit_type, context->exit_func,
                   &exit_argument, 1, "");
    LLVMBuildUnreachable(context->builder);

    LLVMPositionBuilderAtEnd(context->builder, pass_block);
}

// 解引用一个指针值之前检查非空。
//
// C 里解引用 null 是未定义行为（通常直接段错误）。这里和除零、数组越界同一风格：
// 明确报错退出，而不是崩在 SIGSEGV。
//
// 三条解引用路径都要过这里：`*p` 读、`p[i]`（含 `*p = v`，它在 parser 里脱糖成
// `p[0] = v`）、`p.field`。
//
// 消息带 `文件:行:列` —— 运行时报错没有编译期的 `-->` 上下文，不带位置的话用户只
// 知道「崩了」，不知道该改哪一行。节点没有位置信息时退回只打一句话。
void emit_null_guard(CodeGenContext *context, LLVMValueRef pointer,
                            const ASTNode *node) {
    if (context->no_runtime_checks) return;
    LLVMValueRef non_null =
        LLVMBuildICmp(context->builder, LLVMIntNE, pointer,
                      LLVMConstNull(LLVMTypeOf(pointer)), "pointer_non_null");

    char message[1024];
    if (node && node->loc.file) {
        snprintf(message, sizeof(message),
                 "Null pointer dereference at %s:%u:%u\n", node->loc.file,
                 (unsigned)node->loc.line, (unsigned)node->loc.column);
    } else {
        snprintf(message, sizeof(message), "Null pointer dereference\n");
    }
    emit_integer_guard(context, non_null, message, NULL, 0); // 中文：解引用空指针
}

// 表达式本身是不是「无返回值函数的调用」。这类表达式只能作语句用，出现在任何
// 值位置都该报「没有值可用」，而不是让它退化成类型不匹配。
static int expression_is_void_call(CodeGenContext *context, ASTNode *expression) {
    if (!expression || expression->type != NODE_FUNCTION_CALL) return 0;
    return call_returns_no_value(context, (FunctionCallNode *)expression);
}

void generate_statement_list(CodeGenContext *context, ASTNode *statement);

// 生成变量或结构体字段赋值语句。
static void generate_assignment(CodeGenContext *context, AssignmentNode *assignment) {
    if (expression_is_void_call(context, assignment->expression)) {
        report_error((const ASTNode *)assignment->expression,
                     "function '%s' returns no value and cannot be used in an expression", // 中文：无返回值函数不能当表达式用
                     ((FunctionCallNode *)assignment->expression)->name);
    }
    Symbol *symbol = find_symbol(context, assignment->name);
    VarDeclNode *global_variable =
        symbol ? NULL : find_global_constant(context, assignment->name);
    if (global_variable) {
        if (global_variable->is_const) {
            report_error((const ASTNode *)assignment,
                         "cannot assign to constant '%s'", assignment->name); // 中文：不能给常量赋值
        }
        if (global_variable->type->is_array) {
            report_error((const ASTNode *)assignment,
                         "assigning an entire array is not supported yet"); // 中文：第一版数组暂不支持整个数组赋值
        }
        if (!expression_assignable_to(context, assignment->expression,
                                      global_variable->type)) {
            report_error((const ASTNode *)assignment->expression,
                         "assignment type mismatch for '%s'", assignment->name); // 中文：赋值类型不匹配
        }
        LLVMValueRef value = generate_expression_for_type(
            context, assignment->expression, global_variable->type);
        LLVMValueRef global =
            global_variable_address(context, assignment->name);
        if (!global) {
            report_undefined_name(context, assignment->name,
                                  (const ASTNode *)assignment);
        }
        if (type_contains_string(context, global_variable->type)) {
            // 可变全局里的 String 也要记账：新值先拿一份引用（临时值直接转移，
            // 别处借来的再 retain），再放掉旧值 —— 自赋值 `G = G` 不能先放旧值。
            if (!take_pending_owned(context, value)) {
                emit_retain_value(context, value, global_variable->type);
            }
            emit_drop_slot(context, global, global_variable->type);
            note_expression_moved(context, assignment->expression,
                                  global_variable->type);
        }
        LLVMBuildStore(context->builder, value, global);
        return;
    }
    if (!symbol) {
        // 带点的名字在这里已经不可能出现：names.c 把 `p.x = v` 改写成了
        // FIELD_ASSIGNMENT（见 generate_field_assignment）。这条兜底只剩「名字根本不是
        // 变量」的情况 —— 命名空间成员（`math.PI = 3`）和拼错的名字。
        report_undefined_name(context, assignment->name,
                              (const ASTNode *)assignment);
    }
    if (symbol->is_const) {
        report_error((const ASTNode *)assignment, "cannot assign to constant '%s'", assignment->name); // 中文：不能给常量赋值
    }
    if (symbol->array_type) {
        report_error((const ASTNode *)assignment, "assigning an entire array is not supported yet"); // 中文：第一版数组暂不支持整个数组赋值
    }
    if (symbol->declared_type &&
        !expression_assignable_to(context, assignment->expression, symbol->declared_type)) {
        report_error((const ASTNode *)assignment->expression, "assignment type mismatch for '%s'",
                assignment->name); // 中文：赋值类型不匹配
    }
    LLVMValueRef value = symbol->declared_type
        ? generate_expression_for_type(context, assignment->expression, symbol->declared_type)
        : generate_expression_as(context, assignment->expression, symbol->type);
    const VarTypeNode *assigned_type = symbol->declared_type
        ? symbol->declared_type
        : (symbol->type == LITERAL_STRING ? context->string_type_node : NULL);
    if (type_contains_string(context, assigned_type)) {
        // 新值先拿到一份引用（临时值直接转移，别处借来的值再 retain 一次），然后才放掉
        // 旧值 —— `s = s` 这种自赋值不能先 release，否则可能把唯一一份引用释放掉。
        if (!take_pending_owned(context, value)) {
            emit_retain_value(context, value, assigned_type);
        }
    }
    if (symbol->owns_value && !symbol->moved_away) {
        // 覆盖旧值就是丢掉旧值：String 走引用计数，owned 结构体走析构函数。
        // 已经搬走的字段要跳过 —— `match (kind) { ... }` 之后 `kind` 的载荷归过绑定，
        // 再析构一遍就是 double free。
        emit_drop_slot_ex(context, symbol->value, assigned_type,
                          symbol->moved_owned, symbol->moved_fields);
    }
    // 右侧若是另一个 owned 变量，它的值被搬进了这里。
    note_expression_moved(context, assignment->expression, assigned_type);
    symbol->owns_value = 1;
    // 重新赋值之后这个变量又有了自己的值，之前「已搬走」的状态作废 ——
    // 包括按字段记录的搬走标记（`kind = make()` 之后旧载荷的字段已经换过一遍了）。
    symbol->moved_away = 0;
    symbol->moved_owned = 0;
    free(symbol->moved_fields);
    symbol->moved_fields = NULL;
    LLVMBuildStore(context->builder, value, symbol->value);
}

// 字段赋值把旧值弄丢了：栈上结构体的字段一定初始化过，写之前先把它析构。
//
// 只处理「根是栈上的结构体变量、整条路径都是字段访问」这一种。指针 / 引用 / 下标
// 上的字段可能落在一块还没初始化过的内存里（`let p: *T = memory.malloc<T>(...)`
// 之后的 `p.name = ...`），从那里读出来的是垃圾指针，析构它就是随机 free ——
// 那条路继续不释放（方向是泄漏），要做到精确得给每个字段配 drop flag。
static void drop_replaced_field(CodeGenContext *context,
                                FieldAssignmentNode *assignment,
                                LLVMValueRef address,
                                const VarTypeNode *field_type) {
    if (!type_is_droppable(context, field_type)) return;
    if (current_block_terminated(context)) return;

    FieldAccessNode *outermost = assignment->target;
    ASTNode *node = (ASTNode *)outermost;
    FieldAccessNode *shallowest = NULL;
    while (node && node->type == NODE_FIELD_ACCESS) {
        shallowest = (FieldAccessNode *)node;
        node = ((FieldAccessNode *)node)->object;
    }
    if (!shallowest || !node || node->type != NODE_IDENTIFIER) return;

    Symbol *symbol = find_symbol(context, ((IdentifierNode *)node)->name);
    if (!symbol || !symbol->declared_type) return;
    const VarTypeNode *root_type = symbol->declared_type;
    if (root_type->is_pointer || root_type->is_reference) return;
    if (!root_type->struct_name) return;
    if (symbol->moved_away) return;

    StructNode *structure = tap_find_struct(context->program, root_type->struct_name);
    if (!structure) return;
    unsigned index = 0;
    int found = 0;
    for (ASTNode *field = structure->fields; field; field = field->next, index++) {
        if (strcmp(((StructFieldNode *)field)->name, shallowest->field) == 0) {
            found = 1;
            break;
        }
    }
    if (!found) return;
    // 顶层字段已经被搬走（match 的载荷绑定）时不再归这个变量所有。
    if (symbol->moved_fields && symbol->moved_fields[index]) return;
    emit_drop_slot(context, address, field_type);
}

// 字段赋值：`p.x = v`、`p.inner.value = v`、`make().x = v`。
//
// 和 IndexAssignmentNode 同构，所以这里只有三步：求地址、算值、store。以前这条语句是
// 一个带点的名字，得靠 `generate_field_address` 再拆一遍点号 —— 那条路径不认「接收者
// 是任意表达式」，也不认多级字段，于是 `&mut a.b.c` 长期报 `pointer expression
// type mismatch`。改写节点之后，读和写共用同一套 `expression_address`。
static void generate_field_assignment(CodeGenContext *context,
                                      FieldAssignmentNode *assignment) {
    if (expression_is_void_call(context, assignment->expression)) {
        report_error((const ASTNode *)assignment->expression,
                     "function '%s' returns no value and cannot be used in an expression", // 中文：无返回值函数不能当表达式用
                     ((FunctionCallNode *)assignment->expression)->name);
    }

    // 常量的字段不能写。根节点必须是普通标识符 —— names.c 只在「根是局部变量」时改写，
    // 所以这里不会碰到模块成员。
    FieldAccessNode *outermost = assignment->target;
    ASTNode *root = outermost->object;
    while (root && root->type == NODE_FIELD_ACCESS) {
        root = ((FieldAccessNode *)root)->object;
    }
    if (root && root->type == NODE_FUNCTION_CALL) {
        // `make().x = 1`：接收者是右值，地址落在 expression_address 开的临时槽里，
        // store 完就丢了 —— 不报的话是个静默无效语句，比报错难查得多。
        // 指针返回值不受影响：`make_ptr()[0].x = 1` 的根是下标表达式，写的是指向的对象。
        report_error((const ASTNode *)assignment,
                     "cannot assign to a field of a temporary value"); // 中文：不能给临时值的字段赋值
        return;
    }

    if (root && root->type == NODE_IDENTIFIER) {
        const char *root_name = ((IdentifierNode *)root)->name;
        Symbol *root_symbol = find_symbol(context, root_name);
        VarDeclNode *constant = root_symbol ? NULL : find_global_constant(context, root_name);
        if ((root_symbol && root_symbol->is_const) ||
            (constant && constant->is_const)) {
            report_error((const ASTNode *)assignment,
                         "cannot assign to field of constant '%s'", root_name); // 中文：不能修改常量结构体字段
            return;
        }
    }

    VarTypeNode *field_type =
        expression_full_type(context, (ASTNode *)assignment->target);
    if (!field_type) {
        // 字段不存在 / 接收者不是结构体：交给统一的诊断，别再给一句泛化消息。
        report_field_access_error(context, (const ASTNode *)assignment->target);
    }

    LLVMValueRef address =
        expression_address(context, (ASTNode *)assignment->target);
    if (!address) {
        report_error((const ASTNode *)assignment,
                     "field assignment target is not addressable"); // 中文：字段赋值的目标不可寻址
        free_ast((ASTNode *)field_type);
        return;
    }

    if (!expression_assignable_to(context, assignment->expression, field_type)) {
        report_error((const ASTNode *)assignment->expression,
                     "assignment type mismatch for '%s'", outermost->field); // 中文：赋值类型不匹配
        free_ast((ASTNode *)field_type);
        return;
    }

    LLVMValueRef value = generate_expression_for_type(
        context, assignment->expression, field_type);
    // 右侧是另一个 owned 变量时，它的值被搬进了这个字段；源变量不能再析构一次。
    note_expression_moved(context, assignment->expression, field_type);
    if (type_contains_string(context, field_type)) {
        // 先给新值拿一份引用，再放旧值 —— `p.name = p.name` 这种自赋值不能先
        // release，否则会把唯一一份引用放掉。
        if (!take_pending_owned(context, value)) {
            emit_retain_value(context, value, field_type);
        }
    }
    drop_replaced_field(context, assignment, address, field_type);
    free_ast((ASTNode *)field_type);
    LLVMValueRef store = LLVMBuildStore(context->builder, value, address);
    if (field_access_is_packed(context, (ASTNode *)assignment->target)) {
        LLVMSetAlignment(store, 1);
    }
}

// 生成数组元素赋值语句。
static void generate_index_assignment(
    CodeGenContext *context, IndexAssignmentNode *assignment) {
    const char *base_name = index_base_name((ASTNode *)assignment->target);
    Symbol *symbol = base_name ? find_symbol(context, base_name) : NULL;
    VarDeclNode *global_variable =
        (symbol || !base_name) ? NULL : find_global_constant(context, base_name);
    if ((symbol && symbol->is_const) ||
        (global_variable && global_variable->is_const)) {
        report_error((const ASTNode *)assignment, "cannot assign to constant '%s'", base_name); // 中文：不能给常量赋值
    }

    const VarTypeNode *element_type = NULL;
    LLVMValueRef address = generate_index_address(
        context, assignment->target, &element_type);
    int unaligned = expression_address_may_be_unaligned(
        context, assignment->target->array);
    // 目标槽是不是「一定已经初始化过」：只有本地数组的元素算（数组字面量逐元素
    // 写入过）。指针上的下标 —— Vec 的 `data[len]`、`memory.malloc` 出来的缓冲区 ——
    // 可能是刚扩容的未初始化位置，覆写前析构它就是从垃圾指针上 free。
    int replaced_slot_initialized = symbol && symbol->array_type != NULL;
    if (element_type->is_array) {
        report_error((const ASTNode *)assignment, "assigning an entire subarray is not supported yet"); // 中文：暂不支持整个子数组赋值
    }
    if (element_type->is_pointer) {
        if (!expression_assignable_to(context, assignment->expression, element_type)) {
            report_error((const ASTNode *)assignment, "pointer element assignment type mismatch"); // 中文：指针元素赋值类型不匹配
        }
        LLVMValueRef value = generate_expression_for_type(
            context, assignment->expression, element_type);
        if (replaced_slot_initialized) {
            emit_drop_slot(context, address, element_type);
        }
        LLVMValueRef store = LLVMBuildStore(context->builder, value, address);
        if (unaligned) LLVMSetAlignment(store, 1);
        return;
    }
    // 具名类型（结构体 / 枚举）必须按完整类型生成 —— 落到下面的标量路径会把结构体
    // 字面量当成标量，报出「struct literals must be used with a struct target type」。
    // `*r = Point { ... }` 走的就是这条路（`*r = v` 在 parser 里脱糖成 `r[0] = v`）。
    if (element_type->struct_name || element_type->enum_name) {
        if (!expression_assignable_to(context, assignment->expression, element_type)) {
            report_error((const ASTNode *)assignment, "array element assignment type mismatch"); // 中文：数组元素赋值类型不匹配
        }
        LLVMValueRef value = generate_expression_for_type(
            context, assignment->expression, element_type);
        // 元素按值写进槽位就等于把源变量的值搬了过来（`vec.data[len] = value`）。
        note_expression_moved(context, assignment->expression, element_type);
        if (type_contains_string(context, element_type)) {
            // 先给新值拿一份引用，再放旧值。
            if (!take_pending_owned(context, value)) {
                emit_retain_value(context, value, element_type);
            }
        }
        if (replaced_slot_initialized) {
            emit_drop_slot(context, address, element_type);
        }
        LLVMValueRef store = LLVMBuildStore(context->builder, value, address);
        if (unaligned) LLVMSetAlignment(store, 1);
        return;
    }
    enum LiteralType actual_type = expression_type(context, assignment->expression);
    if (element_type->enum_name
            ? !expression_assignable_to(context, assignment->expression, element_type)
            : !array_element_type_compatible(element_type->type, actual_type)) {
        report_error((const ASTNode *)assignment, "array element assignment type mismatch"); // 中文：数组元素赋值类型不匹配
    }
    LLVMValueRef value = generate_expression_as(
        context, assignment->expression, element_type->type);
    if (type_contains_string(context, element_type)) {
        if (!take_pending_owned(context, value)) {
            emit_retain_value(context, value, element_type);
        }
    }
    if (replaced_slot_initialized) {
        emit_drop_slot(context, address, element_type);
    }
    LLVMValueRef store = LLVMBuildStore(context->builder, value, address);
    if (unaligned) LLVMSetAlignment(store, 1);
}

// 生成 assert 语句的运行时检查和失败输出。
static void generate_assert(CodeGenContext *context, FunctionCallNode *call) {
    unsigned count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) count++;

    if (count < 1 || count > 2) {
        report_error_at(call->filename, call->line, call->column,
                        "assert expects one or two arguments"); // 中文：assert 需要一到两个参数
    }

    const char *message = "condition is false";
    if (count == 2) {
        ASTNode *message_node = call->arguments->next;
        if (message_node->type != NODE_LITERAL ||
            ((LiteralNode *)message_node)->literal_type != LITERAL_STRING) {
            report_error_at(call->filename, call->line, call->column,
                            "assert message must be a string literal"); // 中文：assert 消息必须是字符串字面量
        }
        message = ((LiteralNode *)message_node)->value.string_value;
    }

    LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef pass_block =
        LLVMAppendBasicBlockInContext(context->context, function, "assert_pass");
    LLVMBasicBlockRef fail_block =
        LLVMAppendBasicBlockInContext(context->context, function, "assert_fail");

    LLVMBuildCondBr(context->builder, condition_value(context, call->arguments),
                    pass_block, fail_block);

    LLVMPositionBuilderAtEnd(context->builder, fail_block);
    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);
    LLVMValueRef printf_arguments[5] = {
        LLVMBuildGlobalStringPtr(context->builder,
            "Assertion failed at %s:%d:%d: %s\n", "assert_format"), // 中文：断言失败：文件、行、列、消息
        LLVMBuildGlobalStringPtr(context->builder,
            call->filename ? call->filename : "<unknown>", "assert_filename"),
        LLVMConstInt(int32_type, (unsigned)call->line, 0),
        LLVMConstInt(int32_type, (unsigned)call->column, 0),
        LLVMBuildGlobalStringPtr(context->builder, message, "assert_message")
    };
    LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                   printf_arguments, 5, "assert_printf");

    LLVMValueRef exit_argument = LLVMConstInt(int32_type, 1, 0);
    LLVMBuildCall2(context->builder, context->exit_type, context->exit_func,
                   &exit_argument, 1, "");
    LLVMBuildUnreachable(context->builder);

    LLVMPositionBuilderAtEnd(context->builder, pass_block);
}

// 生成 if/elseif/else 条件控制流。
static void generate_if_statement(CodeGenContext *context, IfStatementNode *if_node) {
    LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef then_block = LLVMAppendBasicBlockInContext(context->context, function, "if_then");
    LLVMBasicBlockRef else_block = LLVMAppendBasicBlockInContext(context->context, function, "if_else");
    LLVMBasicBlockRef merge_block = LLVMAppendBasicBlockInContext(context->context, function, "if_end");

    LLVMBuildCondBr(context->builder, condition_value(context, if_node->condition),
                    then_block, else_block);

    // then 分支有自己的块作用域：块内 `let` 声明的变量出了这个分支就不可见。
    LLVMPositionBuilderAtEnd(context->builder, then_block);
    Symbol *mark = symbol_scope_mark(context);
    generate_statement_list(context, if_node->consequence);
    pop_symbols_to(context, mark);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(context->builder))) {
        LLVMBuildBr(context->builder, merge_block);
    }

    LLVMPositionBuilderAtEnd(context->builder, else_block);
    if (if_node->alternative) {
        // alternative 一律是语句链表：`else if` 是长度 1 的链表，else 块是普通链表。
        // 不能按 `alternative->type == NODE_IF_STATEMENT` 特判 —— else 块的表头恰好是
        // if 语句时同样命中，那样会把块内其余语句整段丢掉。
        mark = symbol_scope_mark(context);
        generate_statement_list(context, if_node->alternative);
        pop_symbols_to(context, mark);
    }
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(context->builder))) {
        LLVMBuildBr(context->builder, merge_block);
    }

    LLVMPositionBuilderAtEnd(context->builder, merge_block);
}

// 生成 for/while 循环控制流，包括 break/continue 目标块。
static void generate_for_statement(CodeGenContext *context, ForStatementNode *for_node) {
    // 整个循环是一个块作用域：initializer 里声明的计数变量在条件、循环体和 update
    // 里可见，出了循环就不可见。
    Symbol *mark = symbol_scope_mark(context);

    if (for_node->initializer) {
        generate_statement_list(context, for_node->initializer);
    }

    LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef condition_block =
        LLVMAppendBasicBlockInContext(context->context, function, "for_condition");
    LLVMBasicBlockRef body_block =
        LLVMAppendBasicBlockInContext(context->context, function, "for_body");
    LLVMBasicBlockRef update_block =
        LLVMAppendBasicBlockInContext(context->context, function, "for_update");
    LLVMBasicBlockRef end_block =
        LLVMAppendBasicBlockInContext(context->context, function, "for_end");

    LLVMBuildBr(context->builder, condition_block);

    LLVMPositionBuilderAtEnd(context->builder, condition_block);
    LLVMValueRef condition = for_node->condition
        ? condition_value(context, for_node->condition)
        : LLVMConstInt(LLVMInt1TypeInContext(context->context), 1, 0);
    LLVMBuildCondBr(context->builder, condition, body_block, end_block);

    LLVMPositionBuilderAtEnd(context->builder, body_block);
    // 循环体自己的块作用域：块内声明的变量要在**本轮迭代末尾**释放。
    // 放到 for_end 会变成「循环一次都没进时，释放一个从未初始化的槽」——
    // `let s: String = ...` 在零次迭代的循环里就是这样读到垃圾指针的。
    Symbol *body_mark = symbol_scope_mark(context);
    LoopContext loop_context = {
        .continue_block = update_block,
        .break_block = end_block,
        .symbol_mark = body_mark,
        .parent = context->current_loop
    };
    context->current_loop = &loop_context;
    generate_statement_list(context, for_node->body);
    context->current_loop = loop_context.parent;
    pop_symbols_to(context, body_mark);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(context->builder))) {
        LLVMBuildBr(context->builder, update_block);
    }

    LLVMPositionBuilderAtEnd(context->builder, update_block);
    if (for_node->update) {
        generate_statement_list(context, for_node->update);
    }
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(context->builder))) {
        LLVMBuildBr(context->builder, condition_block);
    }

    LLVMPositionBuilderAtEnd(context->builder, end_block);
    pop_symbols_to(context, mark);
}

// 生成 match 语句：按判别标签分派到各分支，并把该分支的载荷绑定到局部变量。
static void generate_match_statement(
    CodeGenContext *context, MatchStatementNode *match_node) {
    validate_match_statement(context, match_node);

    const VarTypeNode *matched = NULL;
    EnumNode *enum_node = matched_payload_enum(context, match_node, &matched);
    StructNode *struct_node = tap_find_struct(context->program, matched->struct_name);
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, matched->struct_name);
    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);

    // 被匹配值是变量时直接复用它的存储槽，否则求值后放进临时槽。
    LLVMValueRef storage = NULL;
    int owns_matched = 0;
    // 载荷被搬进分支绑定之后，被匹配变量自己就不再拥有那些资源了（Rust 里这叫
    // 部分移动）。类型里带 owned 字段时必须记住这一点，否则它会和绑定/结果各析构
    // 一次，运行时就变成 double free。
    Symbol *matched_source = NULL;
    if (match_node->expression->type == NODE_IDENTIFIER) {
        Symbol *symbol = find_symbol(
            context, ((IdentifierNode *)match_node->expression)->name);
        if (symbol && symbol->declared_type && symbol->declared_type->struct_name &&
            strcmp(symbol->declared_type->struct_name, matched->struct_name) == 0) {
            storage = symbol->value;
            matched_source = symbol;
        }
    }
    if (!storage) {
        LLVMValueRef value =
            generate_expression_for_type(context, match_node->expression, matched);
        // 临时值（`match (f())`）的所有权归 match 自己。留在语句末的统一 flush 里是错的：
        // flush 只会落在「当前这个基本块」，也就是第一条分支，其它分支就永远不释放了。
        owns_matched = take_pending_owned(context, value);
        storage = create_entry_alloca(context, struct_type, "match_value");
        LLVMBuildStore(context->builder, value, storage);
    }

    // 哪些载荷字段会被搬进分支绑定：必须在生成分支**之前**算好。
    // 分支体里可能写 `return inner;`（`unwrap` 就是这样），那条路径会走
    // emit_function_exit_cleanup 释放当前所有局部 —— 标记晚一步，被匹配值就会先把
    // 载荷的句柄关掉，调用方拿到一个已经关了的 Socket / File。
    //
    // 标记落在字段上而不是整个值上：`Holder { name: String, items: Vec }` 作载荷时
    // 两个字段都归绑定，被匹配值一个都不该再碰；少绑一个字段时剩下的仍要正常析构。
    unsigned char *moved_fields = NULL;
    if (tap_type_needs_drop(context->program, matched)) {
        moved_fields = compute_moved_payload_fields(
            match_node, struct_node, enum_node);
        if (matched_source && moved_fields) {
            free(matched_source->moved_fields);
            matched_source->moved_fields = moved_fields;
            // 数组交给符号保管（符号离开作用域时释放），本地不再持有。
            moved_fields = NULL;
        }
    }

    LLVMValueRef tag_pointer = LLVMBuildStructGEP2(
        context->builder, struct_type, storage, 0, "match_tag_pointer");
    LLVMValueRef tag =
        LLVMBuildLoad2(context->builder, int32_type, tag_pointer, "match_tag");

    LLVMValueRef function =
        LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef end_block =
        LLVMAppendBasicBlockInContext(context->context, function, "match_end");

    unsigned arm_count = 0;
    for (ASTNode *node = match_node->arms; node; node = node->next) arm_count++;
    LLVMBasicBlockRef *arm_blocks = arm_count
        ? malloc(sizeof(LLVMBasicBlockRef) * arm_count) : NULL;
    if (arm_count && !arm_blocks) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    unsigned index = 0;
    for (ASTNode *node = match_node->arms; node; node = node->next, index++) {
        arm_blocks[index] =
            LLVMAppendBasicBlockInContext(context->context, function, "match_arm");
    }

    // 通配分支承担 default；没有通配时由穷尽性检查保证 default 不可达。
    LLVMBasicBlockRef default_block = end_block;
    index = 0;
    for (ASTNode *node = match_node->arms; node; node = node->next, index++) {
        if (!((MatchArmNode *)node)->variant_name) default_block = arm_blocks[index];
    }

    LLVMValueRef dispatch =
        LLVMBuildSwitch(context->builder, tag, default_block, arm_count);
    index = 0;
    for (ASTNode *node = match_node->arms; node; node = node->next, index++) {
        MatchArmNode *arm = (MatchArmNode *)node;
        if (!arm->variant_name) continue;
        EnumVariantNode *variant = find_enum_variant(enum_node, arm->variant_name);
        LLVMAddCase(dispatch, LLVMConstInt(int32_type, variant->tag, 0),
                    arm_blocks[index]);
    }

    index = 0;
    for (ASTNode *node = match_node->arms; node; node = node->next, index++) {
        MatchArmNode *arm = (MatchArmNode *)node;
        LLVMPositionBuilderAtEnd(context->builder, arm_blocks[index]);
        // 每个分支单独一层作用域：载荷绑定只在这个分支内可见。
        Symbol *arm_mark = symbol_scope_mark(context);

        if (arm->variant_name) {
            EnumVariantNode *variant = find_enum_variant(enum_node, arm->variant_name);
            unsigned offset = 0;
            for (ASTNode *binding = arm->bindings;
                 binding; binding = binding->next, offset++) {
                unsigned field_index = variant->field_index + offset;
                StructFieldNode *field = struct_field_at(struct_node, field_index);
                LLVMTypeRef field_type = get_llvm_var_type(context, field->field_type);
                LLVMValueRef pointer = LLVMBuildStructGEP2(context->builder,
                    struct_type, storage, field->llvm_index, "payload_pointer");
                const char *name = ((IdentifierNode *)binding)->name;
                LLVMValueRef slot = create_entry_alloca(context, field_type, name);
                LLVMBuildStore(context->builder,
                    LLVMBuildLoad2(context->builder, field_type, pointer, "payload"),
                    slot);
                insert_typed_symbol(context, name, slot, field->field_type, 0);
                // 句柄类载荷的所有权跟着绑定走：分支结束时由绑定释放。以前绑定是
                // 「只看不拥有」，`match (f()) { Ok(v) => v.len() }` 这种用法每轮都
                // 漏掉 v 手里的缓冲区。
                if (binding_takes_ownership(context, field->field_type)) {
                    context->symbols->owns_value = 1;
                }
            }
        }

        generate_statement_list(context, arm->body);
        pop_symbols_to(context, arm_mark);
        if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(context->builder))) {
            LLVMBuildBr(context->builder, end_block);
        }
    }

    free(arm_blocks);
    LLVMPositionBuilderAtEnd(context->builder, end_block);
    // 所有分支合流之后再释放被匹配值：分支里的载荷绑定指向它的字段，提前释放就悬空了。
    if (owns_matched) {
        emit_drop_slot_ex(context, storage, matched, 0, moved_fields);
    }
    free(moved_fields);
}

// 逐条生成语句列表，遇到已终结的基本块时停止。
// ============================ 内联汇编操作数 ============================
//
// asm!("模板", in(reg) x, out(reg) y, inout(reg) z, const 5, clobber("memory"));
//
// 模板里 `{}` 按操作数书写顺序依次取 0,1,2...，`{N}` 取第 N 个，`{N:修饰符}`
// 透传 LLVM 操作数修饰符（如 AArch64 的 `w` / `x`）；字面 `$` 自动转义为
// `$$`（保持旧的无操作数 asm 写法不变）。LLVM 要求输出约束排在输入前面，且 inout
// 需要 `=r` 输出加 `"0"` 绑定输入；这里把 tap 的操作数顺序映射成 LLVM 的顺序。

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} AsmBuffer;

static void asm_buffer_append(AsmBuffer *buffer, const char *text,
                              size_t length) {
    if (buffer->length + length + 1 > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 64;
        while (capacity < buffer->length + length + 1) capacity *= 2;
        char *grown = realloc(buffer->data, capacity);
        if (!grown) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        buffer->data = grown;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
}

static void asm_buffer_append_cstr(AsmBuffer *buffer, const char *text) {
    asm_buffer_append(buffer, text, strlen(text));
}

static void asm_buffer_append_char(AsmBuffer *buffer, char c) {
    asm_buffer_append(buffer, &c, 1);
}

static void asm_buffer_append_uint(AsmBuffer *buffer, unsigned value) {
    char digits[16];
    snprintf(digits, sizeof(digits), "%u", value);
    asm_buffer_append_cstr(buffer, digits);
}

typedef struct {
    AsmOperandNode *operand;
    int template_index; // 模板占位符编号（按书写顺序）
    int llvm_number;    // LLVM 模板里的 $N
    int output_slot;    // out/inout 的输出序号；其余 -1
    int input_slot;     // in/const 的普通输入序号；其余 -1
} AsmOperandInfo;

static int asm_target_is_x86(CodeGenContext *context) {
    const char *triple = context->target_triple;
    if (!triple) return 0;
    return strncmp(triple, "x86_64", 6) == 0 ||
           strncmp(triple, "i386", 4) == 0 ||
           strncmp(triple, "i486", 4) == 0 ||
           strncmp(triple, "i586", 4) == 0 ||
           strncmp(triple, "i686", 4) == 0;
}

// 把 GCC 风格的 x86 约束字母翻成 LLVM 的约束写法：LLVM 里固定寄存器要写成
// `{ax}` / `{bx}` 等，而不是 GCC 的单字母 `a` / `b`；`g` 展开成 `imr`。
// 多字母约束（如 `Nd`）逐字符转换，`Nd` -> `N{dx}`。
static char *normalize_asm_constraint(CodeGenContext *context,
                                      const char *constraint, int is_output) {
    (void)is_output;
    if (!constraint) return strdup("");
    if (!asm_target_is_x86(context)) return strdup(constraint);
    AsmBuffer buffer = {0};
    for (size_t i = 0; constraint[i]; i++) {
        switch (constraint[i]) {
            case 'a': asm_buffer_append_cstr(&buffer, "{ax}"); break;
            case 'b': asm_buffer_append_cstr(&buffer, "{bx}"); break;
            case 'c': asm_buffer_append_cstr(&buffer, "{cx}"); break;
            case 'd': asm_buffer_append_cstr(&buffer, "{dx}"); break;
            case 'S': asm_buffer_append_cstr(&buffer, "{si}"); break;
            case 'D': asm_buffer_append_cstr(&buffer, "{di}"); break;
            case 'g': asm_buffer_append_cstr(&buffer, "imr"); break;
            default: asm_buffer_append_char(&buffer, constraint[i]); break;
        }
    }
    return buffer.data ? buffer.data : strdup("");
}

// 把 tap 模板翻译成 LLVM 模板：`$` -> `$$`，`{N}` / `{}` -> `$llvm_number`。
// `{N:修饰符}` 会翻成 LLVM 的 `${N:修饰符}`（例如 AArch64 的 `w` / `x`）。
static char *translate_asm_template(CodeGenContext *context, AsmNode *asm_node,
                                    const AsmOperandInfo *infos,
                                    int operand_count) {
    AsmBuffer buffer = {0};
    const char *source = asm_node->template ? asm_node->template : "";
    int implicit_next = 0;
    size_t i = 0;
    while (source[i]) {
        char c = source[i];
        // 模板里用 `;` 分隔多条指令。x86 汇编本身把 `;` 当语句分隔符，可直接保留；
        // AArch64 汇编里 `;` 是注释起始，原样传下去会把后面的指令整段吞掉，所以
        // 换成换行符（LLVM 内联汇编用换行分隔指令）。
        if (c == ';' && !asm_target_is_x86(context)) {
            asm_buffer_append_char(&buffer, '\n');
            i++;
            continue;
        }
        if (c == '$') {
            asm_buffer_append_cstr(&buffer, "$$");
            i++;
            continue;
        }
        if (c == '{' && operand_count > 0) {
            if (source[i + 1] == '{') {
                asm_buffer_append_char(&buffer, '{');
                i += 2;
                continue;
            }
            const char *close = strchr(source + i + 1, '}');
            if (!close) {
                report_error((const ASTNode *)asm_node,
                             "unterminated '{' in asm template");
            }
            size_t content_length = (size_t)(close - (source + i + 1));
            int index = 0;
            size_t cursor = 0;
            if (content_length == 0) {
                index = implicit_next++;
            } else {
                while (cursor < content_length &&
                       source[i + 1 + cursor] >= '0' &&
                       source[i + 1 + cursor] <= '9') {
                    index = index * 10 + (source[i + 1 + cursor] - '0');
                    cursor++;
                }
                if (cursor == 0 ||
                    (cursor < content_length &&
                     source[i + 1 + cursor] != ':')) {
                    report_error((const ASTNode *)asm_node,
                                 "invalid asm template placeholder"); // 中文：非法的汇编模板占位符
                }
            }
            const char *modifier = NULL;
            size_t modifier_length = 0;
            if (cursor < content_length) {
                modifier = source + i + 1 + cursor + 1;
                modifier_length = content_length - cursor - 1;
                if (modifier_length == 0) {
                    report_error((const ASTNode *)asm_node,
                                 "invalid asm template placeholder");
                }
                for (size_t k = 0; k < modifier_length; k++) {
                    char ch = modifier[k];
                    if (!((ch >= 'a' && ch <= 'z') ||
                          (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9'))) {
                        report_error((const ASTNode *)asm_node,
                                     "invalid asm template placeholder");
                    }
                }
            }
            if (index < 0 || index >= operand_count) {
                report_error((const ASTNode *)asm_node,
                             "asm template references operand {%d}, but only %d operand(s) were given",
                             index, operand_count);
            }
            int llvm_number = -1;
            for (int k = 0; k < operand_count; k++) {
                if (infos[k].template_index == index) {
                    llvm_number = infos[k].llvm_number;
                    break;
                }
            }
            if (modifier) {
                asm_buffer_append_char(&buffer, '$');
                asm_buffer_append_char(&buffer, '{');
                asm_buffer_append_uint(&buffer, (unsigned)llvm_number);
                asm_buffer_append_char(&buffer, ':');
                for (size_t k = 0; k < modifier_length; k++) {
                    asm_buffer_append_char(&buffer, modifier[k]);
                }
                asm_buffer_append_char(&buffer, '}');
            } else {
                asm_buffer_append_char(&buffer, '$');
                asm_buffer_append_uint(&buffer, (unsigned)llvm_number);
            }
            i = (size_t)(close - source) + 1;
            continue;
        }
        if (c == '}' && source[i + 1] == '}') {
            asm_buffer_append_char(&buffer, '}');
            i += 2;
            continue;
        }
        asm_buffer_append_char(&buffer, c);
        i++;
    }
    return buffer.data ? buffer.data : strdup("");
}

static void generate_inline_asm(CodeGenContext *context, AsmNode *asm_node) {
    int operand_count = 0;
    int clobber_count = 0;
    for (AsmOperandNode *operand = asm_node->operands; operand;
         operand = operand->next) {
        if (operand->kind == ASM_OPERAND_CLOBBER) clobber_count++;
        else operand_count++;
    }

    AsmOperandInfo *infos = operand_count
        ? calloc((size_t)operand_count, sizeof(AsmOperandInfo)) : NULL;
    if (operand_count && !infos) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    int out_count = 0;
    int normal_in_count = 0;
    int tied_in_count = 0;
    int template_index = 0;
    for (AsmOperandNode *operand = asm_node->operands; operand;
         operand = operand->next) {
        if (operand->kind == ASM_OPERAND_CLOBBER) continue;
        AsmOperandInfo *info = &infos[template_index];
        info->operand = operand;
        info->template_index = template_index;
        info->output_slot = -1;
        info->input_slot = -1;
        if (operand->kind == ASM_OPERAND_OUT ||
            operand->kind == ASM_OPERAND_INOUT) {
            info->output_slot = out_count++;
        }
        if (operand->kind == ASM_OPERAND_IN ||
            operand->kind == ASM_OPERAND_CONST) {
            info->input_slot = normal_in_count++;
        }
        if (operand->kind == ASM_OPERAND_INOUT) tied_in_count++;
        template_index++;
    }
    for (int k = 0; k < operand_count; k++) {
        if (infos[k].output_slot >= 0) {
            infos[k].llvm_number = infos[k].output_slot;
        } else {
            infos[k].llvm_number = out_count + infos[k].input_slot;
        }
    }

    char *template_text = translate_asm_template(context, asm_node, infos,
                                                 operand_count);

    // 约束串：输出 -> 普通输入 -> inout 的绑定输入 -> clobber。
    AsmBuffer constraints = {0};
    int constraint_items = 0;
    for (int k = 0; k < operand_count; k++) {
        if (infos[k].output_slot < 0) continue;
        const char *base = infos[k].operand->constraint;
        if (base[0] == '=' || base[0] == '+') base++;
        char *normalized = normalize_asm_constraint(context, base, 1);
        if (strchr(normalized, 'm')) {
            report_error((const ASTNode *)asm_node,
                         "asm output constraint must be a register"); // 中文：输出约束必须是寄存器
        }
        if (constraint_items++) asm_buffer_append_char(&constraints, ',');
        asm_buffer_append_char(&constraints, '=');
        asm_buffer_append_cstr(&constraints, normalized);
        free(normalized);
    }
    for (int k = 0; k < operand_count; k++) {
        if (infos[k].input_slot < 0) continue;
        char *normalized = normalize_asm_constraint(
            context, infos[k].operand->constraint, 0);
        if (constraint_items++) asm_buffer_append_char(&constraints, ',');
        asm_buffer_append_cstr(&constraints, normalized);
        free(normalized);
    }
    for (int k = 0; k < operand_count; k++) {
        if (infos[k].operand->kind != ASM_OPERAND_INOUT) continue;
        if (constraint_items++) asm_buffer_append_char(&constraints, ',');
        asm_buffer_append_uint(&constraints, (unsigned)infos[k].output_slot);
    }
    int has_x86_default_clobbers = 0;
    int needs_x86_flags = asm_target_is_x86(context) &&
        (operand_count > 0 || clobber_count > 0);
    for (AsmOperandNode *operand = asm_node->operands; operand;
         operand = operand->next) {
        if (operand->kind != ASM_OPERAND_CLOBBER) continue;
        const char *name = operand->constraint;
        if (needs_x86_flags && strcmp(name, "cc") == 0) {
            has_x86_default_clobbers = 1;
            continue;
        }
        if (constraint_items++) asm_buffer_append_char(&constraints, ',');
        asm_buffer_append_cstr(&constraints, "~{");
        asm_buffer_append_cstr(&constraints, name);
        asm_buffer_append_char(&constraints, '}');
    }
    if (needs_x86_flags && !has_x86_default_clobbers) {
        // x86 内联汇编默认会改写标志寄存器，和 clang 一样显式声明。
        if (constraint_items++) asm_buffer_append_char(&constraints, ',');
        asm_buffer_append_cstr(&constraints, "~{dirflag},~{fpsr},~{flags}");
    }

    LLVMTypeRef *output_types = out_count
        ? calloc((size_t)out_count, sizeof(LLVMTypeRef)) : NULL;
    LLVMValueRef *output_addresses = out_count
        ? calloc((size_t)out_count, sizeof(LLVMValueRef)) : NULL;
    unsigned char *output_unaligned = out_count
        ? calloc((size_t)out_count, 1) : NULL;
    LLVMValueRef *normal_values = normal_in_count
        ? calloc((size_t)normal_in_count, sizeof(LLVMValueRef)) : NULL;
    LLVMValueRef *tied_values = tied_in_count
        ? calloc((size_t)tied_in_count, sizeof(LLVMValueRef)) : NULL;
    if ((out_count && (!output_types || !output_addresses || !output_unaligned)) ||
        (normal_in_count && !normal_values) || (tied_in_count && !tied_values)) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    int tied_cursor = 0;
    for (int k = 0; k < operand_count; k++) {
        AsmOperandNode *operand = infos[k].operand;
        ASTNode *expression = operand->expression;
        if (operand->kind == ASM_OPERAND_IN ||
            operand->kind == ASM_OPERAND_CONST) {
            LLVMValueRef value = generate_expression(context, expression);
            LLVMTypeRef value_type = LLVMTypeOf(value);
            if (operand->kind == ASM_OPERAND_CONST) {
                if (LLVMGetTypeKind(value_type) != LLVMIntegerTypeKind) {
                    report_error((const ASTNode *)asm_node,
                                 "asm const operand must be an integer constant");
                }
                if (!LLVMIsConstant(value)) {
                    report_error((const ASTNode *)asm_node,
                                 "asm const operand must be a compile-time constant");
                }
            }
            normal_values[infos[k].input_slot] = value;
            continue;
        }
        if (operand->kind != ASM_OPERAND_OUT &&
            operand->kind != ASM_OPERAND_INOUT) {
            continue;
        }
        if (!expression ||
            (expression->type != NODE_IDENTIFIER &&
             expression->type != NODE_FIELD_ACCESS &&
             expression->type != NODE_INDEX_EXPRESSION)) {
            report_error((const ASTNode *)asm_node,
                         "asm output operand must be an lvalue"); // 中文：汇编输出操作数必须是左值
        }
        if (expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            Symbol *symbol = find_symbol(context, name);
            if (symbol && symbol->is_const) {
                report_error((const ASTNode *)expression,
                             "cannot assign to constant '%s'", name);
            }
            if (!symbol) {
                VarDeclNode *global = find_global_constant(context, name);
                if (global && global->is_const) {
                    report_error((const ASTNode *)expression,
                                 "cannot assign to constant '%s'", name);
                }
            }
        }
        VarTypeNode *target_type = expression_full_type(context, expression);
        if (!target_type) {
            report_error((const ASTNode *)asm_node,
                         "asm output operand must be an addressable variable");
        }
        LLVMTypeRef llvm_type = get_llvm_var_type(context, target_type);
        free_ast((ASTNode *)target_type);
        LLVMValueRef address = expression_address(context, expression);
        if (!address) {
            report_error((const ASTNode *)asm_node,
                         "asm output operand must be an addressable variable");
        }
        int unaligned = expression_address_may_be_unaligned(context, expression);
        int slot = infos[k].output_slot;
        output_types[slot] = llvm_type;
        output_addresses[slot] = address;
        output_unaligned[slot] = (unsigned char)unaligned;
        if (operand->kind == ASM_OPERAND_INOUT) {
            LLVMValueRef initial = LLVMBuildLoad2(
                context->builder, llvm_type, address, "asm_inout_value");
            if (unaligned) LLVMSetAlignment(initial, 1);
            tied_values[tied_cursor++] = initial;
        }
    }

    LLVMTypeRef return_type = LLVMVoidTypeInContext(context->context);
    if (out_count == 1) {
        return_type = output_types[0];
    } else if (out_count > 1) {
        return_type = LLVMStructTypeInContext(context->context, output_types,
                                              (unsigned)out_count, 0);
    }

    int argument_count = normal_in_count + tied_in_count;
    LLVMTypeRef *argument_types = argument_count
        ? calloc((size_t)argument_count, sizeof(LLVMTypeRef)) : NULL;
    LLVMValueRef *arguments = argument_count
        ? calloc((size_t)argument_count, sizeof(LLVMValueRef)) : NULL;
    if (argument_count && (!argument_types || !arguments)) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    int argument_cursor = 0;
    for (int k = 0; k < normal_in_count; k++) {
        arguments[argument_cursor] = normal_values[k];
        argument_types[argument_cursor] = LLVMTypeOf(normal_values[k]);
        argument_cursor++;
    }
    for (int k = 0; k < tied_in_count; k++) {
        arguments[argument_cursor] = tied_values[k];
        argument_types[argument_cursor] = LLVMTypeOf(tied_values[k]);
        argument_cursor++;
    }

    LLVMTypeRef asm_type = LLVMFunctionType(
        return_type, argument_types, (unsigned)argument_count, 0);
    LLVMValueRef asm_function = LLVMGetInlineAsm(
        asm_type, template_text, strlen(template_text),
        constraints.data ? constraints.data : "",
        constraints.length, 1, 0, LLVMInlineAsmDialectATT, 0);
    LLVMValueRef call = LLVMBuildCall2(
        context->builder, asm_type, asm_function, arguments,
        (unsigned)argument_count, out_count ? "asm_result" : "");

    for (int slot = 0; slot < out_count; slot++) {
        LLVMValueRef value = out_count == 1
            ? call
            : LLVMBuildExtractValue(context->builder, call, (unsigned)slot,
                                    "asm_output");
        LLVMValueRef store =
            LLVMBuildStore(context->builder, value, output_addresses[slot]);
        if (output_unaligned[slot]) LLVMSetAlignment(store, 1);
    }

    free(arguments);
    free(argument_types);
    free(tied_values);
    free(normal_values);
    free(output_unaligned);
    free(output_addresses);
    free(output_types);
    free(constraints.data);
    free(template_text);
    free(infos);
}

void generate_statement_list(CodeGenContext *context, ASTNode *statement) {
    for (; statement; statement = statement->next) {
        LLVMBasicBlockRef block = LLVMGetInsertBlock(context->builder);
        if (block && LLVMGetBasicBlockTerminator(block)) break;

        // 毒化标记只描述「刚刚这条语句报过错」，不外溢到下一条：报错的语句自己
        // 收尾成合法 IR（补零值或整条跳过），后面的语句照常生成，这样同一个函数
        // 里的多处类型错误才能一次报全。
        context->poisoned = 0;

        // 每条语句单独定位，gdb 才能在语句粒度上停住。没有位置信息的合成语句
        // 会清空位置，避免继承上一条的行号造成误导。
        debug_set_location(context, statement);

        switch (statement->type) {
            case NODE_VAR_DECL: {
                VarDeclNode *declaration = (VarDeclNode *)statement;
                if (!declaration->type && declaration->expression &&
                    declaration->expression->type == NODE_REFERENCE) {
                    declaration->type = infer_reference_type(
                        context, (ReferenceNode *)declaration->expression);
                }
                // 没有标注时目标类型是猜的，分支值会被静默截断，所以直接要求写类型。
                if (!declaration->type && declaration->expression &&
                    declaration->expression->type == NODE_MATCH_STATEMENT &&
                    match_is_expression(
                        (MatchStatementNode *)declaration->expression)) {
                    fprintf(stderr,
                        "error: match expression needs an explicit type annotation\n");
                    exit(1); // 中文：match 表达式需要显式的类型标注
                }
                if (!declaration->type && declaration->expression &&
                    declaration->expression->type == NODE_TRY) {
                    fprintf(stderr,
                        "error: `?` needs an explicit type annotation\n");
                    exit(1); // 中文：? 需要显式的类型标注
                }
                // 没有类型标注时，把右值的高层类型（结构体 / 枚举 / 指针 / 数组）推断出来。
                // 否则变量会被当成标量，结构体拷贝、字段访问、方法调用和泛型实参检查都会出错。
                if (!declaration->type && declaration->expression) {
                    declaration->type = infer_expression_var_type(
                        context, declaration->expression);
                }
                validate_var_type(context, declaration->type);
                if (declaration->type && declaration->type->is_array) {
                    if (!declaration->expression) {
                        report_error((const ASTNode *)declaration, "array variables must be initialized"); // 中文：数组变量必须初始化
                    }
                    LLVMTypeRef array_type = get_llvm_var_type(
                        context, declaration->type);
                    LLVMValueRef storage = create_declaration_storage(
                        context, declaration, array_type);
                    insert_array_symbol(
                        context, declaration->name, storage, declaration->type,
                        declaration->is_const);
                    // 初始化完成之前不要标成「持有值」：初始化表达式里可能有 `?`，
                    // 它的失败分支会先跑一遍函数退出收尾，那时这个槽位还是未初始化的
                    // 栈内存，按 String / owned 去析构就是读垃圾指针。
                    Symbol *declared = context->symbols;
                    if (declaration->expression->type == NODE_ARRAY_LITERAL) {
                        ArrayLiteralNode *literal =
                            (ArrayLiteralNode *)declaration->expression;
                        // 初始化过程与声明类型保持相同递归形状。
                        generate_array_initializer(
                            context, storage, declaration->type, literal);
                    } else {
                        LLVMValueRef value = generate_array_value(
                            context, declaration->expression, declaration->type);
                        LLVMBuildStore(context->builder, value, storage);
                    }
                    // 数组里含 String 时，每个元素由这个变量持有一份引用。
                    emit_retain_slot(context, storage, declaration->type);
                    declared->owns_value = declaration->expression ? 1 : 0;
                    break;
                }
                if (declaration->expression &&
                    declaration->expression->type == NODE_ARRAY_LITERAL) {
                    report_error((const ASTNode *)declaration, "array declarations must explicitly specify [element type; length]"); // 中文：数组声明必须显式指定 [元素类型; 长度]
                }
                if (declaration->type &&
                    (declaration->type->struct_name || declaration->type->is_pointer ||
                     declaration->type->is_function_pointer ||
                     declaration->type->is_slice)) {
                    LLVMTypeRef llvm_type = get_llvm_var_type(context, declaration->type);
                    LLVMValueRef storage = create_declaration_storage(
                        context, declaration, llvm_type);
                    insert_typed_symbol(context, declaration->name, storage,
                                        declaration->type, declaration->is_const);
                    // 同上：值落进槽位之前先不标「持有」，否则初始化表达式里的 `?`
                    // 走失败分支时会把还没写入的槽位当成活值释放。
                    Symbol *declared = context->symbols;
                    if (declaration->expression) {
                        LLVMValueRef value = generate_expression_for_type(
                            context, declaration->expression, declaration->type);
                        // `let left = pair.left;` 把字段搬了出来，pair 不能再析构那一个。
                        note_expression_moved(context, declaration->expression,
                                              declaration->type);
                        LLVMBuildStore(context->builder, value, storage);
                    }
                    emit_retain_slot(context, storage, declaration->type);
                    declared->owns_value = declaration->expression ? 1 : 0;
                    break;
                }
                enum LiteralType type = declaration->type
                    ? declaration->type->type
                    : expression_type(context, declaration->expression);
                LLVMTypeRef llvm_type = get_llvm_type(context, type);
                LLVMValueRef storage = create_declaration_storage(
                    context, declaration, llvm_type);
                if (declaration->type) {
                    insert_typed_symbol(context, declaration->name, storage,
                                        declaration->type, declaration->is_const);
                } else {
                    insert_symbol(context, declaration->name, storage, type,
                                  declaration->is_const);
                }
                if (declaration->expression) {
                    // 无返回值函数的调用只能作语句。这里先单独判一次，否则会退化成
                    // 「初始化类型不匹配」，报错点离真正的原因太远。
                    if (expression_is_void_call(context, declaration->expression)) {
                        codegen_error(context, (const ASTNode *)declaration->expression,
                                      "function '%s' returns no value and cannot be used in an expression", // 中文：无返回值函数不能当表达式用
                                      ((FunctionCallNode *)declaration->expression)->name);
                        break; // 没有值可存，这条声明到此为止
                    }
                    if (declaration->type &&
                        !expression_assignable_to(context, declaration->expression,
                                                  declaration->type)) {
                        codegen_error(context, (const ASTNode *)declaration,
                                      "initializer type mismatch for '%s'",
                                      declaration->name); // 中文：初始化表达式类型不匹配
                        // 类型完全不对的表达式不能再按声明类型强转（会生成验证不过的
                        // IR），写一个零值让存储指令保持合法。
                        LLVMBuildStore(context->builder,
                                       zero_var_value(context, declaration->type, type),
                                       storage);
                        break;
                    }
                    LLVMValueRef value = generate_expression_as(
                        context, declaration->expression, type);
                    LLVMBuildStore(context->builder, value, storage);
                    // `let x = v;` 对 owned 类型是把 v 的值搬进 x，v 之后是空壳。
                    note_expression_moved(context, declaration->expression,
                                          declaration->type);
                    emit_retain_slot(
                        context, storage,
                        declaration->type
                            ? declaration->type
                            : (type == LITERAL_STRING ? context->string_type_node : NULL));
                    context->symbols->owns_value = 1;
                }
                break;
            }
            case NODE_ASSIGNMENT:
                generate_assignment(context, (AssignmentNode *)statement);
                break;
            case NODE_FIELD_ASSIGNMENT:
                generate_field_assignment(context, (FieldAssignmentNode *)statement);
                break;
            case NODE_INDEX_ASSIGNMENT:
                generate_index_assignment(context, (IndexAssignmentNode *)statement);
                break;
            case NODE_RETURN: {
                ReturnNode *return_node = (ReturnNode *)statement;
                // 无返回值函数：声明里省略了 `: T`。此时 return 语句不能带值，
                // 有值函数也不能写裸 `return;`。
                int returns_void = context->current_return_var_type == NULL &&
                                   context->current_return_type == LITERAL_VOID;
                if (!return_node->expression) {
                    if (!returns_void) {
                        codegen_error(context, (const ASTNode *)statement,
                                      "function must return a value"); // 中文：函数必须返回值
                        // 有返回值的函数里写裸 `return;`：补一条零值返回，
                        // 基本块必须有终结指令，否则模块验证不过。
                        emit_function_exit_cleanup(context, NULL, 0, 0);
                        LLVMBuildRet(context->builder,
                                     zero_var_value(context, context->current_return_var_type,
                                                    context->current_return_type));
                        break;
                    }
                    emit_function_exit_cleanup(context, NULL, 0, 0);
                    LLVMBuildRetVoid(context->builder);
                    break;
                }
                if (returns_void) {
                    // 这条错误在 validate_implicit_return 里已经报过了（那是纯语句形状
                    // 检查，整个程序一次报完）。这里只负责把 IR 收尾成 `ret void`。
                    emit_function_exit_cleanup(context, NULL, 0, 0);
                    LLVMBuildRetVoid(context->builder);
                    break;
                }
                // 标量返回类型同样要校验。以前这里只查 enum/struct/pointer，
                // `fn g(): i32 { return "x"; }` 被跳过，最后崩成 LLVM 的
                // "Function return type does not match operand type of return inst"。
                // 数组必须排除：它走 generate_expression_for_type 里自己的
                // "array return type mismatch"，而 expression_assignable_to 对数组目标
                // 恒返回 0（定长数组是允许返回的）。
                const VarTypeNode *return_type = context->current_return_var_type;
                if (return_type && !return_type->is_array &&
                    !expression_assignable_to(context, return_node->expression, return_type)) {
                    codegen_error(context, (const ASTNode *)statement,
                                  "return type mismatch"); // 中文：返回值类型不匹配
                    LLVMBuildRet(context->builder,
                                 zero_var_value(context, return_type,
                                                context->current_return_type));
                    break;
                }
                LLVMValueRef value = context->current_return_var_type
                    ? generate_expression_for_type(
                        context, return_node->expression, context->current_return_var_type)
                    : generate_expression_as(context, return_node->expression,
                                             context->current_return_type);
                // 返回值把值交给调用者，本地变量不再持有 —— 否则下面收尾时会把
                // 同一份资源析构掉，调用者拿到的是已经释放过的句柄。
                int transferred = note_expression_moved(
                    context, return_node->expression,
                    context->current_return_var_type);
                emit_function_exit_cleanup(context, value, 1, transferred);
                LLVMBuildRet(context->builder, value);
                break;
            }
            case NODE_ASM:
                generate_inline_asm(context, (AsmNode *)statement);
                break;
            case NODE_FUNCTION_CALL: {
                FunctionCallNode *call = (FunctionCallNode *)statement;
                if (strcmp(call->name, "assert") == 0) {
                    generate_assert(context, call);
                } else {
                    FunctionNode *method = resolve_method_call(context, call, NULL);
                    if (method) {
                        generate_method_call(context, call, method, 1);
                    } else {
                        generate_function_call(context, call);
                    }
                }
                break;
            }
            case NODE_IF_STATEMENT:
                generate_if_statement(context, (IfStatementNode *)statement);
                break;
            case NODE_FOR_STATEMENT:
                generate_for_statement(context, (ForStatementNode *)statement);
                break;
            case NODE_MATCH_STATEMENT:
                generate_match_statement(context, (MatchStatementNode *)statement);
                break;
            case NODE_BREAK_STATEMENT:
                if (!context->current_loop) {
                    report_error((const ASTNode *)statement, "break can only be used inside a for loop"); // 中文：break 只能在 for 循环中使用
                }
                // 跳出之前先释放循环体里的变量：块末尾的析构点这次走不到。
                drop_scope_symbols(context, context->current_loop->symbol_mark);
                LLVMBuildBr(context->builder, context->current_loop->break_block);
                break;
            case NODE_CONTINUE_STATEMENT:
                if (!context->current_loop) {
                    report_error((const ASTNode *)statement, "continue can only be used inside a for loop"); // 中文：continue 只能在 for 循环中使用
                }
                drop_scope_symbols(context, context->current_loop->symbol_mark);
                LLVMBuildBr(context->builder, context->current_loop->continue_block);
                break;
            default:
                report_error((const ASTNode *)statement, "unsupported statement type %d", statement->type); // 中文：不支持的语句类型
        }

        // 这一句里产生、却没有任何存储位置接管的临时 String 到此为止。
        // return / break / continue 已经把控制流交出去（block 已终结），flush 内部会跳过，
        // 这几条路径上的临时值留给对应的 return 收尾逻辑处理。
        flush_owned_temporaries(context);
    }
}

// 根据函数签名创建 LLVM 函数类型。
// 函数在 tap 语言层面的返回类型（未做 extern 指针化 lowering）。
LLVMTypeRef function_tap_return_type(
    CodeGenContext *context, FunctionNode *function) {
    return function->return_type &&
           (function->return_type->is_array ||
            function->return_type->struct_name ||
            function->return_type->is_pointer ||
            function->return_type->is_slice ||
            function->return_type->is_function_pointer)
        ? get_llvm_var_type(context, function->return_type)
        : get_llvm_type(context, function_return_type(function));
}

static LLVMTypeRef create_function_type(CodeGenContext *context, FunctionNode *function) {
    for (ASTNode *type = function->param_types; type; type = type->next) {
        if (((VarTypeNode *)type)->is_array) {
            report_error((const ASTNode *)function, "arrays are not supported as function parameters yet"); // 中文：第一版数组暂不支持作为函数参数
        }
    }
    unsigned count = function_param_count(function);
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    // extern 边界走 Runtime 的指针式 String ABI（见 tap_runtime.h）：
    // String 参数降成 `ptr`、String 返回降成 `void` + 首个 `ptr` 出参。
    // tap 内部函数两端都是自己生成的，仍按值传结构体，避免不必要的 alloca。
    int lower_string = function->is_extern;
    LLVMTypeRef return_type = function_tap_return_type(context, function);
    int returns_string = lower_string && return_type == string_type;
    unsigned leading = returns_string ? 1 : 0;
    unsigned total = count + leading;

    LLVMTypeRef *params = total ? malloc(sizeof(LLVMTypeRef) * total) : NULL;
    if (returns_string) params[0] = LLVMPointerType(string_type, 0);
    for (unsigned i = 0; i < count; i++) {
        LLVMTypeRef type = function_tap_param_type(context, function, i);
        params[i + leading] = (lower_string && type == string_type)
            ? LLVMPointerType(string_type, 0)
            : type;
    }
    // 第 4 个参数是 is_var_arg：只有 extern 声明可以带 `...`（Parser 已强制），
    // 变参函数的 LLVM 类型末尾固定跟 `...`，调用时多出的实参按默认提升传。
    LLVMTypeRef type = LLVMFunctionType(
        returns_string ? LLVMVoidTypeInContext(context->context) : return_type,
        params, total, function->is_variadic);
    free(params);
    return type;
}

// 优化级别对应的 LLVM 默认管线名。-O0 不跑优化，只做下面的 DCE。
static const char *opt_level_pipeline_name(int level) {
    switch (level) {
        case 1: return "O1";
        case 2: return "O2";
        case 3: return "O3";
        case 4: return "Os";
        default: return "O0";
    }
}

// 删除无法从外部可见入口触达的内部函数，并在开启优化时运行 LLVM 默认管线。
// 默认（-O0）与旧行为一致：只跑 globaldce,strip-dead-prototypes。
// -O1/-O2/-O3/-Os 先跑 default<Ox>（需要目标机器算 TTI），再补跑同样两条收尾，
// 保证未使用的 extern 声明仍被清掉。default<Ox> 不会 internalize 外部链接函数，
// 所以 --freestanding 下用户函数作为链接器入口的语义不受影响。
static void eliminate_unreachable_functions(CodeGenContext *context) {
    LLVMTargetMachineRef target_machine = NULL;
    char pipeline[64];
    const char *pass_pipeline = "globaldce,strip-dead-prototypes";

    if (context->opt_level > 0) {
        char *error = NULL;
        LLVMTargetRef target = NULL;
        if (LLVMGetTargetFromTriple(context->target_triple, &target, &error) != 0) {
            fprintf(stderr, "failed to get target for optimization: %s\n",
                    error ? error : "unknown target"); // 中文：获取优化目标失败
            if (error) LLVMDisposeMessage(error);
            exit(1);
        }
        target_machine = LLVMCreateTargetMachine(
            target, context->target_triple, "",
            general_regs_features(context, context->target_triple),
            LLVMCodeGenLevelDefault, context->reloc, context->code_model);
        if (!target_machine) {
            fprintf(stderr, "failed to create target machine for optimization\n"); // 中文：创建优化目标机器失败
            exit(1);
        }
        snprintf(pipeline, sizeof(pipeline),
                 "default<%s>,globaldce,strip-dead-prototypes",
                 opt_level_pipeline_name(context->opt_level));
        pass_pipeline = pipeline;
    }

    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    // 逐 pass 校验在 -O0 的两条轻量 pass 上很便宜；-O2 的上百个 pass 上逐次校验
    // 会让内核编译时间翻数倍，改为整条管线跑完后统一校验一次。
    LLVMPassBuilderOptionsSetVerifyEach(options, context->opt_level == 0 ? 1 : 0);

    LLVMErrorRef error = LLVMRunPasses(
        context->module, pass_pipeline, target_machine, options);
    LLVMDisposePassBuilderOptions(options);
    if (target_machine) LLVMDisposeTargetMachine(target_machine);
    if (!error && context->opt_level > 0) {
        char *verify_error = NULL;
        if (LLVMVerifyModule(context->module, LLVMReturnStatusAction, &verify_error) != 0) {
            fprintf(stderr, "LLVM IR verification after optimization failed: %s\n",
                    verify_error ? verify_error : "unknown error"); // 中文：优化后 IR 校验失败
            if (verify_error) LLVMDisposeMessage(verify_error);
            exit(1);
        }
    }
    if (error) {
        char *message = LLVMGetErrorMessage(error);
        fprintf(stderr, "LLVM optimization failed: %s\n", message); // 中文：LLVM 优化失败
        LLVMDisposeMessage(message);
        exit(1);
    }
}

// 初始化 LLVM 的全部目标后端。交叉编译时目标不一定等于宿主，所以不能用
// LLVMInitializeNativeTarget 那一套；所有目标只初始化一次。
static void initialize_all_targets(void) {
    static int initialized = 0;
    if (initialized) return;
    LLVMInitializeAllTargetInfos();
    LLVMInitializeAllTargets();
    LLVMInitializeAllTargetMCs();
    LLVMInitializeAllAsmPrinters();
    LLVMInitializeAllAsmParsers();
    initialized = 1;
}

// 按目标三元组设置模块的 target triple 与 DataLayout，并把三元组记在上下文里
// 供后续输出目标文件时复用。target_triple_override 为 NULL 表示宿主默认目标。
// 结构体布局与 sizeof 都依赖模块的 DataLayout，必须在生成 IR 之前设置好。
static int configure_module_target(CodeGenContext *context,
                                   const char *target_triple_override) {
    initialize_all_targets();

    char *error = NULL;
    LLVMTargetRef target = NULL;
    char *target_triple = NULL;
    if (target_triple_override) {
        target_triple = strdup(target_triple_override);
    } else {
        char *default_triple = LLVMGetDefaultTargetTriple();
        if (default_triple) {
            target_triple = strdup(default_triple);
            LLVMDisposeMessage(default_triple);
        }
    }
    if (!target_triple) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return -1;
    }

    if (LLVMGetTargetFromTriple(target_triple, &target, &error) != 0) {
        fprintf(stderr, "error: unknown target triple '%s': %s\n",
                target_triple, error ? error : "unknown target"); // 中文：未知目标三元组
        if (error) LLVMDisposeMessage(error);
        free(target_triple);
        return -1;
    }

    LLVMTargetMachineRef target_machine = LLVMCreateTargetMachine(
        target, target_triple, "", "", LLVMCodeGenLevelDefault,
        context->reloc, context->code_model);
    if (!target_machine) {
        fprintf(stderr, "failed to create target machine for '%s'\n", target_triple); // 中文：创建目标机器失败
        free(target_triple);
        return -1;
    }

    LLVMSetTarget(context->module, target_triple);
    LLVMTargetDataRef target_data = LLVMCreateTargetDataLayout(target_machine);
    char *data_layout = LLVMCopyStringRepOfTargetData(target_data);
    LLVMSetDataLayout(context->module, data_layout);
    LLVMDisposeMessage(data_layout);
    LLVMDisposeTargetData(target_data);
    LLVMDisposeTargetMachine(target_machine);

    free(context->target_triple);
    context->target_triple = target_triple;
    return 0;
}

// 创建并初始化代码生成上下文。
CodeGenContext *create_codegen_context(const char *module_name,
                                       const char *target_triple) {
    CodeGenContext *context = calloc(1, sizeof(CodeGenContext));
    if (!context) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();
    LLVMInitializeNativeAsmParser();

    context->context = LLVMContextCreate();
    context->module = LLVMModuleCreateWithNameInContext(module_name, context->context);
    context->builder = LLVMCreateBuilderInContext(context->context);
    context->current_return_type = default_integer_type();
    context->source_file = strdup(module_name);
    // 登记临时 owned 值时要带类型；String 节点整份程序只有一个，不随语句增删。
    context->string_type_node = create_var_type(LITERAL_STRING);
    context->pending_owned = NULL;
    context->reloc = LLVMRelocPIC;
    context->code_model = LLVMCodeModelDefault;
    context->no_red_zone = 0;
    context->opt_level = 0;
    context->general_regs_only = 0;

    if (configure_module_target(context, target_triple) != 0) {
        free_codegen_context(context);
        return NULL;
    }

    return context;
}

// 裸机模式（--freestanding）：见 codegen.h。只在 generate_code 开始时读这个开关。
void set_codegen_freestanding(CodeGenContext *context, int enabled) {
    if (context) context->freestanding = enabled;
}

// 目标机代码生成选项：重定位模型与代码模型。必须在写目标文件之前调用。
void set_codegen_reloc(CodeGenContext *context, LLVMRelocMode reloc) {
    if (context) context->reloc = reloc;
}

void set_codegen_code_model(CodeGenContext *context, LLVMCodeModel code_model) {
    if (context) context->code_model = code_model;
}

void set_codegen_no_red_zone(CodeGenContext *context, int enabled) {
    if (context) context->no_red_zone = enabled;
}

// 关闭运行时检查与 String 引用计数插桩（--no-runtime-checks）。
void set_codegen_no_runtime_checks(CodeGenContext *context, int enabled) {
    if (context) context->no_runtime_checks = enabled;
}

// 优化级别（-O0/-O1/-O2/-O3/-Os）。必须在 generate_code 之前调用：
// 优化在 generate_code 收尾阶段运行，写 IR / 目标文件之前生效。
void set_codegen_opt_level(CodeGenContext *context, int level) {
    if (!context) return;
    if (level < 0) level = 0;
    if (level > 4) level = 4;
    context->opt_level = level;
}

// -mgeneral-regs-only（x86_64 内核）：禁止 XMM/x87 等浮点/向量寄存器。
void set_codegen_general_regs_only(CodeGenContext *context, int enabled) {
    if (context) context->general_regs_only = enabled;
}

// -mgeneral-regs-only 在 x86_64 目标上的 target-features 字符串。和 clang 的
// -mgeneral-regs-only 一致：把 SSE/AVX/MMX/x87 全关掉，循环向量化随之失效，
// 代码生成只分配通用寄存器。非 x86_64 目标返回空串（该开关只对 x86_64 生效）。
static const char *general_regs_features(const CodeGenContext *context,
                                         const char *target_triple) {
    if (!context->general_regs_only) return "";
    if (!target_triple || strncmp(target_triple, "x86_64", 6) != 0) return "";
    return "-mmx,-sse,-sse2,-sse3,-ssse3,-sse4.1,-sse4.2,-avx,-avx2,-fma,-x87";
}

// 在程序中查找用户声明的 main 函数。
static FunctionNode *find_user_main(ProgramNode *program) {
    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type == NODE_FUNCTION) {
            FunctionNode *function = (FunctionNode *)node;
            if (!function->is_extern && strcmp(function->name, "main") == 0) {
                return function;
            }
        }
    }
    return NULL;
}

// 字符串常量的初始化器。
//
// String 具名全局的类型是 `{i8*, i64}`，c_string 具名全局只保存其中的 data 指针。
// 全局初始化器只能是常量表达式——不能用
// `LLVMBuildGlobalStringPtr`（那会生成一条指令，需要函数上下文）。所以这里手工
// 落成两块：一个私有的字节数组全局，加一个指向它首元素的常量 GEP。
// 字符串字面量的运行时头部布局，必须和 runtime/src/runtime.c 的 TapStringHeader 一致。
//
// 字面量不再是裸字节数组，而是在前面带一个只读头：refcount 填 STATIC，retain / release
// 读到它就跳过。这样做是为了让「任意 String.data 往前 16 字节都是合法可读的头」这条
// 不变式成立 —— release 不必知道值来自字面量还是运行时分配，消除整套方案里最容易
// 出错的一类判断。

static LLVMValueRef string_constant_initializer(
    CodeGenContext *context, const char *text, size_t length) {
    // String 常量在相同 data 指针之外再携带编译期计算出的长度。
    LLVMValueRef data = string_constant_data(context, text, length, NULL);
    LLVMValueRef values[2] = {
        data,
        LLVMConstInt(LLVMInt64TypeInContext(context->context), (uint64_t)length, 0)
    };
    return LLVMConstStructInContext(context->context, values, 2, 0);
}

// 顶层变量类型是否是可空指针（裸数据指针 / 函数指针）。借用类型不能做全局变量。
static int global_pointer_type(const VarTypeNode *type) {
    return type && !type->is_reference &&
           (type->is_pointer || type->is_function_pointer);
}

// ============================ 编译期常量求值 ============================
//
// 顶层 const / let 的初始化器必须是编译期常量。以前只接受字面量（外加一种
// `整数 as *T` 的特例），`const STACK: u64 = PAGE * 4;` 或 `-100` 都会被拒。
// 这里实现一个小型常量求值器：整数运算（最高 128 位，自己算，不依赖 LLVM
// 的常量折叠 C API）、浮点运算、cast、引用其他 const、sizeof，以及数组/结构体
// 字面量的递归求值。
//
// ConstInt 用 5 个 32 位小端 limb 保存（多出的一位留给长除法的移位进位），
// bits 记录有效位宽并负责截断/符号扩展。

typedef struct {
    unsigned bits;      // 1..128
    uint32_t word[5];   // 小端，32 位一组；word[4] 仅内部临时使用
} ConstInt;

static void const_int_normalize(ConstInt *value) {
    unsigned used = (value->bits + 31) / 32;
    for (unsigned i = used; i < 5; i++) value->word[i] = 0;
    if (used > 0 && value->bits % 32 != 0) {
        uint32_t mask = (uint32_t)((1ULL << (value->bits % 32)) - 1);
        value->word[used - 1] &= mask;
    }
}

static ConstInt const_int_from_u64(unsigned bits, uint64_t value) {
    ConstInt result;
    memset(&result, 0, sizeof(result));
    result.bits = bits;
    result.word[0] = (uint32_t)value;
    result.word[1] = (uint32_t)(value >> 32);
    const_int_normalize(&result);
    return result;
}

// 十进制文本 → ConstInt；允许前导负号。超出位宽的部分按模 2^bits 截断。
static ConstInt const_int_from_text(unsigned bits, const char *text) {
    ConstInt result;
    memset(&result, 0, sizeof(result));
    result.bits = bits;
    if (!text) return result;
    const char *cursor = text;
    int negative = 0;
    if (*cursor == '-') {
        negative = 1;
        cursor++;
    }
    for (; *cursor; cursor++) {
        if (*cursor < '0' || *cursor > '9') continue;
        uint64_t carry = (uint64_t)(*cursor - '0');
        for (int i = 0; i < 5; i++) {
            uint64_t current = (uint64_t)result.word[i] * 10 + carry;
            result.word[i] = (uint32_t)current;
            carry = current >> 32;
        }
    }
    const_int_normalize(&result);
    if (negative) {
        uint64_t carry = 1;
        for (int i = 0; i < 5; i++) {
            uint64_t current = (uint64_t)(uint32_t)(~result.word[i]) + carry;
            result.word[i] = (uint32_t)current;
            carry = current >> 32;
        }
        const_int_normalize(&result);
    }
    return result;
}

static int const_int_get_bit(const ConstInt *value, unsigned index) {
    if (index >= value->bits) return 0;
    return (value->word[index / 32] >> (index % 32)) & 1u;
}

static void const_int_set_bit(ConstInt *value, unsigned index) {
    if (index >= value->bits) return;
    value->word[index / 32] |= 1u << (index % 32);
}

static int const_int_is_zero(const ConstInt *value) {
    for (int i = 0; i < 5; i++) {
        if (value->word[i] != 0) return 0;
    }
    return 1;
}

static int const_int_is_negative(const ConstInt *value) {
    return value->bits > 0 && const_int_get_bit(value, value->bits - 1);
}

static ConstInt const_int_add(ConstInt left, ConstInt right) {
    ConstInt result = left;
    uint64_t carry = 0;
    for (int i = 0; i < 5; i++) {
        uint64_t sum = (uint64_t)left.word[i] + right.word[i] + carry;
        result.word[i] = (uint32_t)sum;
        carry = sum >> 32;
    }
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_sub(ConstInt left, ConstInt right) {
    ConstInt result = left;
    int64_t borrow = 0;
    for (int i = 0; i < 5; i++) {
        int64_t difference = (int64_t)left.word[i] - (int64_t)right.word[i] - borrow;
        result.word[i] = (uint32_t)difference;
        borrow = difference < 0 ? 1 : 0;
    }
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_neg(ConstInt value) {
    ConstInt zero = const_int_from_u64(value.bits, 0);
    return const_int_sub(zero, value);
}

static ConstInt const_int_and(ConstInt left, ConstInt right) {
    ConstInt result = left;
    for (int i = 0; i < 5; i++) result.word[i] = left.word[i] & right.word[i];
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_or(ConstInt left, ConstInt right) {
    ConstInt result = left;
    for (int i = 0; i < 5; i++) result.word[i] = left.word[i] | right.word[i];
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_xor(ConstInt left, ConstInt right) {
    ConstInt result = left;
    for (int i = 0; i < 5; i++) result.word[i] = left.word[i] ^ right.word[i];
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_mul(ConstInt left, ConstInt right) {
    uint32_t words[5] = {0, 0, 0, 0, 0};
    for (int i = 0; i < 5; i++) {
        uint64_t carry = 0;
        for (int j = 0; i + j < 5; j++) {
            uint64_t current = (uint64_t)words[i + j] +
                               (uint64_t)left.word[i] * right.word[j] + carry;
            words[i + j] = (uint32_t)current;
            carry = current >> 32;
        }
    }
    ConstInt result;
    memset(&result, 0, sizeof(result));
    result.bits = left.bits;
    for (int i = 0; i < 5; i++) result.word[i] = words[i];
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_shl(ConstInt value, unsigned amount) {
    ConstInt result;
    memset(&result, 0, sizeof(result));
    result.bits = value.bits;
    unsigned word_shift = amount / 32;
    unsigned bit_shift = amount % 32;
    for (int i = 4; i >= 0; i--) {
        int source = i - (int)word_shift;
        if (source < 0) continue;
        uint32_t shifted = value.word[source] << bit_shift;
        if (bit_shift != 0 && source - 1 >= 0) {
            shifted |= value.word[source - 1] >> (32 - bit_shift);
        }
        result.word[i] = shifted;
    }
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_lshr(ConstInt value, unsigned amount) {
    ConstInt result;
    memset(&result, 0, sizeof(result));
    result.bits = value.bits;
    unsigned word_shift = amount / 32;
    unsigned bit_shift = amount % 32;
    for (int i = 0; i < 5; i++) {
        unsigned source = (unsigned)i + word_shift;
        if (source >= 5) continue;
        uint32_t shifted = value.word[source] >> bit_shift;
        if (bit_shift != 0 && source + 1 < 5) {
            shifted |= value.word[source + 1] << (32 - bit_shift);
        }
        result.word[i] = shifted;
    }
    const_int_normalize(&result);
    return result;
}

static ConstInt const_int_ashr(ConstInt value, unsigned amount) {
    if (!const_int_is_negative(&value) || amount == 0) {
        return const_int_lshr(value, amount);
    }
    ConstInt result = const_int_lshr(value, amount);
    for (unsigned i = value.bits - amount; i < value.bits; i++) {
        const_int_set_bit(&result, i);
    }
    const_int_normalize(&result);
    return result;
}

static int const_int_cmp_unsigned(ConstInt left, ConstInt right) {
    for (int i = 4; i >= 0; i--) {
        if (left.word[i] != right.word[i]) {
            return left.word[i] < right.word[i] ? -1 : 1;
        }
    }
    return 0;
}

static int const_int_cmp(ConstInt left, ConstInt right, int is_signed) {
    if (is_signed) {
        int left_negative = const_int_is_negative(&left);
        int right_negative = const_int_is_negative(&right);
        if (left_negative != right_negative) return left_negative ? -1 : 1;
    }
    return const_int_cmp_unsigned(left, right);
}

static void const_int_udivrem(ConstInt dividend, ConstInt divisor,
                              ConstInt *quotient, ConstInt *remainder) {
    unsigned bits = dividend.bits;
    unsigned work_bits = bits + 1; // 多一位给移位进位；bits<=128 时最多 129 位
    ConstInt quotient_value = const_int_from_u64(bits, 0);
    ConstInt remainder_value = const_int_from_u64(work_bits, 0);
    ConstInt wide_divisor = divisor;
    wide_divisor.bits = work_bits;
    for (int i = (int)bits - 1; i >= 0; i--) {
        remainder_value = const_int_shl(remainder_value, 1);
        if (const_int_get_bit(&dividend, (unsigned)i)) {
            remainder_value.word[0] |= 1u;
        }
        if (const_int_cmp_unsigned(remainder_value, wide_divisor) >= 0) {
            remainder_value = const_int_sub(remainder_value, wide_divisor);
            remainder_value.bits = work_bits;
            const_int_set_bit(&quotient_value, (unsigned)i);
        }
    }
    remainder_value.bits = bits;
    const_int_normalize(&remainder_value);
    *quotient = quotient_value;
    *remainder = remainder_value;
}

static void const_int_divrem(ConstInt dividend, ConstInt divisor, int is_signed,
                             ConstInt *quotient, ConstInt *remainder) {
    if (!is_signed) {
        const_int_udivrem(dividend, divisor, quotient, remainder);
        return;
    }
    int dividend_negative = const_int_is_negative(&dividend);
    int divisor_negative = const_int_is_negative(&divisor);
    ConstInt left = dividend_negative ? const_int_neg(dividend) : dividend;
    ConstInt right = divisor_negative ? const_int_neg(divisor) : divisor;
    ConstInt unsigned_quotient, unsigned_remainder;
    const_int_udivrem(left, right, &unsigned_quotient, &unsigned_remainder);
    if (dividend_negative != divisor_negative) {
        unsigned_quotient = const_int_neg(unsigned_quotient);
    }
    if (dividend_negative) {
        unsigned_remainder = const_int_neg(unsigned_remainder);
    }
    *quotient = unsigned_quotient;
    *remainder = unsigned_remainder;
}

// 改变位宽：截断或按源类型有符号/无符号扩展。
static ConstInt const_int_resize(ConstInt value, unsigned from_bits,
                                 unsigned to_bits, int sign_extend) {
    value.bits = from_bits;
    const_int_normalize(&value);
    if (to_bits > from_bits && sign_extend && const_int_is_negative(&value)) {
        for (unsigned i = from_bits; i < to_bits; i++) {
            const_int_set_bit(&value, i);
        }
    }
    value.bits = to_bits;
    const_int_normalize(&value);
    return value;
}

static LLVMValueRef const_int_to_llvm(CodeGenContext *context, ConstInt value,
                                      LLVMTypeRef llvm_type) {
    (void)context;
    uint64_t words[2];
    words[0] = (uint64_t)value.word[0] | ((uint64_t)value.word[1] << 32);
    words[1] = (uint64_t)value.word[2] | ((uint64_t)value.word[3] << 32);
    unsigned count = value.bits <= 64 ? 1 : 2;
    return LLVMConstIntOfArbitraryPrecision(llvm_type, count, words);
}

static double const_int_to_double(ConstInt value, int is_signed) {
    if (is_signed && const_int_is_negative(&value)) {
        ConstInt magnitude = const_int_neg(value);
        double result = 0.0;
        for (int i = 4; i >= 0; i--) {
            result = result * 4294967296.0 + (double)magnitude.word[i];
        }
        return -result;
    }
    double result = 0.0;
    for (int i = 4; i >= 0; i--) {
        result = result * 4294967296.0 + (double)value.word[i];
    }
    return result;
}

typedef enum {
    CONST_VALUE_INTEGER,
    CONST_VALUE_FLOAT
} ConstValueKind;

typedef struct {
    ConstValueKind kind;
    ConstInt integer;
    double real;
} ConstValue;

static ConstValue const_value_int(ConstInt integer) {
    ConstValue value;
    value.kind = CONST_VALUE_INTEGER;
    value.integer = integer;
    value.real = 0.0;
    return value;
}

static ConstValue const_value_float(double real) {
    ConstValue value;
    value.kind = CONST_VALUE_FLOAT;
    value.integer = const_int_from_u64(1, 0);
    value.real = real;
    return value;
}

static LLVMValueRef const_value_to_llvm(CodeGenContext *context,
                                        ConstValue value,
                                        enum LiteralType target) {
    if (is_float_type(target)) {
        double real = value.real;
        if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
            real = (double)(float)real;
        }
        return LLVMConstReal(get_llvm_type(context, target), real);
    }
    ConstInt integer = value.integer;
    unsigned target_bits = integer_type_bits(target);
    if (integer.bits != target_bits) {
        integer = const_int_resize(integer, integer.bits, target_bits, 0);
    }
    return const_int_to_llvm(context, integer, get_llvm_type(context, target));
}

#define CONST_EVAL_MAX_DEPTH 32
static VarDeclNode *const_eval_stack[CONST_EVAL_MAX_DEPTH];
static int const_eval_depth = 0;

static void const_eval_push(VarDeclNode *constant, const ASTNode *blame) {
    for (int i = 0; i < const_eval_depth; i++) {
        if (const_eval_stack[i] == constant) {
            report_error(blame, "constant '%s' has a cyclic initializer",
                         constant->name); // 中文：常量初始化存在循环依赖
        }
    }
    if (const_eval_depth >= CONST_EVAL_MAX_DEPTH) {
        report_error(blame, "constant initializer nesting too deep"); // 中文：常量初始化嵌套过深
    }
    const_eval_stack[const_eval_depth++] = constant;
}

static void const_eval_pop(void) {
    if (const_eval_depth > 0) const_eval_depth--;
}

static LLVMValueRef eval_const_expression(CodeGenContext *context,
                                          ASTNode *expression,
                                          const VarTypeNode *type,
                                          VarDeclNode *owner);
static ConstValue eval_const_scalar(CodeGenContext *context,
                                    ASTNode *expression,
                                    enum LiteralType target,
                                    VarDeclNode *owner);

static LLVMValueRef eval_const_reference(CodeGenContext *context,
                                         VarDeclNode *constant,
                                         const VarTypeNode *target_type,
                                         ASTNode *blame) {
    if (!constant->is_const) {
        report_error(blame,
                     "cannot use mutable global '%s' in a constant expression",
                     constant->name); // 中文：常量表达式不能引用可变全局
    }
    if (!constant->type) {
        report_error(blame, "constant '%s' has no type", constant->name);
    }
    if (!tap_type_equal(constant->type, target_type)) {
        report_error(blame, "constant '%s' type mismatch", constant->name); // 中文：常量类型不匹配
    }
    const_eval_push(constant, blame);
    LLVMValueRef value = eval_const_expression(context, constant->expression,
                                               constant->type, constant);
    const_eval_pop();
    return value;
}

static ConstValue eval_const_scalar_reference(CodeGenContext *context,
                                              VarDeclNode *constant,
                                              enum LiteralType target,
                                              ASTNode *blame) {
    if (!constant->is_const) {
        report_error(blame,
                     "cannot use mutable global '%s' in a constant expression",
                     constant->name); // 中文：常量表达式不能引用可变全局
    }
    if (!constant->type) {
        report_error(blame, "constant '%s' has no type", constant->name);
    }
    int source_is_integer = is_integer_type(constant->type->type);
    int source_is_float = is_float_type(constant->type->type);
    if (constant->type->is_pointer || constant->type->is_array ||
        constant->type->is_slice || constant->type->struct_name ||
        constant->type->type == LITERAL_STRING ||
        constant->type->type == LITERAL_C_STRING ||
        (!source_is_integer && !source_is_float)) {
        report_error(blame, "constant '%s' cannot be used as a number",
                     constant->name); // 中文：常量不是数值类型
    }
    if (is_integer_type(target) && !source_is_integer) {
        report_error(blame, "global '%s' initializer type mismatch",
                     constant->name); // 中文：全局变量初始化类型不匹配
    }
    if (is_float_type(target) && !source_is_integer && !source_is_float) {
        report_error(blame, "global '%s' initializer type mismatch",
                     constant->name);
    }
    const_eval_push(constant, blame);
    ConstValue value = eval_const_scalar(context, constant->expression,
                                         constant->type->type, constant);
    const_eval_pop();
    if (is_integer_type(target)) {
        if (value.kind != CONST_VALUE_INTEGER) {
            report_error(blame, "global '%s' initializer type mismatch",
                         constant->name);
        }
        ConstInt resized = const_int_resize(
            value.integer, value.integer.bits, integer_type_bits(target),
            !is_unsigned_type(constant->type->type));
        return const_value_int(resized);
    }
    double real = value.kind == CONST_VALUE_FLOAT
        ? value.real
        : const_int_to_double(value.integer,
                              !is_unsigned_type(constant->type->type));
    if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
        real = (double)(float)real;
    }
    return const_value_float(real);
}

static LLVMValueRef eval_const_string_cast(CodeGenContext *context,
                                           CastNode *cast,
                                           const VarTypeNode *target_type,
                                           VarDeclNode *owner);

// 整数/浮点标量转换（`as` 的目标是标量）。
static ConstValue eval_const_scalar_cast(CodeGenContext *context,
                                         CastNode *cast,
                                         enum LiteralType target,
                                         VarDeclNode *owner) {
    ASTNode *inner = cast->expression;
    // 整数字面量直接按目标宽度解析原文：字面量默认 i32，先求值会截掉高位。
    if (inner && inner->type == NODE_LITERAL) {
        LiteralNode *literal = (LiteralNode *)inner;
        if (is_integer_type(literal->literal_type)) {
            if (is_integer_type(target)) {
                unsigned bits = integer_type_bits(target);
                ConstInt value = literal->integer_text
                    ? const_int_from_text(bits, literal->integer_text)
                    : const_int_from_u64(bits, literal_integer_value(literal));
                if (target == LITERAL_BOOL) {
                    return const_value_int(const_int_from_u64(1, !const_int_is_zero(&value)));
                }
                return const_value_int(value);
            }
            if (is_float_type(target)) {
                ConstInt raw = literal->integer_text
                    ? const_int_from_text(128, literal->integer_text)
                    : const_int_from_u64(64, literal_integer_value(literal));
                double real = const_int_to_double(raw, 0);
                if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
                    real = (double)(float)real;
                }
                return const_value_float(real);
            }
        }
    }
    VarTypeNode *source_type = expression_full_type(context, inner);
    if (!source_type) {
        report_error((const ASTNode *)cast,
                     "invalid cast in constant expression"); // 中文：常量表达式中的转换无效
    }
    int source_is_pointer =
        source_type->is_pointer || source_type->is_function_pointer ||
        source_type->is_reference || source_type->type == LITERAL_C_STRING;
    if (source_is_pointer) {
        if (!is_integer_type(target)) {
            free_ast((ASTNode *)source_type);
            report_error((const ASTNode *)cast,
                         "cannot cast pointer to non-integer in a constant expression");
        }
        LLVMValueRef pointer = eval_const_expression(context, inner,
                                                     source_type, owner);
        LLVMTypeRef pointer_int_type = LLVMIntPtrTypeInContext(
            context->context, LLVMGetModuleDataLayout(context->module));
        LLVMValueRef integer = LLVMConstPtrToInt(pointer, pointer_int_type);
        uint64_t raw = LLVMConstIntGetZExtValue(integer);
        unsigned pointer_bits = LLVMGetIntTypeWidth(pointer_int_type);
        ConstInt value = const_int_from_u64(pointer_bits, raw);
        value = const_int_resize(value, pointer_bits,
                                 integer_type_bits(target), 0);
        free_ast((ASTNode *)source_type);
        return const_value_int(value);
    }
    if (source_type->type == LITERAL_STRING) {
        free_ast((ASTNode *)source_type);
        report_error((const ASTNode *)cast,
                     "cannot use String in a constant numeric cast"); // 中文：String 不能参与常量数值转换
    }
    enum LiteralType source = source_type->type;
    free_ast((ASTNode *)source_type);
    if (is_integer_type(target) && is_integer_type(source)) {
        ConstValue value = eval_const_scalar(context, inner, source, owner);
        if (value.kind != CONST_VALUE_INTEGER) {
            report_error((const ASTNode *)cast, "invalid integer constant cast");
        }
        if (target == LITERAL_BOOL) {
            return const_value_int(const_int_from_u64(
                1, !const_int_is_zero(&value.integer)));
        }
        ConstInt resized = const_int_resize(
            value.integer, value.integer.bits, integer_type_bits(target),
            !is_unsigned_type(source));
        return const_value_int(resized);
    }
    if (is_float_type(target) && is_integer_type(source)) {
        ConstValue value = eval_const_scalar(context, inner, source, owner);
        double real = const_int_to_double(value.integer, !is_unsigned_type(source));
        if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
            real = (double)(float)real;
        }
        return const_value_float(real);
    }
    if (is_integer_type(target) && is_float_type(source)) {
        ConstValue value = eval_const_scalar(context, inner, source, owner);
        double real = value.real;
        if (is_unsigned_type(target)) {
            uint64_t raw = (uint64_t)real;
            return const_value_int(const_int_from_u64(integer_type_bits(target), raw));
        }
        int64_t raw = (int64_t)real;
        return const_value_int(const_int_from_u64(integer_type_bits(target),
                                                  (uint64_t)raw));
    }
    if (is_float_type(target) && is_float_type(source)) {
        ConstValue value = eval_const_scalar(context, inner, source, owner);
        double real = value.real;
        if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
            real = (double)(float)real;
        }
        return const_value_float(real);
    }
    report_error((const ASTNode *)cast,
                 "cannot cast between these types in a constant expression");
}

// 指针 / c_string 目标的常量转换。
static LLVMValueRef eval_const_pointer_cast(CodeGenContext *context,
                                            CastNode *cast,
                                            const VarTypeNode *target_type,
                                            VarDeclNode *owner) {
    LLVMTypeRef pointer_type = target_type->type == LITERAL_C_STRING
        ? get_llvm_type(context, LITERAL_C_STRING)
        : get_llvm_var_type(context, target_type);
    ASTNode *inner = cast->expression;
    if (is_null_literal(inner)) return LLVMConstNull(pointer_type);
    if (inner && inner->type == NODE_LITERAL) {
        LiteralNode *literal = (LiteralNode *)inner;
        if (literal->literal_type == LITERAL_STRING) {
            return string_constant_data(context, literal->value.string_value,
                                        literal->string_length, NULL);
        }
        if (is_integer_type(literal->literal_type)) {
            LLVMTypeRef pointer_int_type = LLVMIntPtrTypeInContext(
                context->context, LLVMGetModuleDataLayout(context->module));
            unsigned pointer_bits = LLVMGetIntTypeWidth(pointer_int_type);
            ConstInt integer = literal->integer_text
                ? const_int_from_text(pointer_bits, literal->integer_text)
                : const_int_from_u64(pointer_bits, literal_integer_value(literal));
            LLVMValueRef integer_value = const_int_to_llvm(
                context, integer, pointer_int_type);
            return LLVMConstIntToPtr(integer_value, pointer_type);
        }
    }
    VarTypeNode *source_type = expression_full_type(context, inner);
    if (!source_type) {
        report_error((const ASTNode *)cast,
                     "invalid cast in constant expression");
    }
    if (source_type->type == LITERAL_STRING) {
        if (target_type->type != LITERAL_C_STRING) {
            free_ast((ASTNode *)source_type);
            report_error((const ASTNode *)cast,
                         "cannot cast String to pointer in a constant expression");
        }
        LLVMValueRef string_value_ref = eval_const_expression(context, inner,
                                                              source_type, owner);
        free_ast((ASTNode *)source_type);
        return LLVMGetAggregateElement(string_value_ref, 0);
    }
    int source_is_pointer =
        source_type->is_pointer || source_type->is_function_pointer ||
        source_type->is_reference || source_type->type == LITERAL_C_STRING;
    if (source_is_pointer) {
        LLVMValueRef pointer = eval_const_expression(context, inner,
                                                     source_type, owner);
        free_ast((ASTNode *)source_type);
        return pointer;
    }
    if (is_integer_type(source_type->type)) {
        enum LiteralType source_scalar = source_type->type;
        ConstValue value = eval_const_scalar(context, inner, source_scalar, owner);
        free_ast((ASTNode *)source_type);
        LLVMTypeRef pointer_int_type = LLVMIntPtrTypeInContext(
            context->context, LLVMGetModuleDataLayout(context->module));
        unsigned pointer_bits = LLVMGetIntTypeWidth(pointer_int_type);
        ConstInt resized = const_int_resize(
            value.integer, value.integer.bits, pointer_bits,
            !is_unsigned_type(source_scalar));
        LLVMValueRef integer_value = const_int_to_llvm(
            context, resized, pointer_int_type);
        return LLVMConstIntToPtr(integer_value, pointer_type);
    }
    free_ast((ASTNode *)source_type);
    report_error((const ASTNode *)cast,
                 "cannot cast to pointer in a constant expression"); // 中文：常量表达式不能转换为指针
}

static ConstValue eval_const_scalar(CodeGenContext *context,
                                    ASTNode *expression,
                                    enum LiteralType target,
                                    VarDeclNode *owner) {
    if (!expression) {
        report_error((const ASTNode *)owner,
                     "global '%s' initializer is missing",
                     owner ? owner->name : "?"); // 中文：缺少全局变量初始化器
    }
    switch (expression->type) {
        case NODE_LITERAL: {
            LiteralNode *literal = (LiteralNode *)expression;
            if (is_integer_type(target)) {
                if (!is_integer_type(literal->literal_type)) {
                    report_error((const ASTNode *)owner,
                                 "global '%s' initializer type mismatch",
                                 owner ? owner->name : "?"); // 中文：全局变量初始化类型不匹配
                }
                unsigned bits = integer_type_bits(target);
                if (literal->literal_type == LITERAL_BOOL) {
                    return const_value_int(const_int_from_u64(
                        bits, literal_integer_value(literal) != 0 ? 1 : 0));
                }
                if (literal->literal_type == LITERAL_CHAR) {
                    return const_value_int(const_int_from_u64(
                        bits, literal->value.char_value));
                }
                ConstInt value = literal->integer_text
                    ? const_int_from_text(128, literal->integer_text)
                    : const_int_from_u64(64, literal_integer_value(literal));
                return const_value_int(const_int_resize(value, 128, bits, 0));
            }
            if (is_float_type(target)) {
                if (!is_float_type(literal->literal_type) &&
                    !is_integer_type(literal->literal_type)) {
                    report_error((const ASTNode *)owner,
                                 "global '%s' initializer type mismatch",
                                 owner ? owner->name : "?");
                }
                double real;
                if (is_float_type(literal->literal_type)) {
                    real = literal->value.float_value;
                } else {
                    ConstInt value = literal->integer_text
                        ? const_int_from_text(128, literal->integer_text)
                        : const_int_from_u64(64, literal_integer_value(literal));
                    real = const_int_to_double(value, 0);
                }
                if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
                    real = (double)(float)real;
                }
                return const_value_float(real);
            }
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?");
            break;
        }
        case NODE_IDENTIFIER: {
            const char *name = ((IdentifierNode *)expression)->name;
            uint64_t enum_value = 0;
            if (enum_variant_value(context, name, &enum_value)) {
                if (!is_integer_type(target)) {
                    report_error((const ASTNode *)owner,
                                 "global '%s' initializer type mismatch",
                                 owner ? owner->name : "?");
                }
                return const_value_int(const_int_from_u64(
                    integer_type_bits(target), enum_value));
            }
            VarDeclNode *constant = find_global_constant(context, name);
            if (!constant) {
                report_undefined_name(context, name, expression);
            }
            return eval_const_scalar_reference(context, constant, target, expression);
        }
        case NODE_CAST: {
            return eval_const_scalar_cast(context, (CastNode *)expression,
                                          target, owner);
        }
        case NODE_SIZEOF: {
            SizeofNode *size_expression = (SizeofNode *)expression;
            validate_var_type(context, size_expression->operand_type);
            LLVMTypeRef llvm_type =
                get_llvm_var_type(context, size_expression->operand_type);
            uint64_t size = LLVMStoreSizeOfType(
                LLVMGetModuleDataLayout(context->module), llvm_type);
            if (is_integer_type(target)) {
                return const_value_int(const_int_from_u64(
                    integer_type_bits(target), size));
            }
            if (is_float_type(target)) {
                double real = (double)size;
                if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
                    real = (double)(float)real;
                }
                return const_value_float(real);
            }
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?");
            break;
        }
        case NODE_ALIGNOF: {
            AlignofNode *align_expression = (AlignofNode *)expression;
            validate_var_type(context, align_expression->operand_type);
            uint64_t alignment = tap_type_alignment(
                context, align_expression->operand_type);
            if (is_integer_type(target)) {
                return const_value_int(const_int_from_u64(
                    integer_type_bits(target), alignment));
            }
            if (is_float_type(target)) {
                double real = (double)alignment;
                if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
                    real = (double)(float)real;
                }
                return const_value_float(real);
            }
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?");
            break;
        }
        case NODE_OFFSETOF: {
            OffsetofNode *offset_expression = (OffsetofNode *)expression;
            uint64_t offset = 0;
            tap_struct_field_offset(context, offset_expression->operand_type,
                                    offset_expression->field_name,
                                    (const ASTNode *)owner, &offset);
            if (is_integer_type(target)) {
                return const_value_int(const_int_from_u64(
                    integer_type_bits(target), offset));
            }
            if (is_float_type(target)) {
                double real = (double)offset;
                if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
                    real = (double)(float)real;
                }
                return const_value_float(real);
            }
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?");
            break;
        }
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)expression;
            int is_comparison =
                binary->op_type >= OP_EQUAL &&
                binary->op_type <= OP_GREATER_THAN_OR_EQUAL;
            int is_logical =
                binary->op_type == OP_AND || binary->op_type == OP_OR;
            if (is_comparison || is_logical) {
                if (target != LITERAL_BOOL) {
                    report_error((const ASTNode *)owner,
                                 "global '%s' initializer type mismatch",
                                 owner ? owner->name : "?"); // 中文：全局变量初始化类型不匹配
                }
                if (is_logical) {
                    ConstValue left = eval_const_scalar(context, binary->left,
                                                        LITERAL_BOOL, owner);
                    ConstValue right = eval_const_scalar(context, binary->right,
                                                         LITERAL_BOOL, owner);
                    if (left.kind != CONST_VALUE_INTEGER ||
                        right.kind != CONST_VALUE_INTEGER) {
                        report_error((const ASTNode *)binary,
                                     "logical operators require bool constants");
                    }
                    int left_bool = !const_int_is_zero(&left.integer);
                    int right_bool = !const_int_is_zero(&right.integer);
                    int result = binary->op_type == OP_AND
                        ? (left_bool && right_bool)
                        : (left_bool || right_bool);
                    return const_value_int(const_int_from_u64(1, (uint64_t)result));
                }
                VarTypeNode *left_full =
                    expression_full_type(context, binary->left);
                VarTypeNode *right_full =
                    expression_full_type(context, binary->right);
                int pointer_operand =
                    (left_full && (left_full->is_pointer ||
                                   left_full->is_function_pointer ||
                                   left_full->is_reference)) ||
                    (right_full && (right_full->is_pointer ||
                                    right_full->is_function_pointer ||
                                    right_full->is_reference));
                free_ast((ASTNode *)left_full);
                free_ast((ASTNode *)right_full);
                if (pointer_operand) {
                    report_error((const ASTNode *)binary,
                                 "pointer comparison is not supported in a constant expression");
                }
                enum LiteralType left_type =
                    expression_type(context, binary->left);
                enum LiteralType right_type =
                    expression_type(context, binary->right);
                if (left_type == LITERAL_STRING || right_type == LITERAL_STRING) {
                    report_error((const ASTNode *)binary,
                                 "String comparison is not supported in a constant expression");
                }
                int use_float = is_float_type(left_type) || is_float_type(right_type);
                enum LiteralType operand_type = use_float
                    ? common_float_type(left_type, right_type)
                    : common_integer_type(left_type, right_type);
                ConstValue left = eval_const_scalar(context, binary->left,
                                                    operand_type, owner);
                ConstValue right = eval_const_scalar(context, binary->right,
                                                     operand_type, owner);
                int comparison = 0;
                if (use_float) {
                    double l = left.real;
                    double r = right.real;
                    switch (binary->op_type) {
                        case OP_EQUAL: comparison = l == r; break;
                        case OP_NOT_EQUAL: comparison = l != r; break;
                        case OP_LESS_THAN: comparison = l < r; break;
                        case OP_GREATER_THAN: comparison = l > r; break;
                        case OP_LESS_THAN_OR_EQUAL: comparison = l <= r; break;
                        default: comparison = l >= r; break;
                    }
                } else {
                    int order = const_int_cmp(left.integer, right.integer,
                                              !is_unsigned_type(operand_type));
                    switch (binary->op_type) {
                        case OP_EQUAL: comparison = order == 0; break;
                        case OP_NOT_EQUAL: comparison = order != 0; break;
                        case OP_LESS_THAN: comparison = order < 0; break;
                        case OP_GREATER_THAN: comparison = order > 0; break;
                        case OP_LESS_THAN_OR_EQUAL: comparison = order <= 0; break;
                        default: comparison = order >= 0; break;
                    }
                }
                return const_value_int(const_int_from_u64(1, (uint64_t)comparison));
            }
            if (target == LITERAL_BOOL) {
                report_error((const ASTNode *)owner,
                             "global '%s' initializer type mismatch",
                             owner ? owner->name : "?");
            }
            if (is_float_type(target)) {
                ConstValue left = eval_const_scalar(context, binary->left,
                                                    target, owner);
                ConstValue right = eval_const_scalar(context, binary->right,
                                                     target, owner);
                double l = left.real;
                double r = right.real;
                double result;
                switch (binary->op_type) {
                    case OP_ADD: result = l + r; break;
                    case OP_SUBTRACT: result = l - r; break;
                    case OP_MULTIPLY: result = l * r; break;
                    case OP_DIVIDE: result = l / r; break;
                    case OP_MODULO: result = (double)((int64_t)l % (int64_t)r); break;
                    default:
                        report_error((const ASTNode *)binary,
                                     "unsupported operator in constant expression");
                }
                if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
                    result = (double)(float)result;
                }
                return const_value_float(result);
            }
            if (is_integer_type(target)) {
                ConstValue left = eval_const_scalar(context, binary->left,
                                                    target, owner);
                ConstValue right = eval_const_scalar(context, binary->right,
                                                     target, owner);
                if (left.kind != CONST_VALUE_INTEGER ||
                    right.kind != CONST_VALUE_INTEGER) {
                    report_error((const ASTNode *)binary,
                                 "integer constant expression has non-integer operand");
                }
                unsigned bits = integer_type_bits(target);
                int is_signed = !is_unsigned_type(target);
                ConstInt l = left.integer;
                ConstInt r = right.integer;
                ConstInt result;
                switch (binary->op_type) {
                    case OP_ADD: result = const_int_add(l, r); break;
                    case OP_SUBTRACT: result = const_int_sub(l, r); break;
                    case OP_MULTIPLY: result = const_int_mul(l, r); break;
                    case OP_DIVIDE:
                    case OP_MODULO: {
                        if (const_int_is_zero(&r)) {
                            report_error((const ASTNode *)binary,
                                         "division by zero in constant expression"); // 中文：常量表达式除以零
                        }
                        ConstInt quotient, remainder;
                        const_int_divrem(l, r, is_signed, &quotient, &remainder);
                        result = binary->op_type == OP_DIVIDE ? quotient : remainder;
                        break;
                    }
                    case OP_BITWISE_AND: result = const_int_and(l, r); break;
                    case OP_BITWISE_OR: result = const_int_or(l, r); break;
                    case OP_BITWISE_XOR: result = const_int_xor(l, r); break;
                    case OP_SHIFT_LEFT:
                    case OP_SHIFT_RIGHT: {
                        if (!const_int_is_zero(&r) &&
                            const_int_cmp_unsigned(r, const_int_from_u64(bits, bits)) >= 0) {
                            report_error((const ASTNode *)binary,
                                         "shift amount out of range in constant expression"); // 中文：常量表达式移位量越界
                        }
                        unsigned amount = (unsigned)r.word[0];
                        if (binary->op_type == OP_SHIFT_LEFT) {
                            result = const_int_shl(l, amount);
                        } else if (is_signed) {
                            result = const_int_ashr(l, amount);
                        } else {
                            result = const_int_lshr(l, amount);
                        }
                        break;
                    }
                    default:
                        report_error((const ASTNode *)binary,
                                     "unsupported operator in constant expression");
                }
                result.bits = bits;
                const_int_normalize(&result);
                return const_value_int(result);
            }
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?");
            break;
        }
        default:
            break;
    }
    report_error((const ASTNode *)expression,
                 "initializer for '%s' is not a constant expression",
                 owner ? owner->name : "?"); // 中文：初始化器不是常量表达式
}

// 编译期求值一个 String 常量表达式，返回 malloc 出来的字节缓冲（长度写入 length_out）。
//
// 字符串字面量本身是静态数据；`+` 拼接在编译期就把两段字节接起来，最后仍落成一份
// 只读静态字符串（string_constant_initializer），运行期没有额外开销。
static char *eval_const_string_data(CodeGenContext *context, ASTNode *expression,
                                    size_t *length_out, VarDeclNode *owner) {
    const char *owner_name = owner ? owner->name : "?";
    if (!expression) {
        report_error((const ASTNode *)owner,
                     "global '%s' initializer is missing", owner_name);
    }
    switch (expression->type) {
        case NODE_LITERAL: {
            LiteralNode *literal = (LiteralNode *)expression;
            if (literal->literal_type != LITERAL_STRING) {
                report_error((const ASTNode *)expression,
                             "global '%s' initializer type mismatch", owner_name);
            }
            size_t length = literal->string_length;
            char *buffer = malloc(length + 1);
            if (!buffer) {
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                exit(1);
            }
            if (length) memcpy(buffer, literal->value.string_value, length);
            buffer[length] = '\0';
            *length_out = length;
            return buffer;
        }
        case NODE_IDENTIFIER: {
            const char *name = ((IdentifierNode *)expression)->name;
            VarDeclNode *constant = find_global_constant(context, name);
            if (!constant) report_undefined_name(context, name, expression);
            if (!constant->is_const) {
                report_error((const ASTNode *)expression,
                             "cannot use mutable global '%s' in a constant expression",
                             name); // 中文：常量表达式不能引用可变全局
            }
            if (!constant->type || constant->type->type != LITERAL_STRING) {
                report_error((const ASTNode *)expression,
                             "global '%s' initializer type mismatch", owner_name);
            }
            const_eval_push(constant, expression);
            char *buffer = eval_const_string_data(
                context, constant->expression, length_out, constant);
            const_eval_pop();
            return buffer;
        }
        case NODE_CAST:
            // 只允许 String → String 原样传递，与 eval_const_string_cast 一致。
            return eval_const_string_data(
                context, ((CastNode *)expression)->expression, length_out, owner);
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)expression;
            if (binary->op_type == OP_ADD) {
                size_t left_length = 0;
                size_t right_length = 0;
                char *left = eval_const_string_data(context, binary->left,
                                                    &left_length, owner);
                char *right = eval_const_string_data(context, binary->right,
                                                     &right_length, owner);
                size_t total = left_length + right_length;
                char *buffer = malloc(total + 1);
                if (!buffer) {
                    fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                    exit(1);
                }
                if (left_length) memcpy(buffer, left, left_length);
                if (right_length) memcpy(buffer + left_length, right, right_length);
                buffer[total] = '\0';
                free(left);
                free(right);
                *length_out = total;
                return buffer;
            }
            break;
        }
        default:
            break;
    }
    report_error((const ASTNode *)expression,
                 "initializer for '%s' is not a constant expression", owner_name);
    return NULL;
}

static LLVMValueRef eval_const_expression(CodeGenContext *context,
                                          ASTNode *expression,
                                          const VarTypeNode *type,
                                          VarDeclNode *owner) {
    if (!type) {
        report_error((const ASTNode *)owner,
                     "global variable '%s' requires an explicit type",
                     owner ? owner->name : "?"); // 中文：全局变量需要显式类型
    }
    if (type->is_reference) {
        report_error((const ASTNode *)owner,
                     "global variable '%s' cannot have a reference type",
                     owner ? owner->name : "?"); // 中文：全局变量不能是借用类型
    }
    if (global_pointer_type(type) || type->type == LITERAL_C_STRING) {
        LLVMTypeRef pointer_type = type->type == LITERAL_C_STRING
            ? get_llvm_type(context, LITERAL_C_STRING)
            : get_llvm_var_type(context, type);
        if (is_null_literal(expression)) return LLVMConstNull(pointer_type);
        if (expression && expression->type == NODE_CAST) {
            return eval_const_pointer_cast(context, (CastNode *)expression,
                                           type, owner);
        }
        if (type->type == LITERAL_C_STRING && expression &&
            expression->type == NODE_LITERAL) {
            LiteralNode *literal = (LiteralNode *)expression;
            if (literal->literal_type == LITERAL_STRING) {
                return string_constant_data(context, literal->value.string_value,
                                            literal->string_length, NULL);
            }
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?");
        }
        if (expression && expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            VarDeclNode *constant = find_global_constant(context, name);
            if (constant) {
                return eval_const_reference(context, constant, type,
                                            (ASTNode *)owner);
            }
            report_undefined_name(context, name, expression);
        }
        report_error((const ASTNode *)owner,
                     "global variable '%s' initializer must be a constant pointer expression",
                     owner ? owner->name : "?"); // 中文：全局指针变量初始化必须是常量指针表达式
    }
    if (type->type == LITERAL_STRING) {
        if (expression && expression->type == NODE_LITERAL) {
            LiteralNode *literal = (LiteralNode *)expression;
            if (literal->literal_type == LITERAL_STRING) {
                return string_constant_initializer(
                    context, literal->value.string_value, literal->string_length);
            }
        }
        if (expression && expression->type == NODE_CAST) {
            CastNode *cast = (CastNode *)expression;
            VarTypeNode *inner_type = expression_full_type(context, cast->expression);
            if (inner_type && inner_type->type == LITERAL_STRING) {
                free_ast((ASTNode *)inner_type);
                return eval_const_string_cast(context, cast, type, owner);
            }
            free_ast((ASTNode *)inner_type);
        }
        if (expression && expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            VarDeclNode *constant = find_global_constant(context, name);
            if (constant) {
                return eval_const_reference(context, constant, type,
                                            (ASTNode *)owner);
            }
            report_undefined_name(context, name, expression);
        }
        // 字符串拼接：`const S: String = "a" + "b";`，两侧都可以是字面量 / 其他
        // String 常量 / 嵌套拼接，编译期拼好再落成一份静态字符串。
        if (expression && expression->type == NODE_BINARY_OP &&
            ((BinaryOpNode *)expression)->op_type == OP_ADD) {
            size_t length = 0;
            char *text = eval_const_string_data(context, expression, &length, owner);
            LLVMValueRef value = string_constant_initializer(context, text, length);
            free(text);
            return value;
        }
        report_error((const ASTNode *)owner,
                     "global '%s' initializer type mismatch",
                     owner ? owner->name : "?"); // 中文：全局变量初始化类型不匹配
    }
    if (is_scalar_var_type(type) || (type->enum_name && !type->struct_name)) {
        // 顶层初始化沿用隐式转换规则（bool 不参与数值转换、float 不能隐式变整数），
        // 内部操作数求值放宽到按目标宽度构造，由这里统一把关。
        enum LiteralType source_type = expression_type(context, expression);
        if (!scalar_types_compatible(type->type, source_type)) {
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?"); // 中文：全局变量初始化类型不匹配
        }
        ConstValue value = eval_const_scalar(context, expression, type->type, owner);
        return const_value_to_llvm(context, value, type->type);
    }
    if (type->is_array) {
        if (expression && expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            VarDeclNode *constant = find_global_constant(context, name);
            if (constant) {
                return eval_const_reference(context, constant, type,
                                            (ASTNode *)owner);
            }
            report_undefined_name(context, name, expression);
        }
        if (!expression || expression->type != NODE_ARRAY_LITERAL) {
            report_error((const ASTNode *)owner,
                         "global array '%s' must be initialized with an array literal",
                         owner ? owner->name : "?"); // 中文：全局数组必须用数组字面量初始化
        }
        ArrayLiteralNode *array = (ArrayLiteralNode *)expression;
        uint64_t count = array->is_repeat ? array->repeat_count : array->count;
        if (count != type->array_length) {
            report_error((const ASTNode *)owner,
                         "global array '%s' initializer length mismatch",
                         owner ? owner->name : "?"); // 中文：全局数组初始化长度不匹配
        }
        LLVMValueRef *values =
            count ? malloc(sizeof(LLVMValueRef) * (size_t)count) : NULL;
        if (count && !values) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        if (array->is_repeat) {
            LLVMValueRef element = eval_const_expression(
                context, array->elements, type->element_type, owner);
            for (uint64_t i = 0; i < count; i++) values[i] = element;
        } else {
            uint64_t index = 0;
            for (ASTNode *element = array->elements;
                 element && index < count; element = element->next, index++) {
                values[index] = eval_const_expression(
                    context, element, type->element_type, owner);
            }
        }
        LLVMTypeRef element_type = get_llvm_var_type(context, type->element_type);
        LLVMValueRef result = LLVMConstArray2(element_type, values, count);
        free(values);
        return result;
    }
    if (type->struct_name) {
        if (expression && expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            VarDeclNode *constant = find_global_constant(context, name);
            if (constant) {
                return eval_const_reference(context, constant, type,
                                            (ASTNode *)owner);
            }
            report_undefined_name(context, name, expression);
        }
        if (!expression || expression->type != NODE_STRUCT_LITERAL) {
            report_error((const ASTNode *)owner,
                         "global struct '%s' must be initialized with a struct literal",
                         owner ? owner->name : "?"); // 中文：全局结构体必须用结构体字面量初始化
        }
        StructLiteralNode *literal = (StructLiteralNode *)expression;
        if (strcmp(literal->struct_name, type->struct_name) != 0) {
            report_error((const ASTNode *)owner,
                         "global '%s' initializer type mismatch",
                         owner ? owner->name : "?"); // 中文：全局变量初始化类型不匹配
        }
        StructNode *struct_node = tap_find_struct(context->program, type->struct_name);
        if (!struct_node) {
            report_error((const ASTNode *)owner,
                         "undefined struct type '%s'", type->struct_name); // 中文：未定义的结构体类型
        }
        validate_struct_literal_fields(context, struct_node, literal);
        LLVMTypeRef struct_type = get_llvm_var_type(context, type);
        unsigned llvm_field_count = LLVMCountStructElementTypes(struct_type);
        LLVMValueRef *values = llvm_field_count
            ? malloc(sizeof(LLVMValueRef) * llvm_field_count) : NULL;
        if (llvm_field_count && !values) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        // 填充字段用 undef 占位；真实字段按 llvm_index 落位（可能因显式填充偏移）。
        for (unsigned i = 0; i < llvm_field_count; i++) {
            values[i] = LLVMGetUndef(LLVMStructGetTypeAtIndex(struct_type, i));
        }
        for (ASTNode *field_node = struct_node->fields;
             field_node; field_node = field_node->next) {
            StructFieldNode *field = (StructFieldNode *)field_node;
            StructInitFieldNode *init =
                find_struct_init_field(literal, field->name);
            values[field->llvm_index] = eval_const_expression(
                context, init->expression, field->field_type, owner);
        }
        // 结构体是具名类型（%Point），必须用 NamedStruct 构造；ConstStruct 产出的是
        // 匿名字面量结构体 { i32, i32 }，和具名类型不兼容。
        LLVMValueRef result = LLVMConstNamedStruct(
            struct_type, values, llvm_field_count);
        free(values);
        return result;
    }
    report_error((const ASTNode *)owner,
                 "unsupported type for global variable '%s'",
                 owner ? owner->name : "?"); // 中文：全局变量类型不支持
}

// String 目标的常量转换（目前只允许 String → String 原样传递）。
static LLVMValueRef eval_const_string_cast(CodeGenContext *context,
                                           CastNode *cast,
                                           const VarTypeNode *target_type,
                                           VarDeclNode *owner) {
    (void)target_type;
    VarTypeNode *inner_type = expression_full_type(context, cast->expression);
    LLVMValueRef value = eval_const_expression(context, cast->expression,
                                               inner_type, owner);
    free_ast((ASTNode *)inner_type);
    return value;
}

static LLVMValueRef global_initializer_value(
    CodeGenContext *context, VarDeclNode *variable, ASTNode *expression,
    const VarTypeNode *type) {
    if (!type) {
        report_error((const ASTNode *)variable,
                     "global variable '%s' requires an explicit type",
                     variable->name); // 中文：全局变量需要显式类型
    }
    if (type->is_reference) {
        report_error((const ASTNode *)variable,
                     "global variable '%s' cannot have a reference type",
                     variable->name); // 中文：全局变量不能是借用类型
    }
    return eval_const_expression(context, expression, type, variable);
}

// 为所有顶层变量生成 LLVM 全局：`const` 是只读常量，顶层 `let` 是可变全局。
static void generate_global_constants(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->constants; node; node = node->next) {
        VarDeclNode *variable = (VarDeclNode *)node;
        LLVMTypeRef llvm_type = get_llvm_var_type(context, variable->type);
        LLVMValueRef global = LLVMAddGlobal(
            context->module, llvm_type, variable->name);
        LLVMSetInitializer(global, global_initializer_value(
            context, variable, variable->expression, variable->type));
        if (variable->is_const) LLVMSetGlobalConstant(global, 1);
        LLVMSetLinkage(global, LLVMInternalLinkage);
        unsigned alignment =
            declaration_alignment(context, variable->type, variable->attributes);
        if (alignment > 1) LLVMSetAlignment(global, alignment);
        const char *section = tap_section_attribute(variable->attributes);
        set_section_name(context, global, section, 0);
        if (find_attribute(variable->attributes, "used")) {
            mark_value_used(context, global);
        }
    }
}

// 提前声明所有 LLVM 结构体类型，再填充字段类型，支持字段引用后声明的结构体。
//
// 普通结构体完全交给 LLVM 按 C ABI 排布；带 `#[packed]` / `#[align(N)]`（或字段
// 类型本身带显式对齐）的结构体在这里显式计算偏移，必要时插入 `[pad x i8]` 填充
// 字段。字段的真实 LLVM 下标记录在 StructFieldNode.llvm_index，GEP / InsertValue
// 统一按它访问，不能再用源码顺序下标。
static void declare_struct_types(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->structs; node; node = node->next) {
        StructNode *struct_node = (StructNode *)node;
        if (!LLVMGetTypeByName2(context->context, struct_node->name)) {
            LLVMStructCreateNamed(context->context, struct_node->name);
        }
    }

    LLVMTypeRef int8_type = LLVMInt8TypeInContext(context->context);

    for (ASTNode *node = program->structs; node; node = node->next) {
        StructNode *struct_node = (StructNode *)node;
        unsigned count = 0;
        for (ASTNode *field = struct_node->fields; field; field = field->next) count++;
        LLVMTypeRef *field_types = count ? malloc(sizeof(LLVMTypeRef) * count) : NULL;
        if (count && !field_types) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        unsigned index = 0;
        for (ASTNode *field = struct_node->fields; field; field = field->next, index++) {
            StructFieldNode *field_node = (StructFieldNode *)field;
            field_types[index] = get_llvm_var_type(context, field_node->field_type);
            field_node->llvm_index = index;
        }

        int packed = tap_struct_is_packed(struct_node);
        unsigned effective_alignment =
            struct_effective_alignment(context, struct_node, 0);

        // 同时算两套偏移：一套按 tap 的有效对齐（含嵌套 #[align] 结构体），一套按
        // LLVM 会自然采用的 ABI 对齐。两者一致且大小已满足有效对齐时，不插任何
        // 填充字段，保持普通结构体的 IR 完全不变。
        uint64_t offset = 0;
        uint64_t natural_offset = 0;
        unsigned natural_max_alignment = 1;
        int need_padding = 0;
        for (unsigned i = 0; i < count; i++) {
            StructFieldNode *field = NULL;
            unsigned cursor = 0;
            for (ASTNode *node_field = struct_node->fields; node_field;
                 node_field = node_field->next, cursor++) {
                if (cursor == i) {
                    field = (StructFieldNode *)node_field;
                    break;
                }
            }
            unsigned desired_alignment = packed
                ? 1 : type_effective_alignment(context, field->field_type, 0);
            if (desired_alignment < 1) desired_alignment = 1;
            if (!packed) offset = align_up_u64(offset, desired_alignment);

            unsigned natural_alignment = packed
                ? 1 : type_natural_alignment(context, field->field_type, 0);
            if (natural_alignment < 1) natural_alignment = 1;
            if (!packed) {
                natural_offset = align_up_u64(natural_offset, natural_alignment);
                if (natural_alignment > natural_max_alignment) {
                    natural_max_alignment = natural_alignment;
                }
            }
            if (offset != natural_offset) need_padding = 1;

            uint64_t field_size = type_storage_size(context, field->field_type, 0);
            offset += field_size;
            natural_offset += field_size;
        }

        uint64_t padded_size = align_up_u64(offset, effective_alignment);
        uint64_t natural_size =
            align_up_u64(natural_offset, natural_max_alignment);
        LLVMTypeRef struct_type =
            get_llvm_struct_type_by_name(context, struct_node->name);

        if (need_padding) {
            unsigned capacity = count * 2 + 1;
            LLVMTypeRef *fields = capacity
                ? malloc(sizeof(LLVMTypeRef) * capacity) : NULL;
            if (capacity && !fields) {
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                exit(1);
            }
            unsigned field_count = 0;
            uint64_t emitted = 0;
            uint64_t cursor_offset = 0;
            unsigned source_index = 0;
            for (ASTNode *field_node = struct_node->fields; field_node;
                 field_node = field_node->next, source_index++) {
                StructFieldNode *field = (StructFieldNode *)field_node;
                unsigned desired_alignment = packed
                    ? 1 : type_effective_alignment(context, field->field_type, 0);
                if (desired_alignment < 1) desired_alignment = 1;
                if (!packed) {
                    cursor_offset = align_up_u64(cursor_offset, desired_alignment);
                }
                if (cursor_offset > emitted) {
                    fields[field_count++] = LLVMArrayType2(
                        int8_type, cursor_offset - emitted);
                    emitted = cursor_offset;
                }
                field->llvm_index = field_count;
                fields[field_count++] = field_types[source_index];
                uint64_t field_size =
                    type_storage_size(context, field->field_type, 0);
                emitted += field_size;
                cursor_offset = emitted;
            }
            if (padded_size > emitted) {
                fields[field_count++] = LLVMArrayType2(
                    int8_type, padded_size - emitted);
            }
            LLVMStructSetBody(struct_type, fields, field_count, packed);
            free(fields);
        } else if (padded_size > natural_size) {
            // 只在尾部补一个填充字段，真实字段下标不变。
            LLVMTypeRef *fields = malloc(sizeof(LLVMTypeRef) * (count + 1));
            if (!fields) {
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                exit(1);
            }
            for (unsigned i = 0; i < count; i++) fields[i] = field_types[i];
            fields[count] = LLVMArrayType2(int8_type, padded_size - natural_size);
            LLVMStructSetBody(struct_type, fields, count + 1, packed);
            free(fields);
        } else {
            LLVMStructSetBody(struct_type, field_types, count, packed);
        }
        free(field_types);
    }
}

// 生成包装入口 main，初始化运行时参数后调用用户 main。
static void generate_entry_point(CodeGenContext *context, FunctionNode *user_main) {
    if (!user_main) return;

    if (function_param_count(user_main) != 0) {
        report_error((const ASTNode *)user_main, "main function cannot declare parameters; use std.env.args() instead"); // 中文：main 不能声明参数，请使用 std.env.args()
    }
    if (user_main->return_type && user_main->return_type->is_array) {
        report_error((const ASTNode *)user_main, "main function cannot return an array"); // 中文：main 不能返回数组
    }
    if (user_main->return_type && user_main->return_type->struct_name) {
        report_error((const ASTNode *)user_main, "main function cannot return a struct"); // 中文：main 不能返回结构体
    }

    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);
    LLVMTypeRef char_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(context->context), 0);
    LLVMTypeRef argv_type = LLVMPointerType(char_ptr_type, 0);
    LLVMTypeRef init_args_params[2] = {int32_type, argv_type};
    LLVMTypeRef init_args_type = LLVMFunctionType(
        LLVMVoidTypeInContext(context->context), init_args_params, 2, 0);
    LLVMValueRef init_args = LLVMGetNamedFunction(context->module, "__tap_init_args");
    if (!init_args) {
        init_args = LLVMAddFunction(context->module, "__tap_init_args", init_args_type);
    }

    LLVMTypeRef main_params[2] = {int32_type, argv_type};
    LLVMTypeRef main_type = LLVMFunctionType(int32_type, main_params, 2, 0);
    LLVMValueRef main_function = LLVMAddFunction(context->module, "main", main_type);
    // 包装用的 `main` 没有 tap 源码位置，但调试时最自然的动作是 `break main`，
    // 所以给它挂一个指向用户 `main` 那一行的 DISubprogram —— 断下来停在这里，
    // 再 step 就进 `__tap_user_main`。
    if (context->debug_info) {
        debug_info_begin_function(context, main_function, "main",
                                  user_main->filename, (unsigned)user_main->line, 0);
    }
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(
        context->context, main_function, "entry");
    LLVMPositionBuilderAtEnd(context->builder, entry);
    if (context->debug_info) {
        debug_set_location_at(context, (unsigned)user_main->line, (unsigned)user_main->column);
    }

    LLVMValueRef init_args_values[2] = {
        LLVMGetParam(main_function, 0),
        LLVMGetParam(main_function, 1)
    };
    LLVMBuildCall2(context->builder, init_args_type, init_args,
                   init_args_values, 2, "");

    // // 把控制台切到 UTF-8 代码页，否则 Windows 下程序输出的中文会乱码。
    // LLVMTypeRef init_console_type = LLVMFunctionType(
    //     LLVMVoidTypeInContext(context->context), NULL, 0, 0);
    // LLVMValueRef init_console = LLVMGetNamedFunction(
    //     context->module, "__tap_init_console");
    // if (!init_console) {
    //     init_console = LLVMAddFunction(
    //         context->module, "__tap_init_console", init_console_type);
    // }
    // LLVMBuildCall2(context->builder, init_console_type, init_console,
    //                NULL, 0, "");

    LLVMValueRef user_main_function = LLVMGetNamedFunction(
        context->module, llvm_function_name(user_main));
    LLVMTypeRef user_main_type = LLVMGlobalGetValueType(user_main_function);

    // 无返回值 main（省略 `: T`）：调用结果没有值可命名，固定以 0 退出。
    enum LiteralType return_type = function_return_type(user_main);
    if (return_type == LITERAL_VOID) {
        LLVMBuildCall2(context->builder, user_main_type, user_main_function,
                       NULL, 0, "");
        LLVMBuildRet(context->builder, LLVMConstInt(int32_type, 0, 0));
        return;
    }

    LLVMValueRef result = LLVMBuildCall2(
        context->builder, user_main_type, user_main_function, NULL, 0,
        "user_main_result");

    if (is_integer_type(return_type)) {
        result = cast_integer(context, result, return_type, LITERAL_I32);
        LLVMBuildRet(context->builder, result);
    } else {
        LLVMBuildRet(context->builder, LLVMConstInt(int32_type, 0, 0));
    }
}

// 生成整个程序的 LLVM IR。
void generate_code(CodeGenContext *context, ProgramNode *program) {
    context->program = program;
    // 调试信息要在生成任何指令之前建好：DICompileUnit 是后续所有 DISubprogram 的父节点。
    if (context->debug_info) debug_info_initialize(context);
    FunctionNode *user_main = find_user_main(program);
    // 结构性问题（重复声明、未定义类型、缺返回值）全是纯 AST 检查，报完能继续查下一条。
    // 但报过之后 AST 已经不可信，IR 生成一律不做 —— 直接收工，让 main 退出 1。
    validate_user_types(context, program);
    if (context->errors_reported > 0) return;
    // 返回值形状与类型无关，放在短路之后单独跑：这样「函数缺返回值」和
    // 「let 初始化类型不匹配」能在同一轮里一起报出来。
    validate_return_shapes(context, program);
    declare_struct_types(context, program);

    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);
    LLVMTypeRef char_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(context->context), 0);
    context->printf_type = LLVMFunctionType(int32_type, &char_ptr_type, 1, 1);
    context->printf_func = LLVMAddFunction(context->module, "printf", context->printf_type);
    // 越界和 assert 失败都要「打印后以状态 1 终止」。这里刻意声明 Runtime 的
    // __tap_exit，而不是 libc 的 exit：libc 的 exit 会占住 LLVM 模块里的 `exit`
    // 符号，而 Prelude 正好有个同名函数 `exit`。两者类型不同（void(i32) 对
    // i32(i32)），LLVM 会把后者改名成 `exit.1`，函数体还会被生成到先注册的那个
    // void 函数里，直接触发 IR 校验失败。
    context->exit_type = LLVMFunctionType(int32_type, &int32_type, 1, 0);
    context->exit_func = LLVMAddFunction(context->module, "__tap_exit", context->exit_type);

    generate_global_constants(context, program);

    // 先建变参转发映射：print 这类函数要在注册和生成函数体之前就被识别出来，
    // 它们不生成 LLVM 函数，调用点会直接落到目标函数上。
    collect_variadic_forwards(context);

    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        // 变参转发函数没有自己的 LLVM 符号，调用点已经改写成目标函数。
        if (find_variadic_forward(context, function->name)) continue;
        const char *name = llvm_function_name(function);
        LLVMTypeRef function_type = create_function_type(context, function);
        // 同一个 LLVM 符号可能已经被内建声明占用：codegen 为 print 的自动格式预先声明了
        // 变参 printf；用户自己写 `extern fn printf(...)`（签名一致）时也会走到这里。
        // 类型相同时复用那份声明，否则 LLVM 会把后注册的改名成 `printf.1`，
        // 模块里就多出一份指向同一符号的声明。
        LLVMValueRef llvm_function = LLVMGetNamedFunction(context->module, name);
        if (!llvm_function || LLVMGlobalGetValueType(llvm_function) != function_type) {
            llvm_function = LLVMAddFunction(context->module, name, function_type);
        }
        // -mgeneral-regs-only：给函数打上 target-features，优化管线与代码生成
        // 都不使用 XMM/x87（内核中断入口不保存 SSE 状态）。
        if (context->general_regs_only) {
            const char *features = general_regs_features(context, context->target_triple);
            if (features[0]) {
                LLVMAddTargetDependentFunctionAttr(llvm_function, "target-features", features);
                LLVMAddTargetDependentFunctionAttr(llvm_function, "min-legal-vector-width", "0");
            }
        }
        // 可执行产物只暴露 main；GlobalDCE 可能移除所有不可达 helper。
        // --freestanding 没有包装 main，用户函数就是链接器要取的入口/根，保持外部链接。
        if (!function->is_extern && !context->freestanding) {
            LLVMSetLinkage(llvm_function, LLVMInternalLinkage);
        }
        if (!function->is_extern) {
            const char *section = tap_section_attribute(function->attributes);
            set_section_name(context, llvm_function, section, 1);
            if (find_attribute(function->attributes, "used")) {
                mark_value_used(context, llvm_function);
            }
        }
    }

    // --freestanding 不生成包装 main：不要求用户定义 main，也不调用 __tap_init_args。
    if (!context->freestanding) {
        generate_entry_point(context, user_main);
    }

    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        // 运行时函数已有原生实现，不需要生成 LLVM 函数体；变参转发函数同理，
        // 它没有自己的 LLVM 符号，调用点已经在 generate_function_call 里改写掉了。
        if (function->is_extern) continue;
        if (find_variadic_forward(context, function->name)) continue;
        LLVMValueRef llvm_function = LLVMGetNamedFunction(
            context->module, llvm_function_name(function));
        if (context->no_red_zone) {
            // 红区是 rsp 下方 128 字节的叶子函数临时区；内核中断会往同一栈上压帧，
            // 必须让后端完全不使用红区。
            unsigned kind = LLVMGetEnumAttributeKindForName("noredzone", 9);
            if (kind != 0) {
                LLVMAddAttributeAtIndex(
                    llvm_function, LLVMAttributeFunctionIndex,
                    LLVMCreateEnumAttribute(context->context, kind, 0));
            }
        }

        free_symbols(context->symbols);
        context->symbols = NULL;
        context->current_return_type = function_return_type(function);
        context->current_return_var_type = function_return_var_type(function);
        // 毒化状态按函数隔离：上一个函数的类型错误不该让这个函数一条都不查。
        context->poisoned = 0;

        debug_info_begin_function(context, llvm_function, function->name,
                                  function->filename, (unsigned)function->line,
                                  1 /* 内部链接，都是 IsLocalToUnit */);

        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context->context, llvm_function, "entry");
        LLVMPositionBuilderAtEnd(context->builder, entry);
        if (context->debug_info) {
            debug_set_location_at(context, (unsigned)function->line,
                                  (unsigned)function->column);
        }

        ASTNode *param = function->params;
        unsigned param_index = 0;
        while (param) {
            IdentifierNode *identifier = (IdentifierNode *)param;
            enum LiteralType type = function_param_type(function, param_index);
            const VarTypeNode *var_type = function_param_var_type(function, param_index);
            LLVMValueRef storage = create_entry_alloca(
                context,
                var_type
                    ? get_llvm_var_type(context, var_type)
                    : get_llvm_type(context, type),
                identifier->name);
            LLVMValueRef value = LLVMGetParam(llvm_function, param_index);
            LLVMSetValueName2(value, identifier->name, strlen(identifier->name));
            LLVMBuildStore(context->builder, value, storage);
            // 形参是这个函数自己的一份拷贝：调用方（或返回值）的那份引用不归它，必须 retain。
            emit_retain_slot(context, storage,
                             var_type ? var_type
                                      : (type == LITERAL_STRING
                                         ? context->string_type_node : NULL));
            if (var_type) {
                insert_typed_symbol(context, identifier->name, storage, var_type, 0);
            } else {
                insert_symbol(context, identifier->name, storage, type, 0);
            }
            // 析构函数按值收的首参就是被释放的对象本身：它不归形参所有，退出时也不再析构。
            int drop_glue_receiver =
                param_index == 0 && function_is_drop_glue(function);
            context->symbols->owns_value = drop_glue_receiver ? 0 : 1;
            param = param->next;
            param_index++;
        }

        generate_statement_list(context, function->body);
        LLVMBasicBlockRef current = LLVMGetInsertBlock(context->builder);
        if (current && !LLVMGetBasicBlockTerminator(current)) {
            emit_function_exit_cleanup(context, NULL, 0, 0);
            // 无返回值函数落到末尾就是 `ret void`；有返回值函数补一个零值返回，
            // 保持 `fn main(): i32 { ... }` 这类「所有路径都 return」的宽松语义。
            if (context->current_return_type == LITERAL_VOID &&
                context->current_return_var_type == NULL) {
                LLVMBuildRetVoid(context->builder);
            } else {
                LLVMBuildRet(context->builder,
                             zero_var_value(context, context->current_return_var_type,
                                            context->current_return_type));
            }
        }
    }

    // 所有函数体生成完之后再收尾：先落 @llvm.used（此时局部静态和函数都已创建），
    // 再让 DIBuilder 解析前向引用。
    finalize_used_values(context);
    debug_info_finalize(context);

    // 逐函数校验：LLVM 的模块校验错误只有 IR 片段，既没有函数名也没有源码位置。
    // 先按函数定位，报错就能落到出问题函数的声明行上；模块级问题再交给下面的整体校验。
    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        if (function->is_extern) continue;
        if (find_variadic_forward(context, function->name)) continue;
        LLVMValueRef llvm_function = LLVMGetNamedFunction(
            context->module, llvm_function_name(function));
        if (!llvm_function) continue;
        if (LLVMVerifyFunction(llvm_function, LLVMReturnStatusAction) != 0) {
            report_error_at(function->filename, function->line, function->column,
                            "LLVM IR verification failed in function '%s'",
                            function_display_name(function)); // 中文：LLVM IR 验证失败
        }
    }

    char *error = NULL;
    if (LLVMVerifyModule(context->module, LLVMReturnStatusAction, &error) != 0) {
        // 走统一诊断出口：以前这里是裸 fprintf，报错不带文件/行号，格式也和别处不一致。
        // 走到这里说明失败不在某个函数体里，拿不到具体节点，位置参数只能传 NULL。
        report_error(NULL, "LLVM IR verification failed: %s", error); // 中文：LLVM IR 验证失败
    }

    // 完整生成和校验之后再跑 DCE / 优化，确保不可达代码中的错误仍能报告。
    eliminate_unreachable_functions(context);

    const char *stats = getenv("TAP_SEMA_STATS");
    if (stats && stats[0] != '\0') {
        unsigned total = type_cache_hits + type_cache_misses;
        fprintf(stderr, "codegen: %u/%u type queries served from cache (%.0f%%)\n",
                type_cache_hits, total,
                total ? (100.0 * (double)type_cache_hits / (double)total) : 100.0);
    }
}

// 懒初始化 JIT 执行引擎。
static int initialize_execution_engine(CodeGenContext *context) {
    char *error = NULL;
    if (LLVMCreateExecutionEngineForModule(&context->engine, context->module, &error) != 0) {
        fprintf(stderr, "failed to create execution engine: %s\n", error); // 中文：创建执行引擎失败
        LLVMDisposeMessage(error);
        return -1;
    }
    return 0;
}

// 释放代码生成上下文及其 LLVM 资源。
void free_codegen_context(CodeGenContext *context) {
    if (!context) return;
    free_symbols(context->symbols);
    while (context->pending_owned) {
        PendingOwned *next = context->pending_owned->next;
        free_pending_owned(context->pending_owned);
        context->pending_owned = next;
    }
    free_ast((ASTNode *)context->string_type_node);
    // DIBuilder 引用着 module，要在释放 module 之前销毁。
    debug_info_dispose(context);
    if (context->builder) LLVMDisposeBuilder(context->builder);
    if (context->engine) {
        LLVMDisposeExecutionEngine(context->engine);
    } else if (context->module) {
        LLVMDisposeModule(context->module);
    }
    if (context->context) LLVMContextDispose(context->context);
    free(context->source_file);
    free(context->target_triple);
    free(context->used_values);
    free(context);
}

// 使用 JIT 执行指定函数并返回整数结果。
int execute_code(CodeGenContext *context, const char *function_name) {
    if (initialize_execution_engine(context) != 0) return -1;
    LLVMValueRef function = LLVMGetNamedFunction(context->module, function_name);
    if (!function) {
        fprintf(stderr, "function not found: %s\n", function_name); // 中文：未找到函数
        return -1;
    }
    LLVMGenericValueRef result_ref = LLVMRunFunction(context->engine, function, 0, NULL);
    int result = result_ref ? (int)LLVMGenericValueToInt(result_ref, 0) : 0;
    if (result_ref) LLVMDisposeGenericValue(result_ref);
    return result;
}

// 将当前 LLVM 模块写出为 IR 文本文件。
int write_ir_to_file(CodeGenContext *context, const char *filename) {
    char *error = NULL;
    if (LLVMPrintModuleToFile(context->module, filename, &error) != 0) {
        fprintf(stderr, "failed to write IR file: %s\n", error); // 中文：写入 IR 文件失败
        LLVMDisposeMessage(error);
        return -1;
    }
    return 0;
}

// 按指定目标三元组输出目标文件。
static int write_object_for_triple(
    CodeGenContext *context, const char *filename,
    const char *target_triple_override, const char *output_kind,
    LLVMRelocMode reloc, LLVMCodeModel code_model) {
    initialize_all_targets();

    char *error = NULL;
    LLVMTargetRef target = NULL;
    char *target_triple = target_triple_override
        ? strdup(target_triple_override)
        : LLVMGetDefaultTargetTriple();
    if (!target_triple) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return -1;
    }
    if (LLVMGetTargetFromTriple(target_triple, &target, &error) != 0) {
        fprintf(stderr, "failed to get target machine: %s\n", error); // 中文：获取目标机器失败
        if (error) LLVMDisposeMessage(error);
        if (target_triple_override) {
            free(target_triple);
        } else {
            LLVMDisposeMessage(target_triple);
        }
        return -1;
    }

    LLVMTargetMachineRef target_machine = LLVMCreateTargetMachine(
        target, target_triple, "",
        general_regs_features(context, target_triple),
        LLVMCodeGenLevelDefault, reloc, code_model);
    if (!target_machine) {
        fprintf(stderr, "failed to create target machine\n"); // 中文：创建目标机器失败
        if (target_triple_override) {
            free(target_triple);
        } else {
            LLVMDisposeMessage(target_triple);
        }
        return -1;
    }

    LLVMSetTarget(context->module, target_triple);
    LLVMTargetDataRef target_data = LLVMCreateTargetDataLayout(target_machine);
    char *data_layout = LLVMCopyStringRepOfTargetData(target_data);
    LLVMSetDataLayout(context->module, data_layout);

    char *output_path = strdup(filename);
    if (!output_path) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        LLVMDisposeMessage(data_layout);
        LLVMDisposeTargetData(target_data);
        LLVMDisposeTargetMachine(target_machine);
        if (target_triple_override) {
            free(target_triple);
        } else {
            LLVMDisposeMessage(target_triple);
        }
        return -1;
    }

    int result = LLVMTargetMachineEmitToFile(
        target_machine, context->module, output_path, LLVMObjectFile, &error);
    if (result != 0) {
        fprintf(stderr, "failed to write %s file: %s\n", output_kind, error); // 中文：写入输出文件失败
        if (error) LLVMDisposeMessage(error);
        result = -1;
    } else {
        result = 0;
    }

    free(output_path);
    LLVMDisposeMessage(data_layout);
    LLVMDisposeTargetData(target_data);
    LLVMDisposeTargetMachine(target_machine);
    if (target_triple_override) {
        free(target_triple);
    } else {
        LLVMDisposeMessage(target_triple);
    }
    return result;
}

// 使用上下文配置的目标输出目标文件（未指定 --target 时即宿主目标）。
int write_object_to_file(CodeGenContext *context, const char *filename) {
    return write_object_for_triple(context, filename, context->target_triple, "object",
                                   context->reloc, context->code_model);
}

// 使用 wasm32 目标输出 WebAssembly 对象文件。
int write_wasm_to_file(CodeGenContext *context, const char *filename) {
    return write_object_for_triple(
        context, filename, "wasm32-unknown-unknown", "WebAssembly",
        LLVMRelocPIC, LLVMCodeModelDefault);
}
