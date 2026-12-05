#include "codegen.h"
#include "format.h"
#include "string_methods.h"
#include "helpers.h"
#include "types.h"

#include <limits.h>
#include <stdlib.h>

// 返回未显式标注整数时使用的默认整数类型。
static enum LiteralType default_integer_type(void) {
    return LITERAL_I32;
}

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
static void codegen_error(CodeGenContext *context, const ASTNode *node,
                          const char *format, ...) {
    context->poisoned = 1;
    context->errors_reported++;
    va_list arguments;
    va_start(arguments, format);
    vreport_error_soft(node, format, arguments);
    va_end(arguments);
}

// 位置版本：调用点的位置记在 FunctionCallNode 的 filename/line/column 上，
// 不一定等于节点自身的 loc（合成的调用节点没有 loc）。
static void codegen_error_at(CodeGenContext *context, const char *filename,
                             int line, int column, const char *format, ...) {
    context->poisoned = 1;
    context->errors_reported++;
    va_list arguments;
    va_start(arguments, format);
    vreport_error_at_soft(filename, line, column, format, arguments);
    va_end(arguments);
}

// 整份程序里是否报过类型错误。
int codegen_had_error(const CodeGenContext *context) {
    return context && context->errors_reported > 0;
}

// 判断字面量类型是否按整数类型处理。
static int is_integer_type(enum LiteralType type) {
    switch (type) {
        case LITERAL_INT:
        case LITERAL_UINT:
        case LITERAL_I8:
        case LITERAL_U8:
        case LITERAL_I16:
        case LITERAL_U16:
        case LITERAL_I32:
        case LITERAL_U32:
        case LITERAL_I64:
        case LITERAL_U64:
        case LITERAL_I128:
        case LITERAL_U128:
        case LITERAL_BOOL:
        case LITERAL_CHAR:
            return 1;
        default:
            return 0;
    }
}

// 判断整数类型是否按无符号规则处理。
static int is_unsigned_type(enum LiteralType type) {
    switch (type) {
        case LITERAL_UINT:
        case LITERAL_U8:
        case LITERAL_U16:
        case LITERAL_U32:
        case LITERAL_U64:
        case LITERAL_U128:
        case LITERAL_BOOL:
        case LITERAL_CHAR:
            return 1;
        default:
            return 0;
    }
}

// 判断是否为浮点类型，用于浮点常量和浮点类型转换。
static int is_float_type(enum LiteralType type) {
    return type == LITERAL_FLOAT || type == LITERAL_F32 || type == LITERAL_F64;
}

// 判断标量类型之间是否允许隐式转换：整数之间、浮点之间互相兼容，另外允许 int -> float。
// bool 虽然按整数处理，但不参与隐式数值转换，避免 `let f: f64 = true;` 这类写法通过。
static int scalar_types_compatible(enum LiteralType target, enum LiteralType source) {
    if (target == source) return 1;
    // String 的缓冲区保留尾部 NUL，可以在 C ABI 参数位置借出 data 指针。
    // 反向转换需要扫描长度，只允许显式 `as String`。
    if (target == LITERAL_C_STRING && source == LITERAL_STRING) return 1;
    // char 是独立的 Unicode 码点类型，只允许通过显式转换参与数值运算。
    if (target == LITERAL_CHAR || source == LITERAL_CHAR) return 0;
    // bool 只和 bool 兼容（上面那行已放行）。这一条必须排在整数/浮点判断**之前**：
    // `is_integer_type` 把 LITERAL_BOOL 也算作整数，否则 `let x: i32 = true` 和
    // `let b: bool = 1` 都会溜过去。
    if (target == LITERAL_BOOL || source == LITERAL_BOOL) return 0;
    if (is_integer_type(target) && is_integer_type(source)) return 1;
    if (is_float_type(target) && is_float_type(source)) return 1;
    if (is_float_type(target) && is_integer_type(source)) return 1;
    return 0;
}

// 计算两个浮点操作数共同提升后的类型；任一侧为 f64 时整体提升到 f64。
static enum LiteralType common_float_type(enum LiteralType left, enum LiteralType right) {
    if (left == LITERAL_F64 || right == LITERAL_F64) return LITERAL_F64;
    return LITERAL_F32;
}

static LLVMTypeRef get_llvm_var_type(CodeGenContext *context, const VarTypeNode *type);
static LLVMTypeRef get_llvm_struct_type_by_name(CodeGenContext *context, const char *name);

// ---- 字符串引用计数的插桩入口（实现见 call_runtime_function 之后）----
// 类型里是否含 String：决定要不要生成 retain / release 调用。
static int type_contains_string(CodeGenContext *context, const VarTypeNode *type);
// 对 SSA 值（String 或含 String 的聚合）递归 retain / release 一次。
static void emit_retain_value(CodeGenContext *context, LLVMValueRef value,
                              const VarTypeNode *type);
static void emit_release_value(CodeGenContext *context, LLVMValueRef value,
                               const VarTypeNode *type);
// 对存储位置上的值 retain 一次（读出来，按类型递归）。
static void emit_retain_slot(CodeGenContext *context, LLVMValueRef address,
                             const VarTypeNode *type);
// 作用域退出时释放存储位置上的资源：String 引用计数 + owned 结构体的析构调用。
static void emit_drop_slot(CodeGenContext *context, LLVMValueRef address,
                           const VarTypeNode *type);
// 同上，但 skip_owned 时跳过类型自己的析构函数（owned 部分已经搬走，只剩 String 引用），
// moved_fields 非空时按字段下标跳过已经搬走的顶层字段（见 Symbol.moved_fields）。
static void emit_drop_slot_ex(CodeGenContext *context, LLVMValueRef address,
                              const VarTypeNode *type, int skip_owned,
                              const unsigned char *moved_fields);
// 这个类型离开作用域时是否有东西要还（含嵌套字段）。
static int type_is_droppable(CodeGenContext *context, const VarTypeNode *type);
// 调用完类型自己的析构函数之后，补一次字段里 String 引用的 release。
static void emit_release_string_fields(CodeGenContext *context,
                                       LLVMValueRef address,
                                       const VarTypeNode *type);
// 按名字查枚举变体（定义在后部：载荷析构要用）。
static EnumVariantNode *find_enum_variant(EnumNode *enumeration,
                                          const char *variant_name);
// 记录「这个表达式把一个 owned 变量的值搬走了」（按值传参 / 赋值 / 返回值 / 字面量字段）。
static int note_expression_moved(CodeGenContext *context, ASTNode *expression,
                                 const VarTypeNode *target_type);
// 登记 / 清算当前语句里新产生的 owned 值。
static void note_owned_temporary(CodeGenContext *context, LLVMValueRef value,
                                 const VarTypeNode *type);
// 把某个临时值从清单里摘出来：它的那份 +1 引用被存储位置接管了。
static int take_pending_owned(CodeGenContext *context, LLVMValueRef value);
// 函数退出前的收尾：返回值拿一份给调用者、清掉临时值、释放所有活跃局部变量。
static void emit_function_exit_cleanup(CodeGenContext *context,
                                       LLVMValueRef return_value, int has_value,
                                       int transferred);
static void flush_owned_temporaries(CodeGenContext *context);

// 定义在文件后部：drop glue 要用它取已注册函数的 LLVM 类型。
static LLVMTypeRef create_function_type(CodeGenContext *context, FunctionNode *function);

// String 的稳定值表示：UTF-8 数据指针 + 不含尾部 NUL 的字节长度。
// 缓冲区目前仍保留尾部 NUL，供 printf、文件路径等 C API 兼容使用。
static LLVMTypeRef get_llvm_string_type(CodeGenContext *context) {
    LLVMTypeRef fields[2] = {
        LLVMPointerType(LLVMInt8TypeInContext(context->context), 0),
        LLVMInt64TypeInContext(context->context)
    };
    return LLVMStructTypeInContext(context->context, fields, 2, 0);
}

// 按 ABI 字段下标组装 String：第 0 项是 data，第 1 项是 length。
static LLVMValueRef string_value(
    CodeGenContext *context, LLVMValueRef data, LLVMValueRef length,
    const char *name) {
    LLVMValueRef value = LLVMGetUndef(get_llvm_string_type(context));
    value = LLVMBuildInsertValue(context->builder, value, data, 0, name);
    return LLVMBuildInsertValue(context->builder, value, length, 1, name);
}

// 生成字符串常量的字节数组（显式长度 + 尾部 NUL）并返回首元素指针。
// 定义在文件后半段，这里先声明 —— 字符串字面量表达式要用它。
static LLVMValueRef string_constant_data(
    CodeGenContext *context, const char *text, size_t length, size_t *length_out);

// String 隐式传给 c_string 时只借出第 0 项 data，不分配也不复制。
static LLVMValueRef string_data(
    CodeGenContext *context, LLVMValueRef value, const char *name) {
    return LLVMBuildExtractValue(context->builder, value, 0, name);
}

// `.len()` 直接读取第 1 项，因此不需要生成扫描字符串的循环。
static LLVMValueRef string_length(
    CodeGenContext *context, LLVMValueRef value, const char *name) {
    return LLVMBuildExtractValue(context->builder, value, 1, name);
}

// 显式转换只接受标量类型；数组、指针、函数指针、结构体和枚举不能用 `as` 直接转换。
static int is_scalar_var_type(const VarTypeNode *type) {
    return type && !type->is_array && !type->is_pointer &&
           !type->is_function_pointer &&
           !type->struct_name && !type->enum_name && !type->type_arguments;
}

// 判断表达式是不是 null 字面量。
//
// null 没有自己的类型：它只能出现在能确定 *T 目标类型的位置（`let p: *T = null`、
// `p == null`、作为 *T 实参）。凡是能确定目标类型的地方都要特判它，其余位置一律
// 报错，而不是猜一个类型 —— 猜错就是静默的坏值。
static int is_null_literal(ASTNode *expression) {
    return expression && expression->type == NODE_LITERAL &&
           ((LiteralNode *)expression)->literal_type == LITERAL_NULL;
}

// 下标是不是字面量 0。`&T`（T 不是数组）只允许写 0，见 generate_index_address。
static int is_literal_zero(ASTNode *expression) {
    if (!expression || expression->type != NODE_LITERAL) return 0;
    LiteralNode *literal = (LiteralNode *)expression;
    return literal->literal_type >= LITERAL_INT &&
           literal->literal_type <= LITERAL_U128 &&
           literal->value.int_value == 0;
}

static const char *literal_type_name(enum LiteralType type) {
    switch (type) {
        case LITERAL_INT: return "int";
        case LITERAL_UINT: return "uint";
        case LITERAL_I8: return "i8";
        case LITERAL_U8: return "u8";
        case LITERAL_I16: return "i16";
        case LITERAL_U16: return "u16";
        case LITERAL_I32: return "i32";
        case LITERAL_U32: return "u32";
        case LITERAL_I64: return "i64";
        case LITERAL_U64: return "u64";
        case LITERAL_I128: return "i128";
        case LITERAL_U128: return "u128";
        case LITERAL_FLOAT: return "float";
        case LITERAL_F32: return "f32";
        case LITERAL_F64: return "f64";
        case LITERAL_STRING: return "String";
        case LITERAL_C_STRING: return "c_string";
        case LITERAL_BOOL: return "bool";
        case LITERAL_CHAR: return "char";
        default: return "unknown";
    }
}

// 剥掉模块前缀（`__tap_module_N.`），留下源语言里的名字。定义在文件后部。
static const char *function_base_name(const char *name);

// 诊断里显示的函数名，优先用改名前的原名。定义在文件后部。
static const char *function_display_name(const FunctionNode *function);

// 把类型渲染成源码里能写出来的样子，供诊断消息使用。
//
// 诊断要说「你这个值的类型是 X」，而 X 必须和用户写的一致 —— 直接打
// `literal_type_name` 会把 `*P` 说成 `int`、把 `[i32; 3]` 说成 `i32`。这里只覆盖
// 诊断里真会出现的形态，认不出的回落到 "?"：宁可少说，也不猜一个错的名字。
static void describe_var_type(const VarTypeNode *type, char *buffer, size_t size) {
    if (!buffer || size == 0) return;
    if (!type) {
        snprintf(buffer, size, "?");
        return;
    }
    // 具名类型优先：泛型实参不展开（`Box<i32>` 打成 `Box`），诊断里够用。
    // 名字要剥掉模块前缀 —— 跨模块的结构体内部名是 `__tap_module_0.Circle`，
    // 直接打出来用户根本对不上自己写的 `Circle`。
    if (type->struct_name) {
        snprintf(buffer, size, "%s", function_base_name(type->struct_name));
        return;
    }
    if (type->enum_name) {
        snprintf(buffer, size, "%s", function_base_name(type->enum_name));
        return;
    }
    if (type->is_function_pointer) {
        snprintf(buffer, size, "fn pointer");
        return;
    }
    if (type->is_array && type->element_type) {
        char element[128];
        describe_var_type(type->element_type, element, sizeof(element));
        snprintf(buffer, size, "[%s; %llu]", element,
                 (unsigned long long)type->array_length);
        return;
    }
    if (type->is_pointer && type->element_type) {
        char element[128];
        describe_var_type(type->element_type, element, sizeof(element));
        if (type->is_reference) {
            snprintf(buffer, size, "&%s%s",
                     type->reference_mutable ? "mut " : "", element);
        } else {
            snprintf(buffer, size, "*%s", element);
        }
        return;
    }
    snprintf(buffer, size, "%s", literal_type_name(type->type));
}

