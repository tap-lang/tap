#include "codegen_internal.h"
#include "helpers.h"
#include "string_methods.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================ 类型推导 ============================
//
// 这一层只回答两个问题，都不生成 IR：
//   1. 表达式的类型是什么 —— expression_full_type（完整类型）与 expression_type（标量种类）
//   2. 源类型能不能写进目标类型 —— expression_assignable_to / pointer_assignable
//
// 两种粒度的分工：expression_type 只给 enum LiteralType，快，用于算术/强转这类
// 只看种类的场景；expression_full_type 返回 VarTypeNode（含数组长度、结构体名、
// 指针元素类型），字段访问、下标、借用检查都要它。后者带缓存，见 type_cache_*。
//
// 依赖的类型判定原语（is_float_type / scalar_types_compatible / find_symbol 等）
// 留在 codegen.c，通过 codegen_internal.h 共享 —— 它们被 IR 生成大量使用，
// 搬过来只会把依赖方向反过来，不减少耦合。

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

// 判断调用是否返回使用 LLVM opaque pointer 的底层内存地址。
static int is_runtime_memory_pointer_result(const FunctionCallNode *call) {
    return call &&
        (strcmp(call->name, "__tap_malloc") == 0 ||
         strcmp(call->name, "__tap_realloc") == 0);
}

