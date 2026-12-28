#include "types.h"

#include <stdlib.h>
#include <string.h>

// 复制具名类型携带的泛型实参。
static void clone_type_arguments(VarTypeNode *destination, ASTNode *arguments) {
    for (ASTNode *argument = arguments; argument; argument = argument->next) {
        add_var_type_argument(
            destination, tap_type_clone((VarTypeNode *)argument));
    }
}

// 深拷贝一个参数类型链表。
static ASTNode *clone_type_list(ASTNode *types) {
    ASTNode *head = NULL;
    ASTNode **tail = &head;
    for (ASTNode *type = types; type; type = type->next) {
        ASTNode *copy = (ASTNode *)tap_type_clone((VarTypeNode *)type);
        *tail = copy;
        tail = &copy->next;
    }
    return head;
}

VarTypeNode *tap_type_clone(const VarTypeNode *source) {
    if (!source) return NULL;
    // 函数指针要放在 is_pointer 之前判断：两者互斥，但顺序写反了会漏。
    if (source->is_function_pointer) {
        return create_function_pointer_type(
            clone_type_list(source->parameter_types),
            tap_type_clone(source->return_type));
    }
    if (source->is_slice) {
        VarTypeNode *element = tap_type_clone(source->element_type);
        return source->is_reference
            ? create_slice_reference_type(element, source->reference_mutable)
            : create_slice_type(element);
    }
    if (source->is_reference) {
        return create_reference_type(
            tap_type_clone(source->element_type), source->reference_mutable);
    }
    if (source->is_pointer) {
        return create_pointer_type(tap_type_clone(source->element_type));
    }
    if (source->is_array) {
        return create_array_type(
            tap_type_clone(source->element_type), source->array_length);
    }
    if (source->struct_name) {
        VarTypeNode *copy = create_struct_type(source->struct_name);
        clone_type_arguments(copy, source->type_arguments);
        return copy;
    }
    if (source->enum_name) {
        VarTypeNode *copy = create_enum_type(source->enum_name);
        clone_type_arguments(copy, source->type_arguments);
        return copy;
    }
    return create_var_type(source->type);
}

int tap_type_equal(const VarTypeNode *left, const VarTypeNode *right) {
    if (!left || !right) return left == right;
    // 函数指针按签名逐项比较：参数个数、每个参数类型、返回类型都要一致。
    if (left->is_function_pointer || right->is_function_pointer) {
        if (!left->is_function_pointer || !right->is_function_pointer) return 0;
        ASTNode *left_param = left->parameter_types;
        ASTNode *right_param = right->parameter_types;
        while (left_param && right_param) {
            if (!tap_type_equal((VarTypeNode *)left_param,
                                (VarTypeNode *)right_param)) return 0;
            left_param = left_param->next;
            right_param = right_param->next;
        }
        if (left_param || right_param) return 0;
        return tap_type_equal(left->return_type, right->return_type);
    }
    if (left->is_slice != right->is_slice) return 0;
    if (left->is_slice) {
        if (left->is_reference != right->is_reference) return 0;
        if (left->is_reference &&
            left->reference_mutable != right->reference_mutable) {
            return 0;
        }
        return tap_type_equal(left->element_type, right->element_type);
    }
    if (left->is_pointer != right->is_pointer ||
        left->is_array != right->is_array) {
        return 0;
    }
    // 借用和裸指针不是同一个类型：`&T` 有借用检查，`*T` 没有，互相赋值必须显式
    // 走 `as`。`&mut T` 和 `&T` 同样不能混（`&mut T` 可退化成 `&T`，反过来不行，
    // 那条降级在 expression_assignable_to 里单独放行）。
    if (left->is_reference != right->is_reference) return 0;
    if (left->is_reference &&
        left->reference_mutable != right->reference_mutable) {
        return 0;
    }
    if (left->is_pointer) {
        return tap_type_equal(left->element_type, right->element_type);
    }
    if (left->is_array) {
        return left->array_length == right->array_length &&
               tap_type_equal(left->element_type, right->element_type);
    }

    // 具名类型：名字相同还不够，泛型实参也必须逐项相同。
    const char *left_name = left->struct_name ? left->struct_name : left->enum_name;
    const char *right_name = right->struct_name ? right->struct_name : right->enum_name;
    if (left_name || right_name) {
        if (!left_name || !right_name || strcmp(left_name, right_name) != 0) return 0;
        ASTNode *left_argument = left->type_arguments;
        ASTNode *right_argument = right->type_arguments;
        while (left_argument && right_argument) {
            if (!tap_type_equal((VarTypeNode *)left_argument,
                                (VarTypeNode *)right_argument)) return 0;
            left_argument = left_argument->next;
            right_argument = right_argument->next;
        }
        return !left_argument && !right_argument;
    }
    return left->type == right->type;
}