// 返回整数类型对应的位宽。
static unsigned integer_type_bits(enum LiteralType type) {
    switch (type) {
        case LITERAL_BOOL: return 1;
        case LITERAL_I8:
        case LITERAL_U8: return 8;
        case LITERAL_I16:
        case LITERAL_U16: return 16;
        case LITERAL_I32:
        case LITERAL_U32: return 32;
        case LITERAL_I64:
        case LITERAL_U64: return 64;
        case LITERAL_I128:
        case LITERAL_U128: return 128;
        case LITERAL_CHAR: return 32;
        case LITERAL_INT:
        case LITERAL_UINT: return (unsigned)(sizeof(void *) * CHAR_BIT);
        default: return 0;
    }
}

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
static enum LiteralType common_integer_type(enum LiteralType left, enum LiteralType right) {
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

// 将源语言标量类型降低为 LLVM 类型。
static LLVMTypeRef get_llvm_type(CodeGenContext *context, enum LiteralType type) {
    if (is_integer_type(type)) {
        return LLVMIntTypeInContext(context->context, integer_type_bits(type));
    }

    switch (type) {
        case LITERAL_FLOAT:
        case LITERAL_F32:
            return LLVMFloatTypeInContext(context->context);
        case LITERAL_F64:
            return LLVMDoubleTypeInContext(context->context);
        case LITERAL_STRING:
            return get_llvm_string_type(context);
        case LITERAL_C_STRING:
            // c_string 保持原来的 C 字符串 ABI：单个零结尾字节指针。
            return LLVMPointerType(LLVMInt8TypeInContext(context->context), 0);
        case LITERAL_VOID:
            // 只在函数签名里出现（返回位置）。任何拿它当值用的路径都会先报错，
            // 走不到这里生成存储。
            return LLVMVoidTypeInContext(context->context);
        default:
            fprintf(stderr, "unsupported type: %d\n", type); // 中文：不支持的类型
            return NULL;
    }
}

// 递归地将标量、结构体和多维数组类型降低为 LLVM 类型。
// 函数指针的 LLVM 函数类型（不含外面那层指针）。
//
// 单独抽出来是因为 LLVM 21 的指针是 opaque 的：拿到 `ptr` 之后没法再问它「指向
// 什么函数类型」，间接调用必须重新按 VarTypeNode 拼一次签名。
static LLVMTypeRef llvm_function_pointer_signature(
    CodeGenContext *context, const VarTypeNode *type) {
    unsigned count = 0;
    for (ASTNode *parameter = type->parameter_types; parameter;
         parameter = parameter->next) count++;

    LLVMTypeRef *parameter_types = count
        ? malloc(sizeof(LLVMTypeRef) * count) : NULL;
    if (count && !parameter_types) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    unsigned index = 0;
    for (ASTNode *parameter = type->parameter_types; parameter;
         parameter = parameter->next) {
        parameter_types[index++] =
            get_llvm_var_type(context, (VarTypeNode *)parameter);
    }

    // 没写返回类型的函数指针就是 void，和省略 `: T` 的普通函数声明同一套规则。
    LLVMTypeRef return_type = type->return_type
        ? get_llvm_var_type(context, type->return_type)
        : LLVMVoidTypeInContext(context->context);
    LLVMTypeRef function_type =
        LLVMFunctionType(return_type, parameter_types, count, 0);
    free(parameter_types);
    return function_type;
}

static LLVMTypeRef get_llvm_var_type(CodeGenContext *context, const VarTypeNode *type) {
    // 函数指针：先拼出函数类型，再包一层指针。必须放在 is_pointer 之前 ——
    // 它不是数据指针，element_type 是空的。
    if (type->is_function_pointer) {
        return LLVMPointerType(
            llvm_function_pointer_signature(context, type), 0);
    }
    if (type->is_pointer) {
        return LLVMPointerType(get_llvm_var_type(context, type->element_type), 0);
    }
    if (type->is_array) {
        return LLVMArrayType2(
            get_llvm_var_type(context, type->element_type), type->array_length);
    }
    if (type->struct_name) {
        return get_llvm_struct_type_by_name(context, type->struct_name);
    }
    return get_llvm_type(context, type->type);
}

// 在当前局部符号表中按名称查找变量符号。
static Symbol *find_symbol(CodeGenContext *context, const char *name) {
    for (Symbol *symbol = context->symbols; symbol; symbol = symbol->next) {
        if (strcmp(symbol->name, name) == 0) return symbol;
    }
    return NULL;
}

// 插入普通标量符号到当前局部符号表。
static void insert_symbol(CodeGenContext *context, const char *name, LLVMValueRef value,
                          enum LiteralType type, int is_const) {
    Symbol *symbol = malloc(sizeof(Symbol));
    if (!symbol) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    symbol->name = strdup(name);
    symbol->value = value;
    symbol->type = type;
    symbol->declared_type = NULL;
    symbol->array_type = NULL;
    symbol->is_const = is_const;
    symbol->owns_value = 0;
    symbol->moved_away = 0;
    symbol->moved_owned = 0;
    symbol->moved_fields = NULL;
    symbol->next = context->symbols;
    context->symbols = symbol;
}

// 按完整声明类型登记符号，保留枚举和数组等高层类型信息。
static void insert_typed_symbol(CodeGenContext *context, const char *name,
                                LLVMValueRef value, const VarTypeNode *type,
                                int is_const) {
    insert_symbol(context, name, value, type->type, is_const);
    // The declaration AST outlives Codegen, so no type copy is required here.
    context->symbols->declared_type = type;
    if (type->is_array) context->symbols->array_type = type;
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

// 进入块作用域：记下当时的符号表表头，作为内层与外层的分界。
//
// 符号表是头插链表，块内新增的符号一定排在这个分界之前，所以弹出时只要
// 从表头一个个摘到分界点就恢复了外层视图。
static Symbol *symbol_scope_mark(CodeGenContext *context) {
    return context->symbols;
}

// 离开块作用域：摘掉 mark 之后插入的所有符号。
//
// 这里只影响名字可见性，不回收 LLVM 槽位 —— 槽位由 create_entry_alloca 统一
// 分配在入口块，值本身仍然有效，回收它反而会让已生成的分支引用悬空。
static void pop_symbols_to(CodeGenContext *context, Symbol *mark) {
    while (context->symbols != mark) {
        Symbol *next = context->symbols->next;
        // 变量离开作用域：它持有的 String 引用跟着消失。槽位本身仍在入口块（复用给
        // 下一轮循环），但下一轮会先 store 再读，不会读到这里的旧值。
        const VarTypeNode *type = context->symbols->declared_type
            ? context->symbols->declared_type
            : (context->symbols->type == LITERAL_STRING
               ? context->string_type_node : NULL);
        if (context->symbols->owns_value && !context->symbols->moved_away) {
            emit_drop_slot_ex(context, context->symbols->value, type,
                              context->symbols->moved_owned,
                              context->symbols->moved_fields);
        }
        free(context->symbols->name);
        free(context->symbols->moved_fields);
        free(context->symbols);
        context->symbols = next;
    }
}

// 在函数入口块分配局部槽位，保证分支和循环内都能支配使用点。
static LLVMValueRef create_entry_alloca(
    CodeGenContext *context, LLVMTypeRef type, const char *name) {
    LLVMBasicBlockRef current_block = LLVMGetInsertBlock(context->builder);
    LLVMValueRef function = LLVMGetBasicBlockParent(current_block);
    LLVMBasicBlockRef entry_block = LLVMGetEntryBasicBlock(function);
    LLVMBuilderRef alloca_builder = LLVMCreateBuilderInContext(context->context);
    LLVMValueRef first_instruction = LLVMGetFirstInstruction(entry_block);

    // Insert before existing instructions so the slot dominates every use in loops and branches.
    if (first_instruction) {
        LLVMPositionBuilderBefore(alloca_builder, first_instruction);
    } else {
        LLVMPositionBuilderAtEnd(alloca_builder, entry_block);
    }
    LLVMValueRef storage = LLVMBuildAlloca(alloca_builder, type, name);
    LLVMDisposeBuilder(alloca_builder);
    return storage;
}

// 在当前程序中按源语言函数名查找函数声明。
static FunctionNode *find_function(CodeGenContext *context, const char *name) {
    if (!context->program) return NULL;
    for (ASTNode *node = context->program->functions; node; node = node->next) {
        if (node->type == NODE_FUNCTION) {
            FunctionNode *function = (FunctionNode *)node;
            if (strcmp(function->name, name) == 0) return function;
        }
    }
    return NULL;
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

    FunctionNode *target = call->receiver ? NULL : find_function(context, call->name);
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

// 查某个函数名是不是会被编译期合并掉的变参转发函数。
static VariadicForward *find_variadic_forward(CodeGenContext *context, const char *name) {
    for (VariadicForward *forward = context->variadic_forwards;
         forward; forward = forward->next) {
        if (strcmp(forward->from, name) == 0) return forward;
    }
    return NULL;
}

// 结构体 / 枚举 / 字段的查找统一在 types.c（单态化也用同一份）。

// 由结构体名反查它降级自哪个载荷枚举。泛型实例化后名字形如 Option$i32，靠
// tagged_enum_name 才能映射回 Option 枚举声明。普通结构体返回 NULL。
static EnumNode *struct_tagged_enum(CodeGenContext *context, const char *struct_name) {
    if (!struct_name) return NULL;
    StructNode *structure = tap_find_struct(context->program, struct_name);
    if (!structure || !structure->is_tagged_enum || !structure->tagged_enum_name) {
        return NULL;
    }
    return tap_find_enum(context->program, structure->tagged_enum_name);
}

// 按字段下标取出结构体字段声明。
static StructFieldNode *struct_field_at(StructNode *struct_node, unsigned index) {
    unsigned current = 0;
    for (ASTNode *field = struct_node ? struct_node->fields : NULL;
         field; field = field->next, current++) {
        if (current == index) return (StructFieldNode *)field;
    }
    return NULL;
}

// 获取结构体对应的 LLVM 具名类型。
static LLVMTypeRef get_llvm_struct_type_by_name(CodeGenContext *context, const char *name) {
    LLVMTypeRef type = LLVMGetTypeByName2(context->context, name);
    if (type) return type;

    if (!tap_find_struct(context->program, name)) {
        report_error(NULL, "undefined struct type '%s'",
                name); // 中文：未定义的结构体类型
    }
    return LLVMStructCreateNamed(context->context, name);
}

// 解析 Enum.Member 形式的名称，返回枚举声明，并通过 variant_out 返回成员声明。
// 解析 Enum.Member 形式。枚举名本身可能带模块前缀（`__tap_module_0.E`），所以按
// **最后一个**点切分——前缀里的点不能当成分隔符。只有一个点时行为和以前完全一样。
static EnumNode *variant_reference(
    CodeGenContext *context, const char *name, EnumVariantNode **variant_out) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return NULL;

    size_t enum_name_length = (size_t)(dot - name);
    char *enum_name = malloc(enum_name_length + 1);
    if (!enum_name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    memcpy(enum_name, name, enum_name_length);
    enum_name[enum_name_length] = '\0';

    EnumNode *enum_node = tap_find_enum(context->program, enum_name);
    free(enum_name);
    if (!enum_node) return NULL;

    const char *variant_name = dot + 1;
    for (ASTNode *node = enum_node->variants; node; node = node->next) {
        EnumVariantNode *variant = (EnumVariantNode *)node;
        if (strcmp(variant->name, variant_name) == 0) {
            if (variant_out) *variant_out = variant;
            return enum_node;
        }
    }
    return NULL;
}

// 统计一个枚举成员声明的载荷数量。
static unsigned variant_payload_count(const EnumVariantNode *variant) {
    unsigned count = 0;
    for (ASTNode *type = variant->payload_types; type; type = type->next) count++;
    return count;
}

// 判断标识符是否是某个载荷枚举的无载荷成员，例如 Shape.Empty。
// 这类成员不需要括号，直接写成 Enum.Member。
static EnumNode *bare_variant_reference(
    CodeGenContext *context, const char *name, EnumVariantNode **variant_out) {
    EnumVariantNode *variant = NULL;
    EnumNode *enum_node = variant_reference(context, name, &variant);
    if (!enum_node || !enum_node->has_payload) return NULL;
    if (variant_payload_count(variant) != 0) return NULL;
    if (variant_out) *variant_out = variant;
    return enum_node;
}

// 报告「标识符既不是局部变量、字段，也不是全局常量」。
//
// 多级字段访问（`a.b.c`）目前不支持，这里单独给一条明确诊断 —— 否则用户只会看到
// 「未定义变量 a.b.c」，完全指不到点子上。（模块私有枚举的成员形如
// `__tap_module_0.E.B`，同样带两个点，所以先排除掉枚举成员。）
// 报告未定义的名字。origin 用来取源码位置，可以为 NULL（位置退化成 <unknown>）。
static void report_undefined_name(CodeGenContext *context, const char *name,
                                  const ASTNode *origin) {
    const char *first_dot = strchr(name, '.');
    if (first_dot && first_dot[1] && strchr(first_dot + 1, '.') &&
        !bare_variant_reference(context, name, NULL)) {
        print_node_diagnostic(stderr, "error", origin,
            "nested field access '%s' is not supported; "
            "bind the intermediate value to a variable first", name); // 中文：不支持多级字段访问
        exit(1);
    }
    print_node_diagnostic(stderr, "error", origin,
                          "undefined variable '%s'", name); // 中文：未定义的变量
    exit(1);
}

// 解析 Enum.Member 形式的枚举成员，并返回成员的判别序号。
// 只对无载荷枚举成立：带载荷的成员必须写成 Enum.Member(...) 构造。
static int enum_variant_value(CodeGenContext *context, const char *name, uint64_t *value_out) {
    EnumVariantNode *variant = NULL;
    EnumNode *enum_node = variant_reference(context, name, &variant);
    if (!enum_node || enum_node->has_payload) return 0;
    if (value_out) *value_out = variant->tag;
    return 1;
}

// 在程序的顶层常量列表中查找已经解析出的全局常量。
static VarDeclNode *find_global_constant(CodeGenContext *context, const char *name) {
    if (!context->program) return NULL;
    for (ASTNode *node = context->program->constants; node; node = node->next) {
        if (node->type == NODE_VAR_DECL) {
            VarDeclNode *constant = (VarDeclNode *)node;
            if (strcmp(constant->name, name) == 0) return constant;
        }
    }
    return NULL;
}

// 非标识符接收者由 Parser 降低为保留的内部调用名称。
static StringMethodKind internal_string_method(const FunctionCallNode *call) {
    const StringMethodSpec *spec = string_method_find_internal(call->name);
    return spec ? spec->kind : STRING_METHOD_NONE;
}

// 标识符接收者沿用限定调用表示：接收者是独立节点，`call->name` 就是方法名。
//
// 接收者本身可以带点：`conf.NAME.len()` 里 `conf.NAME` 是限定常量名，模块私有的还会
// 变成 `__tap_module_0.NAME`。方法名是 parser 单独解析出来的，不受这层影响。
static StringMethodKind named_string_method(const FunctionCallNode *call) {
    if (!call->receiver) return STRING_METHOD_NONE;
    const StringMethodSpec *spec = string_method_find(call->name);
    return spec ? spec->kind : STRING_METHOD_NONE;
}

// 返回函数的标量返回类型；未声明返回类型即**无返回值**（LITERAL_VOID）。
//
// 早期这里返回默认整数类型（i32），函数末尾隐式 `return 0`，只是为了兼容
// `fn main() { ... }` 这种写法。现在「省略返回类型」统一表示 void，和
// 函数指针签名的 `*fn(...)`（`codegen.c` 的 llvm_function_pointer_signature 里
// return_type 为 NULL 时同样按 void 处理）保持一致。
static enum LiteralType function_return_type(FunctionNode *function) {
    // 找不到函数时沿用旧的默认整数类型：真正的诊断是「未定义函数」，
    // 不该在这里被伪装成「无返回值」而报成类型不匹配。
    if (!function) return default_integer_type();
    return function->return_type ? function->return_type->type : LITERAL_VOID;
}

// 返回函数的完整返回类型节点，用于数组、枚举和结构体。
static const VarTypeNode *function_return_var_type(FunctionNode *function) {
    return function ? function->return_type : NULL;
}

// 返回指定下标参数的标量类型，未声明时使用默认整数类型。
static enum LiteralType function_param_type(FunctionNode *function, unsigned index) {
    ASTNode *type = function ? function->param_types : NULL;
    while (type && index > 0) {
        type = type->next;
        index--;
    }
    return type && type->type == NODE_VAR_TYPE
        ? ((VarTypeNode *)type)->type
        : default_integer_type();
}

// 返回指定下标参数的完整类型节点。
static const VarTypeNode *function_param_var_type(FunctionNode *function, unsigned index) {
    ASTNode *type = function ? function->param_types : NULL;
    while (type && index > 0) {
        type = type->next;
        index--;
    }
    return type && type->type == NODE_VAR_TYPE ? (VarTypeNode *)type : NULL;
}

// 返回 LLVM 中使用的函数名；用户 main 会重命名为内部入口。
static const char *llvm_function_name(const FunctionNode *function) {
    return function && !function->is_extern && strcmp(function->name, "main") == 0
        ? "__tap_user_main"
        : function->name;
}

// 将源语言调用名转换为 LLVM 调用名。
static const char *llvm_call_name(const char *name) {
    return strcmp(name, "main") == 0 ? "__tap_user_main" : name;
}

static enum LiteralType expression_type(CodeGenContext *context, ASTNode *expression);
static int expression_assignable_to(CodeGenContext *context, ASTNode *expression,
                                    const VarTypeNode *target_type);
// 表达式的完整类型（标量也给）；见下面的定义。
static VarTypeNode *expression_full_type(CodeGenContext *context, ASTNode *expression);
// 可寻址表达式的地址；下标生成里「字段本身就是数组/指针」那条要用。
static LLVMValueRef expression_address(CodeGenContext *context, ASTNode *expression);
// 完整类型的深拷贝和等价判断统一在 types.c（单态化与 codegen 共用）。
static LLVMValueRef generate_expression_for_type(
    CodeGenContext *context, ASTNode *expression, const VarTypeNode *target_type);
static LLVMValueRef generate_match_expression(
    CodeGenContext *context, MatchStatementNode *match_node,
    const VarTypeNode *target_type);
static int match_is_expression(MatchStatementNode *match_node);
static LLVMValueRef generate_try_expression(
    CodeGenContext *context, TryNode *try_node, const VarTypeNode *target_type);
static const VarTypeNode *indexed_value_type(
    CodeGenContext *context, ASTNode *expression);
// 类型不匹配之后仍然要交出一个「合法值」，否则调用指令 / 返回指令的签名对不上，
// 模块通不过 LLVMVerifyModule。两个零值生成器定义在文件末尾。
static LLVMValueRef zero_value(CodeGenContext *context, enum LiteralType type);
static LLVMValueRef zero_var_value(
    CodeGenContext *context, const VarTypeNode *type, enum LiteralType scalar_type);
static const char *index_base_name(ASTNode *expression);
// 字段访问失败（字段不存在 / 接收者不是结构体）的统一诊断，带源码位置。
static void report_field_access_error(CodeGenContext *context, const ASTNode *node);

// 将形如 base.field 的限定名拆成两个部分；调用方负责释放输出字符串。
static int split_field_access_name(
    const char *name, char **base_out, char **field_out) {
    const char *dot = strchr(name, '.');
    if (!dot || dot == name || !dot[1] || strchr(dot + 1, '.')) return 0;

    size_t base_length = (size_t)(dot - name);
    char *base = malloc(base_length + 1);
    char *field = strdup(dot + 1);
    if (!base || !field) {
        free(base);
        free(field);
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    memcpy(base, name, base_length);
    base[base_length] = '\0';
    *base_out = base;
    *field_out = field;
    return 1;
}


// 空指针守卫。定义在后面的「数值守卫」一节，字段访问 / 下标 / 解引用都要用。
// `node` 只用来给运行时消息带上源码位置，可以传 NULL。
static void emit_null_guard(CodeGenContext *context, LLVMValueRef pointer,
                            const ASTNode *node);

// 按名字查值的完整类型：局部变量、顶层常量。
//
// **不再处理 `a.b.c`。** 字段访问现在是 AST 里的 NODE_FIELD_ACCESS 链（names.c 改写），
// 类型由 compute_expression_full_type 的字段分支算，比这里按字符串拆点号精确得多 ——
// 至少它拿得到「接收者是几步解引用」的信息。返回的节点归调用方所有。
static VarTypeNode *named_value_type(CodeGenContext *context, const char *name) {
    Symbol *symbol = find_symbol(context, name);
    if (symbol) {
        return symbol->declared_type ? tap_type_clone(symbol->declared_type)
                                     : create_var_type(symbol->type);
    }

    // 顶层常量不在局部符号表里，但 `let x = CONST;` 的高层类型推断要走这里。
    VarDeclNode *constant = find_global_constant(context, name);
    if (constant && constant->type) return tap_type_clone(constant->type);

    return NULL;
}

// 按名字取可寻址值的地址：只认局部变量（字段链走 expression_address）。
static LLVMValueRef named_value_address(CodeGenContext *context, const char *name) {
    Symbol *symbol = find_symbol(context, name);
    if (symbol) return symbol->value;
    return NULL;
}

// 取函数名最后一段，模块函数内部名如 __tap_module_0.push 会得到 push。
// 去掉模块前缀 `__tap_module_N.`，留下源语言里的函数名。
//
// **只剥第一个点，而且只剥模块前缀**。不能按「最后一个点」切：单态化会把类型实参的名字
// 嵌进方法名，而类型实参现在也带模块前缀——`__tap_module_0.len$n___tap_module_2.Item`
// 有两个点，按最后一个点切会得到 `Item`，方法名就匹配不上了（诊断里也会打错名字）。
static const char *function_base_name(const char *name) {
    if (strncmp(name, "__tap_module_", 13) != 0) return name;
    const char *dot = strchr(name, '.');
    return dot ? dot + 1 : name;
}

// 诊断优先用改名前的原名，避免把 __tap_module_N. 内部符号名泄漏给用户。
static const char *function_display_name(const FunctionNode *function) {
    if (function && function->original_name) return function->original_name;
    if (function) return function->name;
    return "(unknown)";
}

// 泛型函数单态化后带有 `$...` 后缀，方法查找只比较源语言中的基础名称。
static int method_name_matches(const char *function_name, const char *method_name) {
    const char *base = function_base_name(function_name);
    const char *suffix = strchr(base, '$');
    size_t length = suffix ? (size_t)(suffix - base) : strlen(base);
    return strlen(method_name) == length && strncmp(base, method_name, length) == 0;
}

// 方法在**这个调用点**是否可见。
//
// impl 里的方法脱糖成顶层函数，而方法查找是「按接收者类型遍历 program->functions」，
// 不经过模块导出表 —— 所以 `pub` 从来没在这里生效过：别的模块里不写 pub 的方法照样
// 能调，写 `pub fn` 反而在解析期就是语法错误。这条补上「可见性」这一维：
// 定义处和调用点不在同一个文件（一个模块就是一个文件）且方法不是 pub，就当它不存在。
//
// trait impl 的方法在解析期就被标成 pub（见 parser.c 的 parse_impl），可见性跟着
// trait 走 —— Rust 里 trait impl 的方法本来也不允许写可见性修饰符。
static int method_visible_at(const FunctionNode *function,
                             const FunctionCallNode *call) {
    if (!function || !call) return 1;
    if (function->is_pub) return 1;
    if (!function->filename || !call->filename) return 1;
    return strcmp(function->filename, call->filename) == 0;
}

// 根据接收者完整类型和方法名查找可作为方法调用的函数。
//
// `include_private` 只给诊断用：主查找会跳过当前调用点看不见的私有方法，报错时再
// 带上它查一次，好把「方法就在那儿，只是没写 pub」和「压根没有这个方法」分开。
static FunctionNode *find_method_function_impl(
    CodeGenContext *context, const VarTypeNode *receiver_type,
    const char *method_name, const FunctionCallNode *call,
    int include_private) {
    if (!context->program || !receiver_type) return NULL;
    FunctionNode *fallback = NULL;
    for (ASTNode *node = context->program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        // 泛型模板本身没有可调用的 LLVM 签名；单态化后生成的具体函数才参与匹配。
        if (function->type_params) continue;
        if (!include_private && !method_visible_at(function, call)) continue;
        const VarTypeNode *first_param = function_param_var_type(function, 0);
        if (first_param && tap_receiver_type_matches(first_param, receiver_type) &&
            method_name_matches(function->name, method_name)) {
            if (!call) return function;
            unsigned argument_count = 0;
            for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
                argument_count++;
            }
            unsigned parameter_count = 0;
            for (ASTNode *parameter = function->param_types;
                 parameter; parameter = parameter->next) {
                parameter_count++;
            }
            if (parameter_count != argument_count + 1) continue;

            int exact = 1;
            ASTNode *argument = call->arguments;
            ASTNode *parameter = function->param_types
                ? ((ASTNode *)function->param_types)->next : NULL;
            while (argument && parameter) {
                const VarTypeNode *expected = (const VarTypeNode *)parameter;
                if (is_scalar_var_type(expected)) {
                    if (expression_type(context, argument) != expected->type) {
                        exact = 0;
                        break;
                    }
                } else if (!expression_assignable_to(context, argument, expected)) {
                    exact = 0;
                    break;
                }
                argument = argument->next;
                parameter = parameter->next;
            }
            if (exact) return function;
            if (!fallback) fallback = function;
        }
    }
    return fallback;
}

// 主查找：只看当前调用点可见的方法。
static FunctionNode *find_method_function(
    CodeGenContext *context, const VarTypeNode *receiver_type,
    const char *method_name, const FunctionCallNode *call) {
    return find_method_function_impl(context, receiver_type, method_name, call, 0);
}

// 解析一次方法调用：接收者优先用 `call->receiver`（显式节点），没有才按名字拆点号。
//
// 显式接收者是 `p.method()` / `p.inner.method()` / `make().method()` 的唯一表示：
// 名字里只剩方法名本身，接收者是一段可以求值和求地址的表达式，所以多级字段、
// 调用结果、下标元素都能当接收者 —— 字符串拆分做不到这些。
//
// `receiver_name_out` 只在接收者恰好是标识符时给出名字（字符串内建方法要用它查符号），
// 其余情况给 NULL。
static FunctionNode *resolve_method_call(
    CodeGenContext *context, const FunctionCallNode *call,
    char **receiver_name_out) {
    if (!call) return NULL;
    if (receiver_name_out) *receiver_name_out = NULL;

    if (!call->receiver) return NULL;

    VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
    FunctionNode *function =
        find_method_function(context, receiver_type, call->name, call);
    if (function && receiver_name_out &&
        call->receiver->type == NODE_IDENTIFIER) {
        *receiver_name_out = strdup(((IdentifierNode *)call->receiver)->name);
    }
    free_ast((ASTNode *)receiver_type);
    return function;
}

// 解析一次调用真正落到哪个函数上。
//
// 调用名有两种形态：泛型实例化之后已经换成完整的单态化名（`push$r_i32`），
// 或者还是原始的 `receiver.method`。后者的查找必须走方法解析（它会按接收者
// 类型找到对应的特化版本）。以前只有部分调用点做了这层兜底，于是
// `vec.get(0)[0]` 这种「直接给方法调用结果加下标」的写法会报「函数不返回指针」，
// 而先绑一个变量再取下标就正常 —— 差别只在这里。
static FunctionNode *resolve_call_function(CodeGenContext *context,
                                           const FunctionCallNode *call) {
    if (!call) return NULL;
    // 有接收者就是方法调用，**绝不能**再按名字查自由函数：方法的实现本身就是同名的
    // 顶层函数（`fn shift(p: Point)`），按名字查到它会少传接收者实参 ——
    // 而接收者现在是一个独立的表达式，只有方法路径知道怎么把它接上去。
    if (!call->receiver) {
        FunctionNode *function = find_function(context, call->name);
        if (function) return function;
    }
    return resolve_method_call(context, call, NULL);
}

// 判断调用是否返回使用 LLVM opaque pointer 的底层内存地址。
static int is_runtime_memory_pointer_result(const FunctionCallNode *call) {
    return call &&
        (strcmp(call->name, "__tap_malloc") == 0 ||
         strcmp(call->name, "__tap_realloc") == 0);
}

// 判断底层内存 ABI 的参数是否允许接收任意元素类型的裸指针。
static int is_runtime_memory_pointer_argument(
    const FunctionCallNode *call, unsigned index) {
    if (!call || index != 0) return 0;
    return strcmp(call->name, "__tap_realloc") == 0 ||
           strcmp(call->name, "__tap_free") == 0;
}

// 检查取地址表达式的目标类型是否与指针元素类型一致。
static int reference_assignable_to(
    CodeGenContext *context, const ReferenceNode *reference,
    const VarTypeNode *pointer_type) {
    if (!reference || !pointer_type || !pointer_type->is_pointer ||
        !reference->target) {
        return 0;
    }
    // `&T` 不能当成 `&mut T` 用：共享借用的调用方没承诺独占，转成独占就是骗人。
    // 反方向（`&mut T` → `&T`）允许，那是能力收窄。
    if (pointer_type->is_reference && pointer_type->reference_mutable &&
        !reference->is_mutable) {
        return 0;
    }

    if (reference->target->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)reference->target)->name;
        Symbol *symbol = find_symbol(context, name);
        if (symbol) {
            if (symbol->declared_type) {
                return tap_type_equal(symbol->declared_type, pointer_type->element_type);
            }
            const VarTypeNode *element_type = pointer_type->element_type;
            return !element_type->is_array && !element_type->is_pointer &&
                   !element_type->enum_name && !element_type->struct_name &&
                   element_type->type == symbol->type;
        }

    }

    if (reference->target->type == NODE_INDEX_EXPRESSION) {
        const VarTypeNode *element_type =
            indexed_value_type(context, reference->target);
        return element_type && tap_type_equal(element_type, pointer_type->element_type);
    }

    if (reference->target->type == NODE_FIELD_ACCESS) {
        // `&p.x`：字段本身的类型要和借用的元素类型对上。常量检查在
        // generate_reference 里做（要沿着字段链找根）。
        VarTypeNode *field_type =
            expression_full_type(context, reference->target);
        int result = field_type &&
                     tap_type_equal(field_type, pointer_type->element_type);
        free_ast((ASTNode *)field_type);
        return result;
    }

    if (reference->target->type == NODE_DEREFERENCE) {
        // `&*p`：把裸指针重新包成借用。这是「升级」，只查类型对不对得上 ——
        // 寿命没有任何承诺，和 `*T → &T` 的契约一致（见 borrow.md 规则 2）。
        VarTypeNode *pointer = expression_full_type(
            context, ((DereferenceNode *)reference->target)->operand);
        int result = pointer && pointer->is_pointer && pointer->element_type &&
                     tap_type_equal(pointer->element_type, pointer_type->element_type);
        free_ast((ASTNode *)pointer);
        return result;
    }

    return 0;
}

// 源类型能否写进指针 / 借用目标。
//
// 除了完全相等，还允许 `&mut T` → `&T` 的能力收窄。规则只写一份
// （`tap_reference_coerces`），函数实参、`let` 声明、返回值和方法接收者共用，
// 否则会出现「传参可以、赋值不行」这种前后不一致。
static int pointer_assignable(const VarTypeNode *source,
                              const VarTypeNode *target) {
    if (!source || !target) return 0;
    return tap_type_equal(source, target) || tap_reference_coerces(source, target);
}

// 判断源表达式是否可以写入目标声明类型。
static int expression_assignable_to(CodeGenContext *context, ASTNode *expression,
                                    const VarTypeNode *target_type) {
    if (!target_type) return 0;
    // 数组目标按完整类型比较：元素类型和长度都必须一致。数组字面量、数组变量、
    // 数组字段、返回数组的函数调用都能给出完整类型，所以这里不需要按表达式种类
    // 开特例。整体数组赋值（`a = b`）在 generate_assignment 里另有更早的拦截，
    // 走不到这里。
    if (target_type->is_array) {
        VarTypeNode *source_type = expression_full_type(context, expression);
        int result = source_type && tap_type_equal(source_type, target_type);
        free_ast((ASTNode *)source_type);
        return result;
    }
    // match 表达式在这里不做分支值的校验：分支的载荷绑定要到生成阶段才写进符号表，
    // 提前查会查不到。类型检查交给 generate_match_expression，那时绑定已经可见。
    if (expression && expression->type == NODE_MATCH_STATEMENT &&
        match_is_expression((MatchStatementNode *)expression)) {
        return 1;
    }
    // `?` 同理：载荷类型要到生成阶段才解析得出来，这里不预先判定。
    if (expression && expression->type == NODE_TRY) {
        return 1;
    }
    // 显式转换表达式的结果类型已经由 `as` 固定；只有目标类型完全相同才可写入，
    // 避免声明检查把转换后的值又当成原始值处理。
    if (expression && expression->type == NODE_CAST) {
        CastNode *cast = (CastNode *)expression;
        return is_scalar_var_type(cast->target_type) &&
               tap_type_equal(cast->target_type, target_type);
    }
    // 字段访问：按字段自身的类型和目标类型比较，三种目标类型（指针 / 结构体 / 枚举）通用。
    if (expression && expression->type == NODE_FIELD_ACCESS) {
        VarTypeNode *field_type = expression_full_type(context, expression);
        int result = field_type && tap_type_equal(field_type, target_type);
        free_ast((ASTNode *)field_type);
        return result;
    }
    // 函数指针：按完整签名比较（参数类型 + 返回类型），不做隐式转换。
    if (target_type->is_function_pointer) {
        // `null` 表示「不设置回调」，C 侧大量这么用。
        if (is_null_literal(expression)) return 1;
        VarTypeNode *source_type = expression_full_type(context, expression);
        int result = source_type && source_type->is_function_pointer &&
                     tap_type_equal(source_type, target_type);
        free_ast((ASTNode *)source_type);
        return result;
    }
    if (target_type->is_pointer) {
        // null 可以赋给任意 *T。
        if (is_null_literal(expression)) return 1;
        // 借用可以退化成裸指针（`&T` → `*T`），这是「遗忘借用」：调用方显式放弃
        // 借用检查，之后的别名和寿命由它自己负责。反方向不允许 —— 裸指针没有
        // 任何承诺，不能凭空升级成受检查的借用。
        if (!target_type->is_reference) {
            VarTypeNode *source_type = expression_full_type(context, expression);
            int decays = source_type && source_type->is_reference &&
                         tap_type_equal(source_type->element_type,
                                        target_type->element_type);
            free_ast((ASTNode *)source_type);
            if (decays) return 1;
        }
        if (expression && expression->type == NODE_FUNCTION_CALL &&
            is_runtime_memory_pointer_result((FunctionCallNode *)expression)) {
            return 1;
        }
        if (expression && expression->type == NODE_REFERENCE) {
            return reference_assignable_to(
                context, (ReferenceNode *)expression, target_type);
        }
        if (expression && expression->type == NODE_FUNCTION_CALL) {
            FunctionNode *function = resolve_call_function(
                context, (FunctionCallNode *)expression);
            const VarTypeNode *return_type = function_return_var_type(function);
            return return_type && pointer_assignable(return_type, target_type);
        }
        if (expression && expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            Symbol *symbol = find_symbol(context, name);
            return symbol && symbol->declared_type &&
                   pointer_assignable(symbol->declared_type, target_type);
        }
        if (expression && expression->type == NODE_INDEX_EXPRESSION) {
            const VarTypeNode *element_type =
                indexed_value_type(context, expression);
            return element_type && pointer_assignable(element_type, target_type);
        }
        return 0;
    }
    if (target_type->struct_name) {
        if (expression && expression->type == NODE_STRUCT_LITERAL) {
            StructLiteralNode *literal = (StructLiteralNode *)expression;
            return strcmp(literal->struct_name, target_type->struct_name) == 0;
        }
        if (expression && expression->type == NODE_IDENTIFIER) {
            IdentifierNode *identifier = (IdentifierNode *)expression;
            // 载荷枚举的无载荷成员，例如 Shape.Empty。
            EnumVariantNode *bare = NULL;
            EnumNode *bare_enum =
                bare_variant_reference(context, identifier->name, &bare);
            if (bare_enum) {
                EnumNode *target_enum =
                    struct_tagged_enum(context, target_type->struct_name);
                return target_enum && strcmp(target_enum->name, bare_enum->name) == 0;
            }
            Symbol *symbol = find_symbol(context, identifier->name);
            return symbol && symbol->declared_type && symbol->declared_type->struct_name &&
                   strcmp(symbol->declared_type->struct_name,
                          target_type->struct_name) == 0;
        }
        if (expression && expression->type == NODE_FUNCTION_CALL) {
            // 载荷枚举的构造表达式产生该枚举（同名结构体）类型的值。
            EnumVariantNode *variant = NULL;
            EnumNode *enum_node = variant_reference(
                context, ((FunctionCallNode *)expression)->name, &variant);
            if (enum_node && enum_node->has_payload) {
                EnumNode *target_enum =
                    struct_tagged_enum(context, target_type->struct_name);
                return target_enum && strcmp(target_enum->name, enum_node->name) == 0;
            }
            FunctionNode *function = resolve_call_function(
                context, (FunctionCallNode *)expression);
            const VarTypeNode *return_type = function_return_var_type(function);
            return return_type && return_type->struct_name &&
                   strcmp(return_type->struct_name, target_type->struct_name) == 0;
        }
        if (expression && expression->type == NODE_INDEX_EXPRESSION) {
            const VarTypeNode *element_type =
                indexed_value_type(context, expression);
            return element_type && tap_type_equal(element_type, target_type);
        }
        return 0;
    }
    if (target_type->enum_name) {
        if (expression && expression->type == NODE_IDENTIFIER) {
            IdentifierNode *identifier = (IdentifierNode *)expression;
            uint64_t ignored = 0;
            if (enum_variant_value(context, identifier->name, &ignored)) {
                // 枚举名可能带模块前缀（`__tap_module_0.E`），按最后一个点切分。
                const char *dot = strrchr(identifier->name, '.');
                return dot && strlen(target_type->enum_name) == (size_t)(dot - identifier->name) &&
                       strncmp(identifier->name, target_type->enum_name,
                               (size_t)(dot - identifier->name)) == 0;
            }
            Symbol *symbol = find_symbol(context, identifier->name);
            if (symbol && symbol->declared_type && symbol->declared_type->enum_name) {
                return strcmp(symbol->declared_type->enum_name, target_type->enum_name) == 0;
            }
        }
        if (expression && expression->type == NODE_FUNCTION_CALL) {
            FunctionNode *function = resolve_call_function(
                context, (FunctionCallNode *)expression);
            const VarTypeNode *return_type = function_return_var_type(function);
            return return_type && return_type->enum_name &&
                   strcmp(return_type->enum_name, target_type->enum_name) == 0;
        }
        if (expression && expression->type == NODE_INDEX_EXPRESSION) {
            const VarTypeNode *element_type =
                indexed_value_type(context, expression);
            return element_type && tap_type_equal(element_type, target_type);
        }
        return 0;
    }
    return scalar_types_compatible(target_type->type,
                                   expression_type(context, expression));
}

// String 没有 `[]` 下标语法。`s[0]` 以前只报「不是数组或指针」，答非所问；
// 这里直接给出两个替代写法（按字节 / 按码点），用户不用查文档。
static TAP_NORETURN void report_string_indexing(const ASTNode *node, const char *name) {
    report_error(node,
                 "String has no `[]` indexing: use '%s.byte_at(i)' for a byte or "
                 "'%s.char_at(i)' for a character", // 中文：String 没有下标语法
                 name, name);
}

// 解析标识符或连续下标表达式最终指向的数组/指针元素类型。
static const VarTypeNode *indexed_value_type(CodeGenContext *context, ASTNode *expression) {
    if (expression && expression->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)expression)->name;
        Symbol *symbol = find_symbol(context, name);
        if (!symbol) {
            // `vec.data[i]` 里的 `vec.data` 是 NODE_FIELD_ACCESS，走下面的分支；
            // 走到这里说明名字根本不存在。
            report_undefined_name(context, name, expression);
        }
        if (symbol->declared_type && symbol->declared_type->is_pointer) {
            return symbol->declared_type->element_type;
        }
        if (!symbol->array_type) {
            if (symbol->type == LITERAL_STRING) {
                report_string_indexing((const ASTNode *)expression, name);
            }
            report_error((const ASTNode *)expression, "variable '%s' is not an array or pointer", name); // 中文：变量不是数组或指针
        }
        return symbol->array_type;
    }

    if (expression && expression->type == NODE_INDEX_EXPRESSION) {
        IndexExpressionNode *index = (IndexExpressionNode *)expression;
        const VarTypeNode *container_type = indexed_value_type(context, index->array);
        if (container_type->is_pointer) {
            return container_type->element_type;
        }
        if (!container_type->is_array) {
            return container_type;
        }
        return container_type->element_type;
    }

    if (expression && expression->type == NODE_FUNCTION_CALL) {
        FunctionCallNode *call = (FunctionCallNode *)expression;
        FunctionNode *function = resolve_call_function(context, call);
        const VarTypeNode *return_type = function_return_var_type(function);
        if (return_type && return_type->is_pointer) {
            return return_type->element_type;
        }
        if (!return_type || !return_type->is_array) {
            report_error((const ASTNode *)expression, "function '%s' does not return an array or pointer", function_display_name(function)); // 中文：函数不返回数组或指针
        }
        return return_type;
    }

    if (expression && expression->type == NODE_FIELD_ACCESS) {
        // `holder.ptr[i]` / `vec.data[i]` 的容器类型。先把类型缓存进节点，再取非拥有
        // 的那份（调用方按惯例不释放 indexed_value_type 的结果）。
        free_ast((ASTNode *)expression_full_type(context, expression));
        const VarTypeNode *field_type = expression->resolved_type;
        if (!field_type) return NULL;
        // 返回**容器**类型，元素由 INDEX_EXPRESSION 那一层取 —— 和上面 IDENTIFIER 的
        // 字段分支保持一致。这里曾经直接返回 element_type，于是 `vec.data[i]`
        // （`data: *T` 且 T 自己也是指针，如 `Vec<*Symbol>`）被取了两层，元素类型退化成
        // `Symbol`，`get<T>()` 的 `return` 就报 type mismatch —— 和当初 IDENTIFIER
        // 分支栽的是同一个坑，只是换了个入口。
        if (field_type->is_pointer || field_type->is_array) return field_type;
        if (field_type->type == LITERAL_STRING) {
            report_string_indexing((const ASTNode *)expression, "value");
        }
        report_error((const ASTNode *)expression, "field is not an array or pointer"); // 中文：字段不是数组或指针
        return field_type;
    }

    report_error((const ASTNode *)expression, "invalid array or pointer index target"); // 中文：数组或指针索引目标无效
}

// 从函数声明拼出它的函数指针类型 —— 也就是 `&fn` 的类型。
static VarTypeNode *function_pointer_type_of(const FunctionNode *function) {
    ASTNode *parameter_types = NULL;
    ASTNode **tail = &parameter_types;
    for (ASTNode *type = function->param_types; type; type = type->next) {
        ASTNode *copy = (ASTNode *)tap_type_clone((VarTypeNode *)type);
        *tail = copy;
        tail = &copy->next;
    }
    return create_function_pointer_type(
        parameter_types, tap_type_clone(function->return_type));
}

// 根据可寻址目标推断 `&target` 的完整类型。
static VarTypeNode *infer_reference_type(
    CodeGenContext *context, const ReferenceNode *reference) {
    ASTNode *target = reference ? reference->target : NULL;
    const VarTypeNode *target_type = NULL;
    VarTypeNode *inferred_scalar = NULL;

    if (target && target->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)target)->name;
        Symbol *symbol = find_symbol(context, name);
        if (symbol) {
            if (symbol->declared_type) {
                target_type = symbol->declared_type;
            } else {
                inferred_scalar = create_var_type(symbol->type);
                target_type = inferred_scalar;
            }
        } else {
            // `&some_function`：取函数地址，类型是函数指针而不是 `*T`。
            FunctionNode *function = find_function(context, name);
            if (function) return function_pointer_type_of(function);
        }
    } else if (target && target->type == NODE_INDEX_EXPRESSION) {
        target_type = indexed_value_type(context, target);
    } else if (target && target->type == NODE_FIELD_ACCESS) {
        // `&p.x`：取字段本身的类型。parser 不再把 `p.x` 拼成字符串之后，这条是
        // 字段借用的主路径；以前它走的是「带点标识符」那条分支。
        inferred_scalar = expression_full_type(context, target);
        if (!inferred_scalar) {
            // 字段不存在 / 接收者不是结构体。以前这里会落到下面那句
            // 「reference target is not addressable」，对 `&p.不存在` 是误导。
            report_field_access_error(context, target);
        }
        target_type = inferred_scalar;
    }

    if (!target_type) {
        report_error((const ASTNode *)target, "reference target is not addressable"); // 中文：引用目标不可寻址
    }

    VarTypeNode *element_type = tap_type_clone(target_type);
    free_ast((ASTNode *)inferred_scalar);
    // `&x` / `&mut x` 产生借用类型，而不是裸指针。表示上仍然是同一个 LLVM 指针，
    // 所以这里只影响类型系统：`&T` 和 `*T` 不再互相赋值，借用检查也有了落脚点。
    return create_reference_type(element_type, reference->is_mutable);
}

// 复制带高层类型信息（结构体 / 枚举 / 指针 / 数组）的类型节点；标量返回 NULL。
//
// 标量返回 NULL 是有意的：调用方据此继续走原来的标量路径（expression_type +
// insert_symbol），无类型标注的 `let x = 42;` 这类代码的行为完全不变。
static VarTypeNode *copy_high_level_type(const VarTypeNode *type) {
    if (!type) return NULL;
    if (!type->struct_name && !type->enum_name &&
        !type->is_pointer && !type->is_array && !type->is_function_pointer) {
        return NULL;
    }
    return tap_type_clone(type);
}

// 表达式的完整类型（标量也会给出）。推不出来返回 NULL，返回的节点归调用方所有。
//
// 这是 Codegen 侧「表达式 → 类型」的入口，标量和高层类型一视同仁；`let` 推断要的
// 「只认高层类型」由 infer_expression_var_type 那层 wrapper 过滤。
//
// **注意：这里和 generics.c 的 `process_expression` 是两份并行的推断实现**，两边对同一个
// 表达式必须给出一致的类型（不一致会让单态化静默选错实例）。改动覆盖范围时同步另一侧。
// 真正做推断的部分。外部一律走下面的 expression_full_type（带缓存）。
static VarTypeNode *compute_expression_full_type(
    CodeGenContext *context, ASTNode *expression) {
    if (!expression) return NULL;

    switch (expression->type) {
        case NODE_LITERAL:
            // null 没有自己的类型：返回 NULL，让调用方按目标类型处理。
            if (((LiteralNode *)expression)->literal_type == LITERAL_NULL) return NULL;
            return create_var_type(((LiteralNode *)expression)->literal_type);
        case NODE_CAST: {
            CastNode *cast = (CastNode *)expression;
            return is_scalar_var_type(cast->target_type)
                ? tap_type_clone(cast->target_type) : NULL;
        }
        case NODE_IDENTIFIER:
            // 局部变量、全局常量、单层字段（`a.b`）、多级字段（`a.b.c`）都在这里面。
            return named_value_type(
                context, ((IdentifierNode *)expression)->name);
        case NODE_FUNCTION_CALL: {
            FunctionCallNode *call = (FunctionCallNode *)expression;
            // 函数指针调用：类型就是指针签名里的返回类型。
            Symbol *callee = find_symbol(context, call->name);
            if (callee && callee->declared_type &&
                callee->declared_type->is_function_pointer) {
                return tap_type_clone(callee->declared_type->return_type);
            }
            // 载荷枚举的构造表达式产生该枚举（降级后是同名结构体）类型的值。
            EnumVariantNode *variant = NULL;
            EnumNode *enum_node = variant_reference(context, call->name, &variant);
            if (enum_node && enum_node->has_payload) {
                // 泛型枚举到这里已经过了单态化（类型名带上了类型实参），推断函数里拼不出
                // 实例化后的名字，所以无标注时一律要求写类型标注。
                if (enum_node->type_params) {
                    fprintf(stderr,
                        "error: generic enum construction needs a type annotation\n");
                    exit(1); // 中文：泛型枚举构造需要类型标注
                }
                return create_struct_type(enum_node->name);
            }
            FunctionNode *function = resolve_call_function(context, call);
            const VarTypeNode *return_type = function_return_var_type(function);
            return return_type ? tap_type_clone(return_type) : NULL;
        }
        case NODE_STRUCT_LITERAL:
            return create_struct_type(((StructLiteralNode *)expression)->struct_name);
        case NODE_ARRAY_LITERAL: {
            ArrayLiteralNode *array = (ArrayLiteralNode *)expression;
            if (!array->elements) return NULL;
            // 元素类型由第一个元素决定；标量元素用 expression_type 兜底。
            VarTypeNode *element = expression_full_type(context, array->elements);
            if (!element) {
                element = create_var_type(expression_type(context, array->elements));
            }
            // 长度和数组初始化校验用同一套口径：`[v; N]` 取重复次数，其余取元素个数。
            uint64_t length = array->is_repeat ? array->repeat_count : array->count;
            return create_array_type(element, length);
        }
        case NODE_INDEX_EXPRESSION: {
            const VarTypeNode *element = indexed_value_type(context, expression);
            return element ? tap_type_clone(element) : NULL;
        }
        case NODE_FIELD_ACCESS: {
            FieldAccessNode *access = (FieldAccessNode *)expression;
            VarTypeNode *object_type = expression_full_type(context, access->object);
            StructNode *struct_node =
                object_type && object_type->struct_name
                    ? tap_find_struct(context->program, object_type->struct_name)
                    : NULL;
            StructFieldNode *field = struct_node
                ? tap_find_struct_field(struct_node, access->field, NULL)
                : NULL;
            VarTypeNode *result = field ? tap_type_clone(field->field_type) : NULL;
            free_ast((ASTNode *)object_type);
            return result;
        }
        case NODE_SIZEOF:
            return create_var_type(LITERAL_UINT);
        case NODE_BINARY_OP:
            return create_var_type(expression_type(context, expression));
        case NODE_REFERENCE: {
            VarTypeNode *target = infer_reference_type(
                context, (const ReferenceNode *)expression);
            return target;
        }
        case NODE_DEREFERENCE: {
            // `*p` 的类型就是 p 的元素类型。
            DereferenceNode *dereference = (DereferenceNode *)expression;
            VarTypeNode *pointer_type =
                expression_full_type(context, dereference->operand);
            if (!pointer_type || !pointer_type->is_pointer ||
                !pointer_type->element_type) {
                free_ast((ASTNode *)pointer_type);
                return NULL;
            }
            VarTypeNode *element = tap_type_clone(pointer_type->element_type);
            free_ast((ASTNode *)pointer_type);
            return element;
        }
        default:
            return NULL;
    }
}

// 类型缓存统计：TAP_SEMA_STATS=1 时在生成结束时打印。
// 命中说明 Sema 已经填过这个节点，Codegen 不需要再推断。
static unsigned type_cache_hits = 0;
static unsigned type_cache_misses = 0;

// 带缓存的入口：同一表达式只推断一次，结果挂在节点上。
//
// 缓存的理由有两个：expression_type / expression_assignable_to / 各生成函数会反复推断
// 同一个节点，每次都 clone 一份既慢、也容易在分支之间产生不一致；而节点在 AST 里唯一、
// 符号表位置固定，推断结果不随调用时机变化。
//
// 这也是独立 Sema 阶段的接口雏形：等 Sema 能把整个程序一次填满，这里的 compute 分支
// 就可以逐步退化成「resolved_type 必须有值」的断言。
static VarTypeNode *expression_full_type(CodeGenContext *context, ASTNode *expression) {
    if (!expression) return NULL;
    if (expression->resolved_type) {
        type_cache_hits++;
        return tap_type_clone(expression->resolved_type);
    }
    type_cache_misses++;

    VarTypeNode *type = compute_expression_full_type(context, expression);
    if (type) expression->resolved_type = tap_type_clone(type);
    return type;
}

// 字符串内建方法的公开名字。清单和 string_methods.c 是同一份表 ——
// 这里只用来把「忘了写括号」的字段访问翻译成人话，不参与语义。
static int is_string_method_name(const char *name) {
    return string_method_find(name) != NULL;
}

// 字段访问失败的诊断。调用点约定：只有在**确定**这次访问拿不到类型时才调。
//
// 以前这里只有一句 `field '%s' is not accessible here (the receiver may not be a
// struct)` 加 exit(1)：既不区分「接收者不是结构体」和「结构体没这个字段」，也没有
// 源码位置。现在分三种情形，都用 report_error 指到源码里的那一段：
//   1. 接收者是具名结构体、但结构体没有该字段 —— 和结构体字面量那条消息同一口径；
//   2. 接收者是 String、字段名是个内建方法 —— 提示要写括号；
//   3. 其余（接收者根本不是结构体，比如 `i32`、`String`、枚举、类型参数）。
static void report_field_access_error(CodeGenContext *context, const ASTNode *node) {
    FieldAccessNode *access = (FieldAccessNode *)node;
    VarTypeNode *object_type = expression_full_type(context, access->object);
    // 多级字段里出错的是最内层那一环：`p.a.b` 的 `a` 不存在时，`b` 的类型同样推不出来。
    // 沿着 object 下移到那一环再报，消息才指向真正的问题，而不是在最外层说「类型是 ?」。
    // 用循环而不是递归：每层都要调一次 expression_full_type，边界条件就在这个循环里，
    // 递归版本还会让编译器把「所有路径都报错退出」误判成无限递归。
    while (!object_type && access->object &&
           access->object->type == NODE_FIELD_ACCESS) {
        access = (FieldAccessNode *)access->object;
        object_type = expression_full_type(context, access->object);
    }
    node = (const ASTNode *)access;

    char rendered[256];
    describe_var_type(object_type, rendered, sizeof(rendered));

    if (object_type && object_type->struct_name) {
        StructNode *struct_node =
            tap_find_struct(context->program, object_type->struct_name);
        // 查不到结构体说明名字是泛型参数或类型本身没加载，落到下面的通用消息。
        if (struct_node) {
            report_error(node, "struct '%s' has no field '%s'",
                         function_base_name(struct_node->name),
                         access->field); // 中文：结构体没有该字段
        }
    }
    if (object_type && object_type->type == LITERAL_STRING &&
        is_string_method_name(access->field)) {
        report_error(node,
                     "string method '%s' must be called with parentheses: '.%s(...)'", // 中文：字符串方法要加括号调用
                     access->field, access->field);
    }
    report_error(node, "cannot access field '%s' on a value of type '%s'", // 中文：该类型没有字段
                 access->field, rendered);
}

// 无类型标注的 `let` 用的版本：标量返回 NULL，让调用方继续走原来的标量路径
// （expression_type + insert_symbol），`let x = 42;` 这类代码的行为完全不变。
static VarTypeNode *infer_expression_var_type(
    CodeGenContext *context, ASTNode *expression) {
    return copy_high_level_type(expression_full_type(context, expression));
}