// 指针内建值方法（read_volatile / atomic_*）的返回类型：接收者 `*T` 的元素类型 T。
// 无返回值的内建方法（write_volatile / atomic_store）返回 NULL。
static VarTypeNode *pointer_builtin_method_result_type(
    CodeGenContext *context, const FunctionCallNode *call) {
    if (pointer_builtin_method_kind(call) != 1) return NULL;
    VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
    if (!receiver_type || !receiver_type->is_pointer ||
        !receiver_type->element_type) {
        free_ast((ASTNode *)receiver_type);
        return NULL;
    }
    VarTypeNode *result = tap_type_clone(receiver_type->element_type);
    free_ast((ASTNode *)receiver_type);
    return result;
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
        // 顶层变量（常量或可变全局）也能取地址。
        VarDeclNode *global_variable = find_global_constant(context, name);
        if (global_variable && global_variable->type) {
            return tap_type_equal(global_variable->type, pointer_type->element_type);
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

// 裸数据指针（*T）：指针算术只对它们生效，引用和函数指针不参与。
static int infer_is_raw_pointer(const VarTypeNode *type) {
    return type && type->is_pointer && !type->is_reference &&
           !type->is_function_pointer && type->element_type;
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
int expression_assignable_to(CodeGenContext *context, ASTNode *expression,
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
    // 切片目标 `&[T]` / `&mut [T]`：
    //   * 源已经是切片引用：相等，或 `&mut [T]` → `&[T]` 收窄；
    //   * 源是数组借用 `&[T; N]` / `&mut [T; N]`：元素类型一致且可变性兼容，
    //     降级成切片（长度在 codegen 里填成常量）。
    if (target_type->is_slice) {
        if (!target_type->is_reference) return 0;
        VarTypeNode *source_type = expression_full_type(context, expression);
        int result = 0;
        if (source_type) {
            if (source_type->is_slice) {
                result = tap_type_equal(source_type, target_type) ||
                         tap_reference_coerces(source_type, target_type);
            } else if (source_type->is_reference && source_type->element_type &&
                       source_type->element_type->is_array) {
                int mutable_ok = !target_type->reference_mutable ||
                                 source_type->reference_mutable;
                result = mutable_ok &&
                         tap_type_equal(source_type->element_type->element_type,
                                        target_type->element_type);
            }
        }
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
        return is_cast_target_type(cast->target_type) &&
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
            VarTypeNode *builtin_result = pointer_builtin_method_result_type(
                context, (FunctionCallNode *)expression);
            if (builtin_result) {
                int assignable = pointer_assignable(builtin_result, target_type);
                free_ast((ASTNode *)builtin_result);
                return assignable;
            }
            FunctionNode *function = resolve_call_function(
                context, (FunctionCallNode *)expression);
            const VarTypeNode *return_type = function_return_var_type(function);
            return return_type && pointer_assignable(return_type, target_type);
        }
        if (expression && expression->type == NODE_IDENTIFIER) {
            const char *name = ((IdentifierNode *)expression)->name;
            Symbol *symbol = find_symbol(context, name);
            if (symbol && symbol->declared_type) {
                return pointer_assignable(symbol->declared_type, target_type);
            }
            VarDeclNode *global_variable = find_global_constant(context, name);
            return global_variable && global_variable->type &&
                   pointer_assignable(global_variable->type, target_type);
        }
        if (expression && expression->type == NODE_INDEX_EXPRESSION) {
            const VarTypeNode *element_type =
                indexed_value_type(context, expression);
            return element_type && pointer_assignable(element_type, target_type);
        }
        if (expression && expression->type == NODE_BINARY_OP) {
            // 指针算术（`p + n`、`p - n`）的结果类型由二元表达式推断给出。
            VarTypeNode *source_type = expression_full_type(context, expression);
            int result = source_type && pointer_assignable(source_type, target_type);
            free_ast((ASTNode *)source_type);
            return result;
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
            if (symbol && symbol->declared_type && symbol->declared_type->struct_name &&
                strcmp(symbol->declared_type->struct_name,
                       target_type->struct_name) == 0) {
                return 1;
            }
            VarDeclNode *global_variable =
                symbol ? NULL : find_global_constant(context, identifier->name);
            return global_variable && global_variable->type &&
                   global_variable->type->struct_name &&
                   strcmp(global_variable->type->struct_name,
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
            VarTypeNode *builtin_result = pointer_builtin_method_result_type(
                context, (FunctionCallNode *)expression);
            if (builtin_result) {
                int assignable = builtin_result->struct_name &&
                    strcmp(builtin_result->struct_name, target_type->struct_name) == 0;
                free_ast((ASTNode *)builtin_result);
                return assignable;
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
            VarTypeNode *builtin_result = pointer_builtin_method_result_type(
                context, (FunctionCallNode *)expression);
            if (builtin_result) {
                int assignable = builtin_result->enum_name &&
                    strcmp(builtin_result->enum_name, target_type->enum_name) == 0;
                free_ast((ASTNode *)builtin_result);
                return assignable;
            }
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
TAP_NORETURN void report_string_indexing(const ASTNode *node, const char *name) {
    report_error(node,
                 "String has no `[]` indexing: use '%s.byte_at(i)' for a byte or "
                 "'%s.char_at(i)' for a character", // 中文：String 没有下标语法
                 name, name);
}

// 解析标识符或连续下标表达式最终指向的数组/指针元素类型。
const VarTypeNode *indexed_value_type(CodeGenContext *context, ASTNode *expression) {
    if (expression && expression->type == NODE_IDENTIFIER) {
        const char *name = ((IdentifierNode *)expression)->name;
        Symbol *symbol = find_symbol(context, name);
        if (!symbol) {
            VarDeclNode *global_variable = find_global_constant(context, name);
            if (global_variable && global_variable->type) {
                const VarTypeNode *type = global_variable->type;
                if (type->is_pointer) return type->element_type;
                if (!type->is_array) {
                    if (type->type == LITERAL_STRING) {
                        report_string_indexing((const ASTNode *)expression, name);
                    }
                    report_error((const ASTNode *)expression,
                                 "variable '%s' is not an array or pointer", name); // 中文：变量不是数组或指针
                }
                return type;
            }
            // `vec.data[i]` 里的 `vec.data` 是 NODE_FIELD_ACCESS，走下面的分支；
            // 走到这里说明名字根本不存在。
            report_undefined_name(context, name, expression);
        }
        if (symbol->declared_type && symbol->declared_type->is_pointer) {
            return symbol->declared_type->element_type;
        }
        // 切片是容器：返回切片类型本身，元素由 INDEX_EXPRESSION 那一层取。
        if (symbol->declared_type && symbol->declared_type->is_slice) {
            return symbol->declared_type;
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
        if (container_type->is_pointer || container_type->is_slice) {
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
        if (return_type && return_type->is_slice) {
            return return_type;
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
        if (field_type->is_pointer || field_type->is_array || field_type->is_slice) return field_type;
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
VarTypeNode *infer_reference_type(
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
            // 顶层变量（常量或可变全局）也能取地址。
            VarDeclNode *global_variable = find_global_constant(context, name);
            if (global_variable && global_variable->type) {
                target_type = global_variable->type;
            } else {
                // `&some_function`：取函数地址，类型是函数指针而不是 `*T`。
                FunctionNode *function = tap_find_function(context->program, name);
                if (function) return function_pointer_type_of(function);
            }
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
        !type->is_pointer && !type->is_array && !type->is_slice &&
        !type->is_function_pointer) {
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
            return is_cast_target_type(cast->target_type)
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
            // 切片内建方法 `s.len()`：返回 uint。
            if (call->receiver && strcmp(call->name, "len") == 0) {
                VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
                if (receiver_type && receiver_type->is_slice) {
                    free_ast((ASTNode *)receiver_type);
                    return create_var_type(LITERAL_UINT);
                }
                free_ast((ASTNode *)receiver_type);
            }
            // 字符串内建方法 `text.as_bytes()`：返回借自字符串缓冲区的 `&[u8]`。
            StringMethodKind string_method = internal_string_method(call);
            if (string_method == STRING_METHOD_NONE) {
                string_method = named_string_method(call);
            }
            if (string_method_returns_slice(string_method)) {
                return create_slice_reference_type(
                    create_var_type(LITERAL_U8), 0);
            }
            // 切片内建方法 `s.slice(start, end)`：返回与接收者同可变性的切片。
            if (call->receiver && strcmp(call->name, "slice") == 0) {
                VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
                if (receiver_type && receiver_type->is_slice) {
                    return receiver_type;
                }
                free_ast((ASTNode *)receiver_type);
            }
            // 指针内建方法（read_volatile / atomic_*）：返回元素类型。
            if (call->receiver) {
                VarTypeNode *builtin_result = pointer_builtin_method_result_type(
                    context, call);
                if (builtin_result) return builtin_result;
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
        case NODE_ALIGNOF:
        case NODE_OFFSETOF:
            return create_var_type(LITERAL_UINT);
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)expression;
            if (binary->op_type >= OP_EQUAL &&
                binary->op_type <= OP_GREATER_THAN_OR_EQUAL) {
                return create_var_type(LITERAL_BOOL);
            }
            if (binary->op_type == OP_ADD || binary->op_type == OP_SUBTRACT) {
                VarTypeNode *left = expression_full_type(context, binary->left);
                VarTypeNode *right = expression_full_type(context, binary->right);
                int left_pointer = infer_is_raw_pointer(left);
                int right_pointer = infer_is_raw_pointer(right);
                if (binary->op_type == OP_ADD) {
                    if (left_pointer && right && !right_pointer &&
                        is_integer_type(right->type)) {
                        VarTypeNode *result = tap_type_clone(left);
                        free_ast((ASTNode *)left);
                        free_ast((ASTNode *)right);
                        return result;
                    }
                    if (right_pointer && left && !left_pointer &&
                        is_integer_type(left->type)) {
                        VarTypeNode *result = tap_type_clone(right);
                        free_ast((ASTNode *)left);
                        free_ast((ASTNode *)right);
                        return result;
                    }
                } else {
                    if (left_pointer && right && !right_pointer &&
                        is_integer_type(right->type)) {
                        VarTypeNode *result = tap_type_clone(left);
                        free_ast((ASTNode *)left);
                        free_ast((ASTNode *)right);
                        return result;
                    }
                    if (left_pointer && right_pointer) {
                        free_ast((ASTNode *)left);
                        free_ast((ASTNode *)right);
                        return create_var_type(LITERAL_I64);
                    }
                }
                // 非法组合（`p + p`、`1 - p`、指针减非整数）仍按指针结果类型推断，
                // 让 codegen 的 generate_pointer_binary 给出具体诊断，而不是提前退化成
                // 一句含糊的「pointer expression type mismatch」。
                if (left_pointer || right_pointer) {
                    VarTypeNode *result = tap_type_clone(left_pointer ? left : right);
                    free_ast((ASTNode *)left);
                    free_ast((ASTNode *)right);
                    return result;
                }
                free_ast((ASTNode *)left);
                free_ast((ASTNode *)right);
            }
            return create_var_type(expression_type(context, expression));
        }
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
unsigned type_cache_hits = 0;
unsigned type_cache_misses = 0;

// 带缓存的入口：同一表达式只推断一次，结果挂在节点上。
//
// 缓存的理由有两个：expression_type / expression_assignable_to / 各生成函数会反复推断
// 同一个节点，每次都 clone 一份既慢、也容易在分支之间产生不一致；而节点在 AST 里唯一、
// 符号表位置固定，推断结果不随调用时机变化。
//
// 这也是独立 Sema 阶段的接口雏形：等 Sema 能把整个程序一次填满，这里的 compute 分支
// 就可以逐步退化成「resolved_type 必须有值」的断言。
VarTypeNode *expression_full_type(CodeGenContext *context, ASTNode *expression) {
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
void report_field_access_error(CodeGenContext *context, const ASTNode *node) {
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
                         tap_strip_module_prefix(struct_node->name),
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
VarTypeNode *infer_expression_var_type(
    CodeGenContext *context, ASTNode *expression) {
    return copy_high_level_type(expression_full_type(context, expression));
}

// `s[i]` 里 s 是 String 时提前给出带位置的诊断：这种写法没有下标语法，
// 必须在推断元素类型之前拦下来，否则报出来的是「不是数组或指针」而且拿不到位置。
void reject_string_index_target(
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
enum LiteralType expression_type(CodeGenContext *context, ASTNode *expression) {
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
        case NODE_ALIGNOF:
        case NODE_OFFSETOF:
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
            // 指针内建方法（read_volatile / atomic_*）：标量种类取元素类型。
            if (call->receiver) {
                VarTypeNode *builtin_result = pointer_builtin_method_result_type(
                    context, call);
                if (builtin_result) {
                    enum LiteralType result = builtin_result->type;
                    free_ast((ASTNode *)builtin_result);
                    return result;
                }
            }
            FunctionNode *function = resolve_call_function(context, call);
            StringMethodKind method = internal_string_method(call);
            if (method == STRING_METHOD_NONE) {
                method = named_string_method(call);
            }
            // 切片内建 `s.slice(start, end)` 不是 String 方法：标量兜底返回元素类型，
            // 免得走到下面被 `named_string_method` 误判成返回 String。
            if (call->receiver && strcmp(call->name, "slice") == 0) {
                VarTypeNode *receiver_type = expression_full_type(context, call->receiver);
                if (receiver_type && receiver_type->is_slice) {
                    enum LiteralType element = receiver_type->element_type
                        ? receiver_type->element_type->type : LITERAL_I32;
                    free_ast((ASTNode *)receiver_type);
                    return element;
                }
                free_ast((ASTNode *)receiver_type);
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
            if (binary->op_type == OP_ADD || binary->op_type == OP_SUBTRACT) {
                VarTypeNode *left_full =
                    expression_full_type(context, binary->left);
                VarTypeNode *right_full =
                    expression_full_type(context, binary->right);
                int left_pointer = infer_is_raw_pointer(left_full);
                int right_pointer = infer_is_raw_pointer(right_full);
                if (binary->op_type == OP_ADD &&
                    ((left_pointer && right_full && !right_pointer &&
                      is_integer_type(right_full->type)) ||
                     (right_pointer && left_full && !left_pointer &&
                      is_integer_type(left_full->type)))) {
                    enum LiteralType result =
                        left_pointer ? left_full->type : right_full->type;
                    free_ast((ASTNode *)left_full);
                    free_ast((ASTNode *)right_full);
                    return result;
                }
                if (binary->op_type == OP_SUBTRACT && left_pointer &&
                    right_full && !right_pointer &&
                    is_integer_type(right_full->type)) {
                    enum LiteralType result = left_full->type;
                    free_ast((ASTNode *)left_full);
                    free_ast((ASTNode *)right_full);
                    return result;
                }
                if (binary->op_type == OP_SUBTRACT && left_pointer &&
                    right_pointer) {
                    free_ast((ASTNode *)left_full);
                    free_ast((ASTNode *)right_full);
                    return LITERAL_I64;
                }
                free_ast((ASTNode *)left_full);
                free_ast((ASTNode *)right_full);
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