int tap_reference_coerces(const VarTypeNode *source, const VarTypeNode *target) {
    if (!source || !target) return 0;
    if (!source->is_reference || !target->is_reference) return 0;
    // 切片引用和普通引用是两种表示，不能互相收窄（`&[T]` 是胖指针）。
    if (source->is_slice != target->is_slice) return 0;
    // 只有「独占 → 共享」这一个方向：`&T` 的调用方没承诺独占，不能升级成 `&mut T`。
    if (!source->reference_mutable || target->reference_mutable) return 0;
    return tap_type_equal(source->element_type, target->element_type);
}

int tap_receiver_type_matches(const VarTypeNode *parameter,
                              const VarTypeNode *receiver) {
    if (!parameter || !receiver) return 0;
    // 完全一致：`self: T` 收 `T`，`self: &T` 收 `&T`。
    if (tap_type_equal(parameter, receiver)) return 1;
    // `&mut T` 的接收者可以调 `&self` 方法：独占借用天然满足共享借用的要求。
    if (tap_reference_coerces(receiver, parameter)) return 1;
    // 自动取地址：方法要 `&T`，接收者是 `T` 时调用点补一个取地址。
    // 这里只放行引用，`*T` 不参与 —— 裸指针没有借用承诺，不能直接当借用传。
    return parameter->is_reference && parameter->element_type &&
           tap_type_equal(parameter->element_type, receiver);
}

StructNode *tap_find_struct(ProgramNode *program, const char *name) {
    if (!program || !name) return NULL;
    for (ASTNode *node = program->structs; node; node = node->next) {
        if (node->type != NODE_STRUCT) continue;
        StructNode *structure = (StructNode *)node;
        if (strcmp(structure->name, name) == 0) return structure;
    }
    return NULL;
}

EnumNode *tap_find_enum(ProgramNode *program, const char *name) {
    if (!program || !name) return NULL;
    for (ASTNode *node = program->enums; node; node = node->next) {
        if (node->type != NODE_ENUM) continue;
        EnumNode *enum_node = (EnumNode *)node;
        if (strcmp(enum_node->name, name) == 0) return enum_node;
    }
    return NULL;
}

FunctionNode *tap_find_function_from(ASTNode *functions, const char *name) {
    if (!name) return NULL;
    for (ASTNode *node = functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *function = (FunctionNode *)node;
        if (function->name && strcmp(function->name, name) == 0) return function;
    }
    return NULL;
}

FunctionNode *tap_find_function(ProgramNode *program, const char *name) {
    if (!program) return NULL;
    return tap_find_function_from(program->functions, name);
}

const char *tap_strip_module_prefix(const char *name) {
    if (!name) return "";
    if (strncmp(name, "__tap_module_", 13) != 0) return name;
    // 只切第一个点：`__tap_module_0.E.B` 要留成 `E.B`，不能切成 `B`。
    const char *dot = strchr(name, '.');
    return dot ? dot + 1 : name;
}

StructFieldNode *tap_find_struct_field(StructNode *structure, const char *name,
                                       unsigned *index_out) {
    if (!structure || !name) return NULL;
    unsigned index = 0;
    for (ASTNode *node = structure->fields; node; node = node->next, index++) {
        StructFieldNode *field = (StructFieldNode *)node;
        if (strcmp(field->name, name) == 0) {
            if (index_out) *index_out = index;
            return field;
        }
    }
    return NULL;
}

int tap_split_qualified_name(const char *name, char **base_out,
                             const char **field_out) {
    if (!name || !base_out || !field_out) return 0;

    // 必须是最后一个点：`__tap_module_0.E.B` 有两个点，从左边切会把
    // `__tap_module_0` 当成 base，枚举成员就查不到了。
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return 0;

    size_t length = (size_t)(dot - name);
    char *base = (char *)malloc(length + 1);
    if (!base) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    memcpy(base, name, length);
    base[length] = '\0';

    *base_out = base;
    *field_out = dot + 1;
    return 1;
}