// `s[i]` 里 s 是 String 时提前给出带位置的诊断：这种写法没有下标语法，
// 必须在推断元素类型之前拦下来，否则报出来的是「不是数组或指针」而且拿不到位置。
static void reject_string_index_target(
    CodeGenContext *context, const ASTNode *blame, ASTNode *target) {
    if (!target) return;
    if (target->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)target)->name;
        Symbol *symbol = find_symbol(context, name);
        // `String` 数组 / 指针的 symbol->type 也是 LITERAL_STRING（元素类型），
        // 必须把容器形态排除掉，否则 `values[1]`（[String; 2]）会被误判。
        if (symbol && symbol->type == LITERAL_STRING && !symbol->array_type &&
            !(symbol->declared_type && (symbol->declared_type->is_pointer ||
                                        symbol->declared_type->is_array ||
                                        symbol->declared_type->is_reference))) {
            report_string_indexing(blame, name);
        }
        return;
    }
    // 字段链、下标、调用结果这类接收者给不出名字，用完整类型判断，提示里统一叫 value。
    VarTypeNode *type = expression_full_type(context, target);
    int is_string = type && type->type == LITERAL_STRING &&
                    !type->is_array && !type->is_pointer && !type->is_reference;
    free_ast((ASTNode *)type);
    if (is_string) report_string_indexing(blame, "value");
}

// 推断表达式在当前上下文中的标量类型。
static enum LiteralType expression_type(CodeGenContext *context, ASTNode *expression) {
    if (!expression) return default_integer_type();

    // Sema（或本文件先前的推断）已经给出纯标量类型，直接取用。
    //
    // 只认纯标量：数组 / 指针 / 结构体 / 枚举仍走下面的分支，因为那些分支带着
    // 诊断（比如「多维数组必须索引到标量元素」），跳过会丢错误报告。
    const VarTypeNode *resolved = expression->resolved_type;
    if (resolved && !resolved->is_array && !resolved->is_pointer &&
        !resolved->is_function_pointer &&
        !resolved->struct_name && !resolved->enum_name) {
        type_cache_hits++;
        return resolved->type;
    }
    type_cache_misses++;

    switch (expression->type) {
        case NODE_LITERAL:
            // null 的标量类型没有意义，返回默认整数只是避免把 LITERAL_NULL 这个
            // 伪类型泄进类型运算。真正的类型由目标类型（generate_expression_for_type）
            // 或 null 比较分支决定。
            if (((LiteralNode *)expression)->literal_type == LITERAL_NULL) {
                return default_integer_type();
            }
            return ((LiteralNode *)expression)->literal_type;
        case NODE_IDENTIFIER: {
            const char *name = ((IdentifierNode *)expression)->name;
            Symbol *symbol = find_symbol(context, name);
            if (!symbol) {
                uint64_t enum_value = 0;
                if (enum_variant_value(context, name, &enum_value)) return LITERAL_I32;
                VarDeclNode *constant = find_global_constant(context, name);
                return constant && constant->type
                    ? constant->type->type
                    : default_integer_type();
            }
            return symbol ? symbol->type : default_integer_type();
        }
        case NODE_INDEX_EXPRESSION: {
            reject_string_index_target(
                context, expression, ((IndexExpressionNode *)expression)->array);
            const VarTypeNode *type = indexed_value_type(context, expression);
            if (type->is_array) {
                report_error((const ASTNode *)expression, "multidimensional arrays must be indexed to a scalar element"); // 中文：多维数组必须索引到标量元素
            }
            return type->type;
        }
        case NODE_FIELD_ACCESS: {
            VarTypeNode *field_type = expression_full_type(context, expression);
            enum LiteralType result = field_type
                ? field_type->type : default_integer_type();
            free_ast((ASTNode *)field_type);
            return result;
        }
        case NODE_DEREFERENCE: {
            VarTypeNode *element_type = expression_full_type(context, expression);
            enum LiteralType result = element_type
                ? element_type->type : default_integer_type();
            free_ast((ASTNode *)element_type);
            return result;
        }
        case NODE_SIZEOF:
            return LITERAL_UINT;
        case NODE_CAST: {
            CastNode *cast = (CastNode *)expression;
            return is_scalar_var_type(cast->target_type)
                ? cast->target_type->type : default_integer_type();
        }
        case NODE_FUNCTION_CALL: {
            FunctionCallNode *call = (FunctionCallNode *)expression;
            // 函数指针调用：标量类型就是签名里返回类型的种类。
            Symbol *callee = find_symbol(context, call->name);
            if (callee && callee->declared_type &&
                callee->declared_type->is_function_pointer) {
                const VarTypeNode *return_type = callee->declared_type->return_type;
                return return_type ? return_type->type : default_integer_type();
            }
            FunctionNode *function = resolve_call_function(context, call);
            StringMethodKind method = internal_string_method(call);
            if (method == STRING_METHOD_NONE) {
                method = named_string_method(call);
            }
            if (!function && method != STRING_METHOD_NONE) {
                return string_method_return_type(method);
            }
            return function_return_type(function);
        }
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)expression;
            if (binary->op_type >= OP_EQUAL && binary->op_type <= OP_GREATER_THAN_OR_EQUAL) {
                return LITERAL_BOOL;
            }
            if (binary->op_type == OP_AND || binary->op_type == OP_OR) {
                return LITERAL_BOOL;
            }
            enum LiteralType left_type = expression_type(context, binary->left);
            enum LiteralType right_type = expression_type(context, binary->right);
            if (binary->op_type == OP_ADD &&
                left_type == LITERAL_STRING && right_type == LITERAL_STRING) {
                return LITERAL_STRING;
            }
            if (is_float_type(left_type) || is_float_type(right_type)) {
                return common_float_type(left_type, right_type);
            }
            return common_integer_type(left_type, right_type);
        }
        default:
            return default_integer_type();
    }
}

// 在整数类型之间执行扩展、截断或转 bool。
static LLVMValueRef cast_integer(CodeGenContext *context, LLVMValueRef value,
                                 enum LiteralType source, enum LiteralType target) {
    if (!value || source == target) return value;
    if (!is_integer_type(source) || !is_integer_type(target)) return value;

    unsigned source_bits = integer_type_bits(source);
    unsigned target_bits = integer_type_bits(target);
    LLVMTypeRef target_type = get_llvm_type(context, target);

    if (target == LITERAL_BOOL && source_bits != 1) {
        LLVMValueRef zero = LLVMConstInt(LLVMTypeOf(value), 0, 0);
        return LLVMBuildICmp(context->builder, LLVMIntNE, value, zero, "to_bool");
    }
    if (source_bits == target_bits) return value;
    if (source_bits > target_bits) {
        return LLVMBuildTrunc(context->builder, value, target_type, "int_trunc");
    }
    if (is_unsigned_type(source)) {
        return LLVMBuildZExt(context->builder, value, target_type, "int_zext");
    }
    return LLVMBuildSExt(context->builder, value, target_type, "int_sext");
}

// 根据目标类型执行标量转换；支持整数扩展/截断、f32/f64 互转和 int -> float。
static LLVMValueRef cast_value(CodeGenContext *context, LLVMValueRef value,
                               enum LiteralType source, enum LiteralType target) {
    if (source == LITERAL_STRING && target == LITERAL_C_STRING) {
        // 隐式方向只提取 data；String 的缓冲区约定保证末尾已有兼容 C 的 NUL。
        return string_data(context, value, "c_string_data");
    }
    if (is_integer_type(source) && is_integer_type(target)) {
        return cast_integer(context, value, source, target);
    }
    if (is_integer_type(source) && is_float_type(target)) {
        LLVMTypeRef target_type = get_llvm_type(context, target);
        return is_unsigned_type(source)
            ? LLVMBuildUIToFP(context->builder, value, target_type, "uint_to_float")
            : LLVMBuildSIToFP(context->builder, value, target_type, "int_to_float");
    }
    if (is_float_type(source) && is_float_type(target)) {
        if (source == target) return value;
        if (target == LITERAL_F64) {
            return LLVMBuildFPExt(context->builder, value, get_llvm_type(context, target),
                                  "float_ext");
        }
        if (target == LITERAL_F32 || target == LITERAL_FLOAT) {
            return LLVMBuildFPTrunc(context->builder, value, get_llvm_type(context, target),
                                    "float_trunc");
        }
    }
    return value;
}

static LLVMValueRef generate_expression(CodeGenContext *context, ASTNode *expression);
static LLVMValueRef generate_cast_expression(CodeGenContext *context, CastNode *cast);
static LLVMValueRef generate_function_call(CodeGenContext *context, FunctionCallNode *call);
static LLVMTypeRef function_tap_return_type(
    CodeGenContext *context, FunctionNode *function);
static LLVMTypeRef function_tap_param_type(
    CodeGenContext *context, FunctionNode *function, unsigned index);
static LLVMValueRef generate_variant_value(
    CodeGenContext *context, const char *struct_name,
    EnumNode *enum_node, EnumVariantNode *variant,
    ASTNode *arguments, const char *filename, int line, int column);
static LLVMValueRef generate_logical_binary(CodeGenContext *context, BinaryOpNode *binary);
static LLVMValueRef condition_value(CodeGenContext *context, ASTNode *condition);
static LLVMValueRef generate_integer_binary(CodeGenContext *context, BinaryOpNode *binary,
                                            enum LiteralType operand_type);
static LLVMValueRef generate_float_binary(CodeGenContext *context, BinaryOpNode *binary,
                                          enum LiteralType operand_type);
static LLVMValueRef generate_array_value(
    CodeGenContext *context, ASTNode *expression, const VarTypeNode *expected_type);
static unsigned function_param_count(FunctionNode *function);
static LLVMValueRef promote_variadic_argument(CodeGenContext *context, ASTNode *expression);
static LLVMValueRef generate_auto_format_print(CodeGenContext *context, FunctionCallNode *call);
static void validate_var_type(CodeGenContext *context, VarTypeNode *type);

// 取出整数字面量的数值。bool 字面量写入的是 union 的 bool_value（4 字节），
// 直接按 int_value（8 字节）读会带进未初始化的高位字节，因此按类型选正确的成员。
static uint64_t literal_integer_value(const LiteralNode *literal) {
    if (literal->literal_type == LITERAL_BOOL) {
        return literal->value.bool_value != 0 ? 1 : 0;
    }
    if (literal->literal_type == LITERAL_CHAR) {
        return literal->value.char_value;
    }
    return literal->value.int_value;
}

// 根据整数字面量原文或数值构造指定整数类型的 LLVM 常量。
static LLVMValueRef integer_constant(CodeGenContext *context, LiteralNode *literal,
                                     enum LiteralType type) {
    LLVMTypeRef llvm_type = get_llvm_type(context, type);
    if (literal->integer_text) {
        return LLVMConstIntOfStringAndSize(llvm_type, literal->integer_text,
                                          (unsigned)strlen(literal->integer_text), 10);
    }
    return LLVMConstInt(llvm_type, literal_integer_value(literal), 0);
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
                    function_base_name(struct_node->name), init->name); // 中文：结构体没有该字段
        }
        // 初始化值必须和字段类型匹配。不查的话宽度不符的值会按错误布局写进去，**静默冲掉
        // 相邻字段**：`struct P { x: i32, y: i32 }` 写 `P { x: "hello", y: 7 }`，
        // 8 字节的指针塞进 4 字节的 x，把 y 从 7 变成 1。
        // 位置报在字段名上（parse_struct_literal 会给 StructInitFieldNode 盖章），
        // 比指到值那边更清楚是哪个字段出的问题。
        if (field->field_type && !is_generic_type_parameter(struct_node, field->field_type) &&
            !expression_assignable_to(context, init->expression, field->field_type)) {
            report_error((const ASTNode *)init_node, "struct '%s' field '%s' type mismatch",
                    function_base_name(struct_node->name), init->name); // 中文：结构体字段类型不匹配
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
    unsigned index = 0;
    for (ASTNode *field_node = struct_node->fields;
         field_node; field_node = field_node->next, index++) {
        StructFieldNode *field = (StructFieldNode *)field_node;
        StructInitFieldNode *init = find_struct_init_field(literal, field->name);
        LLVMValueRef field_value =
            generate_expression_for_type(context, init->expression, field->field_type);
        // 字段初始化按值收：`Holder { inner: v }` 把 v 的值搬进了结构体。
        note_expression_moved(context, init->expression, field->field_type);
        value = LLVMBuildInsertValue(
            context->builder, value, field_value, index, "struct_insert");
    }
    return value;
}

// 按目标标量类型生成表达式，并在必要时执行类型转换。
static LLVMValueRef generate_expression_as(CodeGenContext *context, ASTNode *expression,
                                           enum LiteralType target) {
    // 标量目标也要拦一下：变量声明的标量分支走的是这里，不是 generate_expression_for_type。
    if (expression && expression->type == NODE_MATCH_STATEMENT &&
        match_is_expression((MatchStatementNode *)expression)) {
        VarTypeNode *target_type = create_var_type(target);
        LLVMValueRef value = generate_match_expression(
            context, (MatchStatementNode *)expression, target_type);
        free_ast((ASTNode *)target_type);
        return value;
    }
    // 标量目标也要拦：变量声明的标量分支走这里，不是 generate_expression_for_type。
    if (expression && expression->type == NODE_TRY) {
        VarTypeNode *target_type = create_var_type(target);
        LLVMValueRef value = generate_try_expression(
            context, (TryNode *)expression, target_type);
        free_ast((ASTNode *)target_type);
        return value;
    }
    if (expression && expression->type == NODE_LITERAL && is_integer_type(target)) {
        LiteralNode *literal = (LiteralNode *)expression;
        if (is_integer_type(literal->literal_type)) {
            return integer_constant(context, literal, target);
        }
    }
    if (expression && expression->type == NODE_BINARY_OP && is_integer_type(target)) {
        BinaryOpNode *binary = (BinaryOpNode *)expression;
        if (binary->op_type >= OP_ADD && binary->op_type <= OP_MODULO) {
            enum LiteralType left_operand = expression_type(context, binary->left);
            enum LiteralType right_operand = expression_type(context, binary->right);
            // Do not send string (or other non-integer) arithmetic through the integer
            // fast path. Besides producing invalid pointer arithmetic for `string + int`,
            // that path would bypass the operator-specific diagnostic in generate_expression.
            if (!is_integer_type(left_operand) || !is_integer_type(right_operand)) {
                enum LiteralType source = expression_type(context, expression);
                return cast_value(context, generate_expression(context, expression), source, target);
            }
            // 窄目标类型不能改变表达式本身的求值宽度：先把表达式按它自己的自然类型求值，
            // 再截断到目标类型。只有目标更宽时才直接用目标类型，这样 i128 这类宽字面量
            // 仍能在宽类型下参与运算而不丢失精度。
            enum LiteralType natural = expression_type(context, expression);
            enum LiteralType operand =
                integer_type_bits(target) > integer_type_bits(natural) ? target : natural;
            LLVMValueRef value = generate_integer_binary(context, binary, operand);
            return cast_value(context, value, operand, target);
        }
    }

    enum LiteralType source = expression_type(context, expression);
    return cast_value(context, generate_expression(context, expression), source, target);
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

// 判断 match 是否为表达式形式：只要有一个分支带值就算。
static int match_is_expression(MatchStatementNode *match_node) {
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        if (((MatchArmNode *)node)->value) return 1;
    }
    return 0;
}

// 根据完整目标类型生成表达式，结构体和数组保留高层类型信息。
static LLVMValueRef generate_expression_for_type(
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

// 生成数组元素地址，同时执行运行时越界检查。
static LLVMValueRef generate_index_address(
    CodeGenContext *context, IndexExpressionNode *index_expression,
    const VarTypeNode **element_type_out) {
    LLVMValueRef array_address = NULL;
    LLVMValueRef pointer_value = NULL;
    const VarTypeNode *array_type = NULL;
    int is_pointer_index = 0;

    reject_string_index_target(
        context, (const ASTNode *)index_expression, index_expression->array);

    // 第一层下标从数组存储或指针值开始；后续下标从子数组地址继续。
    if (index_expression->array &&
        index_expression->array->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)index_expression->array)->name;
        Symbol *symbol = find_symbol(context, name);
        if (!symbol) {
            // `vec.data[i]` 里的 `vec.data` 已经是 NODE_FIELD_ACCESS，走下面
            // 「基是任意表达式」的分支；走到这里说明这个符号根本不存在。
            report_undefined_name(context, name,
                                  (const ASTNode *)index_expression);
        } else if (symbol->declared_type && symbol->declared_type->is_pointer) {
            // `&[T; N]`：引用承诺「恰好一个数组」，下标要按**数组元素**算 —— 先把
            // 指针值当成数组地址再走数组路径，这样才有边界检查。当成 `*T` 做指针算术
            // 的话 `r[i]` 会按整个数组跨步，既没有检查、语义也不对。
            if (symbol->declared_type->is_reference &&
                symbol->declared_type->element_type &&
                symbol->declared_type->element_type->is_array) {
                array_type = symbol->declared_type->element_type;
                array_address = LLVMBuildLoad2(
                    context->builder,
                    get_llvm_var_type(context, symbol->declared_type), symbol->value,
                    "loaded_reference_array");
                is_pointer_index = 0;
            } else {
                array_type = symbol->declared_type;
                pointer_value = LLVMBuildLoad2(
                    context->builder, get_llvm_var_type(context, array_type),
                    symbol->value, "loaded_pointer");
                is_pointer_index = 1;
            }
        } else if (symbol->array_type) {
            array_address = symbol->value;
            array_type = symbol->array_type;
        } else {
            if (symbol->type == LITERAL_STRING) {
                report_string_indexing((const ASTNode *)index_expression, name);
            }
            report_error((const ASTNode *)index_expression, "variable '%s' is not an array or pointer", name); // 中文：变量不是数组或指针
        }
    } else if (index_expression->array &&
               index_expression->array->type == NODE_INDEX_EXPRESSION) {
        array_address = generate_index_address(
            context, (IndexExpressionNode *)index_expression->array, &array_type);
        if (array_type->is_pointer) {
            pointer_value = LLVMBuildLoad2(
                context->builder, get_llvm_var_type(context, array_type),
                array_address, "loaded_nested_pointer");
            is_pointer_index = 1;
        } else if (!array_type->is_array) {
            if (array_type->type == LITERAL_STRING) {
                report_string_indexing((const ASTNode *)index_expression, "value");
            }
            report_error((const ASTNode *)index_expression, "index target is not an array or pointer"); // 中文：索引目标不是数组或指针
        }
    } else if (index_expression->array &&
               index_expression->array->type == NODE_FUNCTION_CALL) {
        FunctionCallNode *call = (FunctionCallNode *)index_expression->array;
        FunctionNode *function = resolve_call_function(context, call);
        array_type = function_return_var_type(function);
        if (array_type && array_type->is_pointer) {
            pointer_value = generate_function_call(context, call);
            is_pointer_index = 1;
        } else if (array_type && array_type->is_array) {
            LLVMTypeRef llvm_array_type = get_llvm_var_type(context, array_type);
            array_address = create_entry_alloca(context, llvm_array_type, "array_return_tmp");
            LLVMBuildStore(context->builder, generate_function_call(context, call), array_address);
        } else {
            report_error((const ASTNode *)index_expression, "function '%s' does not return an array or pointer", function_display_name(function)); // 中文：函数不返回数组或指针
        }
    } else if (index_expression->array &&
               index_expression->array->type == NODE_FIELD_ACCESS) {
        // `holder.ptr[i]`、`vec.data[vec.len]`：字段本身就是数组或指针。
        //
        // 先把 `expression_full_type` 跑一遍（它会把结果缓存进节点的 resolved_type），
        // 然后直接用缓存：那个指针归 AST 所有，这里不能释放；函数返回的克隆要释放。
        ASTNode *base = index_expression->array;
        array_address = expression_address(context, base);
        free_ast((ASTNode *)expression_full_type(context, base));
        array_type = base->resolved_type;
        if (array_type && array_type->is_pointer) {
            if (array_address) {
                pointer_value = LLVMBuildLoad2(
                    context->builder, get_llvm_var_type(context, array_type),
                    array_address, "loaded_field_pointer");
                is_pointer_index = 1;
            }
        } else if (array_type && !array_type->is_array) {
            if (array_type->type == LITERAL_STRING) {
                report_string_indexing((const ASTNode *)index_expression, "value");
            }
            report_error((const ASTNode *)index_expression,
                         "index target is not an array or pointer"); // 中文：索引目标不是数组或指针
        }
    } else {
        report_error((const ASTNode *)index_expression, "invalid array or pointer index target"); // 中文：数组或指针索引目标无效
    }

    // 解引用之前先挡空指针。放在这里（而不是 GEP 前）是为了让检查发生在**下标求值
    // 之前** —— `p[f()]` 里基指针是 null 时不该先跑 f()。
    //
    // 引用（`&T` / `&mut T`）跳过：它们只能由 `&x` 产生，构造上不可能为空，而
    // borrow.md 承诺「借用检查不产生运行时开销」。裸指针 `*T` 才需要挡。
    if (is_pointer_index && !array_type->is_reference) {
        emit_null_guard(context, pointer_value, (const ASTNode *)index_expression);
    }

    // `&T` / `&mut T`（T 不是数组）承诺「恰好一个 T」，所以下标只能是 0。
    //
    // 指针下标没有边界检查（`p[1]` 就是 `*(p + 1)`），对「单个对象」的引用来说任何
    // 非零下标都是越界访问，会静默写坏内存。`*T` 不受这条约束：裸指针本来就是
    // 「我知道自己在干什么」，malloc 出来的块靠 `values[i]` 访问，禁掉会打死
    // std.memory / std.vec。
    if (is_pointer_index && array_type && array_type->is_reference &&
        !(array_type->element_type && array_type->element_type->is_array) &&
        !is_literal_zero(index_expression->index)) {
        report_error((const ASTNode *)index_expression,
                     "a reference to a single value can only be indexed with [0]; "
                     "dereference it with '*' instead");
        // 中文：指向单个值的引用只能用 [0] 下标，请改用 * 解引用
    }

    // 固定长度数组的每一维都会根据下标有无符号执行上下界检查。
    enum LiteralType index_type = expression_type(context, index_expression->index);
    if (!is_integer_type(index_type) || integer_type_bits(index_type) > 64) {
        report_error((const ASTNode *)index_expression, "index must be an integer of at most 64 bits"); // 中文：下标必须是最多 64 位的整数
    }

    LLVMValueRef raw_index = generate_expression(context, index_expression->index);
    enum LiteralType check_type = is_unsigned_type(index_type) ? LITERAL_U64 : LITERAL_I64;
    LLVMValueRef index = cast_integer(context, raw_index, index_type, check_type);
    LLVMTypeRef index_llvm_type = get_llvm_type(context, check_type);

    if (is_pointer_index) {
        if (element_type_out) *element_type_out = array_type->element_type;
        LLVMTypeRef element_llvm_type = get_llvm_var_type(context, array_type->element_type);
        return LLVMBuildGEP2(context->builder, element_llvm_type, pointer_value,
                             &index, 1, "pointer_element_ptr");
    }

    LLVMValueRef zero = LLVMConstInt(index_llvm_type, 0, 0);
    LLVMValueRef length = LLVMConstInt(index_llvm_type, array_type->array_length, 0);
    LLVMValueRef lower_ok = is_unsigned_type(index_type)
        ? LLVMConstInt(LLVMInt1TypeInContext(context->context), 1, 0)
        : LLVMBuildICmp(context->builder, LLVMIntSGE, index, zero, "array_index_nonnegative");
    LLVMValueRef upper_ok = LLVMBuildICmp(
        context->builder,
        is_unsigned_type(index_type) ? LLVMIntULT : LLVMIntSLT,
        index, length, "array_index_in_range");
    LLVMValueRef in_bounds = LLVMBuildAnd(
        context->builder, lower_ok, upper_ok, "array_index_valid");

    LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef pass_block =
        LLVMAppendBasicBlockInContext(context->context, function, "array_index_pass");
    LLVMBasicBlockRef fail_block =
        LLVMAppendBasicBlockInContext(context->context, function, "array_index_fail");
    LLVMBuildCondBr(context->builder, in_bounds, pass_block, fail_block);

    LLVMPositionBuilderAtEnd(context->builder, fail_block);
    // 运行时消息带上源码位置，和空指针守卫保持一致：只有一句 "Array index out of
    // bounds" 时用户还得自己找是哪个下标。
    char bounds_message[1024];
    if (index_expression && index_expression->base.loc.file) {
        snprintf(bounds_message, sizeof(bounds_message),
                 "Array index out of bounds: index=%%lld, length=%%llu at %s:%u:%u\n",
                 index_expression->base.loc.file,
                 (unsigned)index_expression->base.loc.line,
                 (unsigned)index_expression->base.loc.column);
    } else {
        snprintf(bounds_message, sizeof(bounds_message),
                 "Array index out of bounds: index=%%lld, length=%%llu\n");
    }
    LLVMValueRef printf_arguments[3] = {
        LLVMBuildGlobalStringPtr(context->builder, bounds_message, "array_bounds_format"), // 中文：数组下标越界：下标、长度
        index,
        LLVMConstInt(LLVMInt64TypeInContext(context->context), array_type->array_length, 0)
    };
    LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                   printf_arguments, 3, "array_bounds_printf");
    LLVMValueRef exit_argument =
        LLVMConstInt(LLVMInt32TypeInContext(context->context), 1, 0);
    LLVMBuildCall2(context->builder, context->exit_type, context->exit_func,
                   &exit_argument, 1, "");
    LLVMBuildUnreachable(context->builder);

    LLVMPositionBuilderAtEnd(context->builder, pass_block);
    LLVMTypeRef llvm_array_type = get_llvm_var_type(context, array_type);
    LLVMValueRef indexes[2] = {
        LLVMConstInt(LLVMInt64TypeInContext(context->context), 0, 0),
        index
    };
    if (element_type_out) *element_type_out = array_type->element_type;
    return LLVMBuildGEP2(context->builder, llvm_array_type, array_address,
                         indexes, 2, "array_element_ptr");
}

// 取可寻址表达式的地址（左值）：标识符、名字式字段（`a.b`）、索引、字段访问。
//
// 函数调用结果是右值、没有稳定地址，这里给它开一个临时槽存下来再返回槽地址 ——
// `make().x` 这类写法就靠这一步。不可寻址的表达式返回 NULL，由调用方报错。
static LLVMValueRef expression_address(
    CodeGenContext *context, ASTNode *expression) {
    if (!expression) return NULL;

    switch (expression->type) {
        case NODE_IDENTIFIER:
            // 局部变量、单层字段、多级字段都在这里面。
            return named_value_address(
                context, ((IdentifierNode *)expression)->name);
        case NODE_INDEX_EXPRESSION:
            return generate_index_address(
                context, (IndexExpressionNode *)expression, NULL);
        case NODE_FIELD_ACCESS: {
            FieldAccessNode *access = (FieldAccessNode *)expression;
            LLVMValueRef object_address = expression_address(context, access->object);
            if (!object_address) return NULL;
            VarTypeNode *object_type = expression_full_type(context, access->object);
            StructNode *struct_node =
                object_type && object_type->struct_name
                    ? tap_find_struct(context->program, object_type->struct_name)
                    : NULL;
            if (!struct_node) {
                free_ast((ASTNode *)object_type);
                return NULL;
            }
            unsigned index = 0;
            StructFieldNode *field =
                tap_find_struct_field(struct_node, access->field, &index);
            if (!field) {
                free_ast((ASTNode *)object_type);
                return NULL;
            }
            LLVMTypeRef struct_type =
                get_llvm_struct_type_by_name(context, struct_node->name);

            // 接收者是 `*T` / `&T` 时，object_address 指向的是**存指针的那个槽**，
            // 必须先 load 出指针值再 GEP。少了这一步会拿栈上相邻的垃圾当结构体
            // 本体去算字段偏移 —— 编译通过、运行不崩、值全错。
            // （`make().x` 里 make 返回 `*P` 就是这条路径。）
            LLVMValueRef base = object_address;
            if (object_type->is_pointer) {
                base = LLVMBuildLoad2(context->builder,
                                      LLVMPointerType(struct_type, 0),
                                      object_address, "field_access_base");
                // 裸指针可能是 null；引用构造上非空，且借用体系承诺零运行时开销。
                if (!object_type->is_reference) {
                    // 位置指**接收者**：空指针是 `p` 的事，不是 `.x` 的事。字段访问
                    // 节点的章盖在字段名上（「没有这个字段」要用它），所以这里显式
                    // 换成接收者的位置，取不到再退回本节点。
                    const ASTNode *guard_node = (access->object && access->object->loc.file)
                        ? access->object : (const ASTNode *)expression;
                    emit_null_guard(context, base, guard_node);
                }
            }
            free_ast((ASTNode *)object_type);
            return LLVMBuildStructGEP2(context->builder, struct_type,
                                       base, index, "field_access_ptr");
        }
        case NODE_FUNCTION_CALL: {
            // 调用结果是右值：先存进临时槽，后续的字段访问才有地址可用。
            VarTypeNode *type = expression_full_type(context, expression);
            int is_struct = type && type->struct_name;
            if (!is_struct) {
                free_ast((ASTNode *)type);
                return NULL;
            }
            LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
            free_ast((ASTNode *)type);
            LLVMValueRef slot =
                create_entry_alloca(context, llvm_type, "call_result_slot");
            LLVMValueRef value = generate_expression(context, expression);
            LLVMBuildStore(context->builder, value, slot);
            return slot;
        }
        default:
            return NULL;
    }
}

// 生成可寻址表达式的地址，并阻止通过引用修改常量。
static LLVMValueRef generate_reference(
    CodeGenContext *context, ReferenceNode *reference) {
    ASTNode *target = reference ? reference->target : NULL;
    if (target && target->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)target)->name;
        Symbol *symbol = find_symbol(context, name);
        if (symbol) {
            if (symbol->is_const) {
                report_error((const ASTNode *)reference, "cannot take mutable reference to constant '%s'",
                        name); // 中文：不能取得常量的可写引用
            }
            return symbol->value;
        }

        // `&some_function`：LLVM 里函数名本身就是地址，直接拿来当函数指针用。
        FunctionNode *function = find_function(context, name);
        if (function) {
            LLVMValueRef llvm_function = LLVMGetNamedFunction(
                context->module, llvm_call_name(function->name));
            if (llvm_function) return llvm_function;
        }
    }

    if (target && target->type == NODE_INDEX_EXPRESSION) {
        const char *base_name = index_base_name(target);
        Symbol *symbol = base_name ? find_symbol(context, base_name) : NULL;
        if (symbol && symbol->is_const) {
            report_error((const ASTNode *)reference, "cannot take mutable reference to constant '%s'",
                    base_name); // 中文：不能取得常量元素的可写引用
        }
        return generate_index_address(
            context, (IndexExpressionNode *)target, NULL);
    }

    if (target && target->type == NODE_FIELD_ACCESS) {
        // 字段链：`&p.x`、`&self.inner.value`。常量检查要看链的根 ——
        // `&CONST.name` 拿的是常量的地址，和 `&CONST` 一样不允许。
        ASTNode *root = target;
        while (root && root->type == NODE_FIELD_ACCESS) {
            root = ((FieldAccessNode *)root)->object;
        }
        if (root && root->type == NODE_IDENTIFIER) {
            Symbol *symbol = find_symbol(context, ((IdentifierNode *)root)->name);
            if (symbol && symbol->is_const) {
                report_error((const ASTNode *)reference,
                             "cannot take mutable reference to constant '%s'",
                             symbol->name); // 中文：不能取得常量字段的可写引用
            }
        }
        // expression_address 已经处理了「接收者是指针要先 load」「裸指针空指针检查」
        // 这些细节，直接复用，别再写一份。
        LLVMValueRef address = expression_address(context, target);
        if (address) return address;
    }

    if (target && target->type == NODE_DEREFERENCE) {
        // `&*p`：机器码上「解引用再取地址」就是恒等，直接把 p 拿来用。
        // 空指针检查仍然生成 —— `&*null` 和 `*null` 一样是未定义行为，
        // 只是这里不求值、只取地址，容易让人以为「不会碰内存所以安全」。
        DereferenceNode *dereference = (DereferenceNode *)target;
        LLVMValueRef pointer = generate_expression(context, dereference->operand);
        if (pointer) {
            emit_null_guard(context, pointer, (const ASTNode *)reference);
        }
        return pointer;
    }

    report_error((const ASTNode *)reference, "reference target is not addressable"); // 中文：引用目标不可寻址
}

// emit_integer_guard 的定义在后面的数值守卫一节，解引用检查要用，先声明。
static void emit_integer_guard(CodeGenContext *context, LLVMValueRef condition,
                               const char *format, LLVMValueRef argument,
                               unsigned argument_count);

// 生成 `*p`：先求出指针值，再按元素类型 load。
//
// 只有取值走这里；`*p = x` 在 parser 里脱糖成 `p[0] = x`，走下标赋值的路径。
static LLVMValueRef generate_dereference(
    CodeGenContext *context, DereferenceNode *dereference) {
    VarTypeNode *pointer_type = expression_full_type(context, dereference->operand);
    if (!pointer_type || !pointer_type->is_pointer || !pointer_type->element_type) {
        free_ast((ASTNode *)pointer_type);
        report_error((const ASTNode *)dereference,
                     "cannot dereference a non-pointer expression"); // 中文：不能解引用非指针表达式
    }

    LLVMValueRef pointer = generate_expression(context, dereference->operand);

    // 解引用 null 在 C 里是未定义行为（通常直接段错误）。这里生成运行时检查，
    // 和除零、数组越界同一风格：明确报错退出，而不是崩在 SIGSEGV。
    emit_null_guard(context, pointer, (const ASTNode *)dereference);

    LLVMTypeRef element_type = get_llvm_var_type(context, pointer_type->element_type);
    free_ast((ASTNode *)pointer_type);
    return LLVMBuildLoad2(context->builder, element_type, pointer, "deref");
}

