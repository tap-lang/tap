#include "generics.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "helpers.h"
#include "format.h"
#include "string_methods.h"
#include "types.h"

// 定义在 codegen_expr.c；单态化阶段判断指针算术的操作数是否为整数。
int is_integer_type(enum LiteralType type);

typedef struct TypeBinding {
    char *name;
    VarTypeNode *type;
    struct TypeBinding *next;
} TypeBinding;

typedef struct TypeSymbol {
    char *name;
    VarTypeNode *type;
    struct TypeSymbol *next;
} TypeSymbol;

// 程序里出现过的 owned 结构体实例（`Vec$i32` 这种）。
//
// 泛型实例的析构函数（`free$i32`）平时只由源码里的 `vec.free(v)` 这类调用点触发单态化。
// 自动析构是 Codegen 在作用域退出点插入的调用，**没有源码调用点** —— 不在这里单独登记，
// Codegen 就会遇到「Vec<i32> 需要析构、但 free$i32 不存在」，只能静默跳过（泄漏）。
typedef struct OwnedInstance {
    StructNode *template;       // 模板声明（`Vec<T>`）
    ASTNode *type_arguments;    // 深拷贝的实参链表，用来重建 T 的绑定
    struct OwnedInstance *next;
} OwnedInstance;

typedef struct {
    ProgramNode *program;
    TypeSymbol *symbols;
    OwnedInstance *owned_instances;
} GenericContext;

static char *type_key(const VarTypeNode *type);
// 诊断里的类型写法（`Vec<i32>`、`*i8`、`[i32; 4]`）。
static char *describe_type(const VarTypeNode *type);
// 完整类型的深拷贝和等价判断统一在 types.c：单态化和 codegen 必须共用同一份，
// 否则两边对「同一类型」可能给出不同答案。

// 返回链表中的节点数量。
static unsigned node_count(ASTNode *node) {
    unsigned count = 0;
    for (; node; node = node->next) count++;
    return count;
}

// 结构体 / 枚举 / 字段 / 函数的查找统一在 types.c（Codegen 也用同一份）。
// 判断名称是否在给定的类型参数列表里。
static int has_type_parameter(ASTNode *type_params, const char *name) {
    for (ASTNode *node = type_params; node; node = node->next) {
        if (strcmp(((IdentifierNode *)node)->name, name) == 0) return 1;
    }
    return 0;
}

// 判断类型节点是否直接表示类型参数（按给定的类型参数列表判断）。
//
// 泛型函数和泛型结构体用的是同一套类型参数机制，所以这一层收在「类型参数列表」上，
// 两边共用 —— 泛型结构体字面量的类型实参推断就是靠它复用 unify_type 的。
static const char *type_parameter_name_in(
    ASTNode *type_params, const VarTypeNode *type) {
    if (!type || type->is_pointer || type->is_array || type->is_slice ||
        type->struct_name || !type->enum_name) {
        return NULL;
    }
    return has_type_parameter(type_params, type->enum_name) ? type->enum_name : NULL;
}

// 判断类型节点是否直接表示当前泛型函数的类型参数。
static const char *type_parameter_name(
    FunctionNode *function, const VarTypeNode *type) {
    return type_parameter_name_in(function ? function->type_params : NULL, type);
}

// 在泛型类型绑定中按名称查找具体类型。
static TypeBinding *find_binding(TypeBinding *bindings, const char *name) {
    for (; bindings; bindings = bindings->next) {
        if (strcmp(bindings->name, name) == 0) return bindings;
    }
    return NULL;
}

// 判断两个标量能否绑定到**同一个泛型类型参数**。
//
// 注意这是「可统一（unifiable）」，和 codegen 的 `scalar_types_compatible`（赋值兼容）
// 不是一回事，所以两份规则各自保留、不要合并：赋值兼容是单向的（`let x: f32 = 1;`
// 合法，反向不合法），而泛型绑定要求两个实参属于同一族，必须对称。
//
// bool 不算整数。`LITERAL_BOOL` 在枚举里排在 U128 之后，不会被 `<= LITERAL_U128`
// 命中；这里**不要**再把它加回来 —— 否则 `pair<T>(a: T, b: T)` 用 `pair(true, 7)`
// 调用时会把 T 推断成 bool，报出来的却是下游的「赋值类型不匹配」，完全指错方向。
static int scalar_types_unifiable(const VarTypeNode *left,
                                  const VarTypeNode *right) {
    if (!left || !right || left->is_pointer || right->is_pointer ||
        left->is_array || right->is_array || left->is_slice || right->is_slice ||
        left->enum_name || right->enum_name ||
        left->struct_name || right->struct_name) {
        return 0;
    }
    int left_integer = left->type <= LITERAL_U128;
    int right_integer = right->type <= LITERAL_U128;
    int left_float = left->type >= LITERAL_FLOAT && left->type <= LITERAL_F64;
    int right_float = right->type >= LITERAL_FLOAT && right->type <= LITERAL_F64;
    return (left_integer && right_integer) || (left_float && right_float);
}

// 判断两个类型是否只差「引用 vs 裸指针」这一层。
//
// `&T` 在泛型推断里的实际来源很不统一：声明里写的是真引用（`Vec<&i32>`），
// 而 `&x` 这种表达式在 `process_expression` 里只能给出 `*T` —— 取地址的结果在
// 机器码层面就是指针。两边其实是同一块存储的两种写法，绑到同一个类型参数上时
// 应当视作一致，否则 `Vec<&i32>` 的 `push(&a)` 会因为 `&i32` ≠ `*i32` 而失败。
//
// 调用点仍然会按引用规则检查一次（`reference_assignable_to`），所以放宽的只是
// 「能不能绑到同一个 T」，不是「能不能传」—— 裸指针升级成引用依旧被拦住。
static int reference_pointer_same_shape(const VarTypeNode *left,
                                        const VarTypeNode *right) {
    if (!left || !right) return 0;
    if (!left->is_pointer || !right->is_pointer) return 0;
    if (left->is_reference == right->is_reference) return 0;
    if (left->is_array || right->is_array) return 0;
    if (!left->element_type || !right->element_type) return 0;
    return tap_type_equal(left->element_type, right->element_type);
}

// 添加泛型类型绑定，并拒绝同一参数推断为不兼容类型。
static int bind_type(TypeBinding **bindings, const char *name,
                     const VarTypeNode *type) {
    TypeBinding *binding = find_binding(*bindings, name);
    if (binding) {
        if (tap_type_equal(binding->type, type) ||
            scalar_types_unifiable(binding->type, type)) {
            return 1;
        }
        // `&mut T` 和 `&T` 是同一族：绑定到同一个类型参数时视作一致，保留已有绑定
        // （`Vec<&i32>` 收 `&mut i32` 靠实参处的收窄放行；反过来 `Vec<&mut i32>`
        // 收 `&i32` 也会走到 codegen 的实参检查再被拦下，不会升级）。
        if (tap_reference_coerces(binding->type, type) ||
            tap_reference_coerces(type, binding->type)) {
            return 1;
        }
        if (!reference_pointer_same_shape(binding->type, type)) return 0;
        // 保留引用那一侧：引用比裸指针多一层「借自哪、能不能写」的信息，
        // 换成裸指针之后，实例化出来的签名会退化成不受检查的版本。
        if (type->is_reference && !binding->type->is_reference) {
            free_ast((ASTNode *)binding->type);
            binding->type = tap_type_clone(type);
        }
        return 1;
    }

    binding = (TypeBinding *)calloc(1, sizeof(TypeBinding));
    if (!binding) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    binding->name = strdup(name);
    binding->type = tap_type_clone(type);
    binding->next = *bindings;
    *bindings = binding;
    return 1;
}

// 释放泛型类型绑定链表。
static void free_bindings(TypeBinding *bindings) {
    while (bindings) {
        TypeBinding *next = bindings->next;
        free(bindings->name);
        free_ast((ASTNode *)bindings->type);
        free(bindings);
        bindings = next;
    }
}

// 用给定的类型参数列表把形参类型与实际类型递归统一并收集泛型绑定。
//
// 泛型函数和泛型结构体共用这一份实现（`type_params` 就是各自的类型参数链表）。
static int unify_type_params(ASTNode *type_params, const VarTypeNode *pattern,
                             const VarTypeNode *actual, TypeBinding **bindings,
                             int only_unbound) {
    if (!pattern || !actual) return 0;
    const char *parameter = type_parameter_name_in(type_params, pattern);
    if (parameter) {
        TypeBinding *existing = find_binding(*bindings, parameter);
        if (only_unbound && existing) return 1;
        return bind_type(bindings, parameter, actual);
    }
    if (pattern->is_function_pointer || actual->is_function_pointer) {
        if (!pattern->is_function_pointer || !actual->is_function_pointer) return 0;
        ASTNode *pattern_parameter = pattern->parameter_types;
        ASTNode *actual_parameter = actual->parameter_types;
        while (pattern_parameter && actual_parameter) {
            if (!unify_type_params(type_params,
                                   (VarTypeNode *)pattern_parameter,
                                   (VarTypeNode *)actual_parameter,
                                   bindings, only_unbound)) return 0;
            pattern_parameter = pattern_parameter->next;
            actual_parameter = actual_parameter->next;
        }
        if (pattern_parameter || actual_parameter) return 0;
        if (!pattern->return_type || !actual->return_type) {
            return pattern->return_type == actual->return_type;
        }
        return unify_type_params(type_params, pattern->return_type,
                                 actual->return_type, bindings, only_unbound);
    }
    if (pattern->is_slice) {
        // pattern 是 `&[T]` / `&mut [T]`：actual 可以是切片引用，也可以是数组引用
        // （`&[i32; 3]` → `&[i32]` 的降级在调用点做）。可变性只允许收窄。
        if (!pattern->is_reference || !actual->is_reference) return 0;
        if (pattern->reference_mutable && !actual->reference_mutable) return 0;
        if (actual->is_slice) {
            return unify_type_params(type_params, pattern->element_type,
                                     actual->element_type, bindings, only_unbound);
        }
        if (actual->element_type && actual->element_type->is_array) {
            return unify_type_params(type_params, pattern->element_type,
                                     actual->element_type->element_type,
                                     bindings, only_unbound);
        }
        return 0;
    }
    if (actual->is_slice) return 0;
    if (pattern->is_pointer != actual->is_pointer ||
        pattern->is_array != actual->is_array) {
        return 0;
    }
    if (pattern->is_pointer) {
        return unify_type_params(type_params, pattern->element_type,
                                 actual->element_type, bindings, only_unbound);
    }
    if (pattern->is_array) {
        return pattern->array_length == actual->array_length &&
               unify_type_params(type_params, pattern->element_type,
                                 actual->element_type, bindings, only_unbound);
    }
    const char *pattern_name = pattern->struct_name
        ? pattern->struct_name : pattern->enum_name;
    const char *actual_name = actual->struct_name
        ? actual->struct_name : actual->enum_name;
    if (pattern_name || actual_name) {
        int same_name = pattern_name && actual_name &&
            strcmp(pattern_name, actual_name) == 0;
        int actual_is_specialization = pattern_name && actual_name &&
            actual->type_arguments && actual->struct_name &&
            strncmp(actual_name, pattern_name, strlen(pattern_name)) == 0 &&
            actual_name[strlen(pattern_name)] == '$';
        if (!same_name && !actual_is_specialization) {
            return 0;
        }
        ASTNode *pattern_argument = pattern->type_arguments;
        ASTNode *actual_argument = actual->type_arguments;
        while (pattern_argument && actual_argument) {
            if (!unify_type_params(type_params, (VarTypeNode *)pattern_argument,
                                   (VarTypeNode *)actual_argument, bindings,
                                   only_unbound)) return 0;
            pattern_argument = pattern_argument->next;
            actual_argument = actual_argument->next;
        }
        return !pattern_argument && !actual_argument;
    }
    // 不含类型参数的具体类型仍交给现有类型检查器处理转换和诊断。
    return 1;
}

// 泛型函数版本：类型参数来自函数的 type_params。
static int unify_type(FunctionNode *function, const VarTypeNode *pattern,
                      const VarTypeNode *actual, TypeBinding **bindings,
                      int only_unbound) {
    return unify_type_params(function ? function->type_params : NULL,
                             pattern, actual, bindings, only_unbound);
}

// 使用泛型绑定复制并替换类型节点中的类型参数。
static VarTypeNode *substitute_type(FunctionNode *function,
                                    const VarTypeNode *source,
                                    TypeBinding *bindings) {
    if (!source) return NULL;
    const char *parameter = type_parameter_name(function, source);
    if (parameter) {
        TypeBinding *binding = find_binding(bindings, parameter);
        return binding ? tap_type_clone(binding->type) : tap_type_clone(source);
    }
    if (source->is_function_pointer) {
        ASTNode *parameters = NULL;
        ASTNode **tail = &parameters;
        for (ASTNode *parameter = source->parameter_types; parameter;
             parameter = parameter->next) {
            ASTNode *copy = (ASTNode *)substitute_type(
                function, (VarTypeNode *)parameter, bindings);
            *tail = copy;
            tail = &copy->next;
        }
        return create_function_pointer_type(parameters,
            substitute_type(function, source->return_type, bindings));
    }
    if (source->is_slice) {
        VarTypeNode *element = substitute_type(function, source->element_type,
                                               bindings);
        return source->is_reference
            ? create_slice_reference_type(element, source->reference_mutable)
            : create_slice_type(element);
    }
    if (source->is_reference) {
        return create_reference_type(
            substitute_type(function, source->element_type, bindings),
            source->reference_mutable);
    }
    if (source->is_pointer) {
        return create_pointer_type(
            substitute_type(function, source->element_type, bindings));
    }
    if (source->is_array) {
        return create_array_type(
            substitute_type(function, source->element_type, bindings),
            source->array_length);
    }
    VarTypeNode *copy = source->struct_name
        ? create_struct_type(source->struct_name)
        : source->enum_name
            ? create_enum_type(source->enum_name)
            : create_var_type(source->type);
    for (ASTNode *argument = source->type_arguments; argument;
         argument = argument->next) {
        add_var_type_argument(copy, substitute_type(
            function, (VarTypeNode *)argument, bindings));
    }
    return copy;
}

// 声明泛型 AST 克隆入口，供表达式链表和语句克隆相互调用。
static ASTNode *clone_expression(ASTNode *source, FunctionNode *template,
                                 TypeBinding *bindings);
static ASTNode *clone_statement_list(ASTNode *source, FunctionNode *template,
                                     TypeBinding *bindings);

// 克隆表达式链表，并在类型实参中执行泛型替换。
static ASTNode *clone_expression_list(ASTNode *source, FunctionNode *template,
                                      TypeBinding *bindings) {
    ASTNode *head = NULL;
    ASTNode **tail = &head;
    for (; source; source = source->next) {
        ASTNode *copy = clone_expression(source, template, bindings);
        *tail = copy;
        tail = &copy->next;
    }
    return head;
}

