#include "codegen_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

// 变参实参提升与 `print` 自动格式化：定义在文件后部，但前面的调用生成要用，
// 先在这里声明。其余函数的声明都在 codegen_internal.h，本文件不再重复。
static LLVMValueRef promote_variadic_argument(CodeGenContext *context,
                                              ASTNode *expression);
static LLVMValueRef generate_auto_format_print(CodeGenContext *context,
                                               FunctionCallNode *call);
// 指针算术 / 指针比较、结构体按字段比较：定义在 generate_expression 之后，
// 但分发入口要调用，先在这里声明。
static int is_raw_pointer_type(const VarTypeNode *type);
static LLVMValueRef generate_pointer_binary(CodeGenContext *context,
                                            BinaryOpNode *binary,
                                            const VarTypeNode *left_type,
                                            const VarTypeNode *right_type,
                                            int left_is_pointer,
                                            int right_is_pointer);
static int value_type_comparable(CodeGenContext *context,
                                 const VarTypeNode *type);
static LLVMValueRef emit_typed_equal(CodeGenContext *context,
                                     const VarTypeNode *type,
                                     LLVMValueRef left_address,
                                     LLVMValueRef right_address,
                                     int is_not_equal,
                                     int packed);
static LLVMValueRef generate_struct_equality(CodeGenContext *context,
                                             BinaryOpNode *binary,
                                             const VarTypeNode *left_type,
                                             const VarTypeNode *right_type);

// ============================ 表达式求值 ============================
//
// 本文件是表达式求值的完整实现：从分发入口 generate_expression，到各个分支
// （算术 / 逻辑 / 调用 / 下标 / 强转 / match / try / 方法…），再到它们依赖的
// 类型判定、符号表和 IR 原语。搬到这里的是一整个依赖闭包 —— 这些函数互相调用
// 成网，单独抽一个出去只会把依赖方向倒过来，不如整块放一起。
//
// generate_expression 自己只做两件事：按 AST 节点类型分派，以及拦下「这个
// 表达式在这个位置不合法」的基础检查（null 没有目标类型、数组/结构体字面量
// 当值用、无返回值函数当值用、载荷枚举构造脱离目标类型）。
//
// 这些检查放在分发层而不是各个生成函数里，是因为求值入口不止一个：
// generate_expression_for_type / generate_expression_as 也会走到同样的分支，
// 检查放在这里，所有入口自动继承，不会出现「这条路径查了、那条没查」。
//
// 表达式与语句天生互相递归（match / try 的分支里是语句，语句里又是表达式），
// 所以 codegen.c 会调这里，这里也会调 codegen.c 的运行期守卫和函数签名辅助。
// 双向可见的声明都在 codegen_internal.h，按职责分组，不按文件分组。

// ==========================================================================
// 表达式求值入口
// ==========================================================================