// `p == null` / `p != null`：null 按另一边的指针类型生成零值。
//
// 二元运算原本没有指针比较的专门分支（`p == p` 是靠 icmp 对指针合法「碰巧」work 的），
// 所以 null 必须在这里单独处理，否则它会被当成 i32 的 0 生成。
static LLVMValueRef generate_null_comparison(
    CodeGenContext *context, BinaryOpNode *binary) {
    if (binary->op_type != OP_EQUAL && binary->op_type != OP_NOT_EQUAL) {
        report_error((const ASTNode *)binary,
                     "null can only be compared with == or !="); // 中文：null 只能和 == / != 比较
    }

    ASTNode *pointer_side =
        is_null_literal(binary->left) ? binary->right : binary->left;
    VarTypeNode *pointer_type = expression_full_type(context, pointer_side);
    // 函数指针也能和 null 比（C 侧用 NULL 表示「不设置回调」）。
    if (!pointer_type ||
        (!pointer_type->is_pointer && !pointer_type->is_function_pointer)) {
        free_ast((ASTNode *)pointer_type);
        report_error((const ASTNode *)binary,
                     "null can only be compared with a pointer"); // 中文：null 只能和指针比较
    }

    LLVMValueRef pointer = generate_expression(context, pointer_side);
    LLVMValueRef null_value = LLVMConstNull(get_llvm_var_type(context, pointer_type));
    free_ast((ASTNode *)pointer_type);

    int is_equal = binary->op_type == OP_EQUAL;
    return LLVMBuildICmp(context->builder,
                         is_equal ? LLVMIntEQ : LLVMIntNE,
                         pointer, null_value,
                         is_equal ? "is_null" : "not_null");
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
static void emit_integer_guard(
    CodeGenContext *context, LLVMValueRef condition, const char *format,
    LLVMValueRef argument, unsigned argument_count) {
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
static void emit_null_guard(CodeGenContext *context, LLVMValueRef pointer,
                            const ASTNode *node) {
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

// 除法和取模的守卫：除数不能是 0；有符号还要挡住 MIN / -1（同样 UB，x86 上 SIGFPE、
// arm64 上回绕成 MIN）。分两次检查，除零优先报 —— 它是更常见的错误。
static void guard_division(
    CodeGenContext *context, LLVMValueRef left, LLVMValueRef right,
    enum LiteralType operand_type, int is_modulo) {
    LLVMTypeRef type = get_llvm_type(context, operand_type);
    LLVMValueRef zero = LLVMConstInt(type, 0, 0);
    LLVMValueRef divisor_nonzero =
        LLVMBuildICmp(context->builder, LLVMIntNE, right, zero, "divisor_nonzero");

    emit_integer_guard(context, divisor_nonzero,
        is_modulo ? "Integer modulo by zero\n" : "Division by zero\n", // 中文：除数为零
        NULL, 0);

    if (is_unsigned_type(operand_type)) return;

    unsigned bits = integer_type_bits(operand_type);
    // INT_MIN 按位构造。LLVM 21 的 C API 没有 LLVMConstShl，用
    // LLVMConstIntOfArbitraryPrecision 直接给「最高位是 1」的字面量，i128 也能覆盖。
    uint64_t min_words[2] = {0, 0};
    unsigned min_word = (bits - 1) / 64;
    min_words[min_word] = 1ULL << ((bits - 1) % 64);
    LLVMValueRef min_value =
        LLVMConstIntOfArbitraryPrecision(type, min_word + 1, min_words);
    LLVMValueRef minus_one = LLVMConstInt(type, ~0ULL, 1);
    LLVMValueRef left_is_min = LLVMBuildICmp(
        context->builder, LLVMIntEQ, left, min_value, "dividend_is_min");
    LLVMValueRef right_is_minus_one = LLVMBuildICmp(
        context->builder, LLVMIntEQ, right, minus_one, "divisor_is_minus_one");
    LLVMValueRef no_overflow = LLVMBuildNot(
        context->builder,
        LLVMBuildAnd(context->builder, left_is_min, right_is_minus_one,
                     "division_overflow"),
        "division_no_overflow");

    emit_integer_guard(context, no_overflow,
        is_modulo ? "Integer overflow in modulo\n" : "Integer overflow in division\n",
        NULL, 0);
}

// 移位的守卫：移位量必须小于操作数位宽。按**无符号**比较，负的移位量会变成巨大值，
// 一起被挡住。位宽取求值宽度（窄类型不改变求值宽度，见 docs/data-types.md）。
static void guard_shift(
    CodeGenContext *context, LLVMValueRef right,
    enum LiteralType operand_type, int is_left) {
    LLVMTypeRef type = get_llvm_type(context, operand_type);
    unsigned bits = integer_type_bits(operand_type);
    LLVMValueRef in_range = LLVMBuildICmp(
        context->builder, LLVMIntULT, right, LLVMConstInt(type, bits, 0),
        "shift_in_range");

    emit_integer_guard(context, in_range,
        is_left ? "Shift amount out of range in '<<': amount=%lld\n" // 中文：移位量超出位宽
                : "Shift amount out of range in '>>': amount=%lld\n",
        cast_integer(context, right, operand_type, LITERAL_I64), 1);
}

// 位运算只对整数有意义，浮点操作数要在分派处就拦下来，别落到通用报错。
static int is_bitwise_operator(enum BinaryOpType op) {
    return op == OP_BITWISE_AND || op == OP_BITWISE_OR || op == OP_BITWISE_XOR ||
           op == OP_SHIFT_LEFT || op == OP_SHIFT_RIGHT;
}

// 生成整数二元运算或比较表达式。
static LLVMValueRef generate_integer_binary(CodeGenContext *context, BinaryOpNode *binary,
                                            enum LiteralType operand_type) {
    LLVMValueRef left = generate_expression_as(context, binary->left, operand_type);
    LLVMValueRef right = generate_expression_as(context, binary->right, operand_type);

    switch (binary->op_type) {
        case OP_ADD: return LLVMBuildAdd(context->builder, left, right, "add_result");
        case OP_SUBTRACT: return LLVMBuildSub(context->builder, left, right, "sub_result");
        case OP_MULTIPLY: return LLVMBuildMul(context->builder, left, right, "mul_result");
        case OP_DIVIDE:
            guard_division(context, left, right, operand_type, 0);
            return is_unsigned_type(operand_type)
                ? LLVMBuildUDiv(context->builder, left, right, "udiv_result")
                : LLVMBuildSDiv(context->builder, left, right, "sdiv_result");
        case OP_MODULO:
            guard_division(context, left, right, operand_type, 1);
            return is_unsigned_type(operand_type)
                ? LLVMBuildURem(context->builder, left, right, "urem_result")
                : LLVMBuildSRem(context->builder, left, right, "srem_result");
        case OP_BITWISE_AND:
            return LLVMBuildAnd(context->builder, left, right, "and_result");
        case OP_BITWISE_OR:
            return LLVMBuildOr(context->builder, left, right, "or_result");
        case OP_BITWISE_XOR:
            return LLVMBuildXor(context->builder, left, right, "xor_result");
        case OP_SHIFT_LEFT:
            guard_shift(context, right, operand_type, 1);
            return LLVMBuildShl(context->builder, left, right, "shl_result");
        case OP_SHIFT_RIGHT:
            // 右移分算术和逻辑：有符号补符号位，无符号补零。
            guard_shift(context, right, operand_type, 0);
            return is_unsigned_type(operand_type)
                ? LLVMBuildLShr(context->builder, left, right, "lshr_result")
                : LLVMBuildAShr(context->builder, left, right, "ashr_result");
        case OP_EQUAL:
            return LLVMBuildICmp(context->builder, LLVMIntEQ, left, right, "eq_result");
        case OP_NOT_EQUAL:
            return LLVMBuildICmp(context->builder, LLVMIntNE, left, right, "ne_result");
        case OP_LESS_THAN:
            return LLVMBuildICmp(context->builder,
                is_unsigned_type(operand_type) ? LLVMIntULT : LLVMIntSLT,
                left, right, "lt_result");
        case OP_GREATER_THAN:
            return LLVMBuildICmp(context->builder,
                is_unsigned_type(operand_type) ? LLVMIntUGT : LLVMIntSGT,
                left, right, "gt_result");
        case OP_LESS_THAN_OR_EQUAL:
            return LLVMBuildICmp(context->builder,
                is_unsigned_type(operand_type) ? LLVMIntULE : LLVMIntSLE,
                left, right, "le_result");
        case OP_GREATER_THAN_OR_EQUAL:
            return LLVMBuildICmp(context->builder,
                is_unsigned_type(operand_type) ? LLVMIntUGE : LLVMIntSGE,
                left, right, "ge_result");
        default:
            report_error((const ASTNode *)binary, "unsupported binary operator"); // 中文：不支持的二元操作符
    }
}

// 生成浮点二元运算与比较。比较使用 ordered 谓词，NaN 参与比较时结果为 false。
static LLVMValueRef generate_float_binary(CodeGenContext *context, BinaryOpNode *binary,
                                          enum LiteralType operand_type) {
    LLVMValueRef left = generate_expression_as(context, binary->left, operand_type);
    LLVMValueRef right = generate_expression_as(context, binary->right, operand_type);

    switch (binary->op_type) {
        case OP_ADD: return LLVMBuildFAdd(context->builder, left, right, "fadd_result");
        case OP_SUBTRACT: return LLVMBuildFSub(context->builder, left, right, "fsub_result");
        case OP_MULTIPLY: return LLVMBuildFMul(context->builder, left, right, "fmul_result");
        case OP_DIVIDE: return LLVMBuildFDiv(context->builder, left, right, "fdiv_result");
        case OP_MODULO: return LLVMBuildFRem(context->builder, left, right, "frem_result");
        case OP_EQUAL:
            return LLVMBuildFCmp(context->builder, LLVMRealOEQ, left, right, "feq_result");
        case OP_NOT_EQUAL:
            return LLVMBuildFCmp(context->builder, LLVMRealONE, left, right, "fne_result");
        case OP_LESS_THAN:
            return LLVMBuildFCmp(context->builder, LLVMRealOLT, left, right, "flt_result");
        case OP_GREATER_THAN:
            return LLVMBuildFCmp(context->builder, LLVMRealOGT, left, right, "fgt_result");
        case OP_LESS_THAN_OR_EQUAL:
            return LLVMBuildFCmp(context->builder, LLVMRealOLE, left, right, "fle_result");
        case OP_GREATER_THAN_OR_EQUAL:
            return LLVMBuildFCmp(context->builder, LLVMRealOGE, left, right, "fge_result");
        default:
            report_error((const ASTNode *)binary, "unsupported binary operator"); // 中文：不支持的二元操作符
    }
}

// 生成 && / || 的短路求值：左侧结果决定是否需要求值右侧。
// && 左侧为假、|| 左侧为真时，右侧完全不求值。
static LLVMValueRef generate_logical_binary(CodeGenContext *context, BinaryOpNode *binary) {
    int is_and = binary->op_type == OP_AND;
    LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));

    LLVMBasicBlockRef rhs_block = LLVMAppendBasicBlockInContext(
        context->context, function, is_and ? "and_rhs" : "or_rhs");
    LLVMBasicBlockRef merge_block = LLVMAppendBasicBlockInContext(
        context->context, function, is_and ? "and_end" : "or_end");

    // 左侧本身可能含短路运算，求值后必须重新取当前基本块作为 phi 的前驱。
    LLVMValueRef left = condition_value(context, binary->left);
    LLVMBasicBlockRef left_block = LLVMGetInsertBlock(context->builder);

    if (is_and) {
        LLVMBuildCondBr(context->builder, left, rhs_block, merge_block);
    } else {
        LLVMBuildCondBr(context->builder, left, merge_block, rhs_block);
    }

    LLVMPositionBuilderAtEnd(context->builder, rhs_block);
    LLVMValueRef right = condition_value(context, binary->right);
    LLVMBasicBlockRef right_block = LLVMGetInsertBlock(context->builder);
    LLVMBuildBr(context->builder, merge_block);

    LLVMPositionBuilderAtEnd(context->builder, merge_block);
    LLVMTypeRef bool_type = LLVMInt1TypeInContext(context->context);
    LLVMValueRef phi = LLVMBuildPhi(context->builder, bool_type, "logical_result");
    LLVMValueRef incoming_values[2] = {
        LLVMConstInt(bool_type, is_and ? 0 : 1, 0),
        right
    };
    LLVMBasicBlockRef incoming_blocks[2] = {left_block, right_block};
    LLVMAddIncoming(phi, incoming_values, incoming_blocks, 2);
    return phi;
}

// 取一个 String **值**：表达式是 `&String` / `*String` 时先读一次。
//
// `expression_type` 对引用返回的是元素类型（`&String` 报成 String），所以凡是要把
// String 结构体整个用起来的地方（内建方法、`%s` 变参）都会把指针当成 `{ ptr, i64 }`
// 去取字段 —— LLVMBuildExtractValue 拿到指针会直接把编译器打崩。这里统一补一次
// 解引用，让 `print("%s", r)` / `r.len()` 这种写法按「读一眼指向的字符串」工作。
static LLVMValueRef generate_string_operand(CodeGenContext *context,
                                            ASTNode *expression) {
    LLVMValueRef value = generate_expression(context, expression);
    VarTypeNode *type = expression_full_type(context, expression);
    if (type && (type->is_reference || type->is_pointer) &&
        type->element_type && type->element_type->type == LITERAL_STRING) {
        value = LLVMBuildLoad2(context->builder,
                               get_llvm_type(context, LITERAL_STRING), value,
                               "string_operand");
    }
    if (type) free_ast((ASTNode *)type);
    return value;
}

// 解析字符串方法的接收者和用户参数。
static LLVMValueRef generate_string_receiver(
    CodeGenContext *context, FunctionCallNode *call, StringMethodKind method,
    unsigned expected_argument_count, ASTNode **arguments_out) {
    unsigned argument_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        argument_count++;
    }

    // 两种形态：显式接收者节点（`s.len()`、`holder.name.len()`），接收者不在实参列表里；
    // 字符串字面量上的内建写法（`"abc".contains(x)`），parser 把接收者塞成了第一个实参。
    unsigned user_argument_count = call->receiver
        ? argument_count
        : argument_count > 0 ? argument_count - 1 : 0;
    if (user_argument_count != expected_argument_count) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' expects %u arguments, but got %u",
                        string_method_name(method), expected_argument_count,
                        user_argument_count);
    }

    if (call->receiver) {
        // 接收者是任意表达式：字段链、调用结果、全局常量都走 generate_expression。
        *arguments_out = call->arguments;
        if (expression_type(context, call->receiver) != LITERAL_STRING) {
            report_error_at(call->filename, call->line, call->column,
                            "method '%s' is only available on String values",
                            string_method_name(method));
        }
        return generate_string_operand(context, call->receiver);
    }

    ASTNode *receiver_expression = call->arguments;
    if (!receiver_expression || expression_type(context, receiver_expression) != LITERAL_STRING) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' is only available on String values",
                        string_method_name(method));
    }
    *arguments_out = receiver_expression->next;
    return generate_string_operand(context, receiver_expression);
}

// 生成字符串 len() 计算，返回 UTF-8 字节长度。
static LLVMValueRef generate_string_length(
    CodeGenContext *context, LLVMValueRef string_value) {
    return string_length(context, string_value, "string_length");
}

// 按 Runtime 的指针式 String ABI 声明并调用一个 C 函数。
//
// Runtime 的 C ABI 一律用指针传 String（见 tap_runtime.h 的说明）：String 参数降成
// `ptr`，String 返回降成 `void` + 首个 `ptr` 出参。这样在 Win64 上不会踩到
// 「16 字节结构体按引用传 / sret 返回」和 LLVM 裸聚合寄存器传参之间的差异。
// return_type / parameter_types 传 tap 侧类型（String 是 `{ ptr, i64 }`）。
static LLVMValueRef call_runtime_function(
    CodeGenContext *context, const char *name, LLVMTypeRef return_type,
    LLVMValueRef *arguments, LLVMTypeRef *parameter_types, unsigned parameter_count) {
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    LLVMTypeRef string_pointer = LLVMPointerType(string_type, 0);
    int returns_string = return_type == string_type;
    unsigned leading = returns_string ? 1 : 0;

    unsigned lowered_count = parameter_count + leading;
    LLVMTypeRef *lowered_types = malloc(
        sizeof(LLVMTypeRef) * (lowered_count ? lowered_count : 1));
    if (returns_string) lowered_types[0] = string_pointer;
    for (unsigned i = 0; i < parameter_count; i++) {
        lowered_types[i + leading] =
            parameter_types[i] == string_type ? string_pointer : parameter_types[i];
    }
    LLVMTypeRef function_type = LLVMFunctionType(
        returns_string ? LLVMVoidTypeInContext(context->context) : return_type,
        lowered_types, lowered_count, 0);
    LLVMValueRef function = LLVMGetNamedFunction(context->module, name);
    if (!function || LLVMGlobalGetValueType(function) != function_type) {
        function = LLVMAddFunction(context->module, name, function_type);
    }
    free(lowered_types);

    LLVMValueRef *lowered_arguments = malloc(
        sizeof(LLVMValueRef) * (lowered_count ? lowered_count : 1));
    unsigned index = 0;
    LLVMValueRef result_slot = NULL;
    if (returns_string) {
        // 入口块分配：循环体内每轮都要复用同一个槽位，否则栈会随迭代次数线性增长
        // （8MB 默认栈下约 25 万次 String 调用后段错误）。
        result_slot = create_entry_alloca(context, string_type, "runtime_string_out");
        lowered_arguments[index++] = result_slot;
    }
    for (unsigned i = 0; i < parameter_count; i++) {
        if (parameter_types[i] == string_type) {
            LLVMValueRef slot = create_entry_alloca(
                context, string_type, "runtime_string_arg");
            LLVMBuildStore(context->builder, arguments[i], slot);
            lowered_arguments[index++] = slot;
        } else {
            lowered_arguments[index++] = arguments[i];
        }
    }
    LLVMTypeRef void_type = LLVMVoidTypeInContext(context->context);
    int returns_void = returns_string || return_type == void_type;
    LLVMValueRef call = LLVMBuildCall2(context->builder, function_type, function,
                                       lowered_arguments, lowered_count,
                                       returns_void ? "" : "runtime_call");
    free(lowered_arguments);
    if (returns_string) {
        LLVMValueRef result = LLVMBuildLoad2(
            context->builder, string_type, result_slot, "runtime_string_result");
        // 运行时返回的 String 是刚分配的 +1 引用：先记成当前语句的临时值，
        // 谁把它存进变量 / 字段 / 返回值，谁 retain；没人接管就在语句末 release。
        note_owned_temporary(context, result, context->string_type_node);
        return result;
    }
    return call;
}

// 生成显式标量转换。字符串转换通过 Runtime 的稳定 C ABI 完成，数值转换则使用 LLVM 原生指令。
static LLVMValueRef generate_cast_expression(CodeGenContext *context, CastNode *cast) {
    if (!cast || !is_scalar_var_type(cast->target_type)) {
        report_error_at(cast ? cast->filename : NULL,
                        cast ? cast->line : 0, cast ? cast->column : 0,
                        "cast target must be a scalar type");
    }

    enum LiteralType target = cast->target_type->type;
    VarTypeNode *source_full = expression_full_type(context, cast->expression);
    if (source_full && !is_scalar_var_type(source_full)) {
        report_error_at(cast->filename, cast->line, cast->column,
                        "cannot cast a non-scalar value to %s",
                        literal_type_name(target));
    }
    enum LiteralType source = source_full
        ? source_full->type : expression_type(context, cast->expression);
    free_ast((ASTNode *)source_full);
    LLVMValueRef value = generate_expression(context, cast->expression);

    if (source == LITERAL_STRING && target == LITERAL_C_STRING) {
        // 显式写 `as c_string` 与隐式传参采用同样的零复制 data 借用。
        return string_data(context, value, "c_string_cast");
    }
    if (source == LITERAL_C_STRING && target == LITERAL_STRING) {
        // 反方向没有长度信息，只能显式转换，并由 Runtime 扫描第一个 NUL。
        LLVMTypeRef parameter_types[1] = {
            get_llvm_type(context, LITERAL_C_STRING)
        };
        return call_runtime_function(
            context, "__tap_string_from_c", get_llvm_type(context, LITERAL_STRING),
            &value, parameter_types, 1);
    }

    if (source == LITERAL_STRING && is_integer_type(target)) {
        if (target == LITERAL_BOOL) {
            LLVMTypeRef parameter_types[1] = {get_llvm_type(context, LITERAL_STRING)};
            LLVMValueRef parsed = call_runtime_function(
                context, "__tap_parse_bool", get_llvm_type(context, LITERAL_I32),
                &value, parameter_types, 1);
            return LLVMBuildTrunc(context->builder, parsed,
                                  get_llvm_type(context, LITERAL_BOOL), "bool_cast");
        }
        if (target == LITERAL_I128 || target == LITERAL_U128) {
            LLVMTypeRef i64_type = get_llvm_type(context, LITERAL_U64);
            LLVMTypeRef i64_pointer_type = LLVMPointerType(i64_type, 0);
            LLVMTypeRef parameter_types[3] = {
                get_llvm_type(context, LITERAL_STRING), i64_pointer_type, i64_pointer_type
            };
            const char *runtime_name = target == LITERAL_I128
                ? "__tap_parse_i128" : "__tap_parse_u128";
            LLVMValueRef low_slot = create_entry_alloca(context, i64_type, "cast_i128_low");
            LLVMValueRef high_slot = create_entry_alloca(context, i64_type, "cast_i128_high");
            LLVMValueRef arguments[3] = {value, low_slot, high_slot};
            call_runtime_function(context, runtime_name,
                                  LLVMVoidTypeInContext(context->context),
                                  arguments, parameter_types, 3);
            LLVMValueRef low = LLVMBuildLoad2(context->builder, i64_type, low_slot,
                                              "parsed_i128_low");
            LLVMValueRef high = LLVMBuildLoad2(context->builder, i64_type, high_slot,
                                               "parsed_i128_high");
            LLVMTypeRef i128_type = get_llvm_type(context, target);
            LLVMValueRef high_wide = LLVMBuildZExt(context->builder, high, i128_type,
                                                   "parsed_i128_high_wide");
            LLVMValueRef shifted = LLVMBuildShl(
                context->builder, high_wide, LLVMConstInt(i128_type, 64, 0),
                "parsed_i128_shift");
            LLVMValueRef low_wide = LLVMBuildZExt(context->builder, low, i128_type,
                                                  "parsed_i128_low_wide");
            return LLVMBuildOr(context->builder, shifted, low_wide, "parsed_i128");
        }
        int is_unsigned = is_unsigned_type(target);
        enum LiteralType parsed_type = is_unsigned ? LITERAL_U64 : LITERAL_I64;
        const char *runtime_name = is_unsigned ? "__tap_parse_u64" : "__tap_parse_i64";
        LLVMTypeRef parameter_types[1] = {get_llvm_type(context, LITERAL_STRING)};
        LLVMValueRef parsed = call_runtime_function(
            context, runtime_name, get_llvm_type(context, parsed_type),
            &value, parameter_types, 1);
        return cast_integer(context, parsed, parsed_type, target);
    }

    if (source == LITERAL_CHAR && target == LITERAL_STRING) {
        LLVMTypeRef parameter_types[1] = {get_llvm_type(context, LITERAL_CHAR)};
        return call_runtime_function(
            context, "__tap_format_char", get_llvm_type(context, LITERAL_STRING),
            &value, parameter_types, 1);
    }
    if (is_integer_type(source) && target == LITERAL_STRING) {
        if (source == LITERAL_BOOL) {
            LLVMTypeRef parameter_types[1] = {get_llvm_type(context, LITERAL_I32)};
            LLVMValueRef bool_as_i32 = LLVMBuildZExt(
                context->builder, value, get_llvm_type(context, LITERAL_I32),
                "bool_for_format");
            return call_runtime_function(
                context, "__tap_format_bool", get_llvm_type(context, LITERAL_STRING),
                &bool_as_i32, parameter_types, 1);
        }
        if (source == LITERAL_I128 || source == LITERAL_U128) {
            LLVMTypeRef i64_type = get_llvm_type(context, LITERAL_U64);
            LLVMValueRef low = LLVMBuildTrunc(context->builder, value, i64_type,
                                              "format_i128_low");
            LLVMValueRef high_wide = LLVMBuildLShr(
                context->builder, value,
                LLVMConstInt(get_llvm_type(context, source), 64, 0),
                "format_i128_high_wide");
            LLVMValueRef high = LLVMBuildTrunc(context->builder, high_wide, i64_type,
                                               "format_i128_high");
            LLVMTypeRef parameter_types[2] = {i64_type, i64_type};
            const char *runtime_name = source == LITERAL_I128
                ? "__tap_format_i128" : "__tap_format_u128";
            LLVMValueRef arguments[2] = {low, high};
            return call_runtime_function(
                context, runtime_name, get_llvm_type(context, LITERAL_STRING),
                arguments, parameter_types, 2);
        }
        enum LiteralType format_type = is_unsigned_type(source)
            ? LITERAL_U64 : LITERAL_I64;
        const char *runtime_name = is_unsigned_type(source)
            ? "__tap_format_u64" : "__tap_format_i64";
        LLVMValueRef formatted_value = cast_integer(context, value, source, format_type);
        LLVMTypeRef parameter_types[1] = {get_llvm_type(context, format_type)};
        return call_runtime_function(
            context, runtime_name, get_llvm_type(context, LITERAL_STRING),
            &formatted_value, parameter_types, 1);
    }

    if (source == LITERAL_STRING && target == LITERAL_STRING) return value;
    if (is_float_type(source) && target == LITERAL_STRING) {
        enum LiteralType format_type = source == LITERAL_F64 ? LITERAL_F64 : LITERAL_F32;
        const char *runtime_name = source == LITERAL_F64
            ? "__tap_format_f64" : "__tap_format_f32";
        LLVMValueRef float_value = value;
        LLVMTypeRef parameter_types[1] = {get_llvm_type(context, format_type)};
        return call_runtime_function(
            context, runtime_name, get_llvm_type(context, LITERAL_STRING),
            &float_value, parameter_types, 1);
    }

    if (target == LITERAL_STRING || source == LITERAL_STRING ||
        target == LITERAL_C_STRING || source == LITERAL_C_STRING) {
        report_error_at(cast->filename, cast->line, cast->column,
                        "cannot cast %s to %s",
                        literal_type_name(source), literal_type_name(target));
    }
    if ((is_integer_type(source) && is_integer_type(target)) ||
        (is_integer_type(source) && is_float_type(target)) ||
        (is_float_type(source) && is_float_type(target))) {
        return cast_value(context, value, source, target);
    }
    report_error_at(cast->filename, cast->line, cast->column,
                    "cannot cast %s to %s",
                    literal_type_name(source), literal_type_name(target));
}

// 按 UTF-8 编码字节序生成字符串内容比较。
static LLVMValueRef generate_string_comparison(
    CodeGenContext *context, BinaryOpNode *binary) {
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    LLVMTypeRef parameter_types[2] = {string_type, string_type};
    LLVMValueRef left = generate_expression(context, binary->left);
    LLVMValueRef right = generate_expression(context, binary->right);
    LLVMValueRef arguments[2] = {left, right};
    LLVMValueRef result = call_runtime_function(
        context, "__tap_string_compare", get_llvm_type(context, LITERAL_I32),
        arguments, parameter_types, 2);
    LLVMValueRef zero = LLVMConstInt(get_llvm_type(context, LITERAL_I32), 0, 0);

    LLVMIntPredicate predicate;
    switch (binary->op_type) {
        case OP_EQUAL: predicate = LLVMIntEQ; break;
        case OP_NOT_EQUAL: predicate = LLVMIntNE; break;
        case OP_LESS_THAN: predicate = LLVMIntSLT; break;
        case OP_GREATER_THAN: predicate = LLVMIntSGT; break;
        case OP_LESS_THAN_OR_EQUAL: predicate = LLVMIntSLE; break;
        case OP_GREATER_THAN_OR_EQUAL: predicate = LLVMIntSGE; break;
        default:
            report_error((const ASTNode *)binary, "String values only support comparison operators");
    }
    return LLVMBuildICmp(
        context->builder, predicate, result, zero, "string_compare_result");
}

// 生成字符串拼接。结果由 Runtime 统一持有，和 String.slice / ByteVec.to_string 一样，
// 不需要 tap 侧手动释放。
static LLVMValueRef generate_string_concat(
    CodeGenContext *context, BinaryOpNode *binary) {
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    LLVMTypeRef parameter_types[2] = {string_type, string_type};
    LLVMValueRef arguments[2] = {
        generate_expression(context, binary->left),
        generate_expression(context, binary->right)
    };
    return call_runtime_function(
        context, "__tap_string_concat", string_type, arguments, parameter_types, 2);
}

// 字符串方法在诊断里的名字：显式接收者时 call->name 就是方法名；老形态从点号后面取；
// 字符串字面量上的内建写法（`"abc".contains(x)`）名字是内部符号。
static const char *string_method_label(const FunctionCallNode *call) {
    if (call->receiver) return call->name;
    return string_method_name(internal_string_method(call));
}

static LLVMValueRef generate_string_integer_argument(
    CodeGenContext *context, FunctionCallNode *call, ASTNode *argument,
    unsigned argument_index) {
    enum LiteralType type = expression_type(context, argument);
    if (!is_integer_type(type) || integer_type_bits(type) > 64) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' argument %u must be an integer of at most 64 bits",
                        string_method_label(call), argument_index);
    }
    return generate_expression_as(context, argument, LITERAL_I64);
}

// 生成内建字符串方法的 String 参数，并做类型检查。
static LLVMValueRef generate_string_string_argument(
    CodeGenContext *context, FunctionCallNode *call, ASTNode *argument,
    unsigned argument_index) {
    enum LiteralType type = expression_type(context, argument);
    if (type != LITERAL_STRING) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' argument %u must be a String value",
                        string_method_label(call), argument_index);
    }
    return generate_expression(context, argument);
}

// ---- 字符串引用计数 ----
//
// 语义约定（和 runtime 的 __tap_string_retain / __tap_string_release 配合）：
//   * Runtime 每分配一个字符串，引用计数是 1，这个「+1」属于表达式的结果；
//   * 谁把值放进了持久存储位置（变量、形参槽、字段、数组元素、返回值），谁就 retain；
//   * 语句结束时，没被任何存储位置接管的临时值统一 release；
//   * 存储位置销毁（作用域结束、覆写）时 release。
// 于是任意时刻每个活着的值都恰好有一份引用由它的持有者负责。

// 类型里是否含 String。指针 / 借用的目标不归本值所有，不参与递归。
static int type_contains_string(CodeGenContext *context, const VarTypeNode *type) {
    if (!type) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return 0;
    if (type->is_array) return type_contains_string(context, type->element_type);
    if (type->struct_name) {
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return 0;
        for (ASTNode *node = structure->fields; node; node = node->next) {
            if (type_contains_string(context, ((StructFieldNode *)node)->field_type)) {
                return 1;
            }
        }
        return 0;
    }
    return type->type == LITERAL_STRING;
}

static void emit_string_retain_call(CodeGenContext *context, LLVMValueRef value) {
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    call_runtime_function(context, "__tap_string_retain",
                          LLVMVoidTypeInContext(context->context),
                          &value, &string_type, 1);
}

static void emit_string_release_call(CodeGenContext *context, LLVMValueRef value) {
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    call_runtime_function(context, "__tap_string_release",
                          LLVMVoidTypeInContext(context->context),
                          &value, &string_type, 1);
}

static void emit_retain_value(CodeGenContext *context, LLVMValueRef value,
                              const VarTypeNode *type) {
    if (!value || !type_contains_string(context, type)) return;
    if (type->is_array) {
        for (uint64_t index = 0; index < type->array_length; index++) {
            LLVMValueRef element = LLVMBuildExtractValue(
                context->builder, value, (unsigned)index, "retain_element");
            emit_retain_value(context, element, type->element_type);
        }
        return;
    }
    if (type->struct_name) {
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return;
        unsigned index = 0;
        for (ASTNode *node = structure->fields; node; node = node->next, index++) {
            StructFieldNode *field = (StructFieldNode *)node;
            if (!type_contains_string(context, field->field_type)) continue;
            LLVMValueRef field_value = LLVMBuildExtractValue(
                context->builder, value, index, "retain_field");
            emit_retain_value(context, field_value, field->field_type);
        }
        return;
    }
    if (type->type == LITERAL_STRING) {
        emit_string_retain_call(context, value);
    }
}

// 当前基本块是否已经有终结指令。块被 return / break / continue 交出去之后不能再
// 追加指令，否则 IR 里终结指令会跑到块中间（LLVM 验证直接失败）。
static int current_block_terminated(CodeGenContext *context) {
    LLVMBasicBlockRef block = LLVMGetInsertBlock(context->builder);
    return block && LLVMGetBasicBlockTerminator(block) != NULL;
}

static void emit_release_value(CodeGenContext *context, LLVMValueRef value,
                               const VarTypeNode *type) {
    if (!value || !type_contains_string(context, type)) return;
    if (current_block_terminated(context)) return;
    if (type->is_array) {
        for (uint64_t index = 0; index < type->array_length; index++) {
            LLVMValueRef element = LLVMBuildExtractValue(
                context->builder, value, (unsigned)index, "release_element");
            emit_release_value(context, element, type->element_type);
        }
        return;
    }
    if (type->struct_name) {
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return;
        unsigned index = 0;
        for (ASTNode *node = structure->fields; node; node = node->next, index++) {
            StructFieldNode *field = (StructFieldNode *)node;
            if (!type_contains_string(context, field->field_type)) continue;
            LLVMValueRef field_value = LLVMBuildExtractValue(
                context->builder, value, index, "release_field");
            emit_release_value(context, field_value, field->field_type);
        }
        return;
    }
    if (type->type == LITERAL_STRING) {
        emit_string_release_call(context, value);
    }
}

static void emit_retain_slot(CodeGenContext *context, LLVMValueRef address,
                             const VarTypeNode *type) {
    if (!address || !type_contains_string(context, type)) return;
    LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
    LLVMValueRef loaded = LLVMBuildLoad2(
        context->builder, llvm_type, address, "retain_slot");
    emit_retain_value(context, loaded, type);
}

// ---- 自动析构（drop glue）----
//
// `owned` 结构体离开作用域时要把它握着的资源还回去。和 String 的引用计数不同，
// 这一层没有统一的内联实现：资源怎么释放只有类型自己知道，所以约定按
// `drop` → `free` → `close` 的顺序找它的析构函数。
//
// 三个名字对应 std 里既有的两种写法：`free` 按值收（调用即代表用完了），
// `close` 收 `&mut`（关完把句柄置空，重复关闭安全）。这张表必须和 generics.c 的
// owned_drop_names 一致 —— 那边负责把析构函数单态化出来，这边负责调用它。
static const char *const drop_glue_names[] = {"drop", "free", "close"};