// 克隆单个表达式，并替换其中出现的泛型类型参数。
static ASTNode *clone_expression(ASTNode *source, FunctionNode *template,
                                 TypeBinding *bindings) {
    if (!source) return NULL;
    switch (source->type) {
        case NODE_IDENTIFIER:
            return (ASTNode *)create_identifier(((IdentifierNode *)source)->name);
        case NODE_LITERAL: {
            LiteralNode *literal = (LiteralNode *)source;
            LiteralNode *copy = NULL;
            if (literal->literal_type == LITERAL_STRING) {
                copy = create_string_literal_bytes(
                    literal->value.string_value, literal->string_length);
            } else if (literal->literal_type == LITERAL_FLOAT ||
                       literal->literal_type == LITERAL_F32 ||
                       literal->literal_type == LITERAL_F64) {
                copy = create_float_literal(literal->value.float_value);
            } else if (literal->literal_type == LITERAL_BOOL) {
                copy = create_bool_literal(literal->value.bool_value);
            } else if (literal->literal_type == LITERAL_CHAR) {
                copy = create_char_literal(literal->value.char_value);
            } else if (literal->integer_text) {
                copy = create_int_literal_text(literal->integer_text);
            } else {
                copy = create_int_literal(literal->value.int_value);
            }
            copy->literal_type = literal->literal_type;
            return (ASTNode *)copy;
        }
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)source;
            return (ASTNode *)create_binary_op(
                binary->op_type,
                clone_expression(binary->left, template, bindings),
                clone_expression(binary->right, template, bindings));
        }
        case NODE_REFERENCE:
            return (ASTNode *)create_reference(clone_expression(
                ((ReferenceNode *)source)->target, template, bindings),
                ((ReferenceNode *)source)->is_mutable);
        case NODE_DEREFERENCE:
            return (ASTNode *)create_dereference(clone_expression(
                ((DereferenceNode *)source)->operand, template, bindings));
        case NODE_SIZEOF:
            return (ASTNode *)create_sizeof(substitute_type(
                template, ((SizeofNode *)source)->operand_type, bindings));
        case NODE_ALIGNOF:
            return (ASTNode *)create_alignof(substitute_type(
                template, ((AlignofNode *)source)->operand_type, bindings));
        case NODE_OFFSETOF: {
            OffsetofNode *offset = (OffsetofNode *)source;
            return (ASTNode *)create_offsetof(
                substitute_type(template, offset->operand_type, bindings),
                offset->field_name);
        }
        case NODE_CAST: {
            CastNode *cast = (CastNode *)source;
            CastNode *copy = create_cast(
                clone_expression(cast->expression, template, bindings),
                substitute_type(template, cast->target_type, bindings));
            copy->filename = cast->filename ? strdup(cast->filename) : NULL;
            copy->line = cast->line;
            copy->column = cast->column;
            return (ASTNode *)copy;
        }
        case NODE_ARRAY_LITERAL: {
            ArrayLiteralNode *array = (ArrayLiteralNode *)source;
            ArrayLiteralNode *copy = create_array_literal();
            for (ASTNode *element = array->elements; element; element = element->next) {
                add_array_element(copy, clone_expression(element, template, bindings));
            }
            if (array->is_repeat) set_array_repeat(copy, array->repeat_count);
            return (ASTNode *)copy;
        }
        case NODE_INDEX_EXPRESSION: {
            IndexExpressionNode *index = (IndexExpressionNode *)source;
            return (ASTNode *)create_index_expression(
                clone_expression(index->array, template, bindings),
                clone_expression(index->index, template, bindings));
        }
        case NODE_FIELD_ACCESS: {
            FieldAccessNode *access = (FieldAccessNode *)source;
            FieldAccessNode *copy = create_field_access(
                clone_expression(access->object, template, bindings),
                access->field);
            copy->filename = access->filename ? strdup(access->filename) : NULL;
            copy->line = access->line;
            copy->column = access->column;
            return (ASTNode *)copy;
        }
        case NODE_TRY: {
            TryNode *try_node = (TryNode *)source;
            TryNode *copy = create_try(
                clone_expression(try_node->inner, template, bindings));
            copy->filename = try_node->filename ? strdup(try_node->filename) : NULL;
            copy->line = try_node->line;
            copy->column = try_node->column;
            return (ASTNode *)copy;
        }
        case NODE_MATCH_STATEMENT: {
            MatchStatementNode *match_node = (MatchStatementNode *)source;
            MatchStatementNode *copy = create_match_statement(
                clone_expression(match_node->expression, template, bindings));
            copy->is_expression = match_node->is_expression;
            for (ASTNode *node = match_node->arms; node; node = node->next) {
                MatchArmNode *source_arm = (MatchArmNode *)node;
                MatchArmNode *copy_arm = create_match_arm(
                    source_arm->enum_name, source_arm->variant_name);
                for (ASTNode *binding = source_arm->bindings;
                     binding; binding = binding->next) {
                    add_match_binding(copy_arm,
                        (IdentifierNode *)clone_expression(binding, template, bindings));
                }
                copy_arm->body =
                    clone_statement_list(source_arm->body, template, bindings);
                copy_arm->value =
                    clone_expression(source_arm->value, template, bindings);
                copy_arm->filename =
                    source_arm->filename ? strdup(source_arm->filename) : NULL;
                copy_arm->line = source_arm->line;
                copy_arm->column = source_arm->column;
                add_match_arm(copy, copy_arm);
            }
            return (ASTNode *)copy;
        }
        case NODE_STRUCT_LITERAL: {
            StructLiteralNode *literal = (StructLiteralNode *)source;
            StructLiteralNode *copy = create_struct_literal(literal->struct_name);
            for (ASTNode *type = literal->type_arguments; type; type = type->next) {
                add_struct_literal_type_argument(copy, substitute_type(
                    template, (VarTypeNode *)type, bindings));
            }
            for (ASTNode *node = literal->fields; node; node = node->next) {
                StructInitFieldNode *field = (StructInitFieldNode *)node;
                add_struct_init_field(copy, create_struct_init_field(
                    field->name,
                    clone_expression(field->expression, template, bindings)));
            }
            return (ASTNode *)copy;
        }
        case NODE_FUNCTION_CALL: {
            FunctionCallNode *call = (FunctionCallNode *)source;
            FunctionCallNode *copy = create_function_call(call->name);
            copy->filename = call->filename ? strdup(call->filename) : NULL;
            copy->line = call->line;
            copy->column = call->column;
            copy->receiver = clone_expression(call->receiver, template, bindings);
            for (ASTNode *type = call->type_arguments; type; type = type->next) {
                add_type_argument(copy, substitute_type(
                    template, (VarTypeNode *)type, bindings));
            }
            for (ASTNode *type = call->enum_type_arguments; type; type = type->next) {
                append_type_argument(&copy->enum_type_arguments, substitute_type(
                    template, (VarTypeNode *)type, bindings));
            }
            copy->arguments = clone_expression_list(
                call->arguments, template, bindings);
            copy->forwards_variadic = call->forwards_variadic;
            return (ASTNode *)copy;
        }
        default:
            fprintf(stderr, "error: cannot clone generic expression type %d\n",
                    source->type); // 中文：无法克隆泛型表达式
            exit(1);
    }
}

// 克隆单条语句，并替换其中出现的泛型类型参数。
static ASTNode *clone_statement(ASTNode *source, FunctionNode *template,
                                TypeBinding *bindings) {
    switch (source->type) {
        case NODE_VAR_DECL: {
            VarDeclNode *declaration = (VarDeclNode *)source;
            VarDeclNode *copy = create_var_decl(
                declaration->name,
                substitute_type(template, declaration->type, bindings),
                clone_expression(declaration->expression, template, bindings),
                declaration->is_const);
            copy->attributes = clone_attributes(declaration->attributes);
            return (ASTNode *)copy;
        }
        case NODE_ASSIGNMENT: {
            AssignmentNode *assignment = (AssignmentNode *)source;
            return (ASTNode *)create_assignment(
                assignment->name,
                clone_expression(assignment->expression, template, bindings));
        }
        case NODE_INDEX_ASSIGNMENT: {
            IndexAssignmentNode *assignment = (IndexAssignmentNode *)source;
            return (ASTNode *)create_index_assignment(
                (IndexExpressionNode *)clone_expression(
                    (ASTNode *)assignment->target, template, bindings),
                clone_expression(assignment->expression, template, bindings));
        }
        case NODE_FIELD_ASSIGNMENT: {
            FieldAssignmentNode *assignment = (FieldAssignmentNode *)source;
            return (ASTNode *)create_field_assignment(
                (FieldAccessNode *)clone_expression(
                    (ASTNode *)assignment->target, template, bindings),
                clone_expression(assignment->expression, template, bindings));
        }
        case NODE_RETURN:
            return (ASTNode *)create_return(clone_expression(
                ((ReturnNode *)source)->expression, template, bindings));
        case NODE_FUNCTION_CALL:
            return clone_expression(source, template, bindings);
        case NODE_MATCH_STATEMENT:
            // 语句形式的 match 走 clone_expression 里那个分支就够了。
            return clone_expression(source, template, bindings);
        case NODE_IF_STATEMENT: {
            IfStatementNode *statement = (IfStatementNode *)source;
            // alternative 一律按语句链表克隆：`else if` 是长度 1 的链表。
            // 按节点类型特判会把「表头恰好是 if 的 else 块」截断成一条语句。
            return (ASTNode *)create_if_statement(
                clone_expression(statement->condition, template, bindings),
                clone_statement_list(statement->consequence, template, bindings),
                clone_statement_list(statement->alternative, template, bindings));
        }
        case NODE_FOR_STATEMENT: {
            ForStatementNode *statement = (ForStatementNode *)source;
            return (ASTNode *)create_for_statement(
                clone_statement_list(statement->initializer, template, bindings),
                clone_expression(statement->condition, template, bindings),
                clone_statement_list(statement->update, template, bindings),
                clone_statement_list(statement->body, template, bindings));
        }
        case NODE_BREAK_STATEMENT:
            return create_break_statement();
        case NODE_CONTINUE_STATEMENT:
            return create_continue_statement();
        case NODE_ASM: {
            AsmNode *asm_source = (AsmNode *)source;
            AsmOperandNode *operands = NULL;
            AsmOperandNode **tail = &operands;
            for (AsmOperandNode *operand = asm_source->operands; operand;
                 operand = operand->next) {
                AsmOperandNode *copy = create_asm_operand(
                    operand->kind, operand->constraint,
                    clone_expression(operand->expression, template, bindings));
                *tail = copy;
                tail = &copy->next;
            }
            return (ASTNode *)create_asm(asm_source->template, operands);
        }
        default:
            fprintf(stderr, "error: cannot clone generic statement type %d\n",
                    source->type); // 中文：无法克隆泛型语句
            exit(1);
    }
}

// 克隆语句链表，并保持原有语句顺序。
static ASTNode *clone_statement_list(ASTNode *source, FunctionNode *template,
                                     TypeBinding *bindings) {
    ASTNode *head = NULL;
    ASTNode **tail = &head;
    for (; source; source = source->next) {
        ASTNode *copy = clone_statement(source, template, bindings);
        *tail = copy;
        tail = &copy->next;
    }
    return head;
}

// 为具体类型组合生成稳定的 LLVM 前函数名片段。
static char *type_key(const VarTypeNode *type) {
    // String 与 c_string 必须使用不同的单态化键；二者即使都含有指针，ABI 也完全不同。
    const char *scalar_names[] = {
        "int", "uint", "i8", "u8", "i16", "u16", "i32", "u32",
        "i64", "u64", "i128", "u128", "float", "f32", "f64",
        "String", "c_string", "bool", "char"
    };
    // 引用和裸指针在机器码里是同一个指针，但类型系统把两者分得很清楚
    // （`tap_type_equal` 要求显式 `as` 才能互转）。单态化键必须跟着分开，否则
    // `Vec<&i32>` 和 `Vec<*i32>` 会撞进同一个实例，后者的布局和语义被前者覆盖。
    if (type->is_reference) {
        char *element = type_key(type->element_type);
        size_t size = strlen(element) + 6;
        char *key = (char *)malloc(size);
        if (!key) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        // 切片是胖指针，和普通引用在机器码层面不是一回事，键必须分开
        // （`Vec<&i32>` 和 `Vec<&[i32]>` 不能撞进同一个实例）。
        snprintf(key, size,
                 type->is_slice
                     ? (type->reference_mutable ? "rms_%s" : "rs_%s")
                     : (type->reference_mutable ? "rm_%s" : "r_%s"),
                 element);
        free(element);
        return key;
    }
    if (type->is_pointer) {
        char *element = type_key(type->element_type);
        size_t size = strlen(element) + 3;
        char *key = (char *)malloc(size);
        if (!key) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        snprintf(key, size, "p_%s", element);
        free(element);
        return key;
    }
    if (type->is_array) {
        char *element = type_key(type->element_type);
        size_t size = strlen(element) + 40;
        char *key = (char *)malloc(size);
        if (!key) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        snprintf(key, size, "a_%llu_%s",
                 (unsigned long long)type->array_length, element);
        free(element);
        return key;
    }
    const char *name = type->struct_name ? type->struct_name : type->enum_name;
    if (name) {
        size_t size = strlen(name) + 3;
        for (ASTNode *argument = type->type_arguments; argument;
             argument = argument->next) {
            char *argument_key = type_key((VarTypeNode *)argument);
            size += strlen(argument_key) + 1;
            free(argument_key);
        }
        char *key = (char *)malloc(size);
        if (!key) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        snprintf(key, size, "n_%s", name);
        for (ASTNode *argument = type->type_arguments; argument;
             argument = argument->next) {
            char *argument_key = type_key((VarTypeNode *)argument);
            strcat(key, "_");
            strcat(key, argument_key);
            free(argument_key);
        }
        return key;
    }
    return strdup(scalar_names[type->type]);
}

static void materialize_type(GenericContext *context, VarTypeNode *type);

