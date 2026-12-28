#include "codegen_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================ 返回形状校验 ============================
//
// 只看语句的控制流形状，不需要类型信息，所以在生成 IR 之前跑一遍就够。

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
    // `__tap_*` 内建（std/memory.tp 里的空函数体）由 Codegen 在调用点展开，
    // 没有函数体也不需要返回语句。
    if (method_name_matches(function->name, "__tap_slice") ||
        method_name_matches(function->name, "__tap_slice_mut")) return;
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

// ============================ 命名类型校验 ============================
//
// 在生成 IR 之前跑一遍：未知类型、重复声明、按值递归导致的无限大小。
// 其中 validate_var_type 也会被生成阶段单独调用（见 codegen_internal.h 的说明）。

// 校验命名类型引用；解析阶段先把标识符类型暂存为 enum_name。
// 带载荷的枚举在降级后就是同名结构体，因此这里要把它改写成 struct_name。
void validate_var_type(CodeGenContext *context, VarTypeNode *type) {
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
    if (type->is_slice) {
        // 裸 `[T]` 不是合法的值类型：切片是胖指针，只能通过 `&[T]` / `&mut [T]` 借来用。
        if (!type->is_reference) {
            codegen_error(context, (const ASTNode *)type,
                          "slice type '[T]' must be used behind a reference "
                          "(write '&[T]' or '&mut [T]')");
        }
        validate_var_type(context, type->element_type);
    }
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
                          tap_strip_module_prefix(struct_node->name),
                          tap_strip_module_prefix(struct_node->name));
        } else {
            codegen_error(context, (const ASTNode *)struct_node,
                          "recursive type '%s' has infinite size; field '%s' must be a pointer ('*%s')", // 中文：递归类型无限大，字段要改成指针
                          tap_strip_module_prefix(struct_node->name), struct_field->name,
                          tap_strip_module_prefix(struct_node->name));
        }
        // 一个类型只报第一条：后面的字段是同一个根因，报多了反而淹没重点。
        return;
    }
}

// 逐个检查结构体声明、枚举声明和函数/变量中引用的命名类型。
void validate_user_types(CodeGenContext *context, ProgramNode *program) {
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
void validate_return_shapes(CodeGenContext *context, ProgramNode *program) {
    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        validate_function_returns(context, function);
        validate_implicit_return(context, function);
    }
}