// 这个类型自带的析构函数；不是 owned 结构体就返回 NULL。
static FunctionNode *type_drop_function(CodeGenContext *context,
                                        const VarTypeNode *type) {
    if (!context || !type) return NULL;
    if (type->is_pointer || type->is_reference || type->is_array ||
        type->is_function_pointer) return NULL;
    if (!type->struct_name) return NULL;
    StructNode *structure = tap_find_struct(context->program, type->struct_name);
    if (!structure || !structure->is_owned) return NULL;
    unsigned count = sizeof(drop_glue_names) / sizeof(*drop_glue_names);
    for (unsigned index = 0; index < count; index++) {
        FunctionNode *function = find_method_function(
            context, type, drop_glue_names[index], NULL);
        if (function && !function->is_extern && !function->is_variadic) {
            return function;
        }
    }
    return NULL;
}

// 这个类型离开作用域时是否有东西要还（含嵌套字段）。
static int type_is_droppable(CodeGenContext *context, const VarTypeNode *type) {
    if (!type) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return 0;
    if (type->is_array) return type_is_droppable(context, type->element_type);
    if (type->type == LITERAL_STRING) return 1;
    if (type->struct_name) {
        if (type_drop_function(context, type)) return 1;
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return 0;
        for (ASTNode *node = structure->fields; node; node = node->next) {
            if (type_is_droppable(context, ((StructFieldNode *)node)->field_type)) {
                return 1;
            }
        }
    }
    return 0;
}

// 调用一个 owned 类型的析构函数。
//
// 首参是 `&T` / `&mut T` 就传地址（`close(file: &mut File)` 要能改到变量本身，
// 把句柄置空）；按值收就 load 一份传过去（`free(vec: Vec<T>)` 只读指针字段）。
static void emit_owned_drop_call(CodeGenContext *context, LLVMValueRef address,
                                 const VarTypeNode *type, FunctionNode *drop) {
    LLVMValueRef function =
        LLVMGetNamedFunction(context->module, llvm_function_name(drop));
    if (!function) return;
    LLVMTypeRef function_type = LLVMGlobalGetValueType(function);
    const VarTypeNode *first = function_param_var_type(drop, 0);
    LLVMValueRef argument;
    if (first && (first->is_reference || first->is_pointer)) {
        argument = address;
    } else {
        argument = LLVMBuildLoad2(context->builder,
                                  get_llvm_var_type(context, type), address,
                                  "drop_value");
    }
    LLVMBuildCall2(context->builder, function_type, function, &argument, 1, "");
}

// 载荷枚举的析构：只有激活变体的载荷里有真值，其它变体在降级后的结构体里只是零值
// 占位。整段遍历所有字段会把零值当成真句柄 —— `Socket.fd == 0` 看着像有效 fd，一关
// 就把 stdin 关了。所以按 tag 分一遍支，只析构激活变体的字段。
static void emit_drop_enum_payloads(CodeGenContext *context, LLVMValueRef address,
                                    const char *named, StructNode *structure,
                                    int skip_owned,
                                    const unsigned char *moved_fields);

// 释放一个槽位持有的全部资源：String 引用计数、owned 结构体的析构、聚合的递归。
//
// owned 结构体只要找到了自己的析构函数就整体交给它，不再往下递归 —— 否则
// `StringBuilder { buffer: ByteVec }` 会先被字段释放一次、再被 `free` 释放一次。
static void emit_drop_slot_ex(CodeGenContext *context, LLVMValueRef address,
                              const VarTypeNode *type, int skip_owned,
                              const unsigned char *moved_fields) {
    if (!address || !type) return;
    if (current_block_terminated(context)) return;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return;
    if (type->is_array) {
        LLVMTypeRef array_type = get_llvm_var_type(context, type);
        LLVMValueRef zero = LLVMConstInt(
            LLVMInt32TypeInContext(context->context), 0, 0);
        for (uint64_t index = 0; index < type->array_length; index++) {
            LLVMValueRef element_index = LLVMConstInt(
                LLVMInt32TypeInContext(context->context), index, 0);
            LLVMValueRef indices[2] = {zero, element_index};
            LLVMValueRef element = LLVMBuildInBoundsGEP2(
                context->builder, array_type, address, indices, 2, "drop_element");
            emit_drop_slot_ex(context, element, type->element_type, skip_owned, NULL);
        }
        return;
    }
    if (type->type == LITERAL_STRING) {
        LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
        LLVMValueRef loaded = LLVMBuildLoad2(
            context->builder, string_type, address, "drop_string");
        emit_string_release_call(context, loaded);
        return;
    }
    // 名字可能落在 struct_name 或 enum_name 上（见 types.c 的说明）。
    const char *named = type->struct_name ? type->struct_name : type->enum_name;
    if (!named) return;
    if (!skip_owned) {
        FunctionNode *drop = type_drop_function(context, type);
        if (drop) {
            emit_owned_drop_call(context, address, type, drop);
            // String 字段的引用计数没有别的出口：retain / release 是编译器私有的
            // （runtime 里的 `__tap_string_*`，tap 侧没有公开 API），析构函数体里放不掉
            // 字段里那一份引用。所以调用完析构，再把 String 字段统一 release 一次 ——
            // 和普通 Copy 聚合的收尾完全一样。
            //
            // release 对「静态字符串 / 空值 / 已经释放过」都是幂等的（见 runtime.c），
            // 所以析构函数自己把字段置空或改成字面量也不会重复释放。std 里实现了 Drop
            // 的类型都没有 String 字段，这一步对它们是无操作。
            emit_release_string_fields(context, address, type);
            return;
        }
    }
    StructNode *structure = tap_find_struct(context->program, named);
    if (!structure) return;
    EnumNode *enumeration = struct_tagged_enum(context, named);
    if (enumeration && enumeration->has_payload) {
        emit_drop_enum_payloads(context, address, named, structure, skip_owned,
                                moved_fields);
        return;
    }
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, named);
    unsigned index = 0;
    for (ASTNode *node = structure->fields; node; node = node->next, index++) {
        StructFieldNode *field = (StructFieldNode *)node;
        if (!type_is_droppable(context, field->field_type)) continue;
        // 这个字段的值已经搬给别人了（match 的载荷绑定）：既不再放 String，
        // 也不再调它自己的析构 —— 那边的绑定会完整释放一次。
        if (moved_fields && moved_fields[index]) continue;
        LLVMValueRef field_address = LLVMBuildStructGEP2(
            context->builder, struct_type, address, index, "drop_field");
        emit_drop_slot_ex(context, field_address, field->field_type, skip_owned, NULL);
    }
}

// 释放一个槽位持有的全部资源。skip_owned 版本留给「owned 那部分已经搬走」的变量：
// 不再调用类型自己的析构函数，但 String 引用还是要放掉。
static void emit_drop_slot(CodeGenContext *context, LLVMValueRef address,
                           const VarTypeNode *type) {
    emit_drop_slot_ex(context, address, type, 0, NULL);
}

// 调用完类型自己的析构函数之后，放掉它字段里的 String 引用。
//
// 和「无析构函数的结构体」走同一套：String 是引用计数值，每个存储位置负责一份引用，
// 存储位置销毁就 release。区别只在于这里是在用户代码（drop）跑完之后补一次 ——
// 用户没法在 tap 里 release 一个 String，不补就必然漏。
static void emit_release_string_fields(CodeGenContext *context,
                                       LLVMValueRef address,
                                       const VarTypeNode *type) {
    if (!type_contains_string(context, type)) return;
    if (current_block_terminated(context)) return;
    LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
    LLVMValueRef value = LLVMBuildLoad2(context->builder, llvm_type, address,
                                        "drop_string_fields");
    emit_release_value(context, value, type);
}

// 按 tag 只析构激活变体的载荷字段。见前面的声明处说明。
static void emit_drop_enum_payloads(CodeGenContext *context, LLVMValueRef address,
                                    const char *named, StructNode *structure,
                                    int skip_owned,
                                    const unsigned char *moved_fields) {
    EnumNode *enumeration = struct_tagged_enum(context, named);
    if (!enumeration) return;
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, named);
    LLVMTypeRef i32_type = LLVMInt32TypeInContext(context->context);
    LLVMValueRef tag = LLVMBuildLoad2(context->builder, i32_type,
        LLVMBuildStructGEP2(context->builder, struct_type, address, 0,
                            "drop_tag_ptr"),
        "drop_tag");

    unsigned variant_count = 0;
    for (ASTNode *node = enumeration->variants; node; node = node->next) {
        variant_count++;
    }
    if (!variant_count) return;
    LLVMBasicBlockRef *blocks =
        malloc(sizeof(LLVMBasicBlockRef) * variant_count);
    if (!blocks) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    LLVMValueRef function =
        LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef end_block = LLVMAppendBasicBlockInContext(
        context->context, function, "drop_enum_end");
    LLVMValueRef dispatch =
        LLVMBuildSwitch(context->builder, tag, end_block, variant_count);

    unsigned index = 0;
    for (ASTNode *node = enumeration->variants; node; node = node->next, index++) {
        blocks[index] = LLVMAppendBasicBlockInContext(
            context->context, function, "drop_enum_arm");
        LLVMAddCase(dispatch,
                    LLVMConstInt(i32_type, ((EnumVariantNode *)node)->tag, 0),
                    blocks[index]);
    }

    index = 0;
    for (ASTNode *node = enumeration->variants; node; node = node->next, index++) {
        EnumVariantNode *variant = (EnumVariantNode *)node;
        LLVMPositionBuilderAtEnd(context->builder, blocks[index]);
        unsigned payload_count = variant_payload_count(variant);
        for (unsigned offset = 0; offset < payload_count; offset++) {
            unsigned field_index = variant->field_index + offset;
            StructFieldNode *field = struct_field_at(structure, field_index);
            if (!field || !type_is_droppable(context, field->field_type)) continue;
            if (moved_fields && moved_fields[field_index]) continue;
            LLVMValueRef field_address = LLVMBuildStructGEP2(
                context->builder, struct_type, address, field_index, "drop_payload");
            emit_drop_slot_ex(context, field_address, field->field_type, skip_owned,
                              NULL);
        }
        if (!current_block_terminated(context)) {
            LLVMBuildBr(context->builder, end_block);
        }
    }

    free(blocks);
    LLVMPositionBuilderAtEnd(context->builder, end_block);
}

// match 的载荷绑定是否接管这份值的所有权。
//
// 载荷是逐字段复制进绑定槽的，没有 retain：绑定的值和被匹配值里的那份指向同一块
// 缓冲区 / 同一个句柄，所以**只能有一方**负责释放。这里让绑定负责，被匹配值那边
// 按 moved_fields 跳过这些字段（见 compute_moved_payload_fields）。
//
// 含 String 的类型也算：String 的引用计数跟着字节一起被「搬」过去，绑定退出时
// release 一次，正好抵掉被匹配值当初的那一份。
static int binding_takes_ownership(CodeGenContext *context,
                                   const VarTypeNode *type) {
    if (!context || !type) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return 0;
    return tap_type_needs_drop(context->program, type);
}

// 被匹配值里哪些顶层字段已经搬进了分支绑定（见 Symbol.moved_fields）。
//
// 只有「这个分支的绑定数正好等于变体的载荷数」时才算整个字段搬走：少绑一个字段
// （`Kind.Pair(a, _)`）时另一个字段还留在被匹配值里，析构不能跳过它。
// 通配分支（没有变体名）不搬任何东西。
static unsigned char *compute_moved_payload_fields(MatchStatementNode *match_node,
                                                   StructNode *structure,
                                                   EnumNode *enum_node) {
    unsigned field_count = 0;
    for (ASTNode *node = structure->fields; node; node = node->next) field_count++;
    if (!field_count) return NULL;
    unsigned char *moved = calloc(field_count, 1);
    if (!moved) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        MatchArmNode *arm = (MatchArmNode *)node;
        if (!arm->variant_name) continue;
        EnumVariantNode *variant = find_enum_variant(enum_node, arm->variant_name);
        if (!variant) continue;
        unsigned bound = 0;
        for (ASTNode *binding = arm->bindings; binding; binding = binding->next) {
            bound++;
        }
        if (bound != variant_payload_count(variant)) continue;
        for (unsigned offset = 0; offset < bound; offset++) {
            moved[variant->field_index + offset] = 1;
        }
    }
    return moved;
}

// 这个函数本身是不是某个 owned 类型的析构函数（按名字认定：drop / free / close）。
//
// 自动析构生成的调用会落到它身上，而它按值收的首参就是「要释放的东西」本身 ——
// 那个形参不能再被自动析构一次，否则 `free(vec: Vec<T>)` 在退出时会调用自己，
// 直接变成无限递归。
static int function_is_drop_glue(const FunctionNode *function) {
    if (!function || function->is_extern) return 0;
    const char *base = function_base_name(function->name);
    if (!base) return 0;
    const char *suffix = strchr(base, '$');
    size_t length = suffix ? (size_t)(suffix - base) : strlen(base);
    unsigned count = sizeof(drop_glue_names) / sizeof(*drop_glue_names);
    for (unsigned index = 0; index < count; index++) {
        if (strlen(drop_glue_names[index]) == length &&
            strncmp(base, drop_glue_names[index], length) == 0) {
            return 1;
        }
    }
    return 0;
}

// 容器用的两个「逐元素析构」内建（std/memory.tp 里只声明、没有实现）。
//
// `Vec<T>` 的元素在堆上，什么时候析构元素只有容器自己知道；可 std 是 tap 写的，
// 写不出「对 T 调一次析构」这句话 —— 交给 Codegen：在调用点按实参的元素类型内联展开，
// 于是每个 `Vec<i32>` / `Vec<Vec<String>>` 都拿到恰好合适的释放代码。
//
//   1 = `__tap_drop_elements(data: *T, length: uint)` 逐元素析构
//   2 = `__tap_drop_ptr(slot: *T)` 只析构一个槽位
//
// 认名字 + 「不是 extern」：用户自己写同名函数时仍然是普通函数（有函数体才匹配），
// 只有 std/memory.tp 的这两个声明会被替换。
static int drop_intrinsic_kind(const FunctionNode *function) {
    if (!function || function->is_extern) return 0;
    if (method_name_matches(function->name, "__tap_drop_elements")) return 1;
    if (method_name_matches(function->name, "__tap_drop_ptr")) return 2;
    return 0;
}

// 记录「这个表达式把某个变量的值搬走了」。
//
// 两个来源：
//   * `let b = a;` / `f(a)` / `return a` —— 整值搬走；
//   * `let items = value.items;` —— 字段搬走。Codegen 不跟踪字段路径，只能把整个
//     变量标成已搬走：其余字段会漏一次释放，但不会 double free（和分支汇合同一个
//     取舍，方向都是「泄漏优于重复释放」）。
//
// Copy 类型不算搬走：String 是引用计数、标量是纯拷贝，标了反而漏掉一次 release。
static int note_expression_moved(CodeGenContext *context, ASTNode *expression,
                                 const VarTypeNode *target_type) {
    if (!context || !expression || !target_type) return 0;
    if (target_type->is_reference || target_type->is_pointer) return 0;
    ASTNode *root = expression;
    while (root && root->type == NODE_FIELD_ACCESS) {
        root = ((FieldAccessNode *)root)->object;
    }
    if (!root || root->type != NODE_IDENTIFIER) return 0;
    Symbol *symbol = find_symbol(context, ((IdentifierNode *)root)->name);
    if (!symbol || !symbol->declared_type) return 0;
    if (tap_type_is_copy(context->program, symbol->declared_type)) return 0;
    symbol->moved_away = 1;
    symbol->moved_owned = 1;
    return 1;
}

// 把一个「刚分配、还没被接管」的值记到当前语句的清单里。
static void note_owned_temporary(CodeGenContext *context, LLVMValueRef value,
                                 const VarTypeNode *type) {
    if (!value || !type || !type_contains_string(context, type)) return;
    PendingOwned *entry = malloc(sizeof(*entry));
    if (!entry) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    entry->value = value;
    // 类型要在清单里活到语句末。调用方给的往往是 AST 里的节点（活得够久），但
    // `generate_expression_as` 给 `?` / match 表达式的目标类型是当场 create 的、
    // 生成完就还掉的节点 —— 借用那个指针，flush 读到的是已经释放的内存，于是
    // `type_contains_string` 判断成「不含 String」，release 被静默跳过（漏一份引用）。
    entry->type = tap_type_clone(type);
    entry->next = context->pending_owned;
    context->pending_owned = entry;
}

// 临时值出清单：所有权转移（take）或语句末释放（flush）之后都不再需要它的类型。
static void free_pending_owned(PendingOwned *entry) {
    free_ast((ASTNode *)entry->type);
    free(entry);
}

// 把一个临时值从清单里摘出来，表示它已经被存储位置接管（所有权转移）。
// 摘到了就不需要再 retain：这个值本来就有 +1，转移后由目标位置负责。
static int take_pending_owned(CodeGenContext *context, LLVMValueRef value) {
    PendingOwned **link = &context->pending_owned;
    while (*link) {
        if ((*link)->value == value) {
            PendingOwned *entry = *link;
            *link = entry->next;
            free_pending_owned(entry);
            return 1;
        }
        link = &(*link)->next;
    }
    return 0;
}

// 语句结束：释放这一句里产生、但没被任何存储位置接管的临时值。
static void flush_owned_temporaries(CodeGenContext *context) {
    PendingOwned *entry = context->pending_owned;
    context->pending_owned = NULL;
    if (!entry) return;
    // 语句已经把控制流交出去（return / break / continue）时不能再插指令。
    LLVMBasicBlockRef block = LLVMGetInsertBlock(context->builder);
    int terminated = block && LLVMGetBasicBlockTerminator(block) != NULL;
    while (entry) {
        PendingOwned *next = entry->next;
        if (!terminated) {
            emit_release_value(context, entry->value, entry->type);
        }
        free_pending_owned(entry);
        entry = next;
    }
}

// 释放当前作用域链上所有仍活跃的局部变量（含形参）持有的引用。
//
// 在每个 return 之前调用：IR 里不同分支各自带一份 release，但执行路径上只会经过
// 其中一个；return 之后的语句本来也不可达，因此不会重复释放。
static void release_active_symbols(CodeGenContext *context) {
    for (Symbol *symbol = context->symbols; symbol; symbol = symbol->next) {
        if (!symbol->owns_value) continue;
        // 已经交给调用者的值不再归本地变量所有（`vec.free(v)` 之后 v 是空壳）。
        if (symbol->moved_away) continue;
        const VarTypeNode *type = symbol->declared_type
            ? symbol->declared_type
            : (symbol->type == LITERAL_STRING ? context->string_type_node : NULL);
        emit_drop_slot_ex(context, symbol->value, type, symbol->moved_owned,
                          symbol->moved_fields);
    }
}

// 释放符号表里从表头到 stop 之间的所有资源（不含 stop 那一项）。
//
// break / continue 会把控制流直接交出去，循环体块末尾的析构点根本走不到，
// 所以跳转前必须手动补一次 —— 否则 `for (...) { let v = ...; if (c) { break; } }`
// 里的 v 每跳一次漏一块。
static void drop_scope_symbols(CodeGenContext *context, Symbol *stop) {
    for (Symbol *symbol = context->symbols; symbol && symbol != stop;
         symbol = symbol->next) {
        if (!symbol->owns_value || symbol->moved_away) continue;
        const VarTypeNode *type = symbol->declared_type
            ? symbol->declared_type
            : (symbol->type == LITERAL_STRING ? context->string_type_node : NULL);
        emit_drop_slot_ex(context, symbol->value, type, symbol->moved_owned,
                          symbol->moved_fields);
    }
}

// 函数退出前的统一收尾。
static void emit_function_exit_cleanup(CodeGenContext *context,
                                       LLVMValueRef return_value, int has_value,
                                       int transferred) {
    if (has_value && return_value && context->current_return_var_type) {
        // 返回值要交给调用者，先确保它有一份独立引用：来自临时值就转移，来自变量
        // 就 retain（接着 release_active_symbols 会把变量那份放掉）。
        //
        // transferred 表示「值就是那个被搬走的局部变量本身」（`return holder;`）：
        // 它那份引用已经跟着搬过来了，再 retain 就变成两份，调用者还回一份、另一份
        // 永远留在堆上（`Holder { name: String }` 每调用一次漏一个字符串块）。
        if (!transferred && !take_pending_owned(context, return_value)) {
            emit_retain_value(context, return_value, context->current_return_var_type);
        }
    }
    flush_owned_temporaries(context);
    release_active_symbols(context);
}

// 生成内建字符串方法。
static LLVMValueRef generate_string_method(
    CodeGenContext *context, FunctionCallNode *call, StringMethodKind method) {
    unsigned expected_count = string_method_argument_count(method);
    ASTNode *arguments = NULL;
    LLVMValueRef receiver = generate_string_receiver(
        context, call, method, expected_count, &arguments);
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);

    if (method == STRING_METHOD_LEN) {
        return generate_string_length(context, receiver);
    }
    if (method == STRING_METHOD_CHAR_COUNT) {
        LLVMTypeRef parameter_types[1] = {string_type};
        return call_runtime_function(
            context, "__tap_string_char_count", get_llvm_type(context, LITERAL_UINT),
            &receiver, parameter_types, 1);
    }

    LLVMTypeRef index_type = get_llvm_type(context, LITERAL_I64);
    if (method == STRING_METHOD_BYTE_AT) {
        LLVMTypeRef parameter_types[2] = {string_type, index_type};
        LLVMValueRef call_arguments[2] = {
            receiver,
            generate_string_integer_argument(context, call, arguments, 1)
        };
        return call_runtime_function(
            context, "__tap_string_byte_at", get_llvm_type(context, LITERAL_U8),
            call_arguments, parameter_types, 2);
    }

    // contains / starts_with / ends_with: (String, String) -> i32 (bool)
    if (method == STRING_METHOD_CONTAINS ||
        method == STRING_METHOD_STARTS_WITH ||
        method == STRING_METHOD_ENDS_WITH) {
        const char *runtime_name =
            method == STRING_METHOD_CONTAINS ? "__tap_string_contains" :
            method == STRING_METHOD_STARTS_WITH ? "__tap_string_starts_with" :
            "__tap_string_ends_with";
        LLVMTypeRef parameter_types[2] = {string_type, string_type};
        LLVMValueRef call_arguments[2] = {
            receiver,
            generate_string_string_argument(context, call, arguments, 1)
        };
        LLVMValueRef result = call_runtime_function(
            context, runtime_name, get_llvm_type(context, LITERAL_I32),
            call_arguments, parameter_types, 2);
        return LLVMBuildTrunc(context->builder, result,
                              get_llvm_type(context, LITERAL_BOOL), "string_predicate");
    }

    // replace: (String, String, String) -> String
    if (method == STRING_METHOD_REPLACE) {
        LLVMTypeRef parameter_types[3] = {string_type, string_type, string_type};
        LLVMValueRef from_arg = generate_string_string_argument(
            context, call, arguments, 1);
        LLVMValueRef to_arg = generate_string_string_argument(
            context, call, arguments->next, 2);
        LLVMValueRef call_arguments[3] = {receiver, from_arg, to_arg};
        return call_runtime_function(
            context, "__tap_string_replace", string_type,
            call_arguments, parameter_types, 3);
    }

    // is_valid_utf8: (String) -> bool
    if (method == STRING_METHOD_IS_VALID_UTF8) {
        LLVMTypeRef parameter_types[1] = {string_type};
        LLVMValueRef result = call_runtime_function(
            context, "__tap_string_is_valid_utf8", get_llvm_type(context, LITERAL_I32),
            &receiver, parameter_types, 1);
        return LLVMBuildTrunc(context->builder, result,
                              get_llvm_type(context, LITERAL_BOOL), "utf8_result");
    }

    // char_at: (String, i64) -> char，下标按码点计。
    if (method == STRING_METHOD_CHAR_AT) {
        LLVMTypeRef parameter_types[2] = {string_type, index_type};
        LLVMValueRef call_arguments[2] = {
            receiver,
            generate_string_integer_argument(context, call, arguments, 1)
        };
        return call_runtime_function(
            context, "__tap_string_char_at", get_llvm_type(context, LITERAL_CHAR),
            call_arguments, parameter_types, 2);
    }

    // find / rfind: (String, String) -> i64，找不到返回 -1。
    if (method == STRING_METHOD_FIND || method == STRING_METHOD_RFIND) {
        const char *runtime_name = method == STRING_METHOD_FIND
            ? "__tap_string_find" : "__tap_string_rfind";
        LLVMTypeRef parameter_types[2] = {string_type, string_type};
        LLVMValueRef call_arguments[2] = {
            receiver,
            generate_string_string_argument(context, call, arguments, 1)
        };
        return call_runtime_function(
            context, runtime_name, index_type, call_arguments, parameter_types, 2);
    }

    // trim 系：三种裁剪方式共用一个 Runtime 入口，模式编成常量（0 两侧 / 1 开头 / 2 结尾）。
    if (method == STRING_METHOD_TRIM ||
        method == STRING_METHOD_TRIM_START ||
        method == STRING_METHOD_TRIM_END) {
        int mode = method == STRING_METHOD_TRIM ? 0
                 : method == STRING_METHOD_TRIM_START ? 1 : 2;
        LLVMTypeRef int32_type = get_llvm_type(context, LITERAL_I32);
        LLVMTypeRef parameter_types[2] = {string_type, int32_type};
        LLVMValueRef call_arguments[2] = {
            receiver,
            LLVMConstInt(int32_type, (unsigned long long)mode, 0)
        };
        return call_runtime_function(
            context, "__tap_string_trim", string_type,
            call_arguments, parameter_types, 2);
    }

    // repeat: (String, i64) -> String
    if (method == STRING_METHOD_REPEAT) {
        LLVMTypeRef parameter_types[2] = {string_type, index_type};
        LLVMValueRef call_arguments[2] = {
            receiver,
            generate_string_integer_argument(context, call, arguments, 1)
        };
        return call_runtime_function(
            context, "__tap_string_repeat", string_type,
            call_arguments, parameter_types, 2);
    }

    // char_slice: (String, i64, i64) -> String，两个下标都按码点计。
    if (method == STRING_METHOD_CHAR_SLICE) {
        LLVMTypeRef parameter_types[3] = {string_type, index_type, index_type};
        LLVMValueRef start = generate_string_integer_argument(
            context, call, arguments, 1);
        LLVMValueRef end = generate_string_integer_argument(
            context, call, arguments->next, 2);
        LLVMValueRef call_arguments[3] = {receiver, start, end};
        return call_runtime_function(
            context, "__tap_string_char_slice", string_type,
            call_arguments, parameter_types, 3);
    }

    // reverse / to_upper_ascii / to_lower_ascii: (String) -> String
    if (method == STRING_METHOD_REVERSE ||
        method == STRING_METHOD_TO_UPPER_ASCII ||
        method == STRING_METHOD_TO_LOWER_ASCII) {
        const char *runtime_name =
            method == STRING_METHOD_REVERSE ? "__tap_string_reverse" :
            method == STRING_METHOD_TO_UPPER_ASCII ? "__tap_string_to_upper_ascii" :
            "__tap_string_to_lower_ascii";
        LLVMTypeRef parameter_types[1] = {string_type};
        return call_runtime_function(
            context, runtime_name, string_type, &receiver, parameter_types, 1);
    }

    // slice: (String, i64, i64) -> String，下标按字节计。
    if (method == STRING_METHOD_SLICE) {
        LLVMTypeRef parameter_types[3] = {string_type, index_type, index_type};
        LLVMValueRef start = generate_string_integer_argument(
            context, call, arguments, 1);
        LLVMValueRef end = generate_string_integer_argument(
            context, call, arguments->next, 2);
        LLVMValueRef call_arguments[3] = {receiver, start, end};
        return call_runtime_function(
            context, "__tap_string_slice", string_type,
            call_arguments, parameter_types, 3);
    }

    // 表里加了新方法却忘了在这里接分支时，宁可报错也不能默默按 slice 生成代码。
    report_error_at(call->filename, call->line, call->column,
                    "internal error: string method '%s' has no code generation",
                    string_method_name(method));
    return NULL;
}

// 接收者在诊断里的名字：标识符直接用名字（和以前的报错一致），其余给一句「表达式」。
static const char *receiver_display_name(ASTNode *receiver) {
    if (receiver && receiver->type == NODE_IDENTIFIER) {
        return ((IdentifierNode *)receiver)->name;
    }
    return "value";
}

// 左值（变量、字段链、下标、解引用）的根是不是 `const`。
// `label_out` 给出根标识符的名字，供诊断用（根不是变量时为 NULL）。
static int lvalue_root_is_const(CodeGenContext *context, ASTNode *expression,
                                const char **label_out) {
    if (label_out) *label_out = NULL;
    ASTNode *root = expression;
    while (root) {
        if (root->type == NODE_FIELD_ACCESS) {
            root = ((FieldAccessNode *)root)->object;
        } else if (root->type == NODE_INDEX_EXPRESSION) {
            root = ((IndexExpressionNode *)root)->array;
        } else if (root->type == NODE_DEREFERENCE) {
            root = ((DereferenceNode *)root)->operand;
        } else {
            break;
        }
    }
    if (!root || root->type != NODE_IDENTIFIER) return 0;
    const char *name = ((IdentifierNode *)root)->name;
    if (label_out) *label_out = name;
    Symbol *symbol = find_symbol(context, name);
    VarDeclNode *constant = symbol ? NULL : find_global_constant(context, name);
    return (symbol && symbol->is_const) || (constant && constant->is_const);
}

// 生成结构体方法调用；语句形式可在返回同类型结构体时自动写回接收者。
//
// 接收者从 `call->receiver` 取（显式节点）：能求地址就能当接收者，所以多级字段、
// 调用结果、下标元素都可以。`&self` / `&mut self` 传地址、按值 `self` 传加载出来的值，
// 和以前按名字找符号时完全一样 —— 区别只是地址来自任意表达式，不再要求它是变量。
static LLVMValueRef generate_method_call(
    CodeGenContext *context, FunctionCallNode *call, FunctionNode *function,
    int write_back_receiver) {
    unsigned user_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        user_count++;
    }

    unsigned expected_count = function_param_count(function);
    if (user_count + 1 != expected_count) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' expects %u arguments, but got %u",
                        function_base_name(function->name),
                        expected_count > 0 ? expected_count - 1 : 0,
                        user_count); // 中文：方法参数数量不匹配
    }

    LLVMValueRef receiver_address = NULL;
    VarTypeNode *receiver_type_owned = NULL;
    const VarTypeNode *receiver_type = NULL;
    const char *receiver_label = "value";
    int receiver_is_const = 0;

    receiver_type_owned = expression_full_type(context, call->receiver);
    receiver_type = receiver_type_owned;
    receiver_label = receiver_display_name(call->receiver);
    receiver_is_const = lvalue_root_is_const(context, call->receiver, NULL);
    receiver_address = expression_address(context, call->receiver);

    const VarTypeNode *first_param = function_param_var_type(function, 0);
    if (!receiver_type || !receiver_address) {
        report_error_at(call->filename, call->line, call->column,
                        "cannot resolve the receiver of method '%s'",
                        function_base_name(function->name)); // 中文：无法解析方法接收者
        free_ast((ASTNode *)receiver_type_owned);
        return NULL;
    }
    if (!first_param || !tap_receiver_type_matches(first_param, receiver_type)) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' receiver type mismatch",
                        function_base_name(function->name)); // 中文：方法接收者类型不匹配
    }

    LLVMValueRef llvm_function = LLVMGetNamedFunction(
        context->module, llvm_call_name(function->name));
    if (!llvm_function) {
        report_error_at(call->filename, call->line, call->column,
                        "undefined function '%s'", function_display_name(function)); // 中文：未定义的函数
    }

    LLVMValueRef *arguments = expected_count
        ? malloc(sizeof(LLVMValueRef) * expected_count)
        : NULL;
    if (expected_count && !arguments) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    // 接收者实参。方法首参是 `&T` 而接收者是 `T` 时传**地址**，这就是 `&self` 的
    // 自动取地址；其余情况照旧传值。
    //
    // 传地址意味着方法真的能改到接收者本身，所以常量接收者必须在这里拦下 ——
    // 否则 `const` 的「不可写」承诺会被一个 `&mut self` 方法从后门破掉。
    if (first_param->is_reference && !receiver_type->is_reference) {
        if (first_param->reference_mutable && receiver_is_const) {
            report_error_at(call->filename, call->line, call->column,
                            "cannot call mutating method '%s' on constant '%s'",
                            function_base_name(function->name), receiver_label); // 中文：不能对常量调用可变方法
        }
        arguments[0] = receiver_address;
    } else {
        arguments[0] = LLVMBuildLoad2(
            context->builder, get_llvm_var_type(context, receiver_type),
            receiver_address, "method_receiver");
        // 按值收接收者的方法把接收者整个拿走了（`vec.free(v)`）。
        note_expression_moved(context, call->receiver, first_param);
    }

    ASTNode *argument = call->arguments;
    for (unsigned i = 1; i < expected_count; i++, argument = argument->next) {
        const VarTypeNode *param_type = function_param_var_type(function, i);
        if (param_type &&
            (param_type->enum_name || param_type->struct_name || param_type->is_pointer) &&
            !expression_assignable_to(context, argument, param_type)) {
            report_error_at(call->filename, call->line, call->column,
                            "method '%s' argument %u type mismatch",
                            function_display_name(function), i); // 中文：方法参数类型不匹配
        }
        arguments[i] = param_type
            ? generate_expression_for_type(context, argument, param_type)
            : generate_expression_as(context, argument, function_param_type(function, i));
        note_expression_moved(context, argument, param_type);
    }

    LLVMTypeRef function_type = LLVMGlobalGetValueType(llvm_function);
    // void 返回的调用不能带结果名（LLVM 会拒绝「有名字但值是 void」）。
    // 方法可以没有返回类型（`fn grow(&mut self, d: i32)`），这条路径必须让开。
    const char *result_name =
        LLVMGetReturnType(function_type) == LLVMVoidTypeInContext(context->context)
            ? "" : "method_call_result";
    LLVMValueRef value = LLVMBuildCall2(context->builder, function_type, llvm_function,
                                        arguments, expected_count, result_name);
    free(arguments);

    const VarTypeNode *return_type = function_return_var_type(function);
    if (write_back_receiver && return_type && tap_type_equal(return_type, receiver_type)) {
        if (receiver_is_const) {
            report_error_at(call->filename, call->line, call->column,
                            "cannot call mutating method '%s' on constant '%s'",
                            function_base_name(function->name), receiver_label); // 中文：不能对常量调用可变方法
        }
        LLVMBuildStore(context->builder, value, receiver_address);
    }

    free_ast((ASTNode *)receiver_type_owned);
    return value;
}