// ---------------------------------------------------------------------------
// 值语义：拷贝还是移动
// ---------------------------------------------------------------------------
//
// tap 的类型分成两类：
//
//   * **Copy**：赋值 / 传参只是逐字节复制，两份互不影响（标量、指针、引用、
//     定长数组、String、只由 Copy 字段拼成的结构体）；
//   * **Move**（`owned`）：值里握着堆资源，复制一份就是两个主人，释放时必然
//     double free。这类值按值使用等于**搬走**，原变量之后不再可用。
//
// 判定必须递归：结构体只要有一个 `owned` 字段（或者 String 之外的资源）就整体
// 是 Move；引用和指针不再往下看 —— 它们指向的东西不归这个值所有。
//
// 深度上限只防呆：自引用类型必须经过指针，而指针是递归终点，所以正常类型不会
// 触到它。真触到了按 Copy 处理（保守方向：不拦人）。
#define TAP_TYPE_DEPTH_LIMIT 32

static int type_is_copy_depth(ProgramNode *program, const VarTypeNode *type,
                              int depth) {
    if (!type || depth > TAP_TYPE_DEPTH_LIMIT) return 1;
    // 指针 / 借用 / 函数指针都是「句柄」，复制句柄合法；借用的别名与寿命由借用
    // 检查负责，和值的所有权是两件事。
    if (type->is_pointer || type->is_reference || type->is_function_pointer) {
        return 1;
    }
    if (type->is_array) {
        return type_is_copy_depth(program, type->element_type, depth + 1);
    }
    // String 是引用计数的不可变值：赋值只是把计数 +1，两边都能用。
    if (type->type == LITERAL_STRING) return 1;
    // 具名类型：泛型实参（`Vec`）和载荷枚举（`Result`）的降级结构体都可能把名字
    // 放在 struct_name 或 enum_name 上，两个都认，否则 `Vec<i32>` 会被当成标量。
    const char *named = type->struct_name ? type->struct_name : type->enum_name;
    if (named) {
        StructNode *structure = tap_find_struct(program, named);
        if (structure) {
            if (structure->is_owned) return 0;
            for (ASTNode *node = structure->fields; node; node = node->next) {
                if (!type_is_copy_depth(program,
                                        ((StructFieldNode *)node)->field_type,
                                        depth + 1)) {
                    return 0;
                }
            }
            return 1;
        }
        EnumNode *enumeration = tap_find_enum(program, named);
        if (!enumeration) return 1;
        for (ASTNode *node = enumeration->variants; node; node = node->next) {
            EnumVariantNode *variant = (EnumVariantNode *)node;
            for (ASTNode *payload = variant->payload_types; payload;
                 payload = payload->next) {
                if (!type_is_copy_depth(program, (VarTypeNode *)payload,
                                        depth + 1)) {
                    return 0;
                }
            }
        }
        return 1;
    }
    return 1; // 标量
}

static int type_needs_drop_depth(ProgramNode *program, const VarTypeNode *type,
                                 int depth) {
    if (!type || depth > TAP_TYPE_DEPTH_LIMIT) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) {
        return 0;
    }
    if (type->is_array) {
        return type_needs_drop_depth(program, type->element_type, depth + 1);
    }
    // String 的释放是引用计数。它自己可拷贝，但确实需要在离开作用域时 release
    // 一份引用 —— 这两件事不矛盾。
    if (type->type == LITERAL_STRING) return 1;
    const char *named = type->struct_name ? type->struct_name : type->enum_name;
    if (named) {
        StructNode *structure = tap_find_struct(program, named);
        if (structure) {
            if (structure->is_owned) return 1;
            for (ASTNode *node = structure->fields; node; node = node->next) {
                if (type_needs_drop_depth(program,
                                          ((StructFieldNode *)node)->field_type,
                                          depth + 1)) {
                    return 1;
                }
            }
            return 0;
        }
        EnumNode *enumeration = tap_find_enum(program, named);
        if (!enumeration) return 0;
        for (ASTNode *node = enumeration->variants; node; node = node->next) {
            EnumVariantNode *variant = (EnumVariantNode *)node;
            for (ASTNode *payload = variant->payload_types; payload;
                 payload = payload->next) {
                if (type_needs_drop_depth(program, (VarTypeNode *)payload,
                                          depth + 1)) {
                    return 1;
                }
            }
        }
        return 0;
    }
    return 0;
}

int tap_type_is_copy(ProgramNode *program, const VarTypeNode *type) {
    return type_is_copy_depth(program, type, 0);
}

int tap_type_needs_drop(ProgramNode *program, const VarTypeNode *type) {
    return type_needs_drop_depth(program, type, 0);
}