// 为泛型结构体的具体实参组合生成稳定名称。
static char *specialized_struct_name(
    StructNode *template, ASTNode *type_arguments) {
    size_t size = strlen(template->name) + 1;
    for (ASTNode *argument = type_arguments; argument; argument = argument->next) {
        char *key = type_key((VarTypeNode *)argument);
        size += strlen(key) + 1;
        free(key);
    }
    char *name = malloc(size);
    if (!name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    strcpy(name, template->name);
    for (ASTNode *argument = type_arguments; argument; argument = argument->next) {
        char *key = type_key((VarTypeNode *)argument);
        strcat(name, "$");
        strcat(name, key);
        free(key);
    }
    return name;
}

// 载荷枚举降级生成的结构体，在诊断里仍然按「枚举」称呼。
static const char *generic_type_noun(const StructNode *structure) {
    return structure && structure->is_tagged_enum ? "enum" : "struct";
}

// 按具体类型实参克隆结构体字段，并把嵌套泛型类型一并实例化。
static char *instantiate_struct(
    GenericContext *context, StructNode *template, ASTNode *type_arguments) {
    if (node_count(template->type_params) != node_count(type_arguments)) {
        fprintf(stderr, "error: generic %s type argument count mismatch for '%s'\n",
                generic_type_noun(template), template->name); // 中文：泛型类型实参数量不匹配
        exit(1);
    }

    char *name = specialized_struct_name(template, type_arguments);
    StructNode *existing = tap_find_struct(context->program, name);
    if (existing) return name;

    StructNode *copy = create_struct(name);
    // 载荷枚举降级生成的结构体要保留来源枚举名，实例化后靠它映射回枚举声明。
    copy->is_tagged_enum = template->is_tagged_enum;
    copy->is_pub = template->is_pub;
    copy->is_owned = template->is_owned;
    copy->attributes = clone_attributes(template->attributes);
    if (template->tagged_enum_name) {
        copy->tagged_enum_name = strdup(template->tagged_enum_name);
        if (!copy->tagged_enum_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    add_struct(context->program, copy);

    TypeBinding *bindings = NULL;
    ASTNode *parameter = template->type_params;
    ASTNode *argument = type_arguments;
    while (parameter && argument) {
        bind_type(&bindings, ((IdentifierNode *)parameter)->name,
                  (VarTypeNode *)argument);
        parameter = parameter->next;
        argument = argument->next;
    }

    FunctionNode substitution_scope = {0};
    substitution_scope.type_params = template->type_params;
    for (ASTNode *field = template->fields; field; field = field->next) {
        StructFieldNode *source = (StructFieldNode *)field;
        VarTypeNode *field_type = substitute_type(
            &substitution_scope, source->field_type, bindings);
        materialize_type(context, field_type);
        add_struct_field(copy, create_struct_field(source->name, field_type));
    }
    free_bindings(bindings);
    return name;
}

// 登记一个需要自动析构的泛型 owned 实例。
//
// 只登记 owned 模板：普通结构体没有析构函数，登记了也只是白跑一趟查找。
// 实参深拷贝一份 —— 调用方的类型节点可能是临时表达式类型，物化结束后就释放了。
static void record_owned_instance(GenericContext *context, StructNode *template,
                                  ASTNode *type_arguments) {
    if (!context || !template || !template->is_owned) return;
    OwnedInstance *instance =
        (OwnedInstance *)calloc(1, sizeof(OwnedInstance));
    if (!instance) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    instance->template = template;
    ASTNode **tail = &instance->type_arguments;
    for (ASTNode *argument = type_arguments; argument; argument = argument->next) {
        ASTNode *copy = (ASTNode *)tap_type_clone((VarTypeNode *)argument);
        *tail = copy;
        tail = &copy->next;
    }
    instance->next = context->owned_instances;
    context->owned_instances = instance;
}

// 把 Vec<i32> 形式的类型引用改写为后端可直接使用的具体结构体名。
static void materialize_type(GenericContext *context, VarTypeNode *type) {
    if (!type) return;
    if (type->is_pointer || type->is_array || type->is_slice) {
        materialize_type(context, type->element_type);
        // create_pointer_type 会把元素的名字复制到指针节点上，但不复制类型实参。
        // 元素单态化之后必须把结果同步回来，否则指针节点上留的是已经删掉的模板名，
        // codegen 的 validate_var_type 会报 undefined enum type（`*Vec<String>` 就是这样）。
        VarTypeNode *element = type->element_type;
        if (element) {
            if (element->struct_name) {
                free(type->struct_name);
                type->struct_name = strdup(element->struct_name);
                free(type->enum_name);
                type->enum_name = NULL;
            } else if (element->enum_name) {
                free(type->enum_name);
                type->enum_name = strdup(element->enum_name);
            }
        }
        return;
    }
    for (ASTNode *argument = type->type_arguments; argument;
         argument = argument->next) {
        materialize_type(context, (VarTypeNode *)argument);
    }

    const char *name = type->struct_name ? type->struct_name : type->enum_name;
    if (!name) return;
    StructNode *structure = tap_find_struct(context->program, name);
    if (!structure) {
        if (type->type_arguments) {
            fprintf(stderr, "error: undefined generic struct type '%s'\n", name);
            exit(1);
        }
        return;
    }
    if (!structure->type_params) {
        if (type->type_arguments && !type->struct_name) {
            fprintf(stderr, "error: %s '%s' is not generic\n",
                    generic_type_noun(structure), name);
            exit(1);
        }
        if (!type->struct_name) {
            type->struct_name = type->enum_name;
            type->enum_name = NULL;
        }
        return;
    }
    if (!type->type_arguments) {
        fprintf(stderr, "error: generic %s '%s' requires type arguments\n",
                generic_type_noun(structure), name);
        exit(1);
    }

    char *concrete_name = instantiate_struct(
        context, structure, type->type_arguments);
    record_owned_instance(context, structure, type->type_arguments);
    free(type->enum_name);
    free(type->struct_name);
    type->enum_name = NULL;
    type->struct_name = concrete_name;
}

static void materialize_expression(GenericContext *context, ASTNode *expression);

// 递归实例化语句中出现的泛型结构体类型。
static void materialize_statements(GenericContext *context, ASTNode *statement) {
    for (; statement; statement = statement->next) {
        switch (statement->type) {
            case NODE_VAR_DECL: {
                VarDeclNode *declaration = (VarDeclNode *)statement;
                materialize_type(context, declaration->type);
                materialize_expression(context, declaration->expression);
                break;
            }
            case NODE_ASSIGNMENT:
                materialize_expression(
                    context, ((AssignmentNode *)statement)->expression);
                break;
            case NODE_INDEX_ASSIGNMENT: {
                IndexAssignmentNode *assignment = (IndexAssignmentNode *)statement;
                materialize_expression(context, (ASTNode *)assignment->target);
                materialize_expression(context, assignment->expression);
                break;
            }
            case NODE_FIELD_ASSIGNMENT: {
                FieldAssignmentNode *assignment = (FieldAssignmentNode *)statement;
                materialize_expression(context, (ASTNode *)assignment->target);
                materialize_expression(context, assignment->expression);
                break;
            }
            case NODE_RETURN:
                materialize_expression(
                    context, ((ReturnNode *)statement)->expression);
                break;
            case NODE_FUNCTION_CALL:
                materialize_expression(context, statement);
                break;
            case NODE_IF_STATEMENT: {
                IfStatementNode *node = (IfStatementNode *)statement;
                materialize_expression(context, node->condition);
                materialize_statements(context, node->consequence);
                materialize_statements(context, node->alternative);
                break;
            }
            case NODE_FOR_STATEMENT: {
                ForStatementNode *node = (ForStatementNode *)statement;
                materialize_statements(context, node->initializer);
                materialize_expression(context, node->condition);
                materialize_statements(context, node->update);
                materialize_statements(context, node->body);
                break;
            }
            case NODE_MATCH_STATEMENT: {
                MatchStatementNode *node = (MatchStatementNode *)statement;
                materialize_expression(context, node->expression);
                for (ASTNode *arm = node->arms; arm; arm = arm->next) {
                    materialize_statements(context, ((MatchArmNode *)arm)->body);
                    // match 作表达式时分支值在 value 里，别漏。
                    materialize_expression(context, ((MatchArmNode *)arm)->value);
                }
                break;
            }
            case NODE_ASM: {
                AsmNode *node = (AsmNode *)statement;
                for (AsmOperandNode *operand = node->operands; operand;
                     operand = operand->next) {
                    materialize_expression(context, operand->expression);
                }
                break;
            }
            default:
                break;
        }
    }
}

// 递归实例化表达式中的类型实参和结构体字面量。
static void materialize_expression(GenericContext *context, ASTNode *expression) {
    if (!expression) return;
    switch (expression->type) {
        case NODE_BINARY_OP: {
            BinaryOpNode *node = (BinaryOpNode *)expression;
            materialize_expression(context, node->left);
            materialize_expression(context, node->right);
            break;
        }
        case NODE_REFERENCE:
            materialize_expression(
                context, ((ReferenceNode *)expression)->target);
            break;
        case NODE_DEREFERENCE:
            materialize_expression(
                context, ((DereferenceNode *)expression)->operand);
            break;
        case NODE_SIZEOF:
            materialize_type(context, ((SizeofNode *)expression)->operand_type);
            break;
        case NODE_ALIGNOF:
            materialize_type(context, ((AlignofNode *)expression)->operand_type);
            break;
        case NODE_OFFSETOF:
            materialize_type(context, ((OffsetofNode *)expression)->operand_type);
            break;
        case NODE_CAST: {
            CastNode *node = (CastNode *)expression;
            materialize_expression(context, node->expression);
            materialize_type(context, node->target_type);
            break;
        }
        case NODE_ARRAY_LITERAL:
            for (ASTNode *element = ((ArrayLiteralNode *)expression)->elements;
                 element; element = element->next) {
                materialize_expression(context, element);
            }
            break;
        case NODE_INDEX_EXPRESSION: {
            IndexExpressionNode *node = (IndexExpressionNode *)expression;
            materialize_expression(context, node->array);
            materialize_expression(context, node->index);
            break;
        }
        case NODE_FIELD_ACCESS:
            materialize_expression(
                context, ((FieldAccessNode *)expression)->object);
            break;
        case NODE_TRY:
            materialize_expression(context, ((TryNode *)expression)->inner);
            break;
        case NODE_MATCH_STATEMENT: {
            // match 作表达式：被匹配值和各分支的值都要走一遍。
            MatchStatementNode *node = (MatchStatementNode *)expression;
            materialize_expression(context, node->expression);
            for (ASTNode *arm = node->arms; arm; arm = arm->next) {
                materialize_expression(context, ((MatchArmNode *)arm)->value);
            }
            break;
        }
        case NODE_FUNCTION_CALL: {
            FunctionCallNode *call = (FunctionCallNode *)expression;
            for (ASTNode *type = call->type_arguments; type; type = type->next) {
                materialize_type(context, (VarTypeNode *)type);
            }
            for (ASTNode *type = call->enum_type_arguments; type; type = type->next) {
                materialize_type(context, (VarTypeNode *)type);
            }
            for (ASTNode *argument = call->arguments; argument;
                 argument = argument->next) {
                materialize_expression(context, argument);
            }
            break;
        }
        case NODE_IDENTIFIER: {
            // Enum<T>.Member 这种裸成员写法也带显式类型实参。
            IdentifierNode *identifier = (IdentifierNode *)expression;
            for (ASTNode *type = identifier->enum_type_arguments; type; type = type->next) {
                materialize_type(context, (VarTypeNode *)type);
            }
            break;
        }
        case NODE_STRUCT_LITERAL: {
            StructLiteralNode *literal = (StructLiteralNode *)expression;
            VarTypeNode *type = create_enum_type(literal->struct_name);
            for (ASTNode *argument = literal->type_arguments; argument;
                 argument = argument->next) {
                add_var_type_argument(type, tap_type_clone((VarTypeNode *)argument));
            }
            materialize_type(context, type);
            free(literal->struct_name);
            literal->struct_name = strdup(
                type->struct_name ? type->struct_name : type->enum_name);
            free_ast(literal->type_arguments);
            literal->type_arguments = NULL;
            free_ast((ASTNode *)type);
            for (ASTNode *field = literal->fields; field; field = field->next) {
                materialize_expression(
                    context, ((StructInitFieldNode *)field)->expression);
            }
            break;
        }
        default:
            break;
    }
}

// 实例化函数签名和函数体中出现的泛型结构体。
static void materialize_function(
    GenericContext *context, FunctionNode *function) {
    for (ASTNode *type = function->param_types; type; type = type->next) {
        materialize_type(context, (VarTypeNode *)type);
    }
    materialize_type(context, function->return_type);
    materialize_statements(context, function->body);
}

// 根据模板名称和类型参数生成单态化函数名。
static char *specialized_name(FunctionNode *function, TypeBinding *bindings) {
    size_t size = strlen(function->name) + 1;
    for (ASTNode *node = function->type_params; node; node = node->next) {
        TypeBinding *binding = find_binding(
            bindings, ((IdentifierNode *)node)->name);
        char *key = type_key(binding->type);
        size += strlen(key) + 1;
        free(key);
    }
    char *name = (char *)malloc(size);
    if (!name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    strcpy(name, function->name);
    for (ASTNode *node = function->type_params; node; node = node->next) {
        TypeBinding *binding = find_binding(
            bindings, ((IdentifierNode *)node)->name);
        char *key = type_key(binding->type);
        strcat(name, "$");
        strcat(name, key);
        free(key);
    }
    return name;
}

// 克隆泛型模板并生成不再含类型参数的具体函数。
static FunctionNode *instantiate_function(FunctionNode *template,
                                          TypeBinding *bindings,
                                          const char *name) {
    FunctionNode *copy = create_function((char *)name);
    copy->filename = template->filename ? strdup(template->filename) : NULL;
    copy->line = template->line;
    copy->column = template->column;
    copy->is_extern = template->is_extern;
    copy->is_variadic = template->is_variadic;
    copy->is_pub = template->is_pub;
    copy->attributes = clone_attributes(template->attributes);
    // 单态化后的名字带 `$...` 后缀且可能含模块前缀；诊断优先用模板的原名。
    copy->original_name = template->original_name
        ? strdup(template->original_name)
        : NULL;

    ASTNode *param = template->params;
    ASTNode *param_type = template->param_types;
    while (param) {
        add_param(copy, create_identifier(((IdentifierNode *)param)->name));
        add_param_type(copy, substitute_type(
            template, (VarTypeNode *)param_type, bindings));
        param = param->next;
        param_type = param_type ? param_type->next : NULL;
    }
    copy->return_type = substitute_type(
        template, template->return_type, bindings);
    copy->body = clone_statement_list(template->body, template, bindings);
    return copy;
}

// 在当前函数类型环境中查找局部变量。
static TypeSymbol *find_symbol(GenericContext *context, const char *name) {
    for (TypeSymbol *symbol = context->symbols; symbol; symbol = symbol->next) {
        if (strcmp(symbol->name, name) == 0) return symbol;
    }
    return NULL;
}

// 向当前函数类型环境登记局部变量。
static void add_symbol(GenericContext *context, const char *name,
                       const VarTypeNode *type) {
    if (!type) return;
    TypeSymbol *symbol = find_symbol(context, name);
    if (symbol) {
        free_ast((ASTNode *)symbol->type);
        symbol->type = tap_type_clone(type);
        return;
    }
    symbol = (TypeSymbol *)calloc(1, sizeof(TypeSymbol));
    if (!symbol) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    symbol->name = strdup(name);
    symbol->type = tap_type_clone(type);
    symbol->next = context->symbols;
    context->symbols = symbol;
}

// 释放当前函数的类型环境。
static void free_symbols(TypeSymbol *symbols) {
    while (symbols) {
        TypeSymbol *next = symbols->next;
        free(symbols->name);
        free_ast((ASTNode *)symbols->type);
        free(symbols);
        symbols = next;
    }
}

// 声明表达式处理入口，供泛型调用和索引类型推断递归使用。
static void process_statements(GenericContext *context, ASTNode *statement,
                                const VarTypeNode *return_type);
static VarTypeNode *process_expression(GenericContext *context,
                                       ASTNode *expression,
                                       const VarTypeNode *expected);

// 把 match 分支的载荷绑定登记进类型环境。定义在 process_statements 附近，
// 但 match 的**表达式**形式在 process_expression 里处理，所以要先声明。
static void bind_match_payloads(
    GenericContext *context, const VarTypeNode *matched, MatchArmNode *arm);

// 报告带调用位置的泛型错误并终止编译。
static void generic_call_error(FunctionCallNode *call, const char *message,
                               const char *detail) {
    report_error_at(call->filename, call->line, call->column,
                    message, detail);
}

// 解析标识符、结构体字段或枚举成员的完整类型。
static VarTypeNode *identifier_type(GenericContext *context, const char *name) {
    TypeSymbol *symbol = find_symbol(context, name);
    if (symbol) return tap_type_clone(symbol->type);

    // 模块里的顶层常量在泛型上下文里没有 TypeSymbol，名字又带模块前缀
    // （`__tap_module_0.V`），会掉进下面「点号 = 枚举成员」的分支，最后被当成一个
    // 不存在的枚举类型（`undefined enum type '__tap_module_0.V'`）。先按完整名字查常量。
    for (ASTNode *node = context->program ? context->program->constants : NULL;
         node; node = node->next) {
        VarDeclNode *constant = (VarDeclNode *)node;
        if (constant->name && constant->type &&
            strcmp(constant->name, name) == 0) {
            return tap_type_clone(constant->type);
        }
    }

    // 模块私有枚举被改名成 `__tap_module_0.E` 后，成员引用变成 `__tap_module_0.E.B`
    // （两个点）。切分规则（按**最后一个**点）在 types.c，Codegen 用的是同一份。
    char *base = NULL;
    const char *field_name = NULL;
    if (tap_split_qualified_name(name, &base, &field_name)) {
        TypeSymbol *base_symbol = find_symbol(context, base);
        if (base_symbol && base_symbol->type) {
            const char *struct_name = base_symbol->type->struct_name
                ? base_symbol->type->struct_name
                : base_symbol->type->enum_name;
            // 基础符号不是结构体 / 枚举时（标量，或类型还没推断出来的局部变量），这里
            // 没有字段可查 —— 当查不到处理，别把 NULL 名字喂给 find_struct（会段错误）。
            StructFieldNode *field = struct_name
                ? tap_find_struct_field(tap_find_struct(context->program, struct_name),
                                        field_name, NULL)
                : NULL;
            free(base);
            if (field) return tap_type_clone(field->field_type);
        } else {
            if (tap_find_enum(context->program, base)) {
                VarTypeNode *type = create_enum_type(base);
                free(base);
                return type;
            }
            free(base);
            return create_enum_type(name);
        }
    }

    for (ASTNode *node = context->program->constants; node; node = node->next) {
        VarDeclNode *constant = (VarDeclNode *)node;
        if (strcmp(constant->name, name) == 0) return tap_type_clone(constant->type);
    }
    return NULL;
}

// 返回函数指定位置的完整参数类型。
static const VarTypeNode *function_param_type(FunctionNode *function,
                                               unsigned index) {
    ASTNode *node = function ? function->param_types : NULL;
    while (node && index > 0) {
        node = node->next;
        index--;
    }
    return node ? (VarTypeNode *)node : NULL;
}

// 根据调用点信息实例化泛型函数并改写调用名称。
// 一个具体类型是否实现了某个 trait：impl 表里有没有 (trait, type) 这条记录。
//
// 固有 impl（`impl Point { }`）的 trait_name 是 NULL，它不满足任何 trait 约束。
// impl 记录里写的是模板名（`Vec`），而约束检查手里的可能是已经物化的实例名
// （`Vec$i32`）。实例名以模板名为前缀、紧跟 `$` 时视为同一个类型 —— 和 unify_type
// 判断 `actual_is_specialization` 的规则保持一致。
static int impl_type_name_matches(const char *impl_type, const char *actual) {
    if (!impl_type || !actual) return 0;
    size_t length = strlen(impl_type);
    if (strncmp(impl_type, actual, length) != 0) return 0;
    return actual[length] == '\0' || actual[length] == '$';
}

static int type_implements_trait(
    ProgramNode *program, const char *trait_name, const char *type_name) {
    for (ASTNode *node = program ? program->impls : NULL; node; node = node->next) {
        ImplNode *impl_node = (ImplNode *)node;
        if (!impl_node->trait_name) continue;
        if (strcmp(impl_node->trait_name, trait_name) == 0 &&
            impl_type_name_matches(impl_node->type_name, type_name)) {
            return 1;
        }
    }
    return 0;
}

// 检查一次实例化里每个类型参数是否满足自己的约束。
//
// 约束在 parser 里存成 trait 名（VarTypeNode.struct_name）。还没落到具体类型的类型参数
// （嵌套泛型）先跳过，等外层实例化到具体类型时这里会再查一次。
static void check_type_bounds(
    GenericContext *context, FunctionCallNode *call, FunctionNode *template,
    TypeBinding *bindings) {
    for (ASTNode *node = template->type_params; node; node = node->next) {
        IdentifierNode *type_param = (IdentifierNode *)node;
        if (!type_param->type_bounds) continue;

        TypeBinding *binding = find_binding(bindings, type_param->name);
        if (!binding) continue;
        const VarTypeNode *actual = binding->type;
        const char *type_name =
            actual->struct_name ? actual->struct_name : actual->enum_name;

        // 名字既不是结构体也不是枚举 —— 多半是还没实例化的类型参数，跳过。
        if (type_name && !tap_find_struct(context->program, type_name) &&
            !tap_find_enum(context->program, type_name)) {
            continue;
        }

        for (ASTNode *bound = type_param->type_bounds; bound; bound = bound->next) {
            const char *trait_name = ((VarTypeNode *)bound)->struct_name;
            if (!trait_name) continue;
            // 内建的 `Copy` 约束不是真的 trait 声明，直接问类型判定：标量、指针、
            // 借用、String、纯 Copy 聚合算 Copy，`owned` 结构体（及含 owned 字段的
            // 聚合）不算。用在 `Vec.get<T: Copy>` 上，按值拷贝 owned 元素就会在调用点
            // 被拦下 —— 那一刻两份副本都以为自己拥有同一块资源，运行时是 double free。
            if (strcmp(trait_name, "Copy") == 0) {
                if (tap_type_is_copy(context->program, actual)) continue;
                char *display_type = describe_type(actual);
                report_error_at(call->filename, call->line, call->column,
                                "type '%s' is not Copy and cannot be copied out of a borrowed place; take a reference instead (for example Vec.get_ref)",
                                display_type); // 中文：owned 类型不能按值拷贝出来
                free(display_type);
                continue;
            }
            if (type_name &&
                type_implements_trait(context->program, trait_name, type_name)) {
                continue;
            }
            char *key = type_key(actual);
            // type_key 给具名类型加了 `n_` 前缀（单态化用），诊断里用源语言的名字更好读。
            const char *display = type_name ? type_name : key;
            report_error_at(call->filename, call->line, call->column,
                            "type '%s' does not implement trait '%s' required by '%s'",
                            display, trait_name, type_param->name); // 中文：类型没有实现约束要求的 trait
        }
    }
}

// 取具名类型的名字（结构体或枚举）；标量、数组、指针返回 NULL。
static const char *var_type_named(const VarTypeNode *type) {
    if (!type || type->is_array || type->is_pointer || type->is_slice) return NULL;
    return type->struct_name ? type->struct_name : type->enum_name;
}

// 剥掉模块前缀，诊断里只显示源语言名字（`__tap_module_0.Point` → `Point`）。
//
// 遍历实现在 types.c；这里只补一个「NULL 显示成 (none)」的约定 —— 下面几处诊断
// 会拿 AST 里的名字直接拼消息，宁可显示 (none) 也不显示空串。
static const char *strip_module_prefix(const char *name) {
    return name ? tap_strip_module_prefix(name) : "(none)";
}

// 诊断用的接收者写法（`self` / `&self` / `&mut self`）。
static const char *receiver_text(const TraitMethodNode *signature) {
    if (!signature->self_is_reference) return "self";
    return signature->self_is_mutable ? "&mut self" : "&self";
}

// 诊断用的类型名：标量给名字，具名类型剥掉模块前缀，指针/数组/泛型实参递归展开。
static char *describe_type(const VarTypeNode *type) {
    if (!type) return strdup("nothing");
    if (type->is_slice) {
        char *element = describe_type(type->element_type);
        const char *prefix = !type->is_reference
            ? "" : (type->reference_mutable ? "&mut " : "&");
        size_t size = strlen(element) + strlen(prefix) + 4;
        char *result = (char *)malloc(size);
        if (!result) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        snprintf(result, size, "%s[%s]", prefix, element);
        free(element);
        return result;
    }
    if (type->is_pointer) {
        char *element = describe_type(type->element_type);
        // 借用和裸指针在 LLVM 里是同一个表示，但语义差得远，诊断必须写清是哪个。
        const char *prefix = !type->is_reference ? "*"
            : type->reference_mutable ? "&mut " : "&";
        size_t size = strlen(element) + strlen(prefix) + 1;
        char *result = (char *)malloc(size);
        if (!result) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        snprintf(result, size, "%s%s", prefix, element);
        free(element);
        return result;
    }
    if (type->is_array) {
        char *element = describe_type(type->element_type);
        size_t size = strlen(element) + 40;
        char *result = (char *)malloc(size);
        if (!result) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        snprintf(result, size, "[%s; %llu]",
                 element, (unsigned long long)type->array_length);
        free(element);
        return result;
    }
    const char *named = var_type_named(type);
    if (!named) return type_key(type); // 标量：type_key 直接给出源语言名字
    const char *base = strip_module_prefix(named);
    if (!type->type_arguments) return strdup(base);

    size_t size = strlen(base) + 3;
    for (ASTNode *argument = type->type_arguments; argument; argument = argument->next) {
        char *text = describe_type((VarTypeNode *)argument);
        size += strlen(text) + 2;
        free(text);
    }
    char *result = (char *)malloc(size);
    if (!result) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    size_t used = (size_t)snprintf(result, size, "%s<", base);
    for (ASTNode *argument = type->type_arguments; argument; argument = argument->next) {
        char *text = describe_type((VarTypeNode *)argument);
        used += (size_t)snprintf(result + used, size - used, "%s%s",
                                 argument == type->type_arguments ? "" : ", ", text);
        free(text);
    }
    snprintf(result + used, size - used, ">");
    return result;
}

// 在程序里按名字查 trait 声明。
static TraitNode *find_trait(ProgramNode *program, const char *name) {
    for (ASTNode *node = program ? program->traits : NULL; node; node = node->next) {
        TraitNode *trait_node = (TraitNode *)node;
        if (strcmp(trait_node->name, name) == 0) return trait_node;
    }
    return NULL;
}

// 在程序里按名字查结构体或枚举（类型名的最后一段）。
//
// 只用来给固有 impl 做「目标类型存在吗」的检查 —— 固有 impl 没有 trait 声明可以对照，
// 类型名打错的话方法会脱糖成 `len$Piont` 这种谁都调不到的函数，一声不响地消失。
static int type_name_is_known(ProgramNode *program, const char *name) {
    if (!program || !name) return 0;
    for (ASTNode *node = program->structs; node; node = node->next) {
        if (strcmp(((StructNode *)node)->name, name) == 0) return 1;
    }
    for (ASTNode *node = program->enums; node; node = node->next) {
        if (strcmp(((EnumNode *)node)->name, name) == 0) return 1;
    }
    return 0;
}

// 在 trait 里按名字查方法签名。
static TraitMethodNode *find_trait_method(TraitNode *trait_node, const char *name) {
    for (ASTNode *node = trait_node ? trait_node->methods : NULL;
         node; node = node->next) {
        TraitMethodNode *method = (TraitMethodNode *)node;
        if (strcmp(method->name, name) == 0) return method;
    }
    return NULL;
}

// 取回 impl 方法在源语言里的名字。
//
// 方法在解析时就被改名成 `<方法名>$<类型名>`，进了模块还会再套一层 `__tap_module_N.`。
// 所以先按**最后一个点**切掉模块前缀，再按**第一个 `$`** 切掉类型后缀 —— 和 Codegen 的
// 方法查找（method_name_matches）用的是同一套切分规则。
static char *impl_method_source_name(const FunctionNode *method) {
    const char *dot = strrchr(method->name, '.');
    const char *base = dot ? dot + 1 : method->name;
    const char *dollar = strchr(base, '$');
    size_t length = dollar ? (size_t)(dollar - base) : strlen(base);
    char *result = (char *)malloc(length + 1);
    if (!result) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    memcpy(result, base, length);
    result[length] = '\0';
    return result;
}

// 校验每个 impl 块里的方法和 trait 声明的签名一致。
//
// 必须在**所有模块加载完、类型改名之后**跑：trait 和 impl 可能来自不同模块，而且两边
// 引用的类型名要先改写完才能直接比对。比较项是「接收者 + 参数个数 + 每个参数类型 +
// 返回类型」；关联类型和默认方法 v1 都没有，所以不涉及。
//
// trait 名找不到时这里不报错（那属于「用了没定义的 trait」，是另一回事），直接跳过。
//
// 固有 impl（`impl Point { }`，trait_name 为 NULL）没有 trait 声明可以对照，签名一律放行，
// 只顺手确认一下目标类型真的存在 —— 没有别的环节会检查它。
int validate_impl_signatures(ProgramNode *program) {
    for (ASTNode *node = program ? program->impls : NULL; node; node = node->next) {
        ImplNode *impl_node = (ImplNode *)node;
        // impl 头里的类型参数个数必须和目标类型的声明一致：`impl Show for Vec<T>` 对
        // `struct Vec<T>` 成立，写成 `<T, U>` 或给非泛型类型加 `<T>` 都是错的。
        // 少了这条，后面的单态化会按错的实参数量去实例化，报出来的位置离这里很远。
        if (impl_node->type_params) {
            unsigned declared = 0;
            StructNode *structure = tap_find_struct(program, impl_node->type_name);
            EnumNode *enumeration = structure ? NULL
                : tap_find_enum(program, impl_node->type_name);
            if (structure) {
                declared = node_count(structure->type_params);
            } else if (enumeration) {
                declared = node_count(enumeration->type_params);
            }
            unsigned supplied = node_count(impl_node->type_params);
            if (declared != supplied) {
                report_error_at(impl_node->filename, impl_node->line,
                                impl_node->column,
                                "impl declares %u type parameter(s), but '%s' has %u",
                                supplied, strip_module_prefix(impl_node->type_name),
                                declared); // 中文：impl 的类型参数个数与目标类型不一致
            }
        }
        if (!impl_node->trait_name) {
            if (!type_name_is_known(program, impl_node->type_name)) {
                report_error_at(impl_node->filename, impl_node->line,
                                impl_node->column,
                                "no type named '%s' for inherent impl",
                                impl_node->type_name); // 中文：固有 impl 的目标类型不存在
            }
            continue;
        }
        TraitNode *trait_node = find_trait(program, impl_node->trait_name);
        if (!trait_node) continue;

        for (ImplMethodLink *link = impl_node->methods; link; link = link->next) {
            // 模板被释放后链接会被置空（见 detach_impl_methods）；这里的校验跑在
            // 单态化之前，正常情况下不会是 NULL，防御一下。
            FunctionNode *method = link->function;
            if (!method) continue;
            char *method_name = impl_method_source_name(method);
            TraitMethodNode *signature = find_trait_method(trait_node, method_name);
            if (!signature) {
                report_error_at(method->filename, method->line,
                                method->column,
                                "method '%s' is not a member of trait '%s'",
                                method_name, impl_node->trait_name); // 中文：该方法不属于这个 trait
            }

            unsigned declared = node_count(signature->param_types) +
                                (signature->has_self ? 1u : 0u);
            unsigned actual = node_count(method->params);
            if (declared != actual) {
                report_error_at(method->filename, method->line,
                                method->column,
                                "method '%s' has %u parameters, but trait '%s' declares %u",
                                method_name, actual, impl_node->trait_name, declared); // 中文：参数个数与 trait 声明不一致
            }

            VarTypeNode *impl_param = (VarTypeNode *)method->param_types;
            ASTNode *trait_param = signature->param_types;
            unsigned index = 1;

            // 接收者：trait 里写的是 `self` / `&self` / `&mut self`（不带类型），impl 里
            // 必须写成目标类型本身（或它的一层借用），否则方法查找（首参类型 == 接收者）
            // 根本找不到它。
            if (signature->has_self && impl_param) {
                const VarTypeNode *receiver_base = impl_param->is_reference
                    ? impl_param->element_type
                    : impl_param;
                const char *named = var_type_named(receiver_base);
                if (!named || strcmp(named, impl_node->type_name) != 0) {
                    char *actual_type = describe_type(impl_param);
                    report_error_at(method->filename, method->line,
                                    method->column,
                                    "method '%s' takes '%s' as its receiver, but impl is for '%s'",
                                    method_name, actual_type,
                                    strip_module_prefix(impl_node->type_name)); // 中文：接收者类型与 impl 的目标类型不一致
                }
                // 引用与否必须和 trait 声明一致。trait 说 `&self` 而 impl 按值接收，
                // 方法改的是一份副本，调用方看不到；反过来则是把借来的值当成自己的用。
                int same_mode = impl_param->is_reference == signature->self_is_reference &&
                    (!signature->self_is_reference ||
                     impl_param->reference_mutable == signature->self_is_mutable);
                if (!same_mode) {
                    char *actual_type = describe_type(impl_param);
                    report_error_at(method->filename, method->line,
                                    method->column,
                                    "method '%s' takes '%s' as its receiver, but trait '%s' declares '%s'",
                                    method_name, actual_type,
                                    impl_node->trait_name, receiver_text(signature)); // 中文：接收者的借用方式与 trait 声明不一致
                }
                impl_param = (VarTypeNode *)impl_param->base.next;
                index++;
            }

            while (trait_param && impl_param) {
                if (!tap_type_equal((VarTypeNode *)trait_param, impl_param)) {
                    char *expected = describe_type((VarTypeNode *)trait_param);
                    char *actual_type = describe_type(impl_param);
                    report_error_at(method->filename, method->line,
                                    method->column,
                                    "method '%s' parameter %u has type '%s', but trait '%s' declares '%s'",
                                    method_name, index, actual_type,
                                    impl_node->trait_name, expected); // 中文：参数类型与 trait 声明不一致
                }
                trait_param = trait_param->next;
                impl_param = (VarTypeNode *)impl_param->base.next;
                index++;
            }

            if (!tap_type_equal(method->return_type, signature->return_type)) {
                char *expected = describe_type(signature->return_type);
                char *actual_type = describe_type(method->return_type);
                report_error_at(method->filename, method->line,
                                method->column,
                                "method '%s' returns '%s', but trait '%s' declares '%s'",
                                method_name, actual_type,
                                impl_node->trait_name, expected); // 中文：返回类型与 trait 声明不一致
            }
            free(method_name);
        }

        // 完整性：trait 里声明的每个方法，impl 里都得有 —— 缺一个就不算实现了这个 trait。
        // （约束检查只看 impl 记录在不在，所以这里必须兜住。）放在逐方法比对之后，
        // 这样「写了 trait 里没有的方法」会先报到更贴切的那条诊断上。
        for (ASTNode *declared = trait_node->methods; declared; declared = declared->next) {
            TraitMethodNode *signature = (TraitMethodNode *)declared;
            int implemented = 0;
            for (ImplMethodLink *link = impl_node->methods; link; link = link->next) {
                if (!link->function) continue;
                char *name = impl_method_source_name(link->function);
                if (strcmp(name, signature->name) == 0) implemented = 1;
                free(name);
                if (implemented) break;
            }
            if (!implemented) {
                report_error_at(impl_node->filename, impl_node->line,
                                impl_node->column,
                                "impl of trait '%s' for '%s' is missing method '%s'",
                                impl_node->trait_name,
                                strip_module_prefix(impl_node->type_name),
                                signature->name); // 中文：impl 缺少 trait 要求的方法
            }
        }
    }
    return 0;
}

// 给每个 `impl Drop for T` 的 T 打上 owned 标记。
//
// 所有权判定（types.c 的 type_is_copy_depth / type_needs_drop_depth）只看
// StructNode.is_owned，而解析器不会置这个位 —— `impl Drop` 是**唯一**的来源
// （`struct T owned` 这个上下文关键字已经删掉，语法上不再有第二个写法）。
// 所以这一步不是「两种写法对齐」，而是「把唯一来源盖到结构体上」：漏了它，所有类型
// 都会被当成可复制，复制出来的两份各自认为自己拥有同一块资源，退出作用域时就是
// double free —— 而且编译期一句话都不会说。
//
// 必须跑在 specialize_generics 之前：泛型实例在 instantiate_struct 里复制模板的
// is_owned，标记晚一步，`Box<i32>` 这种实例就还是 Copy。
int mark_drop_impls_owned(ProgramNode *program) {
    for (ASTNode *node = program ? program->impls : NULL; node; node = node->next) {
        ImplNode *impl_node = (ImplNode *)node;
        if (!impl_node->trait_name) continue;
        // 跨模块导入的 trait 名带模块前缀（`__tap_module_0.Drop`），按裸名比较。
        if (strcmp(strip_module_prefix(impl_node->trait_name), "Drop") != 0) continue;

        StructNode *structure = tap_find_struct(program, impl_node->type_name);
        if (structure) {
            structure->is_owned = 1;
            continue;
        }
        // 枚举没有 owned 形态：降级出来的结构体按 tag 分支析构，走的是另一套代码路径，
        // 在这里标记不会生效。与其让 impl 变成一句空话，不如直接拦住。
        if (tap_find_enum(program, impl_node->type_name)) {
            report_error_at(impl_node->filename, impl_node->line, impl_node->column,
                            "impl Drop is not supported for enum '%s' yet",
                            strip_module_prefix(impl_node->type_name)); // 中文：枚举暂不支持 impl Drop
        }
        report_error_at(impl_node->filename, impl_node->line, impl_node->column,
                        "no type named '%s' for impl Drop",
                        strip_module_prefix(impl_node->type_name)); // 中文：impl Drop 的目标类型不存在
    }
    return 0;
}

static FunctionNode *specialize_call(GenericContext *context,
                                     FunctionCallNode *call,
                                     FunctionNode *template,
                                     const VarTypeNode *expected) {
    unsigned type_param_count = node_count(template->type_params);
    unsigned explicit_count = node_count(call->type_arguments);
    if (explicit_count > 0 && explicit_count != type_param_count) {
        generic_call_error(call,
            "generic function type argument count mismatch for '%s'", call->name);
    }
    if (node_count(call->arguments) != node_count(template->params)) {
        generic_call_error(call,
            "generic function argument count mismatch for '%s'", call->name);
    }

    TypeBinding *bindings = NULL;
    ASTNode *type_param = template->type_params;
    ASTNode *type_argument = call->type_arguments;
    while (type_param && type_argument) {
        if (!bind_type(&bindings, ((IdentifierNode *)type_param)->name,
                       (VarTypeNode *)type_argument)) {
            generic_call_error(call,
                "conflicting generic type arguments for '%s'", call->name);
        }
        type_param = type_param->next;
        type_argument = type_argument->next;
    }

    ASTNode *argument = call->arguments;
    ASTNode *parameter_type = template->param_types;
    while (argument && parameter_type) {
        VarTypeNode *actual = process_expression(context, argument, NULL);
        if (!actual || !unify_type(template, (VarTypeNode *)parameter_type,
                                   actual, &bindings, 0)) {
            free_ast((ASTNode *)actual);
            generic_call_error(call,
                "cannot infer compatible generic arguments for '%s'", call->name);
        }
        free_ast((ASTNode *)actual);
        argument = argument->next;
        parameter_type = parameter_type->next;
    }

    if (expected && template->return_type) {
        unify_type(template, template->return_type, expected, &bindings, 1);
    }

    for (ASTNode *node = template->type_params; node; node = node->next) {
        const char *name = ((IdentifierNode *)node)->name;
        if (!find_binding(bindings, name)) {
            generic_call_error(call,
                "cannot infer generic type parameter '%s'", name);
        }
    }

    // 类型实参推断完了，检查它们是否满足 `T: Trait` 这类约束。
    check_type_bounds(context, call, template, bindings);

    char *name = specialized_name(template, bindings);
    FunctionNode *specialized = tap_find_function(context->program, name);
    if (!specialized) {
        specialized = instantiate_function(template, bindings, name);
        materialize_function(context, specialized);
        add_function(context->program, specialized);
    }
    free(call->name);
    call->name = strdup(name);
    free(name);
    free_ast(call->type_arguments);
    call->type_arguments = NULL;
    free_bindings(bindings);
    return specialized;
}

// 返回模块内部函数名的最后一段，并忽略单态化后缀。
static int function_base_matches(const char *function_name, const char *method_name) {
    const char *base = strrchr(function_name, '.');
    base = base ? base + 1 : function_name;
    const char *suffix = strchr(base, '$');
    size_t length = suffix ? (size_t)(suffix - base) : strlen(base);
    return strlen(method_name) == length && strncmp(base, method_name, length) == 0;
}

// 方法接收者在类型推断里的「内核类型」：剥掉一层引用。
//
// 首参写成 `&T` / `&mut T` 时，接收者表达式本身是 `T`（调用点自动取地址），
// 直接拿 `&Vec<T>` 去 unify `Vec<i32>` 会卡在 is_pointer 上，T 就解不出来 ——
// 表现是「type has no method」。两边都剥一层再比，两种情况都能对上。
static const VarTypeNode *receiver_core_type(const VarTypeNode *type) {
    return (type && type->is_reference) ? type->element_type : type;
}

// 方法名：显式接收者时 `call->name` 就是方法名，否则是名字里点号后面那段。
// 不是方法调用（没有点、也没有 receiver）时返回 NULL。
static const char *method_call_name(const FunctionCallNode *call,
                                    const char *call_name) {
    return call->receiver ? call_name : NULL;
}

// 方法接收者的类型。显式 receiver 走正常的表达式推断（字段链、调用结果都行）；
// 老形态（接收者还写在调用名里）查这一层的符号表。返回的节点归调用方所有。
static VarTypeNode *method_receiver_type(GenericContext *context,
                                         FunctionCallNode *call,
                                         const char *call_name) {
    (void)call_name;
    if (!call->receiver) return NULL;
    return process_expression(context, call->receiver, NULL);
}

// 查找 receiver.method(...) 对应的泛型函数模板。
static FunctionNode *find_generic_method_template(
    GenericContext *context, const char *method_name,
    const VarTypeNode *receiver_type) {
    for (ASTNode *node = context->program->functions; node; node = node->next) {
        FunctionNode *function = (FunctionNode *)node;
        if (function->type_params && function->param_types &&
            function_base_matches(function->name, method_name)) {
            TypeBinding *bindings = NULL;
            int matches = unify_type(
                function, receiver_core_type((VarTypeNode *)function->param_types),
                receiver_core_type(receiver_type), &bindings, 0);
            free_bindings(bindings);
            if (matches) return function;
        }
    }
    return NULL;
}

// 根据结构体接收者和用户参数实例化泛型方法，调用名保留为 receiver.method。
static FunctionNode *specialize_method_call(
    GenericContext *context, FunctionCallNode *call,
    const VarTypeNode *expected) {
    const char *method_name = method_call_name(call, call->name);
    if (!method_name) return NULL;

    VarTypeNode *receiver_type = method_receiver_type(context, call, call->name);
    if (!receiver_type) return NULL;

    FunctionNode *template = find_generic_method_template(
        context, method_name, receiver_type);
    if (!template) {
        free_ast((ASTNode *)receiver_type);
        return NULL;
    }
    if (node_count(call->arguments) + 1 != node_count(template->params)) {
        generic_call_error(call,
            "generic method argument count mismatch for '%s'", method_name);
    }

    unsigned type_param_count = node_count(template->type_params);
    unsigned explicit_count = node_count(call->type_arguments);
    if (explicit_count > 0 && explicit_count != type_param_count) {
        generic_call_error(call,
            "generic function type argument count mismatch for '%s'", method_name);
    }

    TypeBinding *bindings = NULL;
    ASTNode *type_parameter = template->type_params;
    ASTNode *type_argument = call->type_arguments;
    while (type_parameter && type_argument) {
        if (!bind_type(&bindings, ((IdentifierNode *)type_parameter)->name,
                       (VarTypeNode *)type_argument)) {
            generic_call_error(call,
                "conflicting generic type arguments for '%s'", method_name);
        }
        type_parameter = type_parameter->next;
        type_argument = type_argument->next;
    }

    if (!unify_type(template, receiver_core_type((VarTypeNode *)template->param_types),
                    receiver_core_type(receiver_type), &bindings, 0)) {
        generic_call_error(call,
            "cannot infer compatible generic receiver for '%s'", method_name);
    }

    ASTNode *argument = call->arguments;
    ASTNode *parameter_type = template->param_types->next;
    while (argument && parameter_type) {
        VarTypeNode *actual = process_expression(context, argument, NULL);
        if (!actual || !unify_type(template, (VarTypeNode *)parameter_type,
                                   actual, &bindings, 0)) {
            free_ast((ASTNode *)actual);
            generic_call_error(call,
                "cannot infer compatible generic arguments for '%s'", method_name);
        }
        free_ast((ASTNode *)actual);
        argument = argument->next;
        parameter_type = parameter_type->next;
    }
    if (expected && template->return_type) {
        unify_type(template, template->return_type, expected, &bindings, 1);
    }
    for (ASTNode *node = template->type_params; node; node = node->next) {
        const char *name = ((IdentifierNode *)node)->name;
        if (!find_binding(bindings, name)) {
            generic_call_error(call,
                "cannot infer generic type parameter '%s'", name);
        }
    }

    // 方法形态 `list.get(0)` 和自由函数形态 `get(&list, 0)` 必须走同一套约束检查：
    // 少了这一步，`Vec<T>.get` 的 `T: Copy` 只在自由调用下生效，方法形态会把
    // owned 元素按值拷出来 —— 两份副本各自认为自己拥有同一块缓冲区，运行时
    // double free（examples/json_poc.tp 就是这么崩的）。
    check_type_bounds(context, call, template, bindings);

    char *name = specialized_name(template, bindings);
    FunctionNode *specialized = tap_find_function(context->program, name);
    if (!specialized) {
        specialized = instantiate_function(template, bindings, name);
        materialize_function(context, specialized);
        add_function(context->program, specialized);
    }
    free(name);
    free_ast(call->type_arguments);
    call->type_arguments = NULL;
    free_bindings(bindings);
    free_ast((ASTNode *)receiver_type);
    return specialized;
}

// 推断索引表达式最终元素的类型。
static VarTypeNode *index_type(GenericContext *context,
                               IndexExpressionNode *index) {
    VarTypeNode *container = process_expression(context, index->array, NULL);
    VarTypeNode *index_value = process_expression(context, index->index, NULL);
    free_ast((ASTNode *)index_value);
    if (!container ||
        (!container->is_array && !container->is_pointer && !container->is_slice)) {
        free_ast((ASTNode *)container);
        return NULL;
    }
    VarTypeNode *element = tap_type_clone(container->element_type);
    free_ast((ASTNode *)container);
    return element;
}

// 处理调用表达式中的嵌套泛型并返回具体返回类型。
// 查找 receiver.method(...) 对应的普通（非泛型）方法：首参类型和接收者一致的顶层函数。
//
// 少了这一步，非泛型方法调用会一路落到 process_call 末尾、被当成默认的 i32，
// 和 Codegen 侧推断出的真实类型对不上（例如 `let q = p.shift(4);` 之后的泛型调用）。
static FunctionNode *find_non_generic_method(
    GenericContext *context, FunctionCallNode *call) {
    const char *method_name = method_call_name(call, call->name);
    if (!method_name) return NULL;

    VarTypeNode *receiver_type = method_receiver_type(context, call, call->name);
    if (!receiver_type) return NULL;

    FunctionNode *result = NULL;
    for (ASTNode *node = context->program->functions; node; node = node->next) {
        FunctionNode *function = (FunctionNode *)node;
        if (function->type_params || !function->param_types) continue;
        if (!function_base_matches(function->name, method_name)) continue;
        // 首参通常写成 `&self`（类型是 `&Point`），而接收者表达式的类型是 `Point`：
        // 两边都剥一层引用再比，否则所有 `&self` 方法都匹配不上。
        if (tap_type_equal(receiver_core_type((VarTypeNode *)function->param_types),
                           receiver_core_type(receiver_type))) {
            result = function;
            break;
        }
    }
    free_ast((ASTNode *)receiver_type);
    return result;
}

// 泛型结构体字面量没写类型实参时，用字段值反推。
//
// `Box { value: 42 }` 里 `value` 的声明类型是 `T`、初始化表达式是 i32，unify 得到 T = i32；
// 结果写回 literal->type_arguments，和显式写 `Box<i32> { value: 42 }` 完全等价。
// 推不出来的类型参数不写 —— Codegen 会照常报「requires type arguments」。
static void infer_struct_literal_arguments(
    GenericContext *context, StructNode *struct_node, StructLiteralNode *literal) {
    TypeBinding *bindings = NULL;
    for (ASTNode *node = literal->fields; node; node = node->next) {
        StructInitFieldNode *field = (StructInitFieldNode *)node;
        StructFieldNode *definition = tap_find_struct_field(struct_node, field->name, NULL);
        if (!definition) continue;
        VarTypeNode *actual = process_expression(
            context, field->expression, definition->field_type);
        if (actual) {
            unify_type_params(struct_node->type_params, definition->field_type,
                              actual, &bindings, 0);
        }
        free_ast((ASTNode *)actual);
    }
    for (ASTNode *node = struct_node->type_params; node; node = node->next) {
        const char *name = ((IdentifierNode *)node)->name;
        TypeBinding *binding = find_binding(bindings, name);
        if (!binding) continue;
        add_struct_literal_type_argument(literal, tap_type_clone(binding->type));
    }
    free_bindings(bindings);
}

// 无目标类型时从元素反推数组类型（`[1, 2, 3]` → `[i32; 3]`）。
//
// 元素类型取第一个元素的完整类型，其余元素按它逐项处理 —— 结构体字面量、泛型调用这些
// 需要目标类型的东西就靠这一步拿到类型。空数组推不出来，返回 NULL。
static VarTypeNode *infer_array_literal_type(
    GenericContext *context, ArrayLiteralNode *array) {
    if (!array->elements) return NULL;

    VarTypeNode *element_type = process_expression(context, array->elements, NULL);
    if (!element_type) return NULL;

    for (ASTNode *element = array->elements->next; element; element = element->next) {
        VarTypeNode *ignored = process_expression(context, element, element_type);
        free_ast((ASTNode *)ignored);
    }
    // 长度和 Codegen 用同一套口径：`[v; N]` 取重复次数，其余取元素个数。
    uint64_t length = array->is_repeat ? array->repeat_count : array->count;
    return create_array_type(element_type, length);
}

// 给 `{}` 的一个实参包上「能交给 %s 的 String」。
//
//   String / c_string      直接用，不需要包装
//   标量（整数 / 浮点 / bool / char）   `as String`，Codegen 已有一整套 __tap_format_*
//   具名类型（struct / enum）          `to_string()`，也就是 Display
//
// 成功返回接管后的节点（调用方把它串进实参链表）；失败返回 NULL，error 里是诊断。
static ASTNode *wrap_print_argument(GenericContext *context, FunctionCallNode *call,
                                    ASTNode *argument,
                                    char *error, size_t error_size) {
    VarTypeNode *type = process_expression(context, argument, NULL);
    if (!type) {
        snprintf(error, error_size, "cannot infer the type of this `{}` argument");
        return NULL;
    }

    if (type->type == LITERAL_STRING || type->type == LITERAL_C_STRING) {
        free_ast((ASTNode *)type);
        return argument;
    }

    int is_record = (type->struct_name || type->enum_name) &&
        !type->is_reference && !type->is_pointer && !type->is_array &&
        !type->is_slice;
    if (is_record) {
        FunctionCallNode *display = create_function_call("to_string");
        display->receiver = argument;
        // filename 必须自己复制一份：free_ast 会释放 FunctionCallNode 的 filename，
        // 直接指向 print 调用的那份会造成二次释放，错误信息里的文件名变成乱码。
        display->filename = call->filename ? strdup(call->filename) : NULL;
        display->line = call->line;
        display->column = call->column;

        // 先试泛型模板（Vec<T>），再试已经脱糖好的具体方法（Point）。
        FunctionNode *method = specialize_method_call(context, display, NULL);
        if (!method) {
            method = find_non_generic_method(context, display);
        }
        if (!method) {
            char *described = describe_type(type);
            snprintf(error, error_size,
                     "type '%s' cannot be printed with `{}`: implement `Display` with "
                     "`fn to_string(&self): String`", described);
            free(described);
            display->receiver = NULL;
            free_ast((ASTNode *)display);
            free_ast((ASTNode *)type);
            return NULL;
        }
        free_ast((ASTNode *)type);
        return (ASTNode *)display;
    }

    // 指针 / 引用 / 数组 / 函数指针 / null 都没有文本表示，别让它们溜进 %s。
    if (type->is_pointer || type->is_reference || type->is_array ||
        type->is_slice || type->is_function_pointer || type->type_arguments ||
        type->type == LITERAL_NULL) {
        char *described = describe_type(type);
        snprintf(error, error_size,
                 "type '%s' has no text form; `{}` needs a value implementing `Display`",
                 described);
        free(described);
        free_ast((ASTNode *)type);
        return NULL;
    }

    // 剩下的都是标量：整数走 __tap_format_i64 / u64，浮点走 __tap_format_f64，
    // bool / char 各有专门实现，全部产出 String。
    CastNode *cast = create_cast(argument, create_var_type(LITERAL_STRING));
    cast->filename = call->filename ? strdup(call->filename) : NULL;
    cast->line = call->line;
    cast->column = call->column;
    free_ast((ASTNode *)type);
    return (ASTNode *)cast;
}

// `{}` 模板的调用点改写：把 `print("a {} b {}\n", x, y)` 改写成
// `print("a %s b %s\n", x as String, y.to_string())`（`format` 走同一条路）。
//
// 也支持隐式捕获：`print("{x} {y}\n")` 不带实参，`{x}` 在编译期从作用域里取同名变量。
// 位置槽 `{}` 和具名槽 `{name}` 可以混用 —— 位置槽按出现顺序消费实参，具名槽不占实参。
//
// 改写发生在单态化阶段（而不是 Codegen），理由和单参数 Display 一样：
// `impl Display for Vec<T>` 的 to_string 是泛型模板，必须有调用点才会被实例化。
#define MAX_PRINT_SLOTS 16

static void rewrite_print_braces(GenericContext *context, FunctionCallNode *call,
                                 LiteralNode *format,
                                 const char *function_name,
                                 const char *counterpart) {
    char *rewritten = NULL;
    size_t rewritten_length = 0;
    FormatBraceSlot slots[MAX_PRINT_SLOTS];
    char error[256];
    error[0] = '\0';

    int slot_count = format_rewrite_print_format(function_name, counterpart,
                                                 format->value.string_value,
                                                 format->string_length,
                                                 &rewritten, &rewritten_length,
                                                 slots, MAX_PRINT_SLOTS,
                                                 error, sizeof(error));
    if (slot_count < 0) {
        report_error_at(call->filename, call->line, call->column, "%s", error);
        return;
    }
    // 纯文本：既没有占位符也没有百分号，不需要重写，vfprintf 会原样输出。
    if (!rewritten) return;

    // 只有位置槽消费调用实参；具名槽的变量来自作用域。
    int positional_slots = 0;
    for (int slot = 0; slot < slot_count; slot++) {
        if (!slots[slot].is_named) positional_slots += 1;
    }
    int argument_count = 0;
    for (ASTNode *argument = format->base.next; argument; argument = argument->next) {
        argument_count += 1;
    }
    if (argument_count != positional_slots) {
        report_error_at(call->filename, call->line, call->column,
                        "%s template has %d `{}` placeholder(s) but %d argument(s) "
                        "were given", function_name, positional_slots, argument_count);
        free(rewritten);
        return;
    }

    // 按槽位顺序搭实参链表。成功路径上原来的节点被 cast / to_string 接管，不能 free。
    ASTNode *wrapped_head = NULL;
    ASTNode **tail = &wrapped_head;
    ASTNode *positional = format->base.next;
    for (int slot = 0; slot < slot_count; slot++) {
        ASTNode *argument = NULL;
        if (slots[slot].is_named) {
            if (!find_symbol(context, slots[slot].name)) {
                snprintf(error, sizeof(error),
                         "%s template refers to undeclared variable '%s'",
                         function_name, slots[slot].name);
                free_ast(wrapped_head);
                free_ast(positional);
                free(rewritten);
                report_error_at(call->filename, call->line, call->column, "%s", error);
                return;
            }
            IdentifierNode *identifier = create_identifier((char *)slots[slot].name);
            // loc.file 借用调用点的文件名：IdentifierNode 和这次调用同属一棵 AST，
            // 生命周期一致，不需要复制（free_ast 也不会释放 loc.file）。
            identifier->base.loc.file = call->filename;
            identifier->base.loc.line = (uint32_t)call->line;
            identifier->base.loc.column = (uint32_t)call->column;
            argument = (ASTNode *)identifier;
        } else {
            argument = positional;
            positional = positional->next;
            argument->next = NULL;
        }

        ASTNode *wrapped = wrap_print_argument(context, call, argument,
                                               error, sizeof(error));
        if (!wrapped) {
            free_ast(argument);
            free_ast(wrapped_head);
            free_ast(positional);
            free(rewritten);
            report_error_at(call->filename, call->line, call->column, "%s", error);
            return;
        }
        *tail = wrapped;
        tail = &wrapped->next;
    }

    LiteralNode *replacement = create_string_literal_bytes(rewritten, rewritten_length);
    replacement->base.next = wrapped_head;
    format->base.next = NULL;
    free_ast((ASTNode *)format);
    free(rewritten);
    call->arguments = (ASTNode *)replacement;
}

// 判断这个变参函数是不是「收 `{}` 模板」的那两个内置函数，是的话返回它的裸名。
//
// 必须连源文件一起核对：用户可以在自己的模块里定义同名的 print / format，那种不能被改写
// （改写了会按 `%s` 消费实参，和用户自己的实现冲突）。函数名可能是模块私有改名后的形态
// （`__tap_module_0.format`），所以只比较最后一段。
static const char *brace_template_function(FunctionNode *function) {
    if (!function || !function->is_variadic) return NULL;
    if (!function->filename || !function->name) return NULL;

    const char *leaf = strrchr(function->name, '.');
    leaf = leaf ? leaf + 1 : function->name;

    const char *slash = strrchr(function->filename, '/');
    const char *backslash = strrchr(function->filename, '\\');
    if (backslash && (!slash || backslash > slash)) slash = backslash;
    const char *base = slash ? slash + 1 : function->filename;

    if (strcmp(leaf, "print") == 0 && strcmp(base, "prelude.tp") == 0) return "print";
    if (strcmp(leaf, "format") == 0 && strcmp(base, "io.tp") == 0) return "format";
    return NULL;
}

// `print` / `format` 的调用点改写。三条路径：
//
//   首参是字符串字面量   -> `{}` 语义；`%` 一律当普通字符转义，C 转换符报错（归 printf）
//   print 单参非字面量   -> `print(value)`，等价 `print("{}", value)` 的简写
//   其余                 -> 报错：模板必须是字面量，运行时拼出来的串看不到 `{}`
//
// format 没有单参便利那条路：它的返回值就是 String，`format(x)` 不如直接 `x.to_string()`，
// 而且容易和「模板」混淆，所以强制要求字面量模板。
//
// 这里不保留 C 风格回退：全仓（std / examples / tests）的 C 风格输出已经全部改用
// printf / sprintf，print 与 format 只认 `{}`。
static void rewrite_print_display(GenericContext *context, FunctionCallNode *call,
                                  const char *function_name,
                                  const char *counterpart) {
    // 同一个调用节点可能被走两遍：外层 print 的 wrap_print_argument 会为了推实参类型
    // 先 process_expression 一遍，process_call 主体又遍历一遍实参。改写是一次性的
    // （模板已变成 `%s`），第二遍必须直接跳过，否则会把 `%s` 当成用户写的 C 转换符报错。
    if (call->template_rewritten) return;
    call->template_rewritten = 1;

    if (!call->arguments) return;

    // 首参是字符串字面量：交给花括号重写器，它会同时处理 `%` 与 `{}`。
    if (call->arguments->type == NODE_LITERAL &&
        ((LiteralNode *)call->arguments)->literal_type == LITERAL_STRING) {
        rewrite_print_braces(context, call, (LiteralNode *)call->arguments,
                             function_name, counterpart);
        return;
    }

    // 下面只剩「首参不是字符串字面量」的情况：只有 print 的单参形态有自动转换的便利。
    if (strcmp(function_name, "print") != 0 || call->arguments->next) {
        report_error_at(call->filename, call->line, call->column,
                        "%s requires a literal template string; a template built at "
                        "runtime cannot be checked for `{}` — use %s instead",
                        function_name, counterpart);
        return;
    }

    VarTypeNode *argument_type = process_expression(context, call->arguments, NULL);
    int is_record = argument_type &&
        (argument_type->struct_name || argument_type->enum_name) &&
        !argument_type->is_reference && !argument_type->is_pointer &&
        !argument_type->is_slice;
    if (!is_record) {
        free_ast((ASTNode *)argument_type);
        return;
    }

    FunctionCallNode *display = create_function_call("to_string");
    display->receiver = call->arguments;
    // filename 必须自己复制一份：free_ast 会释放 FunctionCallNode 的 filename，
    // 直接指向 print 调用的那份会造成二次释放，错误信息里的文件名变成乱码。
    display->filename = call->filename ? strdup(call->filename) : NULL;
    display->line = call->line;
    display->column = call->column;

    // 先试泛型模板（Vec<T>），再试已经脱糖好的具体方法（Point）。
    FunctionNode *method = specialize_method_call(context, display, NULL);
    if (!method) {
        method = find_non_generic_method(context, display);
    }
    if (!method) {
        // 没实现 Display：把原始调用留给 Codegen，由它报「该类型不能直接打印」。
        display->receiver = NULL;
        free_ast((ASTNode *)display);
        free_ast((ASTNode *)argument_type);
        return;
    }

    LiteralNode *format = create_string_literal_bytes("%s", 2);
    format->base.next = (ASTNode *)display;
    call->arguments = (ASTNode *)format;
    free_ast((ASTNode *)argument_type);
}

// 指针内建值方法名单：名单与 codegen_expr.c 的 pointer_builtin_method_kind 保持一致。
static int is_pointer_builtin_value_method(const char *name) {
    return strcmp(name, "read_volatile") == 0 ||
           strcmp(name, "atomic_load") == 0 ||
           strcmp(name, "atomic_fetch_add") == 0 ||
           strcmp(name, "atomic_fetch_sub") == 0 ||
           strcmp(name, "atomic_fetch_and") == 0 ||
           strcmp(name, "atomic_fetch_or") == 0 ||
           strcmp(name, "atomic_fetch_xor") == 0 ||
           strcmp(name, "atomic_exchange") == 0 ||
           strcmp(name, "atomic_compare_exchange") == 0;
}

// 拆 `Type.method` / `mod.Type.method` 调用名：类型限定里的模块前缀（含结尾 '.'）、
// 类型名段、方法名。没有点号或某段为空返回 0。
static int split_associated_call_name(const char *name,
                                      const char **qualifier,
                                      size_t *qualifier_length,
                                      const char **type_name,
                                      size_t *type_length,
                                      const char **method_name,
                                      size_t *method_length) {
    if (!name) return 0;
    const char *last_dot = strrchr(name, '.');
    if (!last_dot || last_dot == name || !last_dot[1]) return 0;
    const char *type_begin = name;
    for (const char *p = name; p < last_dot; p++) {
        if (*p == '.') type_begin = p + 1;
    }
    if (type_begin >= last_dot) return 0;
    *qualifier = name;
    *qualifier_length = (size_t)(type_begin - name);
    *type_name = type_begin;
    *type_length = (size_t)(last_dot - type_begin);
    *method_name = last_dot + 1;
    *method_length = strlen(last_dot + 1);
    return 1;
}

// 关联函数在**这个调用点**是否可见：和 Codegen 的 method_visible_at 同一套规则
// （impl 方法脱糖成顶层函数，不走模块导出表，pub 只能在这里自己核对）。
static int associated_visible_at(const FunctionNode *function,
                                 const FunctionCallNode *call) {
    if (!function || !call) return 1;
    if (function->is_pub) return 1;
    if (!function->filename || !call->filename) return 1;
    return strcmp(function->filename, call->filename) == 0;
}

// 这个函数是不是某个 impl 块里定义的方法（含关联函数）。
//
// 只看名字里的 `$类型` 形状不够：泛型自由函数实例化后也叫 `name$类型实参`
// （`identity$Point`），会和 `方法名$目标类型` 撞形状。impl 表里有引用才算数。
static int function_belongs_to_impl(ProgramNode *program,
                                    const FunctionNode *function) {
    for (ASTNode *node = program ? program->impls : NULL; node; node = node->next) {
        ImplNode *impl_node = (ImplNode *)node;
        for (ImplMethodLink *link = impl_node->methods; link; link = link->next) {
            if (link->function == function) return 1;
        }
    }
    return 0;
}

// 找 `Type.method(...)` 对应的关联函数：impl 里没有 self 的函数，脱糖名为
// `method$Type`（泛型 impl 的模板再带 type_params）。
//
// 带 self 的实例方法不在此列；类型限定既可能是裸类型名（`Point.origin`），也可能是
// 模块限定后的类型段（`__tap_module_0.Vec.new`）。函数名和调用名的模块前缀必须一致，
// 免得两个模块里的同名类型的关联函数互相串台。
static FunctionNode *find_associated_function_symbol(
    GenericContext *context, const FunctionCallNode *call, int include_private) {
    if (!context || !context->program || call->receiver) return NULL;
    const char *qualifier = NULL;
    const char *type_name = NULL;
    const char *method_name = NULL;
    size_t qualifier_length = 0;
    size_t type_length = 0;
    size_t method_length = 0;
    if (!split_associated_call_name(call->name, &qualifier, &qualifier_length,
                                    &type_name, &type_length,
                                    &method_name, &method_length)) {
        return NULL;
    }

    unsigned argument_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        argument_count++;
    }
    FunctionNode *generic_fallback = NULL;
    for (ASTNode *node = context->program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        if (!function->name) continue;
        if (!function_belongs_to_impl(context->program, function)) continue;
        if (!include_private && !associated_visible_at(function, call)) continue;
        // 带 self 的是实例方法，不能按无接收者的关联函数调用。
        if (function->params &&
            strcmp(((IdentifierNode *)function->params)->name, "self") == 0) {
            continue;
        }
        const char *dot = strrchr(function->name, '.');
        size_t name_qualifier_length = dot ? (size_t)(dot + 1 - function->name) : 0;
        if (name_qualifier_length != qualifier_length) continue;
        if (qualifier_length > 0 &&
            strncmp(function->name, qualifier, qualifier_length) != 0) {
            continue;
        }
        const char *base = dot ? dot + 1 : function->name;
        if (strncmp(base, method_name, method_length) != 0 ||
            base[method_length] != '$') {
            continue;
        }
        const char *impl_type = base + method_length + 1;
        if (strncmp(impl_type, type_name, type_length) != 0) continue;
        // 模板名 / 非泛型关联函数名都以类型名结尾：带 `$` 后缀的是已经单态化的实例。
        if (impl_type[type_length] != '\0') continue;

        unsigned parameter_count = 0;
        for (ASTNode *parameter = function->param_types; parameter;
             parameter = parameter->next) {
            parameter_count++;
        }
        if (function->type_params) {
            // 泛型模板的实参/实参个数在特化时核对，先记下来。
            if (!generic_fallback) generic_fallback = function;
            continue;
        }
        if (parameter_count == argument_count) return function;
    }
    return generic_fallback;
}

// 特化泛型关联函数调用（`Vec.new<i64>()` / `let v: Vec<i64> = Vec.new()`）：
// 绑定逻辑和自由泛型函数的 specialize_call 同一套，只是没有接收者，实参从第一个
// 形参开始对。调用名改写成单态化后的真实函数名（`__tap_module_0.new$Vec$i64`），
// Codegen 直接按名字就能找到。
static FunctionNode *specialize_associated_call(GenericContext *context,
                                                FunctionCallNode *call,
                                                FunctionNode *template,
                                                const VarTypeNode *expected) {
    const char *display = tap_strip_module_prefix(call->name);
    unsigned type_param_count = node_count(template->type_params);
    if (call->type_arguments && call->enum_type_arguments) {
        generic_call_error(call,
            "cannot specify generic type arguments on both the type and function '%s'",
            display);
    }
    // 显式类型实参两种写法：
    //   * `Vec.new<i64>()` → call->type_arguments
    //   * `Vec<i64>.new()` → Parser 把它存进 call->enum_type_arguments（原本给
    //     `Enum<T>.Variant` 用），这里按 impl 类型实参消费，不能静默丢掉。
    ASTNode *explicit_arguments = call->enum_type_arguments
        ? call->enum_type_arguments : call->type_arguments;
    unsigned explicit_count = node_count(explicit_arguments);
    if (explicit_count > 0 && explicit_count != type_param_count) {
        generic_call_error(call,
            "generic function type argument count mismatch for '%s'", display);
    }
    unsigned argument_count = 0;
    for (ASTNode *argument = call->arguments; argument; argument = argument->next) {
        argument_count++;
    }
    unsigned parameter_count = 0;
    for (ASTNode *parameter = template->param_types; parameter;
         parameter = parameter->next) {
        parameter_count++;
    }
    if (argument_count != parameter_count) {
        generic_call_error(call,
            "generic function argument count mismatch for '%s'", display);
    }

    TypeBinding *bindings = NULL;
    ASTNode *type_param = template->type_params;
    ASTNode *type_argument = explicit_arguments;
    while (type_param && type_argument) {
        if (!bind_type(&bindings, ((IdentifierNode *)type_param)->name,
                       (VarTypeNode *)type_argument)) {
            generic_call_error(call,
                "conflicting generic type arguments for '%s'", display);
        }
        type_param = type_param->next;
        type_argument = type_argument->next;
    }

    ASTNode *argument = call->arguments;
    ASTNode *parameter_type = template->param_types;
    while (argument && parameter_type) {
        VarTypeNode *actual = process_expression(context, argument, NULL);
        if (!actual || !unify_type(template, (VarTypeNode *)parameter_type,
                                   actual, &bindings, 0)) {
            free_ast((ASTNode *)actual);
            generic_call_error(call,
                "cannot infer compatible generic arguments for '%s'", display);
        }
        free_ast((ASTNode *)actual);
        argument = argument->next;
        parameter_type = parameter_type->next;
    }

    if (expected && template->return_type) {
        unify_type(template, template->return_type, expected, &bindings, 1);
    }
    for (ASTNode *node = template->type_params; node; node = node->next) {
        const char *name = ((IdentifierNode *)node)->name;
        if (!find_binding(bindings, name)) {
            generic_call_error(call,
                "cannot infer generic type parameter '%s'", name);
        }
    }
    check_type_bounds(context, call, template, bindings);

    char *name = specialized_name(template, bindings);
    FunctionNode *specialized = tap_find_function(context->program, name);
    if (!specialized) {
        specialized = instantiate_function(template, bindings, name);
        materialize_function(context, specialized);
        add_function(context->program, specialized);
    }
    free(call->name);
    call->name = strdup(name);
    free(name);
    free_ast(call->type_arguments);
    call->type_arguments = NULL;
    free_ast(call->enum_type_arguments);
    call->enum_type_arguments = NULL;
    free_bindings(bindings);
    return specialized;
}

// 关联函数调用没命中时给出可读诊断：
//   * 存在同名的私有关联函数 → 提示加 pub（和实例方法的私有诊断口径一致）；
//   * 类型是结构体但确实没有这个关联函数 → 「类型没有关联函数」，别让调用一路落到
//     Codegen 变成含糊的 struct expression type mismatch。
// 枚举的 `E.Variant(...)` 构造不在这里报：类型名在 tap_find_struct 里查不到。
static void report_unresolved_associated(GenericContext *context,
                                         const FunctionCallNode *call) {
    const char *qualifier = NULL;
    const char *type_name = NULL;
    const char *method_name = NULL;
    size_t qualifier_length = 0;
    size_t type_length = 0;
    size_t method_length = 0;
    if (!split_associated_call_name(call->name, &qualifier, &qualifier_length,
                                    &type_name, &type_length,
                                    &method_name, &method_length)) {
        return;
    }
    FunctionNode *hidden = find_associated_function_symbol(context, call, 1);
    if (hidden) {
        report_error_at(call->filename, call->line, call->column,
                        "associated function '%.*s' of type '%.*s' is private; "
                        "add 'pub' to its declaration",
                        (int)method_length, method_name,
                        (int)type_length, type_name);
    }

    // 完整类型符号 = 调用名去掉最后一段（`__tap_module_0.Vec` / `Point`）。
    size_t full_length = (size_t)(type_name - call->name) + type_length;
    char *full_name = (char *)malloc(full_length + 1);
    if (!full_name) return;
    memcpy(full_name, call->name, full_length);
    full_name[full_length] = '\0';
    // 预置的枚举类型（Result / Option）也在 program->structs 里登记了一份壳，
    // 必须把枚举排除掉，否则 `Result.Ok(x)` 这类变体构造会被误报成缺少关联函数。
    int is_struct = tap_find_struct(context->program, full_name) != NULL &&
                    tap_find_enum(context->program, full_name) == NULL;
    free(full_name);
    if (is_struct) {
        report_error_at(call->filename, call->line, call->column,
                        "type '%.*s' has no associated function '%.*s'",
                        (int)type_length, type_name,
                        (int)method_length, method_name);
    }
}

static VarTypeNode *process_call(GenericContext *context,
                                 FunctionCallNode *call,
                                 const VarTypeNode *expected) {
    // 有接收者就是方法调用，不能按名字去查自由函数：方法实现和同名的模板可能共用一个
    // 基础名，按名字查到模板会拿用户实参去推 T（`push(&mut Vec<T>, T)` 的 T 就推错了）。
    FunctionNode *function =
        call->receiver ? NULL : tap_find_function(context->program, call->name);
    // print(value) / format("{}", value) 在单态化阶段改写成 `%s` 形态，这样泛型容器
    // （Vec<T>）的 to_string 模板也能被实例化。
    if (function && !call->receiver) {
        const char *brace_function = brace_template_function(function);
        if (brace_function) {
            rewrite_print_display(context, call, brace_function,
                                  strcmp(brace_function, "format") == 0
                                      ? "sprintf" : "printf");
        }
    }
    if (function && function->type_params) {
        function = specialize_call(context, call, function, expected);
        return tap_type_clone(function->return_type);
    }
    if (!function) {
        function = specialize_method_call(context, call, expected);
        if (function) return tap_type_clone(function->return_type);
        function = find_non_generic_method(context, call);
        if (!function) {
            FunctionNode *associated =
                find_associated_function_symbol(context, call, 0);
            if (associated && associated->type_params) {
                function = specialize_associated_call(context, call, associated, expected);
                return tap_type_clone(function->return_type);
            }
            if (associated) {
                // 非泛型关联函数（`Counter.zero()` → `zero$Counter`）：把调用名改成
                // 脱糖后的真实函数名，实参处理和返回类型推断走普通函数路径。
                if (call->enum_type_arguments) {
                    generic_call_error(call,
                        "associated function '%s' is not generic",
                        tap_strip_module_prefix(call->name));
                }
                free(call->name);
                call->name = strdup(associated->name);
                function = associated;
            } else if (!call->receiver) {
                report_unresolved_associated(context, call);
            }
        }
    }
    if (call->type_arguments) {
        // `a < b > (c)` 的 token 序列和泛型调用 `a<b>(c)` 相同，会被 Parser 的前瞻
        // 解析成调用；如果被调名其实是变量（不是函数），补一句提示告诉用户加括号。
        int is_value = !call->receiver && !function &&
                       find_symbol(context, call->name) != NULL;
        if (!is_value && !call->receiver && !function && context->program) {
            for (ASTNode *node = context->program->constants; node;
                 node = node->next) {
                VarDeclNode *declaration = (VarDeclNode *)node;
                if (declaration->name &&
                    strcmp(declaration->name, call->name) == 0) {
                    is_value = 1;
                    break;
                }
            }
        }
        if (is_value) {
            generic_call_error(call,
                "function '%s' is not generic; if this was a comparison, "
                "write `(a < b) > (c)` with parentheses",
                call->name);
        }
        generic_call_error(call, "function '%s' is not generic", call->name);
    }

    unsigned index = 0;
    for (ASTNode *argument = call->arguments; argument;
         argument = argument->next, index++) {
        VarTypeNode *ignored = process_expression(
            context, argument, function_param_type(function, index));
        free_ast((ASTNode *)ignored);
    }
    if (function && function->return_type) return tap_type_clone(function->return_type);
    // 切片内建方法 `s.len()`：返回 uint（和 codegen 的推断保持一致）。
    if (call->receiver && strcmp(call->name, "len") == 0) {
        VarTypeNode *receiver_type = process_expression(context, call->receiver, NULL);
        int is_slice = receiver_type && receiver_type->is_slice;
        free_ast((ASTNode *)receiver_type);
        if (is_slice) return create_var_type(LITERAL_UINT);
    }
    // 切片内建方法 `s.slice(start, end)`：返回与接收者同可变性的切片。
    if (call->receiver && strcmp(call->name, "slice") == 0) {
        VarTypeNode *receiver_type = process_expression(context, call->receiver, NULL);
        if (receiver_type && receiver_type->is_slice) return receiver_type;
        free_ast((ASTNode *)receiver_type);
    }
    // 内建字符串方法的返回类型来自 string_methods.c 的同一张表：内部名（`"abc".trim()`
    // 由 Parser 降级的形态）和显式接收者（`s.trim()`）两种写法都要认。
    const StringMethodSpec *string_method = string_method_find_internal(call->name);
    if (!string_method && call->receiver) {
        string_method = string_method_find(call->name);
    }
    if (string_method) {
        // `as_bytes` 的返回类型是 `&[u8]`，表里存的是元素类型占位。
        if (string_method_returns_slice(string_method->kind)) {
            return create_slice_reference_type(
                create_var_type(LITERAL_U8), 0);
        }
        return create_var_type(string_method->return_type);
    }
    // 指针内建方法（read_volatile / atomic_*）：返回类型是接收者 *T 的元素类型。
    if (call->receiver && is_pointer_builtin_value_method(call->name)) {
        VarTypeNode *receiver_type =
            process_expression(context, call->receiver, NULL);
        if (receiver_type && receiver_type->is_pointer &&
            receiver_type->element_type) {
            VarTypeNode *result = tap_type_clone(receiver_type->element_type);
            free_ast((ASTNode *)receiver_type);
            return result;
        }
        free_ast((ASTNode *)receiver_type);
    }
    return expected ? tap_type_clone(expected) : create_var_type(LITERAL_I32);
}

// 递归处理表达式，完成泛型调用改写并推断结果类型。
//
// **注意：这里和 Codegen 的 `expression_type` / `infer_expression_var_type` 是两份并行的
// 推断实现。** 单态化按这里的结论挑实例，Codegen 按那边的结论生成代码 —— 同一个表达式
// 两边必须给出一致的类型，否则**不报错，而是静默选错单态化实例**（2026-10-11 修过一次：
// 非泛型方法调用在这边落到默认 i32，那边推出来是真实的 Point，于是 `identity(q)` 被单态化
// 成 i32 版本）。改动任一侧的覆盖范围时，务必同步另一侧。
static VarTypeNode *process_expression(GenericContext *context,
                                       ASTNode *expression,
                                       const VarTypeNode *expected) {
    if (!expression) return NULL;
    switch (expression->type) {
        case NODE_LITERAL:
            // null 没有独立类型，推断不出来 —— 由 Codegen 按目标类型处理。
            if (((LiteralNode *)expression)->literal_type == LITERAL_NULL) return NULL;
            return create_var_type(((LiteralNode *)expression)->literal_type);
        case NODE_IDENTIFIER:
            return identifier_type(
                context, ((IdentifierNode *)expression)->name);
        case NODE_FUNCTION_CALL:
            return process_call(
                context, (FunctionCallNode *)expression, expected);
        case NODE_INDEX_EXPRESSION:
            return index_type(context, (IndexExpressionNode *)expression);
        case NODE_FIELD_ACCESS: {
            // `接收者.字段`：先推接收者的类型，再按名字查字段。
            //
            // 注意 `struct_name` 和 `enum_name` 都要看：`parse_type` 把具名类型建成
            // `create_enum_type`（名字放 enum_name），要等 Sema 或者后续推断才填
            // struct_name。只看 struct_name 会让「参数是 `&mut Buf`，取 `buf.data`」
            // 这类最常见的写法推不出字段类型（历史上走字符串拆分那条路是两者都看的）。
            FieldAccessNode *access = (FieldAccessNode *)expression;
            VarTypeNode *object_type = process_expression(
                context, access->object, NULL);
            VarTypeNode *result = NULL;
            if (object_type) {
                const char *type_name = object_type->struct_name
                    ? object_type->struct_name
                    : object_type->enum_name;
                StructNode *struct_node = type_name
                    ? tap_find_struct(context->program, type_name)
                    : NULL;
                StructFieldNode *field = struct_node
                    ? tap_find_struct_field(struct_node, access->field, NULL)
                    : NULL;
                if (field) result = tap_type_clone(field->field_type);
            }
            free_ast((ASTNode *)object_type);
            return result;
        }
        case NODE_TRY: {
        // 内层按它自己的签名推断，不要把 `?` 的目标类型传下去：内层是 Result<T, String>，
            // 而目标类型是 T，硬统一会失败。
            VarTypeNode *inner = process_expression(
                context, ((TryNode *)expression)->inner, NULL);
            free_ast((ASTNode *)inner);
            return expected ? tap_type_clone(expected) : NULL;
        }
        case NODE_MATCH_STATEMENT: {
            // match 作表达式：分支值里的泛型调用要在这里特化。
            MatchStatementNode *node = (MatchStatementNode *)expression;
            VarTypeNode *matched = process_expression(
                context, node->expression, NULL);
            for (ASTNode *arm = node->arms; arm; arm = arm->next) {
                MatchArmNode *arm_node = (MatchArmNode *)arm;
                // 和语句形式一样：**先**登记载荷绑定，分支值里才能解析出接收者类型。
                bind_match_payloads(context, matched, arm_node);
                VarTypeNode *arm_value = process_expression(
                    context, arm_node->value, NULL);
                free_ast((ASTNode *)arm_value);
                // 表达式形式的块分支（`{ ...; return v; }`）：块内同样可能有泛型调用。
                if (arm_node->body) {
                    process_statements(context, arm_node->body, NULL);
                }
            }
            free_ast((ASTNode *)matched);
            return expected ? tap_type_clone(expected) : NULL;
        }
        case NODE_REFERENCE: {
            VarTypeNode *target = process_expression(
                context, ((ReferenceNode *)expression)->target, NULL);
            if (!target) return NULL;
            // 和 Codegen 的 infer_reference_type 保持一致：`&x` 的类型是 `&T` 而不是
            // `*T`。以前这里返回裸指针，导致 `&arr` 传给泛型 `&[T]` 参数时对不上。
            return create_reference_type(
                target, ((ReferenceNode *)expression)->is_mutable);
        }
        case NODE_DEREFERENCE: {
            // `*p` 的类型是 p 的元素类型。
            VarTypeNode *pointer = process_expression(
                context, ((DereferenceNode *)expression)->operand, NULL);
            if (!pointer || !pointer->is_pointer || !pointer->element_type) {
                free_ast((ASTNode *)pointer);
                return NULL;
            }
            VarTypeNode *element = tap_type_clone(pointer->element_type);
            free_ast((ASTNode *)pointer);
            return element;
        }
        case NODE_SIZEOF:
        case NODE_ALIGNOF:
        case NODE_OFFSETOF:
            return create_var_type(LITERAL_UINT);
        case NODE_CAST: {
            CastNode *cast = (CastNode *)expression;
            VarTypeNode *inner = process_expression(context, cast->expression, NULL);
            free_ast((ASTNode *)inner);
            return cast->target_type ? tap_type_clone(cast->target_type) : NULL;
        }
        case NODE_BINARY_OP: {
            BinaryOpNode *binary = (BinaryOpNode *)expression;
            VarTypeNode *left = process_expression(context, binary->left, NULL);
            VarTypeNode *right = process_expression(context, binary->right, NULL);
            if (binary->op_type >= OP_EQUAL &&
                binary->op_type <= OP_GREATER_THAN_OR_EQUAL) {
                free_ast((ASTNode *)right);
                free_ast((ASTNode *)left);
                return create_var_type(LITERAL_BOOL);
            }
            int left_pointer = left && left->is_pointer && !left->is_reference &&
                               !left->is_function_pointer && left->element_type;
            int right_pointer = right && right->is_pointer && !right->is_reference &&
                                !right->is_function_pointer && right->element_type;
            if (binary->op_type == OP_ADD || binary->op_type == OP_SUBTRACT) {
                if (binary->op_type == OP_ADD) {
                    if (left_pointer && right && !right_pointer &&
                        is_integer_type(right->type)) {
                        free_ast((ASTNode *)right);
                        return left;
                    }
                    if (right_pointer && left && !left_pointer &&
                        is_integer_type(left->type)) {
                        free_ast((ASTNode *)left);
                        return right;
                    }
                } else {
                    if (left_pointer && right && !right_pointer &&
                        is_integer_type(right->type)) {
                        free_ast((ASTNode *)right);
                        return left;
                    }
                    if (left_pointer && right_pointer) {
                        free_ast((ASTNode *)left);
                        free_ast((ASTNode *)right);
                        return create_var_type(LITERAL_I64);
                    }
                }
            }
            free_ast((ASTNode *)right);
            return left;
        }
        case NODE_ARRAY_LITERAL: {
            ArrayLiteralNode *array = (ArrayLiteralNode *)expression;
            // 有目标类型时按元素类型逐项处理；没有就从元素反推（`[1, 2, 3]` → [i32; 3]）。
            if (expected) {
                for (ASTNode *element = array->elements; element;
                     element = element->next) {
                    VarTypeNode *ignored = process_expression(
                        context, element, expected->element_type);
                    free_ast((ASTNode *)ignored);
                }
                return tap_type_clone(expected);
            }
            return infer_array_literal_type(context, array);
        }
        case NODE_STRUCT_LITERAL: {
            StructLiteralNode *literal = (StructLiteralNode *)expression;
            StructNode *struct_node = tap_find_struct(
                context->program, literal->struct_name);
            for (ASTNode *node = literal->fields; node; node = node->next) {
                StructInitFieldNode *field = (StructInitFieldNode *)node;
                StructFieldNode *definition = tap_find_struct_field(struct_node, field->name, NULL);
                VarTypeNode *ignored = process_expression(
                    context, field->expression,
                    definition ? definition->field_type : NULL);
                free_ast((ASTNode *)ignored);
            }
            // 泛型结构体没写类型实参时从字段值反推（`Box { value: 42 }` → Box<i32>），
            // 写回 literal->type_arguments，后面的物化阶段就能按实例化后的类型改名。
            if (struct_node && struct_node->type_params && !literal->type_arguments) {
                infer_struct_literal_arguments(context, struct_node, literal);
            }
            VarTypeNode *type = create_struct_type(literal->struct_name);
            for (ASTNode *argument = literal->type_arguments; argument;
                 argument = argument->next) {
                add_var_type_argument(type, tap_type_clone((VarTypeNode *)argument));
            }
            return type;
        }
        default:
            return expected ? tap_type_clone(expected) : NULL;
    }
}

// 处理语句链中的泛型调用并维护局部类型环境。
// 按名字在枚举里找成员。
static EnumVariantNode *find_variant(EnumNode *enum_node, const char *name) {
    for (ASTNode *node = enum_node ? enum_node->variants : NULL;
         node; node = node->next) {
        if (strcmp(((EnumVariantNode *)node)->name, name) == 0) {
            return (EnumVariantNode *)node;
        }
    }
    return NULL;
}

// 按下标取结构体字段。
static StructFieldNode *struct_field_at(StructNode *structure, unsigned index) {
    unsigned current = 0;
    for (ASTNode *node = structure ? structure->fields : NULL;
         node; node = node->next, current++) {
        if (current == index) return (StructFieldNode *)node;
    }
    return NULL;
}

// 把 match 分支的载荷绑定（`Holder.Item(inner)` 里的 inner）登记进类型环境。
//
// 不登记的话，分支体里的 `inner.len()` 找不到接收者类型，泛型方法 `len` 不会被特化，
// Codegen 的 find_method_function 就匹配不上，最后误报成
// 「method 'len' is only available on String values」。
//
// 载荷类型取自**降级后的内部结构体**：变体首个载荷字段的下标是 variant->field_index，
// 第 offset 个绑定对应 field_index + offset（和 Codegen 的绑定逻辑一致）。
//
// 这里拿到的是**尚未 materialize** 的字段类型（process_statements 跑在 specialize_generics
// 的第一阶段，结构体字段要到第二阶段才 materialize）。这是可行的：函数参数走的是同一条
// 路——process_function 登记的也是未 materialize 的 param_types，而
// `fn f(v: Vec<i32>) { v.len(); }` 一直是正常的。
static void bind_match_payloads(
    GenericContext *context, const VarTypeNode *matched, MatchArmNode *arm) {
    if (!matched) return;
    if (!arm->variant_name || !arm->bindings) return; // 通配分支没有绑定

    // 被匹配值的类型有两种记法：泛型阶段按**枚举**名记（`enum_name = "Holder"`），
    // Codegen 阶段按**降级后的结构体**名记（`struct_name`）。两种都要认，否则
    // 这里会静默 return，绑定登记不上，症状和没修一样。
    EnumNode *enum_node = NULL;
    StructNode *structure = NULL;
    if (matched->enum_name) {
        enum_node = tap_find_enum(context->program, matched->enum_name);
        structure = tap_find_struct(context->program, matched->enum_name);
    } else if (matched->struct_name) {
        structure = tap_find_struct(context->program, matched->struct_name);
        if (structure && structure->is_tagged_enum) {
            const char *enum_name = structure->tagged_enum_name
                ? structure->tagged_enum_name : structure->name;
            enum_node = tap_find_enum(context->program, enum_name);
        }
    }
    if (!enum_node || !structure) return;

    EnumVariantNode *variant = find_variant(enum_node, arm->variant_name);
    if (!variant) return;

    // 泛型枚举（`Result<Vec<i32>, String>`）的载荷字段类型是**类型参数**（`T`/`E`），
    // 直接登记进去等于登记了个 `T`，分支体里照样解析不出接收者类型。必须按被匹配值的
    // 类型实参替换成具体类型。非泛型枚举时 bindings 为空，substitute_type 就是 clone。
    TypeBinding *type_bindings = NULL;
    ASTNode *parameter = enum_node->type_params;
    ASTNode *argument = matched->type_arguments;
    while (parameter && argument) {
        bind_type(&type_bindings, ((IdentifierNode *)parameter)->name,
                  (VarTypeNode *)argument);
        parameter = parameter->next;
        argument = argument->next;
    }
    FunctionNode substitution_scope = {0};
    substitution_scope.type_params = enum_node->type_params;

    unsigned offset = 0;
    for (ASTNode *binding = arm->bindings; binding; binding = binding->next, offset++) {
        StructFieldNode *field =
            struct_field_at(structure, variant->field_index + offset);
        if (!field) break;
        VarTypeNode *payload_type = substitute_type(
            &substitution_scope, field->field_type, type_bindings);
        add_symbol(context, ((IdentifierNode *)binding)->name, payload_type);
        free_ast((ASTNode *)payload_type);
    }
    free_bindings(type_bindings);
}

static void process_statements(GenericContext *context, ASTNode *statement,
                               const VarTypeNode *return_type) {
    for (; statement; statement = statement->next) {
        switch (statement->type) {
            case NODE_VAR_DECL: {
                VarDeclNode *declaration = (VarDeclNode *)statement;
                VarTypeNode *inferred = process_expression(
                    context, declaration->expression, declaration->type);
                add_symbol(context, declaration->name,
                           declaration->type ? declaration->type : inferred);
                free_ast((ASTNode *)inferred);
                break;
            }
            case NODE_ASSIGNMENT: {
                AssignmentNode *assignment = (AssignmentNode *)statement;
                TypeSymbol *symbol = find_symbol(context, assignment->name);
                VarTypeNode *ignored = process_expression(
                    context, assignment->expression,
                    symbol ? symbol->type : NULL);
                free_ast((ASTNode *)ignored);
                break;
            }
            case NODE_INDEX_ASSIGNMENT: {
                IndexAssignmentNode *assignment = (IndexAssignmentNode *)statement;
                VarTypeNode *element = index_type(context, assignment->target);
                VarTypeNode *ignored = process_expression(
                    context, assignment->expression, element);
                free_ast((ASTNode *)ignored);
                free_ast((ASTNode *)element);
                break;
            }
            case NODE_FIELD_ASSIGNMENT: {
                // 目标先走一遍：字段的类型要推断出来，右值才知道按什么类型转换。
                FieldAssignmentNode *assignment = (FieldAssignmentNode *)statement;
                VarTypeNode *field_type = process_expression(
                    context, (ASTNode *)assignment->target, NULL);
                VarTypeNode *ignored = process_expression(
                    context, assignment->expression, field_type);
                free_ast((ASTNode *)ignored);
                free_ast((ASTNode *)field_type);
                break;
            }
            case NODE_RETURN: {
                VarTypeNode *ignored = process_expression(
                    context, ((ReturnNode *)statement)->expression, return_type);
                free_ast((ASTNode *)ignored);
                break;
            }
            case NODE_FUNCTION_CALL: {
                VarTypeNode *ignored = process_expression(context, statement, NULL);
                free_ast((ASTNode *)ignored);
                break;
            }
            case NODE_IF_STATEMENT: {
                IfStatementNode *if_node = (IfStatementNode *)statement;
                VarTypeNode *ignored = process_expression(
                    context, if_node->condition, NULL);
                free_ast((ASTNode *)ignored);
                process_statements(context, if_node->consequence, return_type);
                process_statements(context, if_node->alternative, return_type);
                break;
            }
            case NODE_FOR_STATEMENT: {
                ForStatementNode *for_node = (ForStatementNode *)statement;
                process_statements(context, for_node->initializer, return_type);
                VarTypeNode *ignored = process_expression(
                    context, for_node->condition, NULL);
                free_ast((ASTNode *)ignored);
                process_statements(context, for_node->update, return_type);
                process_statements(context, for_node->body, return_type);
                break;
            }
            case NODE_MATCH_STATEMENT: {
                // 分支体是函数体的一部分，泛型方法调用同样需要在这里特化。
                MatchStatementNode *match_node = (MatchStatementNode *)statement;
                VarTypeNode *matched = process_expression(
                    context, match_node->expression, NULL);
                for (ASTNode *arm = match_node->arms; arm; arm = arm->next) {
                    MatchArmNode *arm_node = (MatchArmNode *)arm;
                    // **先**登记载荷绑定再处理分支体，顺序不能反：分支体里的
                    // `inner.len()` 要靠这个类型才能找到并特化泛型方法。
                    bind_match_payloads(context, matched, arm_node);
                    process_statements(context, arm_node->body, return_type);
                    // match 作表达式时分支值在 value 里：里面的泛型调用同样要特化，
                    // 漏了会让 Codegen 找不到那个函数（报 struct expression type mismatch）。
                    VarTypeNode *arm_value_type = process_expression(
                        context, arm_node->value, NULL);
                    free_ast((ASTNode *)arm_value_type);
                }
                free_ast((ASTNode *)matched);
                break;
            }
            default:
                break;
        }
    }
}

// 处理一个具体函数中的全部泛型调用。
static void process_function(GenericContext *context, FunctionNode *function) {
    free_symbols(context->symbols);
    context->symbols = NULL;
    ASTNode *param = function->params;
    ASTNode *type = function->param_types;
    while (param && type) {
        add_symbol(context, ((IdentifierNode *)param)->name,
                   (VarTypeNode *)type);
        param = param->next;
        type = type->next;
    }
    process_statements(context, function->body, function->return_type);
}

// 从程序函数链表中移除已经实例化完毕的泛型模板。
// 释放模板前把手上的引用清空。
//
// 泛型 impl 的方法**就是**模板（impl 头的 `<T>` 被并进了它的 type_params），删除模板
// 之后 ImplMethodLink.function 就成了悬垂指针。签名校验在模块加载阶段就跑完了，之后
// 没有读者，但还是把它置空：将来任何一处遍历 impl 表的代码都应该看到 NULL，而不是
// 一块已经还给分配器的内存。
static void detach_impl_methods(ProgramNode *program, FunctionNode *function) {
    for (ASTNode *node = program ? program->impls : NULL; node; node = node->next) {
        ImplNode *impl_node = (ImplNode *)node;
        for (ImplMethodLink *link = impl_node->methods; link; link = link->next) {
            if (link->function == function) link->function = NULL;
        }
    }
}

static void remove_templates(ProgramNode *program) {
    ASTNode **link = &program->functions;
    while (*link) {
        FunctionNode *function = (FunctionNode *)*link;
        if (!function->type_params) {
            link = &(*link)->next;
            continue;
        }
        ASTNode *removed = *link;
        *link = removed->next;
        removed->next = NULL;
        detach_impl_methods(program, function);
        free_ast(removed);
    }
}

// 从程序中移除仅供单态化使用的泛型结构体模板。
static void remove_struct_templates(ProgramNode *program) {
    ASTNode **link = &program->structs;
    while (*link) {
        StructNode *structure = (StructNode *)*link;
        if (!structure->type_params) {
            link = &(*link)->next;
            continue;
        }
        ASTNode *removed = *link;
        *link = removed->next;
        removed->next = NULL;
        free_ast(removed);
    }
}

// 在 LLVM 代码生成前实例化所有被调用的泛型函数。
// owned 结构体的析构函数名，按优先级尝试。
//
// 三个名字都是 std 里既有的约定：Vec / Bytes / StringBuilder 用 `free`（按值收，
// 调用即代表用完了），File / Dir / Socket 用 `close`（`&mut` 收，关完把句柄置空，
// 重复关闭安全）。`drop` 是留给新写的 owned 类型的推荐名。
static const char *const owned_drop_names[] = {"drop", "free", "close"};

// 在程序里找某个 owned 结构体模板的析构函数模板。
static FunctionNode *find_owned_drop_template(ProgramNode *program,
                                             StructNode *structure) {
    if (!program || !structure) return NULL;
    unsigned name_count = sizeof(owned_drop_names) / sizeof(*owned_drop_names);
    for (unsigned index = 0; index < name_count; index++) {
        for (ASTNode *node = program->functions; node; node = node->next) {
            FunctionNode *function = (FunctionNode *)node;
            if (function->is_extern || !function->param_types) continue;
            if (!function_base_matches(function->name, owned_drop_names[index])) {
                continue;
            }
            const VarTypeNode *receiver =
                receiver_core_type((VarTypeNode *)function->param_types);
            // 单态化之前泛型具名类型的名字还挂在 enum_name 上（模板里写的 `Vec<T>`
            // 就是 enum_name="Vec"），materialize_type 之后才搬到 struct_name —— 两边都认。
            const char *named = receiver
                ? (receiver->struct_name ? receiver->struct_name
                                         : receiver->enum_name)
                : NULL;
            if (named && strcmp(named, structure->name) == 0) {
                return function;
            }
        }
    }
    return NULL;
}

// 为每个用到的 owned 实例实例化它的析构函数。
//
// 和 `specialize_call` 干的是同一件事，区别只在触发源：那边是源码里的调用点，这边是
// 「这个类型出现过」。少了这一步，Codegen 在作用域退出点就找不到 `free$i32`，
// 只能静默跳过 —— 编译器答应过要释放的东西没释放，是最难查的一类泄漏。
static void specialize_owned_drops(GenericContext *context) {
    // 实例化出来的函数体可能引入新的 owned 实例，链表会在遍历中变长：按索引推进，
    // 每轮都重新数一次长度，直到处理完所有登记项。
    for (unsigned done = 0;; done++) {
        unsigned total = 0;
        for (OwnedInstance *instance = context->owned_instances; instance;
             instance = instance->next) {
            total++;
        }
        if (done >= total) break;

        OwnedInstance *instance = context->owned_instances;
        for (unsigned index = 0; index < done && instance; index++) {
            instance = instance->next;
        }
        if (!instance) break;

        FunctionNode *drop = find_owned_drop_template(
            context->program, instance->template);
        // 非泛型析构函数已经在程序里了，不需要实例化。
        if (!drop || !drop->type_params) continue;

        TypeBinding *bindings = NULL;
        ASTNode *parameter = instance->template->type_params;
        ASTNode *argument = instance->type_arguments;
        while (parameter && argument) {
            bind_type(&bindings, ((IdentifierNode *)parameter)->name,
                      (VarTypeNode *)argument);
            parameter = parameter->next;
            argument = argument->next;
        }
        char *name = specialized_name(drop, bindings);
        if (!tap_find_function(context->program, name)) {
            FunctionNode *specialized = instantiate_function(drop, bindings, name);
            materialize_function(context, specialized);
            add_function(context->program, specialized);
            // 析构函数体里通常还带着泛型调用（`free` 里调 `memory.free<T>`），
            // 光实例化签名不够，整个函数体也要跑一遍特化。
            process_function(context, specialized);
        }
        free(name);
        free_bindings(bindings);
    }
}

int specialize_generics(ProgramNode *program) {
    GenericContext context = {.program = program, .symbols = NULL};
    for (ASTNode *node = program ? program->functions : NULL;
         node; node = node->next) {
        FunctionNode *function = (FunctionNode *)node;
        if (!function->type_params) process_function(&context, function);
    }
    for (ASTNode *node = program ? program->structs : NULL;
         node; node = node->next) {
        StructNode *structure = (StructNode *)node;
        if (!structure->type_params) {
            for (ASTNode *field = structure->fields; field; field = field->next) {
                materialize_type(
                    &context, ((StructFieldNode *)field)->field_type);
            }
        }
    }
    for (ASTNode *node = program ? program->constants : NULL;
         node; node = node->next) {
        VarDeclNode *constant = (VarDeclNode *)node;
        materialize_type(&context, constant->type);
        materialize_expression(&context, constant->expression);
    }
    for (ASTNode *node = program ? program->functions : NULL;
         node; node = node->next) {
        FunctionNode *function = (FunctionNode *)node;
        if (!function->type_params) materialize_function(&context, function);
    }
    // 自动析构的调用点不在源码里，得在删模板之前补一趟「owned 实例 → 析构函数实例」。
    specialize_owned_drops(&context);
    free_symbols(context.symbols);
    while (context.owned_instances) {
        OwnedInstance *next = context.owned_instances->next;
        free_ast(context.owned_instances->type_arguments);
        free(context.owned_instances);
        context.owned_instances = next;
    }
    remove_templates(program);
    remove_struct_templates(program);
    return 0;
}