// 生成函数调用表达式，包括内建字符串方法和参数类型转换。
// 生成载荷枚举的构造值：写入判别标签，再把实参逐个放进该成员对应的载荷字段。
// struct_name 是具体结构体名（泛型实例化后形如 Option$i32），字段类型从它取；
// 判别标签和字段下标来自枚举声明，各次实例化都相同。
// 无载荷成员传入空的 arguments，只写标签。
static LLVMValueRef generate_variant_value(
    CodeGenContext *context, const char *struct_name,
    EnumNode *enum_node, EnumVariantNode *variant,
    ASTNode *arguments, const char *filename, int line, int column) {
    unsigned expected = variant_payload_count(variant);
    unsigned actual = 0;
    for (ASTNode *argument = arguments; argument; argument = argument->next) actual++;
    if (expected != actual) {
        report_error_at(filename, line, column,
                        "variant '%s.%s' expects %u value(s), but got %u",
                        enum_node->name, variant->name, expected, actual); // 中文：成员载荷数量不匹配
    }

    StructNode *struct_node = tap_find_struct(context->program, struct_name);
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, struct_name);
    // 从全零而不是 undef 起步：降级后的枚举是「tag + 所有变体载荷展平」，未激活变体的
    // 载荷字段留着 undef 的话，按 String 递归释放时会读到垃圾指针。零值 String 的
    // data 是 NULL，release 直接跳过，未激活的字段因此天然安全。
    LLVMValueRef value = LLVMConstNull(struct_type);
    value = LLVMBuildInsertValue(context->builder, value,
        LLVMConstInt(LLVMInt32TypeInContext(context->context), variant->tag, 0),
        0, "variant_tag");

    ASTNode *argument = arguments;
    for (unsigned index = 0; index < expected; index++, argument = argument->next) {
        StructFieldNode *field =
            struct_field_at(struct_node, variant->field_index + index);
        if (!field) {
            report_error(NULL, "malformed payload enum '%s'",
                    enum_node->name); // 中文：载荷枚举的内部结构异常
        }
        LLVMValueRef field_value =
            generate_expression_for_type(context, argument, field->field_type);
        // 载荷按值写进变体：`Result.Ok(names)` 之后 names 的资源归这个构造值，
        // 局部变量不能再析构一次（否则调用者拿到的是已经 free 过的 Vec）。
        int moved = note_expression_moved(context, argument, field->field_type);
        // 值那一份引用要跟着进变体：临时值直接转移（+1 已经算过一次），变量搬过来
        // 也已经带着自己那一份，只有「别处借来的值」（字面量、常量）才需要 retain。
        if (!moved && type_contains_string(context, field->field_type)) {
            if (!take_pending_owned(context, field_value)) {
                emit_retain_value(context, field_value, field->field_type);
            }
        }
        value = LLVMBuildInsertValue(context->builder, value, field_value,
                                     variant->field_index + index, "variant_payload");
    }
    return value;
}

// 判断 `base.field` 是不是一个函数指针字段。只用于把 `handler.run(7)` 的
// 「类型没有该方法」换成一句能照着做的提示。
static int symbol_has_function_pointer_field(
    CodeGenContext *context, Symbol *symbol, const char *field_name) {
    if (!symbol || !symbol->declared_type) return 0;
    const char *struct_name = symbol->declared_type->struct_name;
    if (!struct_name) return 0;
    StructNode *structure = tap_find_struct(context->program, struct_name);
    StructFieldNode *field = structure
        ? tap_find_struct_field(structure, field_name, NULL) : NULL;
    return field && field->field_type->is_function_pointer;
}

// 通过函数指针调用：`fp(1, 2)`，fp 是 `*fn(i32, i32): i32` 类型的变量。
//
// 这里**不做** String 的指针化 lowering：函数指针的签名是用户照 C 头文件手写的，
// 两侧都按裸 ABI 走，和 extern 声明一致。要传 String 就自己在 C 侧包一层。
static LLVMValueRef generate_indirect_call(
    CodeGenContext *context, FunctionCallNode *call, Symbol *callee) {
    const VarTypeNode *pointer_type = callee->declared_type;
    LLVMTypeRef slot_type = get_llvm_var_type(context, pointer_type);
    LLVMValueRef callee_value = LLVMBuildLoad2(
        context->builder, slot_type, callee->value, "callee");

    // 调空函数指针和空指针解引用一样是未定义行为，给个明确诊断而不是崩在 SIGSEGV。
    LLVMValueRef non_null = LLVMBuildICmp(
        context->builder, LLVMIntNE, callee_value,
        LLVMConstNull(slot_type), "callee_non_null");
    emit_integer_guard(context, non_null,
                       "Null function pointer call\n", NULL, 0); // 中文：调用空函数指针

    unsigned count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) count++;
    unsigned expected = 0;
    for (ASTNode *type = pointer_type->parameter_types; type; type = type->next) expected++;

    if (count != expected) {
        report_error_at(call->filename, call->line, call->column,
                        "function pointer expects %u arguments, but got %u",
                        expected, count); // 中文：函数指针参数个数不符
    }

    LLVMValueRef *arguments = count ? malloc(sizeof(LLVMValueRef) * count) : NULL;
    if (count && !arguments) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    ASTNode *argument = call->arguments;
    ASTNode *type = pointer_type->parameter_types;
    for (unsigned i = 0; i < count; i++, argument = argument->next, type = type->next) {
        const VarTypeNode *parameter_type = (const VarTypeNode *)type;
        if (!expression_assignable_to(context, argument, parameter_type)) {
            report_error_at(call->filename, call->line, call->column,
                            "function pointer argument %u type mismatch",
                            i + 1); // 中文：函数指针参数类型不匹配
        }
        arguments[i] = generate_expression_for_type(context, argument, parameter_type);
    }

    LLVMTypeRef function_type =
        llvm_function_pointer_signature(context, pointer_type);
    int returns_void = LLVMGetReturnType(function_type) ==
        LLVMVoidTypeInContext(context->context);
    LLVMValueRef value = LLVMBuildCall2(
        context->builder, function_type, callee_value, arguments, count,
        returns_void ? "" : "indirect_call_result");
    free(arguments);
    return value;
}

// 占位符期望的实参类型在诊断里的说法。
static const char *format_expectation_description(FormatExpectation expectation) {
    switch (expectation) {
        case FORMAT_EXPECT_INT: return "an integer value";
        case FORMAT_EXPECT_FLOAT: return "a float value";
        case FORMAT_EXPECT_STRING: return "a String value";
        case FORMAT_EXPECT_POINTER: return "a pointer value";
        default: return "a compatible value";
    }
}

// 变参在 C ABI 里只剩整数 / 浮点 / 指针三类，所以这里按族判断：
// 整数族之间互相通融（`u32` 给 `%llu` 是调用者自己选的位宽），浮点和整数不能互换，
// `%s` 只认 String / c_string / `*u8` / `*i8`，`%p` 只认指针和数组。
static int variadic_argument_satisfies(
    CodeGenContext *context, ASTNode *argument, FormatExpectation expectation) {
    enum LiteralType scalar = expression_type(context, argument);
    switch (expectation) {
        case FORMAT_EXPECT_INT:
            return is_integer_type(scalar);
        case FORMAT_EXPECT_FLOAT:
            return is_float_type(scalar);
        case FORMAT_EXPECT_STRING:
            if (scalar == LITERAL_STRING || scalar == LITERAL_C_STRING) return 1;
            break;
        case FORMAT_EXPECT_POINTER:
            if (scalar == LITERAL_C_STRING) return 1;
            break;
        default:
            return 1;
    }

    // 剩下的情况只有 `*u8` / `*i8`（可当 C 字符串）和 `%p` 的各种指针。
    VarTypeNode *full = expression_full_type(context, argument);
    int satisfied = 0;
    if (full && full->is_pointer && full->element_type) {
        enum LiteralType element = full->element_type->type;
        satisfied = expectation == FORMAT_EXPECT_POINTER ||
                    element == LITERAL_U8 || element == LITERAL_I8;
    } else if (full && (full->is_array || full->is_function_pointer)) {
        satisfied = expectation == FORMAT_EXPECT_POINTER;
    }
    free_ast((ASTNode *)full);
    return satisfied;
}

// printf 风格格式串的静态检查：占位符个数，以及每个占位符对应的实参类型。
//
// 运行时 __tap_printf 直接把格式串和变参交给 vfprintf，两边对不上就是 UB：
// 实测 `print("%s", 42)` 段错误、`print("%d", "abc")` 把指针低 32 位当整数打出来、
// `print("%d %d", 1)` 读越界实参。这里把能静态看出来的错误拦在编译期。
//
// 只检查「格式串是字面量」的调用：运行时拼出来的串看不见内容，仍由调用者负责。
static void check_variadic_format_arguments(
    CodeGenContext *context, FunctionNode *function, FunctionCallNode *call) {
    if (!function || !function->is_variadic || function->is_extern) return;

    unsigned declared = function_param_count(function);
    if (declared == 0) return;

    // 变参前面紧挨着的那个具名形参就是格式串（`print(format: String, ...)`）。
    const VarTypeNode *format_parameter = function_param_var_type(function, declared - 1);
    if (!format_parameter) return;
    if (format_parameter->type != LITERAL_STRING &&
        format_parameter->type != LITERAL_C_STRING) {
        return;
    }

    ASTNode *format_argument = call->arguments;
    for (unsigned index = 0; format_argument && index + 1 < declared; index++) {
        format_argument = format_argument->next;
    }
    if (!format_argument || format_argument->type != NODE_LITERAL) return;
    LiteralNode *literal = (LiteralNode *)format_argument;
    if (literal->literal_type != LITERAL_STRING) return;

    FormatSlot slots[32];
    char error[192];
    int expected = format_collect_slots(
        literal->value.string_value, literal->string_length,
        slots, (int)(sizeof(slots) / sizeof(slots[0])), error, sizeof(error));
    if (expected < 0) {
        codegen_error_at(context, call->filename, call->line, call->column,
                         "%s", error);
        return;
    }

    unsigned provided = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) provided++;
    unsigned variadic_provided = provided > declared ? provided - declared : 0;

    if ((unsigned)expected != variadic_provided) {
        codegen_error_at(context, call->filename, call->line, call->column,
                         "format string expects %d variadic argument%s, but %u %s provided",
                         expected, expected == 1 ? "" : "s",
                         variadic_provided, variadic_provided == 1 ? "was" : "were");
        // 个数都不对，逐个查类型只会产生一串次生错误。
        return;
    }

    ASTNode *argument = call->arguments;
    for (unsigned index = 0; index < declared && argument; index++) {
        argument = argument->next;
    }
    for (int index = 0; index < expected && argument;
         index++, argument = argument->next) {
        if (variadic_argument_satisfies(context, argument, slots[index].expectation)) {
            continue;
        }

        VarTypeNode *type = expression_full_type(context, argument);
        char described[128];
        describe_var_type(type, described, sizeof(described));
        free_ast((ASTNode *)type);

        // 位置报在实参上：用户要改的是那个值，不是格式串。
        const char *filename = call->filename;
        int line = call->line;
        int column = call->column;
        if (argument->loc.file) {
            filename = argument->loc.file;
            line = (int)argument->loc.line;
            column = (int)argument->loc.column;
        }
        codegen_error_at(context, filename, line, column,
                         "format '%%%s' expects %s, but argument %d is %s",
                         slots[index].specifier,
                         format_expectation_description(slots[index].expectation),
                         index + 1, described);
    }
}

// 展开 `__tap_drop_elements` / `__tap_drop_ptr`（见 drop_intrinsic_kind 的说明）。
//
// 两个实参都先求值（可能带副作用，也可能正是靠求值拿到地址），再按元素类型生成析构：
// 逐元素版本是一个 `while (i < length)` 的循环，循环体里按元素类型的析构规则释放一块。
static LLVMValueRef generate_drop_intrinsic(CodeGenContext *context,
                                            FunctionCallNode *call,
                                            int kind) {
    ASTNode *data_argument = call->arguments;
    if (!data_argument) return NULL;
    VarTypeNode *pointer_type = expression_full_type(context, data_argument);
    LLVMValueRef pointer = generate_expression(context, data_argument);

    LLVMValueRef length = NULL;
    ASTNode *second_argument = data_argument->next;
    if (second_argument) length = generate_expression(context, second_argument);

    // 类型没定下来（泛型实参还没解析）或者元素根本不用析构时不生成代码：
    // 方向是「什么都没做」，宁可漏一次释放，也不能凭空读一块没有意义的地址。
    const VarTypeNode *element =
        pointer_type && pointer_type->is_pointer ? pointer_type->element_type : NULL;
    if (!element || !length || !type_is_droppable(context, element)) {
        free_ast((ASTNode *)pointer_type);
        return NULL;
    }

    LLVMTypeRef element_type = get_llvm_var_type(context, element);
    if (kind == 2) {
        // 单槽位版本：`__tap_drop_ptr(data, index)` 直接定位那一个元素。
        LLVMValueRef slot = LLVMBuildGEP2(context->builder, element_type, pointer,
                                          &length, 1, "drop_slot");
        emit_drop_slot(context, slot, element);
        free_ast((ASTNode *)pointer_type);
        return NULL;
    }

    LLVMValueRef function =
        LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef condition = LLVMAppendBasicBlockInContext(
        context->context, function, "drop_elements_condition");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(
        context->context, function, "drop_elements_body");
    LLVMBasicBlockRef end = LLVMAppendBasicBlockInContext(
        context->context, function, "drop_elements_end");

    // 计数器放在入口块：循环体里可能再开基本块（枚举析构按 tag 分支），
    // 用 alloca 就不必关心插入点落在哪一块。
    LLVMTypeRef index_type = LLVMTypeOf(length);
    LLVMValueRef index_slot =
        create_entry_alloca(context, index_type, "drop_elements_index");
    LLVMBuildStore(context->builder, LLVMConstInt(index_type, 0, 0), index_slot);
    LLVMBuildBr(context->builder, condition);

    LLVMPositionBuilderAtEnd(context->builder, condition);
    LLVMValueRef index = LLVMBuildLoad2(
        context->builder, index_type, index_slot, "drop_elements_index_value");
    LLVMValueRef more = LLVMBuildICmp(
        context->builder, LLVMIntULT, index, length, "drop_elements_more");
    LLVMBuildCondBr(context->builder, more, body, end);

    LLVMPositionBuilderAtEnd(context->builder, body);
    LLVMValueRef element_pointer = LLVMBuildGEP2(
        context->builder, element_type, pointer, &index, 1, "drop_elements_slot");
    emit_drop_slot(context, element_pointer, element);
    // 元素析构可能已经把插入点挪到别的块（枚举分支），所以重新取一次计数器。
    LLVMValueRef current = LLVMBuildLoad2(
        context->builder, index_type, index_slot, "drop_elements_current");
    LLVMValueRef next = LLVMBuildAdd(context->builder, current,
        LLVMConstInt(index_type, 1, 0), "drop_elements_next");
    LLVMBuildStore(context->builder, next, index_slot);
    LLVMBuildBr(context->builder, condition);

    LLVMPositionBuilderAtEnd(context->builder, end);
    free_ast((ASTNode *)pointer_type);
    return NULL;
}

static LLVMValueRef generate_function_call(CodeGenContext *context, FunctionCallNode *call) {
    // 函数指针调用要先判：`fp(1, 2)` 里的 fp 是局部变量，不是顶层函数。
    // 放在最前面，免得它被当成字符串内建 / 方法调用 / 未定义函数。
    Symbol *callee_symbol = find_symbol(context, call->name);
    if (callee_symbol && callee_symbol->declared_type &&
        callee_symbol->declared_type->is_function_pointer) {
        return generate_indirect_call(context, call, callee_symbol);
    }

    StringMethodKind string_method = internal_string_method(call);
    if (string_method == STRING_METHOD_NONE) {
        string_method = named_string_method(call);
    }
    // 有接收者的调用走方法路径（见 resolve_call_function 的说明）。
    FunctionNode *function =
        call->receiver ? NULL : find_function(context, call->name);

    // 变参转发函数（Prelude 里的 print）在编译期就被合并到目标函数（printf）上：
    // 它自己不生成 LLVM 函数，调用点直接按目标的签名生成代码。
    VariadicForward *forward = find_variadic_forward(context, call->name);
    if (forward) {
        // print 的便利行为：只给一个实参、且它不是字符串字面量时，按实参类型自动挑
        // 格式串。字符串变量会选 `%s`；字符串字面量本身仍直接作为格式串转发。
        if (forward->auto_format && call->arguments && !call->arguments->next &&
            !(call->arguments->type == NODE_LITERAL &&
              ((LiteralNode *)call->arguments)->literal_type == LITERAL_STRING)) {
            return generate_auto_format_print(context, call);
        }
        function = forward->target;
    }

    if (!function) {
        FunctionNode *method = resolve_method_call(context, call, NULL);
        if (method) {
            return generate_method_call(context, call, method, 0);
        }
    }

    if (string_method != STRING_METHOD_NONE) {
        return generate_string_method(context, call, string_method);
    }

    if (strcmp(call->name, "assert") == 0) {
        report_error_at(call->filename, call->line, call->column,
                        "assert can only be used as a statement"); // 中文：assert 只能作为语句使用
    }

    const char *callee_name = function ? llvm_call_name(function->name) : call->name;
    LLVMValueRef llvm_function = LLVMGetNamedFunction(context->module, callee_name);
    if (!llvm_function || !function) {
        if (call->receiver) {
            // 有接收者却没匹配到方法：报「类型没有这个方法」，比「未定义的函数」有用得多。
            // 接收者是字段时还要先排除「这是函数指针字段」（`handler.run(7)`）。
            if (call->receiver->type == NODE_FIELD_ACCESS) {
                FieldAccessNode *access = (FieldAccessNode *)call->receiver;
                if (access->object->type == NODE_IDENTIFIER) {
                    Symbol *symbol = find_symbol(
                        context, ((IdentifierNode *)access->object)->name);
                    if (symbol_has_function_pointer_field(context, symbol, access->field)) {
                        report_error_at(call->filename, call->line, call->column,
                                        "'%s.%s' is a function pointer field; read it into a variable first",
                                        ((IdentifierNode *)access->object)->name,
                                        access->field); // 中文：函数指针字段要先取到变量再调用
                    }
                }
            }
            VarTypeNode *receiver_type =
                expression_full_type(context, call->receiver);
            const char *type_name = receiver_type
                ? (receiver_type->struct_name
                    ? receiver_type->struct_name
                    : receiver_type->enum_name)
                : NULL;
            // 方法存在、但对这个调用点不可见（别的模块里的方法没写 pub）：报「类型没有
            // 这个方法」会让人对着源码里明明写着的方法名发愣。位置报在调用点，定义处靠
            // 类型名 + 方法名就能找到 —— 不把绝对路径塞进消息里，测试和 CI 都受不了。
            FunctionNode *hidden = find_method_function_impl(
                context, receiver_type, call->name, call, 1);
            if (hidden) {
                report_error_at(call->filename, call->line, call->column,
                                "method '%s' of type '%s' is private; add 'pub' to its declaration", // 中文：该方法是模块私有的
                                call->name,
                                type_name ? function_base_name(type_name) : "?");
            }
            report_error_at(call->filename, call->line, call->column,
                            "type '%s' has no method '%s'",
                            type_name ? function_base_name(type_name) : "?",
                            call->name); // 中文：类型没有该方法
        }

        char *base_name = NULL;
        char *method_name = NULL;
        if (split_field_access_name(call->name, &base_name, &method_name)) {
            Symbol *receiver_symbol = find_symbol(context, base_name);
            if (!receiver_symbol) {
                report_error_at(call->filename, call->line, call->column,
                                "namespace '%s' was not imported",
                                base_name); // 中文：未导入名称空间
            } else if (symbol_has_function_pointer_field(
                           context, receiver_symbol, method_name)) {
                // `handler.run(7)`：字段里的函数指针不能直接调用 —— 调用点只认
                // 标识符接收者，`a.b(...)` 会被当成「类型 a 的方法 b」。
                report_error_at(call->filename, call->line, call->column,
                                "'%s.%s' is a function pointer field; read it into a variable first",
                                base_name, method_name); // 中文：函数指针字段要先取到变量再调用
            } else {
                report_error_at(call->filename, call->line, call->column,
                                "type has no method '%s'",
                                method_name); // 中文：类型没有该方法
            }
        }
        report_error_at(call->filename, call->line, call->column,
                        "undefined function '%s'", call->name); // 中文：未定义的函数
    }

    unsigned count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) count++;
    unsigned expected_count = function_param_count(function);
    // 变参转发的调用点被合并到了目标函数上，但诊断要报用户写的那个名字（包装函数的源语言名），
    // 否则会泄漏 Runtime 内部符号（例如 print 报成 '__tap_printf'）。
    const char *display_name =
        forward ? function_display_name(forward->owner) : function_display_name(function);
    // 变参函数只约束具名参数的下限；多出来的实参落到 `...` 里，由调用方负责格式串匹配。
    int is_variadic_call = function->is_variadic;
    if (is_variadic_call ? count < expected_count : count != expected_count) {
        report_error_at(call->filename, call->line, call->column,
                        is_variadic_call
                        ? "function '%s' expects at least %u arguments, but got %u"
                        : "function '%s' expects %u arguments, but got %u",
                        display_name, expected_count, count);
    }

    // printf 风格格式串的静态检查。用用户写的那个函数（转发包装函数）取格式串形参：
    // 转发目标 __tap_printf 的格式串是 c_string，查的是同一件事，但报错要用用户的名字。
    check_variadic_format_arguments(context, forward ? forward->owner : function, call);

    // 容器内建：逐元素析构在调用点按元素类型展开，不生成真正的调用。
    int drop_kind = drop_intrinsic_kind(function);
    if (drop_kind) return generate_drop_intrinsic(context, call, drop_kind);

    // extern 边界的 String 走指针 ABI（见 tap_runtime.h）：参数 alloca 后传地址，
    // 返回值用首参出参再 load。tap 内部函数不 lowering，两边都按值传结构体。
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    int lower_string = function->is_extern;
    int returns_string = lower_string &&
        function_tap_return_type(context, function) == string_type;

    unsigned capacity = count + (returns_string ? 1 : 0);
    LLVMValueRef *arguments = capacity ? malloc(sizeof(LLVMValueRef) * capacity) : NULL;
    unsigned argument_count = 0;
    LLVMValueRef string_result_slot = NULL;
    if (returns_string) {
        string_result_slot = create_entry_alloca(
            context, string_type, "extern_string_out");
        arguments[argument_count++] = string_result_slot;
    }

    ASTNode *argument = call->arguments;
    for (unsigned i = 0; i < count; i++, argument = argument->next) {
        // 超出具名参数范围的实参属于变参部分：没有声明类型可校验，一律按
        // C 的默认实参提升规则生成（float → double，窄整数 → i32）。
        if (is_variadic_call && i >= expected_count) {
            arguments[argument_count++] = promote_variadic_argument(context, argument);
            continue;
        }
        const VarTypeNode *param_type = function_param_var_type(function, i);
        int erased_pointer_argument =
            is_runtime_memory_pointer_argument(call, i) &&
            param_type && param_type->is_pointer;
        // 一律校验，不再区分标量/非标量。以前这里带着「只查 enum/struct/pointer」的限定，
        // 标量实参（`f("x")` 传给 i32 参数）被整段跳过，最后崩成 LLVM 的
        // "Call parameter type does not match function signature"，连位置都没有。
        LLVMValueRef value;
        if (!erased_pointer_argument && param_type &&
            !expression_assignable_to(context, argument, param_type)) {
            codegen_error_at(context, call->filename, call->line, call->column,
                             "function '%s' argument %u type mismatch",
                             display_name, i + 1); // 中文：函数参数类型不匹配
            // 这个实参按目标类型的零值顶替：调用指令的签名必须对得上，
            // 后面的实参也还要接着查（所以不能整条语句跳过）。
            value = zero_var_value(context, param_type,
                                   function_param_type(function, i));
        } else {
            value = erased_pointer_argument
                ? generate_expression(context, argument)
                : param_type
                ? generate_expression_for_type(context, argument, param_type)
                : generate_expression_as(context, argument, function_param_type(function, i));
        }
        if (lower_string && function_tap_param_type(context, function, i) == string_type) {
            LLVMValueRef slot = create_entry_alloca(
                context, string_type, "extern_string_arg");
            LLVMBuildStore(context->builder, value, slot);
            value = slot;
        }
        // 按值传参把 owned 实参交给被调函数，本地变量之后是空壳。
        note_expression_moved(context, argument, param_type);
        arguments[argument_count++] = value;
    }

    LLVMTypeRef function_type = LLVMGlobalGetValueType(llvm_function);
    int call_returns_void = LLVMGetReturnType(function_type) ==
        LLVMVoidTypeInContext(context->context);
    LLVMValueRef value = LLVMBuildCall2(context->builder, function_type, llvm_function,
                                        arguments, argument_count,
                                        call_returns_void ? "" : "call_result");
    free(arguments);
    if (returns_string) {
        LLVMValueRef result = LLVMBuildLoad2(
            context->builder, string_type, string_result_slot,
            "extern_string_result");
        note_owned_temporary(context, result, context->string_type_node);
        return result;
    }
    // 被调函数 return 时已经为返回值 retain 过一份（见 generate_return），这里登记的
    // 是「调用者手上的 +1」。存进变量时再 retain，语句末把这份临时引用放掉。
    if (value && !call_returns_void) {
        FunctionNode *callee = forward ? forward->target : function;
        const VarTypeNode *return_var_type = function_return_var_type(callee);
        note_owned_temporary(context, value, return_var_type);
    }
    return value;
}

// 生成普通表达式的 LLVM 值。
// 调用一个无返回值函数产生的是「没有值」，只能作语句用。当值用会生成非法 IR
// （`%x = call void ...`），所以必须在求值之前报错。
//
// 两种来源都要覆盖：具名函数省略了 `: T`；函数指针签名的返回类型为空（`*fn(...)`）。
static int call_returns_no_value(CodeGenContext *context, FunctionCallNode *call) {
    FunctionNode *function = resolve_call_function(context, call);
    if (function) return function->return_type == NULL;

    Symbol *callee = find_symbol(context, call->name);
    if (callee && callee->declared_type && callee->declared_type->is_function_pointer) {
        return callee->declared_type->return_type == NULL;
    }
    return 0;
}

// 表达式本身是不是「无返回值函数的调用」。这类表达式只能作语句用，出现在任何
// 值位置都该报「没有值可用」，而不是让它退化成类型不匹配。
static int expression_is_void_call(CodeGenContext *context, ASTNode *expression) {
    if (!expression || expression->type != NODE_FUNCTION_CALL) return 0;
    return call_returns_no_value(context, (FunctionCallNode *)expression);
}

static LLVMValueRef generate_expression(CodeGenContext *context, ASTNode *expression) {
    if (!expression) return NULL;

    switch (expression->type) {
        case NODE_LITERAL: {
            LiteralNode *literal = (LiteralNode *)expression;
            if (literal->literal_type == LITERAL_NULL) {
                // 走到这里说明没有任何目标类型能确定它该是哪个指针类型。
                report_error((const ASTNode *)literal,
                             "null needs a target type (add a type annotation)"); // 中文：null 需要目标类型
            }
            if (is_integer_type(literal->literal_type)) {
                return integer_constant(context, literal, literal->literal_type);
            }
            if (literal->literal_type == LITERAL_STRING) {
                // 字面量底层仍生成带尾部 NUL 的全局数组，再把编译期已知的字节数装进 length。
                // 必须走 string_constant_data（显式长度）而不是 LLVMBuildGlobalStringPtr：
                // 转义可以产出 NUL，按 C 字符串生成会在第一个 NUL 处把数组截断。
                LLVMValueRef data = string_constant_data(
                    context, literal->value.string_value,
                    literal->string_length, NULL);
                LLVMValueRef byte_length = LLVMConstInt(
                    LLVMInt64TypeInContext(context->context),
                    (uint64_t)literal->string_length, 0);
                return string_value(
                    context, data, byte_length, "string_literal");
            }
            if (literal->literal_type == LITERAL_FLOAT || literal->literal_type == LITERAL_F32 ||
                literal->literal_type == LITERAL_F64) {
                return LLVMConstReal(get_llvm_type(context, literal->literal_type),
                                     literal->value.float_value);
            }
            break;
        }
        case NODE_IDENTIFIER: {
            IdentifierNode *identifier = (IdentifierNode *)expression;
            Symbol *symbol = find_symbol(context, identifier->name);
            if (!symbol) {
                uint64_t enum_value = 0;
                if (enum_variant_value(context, identifier->name, &enum_value)) {
                    return LLVMConstInt(get_llvm_type(context, LITERAL_I32), enum_value, 0);
                }
                // 载荷枚举的成员需要目标类型才能确定结果类型，不能单独作为值使用。
                EnumVariantNode *variant = NULL;
                EnumNode *enum_node =
                    variant_reference(context, identifier->name, &variant);
                if (enum_node && enum_node->has_payload) {
                    fprintf(stderr,
                        "error: variant '%s' must be used where an enum type is expected\n",
                        identifier->name); // 中文：载荷枚举成员必须用于期望枚举类型的场合
                    exit(1);
                }
                VarDeclNode *constant = find_global_constant(context, identifier->name);
                LLVMValueRef global = LLVMGetNamedGlobal(context->module, identifier->name);
                if (!constant || !constant->type || !global) {
                    report_undefined_name(context, identifier->name,
                                          (const ASTNode *)identifier);
                }
                if (constant->type->is_array) {
                    report_error((const ASTNode *)identifier, "array constant '%s' must be accessed with an index", identifier->name); // 中文：数组常量必须通过下标访问
                }
                return LLVMBuildLoad2(
                    context->builder, get_llvm_type(context, constant->type->type),
                    global, "loaded_global_const");
            }
            if (symbol->array_type) {
                report_error((const ASTNode *)identifier, "array '%s' must be accessed with an index", identifier->name); // 中文：数组必须通过下标访问
            }
            LLVMTypeRef llvm_type = symbol->declared_type
                ? get_llvm_var_type(context, symbol->declared_type)
                : get_llvm_type(context, symbol->type);
            return LLVMBuildLoad2(context->builder, llvm_type,
                                  symbol->value, "loaded_var");
        }
        case NODE_INDEX_EXPRESSION: {
            const VarTypeNode *element_type = NULL;
            LLVMValueRef address = generate_index_address(
                context, (IndexExpressionNode *)expression, &element_type);
            if (element_type->is_array) {
                report_error((const ASTNode *)expression, "multidimensional arrays must be indexed to a scalar element"); // 中文：多维数组必须索引到标量元素
            }
            return LLVMBuildLoad2(context->builder, get_llvm_var_type(context, element_type),
                                  address, "array_element");
        }
        case NODE_FIELD_ACCESS: {
            // `接收者.字段`：先取字段地址（接收者是右值时由 expression_address 开临时槽），
            // 再按字段类型 load。
            VarTypeNode *field_type = expression_full_type(context, expression);
            if (!field_type) {
                // 类型都推不出来说明字段本身不存在（或接收者不是结构体），
                // 交给统一的诊断，它会把原因和实际类型说清楚。
                report_field_access_error(context, expression);
            }
            LLVMValueRef address = expression_address(context, expression);
            if (!address) {
                // 字段存在但拿不到地址（接收者不是可寻址的表达式）。
                free_ast((ASTNode *)field_type);
                report_error((const ASTNode *)expression,
                             "field '%s' is not addressable here", // 中文：该字段不可寻址
                             ((FieldAccessNode *)expression)->field);
            }
            LLVMValueRef value = LLVMBuildLoad2(
                context->builder, get_llvm_var_type(context, field_type),
                address, "loaded_field_access");
            free_ast((ASTNode *)field_type);
            return value;
        }
        case NODE_REFERENCE:
            return generate_reference(context, (ReferenceNode *)expression);
        case NODE_DEREFERENCE:
            return generate_dereference(context, (DereferenceNode *)expression);
        case NODE_SIZEOF: {
            SizeofNode *size_expression = (SizeofNode *)expression;
            validate_var_type(context, size_expression->operand_type);
            return LLVMSizeOf(get_llvm_var_type(
                context, size_expression->operand_type));
        }
        case NODE_CAST:
            return generate_cast_expression(context, (CastNode *)expression);
        case NODE_ARRAY_LITERAL:
            report_error((const ASTNode *)expression, "array literals can only be used to initialize array variables"); // 中文：数组字面量只能用于数组变量初始化
        case NODE_STRUCT_LITERAL:
            report_error((const ASTNode *)expression, "struct literals must be used with a struct target type"); // 中文：结构体字面量必须用于结构体目标类型
        case NODE_FUNCTION_CALL:
            {
                FunctionCallNode *call = (FunctionCallNode *)expression;
                // 无返回值函数的调用只能作语句；走到这里说明它被当成了值。
                if (call_returns_no_value(context, call)) {
                    report_error_at(call->filename, call->line, call->column,
                                    "function '%s' returns no value and cannot be used in an expression",
                                    call->name); // 中文：无返回值函数不能当表达式用
                }
                // 载荷枚举构造需要目标类型才能确定结果类型，与结构体字面量一致。
                EnumVariantNode *variant = NULL;
                EnumNode *enum_node = variant_reference(context, call->name, &variant);
                if (enum_node && enum_node->has_payload) {
                    report_error_at(call->filename, call->line, call->column,
                                    "variant construction must be used where an enum type is expected"); // 中文：载荷枚举构造必须用于期望枚举类型的场合
                }
                FunctionNode *function = resolve_call_function(context, call);
                const VarTypeNode *return_type = function_return_var_type(function);
                if (return_type && return_type->is_array) {
                    report_error((const ASTNode *)call, "array-returning function '%s' must be used as an array value",
                            call->name); // 中文：返回数组的函数必须作为数组值使用
                }
            }
            return generate_function_call(context, (FunctionCallNode *)expression);
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)expression;
            if (binary->op_type == OP_AND || binary->op_type == OP_OR) {
                return generate_logical_binary(context, binary);
            }
            // `p == null` / `p != null`：null 要按另一边的指针类型生成零值。
            // 必须在这里拦：否则 null 会走 generate_expression 生成 i32 的 0，
            // 和指针做 icmp 时类型对不上。
            if (is_null_literal(binary->left) || is_null_literal(binary->right)) {
                return generate_null_comparison(context, binary);
            }
            // 结构体（含降级后的载荷枚举）不能直接参与二元运算。不拦的话会一路走到
            // icmp/add 上，最后以「LLVM IR verification failed: Invalid operand types」
            // 的形式漏出来，用户看不到任何有用的信息。String 不是具名结构体类型
            // （LITERAL_STRING），不受这条影响，它的比较在下面单独处理。
            {
                VarTypeNode *left_full =
                    expression_full_type(context, binary->left);
                VarTypeNode *right_full =
                    expression_full_type(context, binary->right);
                int left_aggregate = left_full && left_full->struct_name;
                int right_aggregate = right_full && right_full->struct_name;
                free_ast((ASTNode *)left_full);
                free_ast((ASTNode *)right_full);
                if (left_aggregate || right_aggregate) {
                    if (binary->op_type == OP_EQUAL ||
                        binary->op_type == OP_NOT_EQUAL) {
                        report_error((const ASTNode *)binary,
                            "struct values cannot be compared directly; compare their fields one by one"); // 中文：结构体不能直接比较，逐字段比较
                    }
                    report_error((const ASTNode *)binary,
                        "struct values do not support arithmetic or bitwise operators"); // 中文：结构体不支持算术/位运算
                }
            }
            enum LiteralType left_type = expression_type(context, binary->left);
            enum LiteralType right_type = expression_type(context, binary->right);
            if (left_type == LITERAL_STRING || right_type == LITERAL_STRING) {
                if (left_type != LITERAL_STRING || right_type != LITERAL_STRING) {
                    report_error((const ASTNode *)binary, "String operations require two String values");
                }
                if (binary->op_type == OP_ADD) {
                    return generate_string_concat(context, binary);
                }
                if (binary->op_type < OP_EQUAL ||
                    binary->op_type > OP_GREATER_THAN_OR_EQUAL) {
                    fprintf(stderr,
                            "error: String values only support concatenation and comparison operators\n");
                    exit(1);
                }
                return generate_string_comparison(context, binary);
            }
            if (is_float_type(left_type) || is_float_type(right_type)) {
                if (is_bitwise_operator(binary->op_type)) {
                    fprintf(stderr,
                        "error: bitwise operators require integer operands\n"); // 中文：位运算需要整数操作数
                    exit(1);
                }
                return generate_float_binary(
                    context, binary, common_float_type(left_type, right_type));
            }
            enum LiteralType operand_type = common_integer_type(left_type, right_type);
            return generate_integer_binary(context, binary, operand_type);
        }
        default:
            break;
    }

    report_error((const ASTNode *)expression, "unsupported expression type"); // 中文：不支持的表达式类型
}