LLVMValueRef generate_expression(CodeGenContext *context, ASTNode *expression) {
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
                    context->builder, get_llvm_var_type(context, constant->type),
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
            LLVMValueRef value = LLVMBuildLoad2(context->builder, get_llvm_var_type(context, element_type),
                                  address, "array_element");
            if (expression_address_may_be_unaligned(
                    context, ((IndexExpressionNode *)expression)->array)) {
                LLVMSetAlignment(value, 1);
            }
            return value;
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
            if (field_access_is_packed(context, expression)) {
                LLVMSetAlignment(value, 1);
            }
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
        case NODE_ALIGNOF: {
            AlignofNode *align_expression = (AlignofNode *)expression;
            validate_var_type(context, align_expression->operand_type);
            uint64_t alignment = tap_type_alignment(
                context, align_expression->operand_type);
            return LLVMConstInt(
                LLVMInt64TypeInContext(context->context), alignment, 0);
        }
        case NODE_OFFSETOF: {
            OffsetofNode *offset_expression = (OffsetofNode *)expression;
            uint64_t offset = 0;
            tap_struct_field_offset(context, offset_expression->operand_type,
                                    offset_expression->field_name, expression,
                                    &offset);
            return LLVMConstInt(
                LLVMInt64TypeInContext(context->context), offset, 0);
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
            // 结构体：支持 == / != 的逐字段比较；其他运算仍然拒绝，避免一路走到
            // icmp/add 上以 LLVM IR 校验失败的形式漏出来。String 不是具名结构体类型
            // （LITERAL_STRING），不受这条影响，它的比较在下面单独处理。
            // 指针：支持 `p + n`、`p - n`、`p - q` 与指针比较，也在下面单独生成。
            {
                VarTypeNode *left_full =
                    expression_full_type(context, binary->left);
                VarTypeNode *right_full =
                    expression_full_type(context, binary->right);
                // `*Point` 也会把结构体名复制到指针节点上，因此必须排除指针/引用/数组，
                // 否则指针比较会被当成结构体逐字段比较。
                int left_aggregate = left_full && left_full->struct_name &&
                                     !left_full->is_pointer &&
                                     !left_full->is_reference &&
                                     !left_full->is_array &&
                                     !left_full->is_function_pointer;
                int right_aggregate = right_full && right_full->struct_name &&
                                      !right_full->is_pointer &&
                                      !right_full->is_reference &&
                                      !right_full->is_array &&
                                      !right_full->is_function_pointer;
                if (left_aggregate || right_aggregate) {
                    if ((binary->op_type == OP_EQUAL ||
                         binary->op_type == OP_NOT_EQUAL) &&
                        left_aggregate && right_aggregate) {
                        LLVMValueRef result = generate_struct_equality(
                            context, binary, left_full, right_full);
                        free_ast((ASTNode *)left_full);
                        free_ast((ASTNode *)right_full);
                        return result;
                    }
                    free_ast((ASTNode *)left_full);
                    free_ast((ASTNode *)right_full);
                    if (binary->op_type == OP_EQUAL ||
                        binary->op_type == OP_NOT_EQUAL) {
                        report_error((const ASTNode *)binary,
                            "struct values cannot be compared directly; compare their fields one by one"); // 中文：结构体不能直接比较，逐字段比较
                    }
                    report_error((const ASTNode *)binary,
                        "struct values do not support arithmetic or bitwise operators"); // 中文：结构体不支持算术/位运算
                }
                int left_pointer = is_raw_pointer_type(left_full);
                int right_pointer = is_raw_pointer_type(right_full);
                if (left_pointer || right_pointer) {
                    LLVMValueRef result = generate_pointer_binary(
                        context, binary, left_full, right_full,
                        left_pointer, right_pointer);
                    free_ast((ASTNode *)left_full);
                    free_ast((ASTNode *)right_full);
                    return result;
                }
                free_ast((ASTNode *)left_full);
                free_ast((ASTNode *)right_full);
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

// ==========================================================================
// 各分支实现
// ==========================================================================

// 返回未显式标注整数时使用的默认整数类型。
enum LiteralType default_integer_type(void) {
    return LITERAL_I32;
}
// 位置版本：调用点的位置记在 FunctionCallNode 的 filename/line/column 上，
// 不一定等于节点自身的 loc（合成的调用节点没有 loc）。
void codegen_error_at(CodeGenContext *context, const char *filename,
                             int line, int column, const char *format, ...) {
    context->poisoned = 1;
    context->errors_reported++;
    va_list arguments;
    va_start(arguments, format);
    vreport_error_at_soft(filename, line, column, format, arguments);
    va_end(arguments);
}
// 判断字面量类型是否按整数类型处理。
int is_integer_type(enum LiteralType type) {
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
int is_unsigned_type(enum LiteralType type) {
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
int is_float_type(enum LiteralType type) {
    return type == LITERAL_FLOAT || type == LITERAL_F32 || type == LITERAL_F64;
}
// 判断标量类型之间是否允许隐式转换：整数之间、浮点之间互相兼容，另外允许 int -> float。
// bool 虽然按整数处理，但不参与隐式数值转换，避免 `let f: f64 = true;` 这类写法通过。
int scalar_types_compatible(enum LiteralType target, enum LiteralType source) {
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
LLVMValueRef string_value(
    CodeGenContext *context, LLVMValueRef data, LLVMValueRef length,
    const char *name) {
    LLVMValueRef value = LLVMGetUndef(get_llvm_string_type(context));
    value = LLVMBuildInsertValue(context->builder, value, data, 0, name);
    return LLVMBuildInsertValue(context->builder, value, length, 1, name);
}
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
int is_scalar_var_type(const VarTypeNode *type) {
    return type && !type->is_array && !type->is_pointer &&
           !type->is_function_pointer &&
           !type->struct_name && !type->enum_name && !type->type_arguments;
}
// 显式 `as` 允许的目标：标量，或裸数据指针 / 函数指针（`*T`、`*fn(...)`）。
// 借用类型 `&T` 不是合法转换目标 —— 它带借用契约，不能凭空从整数或别的指针造出来。
int is_cast_target_type(const VarTypeNode *type) {
    if (!type) return 0;
    if (is_scalar_var_type(type)) return 1;
    if (type->is_reference) return 0;
    return type->is_pointer || type->is_function_pointer;
}
// 判断表达式是不是 null 字面量。
//
// null 没有自己的类型：它只能出现在能确定 *T 目标类型的位置（`let p: *T = null`、
// `p == null`、作为 *T 实参）。凡是能确定目标类型的地方都要特判它，其余位置一律
// 报错，而不是猜一个类型 —— 猜错就是静默的坏值。
int is_null_literal(ASTNode *expression) {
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
// 把类型渲染成源码里能写出来的样子，供诊断消息使用。
//
// 诊断要说「你这个值的类型是 X」，而 X 必须和用户写的一致 —— 直接打
// `literal_type_name` 会把 `*P` 说成 `int`、把 `[i32; 3]` 说成 `i32`。这里只覆盖
// 诊断里真会出现的形态，认不出的回落到 "?"：宁可少说，也不猜一个错的名字。
void describe_var_type(const VarTypeNode *type, char *buffer, size_t size) {
    if (!buffer || size == 0) return;
    if (!type) {
        snprintf(buffer, size, "?");
        return;
    }
    // 具名类型优先：泛型实参不展开（`Box<i32>` 打成 `Box`），诊断里够用。
    // 名字要剥掉模块前缀 —— 跨模块的结构体内部名是 `__tap_module_0.Circle`，
    // 直接打出来用户根本对不上自己写的 `Circle`。
    if (type->struct_name) {
        snprintf(buffer, size, "%s", tap_strip_module_prefix(type->struct_name));
        return;
    }
    if (type->enum_name) {
        snprintf(buffer, size, "%s", tap_strip_module_prefix(type->enum_name));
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
unsigned integer_type_bits(enum LiteralType type) {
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
// 将源语言标量类型降低为 LLVM 类型。
LLVMTypeRef get_llvm_type(CodeGenContext *context, enum LiteralType type) {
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
LLVMTypeRef get_llvm_var_type(CodeGenContext *context, const VarTypeNode *type) {
    // 函数指针：先拼出函数类型，再包一层指针。必须放在 is_pointer 之前 ——
    // 它不是数据指针，element_type 是空的。
    if (type->is_function_pointer) {
        return LLVMPointerType(
            llvm_function_pointer_signature(context, type), 0);
    }
    // 切片是胖指针 `{ptr, len}`，必须在 is_pointer 之前判断：`&[T]` 的
    // is_pointer 为 0，但即便将来有 `*[T]` 也不能按单指针降低。
    if (type->is_slice) {
        LLVMTypeRef fields[2] = {
            LLVMPointerType(get_llvm_var_type(context, type->element_type), 0),
            LLVMInt64TypeInContext(context->context)
        };
        return LLVMStructTypeInContext(context->context, fields, 2, 0);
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
Symbol *find_symbol(CodeGenContext *context, const char *name) {
    for (Symbol *symbol = context->symbols; symbol; symbol = symbol->next) {
        if (strcmp(symbol->name, name) == 0) return symbol;
    }
    return NULL;
}
// 插入普通标量符号到当前局部符号表。
void insert_symbol(CodeGenContext *context, const char *name, LLVMValueRef value,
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
void insert_typed_symbol(CodeGenContext *context, const char *name,
                                LLVMValueRef value, const VarTypeNode *type,
                                int is_const) {
    insert_symbol(context, name, value, type->type, is_const);
    // The declaration AST outlives Codegen, so no type copy is required here.
    context->symbols->declared_type = type;
    if (type->is_array) context->symbols->array_type = type;
}
// 进入块作用域：记下当时的符号表表头，作为内层与外层的分界。
//
// 符号表是头插链表，块内新增的符号一定排在这个分界之前，所以弹出时只要
// 从表头一个个摘到分界点就恢复了外层视图。
Symbol *symbol_scope_mark(CodeGenContext *context) {
    return context->symbols;
}
// 离开块作用域：摘掉 mark 之后插入的所有符号。
//
// 这里只影响名字可见性，不回收 LLVM 槽位 —— 槽位由 create_entry_alloca 统一
// 分配在入口块，值本身仍然有效，回收它反而会让已生成的分支引用悬空。
void pop_symbols_to(CodeGenContext *context, Symbol *mark) {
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
LLVMValueRef create_entry_alloca(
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
// 查某个函数名是不是会被编译期合并掉的变参转发函数。
VariadicForward *find_variadic_forward(CodeGenContext *context, const char *name) {
    for (VariadicForward *forward = context->variadic_forwards;
         forward; forward = forward->next) {
        if (strcmp(forward->from, name) == 0) return forward;
    }
    return NULL;
}
// 由结构体名反查它降级自哪个载荷枚举。泛型实例化后名字形如 Option$i32，靠
// tagged_enum_name 才能映射回 Option 枚举声明。普通结构体返回 NULL。
EnumNode *struct_tagged_enum(CodeGenContext *context, const char *struct_name) {
    if (!struct_name) return NULL;
    StructNode *structure = tap_find_struct(context->program, struct_name);
    if (!structure || !structure->is_tagged_enum || !structure->tagged_enum_name) {
        return NULL;
    }
    return tap_find_enum(context->program, structure->tagged_enum_name);
}
// 按字段下标取出结构体字段声明。
StructFieldNode *struct_field_at(StructNode *struct_node, unsigned index) {
    unsigned current = 0;
    for (ASTNode *field = struct_node ? struct_node->fields : NULL;
         field; field = field->next, current++) {
        if (current == index) return (StructFieldNode *)field;
    }
    return NULL;
}
// 获取结构体对应的 LLVM 具名类型。
LLVMTypeRef get_llvm_struct_type_by_name(CodeGenContext *context, const char *name) {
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
EnumNode *variant_reference(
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
unsigned variant_payload_count(const EnumVariantNode *variant) {
    unsigned count = 0;
    for (ASTNode *type = variant->payload_types; type; type = type->next) count++;
    return count;
}
// 判断标识符是否是某个载荷枚举的无载荷成员，例如 Shape.Empty。
// 这类成员不需要括号，直接写成 Enum.Member。
EnumNode *bare_variant_reference(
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
void report_undefined_name(CodeGenContext *context, const char *name,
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
// 在程序的顶层常量列表中查找已经解析出的全局常量。
VarDeclNode *find_global_constant(CodeGenContext *context, const char *name) {
    if (!context->program) return NULL;
    for (ASTNode *node = context->program->constants; node; node = node->next) {
        if (node->type == NODE_VAR_DECL) {
            VarDeclNode *constant = (VarDeclNode *)node;
            if (strcmp(constant->name, name) == 0) return constant;
        }
    }
    return NULL;
}
// 顶层变量（常量或可变全局）的 LLVM 全局地址。调用方保证没有同名局部变量遮蔽。
LLVMValueRef global_variable_address(CodeGenContext *context, const char *name) {
    VarDeclNode *variable = find_global_constant(context, name);
    if (!variable) return NULL;
    return LLVMGetNamedGlobal(context->module, variable->name);
}
// 非标识符接收者由 Parser 降低为保留的内部调用名称。
StringMethodKind internal_string_method(const FunctionCallNode *call) {
    const StringMethodSpec *spec = string_method_find_internal(call->name);
    return spec ? spec->kind : STRING_METHOD_NONE;
}
// 标识符接收者沿用限定调用表示：接收者是独立节点，`call->name` 就是方法名。
//
// 接收者本身可以带点：`conf.NAME.len()` 里 `conf.NAME` 是限定常量名，模块私有的还会
// 变成 `__tap_module_0.NAME`。方法名是 parser 单独解析出来的，不受这层影响。
StringMethodKind named_string_method(const FunctionCallNode *call) {
    if (!call->receiver) return STRING_METHOD_NONE;
    const StringMethodSpec *spec = string_method_find(call->name);
    return spec ? spec->kind : STRING_METHOD_NONE;
}
// 返回函数的完整返回类型节点，用于数组、枚举和结构体。
const VarTypeNode *function_return_var_type(FunctionNode *function) {
    return function ? function->return_type : NULL;
}
// 返回指定下标参数的标量类型，未声明时使用默认整数类型。
enum LiteralType function_param_type(FunctionNode *function, unsigned index) {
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
const VarTypeNode *function_param_var_type(FunctionNode *function, unsigned index) {
    ASTNode *type = function ? function->param_types : NULL;
    while (type && index > 0) {
        type = type->next;
        index--;
    }
    return type && type->type == NODE_VAR_TYPE ? (VarTypeNode *)type : NULL;
}
// 将源语言调用名转换为 LLVM 调用名。
static const char *llvm_call_name(const char *name) {
    return strcmp(name, "main") == 0 ? "__tap_user_main" : name;
}
// 表达式的完整类型（标量也给）；见下面的定义。
// 可寻址表达式的地址；下标生成里「字段本身就是数组/指针」那条要用。
// 完整类型的深拷贝和等价判断统一在 types.c（单态化与 codegen 共用）。
// 类型不匹配之后仍然要交出一个「合法值」，否则调用指令 / 返回指令的签名对不上，
// 模块通不过 LLVMVerifyModule。两个零值生成器定义在文件末尾。
// 字段访问失败（字段不存在 / 接收者不是结构体）的统一诊断，带源码位置。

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

// 按名字取可寻址值的地址：局部变量优先，其次是顶层变量（字段链走 expression_address）。
static LLVMValueRef named_value_address(CodeGenContext *context, const char *name) {
    Symbol *symbol = find_symbol(context, name);
    if (symbol) return symbol->value;
    return global_variable_address(context, name);
}
// 诊断优先用改名前的原名，避免把 __tap_module_N. 内部符号名泄漏给用户。
const char *function_display_name(const FunctionNode *function) {
    if (function && function->original_name) return function->original_name;
    if (function) return function->name;
    return "(unknown)";
}
// 泛型函数单态化后带有 `$...` 后缀，方法查找只比较源语言中的基础名称。
int method_name_matches(const char *function_name, const char *method_name) {
    const char *base = tap_strip_module_prefix(function_name);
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
FunctionNode *find_method_function(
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
FunctionNode *resolve_method_call(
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
// `Type.method(实参)`：关联函数调用（impl 里没有 self 的函数，如 `Response.new()`）。
//
// impl 里的函数脱糖成 `method$Type` 顶层函数，但没有接收者就没有「接收者类型」可按，
// 只能按调用名里的类型名去核对：函数名去掉模块前缀后必须是 `method$Type`（泛型实例化
// 会在后面再接 `$类型实参`），参数个数等于实参个数（不含 self），且调用点可见。
static FunctionNode *find_associated_function(CodeGenContext *context,
                                              const FunctionCallNode *call) {
    if (!call || call->receiver || !call->name) return NULL;
    const char *last_dot = strrchr(call->name, '.');
    if (!last_dot || last_dot == call->name || !last_dot[1]) return NULL;
    // 类型名允许带模块限定（`http.Response.new()`）：取最后一段和 impl 类型比。
    const char *type_begin = call->name;
    for (const char *p = call->name; p < last_dot; p++) {
        if (*p == '.') type_begin = p + 1;
    }
    size_t type_length = (size_t)(last_dot - type_begin);
    const char *method_name = last_dot + 1;
    size_t method_length = strlen(method_name);
    if (method_length == 0 || type_length == 0) return NULL;

    unsigned argument_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        argument_count++;
    }
    for (ASTNode *node = context->program ? context->program->functions : NULL;
         node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        if (function->type_params) continue;
        if (!method_visible_at(function, call)) continue;
        const char *base = tap_strip_module_prefix(function->name);
        if (strncmp(base, method_name, method_length) != 0 ||
            base[method_length] != '$') {
            continue;
        }
        const char *impl_type = base + method_length + 1;
        if (strncmp(impl_type, type_begin, type_length) != 0) continue;
        if (impl_type[type_length] != '\0' && impl_type[type_length] != '$') continue;
        unsigned parameter_count = 0;
        for (ASTNode *parameter = function->param_types; parameter;
             parameter = parameter->next) {
            parameter_count++;
        }
        if (parameter_count != argument_count) continue;
        return function;
    }
    return NULL;
}

FunctionNode *resolve_call_function(CodeGenContext *context,
                                           const FunctionCallNode *call) {
    if (!call) return NULL;
    // 有接收者就是方法调用，**绝不能**再按名字查自由函数：方法的实现本身就是同名的
    // 顶层函数（`fn shift(p: Point)`），按名字查到它会少传接收者实参 ——
    // 而接收者现在是一个独立的表达式，只有方法路径知道怎么把它接上去。
    if (!call->receiver) {
        FunctionNode *function = tap_find_function(context->program, call->name);
        if (function) return function;
        // `Type.method()`：没有接收者的关联函数。
        FunctionNode *associated = find_associated_function(context, call);
        if (associated) return associated;
    }
    return resolve_method_call(context, call, NULL);
}
// 判断底层内存 ABI 的参数是否允许接收任意元素类型的裸指针。
static int is_runtime_memory_pointer_argument(
    const FunctionCallNode *call, unsigned index) {
    if (!call || index != 0) return 0;
    return strcmp(call->name, "__tap_realloc") == 0 ||
           strcmp(call->name, "__tap_free") == 0;
}
// 在整数类型之间执行扩展、截断或转 bool。
LLVMValueRef cast_integer(CodeGenContext *context, LLVMValueRef value,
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

// 取出整数字面量的数值。bool 字面量写入的是 union 的 bool_value（4 字节），
// 直接按 int_value（8 字节）读会带进未初始化的高位字节，因此按类型选正确的成员。
uint64_t literal_integer_value(const LiteralNode *literal) {
    if (literal->literal_type == LITERAL_BOOL) {
        return literal->value.bool_value != 0 ? 1 : 0;
    }
    if (literal->literal_type == LITERAL_CHAR) {
        return literal->value.char_value;
    }
    return literal->value.int_value;
}
// 根据整数字面量原文或数值构造指定整数类型的 LLVM 常量。
LLVMValueRef integer_constant(CodeGenContext *context, LiteralNode *literal,
                                     enum LiteralType type) {
    LLVMTypeRef llvm_type = get_llvm_type(context, type);
    if (literal->integer_text) {
        return LLVMConstIntOfStringAndSize(llvm_type, literal->integer_text,
                                          (unsigned)strlen(literal->integer_text), 10);
    }
    return LLVMConstInt(llvm_type, literal_integer_value(literal), 0);
}
// 按目标标量类型生成表达式，并在必要时执行类型转换。
LLVMValueRef generate_expression_as(CodeGenContext *context, ASTNode *expression,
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
            // 指针 / 引用 / 函数指针 / 结构体 / 数组的操作数不能走整数快速路径：
            // expression_type 对指针返回的是元素类型，直接进 generate_integer_binary
            // 会把指针值当整数做 sext/zext。交给 generate_expression 的专门分支。
            VarTypeNode *left_full = expression_full_type(context, binary->left);
            VarTypeNode *right_full = expression_full_type(context, binary->right);
            int non_scalar_operand =
                (left_full && (left_full->is_pointer || left_full->is_function_pointer ||
                               left_full->is_array || left_full->is_slice ||
                               left_full->struct_name)) ||
                (right_full && (right_full->is_pointer || right_full->is_function_pointer ||
                                right_full->is_array || right_full->is_slice ||
                                right_full->struct_name));
            free_ast((ASTNode *)left_full);
            free_ast((ASTNode *)right_full);
            // Do not send string (or other non-integer) arithmetic through the integer
            // fast path. Besides producing invalid pointer arithmetic for `string + int`,
            // that path would bypass the operator-specific diagnostic in generate_expression.
            if (non_scalar_operand ||
                !is_integer_type(left_operand) || !is_integer_type(right_operand)) {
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
// 判断 match 是否为表达式形式：只要有一个分支带值就算。
int match_is_expression(MatchStatementNode *match_node) {
    // 解析期就记下了形态：全是块分支（每条都 return）的表达式 match 没有 value
    // 可作判据，只能靠这个标记。分支里有值的旧判据留着兜底。
    if (match_node->is_expression) return 1;
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        if (((MatchArmNode *)node)->value) return 1;
    }
    return 0;
}
// 切片下标 `s[i]`：从胖指针 `{ptr, len}` 取出数据地址和运行时长度，做边界检查后
// 按元素类型 GEP。和数组的区别只在长度来源（字段而不是常量），检查逻辑同一套。
static LLVMValueRef generate_slice_index_address(
    CodeGenContext *context, IndexExpressionNode *index_expression,
    const VarTypeNode *slice_type, const VarTypeNode **element_type_out) {
    LLVMValueRef slice_value =
        generate_expression(context, index_expression->array);
    LLVMValueRef data = LLVMBuildExtractValue(context->builder, slice_value, 0,
                                              "slice_data");
    LLVMValueRef length = LLVMBuildExtractValue(context->builder, slice_value, 1,
                                                "slice_length");

    enum LiteralType index_type = expression_type(context, index_expression->index);
    if (!is_integer_type(index_type) || integer_type_bits(index_type) > 64) {
        report_error((const ASTNode *)index_expression,
                     "index must be an integer of at most 64 bits"); // 中文：下标必须是最多 64 位的整数
    }
    LLVMValueRef raw_index = generate_expression(context, index_expression->index);
    enum LiteralType check_type = is_unsigned_type(index_type) ? LITERAL_U64 : LITERAL_I64;
    LLVMValueRef index = cast_integer(context, raw_index, index_type, check_type);
    LLVMTypeRef index_llvm_type = get_llvm_type(context, check_type);
    LLVMValueRef zero = LLVMConstInt(index_llvm_type, 0, 0);
    LLVMValueRef length_checked = cast_integer(context, length, LITERAL_I64, check_type);

    if (!context->no_runtime_checks) {
        LLVMValueRef lower_ok = is_unsigned_type(index_type)
            ? LLVMConstInt(LLVMInt1TypeInContext(context->context), 1, 0)
            : LLVMBuildICmp(context->builder, LLVMIntSGE, index, zero,
                            "slice_index_nonnegative");
        LLVMValueRef upper_ok = LLVMBuildICmp(
            context->builder,
            is_unsigned_type(index_type) ? LLVMIntULT : LLVMIntSLT,
            index, length_checked, "slice_index_in_range");
        LLVMValueRef in_bounds = LLVMBuildAnd(context->builder, lower_ok, upper_ok,
                                              "slice_index_valid");

        LLVMValueRef function =
            LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
        LLVMBasicBlockRef pass_block = LLVMAppendBasicBlockInContext(
            context->context, function, "slice_index_pass");
        LLVMBasicBlockRef fail_block = LLVMAppendBasicBlockInContext(
            context->context, function, "slice_index_fail");
        LLVMBuildCondBr(context->builder, in_bounds, pass_block, fail_block);

        LLVMPositionBuilderAtEnd(context->builder, fail_block);
        char bounds_message[1024];
        if (index_expression && index_expression->base.loc.file) {
            snprintf(bounds_message, sizeof(bounds_message),
                     "Slice index out of bounds: index=%%lld, length=%%llu at %s:%u:%u\n",
                     index_expression->base.loc.file,
                     (unsigned)index_expression->base.loc.line,
                     (unsigned)index_expression->base.loc.column);
        } else {
            snprintf(bounds_message, sizeof(bounds_message),
                     "Slice index out of bounds: index=%%lld, length=%%llu\n");
        }
        LLVMValueRef printf_arguments[3] = {
            LLVMBuildGlobalStringPtr(context->builder, bounds_message,
                                     "slice_bounds_format"),
            index,
            length_checked
        };
        LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                       printf_arguments, 3, "slice_bounds_printf");
        LLVMValueRef exit_argument =
            LLVMConstInt(LLVMInt32TypeInContext(context->context), 1, 0);
        LLVMBuildCall2(context->builder, context->exit_type, context->exit_func,
                       &exit_argument, 1, "");
        LLVMBuildUnreachable(context->builder);

        LLVMPositionBuilderAtEnd(context->builder, pass_block);
    }

    if (element_type_out) *element_type_out = slice_type->element_type;
    LLVMTypeRef element_llvm_type = get_llvm_var_type(context, slice_type->element_type);
    return LLVMBuildGEP2(context->builder, element_llvm_type, data, &index, 1,
                         "slice_element_ptr");
}

// 子切片 `s.slice(start, end)` 的范围参数：整数（最多 64 位），按 i64 求值。
static LLVMValueRef slice_range_argument(CodeGenContext *context,
                                         FunctionCallNode *call,
                                         ASTNode *argument, unsigned index) {
    enum LiteralType type = expression_type(context, argument);
    if (!is_integer_type(type) || integer_type_bits(type) > 64) {
        report_error_at(call->filename, call->line, call->column,
                        "method 'slice' argument %u must be an integer of at most 64 bits",
                        index); // 中文：slice 的范围参数必须是整数
    }
    return generate_expression_as(context, argument, LITERAL_I64);
}

// 子切片 `s.slice(start, end)`：返回 `&[T]` / `&mut [T]`（与接收者同可变性），
// 胖指针为 `{data + start, end - start}`。范围按 i64 检查
// `0 <= start <= end <= len`，越界打印并退出（和下标越界同一套）。
static LLVMValueRef generate_slice_subslice(CodeGenContext *context,
                                            FunctionCallNode *call,
                                            const VarTypeNode *receiver_type) {
    unsigned argument_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        argument_count++;
    }
    ASTNode *start_argument = call->arguments;
    ASTNode *end_argument = start_argument ? start_argument->next : NULL;
    if (argument_count != 2 || !start_argument || !end_argument) {
        report_error_at(call->filename, call->line, call->column,
                        "method 'slice' expects 2 arguments, but got %u",
                        argument_count); // 中文：slice 需要 2 个参数
        return LLVMConstNull(get_llvm_var_type(context, receiver_type));
    }

    LLVMValueRef slice_value = generate_expression(context, call->receiver);
    LLVMValueRef data = LLVMBuildExtractValue(context->builder, slice_value, 0,
                                              "slice_data");
    LLVMValueRef length = LLVMBuildExtractValue(context->builder, slice_value, 1,
                                                "slice_length");
    LLVMValueRef start = slice_range_argument(context, call, start_argument, 1);
    LLVMValueRef end = slice_range_argument(context, call, end_argument, 2);
    LLVMTypeRef int64_type = LLVMInt64TypeInContext(context->context);
    LLVMValueRef zero = LLVMConstInt(int64_type, 0, 0);

    if (!context->no_runtime_checks) {
        LLVMValueRef start_ok = LLVMBuildICmp(context->builder, LLVMIntSGE, start,
                                              zero, "slice_start_nonnegative");
        LLVMValueRef order_ok = LLVMBuildICmp(context->builder, LLVMIntSLE, start,
                                              end, "slice_range_ordered");
        LLVMValueRef end_ok = LLVMBuildICmp(context->builder, LLVMIntSLE, end,
                                            length, "slice_end_in_range");
        LLVMValueRef valid = LLVMBuildAnd(
            context->builder,
            LLVMBuildAnd(context->builder, start_ok, order_ok, "slice_range_ok"),
            end_ok, "slice_range_valid");

        LLVMValueRef function =
            LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
        LLVMBasicBlockRef pass_block = LLVMAppendBasicBlockInContext(
            context->context, function, "slice_range_pass");
        LLVMBasicBlockRef fail_block = LLVMAppendBasicBlockInContext(
            context->context, function, "slice_range_fail");
        LLVMBuildCondBr(context->builder, valid, pass_block, fail_block);

        LLVMPositionBuilderAtEnd(context->builder, fail_block);
        char bounds_message[1024];
        if (call->filename) {
            snprintf(bounds_message, sizeof(bounds_message),
                     "Slice range out of bounds: start=%%lld, end=%%lld, length=%%llu at %s:%u:%u\n",
                     call->filename, (unsigned)call->line, (unsigned)call->column);
        } else {
            snprintf(bounds_message, sizeof(bounds_message),
                     "Slice range out of bounds: start=%%lld, end=%%lld, length=%%llu\n");
        }
        LLVMValueRef printf_arguments[4] = {
            LLVMBuildGlobalStringPtr(context->builder, bounds_message,
                                     "slice_range_format"),
            start,
            end,
            length
        };
        LLVMBuildCall2(context->builder, context->printf_type, context->printf_func,
                       printf_arguments, 4, "slice_range_printf");
        LLVMValueRef exit_argument =
            LLVMConstInt(LLVMInt32TypeInContext(context->context), 1, 0);
        LLVMBuildCall2(context->builder, context->exit_type, context->exit_func,
                       &exit_argument, 1, "");
        LLVMBuildUnreachable(context->builder);

        LLVMPositionBuilderAtEnd(context->builder, pass_block);
    }

    LLVMTypeRef element_llvm_type =
        get_llvm_var_type(context, receiver_type->element_type);
    LLVMValueRef pointer = LLVMBuildGEP2(context->builder, element_llvm_type, data,
                                         &start, 1, "slice_sub_ptr");
    LLVMValueRef sub_length = LLVMBuildSub(context->builder, end, start,
                                           "slice_sub_len");
    LLVMValueRef result = LLVMGetUndef(get_llvm_var_type(context, receiver_type));
    result = LLVMBuildInsertValue(context->builder, result, pointer, 0,
                                  "slice_sub_data");
    return LLVMBuildInsertValue(context->builder, result, sub_length, 1,
                                "slice_sub");
}

// 生成数组元素地址，同时执行运行时越界检查。
LLVMValueRef generate_index_address(
    CodeGenContext *context, IndexExpressionNode *index_expression,
    const VarTypeNode **element_type_out) {
    // 切片下标单独走：`&[T]` / `&mut [T]` 是胖指针 `{ptr, len}`，既不是定长数组
    // （长度是常量）也不是裸指针（不做检查），长度要在运行时从结构体里读。
    if (index_expression->array) {
        // expression_full_type 会把结果顺手缓存进节点的 resolved_type，返回值是
        // 调用方拥有的克隆。这里只借缓存那份：element_type_out 借出去的是切片类型
        // 里的 element_type，如果指向刚释放的克隆，调用方随后读它就会踩到悬垂指针
        // （表现为下标结果被读成别的宽度，IR 校验报 add 两边类型不一致）。
        free_ast((ASTNode *)expression_full_type(context, index_expression->array));
        const VarTypeNode *base_type = index_expression->array->resolved_type;
        if (base_type && base_type->is_slice) {
            return generate_slice_index_address(
                context, index_expression, base_type, element_type_out);
        }
    }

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
        VarDeclNode *global_variable =
            symbol ? NULL : find_global_constant(context, name);
        if (!symbol && !global_variable) {
            // `vec.data[i]` 里的 `vec.data` 已经是 NODE_FIELD_ACCESS，走下面
            // 「基是任意表达式」的分支；走到这里说明这个符号根本不存在。
            report_undefined_name(context, name,
                                  (const ASTNode *)index_expression);
        }
        if (global_variable) {
            // 顶层变量：数组直接拿全局地址；指针先 load 出指针值再走指针下标。
            LLVMValueRef global = global_variable_address(context, name);
            if (!global) {
                report_undefined_name(context, name,
                                      (const ASTNode *)index_expression);
            }
            if (global_variable->type->is_pointer) {
                array_type = global_variable->type;
                pointer_value = LLVMBuildLoad2(
                    context->builder, get_llvm_var_type(context, array_type),
                    global, "loaded_global_pointer");
                is_pointer_index = 1;
            } else if (global_variable->type->is_array) {
                array_address = global;
                array_type = global_variable->type;
            } else {
                if (global_variable->type->type == LITERAL_STRING) {
                    report_string_indexing((const ASTNode *)index_expression, name);
                }
                report_error((const ASTNode *)index_expression,
                             "variable '%s' is not an array or pointer", name); // 中文：变量不是数组或指针
            }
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
            if (expression_address_may_be_unaligned(
                    context, index_expression->array)) {
                LLVMSetAlignment(pointer_value, 1);
            }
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
                if (field_access_is_packed(context, base)) {
                    LLVMSetAlignment(pointer_value, 1);
                }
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
    if (context->no_runtime_checks) {
        if (element_type_out) *element_type_out = array_type->element_type;
        LLVMTypeRef llvm_array_type = get_llvm_var_type(context, array_type);
        LLVMValueRef indexes[2] = {zero, index};
        return LLVMBuildGEP2(context->builder, llvm_array_type, array_address,
                             indexes, 2, "array_element_ptr");
    }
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
LLVMValueRef expression_address(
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
                                       base, field->llvm_index, "field_access_ptr");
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
// 字段访问（含嵌套链）是否位于 packed 结构体内。只要链上任意一层字段所在的结构体
// 是 `#[packed]`，该字段地址就可能不满足标量自然对齐，load/store 必须 align 1。
int field_access_is_packed(CodeGenContext *context, ASTNode *expression) {
    if (!expression || expression->type != NODE_FIELD_ACCESS) return 0;
    FieldAccessNode *access = (FieldAccessNode *)expression;
    VarTypeNode *object_type = expression_full_type(context, access->object);
    int packed = 0;
    if (object_type && object_type->struct_name) {
        StructNode *structure =
            tap_find_struct(context->program, object_type->struct_name);
        if (structure && tap_struct_is_packed(structure)) packed = 1;
    }
    free_ast((ASTNode *)object_type);
    if (packed) return 1;
    return field_access_is_packed(context, access->object);
}

int expression_address_may_be_unaligned(CodeGenContext *context,
                                        ASTNode *expression) {
    if (!expression) return 0;
    if (expression->type == NODE_FIELD_ACCESS) {
        return field_access_is_packed(context, expression);
    }
    if (expression->type == NODE_INDEX_EXPRESSION) {
        return expression_address_may_be_unaligned(
            context, ((IndexExpressionNode *)expression)->array);
    }
    return 0;
}

// 生成可寻址表达式的地址，并阻止通过引用修改常量。
LLVMValueRef generate_reference(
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
        FunctionNode *function = tap_find_function(context->program, name);
        if (function) {
            LLVMValueRef llvm_function = LLVMGetNamedFunction(
                context->module, llvm_call_name(function->name));
            if (llvm_function) return llvm_function;
        }

        // 顶层变量：全局符号本身就是存储地址。
        VarDeclNode *global_variable = find_global_constant(context, name);
        if (global_variable) {
            if (global_variable->is_const) {
                report_error((const ASTNode *)reference,
                             "cannot take mutable reference to constant '%s'",
                             name); // 中文：不能取得常量的可写引用
            }
            LLVMValueRef global = global_variable_address(context, name);
            if (global) return global;
        }
    }

    if (target && target->type == NODE_INDEX_EXPRESSION) {
        const char *base_name = index_base_name(target);
        Symbol *symbol = base_name ? find_symbol(context, base_name) : NULL;
        VarDeclNode *global_variable =
            (symbol || !base_name) ? NULL : find_global_constant(context, base_name);
        if ((symbol && symbol->is_const) ||
            (global_variable && global_variable->is_const)) {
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
            const char *root_name = ((IdentifierNode *)root)->name;
            Symbol *symbol = find_symbol(context, root_name);
            VarDeclNode *global_variable =
                symbol ? NULL : find_global_constant(context, root_name);
            if ((symbol && symbol->is_const) ||
                (global_variable && global_variable->is_const)) {
                report_error((const ASTNode *)reference,
                             "cannot take mutable reference to constant '%s'",
                             root_name); // 中文：不能取得常量字段的可写引用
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

// 生成 `*p`：先求出指针值，再按元素类型 load。
//
// 只有取值走这里；`*p = x` 在 parser 里脱糖成 `p[0] = x`，走下标赋值的路径。
LLVMValueRef generate_dereference(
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
LLVMValueRef generate_null_comparison(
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
int is_bitwise_operator(enum BinaryOpType op) {
    return op == OP_BITWISE_AND || op == OP_BITWISE_OR || op == OP_BITWISE_XOR ||
           op == OP_SHIFT_LEFT || op == OP_SHIFT_RIGHT;
}
// 生成整数二元运算或比较表达式。
LLVMValueRef generate_integer_binary(CodeGenContext *context, BinaryOpNode *binary,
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
// 裸数据指针（*T）：排除引用和函数指针，只有它们参与指针算术。
static int is_raw_pointer_type(const VarTypeNode *type) {
    return type && type->is_pointer && !type->is_reference &&
           !type->is_function_pointer && type->element_type;
}

// 生成 `p + n` / `p - n`：按元素类型缩放（和 C 的指针算术一致），GEP 完成。
static LLVMValueRef emit_pointer_offset(CodeGenContext *context,
                                        const VarTypeNode *pointer_type,
                                        LLVMValueRef pointer, ASTNode *offset_expression,
                                        int negate, const ASTNode *blame) {
    enum LiteralType offset_type = expression_type(context, offset_expression);
    if (!is_integer_type(offset_type)) {
        report_error(blame, "pointer arithmetic requires an integer offset"); // 中文：指针算术需要整数偏移
    }
    LLVMValueRef raw_offset = generate_expression(context, offset_expression);
    enum LiteralType wide_type =
        is_unsigned_type(offset_type) ? LITERAL_U64 : LITERAL_I64;
    LLVMValueRef index = cast_integer(context, raw_offset, offset_type, wide_type);
    if (negate) {
        index = LLVMBuildNeg(context->builder, index, "neg_pointer_offset");
    }
    LLVMTypeRef element_type =
        get_llvm_var_type(context, pointer_type->element_type);
    return LLVMBuildGEP2(context->builder, element_type, pointer, &index, 1,
                         negate ? "pointer_sub" : "pointer_add");
}

// 指针参与的二元运算：`p + n`、`n + p`、`p - n`、`p - q`，以及两个指针的比较。
// 指针算术按元素类型缩放（`*i32 + 1` 前进 4 字节），`p - q` 返回相差的元素个数（i64）。
static LLVMValueRef generate_pointer_binary(CodeGenContext *context,
                                            BinaryOpNode *binary,
                                            const VarTypeNode *left_type,
                                            const VarTypeNode *right_type,
                                            int left_is_pointer,
                                            int right_is_pointer) {
    enum BinaryOpType op = binary->op_type;
    if (op == OP_EQUAL || op == OP_NOT_EQUAL || op == OP_LESS_THAN ||
        op == OP_GREATER_THAN || op == OP_LESS_THAN_OR_EQUAL ||
        op == OP_GREATER_THAN_OR_EQUAL) {
        if (!left_is_pointer || !right_is_pointer) {
            report_error((const ASTNode *)binary,
                         "cannot compare a pointer with a non-pointer value"); // 中文：指针只能和指针比较
        }
        if (!tap_type_equal(left_type, right_type)) {
            report_error((const ASTNode *)binary,
                         "cannot compare pointers of different types"); // 中文：不能比较不同类型的指针
        }
        LLVMValueRef left = generate_expression(context, binary->left);
        LLVMValueRef right = generate_expression(context, binary->right);
        LLVMIntPredicate predicate;
        switch (op) {
            case OP_EQUAL: predicate = LLVMIntEQ; break;
            case OP_NOT_EQUAL: predicate = LLVMIntNE; break;
            case OP_LESS_THAN: predicate = LLVMIntULT; break;
            case OP_GREATER_THAN: predicate = LLVMIntUGT; break;
            case OP_LESS_THAN_OR_EQUAL: predicate = LLVMIntULE; break;
            default: predicate = LLVMIntUGE; break;
        }
        return LLVMBuildICmp(context->builder, predicate, left, right, "pointer_cmp");
    }
    if (op == OP_ADD) {
        if (left_is_pointer && right_is_pointer) {
            report_error((const ASTNode *)binary, "cannot add two pointers"); // 中文：不能把两个指针相加
        }
        const VarTypeNode *pointer_type = left_is_pointer ? left_type : right_type;
        ASTNode *pointer_expression = left_is_pointer ? binary->left : binary->right;
        ASTNode *offset_expression = left_is_pointer ? binary->right : binary->left;
        LLVMValueRef pointer = generate_expression(context, pointer_expression);
        return emit_pointer_offset(context, pointer_type, pointer,
                                   offset_expression, 0, (const ASTNode *)binary);
    }
    if (op == OP_SUBTRACT) {
        if (left_is_pointer && !right_is_pointer) {
            LLVMValueRef pointer = generate_expression(context, binary->left);
            return emit_pointer_offset(context, left_type, pointer,
                                       binary->right, 1, (const ASTNode *)binary);
        }
        if (left_is_pointer && right_is_pointer) {
            if (!tap_type_equal(left_type, right_type)) {
                report_error((const ASTNode *)binary,
                             "cannot subtract pointers of different types"); // 中文：不能相减不同类型的指针
            }
            LLVMValueRef left = generate_expression(context, binary->left);
            LLVMValueRef right = generate_expression(context, binary->right);
            LLVMTypeRef ptr_int_type = LLVMIntPtrTypeInContext(
                context->context, LLVMGetModuleDataLayout(context->module));
            LLVMValueRef left_int = LLVMBuildPtrToInt(context->builder, left,
                                                      ptr_int_type, "left_pointer_int");
            LLVMValueRef right_int = LLVMBuildPtrToInt(context->builder, right,
                                                       ptr_int_type, "right_pointer_int");
            LLVMValueRef byte_difference = LLVMBuildSub(
                context->builder, left_int, right_int, "pointer_byte_difference");
            LLVMTypeRef i64_type = get_llvm_type(context, LITERAL_I64);
            unsigned pointer_bits = LLVMGetIntTypeWidth(ptr_int_type);
            LLVMValueRef difference = byte_difference;
            if (pointer_bits > 64) {
                difference = LLVMBuildTrunc(context->builder, byte_difference,
                                            i64_type, "pointer_difference");
            } else if (pointer_bits < 64) {
                difference = LLVMBuildSExt(context->builder, byte_difference,
                                           i64_type, "pointer_difference");
            }
            LLVMTypeRef element_type =
                get_llvm_var_type(context, left_type->element_type);
            uint64_t element_size = LLVMStoreSizeOfType(
                LLVMGetModuleDataLayout(context->module), element_type);
            if (element_size == 0) {
                report_error((const ASTNode *)binary,
                             "cannot subtract pointers to zero-sized elements"); // 中文：不能相减零大小元素的指针
            }
            if (element_size == 1) return difference;
            LLVMValueRef divisor = LLVMConstInt(i64_type, element_size, 0);
            return LLVMBuildSDiv(context->builder, difference, divisor,
                                 "pointer_difference_elements");
        }
        report_error((const ASTNode *)binary,
                     "cannot subtract a pointer from an integer"); // 中文：不能用整数减指针
    }
    report_error((const ASTNode *)binary,
                 "pointer values only support addition/subtraction with an integer and comparisons"); // 中文：指针只支持与整数的加减和比较
}

// 值类型能否逐字段/逐元素比较：String、owned 类型和载荷枚举的未激活载荷不能按位比较。
static int value_type_comparable(CodeGenContext *context,
                                 const VarTypeNode *type) {
    if (!type) return 0;
    if (type->is_array) return value_type_comparable(context, type->element_type);
    if (type->is_pointer || type->is_function_pointer) return 1;
    if (type->struct_name) {
        StructNode *struct_node = tap_find_struct(context->program, type->struct_name);
        if (!struct_node || struct_node->is_tagged_enum || struct_node->is_owned) {
            return 0;
        }
        for (ASTNode *field = struct_node->fields; field; field = field->next) {
            if (!value_type_comparable(context,
                                       ((StructFieldNode *)field)->field_type)) {
                return 0;
            }
        }
        return 1;
    }
    if (type->enum_name) return 1;
    if (type->type == LITERAL_STRING || type->type == LITERAL_VOID ||
        type->type == LITERAL_NULL) {
        return 0;
    }
    return type->type == LITERAL_C_STRING || is_integer_type(type->type) ||
           is_float_type(type->type);
}

// 比较两个同类型值（地址形式）：逐字段、逐数组元素递归，全部相等才相等。
// `is_not_equal` 直接映射成对应字段的 != / fcmp ONE，保持与标量比较一致的 NaN 语义。
static LLVMValueRef emit_typed_equal(CodeGenContext *context,
                                     const VarTypeNode *type,
                                     LLVMValueRef left_address,
                                     LLVMValueRef right_address,
                                     int is_not_equal,
                                     int packed) {
    LLVMTypeRef bool_type = LLVMInt1TypeInContext(context->context);
    if (type->is_array) {
        LLVMTypeRef array_type = get_llvm_var_type(context, type);
        LLVMTypeRef i64_type = get_llvm_type(context, LITERAL_I64);
        LLVMValueRef accumulator =
            create_entry_alloca(context, bool_type, "compare_array_accumulator");
        LLVMBuildStore(context->builder,
                       LLVMConstInt(bool_type, 1, 0), accumulator);
        if (type->array_length == 0) {
            return LLVMBuildLoad2(context->builder, bool_type, accumulator,
                                  "compare_empty_array");
        }
        LLVMValueRef index_slot =
            create_entry_alloca(context, i64_type, "compare_array_index");
        LLVMBuildStore(context->builder, LLVMConstInt(i64_type, 0, 0), index_slot);
        LLVMValueRef function = LLVMGetBasicBlockParent(
            LLVMGetInsertBlock(context->builder));
        LLVMBasicBlockRef condition_block = LLVMAppendBasicBlockInContext(
            context->context, function, "compare_array_condition");
        LLVMBasicBlockRef body_block = LLVMAppendBasicBlockInContext(
            context->context, function, "compare_array_body");
        LLVMBasicBlockRef end_block = LLVMAppendBasicBlockInContext(
            context->context, function, "compare_array_end");
        LLVMBuildBr(context->builder, condition_block);

        LLVMPositionBuilderAtEnd(context->builder, condition_block);
        LLVMValueRef index = LLVMBuildLoad2(
            context->builder, i64_type, index_slot, "compare_index_value");
        LLVMValueRef in_range = LLVMBuildICmp(
            context->builder, LLVMIntULT, index,
            LLVMConstInt(i64_type, type->array_length, 0),
            "compare_index_in_range");
        LLVMBuildCondBr(context->builder, in_range, body_block, end_block);

        LLVMPositionBuilderAtEnd(context->builder, body_block);
        LLVMValueRef zero = LLVMConstInt(i64_type, 0, 0);
        LLVMValueRef indices[2] = {zero, index};
        LLVMValueRef left_element = LLVMBuildGEP2(
            context->builder, array_type, left_address, indices, 2,
            "compare_left_element");
        LLVMValueRef right_element = LLVMBuildGEP2(
            context->builder, array_type, right_address, indices, 2,
            "compare_right_element");
        LLVMValueRef element_equal = emit_typed_equal(
            context, type->element_type, left_element, right_element, is_not_equal,
            packed);
        LLVMValueRef accumulated = LLVMBuildLoad2(
            context->builder, bool_type, accumulator, "compare_accumulated");
        LLVMBuildStore(
            context->builder,
            LLVMBuildAnd(context->builder, accumulated, element_equal,
                         "compare_accumulated_next"),
            accumulator);
        LLVMValueRef next_index = LLVMBuildAdd(
            context->builder, index, LLVMConstInt(i64_type, 1, 0),
            "compare_index_next");
        LLVMBuildStore(context->builder, next_index, index_slot);
        LLVMBuildBr(context->builder, condition_block);

        LLVMPositionBuilderAtEnd(context->builder, end_block);
        return LLVMBuildLoad2(context->builder, bool_type, accumulator,
                              "compare_array_result");
    }
    // 指针/引用/函数指针先于 struct_name 判断：`*Point` 节点同样带 struct_name，
    // 但它要按指针比较，不能递归比较指向的结构体字段。
    if (type->is_pointer || type->is_function_pointer || type->is_reference ||
        type->type == LITERAL_C_STRING) {
        LLVMTypeRef pointer_llvm_type = get_llvm_var_type(context, type);
        LLVMValueRef left = LLVMBuildLoad2(context->builder, pointer_llvm_type,
                                           left_address, "compare_left_value");
        LLVMValueRef right = LLVMBuildLoad2(context->builder, pointer_llvm_type,
                                            right_address, "compare_right_value");
        if (packed) {
            LLVMSetAlignment(left, 1);
            LLVMSetAlignment(right, 1);
        }
        return LLVMBuildICmp(context->builder,
                             is_not_equal ? LLVMIntNE : LLVMIntEQ,
                             left, right, "compare_pointer_result");
    }
    if (type->struct_name) {
        StructNode *struct_node = tap_find_struct(context->program, type->struct_name);
        if (!struct_node) {
            report_error((const ASTNode *)NULL,
                         "undefined struct type '%s'", type->struct_name);
        }
        LLVMTypeRef struct_type =
            get_llvm_struct_type_by_name(context, struct_node->name);
        LLVMValueRef result = LLVMConstInt(bool_type, 1, 0);
        int field_packed = packed || tap_struct_is_packed(struct_node);
        for (ASTNode *field_node = struct_node->fields; field_node;
             field_node = field_node->next) {
            StructFieldNode *field = (StructFieldNode *)field_node;
            LLVMValueRef left_field = LLVMBuildStructGEP2(
                context->builder, struct_type, left_address, field->llvm_index,
                "compare_left_field");
            LLVMValueRef right_field = LLVMBuildStructGEP2(
                context->builder, struct_type, right_address, field->llvm_index,
                "compare_right_field");
            LLVMValueRef field_equal = emit_typed_equal(
                context, field->field_type, left_field, right_field, is_not_equal,
                field_packed);
            result = LLVMBuildAnd(context->builder, result, field_equal,
                                  "compare_field_result");
        }
        return result;
    }
    LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
    LLVMValueRef left = LLVMBuildLoad2(context->builder, llvm_type,
                                       left_address, "compare_left_value");
    LLVMValueRef right = LLVMBuildLoad2(context->builder, llvm_type,
                                        right_address, "compare_right_value");
    if (packed) {
        LLVMSetAlignment(left, 1);
        LLVMSetAlignment(right, 1);
    }
    if (type->type == LITERAL_C_STRING || type->is_pointer ||
        type->is_function_pointer || type->is_reference) {
        return LLVMBuildICmp(context->builder,
                             is_not_equal ? LLVMIntNE : LLVMIntEQ,
                             left, right, "compare_pointer_result");
    }
    if (is_float_type(type->type)) {
        return LLVMBuildFCmp(context->builder,
                             is_not_equal ? LLVMRealONE : LLVMRealOEQ,
                             left, right, "compare_float_result");
    }
    return LLVMBuildICmp(context->builder,
                         is_not_equal ? LLVMIntNE : LLVMIntEQ,
                         left, right, "compare_integer_result");
}

// 结构体 `==` / `!=`：两边先各自求值一次存进临时槽，再逐字段比较。
static LLVMValueRef generate_struct_equality(CodeGenContext *context,
                                             BinaryOpNode *binary,
                                             const VarTypeNode *left_type,
                                             const VarTypeNode *right_type) {
    if (!tap_type_equal(left_type, right_type)) {
        report_error((const ASTNode *)binary,
                     "cannot compare values of different struct types"); // 中文：不能比较不同类型的结构体
    }
    if (!value_type_comparable(context, left_type)) {
        report_error((const ASTNode *)binary,
                     "struct values cannot be compared directly; compare their fields one by one"); // 中文：结构体不能直接比较，逐字段比较
    }
    int is_not_equal = binary->op_type == OP_NOT_EQUAL;
    LLVMValueRef left_value =
        generate_expression_for_type(context, binary->left, left_type);
    LLVMValueRef right_value =
        generate_expression_for_type(context, binary->right, left_type);
    LLVMTypeRef llvm_type = get_llvm_var_type(context, left_type);
    LLVMValueRef left_slot =
        create_entry_alloca(context, llvm_type, "compare_left_slot");
    LLVMValueRef right_slot =
        create_entry_alloca(context, llvm_type, "compare_right_slot");
    LLVMBuildStore(context->builder, left_value, left_slot);
    LLVMBuildStore(context->builder, right_value, right_slot);
    return emit_typed_equal(context, left_type, left_slot, right_slot,
                            is_not_equal, 0);
}

// 生成浮点二元运算与比较。比较使用 ordered 谓词，NaN 参与比较时结果为 false。
LLVMValueRef generate_float_binary(CodeGenContext *context, BinaryOpNode *binary,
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
LLVMValueRef generate_logical_binary(CodeGenContext *context, BinaryOpNode *binary) {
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
    // 右侧求值期间产生、又没被接管的临时值（比如 `n != 0 && dir().len() > 0` 里
    // dir() 的 String）定义在右侧基本块；语句末的统一 flush 在汇合之后，既不被
    // 右侧支配，短路时也根本没有这个值 —— 必须在这里就地释放。
    PendingOwned *rhs_owned_mark = context->pending_owned;
    LLVMValueRef right = condition_value(context, binary->right);
    LLVMBasicBlockRef right_block = LLVMGetInsertBlock(context->builder);
    flush_owned_temporaries_since(context, rhs_owned_mark);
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
LLVMValueRef call_runtime_function(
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
// 生成显式标量转换。数值 / 指针互转用 LLVM 原生指令；String 只参与
// String↔c_string 和数值→String（经 Runtime 格式化）。文本→数值不在 `as` 里，
// 因为解析会失败，统一交给 std.parse 用 Result 返回。
LLVMValueRef generate_cast_expression(CodeGenContext *context, CastNode *cast) {
    if (!cast || !is_cast_target_type(cast->target_type)) {
        report_error_at(cast ? cast->filename : NULL,
                        cast ? cast->line : 0, cast ? cast->column : 0,
                        "cast target must be a scalar or pointer type");
    }

    enum LiteralType target = cast->target_type->type;
    VarTypeNode *source_full = expression_full_type(context, cast->expression);
    int source_is_pointer = 0;
    if (source_full) {
        if (source_full->is_pointer || source_full->is_function_pointer) {
            source_is_pointer = 1;
        } else if (!is_scalar_var_type(source_full)) {
            report_error_at(cast->filename, cast->line, cast->column,
                            "cannot cast a non-scalar value to %s",
                            literal_type_name(target));
        }
    }
    enum LiteralType source = source_full
        ? source_full->type : expression_type(context, cast->expression);
    if (source == LITERAL_C_STRING) source_is_pointer = 1;
    free_ast((ASTNode *)source_full);

    // 指针 / 整数的互转。c_string 在类型系统里是标量，但底层就是一个指针，
    // 所以 `0x3F8 as c_string` 和 `c_string as u64` 也走这一套。
    int target_is_pointer =
        (cast->target_type->is_pointer && !cast->target_type->is_reference) ||
        cast->target_type->is_function_pointer || target == LITERAL_C_STRING;
    LLVMTypeRef pointer_type = target == LITERAL_C_STRING
        ? get_llvm_type(context, LITERAL_C_STRING)
        : get_llvm_var_type(context, cast->target_type);

    // null 没有自己的类型，必须先看目标类型再决定要不要生成源表达式 —— 否则
    // NODE_LITERAL 的 null 分支会先报「null needs a target type」。
    if (is_null_literal(cast->expression)) {
        if (target_is_pointer) return LLVMConstNull(pointer_type);
        report_error_at(cast->filename, cast->line, cast->column,
                        "cannot cast null to %s", literal_type_name(target));
    }

    // 整数字面量直接转成整数/指针：字面量默认类型是 i32，先按 i32 生成再扩展
    // 会截掉高位（`0x123456789abcdef0 as u64`、`0x0000deadbeef0000 as *u64`
    // 都会只剩低 32 位并符号扩展）。这里按目标宽度从字面量原文直接构造常量。
    if (cast->expression && cast->expression->type == NODE_LITERAL) {
        LiteralNode *literal = (LiteralNode *)cast->expression;
        if (is_integer_type(literal->literal_type) &&
            (is_integer_type(target) || target_is_pointer)) {
            LLVMTypeRef integer_type = target_is_pointer
                ? LLVMIntPtrTypeInContext(context->context,
                                          LLVMGetModuleDataLayout(context->module))
                : get_llvm_type(context, target);
            LLVMValueRef integer = literal->integer_text
                ? LLVMConstIntOfStringAndSize(integer_type, literal->integer_text,
                                              (unsigned)strlen(literal->integer_text), 10)
                : LLVMConstInt(integer_type, literal_integer_value(literal), 0);
            if (target_is_pointer) {
                return LLVMConstIntToPtr(integer, pointer_type);
            }
            return integer;
        }
    }

    // 字符串字面量直接转成指针：字面量本身就在只读数据里，直接给数据首地址。
    // 之前这里落到通用路径，先生成 { data, length } 再被当成整数截断/扩展，
    // 产出非法 IR。目标为 c_string 或任意 *T 都成立。
    if (cast->expression && cast->expression->type == NODE_LITERAL) {
        LiteralNode *literal = (LiteralNode *)cast->expression;
        if (literal->literal_type == LITERAL_STRING && target_is_pointer) {
            return string_constant_data(context, literal->value.string_value,
                                        literal->string_length, NULL);
        }
    }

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

    // 文本转数值不在 `as` 里做：解析可能失败，而 `as` 没有错误通道。
    // 统一走 std.parse，把失败编码进 Result 类型签名。
    if (source == LITERAL_STRING &&
        (is_integer_type(target) || is_float_type(target))) {
        const char *parser = is_float_type(target) ? "std.parse.parse_f64"
            : target == LITERAL_BOOL ? "std.parse.parse_bool"
            : is_unsigned_type(target) ? "std.parse.parse_u64"
                                       : "std.parse.parse_i64";
        report_error_at(cast->filename, cast->line, cast->column,
                        "cannot cast String to %s (parse text with %s)",
                        literal_type_name(target), parser);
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

    // 指针 / 整数的互转（target_is_pointer / pointer_type 已在前面算好）。
    if (target_is_pointer) {
        if (source_is_pointer) {
            // LLVM 不透明指针下所有指针类型相同，指针↔指针转换是恒等。
            return value;
        }
        if (is_integer_type(source)) {
            LLVMTypeRef ptr_int_type = LLVMIntPtrTypeInContext(
                context->context, LLVMGetModuleDataLayout(context->module));
            unsigned ptr_bits = LLVMGetIntTypeWidth(ptr_int_type);
            unsigned source_bits = integer_type_bits(source);
            LLVMValueRef integer_value = value;
            if (source_bits < ptr_bits) {
                integer_value = is_unsigned_type(source)
                    ? LLVMBuildZExt(context->builder, value, ptr_int_type, "ptr_cast_zext")
                    : LLVMBuildSExt(context->builder, value, ptr_int_type, "ptr_cast_sext");
            } else if (source_bits > ptr_bits) {
                integer_value = LLVMBuildTrunc(
                    context->builder, value, ptr_int_type, "ptr_cast_trunc");
            }
            return LLVMBuildIntToPtr(context->builder, integer_value, pointer_type,
                                     "int_to_ptr");
        }
        report_error_at(cast->filename, cast->line, cast->column,
                        "cannot cast %s to %s", literal_type_name(source),
                        target == LITERAL_C_STRING ? "c_string" : "pointer");
    }
    if (source_is_pointer && is_integer_type(target)) {
        LLVMTypeRef ptr_int_type = LLVMIntPtrTypeInContext(
            context->context, LLVMGetModuleDataLayout(context->module));
        unsigned ptr_bits = LLVMGetIntTypeWidth(ptr_int_type);
        LLVMValueRef integer_value = LLVMBuildPtrToInt(
            context->builder, value, ptr_int_type, "ptr_to_int");
        LLVMTypeRef target_llvm_type = get_llvm_type(context, target);
        unsigned target_bits = integer_type_bits(target);
        if (ptr_bits > target_bits) {
            return LLVMBuildTrunc(context->builder, integer_value,
                                  target_llvm_type, "ptr_int_trunc");
        }
        if (ptr_bits < target_bits) {
            return LLVMBuildZExt(context->builder, integer_value,
                                 target_llvm_type, "ptr_int_zext");
        }
        return integer_value;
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
LLVMValueRef generate_string_comparison(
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
// 生成字符串拼接。结果由 Runtime 统一持有，和 String.slice / Bytes.to_string 一样，
// 不需要 tap 侧手动释放。
LLVMValueRef generate_string_concat(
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
// 生成内建字符串方法。
static LLVMValueRef generate_string_method(
    CodeGenContext *context, FunctionCallNode *call, StringMethodKind method) {
    unsigned expected_count = string_method_argument_count(method);
    ASTNode *arguments = NULL;
    LLVMValueRef receiver = generate_string_receiver(
        context, call, method, expected_count, &arguments);
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);

    if (method == STRING_METHOD_AS_BYTES) {
        // String 的 `{i8*, i64}` 和 `&[u8]` 的胖指针布局完全相同，直接复用值。
        // 借用检查保证切片存活期间接收者不会被搬走或释放（见 borrow.c）。
        return receiver;
    }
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

    // find_from: (String, String, i64) -> i64，从给定字节偏移开始找 needle。
    if (method == STRING_METHOD_FIND_FROM) {
        LLVMTypeRef parameter_types[3] = {string_type, string_type, index_type};
        LLVMValueRef call_arguments[3] = {
            receiver,
            generate_string_string_argument(context, call, arguments, 1),
            generate_string_integer_argument(context, call, arguments->next, 2)
        };
        return call_runtime_function(
            context, "__tap_string_find_from", index_type,
            call_arguments, parameter_types, 3);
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
LLVMValueRef generate_method_call(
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
                        tap_strip_module_prefix(function->name),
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
                        tap_strip_module_prefix(function->name)); // 中文：无法解析方法接收者
        free_ast((ASTNode *)receiver_type_owned);
        return NULL;
    }
    if (!first_param || !tap_receiver_type_matches(first_param, receiver_type)) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' receiver type mismatch",
                        tap_strip_module_prefix(function->name)); // 中文：方法接收者类型不匹配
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
                            tap_strip_module_prefix(function->name), receiver_label); // 中文：不能对常量调用可变方法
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
                            tap_strip_module_prefix(function->name), receiver_label); // 中文：不能对常量调用可变方法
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
LLVMValueRef generate_variant_value(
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
                                     field->llvm_index, "variant_payload");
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
// 通过一个已经拿到了的函数指针值调用：参数检查、空指针守卫、参数生成与调用本身都在这里。
// 函数指针变量（`fp(1, 2)`）和结构体字段里的函数指针（`handler.run(7)`）都走这一条。
//
// 这里**不做** String 的指针化 lowering：函数指针的签名是用户照 C 头文件手写的，
// 两侧都按裸 ABI 走，和 extern 声明一致。要传 String 就自己在 C 侧包一层。
static LLVMValueRef generate_indirect_call_value(
    CodeGenContext *context, FunctionCallNode *call,
    const VarTypeNode *pointer_type, LLVMValueRef callee_value) {
    LLVMTypeRef slot_type = get_llvm_var_type(context, pointer_type);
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

// 通过函数指针变量调用：`fp(1, 2)`，fp 是 `*fn(i32, i32): i32` 类型的变量。
static LLVMValueRef generate_indirect_call(
    CodeGenContext *context, FunctionCallNode *call, Symbol *callee) {
    const VarTypeNode *pointer_type = callee->declared_type;
    LLVMTypeRef slot_type = get_llvm_var_type(context, pointer_type);
    LLVMValueRef callee_value = LLVMBuildLoad2(
        context->builder, slot_type, callee->value, "callee");
    return generate_indirect_call_value(context, call, pointer_type, callee_value);
}

// 结构体字段里的函数指针直接调用：`handler.run(7)` / `route.handler(req, res)`。
//
// object 是接收者表达式（局部结构体、字段链、调用结果都行），field_name 是字段名。
// 接收者类型是结构体且确实有这个函数指针字段时，按字段访问取出指针并走间接调用，
// 返回 1；否则返回 0，交给原来的方法查找 / 报错路径。
static int try_generate_field_pointer_call(CodeGenContext *context,
                                           FunctionCallNode *call,
                                           ASTNode *object,
                                           const char *field_name,
                                           LLVMValueRef *result_out) {
    if (!object || !field_name) return 0;
    VarTypeNode *object_type = expression_full_type(context, object);
    int handled = 0;
    if (object_type && object_type->struct_name) {
        StructNode *structure =
            tap_find_struct(context->program, object_type->struct_name);
        StructFieldNode *field = structure
            ? tap_find_struct_field(structure, field_name, NULL) : NULL;
        if (field && field->field_type->is_function_pointer) {
            // 造一个临时字段访问节点复用现成的字段取值路径（接收者是右值时它会
            // 自动开临时槽）；object 是 call 的子树，不能跟着这个节点释放。
            FieldAccessNode *access = create_field_access(object, field_name);
            access->filename = call->filename ? strdup(call->filename) : NULL;
            access->line = call->line;
            access->column = call->column;
            LLVMValueRef callee_value =
                generate_expression(context, (ASTNode *)access);
            access->object = NULL;
            free_ast((ASTNode *)access);
            *result_out = generate_indirect_call_value(
                context, call, field->field_type, callee_value);
            handled = 1;
        }
    }
    free_ast((ASTNode *)object_type);
    return handled;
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
// 展开 `__tap_slice` / `__tap_slice_mut`：把 `(data, length)` 组装成切片的
// 胖指针 `{ptr, i64}`。`&[T]` 和 `&mut [T]` 的机器码表示相同，返回类型从函数
// 签名上取，所以两个内建共用这一条展开。
static LLVMValueRef generate_slice_intrinsic(CodeGenContext *context,
                                             FunctionCallNode *call,
                                             FunctionNode *function) {
    ASTNode *data_argument = call->arguments;
    ASTNode *length_argument = data_argument ? data_argument->next : NULL;
    if (!data_argument || !length_argument) {
        report_error_at(call->filename, call->line, call->column,
                        "slice intrinsic expects a data pointer and a length");
        return NULL;
    }
    LLVMValueRef data = generate_expression(context, data_argument);
    VarTypeNode *uint_type = create_var_type(LITERAL_UINT);
    LLVMValueRef length =
        generate_expression_for_type(context, length_argument, uint_type);
    free_ast((ASTNode *)uint_type);

    LLVMTypeRef int64_type = LLVMInt64TypeInContext(context->context);
    if (LLVMTypeOf(length) != int64_type) {
        length = LLVMBuildIntCast2(context->builder, length, int64_type, 0,
                                   "slice_len64");
    }
    LLVMTypeRef slice_type =
        get_llvm_var_type(context, function_return_var_type(function));
    LLVMValueRef value = LLVMGetUndef(slice_type);
    value = LLVMBuildInsertValue(context->builder, value, data, 0, "slice_ptr");
    return LLVMBuildInsertValue(context->builder, value, length, 1, "slice_len");
}
// 指针内建 volatile 访问：`p.read_volatile()` 读、`p.write_volatile(v)` 写。
// 生成的 load / store 带 LLVM volatile 标记，不会被优化器删掉或合并。
static LLVMValueRef generate_volatile_pointer_access(
    CodeGenContext *context, FunctionCallNode *call,
    const VarTypeNode *receiver_type, int is_write) {
    unsigned argument_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        argument_count++;
    }
    if (is_write) {
        if (argument_count != 1) {
            report_error_at(call->filename, call->line, call->column,
                            "method 'write_volatile' expects 1 argument, but got %u",
                            argument_count); // 中文：write_volatile 需要 1 个参数
        }
    } else if (argument_count != 0) {
        report_error_at(call->filename, call->line, call->column,
                        "method 'read_volatile' expects 0 arguments, but got %u",
                        argument_count); // 中文：read_volatile 不接受参数
    }

    LLVMValueRef pointer = generate_expression(context, call->receiver);
    LLVMTypeRef element_llvm_type =
        get_llvm_var_type(context, receiver_type->element_type);
    if (is_write) {
        ASTNode *argument = call->arguments;
        if (!expression_assignable_to(context, argument, receiver_type->element_type)) {
            report_error_at(call->filename, call->line, call->column,
                            "method 'write_volatile' argument type mismatch"); // 中文：write_volatile 参数类型不匹配
        }
        LLVMValueRef value = generate_expression_for_type(
            context, argument, receiver_type->element_type);
        LLVMValueRef store = LLVMBuildStore(context->builder, value, pointer);
        LLVMSetVolatile(store, 1);
        return store;
    }
    LLVMValueRef load = LLVMBuildLoad2(
        context->builder, element_llvm_type, pointer, "volatile_load");
    LLVMSetVolatile(load, 1);
    return load;
}

// 指针内建方法分类（read_volatile / write_volatile / atomic_*）。
// 类型推断、泛型单态化和 Codegen 都靠这一份名单保持一致。
int pointer_builtin_method_kind(const FunctionCallNode *call) {
    if (!call || !call->receiver) return 0;
    const char *name = call->name;
    if (strcmp(name, "read_volatile") == 0 ||
        strcmp(name, "atomic_load") == 0 ||
        strcmp(name, "atomic_fetch_add") == 0 ||
        strcmp(name, "atomic_fetch_sub") == 0 ||
        strcmp(name, "atomic_fetch_and") == 0 ||
        strcmp(name, "atomic_fetch_or") == 0 ||
        strcmp(name, "atomic_fetch_xor") == 0 ||
        strcmp(name, "atomic_exchange") == 0 ||
        strcmp(name, "atomic_compare_exchange") == 0) {
        return 1;
    }
    if (strcmp(name, "write_volatile") == 0 ||
        strcmp(name, "atomic_store") == 0) {
        return 2;
    }
    return 0;
}
static int is_atomic_pointer_method(const char *name) {
    return strcmp(name, "atomic_load") == 0 ||
           strcmp(name, "atomic_store") == 0 ||
           strcmp(name, "atomic_fetch_add") == 0 ||
           strcmp(name, "atomic_fetch_sub") == 0 ||
           strcmp(name, "atomic_fetch_and") == 0 ||
           strcmp(name, "atomic_fetch_or") == 0 ||
           strcmp(name, "atomic_fetch_xor") == 0 ||
           strcmp(name, "atomic_exchange") == 0 ||
           strcmp(name, "atomic_compare_exchange") == 0;
}
static unsigned call_argument_count(const FunctionCallNode *call) {
    unsigned count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        count++;
    }
    return count;
}
// 解析内存序字符串字面量。LLVM 的原子内存序是编译期属性，所以这里要求字面量。
static int atomic_ordering_from_text(const char *text, LLVMAtomicOrdering *out) {
    if (!text) return 0;
    if (strcmp(text, "relaxed") == 0 || strcmp(text, "monotonic") == 0) {
        *out = LLVMAtomicOrderingMonotonic;
    } else if (strcmp(text, "acquire") == 0) {
        *out = LLVMAtomicOrderingAcquire;
    } else if (strcmp(text, "release") == 0) {
        *out = LLVMAtomicOrderingRelease;
    } else if (strcmp(text, "acq_rel") == 0 || strcmp(text, "acqrel") == 0) {
        *out = LLVMAtomicOrderingAcquireRelease;
    } else if (strcmp(text, "seq_cst") == 0 || strcmp(text, "seqcst") == 0) {
        *out = LLVMAtomicOrderingSequentiallyConsistent;
    } else {
        return 0;
    }
    return 1;
}
static LLVMAtomicOrdering atomic_order_argument(
    const FunctionCallNode *call, ASTNode *argument,
    const char *method, const char *role) {
    if (!argument || argument->type != NODE_LITERAL ||
        ((LiteralNode *)argument)->literal_type != LITERAL_STRING) {
        report_error_at(call->filename, call->line, call->column,
                        "'%s' %s must be a string literal", method, role);
    }
    const char *text = ((LiteralNode *)argument)->value.string_value;
    LLVMAtomicOrdering ordering = LLVMAtomicOrderingMonotonic;
    if (!atomic_ordering_from_text(text, &ordering)) {
        report_error_at(call->filename, call->line, call->column,
                        "unknown atomic ordering '%s' (use relaxed, acquire, release, acq_rel or seq_cst)",
                        text ? text : "");
    }
    return ordering;
}
static LLVMValueRef atomic_value_argument(
    CodeGenContext *context, const FunctionCallNode *call, ASTNode *argument,
    const VarTypeNode *element_type, const char *method) {
    if (!argument || !expression_assignable_to(context, argument, element_type)) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' argument type mismatch", method);
    }
    return generate_expression_for_type(context, argument, element_type);
}
// 指针内建原子操作：p.atomic_load / atomic_store / atomic_fetch_* / atomic_exchange /
// atomic_compare_exchange。元素类型限定为 8/16/32/64 位整数，内存序用字符串字面量给出。
static LLVMValueRef generate_atomic_pointer_access(
    CodeGenContext *context, FunctionCallNode *call,
    const VarTypeNode *receiver_type) {
    const char *method = call->name;
    const VarTypeNode *element_type = receiver_type->element_type;
    if (!element_type || !is_integer_type(element_type->type) ||
        element_type->type == LITERAL_BOOL) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' requires a pointer to an 8/16/32/64-bit integer",
                        method);
    }
    unsigned bits = integer_type_bits(element_type->type);
    if (bits != 8 && bits != 16 && bits != 32 && bits != 64) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' requires a pointer to an 8/16/32/64-bit integer",
                        method);
    }
    LLVMTypeRef element_llvm_type = get_llvm_var_type(context, element_type);

    int is_load = strcmp(method, "atomic_load") == 0;
    int is_store = strcmp(method, "atomic_store") == 0;
    int is_cmpxchg = strcmp(method, "atomic_compare_exchange") == 0;
    int is_exchange = strcmp(method, "atomic_exchange") == 0;
    LLVMAtomicRMWBinOp rmw_op = LLVMAtomicRMWBinOpAdd;
    int is_rmw = 0;
    if (strcmp(method, "atomic_fetch_add") == 0) {
        rmw_op = LLVMAtomicRMWBinOpAdd;
        is_rmw = 1;
    } else if (strcmp(method, "atomic_fetch_sub") == 0) {
        rmw_op = LLVMAtomicRMWBinOpSub;
        is_rmw = 1;
    } else if (strcmp(method, "atomic_fetch_and") == 0) {
        rmw_op = LLVMAtomicRMWBinOpAnd;
        is_rmw = 1;
    } else if (strcmp(method, "atomic_fetch_or") == 0) {
        rmw_op = LLVMAtomicRMWBinOpOr;
        is_rmw = 1;
    } else if (strcmp(method, "atomic_fetch_xor") == 0) {
        rmw_op = LLVMAtomicRMWBinOpXor;
        is_rmw = 1;
    }

    unsigned expected_count = is_cmpxchg ? 4 : (is_load ? 1 : 2);
    unsigned argument_count = call_argument_count(call);
    if (argument_count != expected_count) {
        report_error_at(call->filename, call->line, call->column,
                        "method '%s' expects %u arguments, but got %u",
                        method, expected_count, argument_count);
    }

    LLVMValueRef pointer = generate_expression(context, call->receiver);
    if (is_load) {
        LLVMAtomicOrdering ordering =
            atomic_order_argument(call, call->arguments, method, "ordering");
        if (ordering != LLVMAtomicOrderingMonotonic &&
            ordering != LLVMAtomicOrderingAcquire &&
            ordering != LLVMAtomicOrderingSequentiallyConsistent) {
            report_error_at(call->filename, call->line, call->column,
                            "atomic_load ordering must be relaxed, acquire or seq_cst");
        }
        LLVMValueRef load = LLVMBuildLoad2(
            context->builder, element_llvm_type, pointer, "atomic_load");
        LLVMSetOrdering(load, ordering);
        return load;
    }
    if (is_store) {
        ASTNode *value_argument = call->arguments;
        LLVMAtomicOrdering ordering = atomic_order_argument(
            call, value_argument->next, method, "ordering");
        if (ordering != LLVMAtomicOrderingMonotonic &&
            ordering != LLVMAtomicOrderingRelease &&
            ordering != LLVMAtomicOrderingSequentiallyConsistent) {
            report_error_at(call->filename, call->line, call->column,
                            "atomic_store ordering must be relaxed, release or seq_cst");
        }
        LLVMValueRef value = atomic_value_argument(
            context, call, value_argument, element_type, method);
        LLVMValueRef store = LLVMBuildStore(context->builder, value, pointer);
        LLVMSetOrdering(store, ordering);
        return store;
    }
    if (is_cmpxchg) {
        ASTNode *expected_argument = call->arguments;
        ASTNode *desired_argument = expected_argument->next;
        ASTNode *success_argument = desired_argument->next;
        ASTNode *failure_argument = success_argument->next;
        LLVMAtomicOrdering success_order = atomic_order_argument(
            call, success_argument, method, "success ordering");
        LLVMAtomicOrdering failure_order = atomic_order_argument(
            call, failure_argument, method, "failure ordering");
        if (failure_order != LLVMAtomicOrderingMonotonic &&
            failure_order != LLVMAtomicOrderingAcquire &&
            failure_order != LLVMAtomicOrderingSequentiallyConsistent) {
            report_error_at(call->filename, call->line, call->column,
                            "atomic_compare_exchange failure ordering must be relaxed, acquire or seq_cst");
        }
        int failure_allowed = failure_order == LLVMAtomicOrderingMonotonic;
        if (failure_order == LLVMAtomicOrderingAcquire) {
            failure_allowed = success_order == LLVMAtomicOrderingAcquire ||
                              success_order == LLVMAtomicOrderingAcquireRelease ||
                              success_order == LLVMAtomicOrderingSequentiallyConsistent;
        } else if (failure_order == LLVMAtomicOrderingSequentiallyConsistent) {
            failure_allowed =
                success_order == LLVMAtomicOrderingSequentiallyConsistent;
        }
        if (!failure_allowed) {
            report_error_at(call->filename, call->line, call->column,
                            "atomic_compare_exchange failure ordering cannot be stronger than success ordering");
        }
        LLVMValueRef expected = atomic_value_argument(
            context, call, expected_argument, element_type, method);
        LLVMValueRef desired = atomic_value_argument(
            context, call, desired_argument, element_type, method);
        LLVMValueRef cas = LLVMBuildAtomicCmpXchg(
            context->builder, pointer, expected, desired,
            success_order, failure_order, 0);
        // 返回操作前内存里的旧值；调用方拿它和 expected 比较就知道是否成功。
        return LLVMBuildExtractValue(context->builder, cas, 0, "atomic_cas_old");
    }
    // fetch_* / exchange：返回修改前的旧值。
    ASTNode *value_argument = call->arguments;
    LLVMAtomicOrdering ordering = atomic_order_argument(
        call, value_argument->next, method, "ordering");
    LLVMValueRef value = atomic_value_argument(
        context, call, value_argument, element_type, method);
    LLVMAtomicRMWBinOp op = is_exchange ? LLVMAtomicRMWBinOpXchg : rmw_op;
    (void)is_rmw;
    return LLVMBuildAtomicRMW(
        context->builder, op, pointer, value, ordering, 0);
}
// 内存屏障：`atomic_fence("seq_cst")` 等，自由函数形式，无返回值。
static LLVMValueRef generate_atomic_fence(
    CodeGenContext *context, FunctionCallNode *call) {
    unsigned argument_count = call_argument_count(call);
    if (argument_count != 1) {
        report_error_at(call->filename, call->line, call->column,
                        "atomic_fence expects 1 argument, but got %u",
                        argument_count);
    }
    LLVMAtomicOrdering ordering =
        atomic_order_argument(call, call->arguments, "atomic_fence", "ordering");
    if (ordering == LLVMAtomicOrderingMonotonic) {
        report_error_at(call->filename, call->line, call->column,
                        "atomic_fence ordering must be acquire, release, acq_rel or seq_cst");
    }
    return LLVMBuildFence(context->builder, ordering, 0, "");
}

// Prelude 里的 Result 判态函数（`is_ok` / `is_err`，含泛型单态化后的
// `is_err$i32$String`）。
//
// 它们的签名按值收 `Result<T, E>`，但对带 Drop 载荷的 Result 来说按值传参就是搬走，
// 调用方判完态之后原来的值就不能再 match 了。判态只看判别标签，根本不需要消费载荷，
// 所以在调用点按内建展开：不标记实参搬走，被调函数也不生成/不调用，直接读第 0 个
// 字段的标签。用文件名的 `prelude.tp` 后缀区分 Prelude 自带的定义和用户自己的同名函数。
static int function_is_result_check(const FunctionNode *function) {
    if (!function || !function->filename) return 0;
    const char *suffix = "prelude.tp";
    size_t length = strlen(function->filename);
    size_t suffix_length = strlen(suffix);
    if (length < suffix_length ||
        strcmp(function->filename + length - suffix_length, suffix) != 0) {
        return 0;
    }
    return method_name_matches(function->name, "is_ok") ||
           method_name_matches(function->name, "is_err");
}

static LLVMValueRef generate_result_check(CodeGenContext *context,
                                          FunctionCallNode *call,
                                          FunctionNode *function,
                                          ASTNode *value_expression) {
    int check_err = method_name_matches(function->name, "is_err");
    const VarTypeNode *param_type = function_param_var_type(function, 0);
    EnumNode *enum_node = param_type && param_type->struct_name
        ? struct_tagged_enum(context, param_type->struct_name) : NULL;
    EnumVariantNode *wanted = enum_node
        ? find_enum_variant(enum_node, check_err ? "Err" : "Ok") : NULL;
    if (!wanted) {
        report_error_at(call->filename, call->line, call->column,
                        "is_ok / is_err expect a Result value"); // 中文：is_ok / is_err 需要 Result 值
    }
    LLVMValueRef value =
        generate_expression_for_type(context, value_expression, param_type);
    // Result 的判别标签是结构体第 0 个字段（与 generate_match_statement 一致）。
    LLVMValueRef tag = LLVMBuildExtractValue(context->builder, value, 0, "result_tag");
    LLVMTypeRef int32_type = LLVMInt32TypeInContext(context->context);
    return LLVMBuildICmp(context->builder, LLVMIntEQ, tag,
                         LLVMConstInt(int32_type, wanted->tag, 0),
                         check_err ? "is_err_result" : "is_ok_result");
}

LLVMValueRef generate_function_call(CodeGenContext *context, FunctionCallNode *call) {
    // 切片内建方法 `s.len()`：直接读胖指针的第 1 个字段，O(1)。
    // 切片没有 impl（tap 没有固有 impl），和 String 的 len 一样按接收者类型内建识别。
    if (call->receiver && strcmp(call->name, "len") == 0) {
        VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
        if (receiver_type && receiver_type->is_slice) {
            LLVMValueRef value = generate_expression(context, call->receiver);
            LLVMValueRef length =
                LLVMBuildExtractValue(context->builder, value, 1, "slice_length");
            free_ast((ASTNode *)receiver_type);
            return length;
        }
        free_ast((ASTNode *)receiver_type);
    }
    // 切片内建方法 `s.slice(start, end)`：返回子切片，带运行时范围检查。
    if (call->receiver && strcmp(call->name, "slice") == 0) {
        VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
        if (receiver_type && receiver_type->is_slice) {
            LLVMValueRef result =
                generate_slice_subslice(context, call, receiver_type);
            free_ast((ASTNode *)receiver_type);
            return result;
        }
        free_ast((ASTNode *)receiver_type);
    }
    // 内存屏障是自由函数内建：`atomic_fence("seq_cst");`。
    if (!call->receiver && strcmp(call->name, "atomic_fence") == 0) {
        return generate_atomic_fence(context, call);
    }
    // 指针内建原子操作优先于普通方法查找。
    if (call->receiver && is_atomic_pointer_method(call->name)) {
        VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
        if (receiver_type && receiver_type->is_pointer && receiver_type->element_type) {
            LLVMValueRef result = generate_atomic_pointer_access(
                context, call, receiver_type);
            free_ast((ASTNode *)receiver_type);
            return result;
        }
        free_ast((ASTNode *)receiver_type);
    }
    // 指针内建 volatile 访问优先于普通方法查找：`p.read_volatile()` / `p.write_volatile(v)`。
    if (call->receiver &&
        (strcmp(call->name, "read_volatile") == 0 ||
         strcmp(call->name, "write_volatile") == 0)) {
        VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
        if (receiver_type && receiver_type->is_pointer && receiver_type->element_type) {
            LLVMValueRef result = generate_volatile_pointer_access(
                context, call, receiver_type,
                strcmp(call->name, "write_volatile") == 0);
            free_ast((ASTNode *)receiver_type);
            return result;
        }
        free_ast((ASTNode *)receiver_type);
    }

    // 函数指针调用要先判：`fp(1, 2)` 里的 fp 是局部变量，不是顶层函数。
    // 放在最前面，免得它被当成字符串内建 / 方法调用 / 未定义函数。
    Symbol *callee_symbol = find_symbol(context, call->name);
    if (callee_symbol && callee_symbol->declared_type &&
        callee_symbol->declared_type->is_function_pointer) {
        return generate_indirect_call(context, call, callee_symbol);
    }

    // 结构体字段里的函数指针直接调用：`route.handler(request, response)`。
    // names.c 已经把 `对象.字段(实参)` 拆成 receiver + 字段名，这里按接收者类型查
    // 同名函数指针字段 —— 命中就按间接调用生成，不再落入方法查找报「没有该方法」。
    if (call->receiver) {
        LLVMValueRef indirect_result = NULL;
        if (try_generate_field_pointer_call(context, call, call->receiver,
                                            call->name, &indirect_result)) {
            return indirect_result;
        }
    }

    StringMethodKind string_method = internal_string_method(call);
    if (string_method == STRING_METHOD_NONE) {
        string_method = named_string_method(call);
    }
    // 有接收者的调用走方法路径（见 resolve_call_function 的说明）；没有接收者时
    // 还要认 `Type.method()` 这种关联函数调用。
    FunctionNode *function = call->receiver ? NULL : resolve_call_function(context, call);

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
            // `r.is_err()`：和自由函数 `is_err(r)` 一样只读标签、不消费接收者。
            if (call->receiver && function_is_result_check(method) &&
                !call->arguments) {
                return generate_result_check(context, call, method, call->receiver);
            }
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
                                type_name ? tap_strip_module_prefix(type_name) : "?");
            }
            report_error_at(call->filename, call->line, call->column,
                            "type '%s' has no method '%s'",
                            type_name ? tap_strip_module_prefix(type_name) : "?",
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
    // 切片内建：`__tap_slice` / `__tap_slice_mut` 在调用点直接拼胖指针。
    if (slice_intrinsic_kind(function)) {
        return generate_slice_intrinsic(context, call, function);
    }
    // Result 判态：只看标签，不按值传参（否则带 Drop 载荷的 Result 会被搬走）。
    if (!call->receiver && function_is_result_check(function) &&
        call->arguments && !call->arguments->next) {
        return generate_result_check(context, call, function, call->arguments);
    }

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
int call_returns_no_value(CodeGenContext *context, FunctionCallNode *call) {
    if (call && !call->receiver && strcmp(call->name, "atomic_fence") == 0) {
        return 1;
    }
    if (call && call->receiver &&
        (strcmp(call->name, "write_volatile") == 0 ||
         strcmp(call->name, "atomic_store") == 0)) {
        VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
        int is_pointer = receiver_type && receiver_type->is_pointer &&
                         receiver_type->element_type;
        free_ast((ASTNode *)receiver_type);
        if (is_pointer) return 1;
    }
    FunctionNode *function = resolve_call_function(context, call);
    if (function) return function->return_type == NULL;

    Symbol *callee = find_symbol(context, call->name);
    if (callee && callee->declared_type && callee->declared_type->is_function_pointer) {
        return callee->declared_type->return_type == NULL;
    }
    return 0;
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
                            tap_strip_module_prefix(type_name));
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
// 判断数组元素的标量类型是否允许写入目标元素类型。
int array_element_type_compatible(
    enum LiteralType expected, enum LiteralType actual) {
    return scalar_types_compatible(expected, actual);
}
// 递归校验嵌套数组字面量，并把每个标量叶子写入数组存储。
void generate_array_initializer(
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
LLVMValueRef generate_array_value(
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
const char *index_base_name(ASTNode *expression) {
    if (!expression) return NULL;
    if (expression->type == NODE_IDENTIFIER) {
        return ((IdentifierNode *)expression)->name;
    }
    if (expression->type == NODE_INDEX_EXPRESSION) {
        return index_base_name(((IndexExpressionNode *)expression)->array);
    }
    return NULL;
}
// 将 if/for 条件表达式规范化为 LLVM i1 值。
LLVMValueRef condition_value(CodeGenContext *context, ASTNode *condition) {
    LLVMValueRef value = generate_expression(context, condition);
    enum LiteralType type = expression_type(context, condition);
    if (type == LITERAL_BOOL) return value;
    if (is_integer_type(type)) {
        LLVMValueRef zero = LLVMConstInt(get_llvm_type(context, type), 0, 0);
        return LLVMBuildICmp(context->builder, LLVMIntNE, value, zero, "if_condition");
    }
    report_error((const ASTNode *)condition, "if condition must be an integer or boolean expression"); // 中文：if 条件必须是整数或布尔表达式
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
EnumVariantNode *find_enum_variant(EnumNode *enum_node, const char *name) {
    for (ASTNode *node = enum_node->variants; node; node = node->next) {
        EnumVariantNode *variant = (EnumVariantNode *)node;
        if (strcmp(variant->name, name) == 0) return variant;
    }
    return NULL;
}
// 取出 match 被匹配值所属的载荷枚举；不满足条件时给出诊断并退出。
EnumNode *matched_payload_enum(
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
void validate_match_statement(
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
                            tap_strip_module_prefix(enum_node->name),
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
// match 的表达式形式：每个分支产出一个值，全部写进同一个结果槽，末尾统一读出来。
// 结果类型由调用处提供（和结构体字面量一样需要目标类型），所以不需要推导分支类型。
LLVMValueRef generate_match_expression(
    CodeGenContext *context, MatchStatementNode *match_node,
    const VarTypeNode *target_type) {
    validate_match_statement(context, match_node);

    // 每个分支要么产出值，要么是提前离开函数的块（块分支没有分支值）。
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        MatchArmNode *arm = (MatchArmNode *)node;
        if (!arm->value && !arm->body) {
            report_error_at(arm->filename, arm->line, arm->column,
                            "every arm of a match expression must produce a value"); // 中文：match 表达式的每个分支都必须有值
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
                    struct_type, storage, field->llvm_index, "payload_pointer");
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

        if (arm->body) {
            // 块分支的语句先执行；块末尾有表达式（arm->value）时它接着产出分支值。
            generate_statement_list(context, arm->body);
        }
        if (arm->value) {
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
        } else {
            // 没有分支值的块分支：必须在块内以 return / break / continue 交出去
            // （不能落到汇合块，否则结果槽里没有这个分支的值）。
            pop_symbols_to(context, arm_mark);
            if (!current_block_terminated(context)) {
                report_error_at(arm->filename, arm->line, arm->column,
                                "match arm block must produce a value or end with return, break or continue"); // 中文：match 块分支必须产出值或以 return / break / continue 结束
            }
        }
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
LLVMValueRef generate_try_expression(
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
                source_field->llvm_index, "try_err_ptr"),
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
            target_field->llvm_index, "try_return");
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
            ok_field->llvm_index, "try_ok_ptr"),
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
// 统计函数参数数量。
unsigned function_param_count(FunctionNode *function) {
    unsigned count = 0;
    for (ASTNode *param = function->params; param; param = param->next) count++;
    return count;
}
// 参数在 tap 语言层面的类型（未做 extern 指针化 lowering）。
LLVMTypeRef function_tap_param_type(
    CodeGenContext *context, FunctionNode *function, unsigned index) {
    const VarTypeNode *param_type = function_param_var_type(function, index);
    return param_type
        ? get_llvm_var_type(context, param_type)
        : get_llvm_type(context, function_param_type(function, index));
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
LLVMValueRef zero_var_value(
    CodeGenContext *context, const VarTypeNode *type, enum LiteralType scalar_type) {
    if (type && (type->is_array || type->is_slice || type->struct_name)) {
        return LLVMConstNull(get_llvm_var_type(context, type));
    }
    return zero_value(context, type ? type->type : scalar_type);
}
LLVMValueRef string_constant_data(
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