// 把可变参数实参提升到 C 的默认实参提升规则要求的宽度：
// 位宽小于 32 的整数提升成 i32，float 提升成 double。
// C 的 printf 变参没有 i128/u128 对应的标准格式；超过 64 位的整数必须
// 截断为 i64，不能把 LLVM 的 i128 直接传给 vfprintf。后者在部分 ABI（如
// Cygwin x86_64）会改变后续变参的位置，甚至导致 vfprintf 段错误。
//
// 是否「需要提升」看生成出来的 LLVM 值类型，而不是 expression_type —— 后者对指针变量
// 返回的是元素类型（`*u8` 会报成 u8），照它提升会把 64 位指针截成 32 位。
// 但窄整数该用符号扩展还是零扩展只能从源语言类型看出来（i8 要 sext 才是 -3，u8 要 zext），
// 所以这一步再回头看 expression_type。
static LLVMValueRef promote_variadic_argument(CodeGenContext *context, ASTNode *expression) {
    // C 变参不知道 struct String 的布局；`%s` 仍然需要 UTF-8 数据指针。
    // 具名 String 参数（格式串）保持完整 struct String，由 Runtime 读取 length/data。
    //
    // 先判类型再取値：`&String` 的 expression_type 也是 LITERAL_STRING，
    // generate_string_operand 会把引用读成 String，取 data 时才不会把指针当结构体。
    if (expression_type(context, expression) == LITERAL_STRING) {
        return string_data(context, generate_string_operand(context, expression),
                           "vararg_string_data");
    }

    LLVMValueRef value = generate_expression(context, expression);
    if (!value) return value;

    LLVMTypeRef llvm_type = LLVMTypeOf(value);
    LLVMTypeKind kind = LLVMGetTypeKind(llvm_type);
    if (kind == LLVMFloatTypeKind) {
        return LLVMBuildFPExt(context->builder, value,
            LLVMDoubleTypeInContext(context->context), "vararg_fpext");
    }
    if (kind != LLVMIntegerTypeKind) {
        // 指针和 double 本身已符合变参 ABI。
        return value;
    }

    unsigned width = LLVMGetIntTypeWidth(llvm_type);
    if (width > 64) {
        LLVMTypeRef int64_type = LLVMInt64TypeInContext(context->context);
        // printf 的 %lld/%llu 都按 64 位读取；这里保留低 64 位，和 C
        // 整数转换到 unsigned/signed long long 的模 2^64 语义一致。
        return LLVMBuildTrunc(context->builder, value, int64_type, "vararg_trunc");
    }
    if (width >= 32) {
        // i32/i64 已符合 C 变参 ABI。
        return value;
    }

    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);
    // bool 的 i1 在 is_unsigned_type 里算无符号，于是走零扩展，和 C 的 _Bool → int 一致。
    return is_unsigned_type(expression_type(context, expression))
        ? LLVMBuildZExt(context->builder, value, int32_type, "vararg_zext")
        : LLVMBuildSExt(context->builder, value, int32_type, "vararg_sext");
}

// print 的便利行为：只给一个实参、而且它不是字符串字面量时，按实参类型挑一个格式串，
// 等价于 printf(格式串, 实参)。String 在这里提取 data 给 C 的 `%s`。
//
// 这里只处理「非字符串字面量」那一路：字符串字面量开头的调用不需要特判，它会被当成
// 普通的变参转发，由 print 合并到 printf 之后直接生成 printf 调用。
static LLVMValueRef generate_auto_format_print(
    CodeGenContext *context, FunctionCallNode *call) {
    if (!context->printf_func) return NULL;

    ASTNode *first = call->arguments;
    enum LiteralType type = expression_type(context, first);
    if (type == LITERAL_STRING) {
        LLVMValueRef value = generate_expression(context, first);
        LLVMValueRef arguments[2] = {
            LLVMBuildGlobalStringPtr(context->builder, "%s", "format_string"),
            string_data(context, value, "printed_string_data")
        };
        return LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                              arguments, 2, "printf_result");
    }
    if (type == LITERAL_C_STRING) {
        LLVMValueRef arguments[2] = {
            LLVMBuildGlobalStringPtr(context->builder, "%s", "format_string"),
            generate_expression(context, first)
        };
        return LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                              arguments, 2, "printf_result");
    }
    if (type == LITERAL_CHAR) {
        LLVMTypeRef char_type = get_llvm_type(context, LITERAL_CHAR);
        LLVMValueRef value = generate_expression(context, first);
        LLVMValueRef formatted = call_runtime_function(
            context, "__tap_format_char", get_llvm_type(context, LITERAL_STRING),
            &value, &char_type, 1);
        LLVMValueRef arguments[2] = {
            LLVMBuildGlobalStringPtr(context->builder, "%s", "format_string"),
            string_data(context, formatted, "formatted_char_data")
        };
        return LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                              arguments, 2, "printf_result");
    }
    // 用户自定义的具名类型：走 Display 的 to_string()，再按 %s 输出。
    // 标量 / String / c_string / char 已经在上面处理，这里只剩 struct / enum。
    VarTypeNode *record_type = expression_full_type(context, first);
    if (record_type && !record_type->is_reference && !record_type->is_pointer &&
        (record_type->struct_name || record_type->enum_name)) {
        const char *type_name = record_type->struct_name
            ? record_type->struct_name : record_type->enum_name;
        // 借一次普通方法查找来定位 to_string$Type：trait impl 的方法在解析期就已经
        // 脱糖成顶层函数，所以这里不需要区分它是 trait 方法还是固有方法。
        FunctionCallNode *probe = create_function_call("to_string");
        probe->receiver = first;
        probe->filename = call->filename;
        probe->line = call->line;
        probe->column = call->column;
        FunctionNode *method = resolve_method_call(context, probe, NULL);
        if (!method) {
            report_error_at(call->filename, call->line, call->column,
                            "type '%s' cannot be printed: implement `Display` with "
                            "`fn to_string(&self): String`", // 中文：该类型不能直接打印
                            function_base_name(type_name));
        }
        LLVMValueRef text = generate_method_call(context, probe, method, 0);
        LLVMValueRef arguments[2] = {
            LLVMBuildGlobalStringPtr(context->builder, "%s", "format_string"),
            string_data(context, text, "display_text_data")
        };
        LLVMValueRef result = LLVMBuildCall2(context->builder, context->printf_type,
                                             context->printf_func, arguments, 2,
                                             "printf_result");
        free(probe->name);
        free(probe);
        free_ast((ASTNode *)record_type);
        return result;
    }
    free_ast((ASTNode *)record_type);

    const char *format = "%d";
    if (is_float_type(type)) {
        format = "%f";
    } else if (is_integer_type(type) && integer_type_bits(type) > 32) {
        format = is_unsigned_type(type) ? "%llu" : "%lld";
    } else if (is_unsigned_type(type)) {
        format = "%u";
    }

    LLVMValueRef arguments[2] = {
        LLVMBuildGlobalStringPtr(context->builder, format, "format_string"),
        promote_variadic_argument(context, first)
    };
    return LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                          arguments, 2, "printf_result");
}

static void generate_statement_list(CodeGenContext *context, ASTNode *statement);

// 调试信息辅助函数定义在文件后部（create_codegen_context 之后），这里先声明。
static void debug_info_begin_function(CodeGenContext *context, LLVMValueRef llvm_function,
                                      const char *name, const char *file_path,
                                      unsigned line, int is_local_to_unit);
static void debug_set_location(CodeGenContext *context, const ASTNode *node);
static void debug_set_location_at(CodeGenContext *context, unsigned line, unsigned column);
static void debug_info_finalize(CodeGenContext *context);

// 生成变量或结构体字段赋值语句。
static void generate_assignment(CodeGenContext *context, AssignmentNode *assignment) {
    if (expression_is_void_call(context, assignment->expression)) {
        report_error((const ASTNode *)assignment->expression,
                     "function '%s' returns no value and cannot be used in an expression", // 中文：无返回值函数不能当表达式用
                     ((FunctionCallNode *)assignment->expression)->name);
    }
    Symbol *symbol = find_symbol(context, assignment->name);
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

// 判断数组元素的标量类型是否允许写入目标元素类型。
static int array_element_type_compatible(
    enum LiteralType expected, enum LiteralType actual) {
    return scalar_types_compatible(expected, actual);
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
    LLVMBuildStore(context->builder, value, address);
}

// 递归校验嵌套数组字面量，并把每个标量叶子写入数组存储。
static void generate_array_initializer(
    CodeGenContext *context, LLVMValueRef storage,
    const VarTypeNode *array_type, ArrayLiteralNode *literal) {
    uint64_t initializer_count = literal->is_repeat
        ? literal->repeat_count
        : literal->count;
    if (initializer_count != array_type->array_length) {
        fprintf(stderr,
            "error: array initializer has %llu elements, but declared length is %llu\n", // 中文：数组初始化元素数量与声明长度不一致
            (unsigned long long)initializer_count,
            (unsigned long long)array_type->array_length);
        exit(1);
    }

    LLVMTypeRef llvm_array_type = get_llvm_var_type(context, array_type);
    const VarTypeNode *element_type = array_type->element_type;
    ASTNode *element = literal->elements;
    for (uint64_t index = 0; index < initializer_count; index++) {
        ASTNode *current_element = literal->is_repeat ? literal->elements : element;
        LLVMValueRef indexes[2] = {
            LLVMConstInt(LLVMInt64TypeInContext(context->context), 0, 0),
            LLVMConstInt(LLVMInt64TypeInContext(context->context), index, 0)
        };
        LLVMValueRef element_address = LLVMBuildGEP2(
            context->builder, llvm_array_type, storage, indexes, 2,
            "array_init_element_ptr");

        if (element_type->is_array) {
            if (!current_element || current_element->type != NODE_ARRAY_LITERAL) {
                report_error((const ASTNode *)literal, "multidimensional array initialization requires nested array literals"); // 中文：多维数组初始化需要嵌套数组字面量
            }
            generate_array_initializer(
                context, element_address, element_type, (ArrayLiteralNode *)current_element);
            if (!literal->is_repeat) element = element->next;
            continue;
        }

        if (!current_element || current_element->type == NODE_ARRAY_LITERAL) {
            report_error((const ASTNode *)current_element, "array element type mismatch"); // 中文：数组元素类型不匹配
        }
        if (element_type->is_pointer) {
            if (!expression_assignable_to(context, current_element, element_type)) {
                report_error((const ASTNode *)current_element, "array element type mismatch"); // 中文：数组元素类型不匹配
            }
            LLVMValueRef value = generate_expression_for_type(
                context, current_element, element_type);
            LLVMBuildStore(context->builder, value, element_address);
            if (!literal->is_repeat) element = element->next;
            continue;
        }
        // 具名类型（结构体 / 枚举）必须按完整类型生成 —— 走标量路径会把结构体字面量
        // 当成标量处理，报出「struct literals must be used with a struct target type」。
        if (element_type->struct_name || element_type->enum_name) {
            if (!expression_assignable_to(context, current_element, element_type)) {
                report_error((const ASTNode *)current_element, "array element type mismatch"); // 中文：数组元素类型不匹配
            }
            LLVMValueRef value = generate_expression_for_type(
                context, current_element, element_type);
            // 元素按值写进数组：`[v, w]` 里 v / w 的值被搬进了槽位。
            note_expression_moved(context, current_element, element_type);
            LLVMBuildStore(context->builder, value, element_address);
            if (!literal->is_repeat) element = element->next;
            continue;
        }
        enum LiteralType actual_type = expression_type(context, current_element);
        if (element_type->enum_name
                ? !expression_assignable_to(context, current_element, element_type)
                : !array_element_type_compatible(element_type->type, actual_type)) {
            report_error((const ASTNode *)current_element, "array element type mismatch"); // 中文：数组元素类型不匹配
        }
        LLVMValueRef value = generate_expression_as(
            context, current_element, element_type->type);
        LLVMBuildStore(context->builder, value, element_address);
        if (!literal->is_repeat) element = element->next;
    }
}

// 按期望数组类型生成数组值。
static LLVMValueRef generate_array_value(
    CodeGenContext *context, ASTNode *expression, const VarTypeNode *expected_type) {
    if (!expected_type || !expected_type->is_array) {
        report_error((const ASTNode *)expression, "expected array type"); // 中文：期望数组类型
    }

    LLVMTypeRef llvm_array_type = get_llvm_var_type(context, expected_type);
    if (expression && expression->type == NODE_IDENTIFIER) {
        IdentifierNode *identifier = (IdentifierNode *)expression;
        Symbol *symbol = find_symbol(context, identifier->name);
        if (!symbol) {
            report_undefined_name(context, identifier->name,
                                  (const ASTNode *)expression);
        }
        if (!symbol->array_type || !tap_type_equal(symbol->array_type, expected_type)) {
            report_error((const ASTNode *)expression, "array type mismatch"); // 中文：数组类型不匹配
        }
        return LLVMBuildLoad2(context->builder, llvm_array_type,
                              symbol->value, "array_value");
    }

    if (expression && expression->type == NODE_FUNCTION_CALL) {
        FunctionCallNode *call = (FunctionCallNode *)expression;
        FunctionNode *function = resolve_call_function(context, call);
        const VarTypeNode *return_type = function_return_var_type(function);
        if (!return_type || !return_type->is_array ||
            !tap_type_equal(return_type, expected_type)) {
            report_error((const ASTNode *)call, "array return type mismatch"); // 中文：数组返回类型不匹配
        }
        return generate_function_call(context, call);
    }

    if (expression && expression->type == NODE_INDEX_EXPRESSION) {
        const VarTypeNode *element_type = NULL;
        LLVMValueRef address = generate_index_address(
            context, (IndexExpressionNode *)expression, &element_type);
        if (!element_type || !element_type->is_array ||
            !tap_type_equal(element_type, expected_type)) {
            report_error((const ASTNode *)expression, "array type mismatch"); // 中文：数组类型不匹配
        }
        return LLVMBuildLoad2(context->builder, llvm_array_type,
                              address, "array_slice_value");
    }

    // 数组字面量出现在**要求数组值**的位置（结构体字段、枚举载荷实参、return）。
    // 变量初始化不走这里 —— 那条路径直接往变量的槽位里逐元素写，所以以前只有
    // 字面量能初始化变量、不能当值用。这里给一个字面量开临时槽位，复用同一套
    // 逐元素写入逻辑，再整体 load 出来。
    if (expression && expression->type == NODE_ARRAY_LITERAL) {
        LLVMValueRef storage =
            create_entry_alloca(context, llvm_array_type, "array_literal");
        generate_array_initializer(context, storage, expected_type,
                                   (ArrayLiteralNode *)expression);
        return LLVMBuildLoad2(context->builder, llvm_array_type, storage,
                              "array_literal_value");
    }

    report_error((const ASTNode *)expression, "expression does not produce an array value"); // 中文：表达式不产生数组值
}


// 找到下标赋值目标最外层数组变量名。
static const char *index_base_name(ASTNode *expression) {
    if (!expression) return NULL;
    if (expression->type == NODE_IDENTIFIER) {
        return ((IdentifierNode *)expression)->name;
    }
    if (expression->type == NODE_INDEX_EXPRESSION) {
        return index_base_name(((IndexExpressionNode *)expression)->array);
    }
    return NULL;
}

// 生成数组元素赋值语句。
static void generate_index_assignment(
    CodeGenContext *context, IndexAssignmentNode *assignment) {
    const char *base_name = index_base_name((ASTNode *)assignment->target);
    Symbol *symbol = base_name ? find_symbol(context, base_name) : NULL;
    if (symbol && symbol->is_const) {
        report_error((const ASTNode *)assignment, "cannot assign to constant '%s'", base_name); // 中文：不能给常量赋值
    }

    const VarTypeNode *element_type = NULL;
    LLVMValueRef address = generate_index_address(
        context, assignment->target, &element_type);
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
        LLVMBuildStore(context->builder, value, address);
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
        LLVMBuildStore(context->builder, value, address);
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
    LLVMBuildStore(context->builder, value, address);
}

// 将 if/for 条件表达式规范化为 LLVM i1 值。
static LLVMValueRef condition_value(CodeGenContext *context, ASTNode *condition) {
    LLVMValueRef value = generate_expression(context, condition);
    enum LiteralType type = expression_type(context, condition);
    if (type == LITERAL_BOOL) return value;
    if (is_integer_type(type)) {
        LLVMValueRef zero = LLVMConstInt(get_llvm_type(context, type), 0, 0);
        return LLVMBuildICmp(context->builder, LLVMIntNE, value, zero, "if_condition");
    }
    report_error((const ASTNode *)condition, "if condition must be an integer or boolean expression"); // 中文：if 条件必须是整数或布尔表达式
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

// 取出表达式的完整声明类型；标量表达式返回 NULL。
static const VarTypeNode *expression_var_type(
    CodeGenContext *context, ASTNode *expression) {
    if (!expression) return NULL;
    if (expression->type == NODE_IDENTIFIER) {
        Symbol *symbol =
            find_symbol(context, ((IdentifierNode *)expression)->name);
        return symbol ? symbol->declared_type : NULL;
    }
    if (expression->type == NODE_FUNCTION_CALL) {
        FunctionCallNode *call = (FunctionCallNode *)expression;
        FunctionNode *function = resolve_call_function(context, call);
        return function_return_var_type(function);
    }
    if (expression->type == NODE_INDEX_EXPRESSION) {
        return indexed_value_type(context, expression);
    }
    // 字段访问：`match (h.e)` 这类写法要能拿到字段的完整类型。
    //
    // 这个函数是**借用**版（返回的指针归调用方之外的某处所有），而
    // expression_full_type 返回的是调用方拥有的副本，所以让它把类型落进节点的
    // resolved_type 缓存，再把缓存借出去。顺手归一化一次：解析期把枚举类型名存在
    // enum_name 里，带载荷的枚举降级后是同名结构体，match 靠 struct_name 找内部
    // 结构体，不归一化就会一路走到「requires a payload enum type」。
    if (expression->type == NODE_FIELD_ACCESS) {
        VarTypeNode *owned = expression_full_type(context, expression);
        free_ast((ASTNode *)owned);
        if (expression->resolved_type) {
            validate_var_type(context, expression->resolved_type);
        }
        return expression->resolved_type;
    }
    return NULL;
}

// 在枚举声明中按名字查找成员。
static EnumVariantNode *find_enum_variant(EnumNode *enum_node, const char *name) {
    for (ASTNode *node = enum_node->variants; node; node = node->next) {
        EnumVariantNode *variant = (EnumVariantNode *)node;
        if (strcmp(variant->name, name) == 0) return variant;
    }
    return NULL;
}

// 取出 match 被匹配值所属的载荷枚举；不满足条件时给出诊断并退出。
static EnumNode *matched_payload_enum(
    CodeGenContext *context, MatchStatementNode *match_node,
    const VarTypeNode **matched_type_out) {
    const VarTypeNode *matched =
        expression_var_type(context, match_node->expression);
    EnumNode *enum_node =
        matched ? struct_tagged_enum(context, matched->struct_name) : NULL;
    if (!enum_node || !enum_node->has_payload) {
        fprintf(stderr,
            "error: match requires a value of a payload enum type\n"); // 中文：match 需要载荷枚举类型的值
        exit(1);
    }
    if (matched_type_out) *matched_type_out = matched;
    return enum_node;
}

// 校验 match：分支必须覆盖全部成员或包含通配分支，绑定数量必须与载荷数量一致。
static void validate_match_statement(
    CodeGenContext *context, MatchStatementNode *match_node) {
    EnumNode *enum_node = matched_payload_enum(context, match_node, NULL);

    int has_wildcard = 0;
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        MatchArmNode *arm = (MatchArmNode *)node;
        if (!arm->variant_name) {
            if (arm->bindings) {
                report_error_at(arm->filename, arm->line, arm->column,
                                "wildcard arm cannot bind payload values"); // 中文：通配分支不能绑定载荷
            }
            has_wildcard = 1;
            continue;
        }
        if (strcmp(arm->enum_name, enum_node->name) != 0) {
            report_error_at(arm->filename, arm->line, arm->column,
                            "arm pattern '%s.%s' does not belong to enum '%s'",
                            arm->enum_name, arm->variant_name, enum_node->name); // 中文：分支模式不属于该枚举
        }
        EnumVariantNode *variant = find_enum_variant(enum_node, arm->variant_name);
        if (!variant) {
            report_error_at(arm->filename, arm->line, arm->column,
                            "enum '%s' has no variant '%s'",
                            function_base_name(enum_node->name),
                            arm->variant_name); // 中文：枚举没有该成员
        }
        unsigned bindings = 0;
        for (ASTNode *binding = arm->bindings; binding; binding = binding->next) {
            bindings++;
        }
        unsigned payload = variant_payload_count(variant);
        if (bindings != payload) {
            report_error_at(arm->filename, arm->line, arm->column,
                            "variant '%s.%s' has %u payload value(s), but the arm binds %u",
                            enum_node->name, variant->name, payload, bindings); // 中文：绑定数量与载荷数量不一致
        }
    }

    // 逐个成员统计覆盖次数：重复分支和遗漏分支都在这里报出来。
    for (ASTNode *node = enum_node->variants; node; node = node->next) {
        EnumVariantNode *variant = (EnumVariantNode *)node;
        unsigned matches = 0;
        MatchArmNode *first_arm = NULL;
        for (ASTNode *arm_node = match_node->arms;
             arm_node; arm_node = arm_node->next) {
            MatchArmNode *arm = (MatchArmNode *)arm_node;
            if (arm->variant_name && strcmp(arm->variant_name, variant->name) == 0) {
                if (matches == 0) first_arm = arm;
                matches++;
            }
        }
        if (matches > 1) {
            report_error_at(first_arm->filename, first_arm->line,
                            first_arm->column, "variant '%s.%s' is matched more than once",
                            enum_node->name, variant->name); // 中文：成员被重复匹配
        }
        if (matches == 0 && !has_wildcard) {
            fprintf(stderr,
                "error: match is not exhaustive: variant '%s.%s' is not covered\n",
                enum_node->name, variant->name); // 中文：match 未穷尽
            exit(1);
        }
    }
}

// 判断语句链是否在所有可达路径上结束于 return。
// 这里只做控制流形状分析，不尝试推断条件恒真、循环是否会执行等运行时事实：
// 普通 if 没有 else、以及 for/while 都不能满足「函数一定返回」的要求。
static int statement_list_definitely_returns(ASTNode *statement);

// 判断语句链中是否出现了**带返回值**的 return。这个检查和“所有路径都返回”的检查不同：
// 对于无返回值函数（省略了 `: T`），裸 `return;` 是合法的提前退出，只有 `return value;`
// 才是错的。
static int statement_list_contains_valued_return(ASTNode *statement);

static int statement_contains_valued_return(ASTNode *statement) {
    if (!statement) return 0;

    switch (statement->type) {
        case NODE_RETURN:
            return ((ReturnNode *)statement)->expression != NULL;
        case NODE_IF_STATEMENT: {
            IfStatementNode *if_node = (IfStatementNode *)statement;
            return statement_list_contains_valued_return(if_node->consequence) ||
                   statement_list_contains_valued_return(if_node->alternative);
        }
        case NODE_FOR_STATEMENT: {
            ForStatementNode *for_node = (ForStatementNode *)statement;
            return statement_list_contains_valued_return(for_node->initializer) ||
                   statement_list_contains_valued_return(for_node->update) ||
                   statement_list_contains_valued_return(for_node->body);
        }
        case NODE_MATCH_STATEMENT: {
            MatchStatementNode *match_node = (MatchStatementNode *)statement;
            for (ASTNode *node = match_node->arms; node; node = node->next) {
                MatchArmNode *arm = (MatchArmNode *)node;
                if (statement_list_contains_valued_return(arm->body)) return 1;
            }
            return 0;
        }
        default:
            return 0;
    }
}

static int statement_list_contains_valued_return(ASTNode *statement) {
    for (; statement; statement = statement->next) {
        if (statement_contains_valued_return(statement)) return 1;
    }
    return 0;
}

static int statement_definitely_returns(ASTNode *statement) {
    if (!statement) return 0;

    switch (statement->type) {
        case NODE_RETURN:
            return 1;
        case NODE_IF_STATEMENT: {
            IfStatementNode *if_node = (IfStatementNode *)statement;
            return if_node->alternative != NULL &&
                   statement_list_definitely_returns(if_node->consequence) &&
                   statement_list_definitely_returns(if_node->alternative);
        }
        case NODE_MATCH_STATEMENT: {
            MatchStatementNode *match_node = (MatchStatementNode *)statement;
            if (!match_node->arms) return 0;
            for (ASTNode *node = match_node->arms; node; node = node->next) {
                MatchArmNode *arm = (MatchArmNode *)node;
                // 表达式形式的 arm 没有语句体，不能作为语句的 return 终点。
                if (!arm->body || !statement_list_definitely_returns(arm->body)) {
                    return 0;
                }
            }
            return 1;
        }
        case NODE_FUNCTION_CALL: {
            // Prelude 的 panic/exit 都不会返回；把它们视为控制流终点，允许
            // `fn unwrap<T>(): T` 这类函数在失败分支调用 panic 后结束。
            FunctionCallNode *call = (FunctionCallNode *)statement;
            return strcmp(call->name, "panic") == 0 ||
                   strcmp(call->name, "exit") == 0;
        }
        default:
            return 0;
    }
}

static int statement_list_definitely_returns(ASTNode *statement) {
    for (; statement; statement = statement->next) {
        if (statement_definitely_returns(statement)) return 1;
    }
    return 0;
}

// 有显式返回类型的普通函数必须在所有路径返回值。省略 `: T` 的函数是无返回值函数
// （LITERAL_VOID），落到末尾就是 `ret void`，不要求返回值。
static void validate_function_returns(CodeGenContext *context, FunctionNode *function) {
    if (!function || function->is_extern || !function->return_type) return;
    if (statement_list_definitely_returns(function->body)) return;

    codegen_error_at(context, function->filename, function->line, function->column,
                     "function '%s' may exit without returning a value",
                     function->name);
}

// 无返回值函数（省略了 `: T`）允许裸 `return;` 提前退出，但 `return value;` 是错的 ——
// 没有返回类型能承载那个值。
static void validate_implicit_return(CodeGenContext *context, FunctionNode *function) {
    if (!function || function->is_extern || function->return_type) return;
    if (!statement_list_contains_valued_return(function->body)) return;

    codegen_error_at(context, function->filename, function->line, function->column,
                     "function '%s' returns no value, so `return` cannot carry one",
                     function->name);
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
                    struct_type, storage, field_index, "payload_pointer");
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

// match 的表达式形式：每个分支产出一个值，全部写进同一个结果槽，末尾统一读出来。
// 结果类型由调用处提供（和结构体字面量一样需要目标类型），所以不需要推导分支类型。
static LLVMValueRef generate_match_expression(
    CodeGenContext *context, MatchStatementNode *match_node,
    const VarTypeNode *target_type) {
    validate_match_statement(context, match_node);

    // 每个分支都必须有值，否则这个 match 没有结果。
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        if (!((MatchArmNode *)node)->value) {
            fprintf(stderr,
                "error: every arm of a match expression must produce a value\n");
            exit(1); // 中文：match 表达式的每个分支都必须有值
        }
    }

    const VarTypeNode *matched = NULL;
    EnumNode *enum_node = matched_payload_enum(context, match_node, &matched);
    StructNode *struct_node = tap_find_struct(context->program, matched->struct_name);
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, matched->struct_name);
    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);
    LLVMTypeRef result_type = get_llvm_var_type(context, target_type);

    LLVMValueRef storage = NULL;
    int owns_matched = 0;
    // 同语句形式：载荷搬进分支之后，被匹配变量不能再析构一遍。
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
        // 和语句形式一样：临时被匹配值归 match 自己释放，不能留给语句末的 flush。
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

    // 结果槽放在入口块，保证每个分支都能写进去。
    LLVMValueRef result_slot = create_entry_alloca(context, result_type, "match_result");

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
                    struct_type, storage, field_index, "payload_pointer");
                const char *name = ((IdentifierNode *)binding)->name;
                LLVMValueRef slot = create_entry_alloca(context, field_type, name);
                LLVMBuildStore(context->builder,
                    LLVMBuildLoad2(context->builder, field_type, pointer, "payload"),
                    slot);
                insert_typed_symbol(context, name, slot, field->field_type, 0);
                if (binding_takes_ownership(context, field->field_type)) {
                    context->symbols->owns_value = 1;
                }
            }
        }

        LLVMValueRef arm_value =
            generate_expression_for_type(context, arm->value, target_type);
        // `Ok(v) => v` 这种把绑定原样交出去的写法：所有权已经转给结果槽，绑定不能再
        // 析构一次。先判「搬走」再决定要不要 retain —— 反过来的话绑定被标记跳过，
        // retain 出来的那一份就永远没人放（`Holder { name: String }` 每条分支漏一块）。
        int arm_moved = note_expression_moved(context, arm->value, target_type);
        // 分支值是结果槽里那份引用的来源：临时值直接转交，搬过来的变量带着自己那份，
        // 只有别处借来的值（字面量、常量）才 retain 一份。
        if (!arm_moved && type_contains_string(context, target_type) &&
            !take_pending_owned(context, arm_value)) {
            emit_retain_value(context, arm_value, target_type);
        }
        pop_symbols_to(context, arm_mark);
        LLVMBuildStore(context->builder, arm_value, result_slot);
        LLVMBuildBr(context->builder, end_block);
    }

    free(arm_blocks);
    LLVMPositionBuilderAtEnd(context->builder, end_block);
    // 分支合流后再释放被匹配值：分支里读的是它的字段。
    if (owns_matched) {
        emit_drop_slot_ex(context, storage, matched, 0, moved_fields);
    }
    free(moved_fields);
    LLVMValueRef result_value =
        LLVMBuildLoad2(context->builder, result_type, result_slot, "match_result_value");
    // 读出来的就是整个表达式的值，按临时值登记，交给上层转移或语句末释放。
    if (type_contains_string(context, target_type)) {
        note_owned_temporary(context, result_value, target_type);
    }
    return result_value;
}

// 把 value 从 source_type 转到 target_type；两边都是标量时插一条转换指令。
static LLVMValueRef try_payload_value(
    CodeGenContext *context, LLVMValueRef value, const VarTypeNode *source_type,
    const VarTypeNode *target_type) {
    if (!target_type || tap_type_equal(source_type, target_type)) return value;
    if (source_type && target_type && !target_type->struct_name &&
        !target_type->is_pointer && !target_type->is_array) {
        return cast_value(context, value, source_type->type, target_type->type);
    }
    fprintf(stderr,
        "error: `?` cannot convert the payload to the enclosing return type\n");
    exit(1); // 中文：? 无法把载荷转成所在函数的返回类型
    return value;
}

// `expr?`：内层求值为 Result，成功时整个表达式取载荷，失败时从当前函数提前返回 Err。
// 目标类型由调用处提供（和 match 表达式、结构体字面量一样）。
static LLVMValueRef generate_try_expression(
    CodeGenContext *context, TryNode *try_node, const VarTypeNode *target_type) {
    const VarTypeNode *inner_type = expression_var_type(context, try_node->inner);
    EnumNode *inner_enum = inner_type && inner_type->struct_name
        ? struct_tagged_enum(context, inner_type->struct_name) : NULL;
    if (!inner_enum || !inner_enum->has_payload) {
        report_error_at(try_node->filename, try_node->line, try_node->column,
                        "`?` requires a Result value"); // 中文：? 需要 Result 类型的值
    }

    // 所在函数的返回类型必须也是载荷枚举，否则 Err 带不出去。
    const VarTypeNode *return_type = context->current_return_var_type;
    EnumNode *return_enum = return_type && return_type->struct_name
        ? struct_tagged_enum(context, return_type->struct_name) : NULL;
    if (!return_enum || !return_enum->has_payload) {
        report_error_at(try_node->filename, try_node->line, try_node->column,
                        "`?` requires the enclosing function to return a payload enum");
        // 中文：? 要求所在函数返回载荷枚举
    }

    EnumVariantNode *ok_variant = find_enum_variant(inner_enum, "Ok");
    EnumVariantNode *err_variant = find_enum_variant(inner_enum, "Err");
    EnumVariantNode *return_err = find_enum_variant(return_enum, "Err");
    if (!ok_variant || !err_variant || !return_err) {
        report_error_at(try_node->filename, try_node->line, try_node->column,
                        "`?` requires Ok and Err variants");
        // 中文：? 要求 Ok 和 Err 两个成员
    }

    StructNode *inner_struct_node = tap_find_struct(context->program, inner_type->struct_name);
    LLVMTypeRef inner_struct = get_llvm_struct_type_by_name(
        context, inner_type->struct_name);
    LLVMTypeRef i32_type = LLVMInt32TypeInContext(context->context);

    LLVMValueRef inner_value =
        generate_expression_for_type(context, try_node->inner, inner_type);
    // `?` 自己接管「内层 Result 的释放」：它的两条路径会分别在不同基本块里收尾，
    // 交给语句末的统一 flush 会引用一个不支配后续块的 SSA 值（IR 验证直接失败）。
    int owns_inner = take_pending_owned(context, inner_value);
    // 内层是变量 / 字段读时摘不到临时值，但 `?` 同样会把载荷搬出去：这个 Result 从此
    // 是空壳，作用域退出时不能再析构它。不标记的话，载荷归新变量所有、空壳归老变量
    // 所有 —— 同一个句柄被析构两次（`let v: Vec = r?;` 直接 double free）。
    if (!owns_inner) {
        owns_inner = note_expression_moved(context, try_node->inner, inner_type);
    }
    LLVMValueRef slot = create_entry_alloca(context, inner_struct, "try_value");
    LLVMBuildStore(context->builder, inner_value, slot);

    LLVMValueRef tag = LLVMBuildLoad2(context->builder, i32_type,
        LLVMBuildStructGEP2(context->builder, inner_struct, slot, 0, "try_tag_ptr"),
        "try_tag");

    LLVMValueRef function =
        LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef err_block = LLVMAppendBasicBlockInContext(
        context->context, function, "try_err");
    LLVMBasicBlockRef ok_block = LLVMAppendBasicBlockInContext(
        context->context, function, "try_ok");
    LLVMBuildCondBr(context->builder,
        LLVMBuildICmp(context->builder, LLVMIntEQ, tag,
            LLVMConstInt(i32_type, ok_variant->tag, 0), "try_is_ok"),
        ok_block, err_block);

    // 失败：把内层 Err 的载荷搬到当前函数的返回类型上，然后 ret。
    LLVMPositionBuilderAtEnd(context->builder, err_block);
    {
        StructFieldNode *source_field =
            struct_field_at(inner_struct_node, err_variant->field_index);
        LLVMTypeRef source_type = get_llvm_var_type(context, source_field->field_type);
        LLVMValueRef payload = LLVMBuildLoad2(context->builder, source_type,
            LLVMBuildStructGEP2(context->builder, inner_struct, slot,
                err_variant->field_index, "try_err_ptr"),
            "try_err_value");

        StructNode *return_struct_node = tap_find_struct(context->program, return_type->struct_name);
        StructFieldNode *target_field =
            struct_field_at(return_struct_node, return_err->field_index);
        LLVMTypeRef return_struct = get_llvm_struct_type_by_name(
            context, return_type->struct_name);
        // 从全零起步，不用 undef：降级后的枚举把所有变体的载荷展平在一起，没激活的
        // 那个字段会留给调用方按 String 递归释放。undef 里是垃圾指针，release 一读就崩，
        // 而且崩不崩取决于栈上新旧内容 —— 只在「恰好跑过别的函数」时才复现。
        LLVMValueRef result = LLVMConstNull(return_struct);
        result = LLVMBuildInsertValue(context->builder, result,
            LLVMConstInt(i32_type, return_err->tag, 0), 0, "try_return_tag");
        result = LLVMBuildInsertValue(context->builder, result,
            try_payload_value(context, payload, source_field->field_type,
                target_field->field_type),
            return_err->field_index, "try_return");
        // 返回值必须自己持有一份引用。两份来源要分开算：
        //   * owns_inner：那份原本就锁在 Result 里，retain 之后再把整个 Result 释放，
        //     净变化为零，引用跟着载荷进了返回值；
        //   * 内层是变量 / 字段读：引用归那个持有者，本帧退出时它会释放自己那份，
        //     所以返回值要先 retain。漏掉这一步，`let h = r?;` 的 Err 消息传回调用方
        //     时已经被局部变量带走了，读到的是空串（悬垂指针）。
        emit_retain_value(context, payload, source_field->field_type);
        if (owns_inner) {
            LLVMValueRef loaded_inner = LLVMBuildLoad2(
                context->builder, inner_struct, slot, "try_release_err");
            emit_release_value(context, loaded_inner, inner_type);
        }
        // `?` 的失败路径同样是「离开函数」，得先跑一遍和 return 相同的收尾：本帧已经
        // 建立的局部（`let buf = vec.new(); let text = f()?;` 里的 buf）不释放就是
        // 每次失败漏一份。返回值刚才已经单独 retain 过，这里只清局部，所以 has_value 传 0。
        emit_function_exit_cleanup(context, NULL, 0, 0);
        LLVMBuildRet(context->builder, result);
    }

    // 成功：取载荷，按目标类型转一下就是整个表达式的值。
    LLVMPositionBuilderAtEnd(context->builder, ok_block);
    StructFieldNode *ok_field = struct_field_at(inner_struct_node, ok_variant->field_index);
    LLVMTypeRef ok_type = get_llvm_var_type(context, ok_field->field_type);
    LLVMValueRef ok_value = LLVMBuildLoad2(context->builder, ok_type,
        LLVMBuildStructGEP2(context->builder, inner_struct, slot,
            ok_variant->field_index, "try_ok_ptr"),
        "try_ok_value");
    LLVMValueRef payload_value =
        try_payload_value(context, ok_value, ok_field->field_type, target_type);
    if (owns_inner) {
        emit_retain_value(context, ok_value, ok_field->field_type);
        LLVMValueRef loaded_inner = LLVMBuildLoad2(
            context->builder, inner_struct, slot, "try_release_ok");
        emit_release_value(context, loaded_inner, inner_type);
        // 载荷那一份引用是「表达式值」的：没人接管就要在语句末放掉，否则 `?` 每成功
        // 一次就漏一份。
        note_owned_temporary(context, payload_value, target_type);
    }
    return payload_value;
}

// 逐条生成语句列表，遇到已终结的基本块时停止。
static void generate_statement_list(CodeGenContext *context, ASTNode *statement) {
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
                    LLVMValueRef storage = create_entry_alloca(
                        context, array_type, declaration->name);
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
                     declaration->type->is_function_pointer)) {
                    LLVMTypeRef llvm_type = get_llvm_var_type(context, declaration->type);
                    LLVMValueRef storage = create_entry_alloca(
                        context, llvm_type, declaration->name);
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
                LLVMValueRef storage = create_entry_alloca(
                    context, llvm_type, declaration->name);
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

// 统计函数参数数量。
static unsigned function_param_count(FunctionNode *function) {
    unsigned count = 0;
    for (ASTNode *param = function->params; param; param = param->next) count++;
    return count;
}

// 根据函数签名创建 LLVM 函数类型。
// 函数在 tap 语言层面的返回类型（未做 extern 指针化 lowering）。
static LLVMTypeRef function_tap_return_type(
    CodeGenContext *context, FunctionNode *function) {
    return function->return_type &&
           (function->return_type->is_array ||
            function->return_type->struct_name ||
            function->return_type->is_pointer ||
            function->return_type->is_function_pointer)
        ? get_llvm_var_type(context, function->return_type)
        : get_llvm_type(context, function_return_type(function));
}

// 参数在 tap 语言层面的类型（未做 extern 指针化 lowering）。
static LLVMTypeRef function_tap_param_type(
    CodeGenContext *context, FunctionNode *function, unsigned index) {
    const VarTypeNode *param_type = function_param_var_type(function, index);
    return param_type
        ? get_llvm_var_type(context, param_type)
        : get_llvm_type(context, function_param_type(function, index));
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

// 生成指定标量类型的零值。
static LLVMValueRef zero_value(CodeGenContext *context, enum LiteralType type) {
    LLVMTypeRef llvm_type = get_llvm_type(context, type);
    if (is_integer_type(type)) return LLVMConstInt(llvm_type, 0, 0);
    if (type == LITERAL_FLOAT || type == LITERAL_F32 || type == LITERAL_F64) {
        return LLVMConstReal(llvm_type, 0.0);
    }
    return LLVMConstNull(llvm_type);
}

// 生成完整类型的零值，支持数组和结构体。
static LLVMValueRef zero_var_value(
    CodeGenContext *context, const VarTypeNode *type, enum LiteralType scalar_type) {
    if (type && (type->is_array || type->struct_name)) {
        return LLVMConstNull(get_llvm_var_type(context, type));
    }
    return zero_value(context, type ? type->type : scalar_type);
}

// 删除无法从外部可见入口触达的内部函数。
static void eliminate_unreachable_functions(CodeGenContext *context) {
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    LLVMPassBuilderOptionsSetVerifyEach(options, 1);

    // 先删除不可达定义，再丢弃未使用的 extern 声明。
    LLVMErrorRef error = LLVMRunPasses(
        context->module, "globaldce,strip-dead-prototypes", NULL, options);
    LLVMDisposePassBuilderOptions(options);
    if (error) {
        char *message = LLVMGetErrorMessage(error);
        fprintf(stderr, "LLVM GlobalDCE failed: %s\n", message); // 中文：LLVM GlobalDCE 执行失败
        LLVMDisposeErrorMessage(message);
        exit(1);
    }
}

// 创建并初始化代码生成上下文。
CodeGenContext *create_codegen_context(const char *module_name) {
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

    char *target_triple = LLVMGetDefaultTargetTriple();
    LLVMSetTarget(context->module, target_triple);
    LLVMDisposeMessage(target_triple);

    return context;
}

// ============================ 调试信息（-g） ============================
//
// 只做「行号表」级别：每个函数一个 DISubprogram，每条语句一个 DILocation。
// 不描述局部变量、不描述形参类型 —— 那要把 tap 的类型系统整个映射到 DWARF，
// 成本远大于收益。有了行号，gdb 的 `break file:line`、`bt`、`step` 就都能用了，
// 这已经解决「崩溃了只能靠 print 二分」的问题。
//
// 数据来源就是 ASTNode.loc（file / line / column），Codegen 每条语句都拿得到，
// 不需要额外的遍历。

struct DebugFileEntry {
    char *path;
    LLVMMetadataRef file;
    DebugFileEntry *next;
};

void set_codegen_debug_info(CodeGenContext *context, int enabled) {
    if (context) context->debug_info = enabled;
}

// 把 "dir/name.tp" 拆成目录和文件名 —— DIBuilderCreateFile 要分开传。
// 没有分隔符时目录记作 "."（DWARF 里表示「当前目录」）。
static void split_source_path(const char *path, char *directory, size_t directory_size,
                              const char **filename) {
    const char *last_separator = NULL;
    for (const char *cursor = path; *cursor; cursor++) {
        if (*cursor == '/' || *cursor == '\\') last_separator = cursor;
    }
    if (!last_separator) {
        snprintf(directory, directory_size, ".");
        *filename = path;
        return;
    }
    size_t length = (size_t)(last_separator - path);
    if (length >= directory_size) length = directory_size - 1;
    memcpy(directory, path, length);
    directory[length] = '\0';
    // 路径是 "/a.tp" 这种：目录就是根。
    if (length == 0) snprintf(directory, directory_size, "/");
    *filename = last_separator + 1;
}

// 按路径缓存 DIFile。函数可能来自主文件、被 import 的模块或 Prelude，
// 不缓存就会为每个函数重复建一份。
static LLVMMetadataRef debug_file_for(CodeGenContext *context, const char *path) {
    if (!path || !path[0]) path = "<unknown>";

    for (DebugFileEntry *entry = context->di_files; entry; entry = entry->next) {
        if (strcmp(entry->path, path) == 0) return entry->file;
    }

    char directory[512];
    const char *filename = path;
    split_source_path(path, directory, sizeof(directory), &filename);

    DebugFileEntry *entry = calloc(1, sizeof(DebugFileEntry));
    if (!entry) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    entry->file = LLVMDIBuilderCreateFile(
        context->di_builder, filename, strlen(filename), directory, strlen(directory));
    entry->path = strdup(path);
    entry->next = context->di_files;
    context->di_files = entry;
    return entry->file;
}

static void debug_info_initialize(CodeGenContext *context) {
    context->di_builder = LLVMCreateDIBuilder(context->module);

    LLVMMetadataRef file = debug_file_for(context, context->source_file);
    context->di_compile_unit = LLVMDIBuilderCreateCompileUnit(
        context->di_builder, LLVMDWARFSourceLanguageC, file,
        "tap", 3,          // producer
        0,                 // isOptimized：tap 目前不跑优化 pass，行号是准的
        "", 0,             // flags
        0,                 // runtime version
        "", 0,             // split debug filename
        LLVMDWARFEmissionFull, 0, 0, 0,
        "", 0,             // sysroot
        "", 0);            // SDK

    // 所有函数共用一份「不描述形参」的签名 —— 我们不生成变量级调试信息。
    context->di_subroutine_type = LLVMDIBuilderCreateSubroutineType(
        context->di_builder, file, NULL, 0, LLVMDIFlagZero);

    // LLVM 要求模块里带 Debug Info Version flag，否则后端会忽略调试信息
    // （或者在链接阶段直接报 "incompatible debug info version"）。
    LLVMAddModuleFlag(
        context->module, LLVMModuleFlagBehaviorWarning,
        "Debug Info Version", 18,
        LLVMValueAsMetadata(LLVMConstInt(
            LLVMInt32TypeInContext(context->context),
            (uint64_t)LLVMDebugMetadataVersion(), 0)));
}

// 给一个 LLVM 函数挂上 DISubprogram，并把它设为后续指令的作用域。
static void debug_info_begin_function(CodeGenContext *context, LLVMValueRef llvm_function,
                                      const char *name, const char *file_path,
                                      unsigned line, int is_local_to_unit) {
    if (!context->di_builder) return;

    LLVMMetadataRef file = debug_file_for(
        context, (file_path && file_path[0]) ? file_path : context->source_file);
    // scope 传 DIFile（不是 CU）—— 文件级函数的作用域就是它所在的文件，clang 也这么传。
    // 传 NULL 会生成 `scope: null`，LLVM 容忍，但调试器会把函数挂到「无源文件」下。
    LLVMMetadataRef subprogram = LLVMDIBuilderCreateFunction(
        context->di_builder, file,
        name, strlen(name),          // 源码里的名字
        name, strlen(name),          // linkage name：tap 没有名字改编，两者相同
        file, line,
        context->di_subroutine_type,
        is_local_to_unit ? 1 : 0, 1, // IsDefinition
        line,                        // ScopeLine
        LLVMDIFlagZero, 0);

    LLVMSetSubprogram(llvm_function, subprogram);
    context->di_current_scope = subprogram;
}

// 把后续指令的调试位置设为某一行。
static void debug_set_location_at(CodeGenContext *context, unsigned line, unsigned column) {
    if (!context->di_builder) return;
    if (!line || !context->di_current_scope) {
        LLVMSetCurrentDebugLocation2(context->builder, NULL);
        return;
    }
    LLVMMetadataRef location = LLVMDIBuilderCreateDebugLocation(
        context->context, line, column ? column : 1, context->di_current_scope, NULL);
    LLVMSetCurrentDebugLocation2(context->builder, location);
}

// 按节点自带的位置设置调试位置；节点没有位置时清空（避免继承上一条语句的行号）。
static void debug_set_location(CodeGenContext *context, const ASTNode *node) {
    if (!context->di_builder) return;
    if (!node) {
        LLVMSetCurrentDebugLocation2(context->builder, NULL);
        return;
    }
    debug_set_location_at(context, node->loc.line, node->loc.column);
}

static void debug_info_finalize(CodeGenContext *context) {
    if (!context->di_builder) return;
    LLVMDIBuilderFinalize(context->di_builder);
}

static void debug_info_dispose(CodeGenContext *context) {
    if (context->di_builder) {
        LLVMDisposeDIBuilder(context->di_builder);
        context->di_builder = NULL;
    }
    DebugFileEntry *entry = context->di_files;
    while (entry) {
        DebugFileEntry *next = entry->next;
        free(entry->path);
        free(entry);
        entry = next;
    }
    context->di_files = NULL;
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
#define TAP_STRING_MAGIC_CONST UINT32_C(0x74735452) /* "tStR" */
#define TAP_STRING_STATIC_REFCOUNT_CONST UINT32_C(0xFFFFFFFF)

static LLVMValueRef string_constant_data(
    CodeGenContext *context, const char *text, size_t length, size_t *length_out) {
    LLVMContextRef llvm = context->context;
    LLVMTypeRef int32_type = LLVMInt32TypeInContext(llvm);
    LLVMTypeRef int64_type = LLVMInt64TypeInContext(llvm);
    LLVMTypeRef byte_type = LLVMInt8TypeInContext(llvm);
    if (length_out) *length_out = length;

    // { i32 magic, i32 refcount, i64 capacity, [length + 1 x i8] }
    LLVMTypeRef value_type = LLVMArrayType2(byte_type, (uint64_t)length + 1);
    LLVMTypeRef header_fields[4] = {int32_type, int32_type, int64_type, value_type};
    LLVMTypeRef header_type = LLVMStructTypeInContext(llvm, header_fields, 4, 0);

    // 匿名全局 + 私有链接：每个字符串常量各存一份，不参与符号解析。
    LLVMValueRef global = LLVMAddGlobal(context->module, header_type, ".str");
    LLVMValueRef initializer[4] = {
        LLVMConstInt(int32_type, TAP_STRING_MAGIC_CONST, 0),
        LLVMConstInt(int32_type, TAP_STRING_STATIC_REFCOUNT_CONST, 0),
        LLVMConstInt(int64_type, (uint64_t)length, 0),
        LLVMConstStringInContext(llvm, text, (unsigned)length, 0),
    };
    LLVMSetInitializer(global, LLVMConstStructInContext(llvm, initializer, 4, 0));
    LLVMSetGlobalConstant(global, 1);
    LLVMSetLinkage(global, LLVMPrivateLinkage);

    // 取第 3 个字段（value）的首地址，作为 String.data。
    LLVMValueRef zero = LLVMConstInt(int32_type, 0, 0);
    LLVMValueRef value_field = LLVMConstInt(int32_type, 3, 0);
    LLVMValueRef indices[3] = {zero, value_field, zero};
    return LLVMConstGEP2(header_type, global, indices, 3);
}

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

// 将顶层常量的字面量初始化表达式转换为 LLVM 常量初始值。
static LLVMValueRef constant_initializer(
    CodeGenContext *context, VarDeclNode *constant) {
    if (!constant->type || constant->type->is_array) {
        report_error((const ASTNode *)constant, "global constants must have a scalar type"); // 中文：全局常量必须是标量类型
    }
    if (!constant->expression || constant->expression->type != NODE_LITERAL) {
        report_error((const ASTNode *)constant, "global constant '%s' must be initialized with a literal",
                constant->name); // 中文：全局常量必须使用字面量初始化
    }

    LiteralNode *literal = (LiteralNode *)constant->expression;
    LLVMTypeRef target_type = get_llvm_type(context, constant->type->type);
    if (is_integer_type(constant->type->type) && is_integer_type(literal->literal_type)) {
        if (literal->integer_text) {
            return LLVMConstIntOfStringAndSize(
                target_type, literal->integer_text,
                (unsigned)strlen(literal->integer_text), 10);
        }
        return LLVMConstInt(target_type, literal_integer_value(literal), 0);
    }
    if (is_float_type(constant->type->type) && is_float_type(literal->literal_type)) {
        return LLVMConstReal(target_type, literal->value.float_value);
    }
    if (constant->type->type == LITERAL_STRING &&
        literal->literal_type == LITERAL_STRING) {
        return string_constant_initializer(
            context, literal->value.string_value, literal->string_length);
    }
    if (constant->type->type == LITERAL_C_STRING &&
        literal->literal_type == LITERAL_STRING) {
        // c_string 常量保持 C ABI，只用零结尾数组的首地址，不生成 `{data, length}`。
        return string_constant_data(
            context, literal->value.string_value, literal->string_length, NULL);
    }
    report_error((const ASTNode *)constant, "global constant '%s' initializer type mismatch",
            constant->name); // 中文：全局常量初始化类型不匹配
}

// 为所有顶层常量生成 LLVM 全局常量，并设置为内部链接。
static void generate_global_constants(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->constants; node; node = node->next) {
        VarDeclNode *constant = (VarDeclNode *)node;
        LLVMValueRef global = LLVMAddGlobal(
            context->module, get_llvm_type(context, constant->type->type),
            constant->name);
        LLVMSetInitializer(global, constant_initializer(context, constant));
        LLVMSetGlobalConstant(global, 1);
        LLVMSetLinkage(global, LLVMInternalLinkage);
    }
}

// 校验命名类型引用；解析阶段先把标识符类型暂存为 enum_name。
// 带载荷的枚举在降级后就是同名结构体，因此这里要把它改写成 struct_name。
static void validate_var_type(CodeGenContext *context, VarTypeNode *type) {
    if (!type) return;
    if (type->enum_name) {
        EnumNode *enum_node = tap_find_enum(context->program, type->enum_name);
        if (!enum_node || enum_node->has_payload) {
            StructNode *struct_node = tap_find_struct(context->program, type->enum_name);
            if (struct_node) {
                type->struct_name = type->enum_name;
                type->enum_name = NULL;
            }
        }
    }
    if (type->enum_name && !tap_find_enum(context->program, type->enum_name)) {
        // 解析期把**所有**标识符类型都暂存成 enum_name，所以走到这里说明这个名字
        // 既不是枚举也不是结构体 —— 以前统一报 "undefined enum type"，用户打错一个
        // 结构体名会被指向一个根本没写的 enum。位置来自 parse_type 的盖章。
        const char *name = type->enum_name;
        if (strcmp(name, "string") == 0) {
            codegen_error(context, (const ASTNode *)type,
                          "unknown type '%s'; the string type is spelled 'String'", // 中文：未知类型名；字符串类型写作 String
                          name);
        }
        codegen_error(context, (const ASTNode *)type, "unknown type '%s'", name); // 中文：未知类型名
    }
    if (type->struct_name && !tap_find_struct(context->program, type->struct_name)) {
        codegen_error(context, (const ASTNode *)type,
                      "unknown type '%s'", type->struct_name); // 中文：未知类型名
    }
    if (type->is_array) validate_var_type(context, type->element_type);
    if (type->is_pointer) validate_var_type(context, type->element_type);
    // 函数指针的签名里也可能出现具名类型，要递归进去校验。
    if (type->is_function_pointer) {
        for (ASTNode *parameter = type->parameter_types; parameter;
             parameter = parameter->next) {
            validate_var_type(context, (VarTypeNode *)parameter);
        }
        validate_var_type(context, type->return_type);
    }
}

// 递归校验语句中的枚举类型引用，覆盖嵌套 if/for/while 代码块。
static void validate_statement_types(CodeGenContext *context, ASTNode *statement) {
    for (; statement; statement = statement->next) {
        switch (statement->type) {
            case NODE_VAR_DECL:
                validate_var_type(context, ((VarDeclNode *)statement)->type);
                break;
            case NODE_IF_STATEMENT: {
                IfStatementNode *if_node = (IfStatementNode *)statement;
                validate_statement_types(context, if_node->consequence);
                validate_statement_types(context, if_node->alternative);
                break;
            }
            case NODE_FOR_STATEMENT: {
                ForStatementNode *for_node = (ForStatementNode *)statement;
                validate_statement_types(context, for_node->initializer);
                validate_statement_types(context, for_node->update);
                validate_statement_types(context, for_node->body);
                break;
            }
            case NODE_MATCH_STATEMENT: {
                // match 本身的校验需要局部符号表，放在生成阶段做（见 generate_match_statement）。
                MatchStatementNode *match_node = (MatchStatementNode *)statement;
                for (ASTNode *arm = match_node->arms; arm; arm = arm->next) {
                    validate_statement_types(context, ((MatchArmNode *)arm)->body);
                }
                break;
            }
            default:
                break;
        }
    }
}

// 按值递归检测：结构体的字段图里如果存在一条**全按值**的环，类型大小就依赖自身。
//
// 指针和引用会打断这条环（`struct Node { next: *Node }` 完全正常），数组不会
// （`struct S { a: [S; 2] }` 同样无限大）。以前这种声明在 declare_struct_types 里
// LLVMStructSetBody 会静默失败，产出 `%Node = type opaque`、`sizeof(Node)` 变 0，
// 只有真的写构造时才在字段类型检查里报一条误导的 "field 'next' type mismatch"。
//
// 带载荷枚举降级后就是同名结构体，所以枚举按值递归也走这条检查。
#define RECURSIVE_STRUCT_DEPTH_MAX 64

// 从 type 出发沿按值边（结构体字段、数组元素）能否回到 target。
// stack 记录当前路径上的结构体，用来避免在「与 target 无关的环」里无限递归。
static int value_path_reaches(ProgramNode *program, const VarTypeNode *type,
                              StructNode *target, StructNode *stack[],
                              unsigned depth) {
    if (!type) return 0;
    // 指针 / 引用 / 函数指针都是定长句柄，不参与按值展开。
    if (type->is_pointer || type->is_reference || type->is_function_pointer) {
        return 0;
    }
    if (type->is_array) {
        return value_path_reaches(program, type->element_type, target, stack, depth);
    }
    if (!type->struct_name) return 0;

    StructNode *next = tap_find_struct(program, type->struct_name);
    if (!next) return 0;
    if (next == target) return 1;
    if (depth >= RECURSIVE_STRUCT_DEPTH_MAX) return 0;
    for (unsigned index = 0; index < depth; index++) {
        if (stack[index] == next) return 0;
    }

    stack[depth] = next;
    for (ASTNode *field = next->fields; field; field = field->next) {
        if (value_path_reaches(program, ((StructFieldNode *)field)->field_type,
                               target, stack, depth + 1)) {
            return 1;
        }
    }
    return 0;
}

// 报告第一个让类型大小依赖自身的字段。
static void validate_struct_is_sized(
    CodeGenContext *context, ProgramNode *program, StructNode *struct_node) {
    StructNode *stack[RECURSIVE_STRUCT_DEPTH_MAX];
    for (ASTNode *field = struct_node->fields; field; field = field->next) {
        StructFieldNode *struct_field = (StructFieldNode *)field;
        if (!value_path_reaches(program, struct_field->field_type, struct_node,
                                stack, 0)) {
            continue;
        }
        // 带载荷枚举的内部字段名是载荷下标（"0"、"1"），对用户没有意义，换一种说法。
        // 位置也报在**枚举声明**上：降级出来的结构体是合成的，没有源码位置。
        if (struct_node->is_tagged_enum) {
            EnumNode *enum_node = struct_node->tagged_enum_name
                ? tap_find_enum(context->program, struct_node->tagged_enum_name)
                : NULL;
            codegen_error(context, (const ASTNode *)(enum_node
                               ? (const ASTNode *)enum_node
                               : (const ASTNode *)struct_node),
                          "recursive type '%s' has infinite size; wrap the payload in a pointer ('*%s')", // 中文：递归类型无限大，载荷要包一层指针
                          function_base_name(struct_node->name),
                          function_base_name(struct_node->name));
        } else {
            codegen_error(context, (const ASTNode *)struct_node,
                          "recursive type '%s' has infinite size; field '%s' must be a pointer ('*%s')", // 中文：递归类型无限大，字段要改成指针
                          function_base_name(struct_node->name), struct_field->name,
                          function_base_name(struct_node->name));
        }
        // 一个类型只报第一条：后面的字段是同一个根因，报多了反而淹没重点。
        return;
    }
}

// 逐个检查结构体声明、枚举声明和函数/变量中引用的命名类型。
static void validate_user_types(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->enums; node; node = node->next) {
        EnumNode *enum_node = (EnumNode *)node;
        for (ASTNode *other = node->next; other; other = other->next) {
            EnumNode *other_enum = (EnumNode *)other;
            if (strcmp(enum_node->name, other_enum->name) == 0) {
                codegen_error(context, (const ASTNode *)enum_node,
                              "duplicate enum '%s'",
                              enum_node->name); // 中文：重复的枚举声明
            }
        }
        for (ASTNode *variant = enum_node->variants; variant; variant = variant->next) {
            EnumVariantNode *variant_node = (EnumVariantNode *)variant;
            for (ASTNode *other = variant->next; other; other = other->next) {
                if (strcmp(variant_node->name, ((EnumVariantNode *)other)->name) == 0) {
                    codegen_error(context, (const ASTNode *)enum_node,
                                  "duplicate enum variant '%s.%s'",
                                  enum_node->name,
                                  variant_node->name); // 中文：重复的枚举成员
                }
            }
        }
    }

    for (ASTNode *node = program->structs; node; node = node->next) {
        StructNode *struct_node = (StructNode *)node;
        for (ASTNode *other = node->next; other; other = other->next) {
            StructNode *other_struct = (StructNode *)other;
            if (strcmp(struct_node->name, other_struct->name) == 0) {
                codegen_error(context, (const ASTNode *)struct_node,
                              "duplicate struct '%s'",
                              struct_node->name); // 中文：重复的结构体声明
            }
        }
        if (!struct_node->is_tagged_enum && tap_find_enum(context->program, struct_node->name)) {
            codegen_error(context, (const ASTNode *)struct_node,
                          "type '%s' is already declared as enum",
                          struct_node->name); // 中文：类型名已声明为枚举
        }
        for (ASTNode *field = struct_node->fields; field; field = field->next) {
            StructFieldNode *struct_field = (StructFieldNode *)field;
            validate_var_type(context, struct_field->field_type);
            for (ASTNode *other = field->next; other; other = other->next) {
                if (strcmp(struct_field->name, ((StructFieldNode *)other)->name) == 0) {
                    codegen_error(context, (const ASTNode *)struct_node,
                                  "duplicate struct field '%s.%s'",
                                  struct_node->name,
                                  struct_field->name); // 中文：重复的结构体字段
                }
            }
        }
        // 字段类型都归一化完之后再查按值递归，否则字段上还是解析期的 enum_name。
        // 这一步放到下面单独一轮做：环检测会遍历**别的**结构体，那些字段也得先归一化。
    }

    // 按值递归检测单独一轮：上面已经把所有结构体的字段类型都 validate 过，
    // 枚举名统一归一成了降级后的结构体名，遍历时不会漏掉「经由枚举载荷」的环。
    for (ASTNode *node = program->structs; node; node = node->next) {
        validate_struct_is_sized(context, program, (StructNode *)node);
    }

    for (ASTNode *constant = program->constants; constant; constant = constant->next) {
        validate_var_type(context, ((VarDeclNode *)constant)->type);
    }
    for (ASTNode *node = program->functions; node; node = node->next) {
        FunctionNode *function = (FunctionNode *)node;
        validate_var_type(context, function->return_type);
        for (ASTNode *type = function->param_types; type; type = type->next) {
            validate_var_type(context, (VarTypeNode *)type);
        }
        validate_statement_types(context, function->body);
    }
}

// 「返回值形状」的检查：有返回类型的函数必须所有路径都 return，无返回类型的函数
// 不能 `return value;`。这两条只看语句形状，不依赖类型信息，所以即使
// validate_user_types 已经报过结构性问题也照样跑 —— 它们不会让 IR 生成变得不安全。
static void validate_return_shapes(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        validate_function_returns(context, function);
        validate_implicit_return(context, function);
    }
}

// 提前声明所有 LLVM 结构体类型，再填充字段类型，支持字段引用后声明的结构体。
static void declare_struct_types(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->structs; node; node = node->next) {
        StructNode *struct_node = (StructNode *)node;
        if (!LLVMGetTypeByName2(context->context, struct_node->name)) {
            LLVMStructCreateNamed(context->context, struct_node->name);
        }
    }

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
            field_types[index] = get_llvm_var_type(
                context, ((StructFieldNode *)field)->field_type);
        }
        LLVMStructSetBody(
            get_llvm_struct_type_by_name(context, struct_node->name),
            field_types, count, 0);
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
        // 可执行产物只暴露 main；GlobalDCE 可能移除所有不可达 helper。
        if (!function->is_extern) {
            LLVMSetLinkage(llvm_function, LLVMInternalLinkage);
        }
    }

    generate_entry_point(context, user_main);

    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        // 运行时函数已有原生实现，不需要生成 LLVM 函数体；变参转发函数同理，
        // 它没有自己的 LLVM 符号，调用点已经在 generate_function_call 里改写掉了。
        if (function->is_extern) continue;
        if (find_variadic_forward(context, function->name)) continue;
        LLVMValueRef llvm_function = LLVMGetNamedFunction(
            context->module, llvm_function_name(function));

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

    // 所有函数体生成完之后再收尾：DIBuilder 要在这里把前向引用（子程序、文件表）
    // 解析成最终形态，之后的 pass 才能正确搬运调试信息。
    debug_info_finalize(context);

    char *error = NULL;
    if (LLVMVerifyModule(context->module, LLVMReturnStatusAction, &error) != 0) {
        // 走统一诊断出口：以前这里是裸 fprintf，报错不带文件/行号，格式也和别处不一致。
        // 拿不到具体节点（失败原因在 LLVM 侧），所以位置参数传 NULL。
        report_error(NULL, "LLVM IR verification failed: %s", error); // 中文：LLVM IR 验证失败
    }

    // 完整生成和校验之后再运行 DCE，确保不可达代码中的错误仍能报告。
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
    const char *target_triple_override, const char *output_kind) {
    LLVMInitializeAllTargetInfos();
    LLVMInitializeAllTargets();
    LLVMInitializeAllTargetMCs();
    LLVMInitializeAllAsmPrinters();
    LLVMInitializeAllAsmParsers();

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
        target, target_triple, "", "", LLVMCodeGenLevelDefault,
        LLVMRelocPIC, LLVMCodeModelDefault);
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

// 使用当前宿主目标输出目标文件。
int write_object_to_file(CodeGenContext *context, const char *filename) {
    return write_object_for_triple(context, filename, NULL, "object");
}

// 使用 wasm32 目标输出 WebAssembly 对象文件。
int write_wasm_to_file(CodeGenContext *context, const char *filename) {
    return write_object_for_triple(
        context, filename, "wasm32-unknown-unknown", "WebAssembly");
}
