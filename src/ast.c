#include "ast.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

// 源文件名 intern 表。
//
// SourceLoc.file 要在整个编译过程里保持有效，而 Lexer 的 filename 是借用的：
// module.c / prelude.c 解析完就把路径 free 掉。节点也不能各自 strdup 一份
// （几万个节点就是几万份文件名，free_ast 还得逐个释放）。所以做进程级 intern：
// 同一个路径只存一份，永不释放，进程退出时由操作系统回收。
static const char **interned_files = NULL;
static size_t interned_file_count = 0;
static size_t interned_file_capacity = 0;

const char *intern_source_file(const char *path) {
    if (!path) return NULL;

    for (size_t i = 0; i < interned_file_count; i++) {
        if (strcmp(interned_files[i], path) == 0) return interned_files[i];
    }

    if (interned_file_count == interned_file_capacity) {
        size_t capacity = interned_file_capacity ? interned_file_capacity * 2 : 8;
        const char **grown = realloc(interned_files, capacity * sizeof(char *));
        if (!grown) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
        interned_files = grown;
        interned_file_capacity = capacity;
    }

    char *copy = strdup(path);
    if (!copy) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    interned_files[interned_file_count++] = copy;
    return copy;
}

static void print_indent(int depth) {
    for (int i = 0; i < depth; i++) {
        putchar(' ');
    }
}

static const char *literal_type_str(enum LiteralType t) {
    switch (t) {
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
    default: return "?";
    }
}

static void print_var_type(const VarTypeNode *type) {
    if (type->is_function_pointer) {
        printf("*fn(");
        for (ASTNode *param = type->parameter_types; param; param = param->next) {
            print_var_type((VarTypeNode *)param);
            if (param->next) printf(", ");
        }
        printf(")");
        if (type->return_type) {
            printf(": ");
            print_var_type(type->return_type);
        }
        return;
    }
    if (type->is_array) {
        printf("[");
        print_var_type(type->element_type);
        printf("; %" PRIu64 "]", type->array_length);
    } else if (type->is_reference) {
        printf(type->reference_mutable ? "&mut " : "&");
        if (type->is_slice) printf("[");
        print_var_type(type->element_type);
        if (type->is_slice) printf("]");
    } else if (type->is_slice) {
        printf("[");
        print_var_type(type->element_type);
        printf("]");
    } else if (type->is_pointer) {
        printf("*");
        print_var_type(type->element_type);
    } else if (type->enum_name) {
        printf("%s", type->enum_name);
    } else if (type->struct_name) {
        printf("%s", type->struct_name);
    } else {
        printf("%s", literal_type_str(type->type));
    }
    if (!type->is_array && !type->is_pointer && !type->is_slice &&
        type->type_arguments) {
        printf("<");
        for (ASTNode *argument = type->type_arguments; argument;
             argument = argument->next) {
            print_var_type((VarTypeNode *)argument);
            if (argument->next) printf(", ");
        }
        printf(">");
    }
}

static const char *binary_op_str(enum BinaryOpType op) {
    switch (op) {
    case OP_ADD: return "+";
    case OP_SUBTRACT: return "-";
    case OP_MULTIPLY: return "*";
    case OP_DIVIDE: return "/";
    case OP_MODULO: return "%";
    case OP_EQUAL: return "==";
    case OP_NOT_EQUAL: return "!=";
    case OP_LESS_THAN: return "<";
    case OP_GREATER_THAN: return ">";
    case OP_LESS_THAN_OR_EQUAL: return "<=";
    case OP_GREATER_THAN_OR_EQUAL: return ">=";
    case OP_AND: return "&&";
    case OP_OR: return "||";
    case OP_BITWISE_AND: return "&";
    case OP_BITWISE_OR: return "|";
    case OP_BITWISE_XOR: return "^";
    case OP_SHIFT_LEFT: return "<<";
    case OP_SHIFT_RIGHT: return ">>";
    default: return "?";
    }
}

static void print_literal_value(const LiteralNode *lit) {
    switch (lit->literal_type) {
    case LITERAL_STRING:
        printf("%s", lit->value.string_value ? lit->value.string_value : "");
        break;
    case LITERAL_BOOL:
        printf("%s", lit->value.bool_value ? "true" : "false");
        break;
    case LITERAL_CHAR:
        printf("U+%04X", lit->value.char_value);
        break;
    case LITERAL_FLOAT:
    case LITERAL_F32:
    case LITERAL_F64:
        printf("%g", lit->value.float_value);
        break;
    default:
        if (lit->integer_text) {
            printf("%s", lit->integer_text);
        } else {
            printf("%" PRIu64, lit->value.int_value);
        }
        break;
    }
}

static void dump_expr(ASTNode *n, int depth);

static void dump_expr(ASTNode *n, int depth) {
    if (!n) {
        print_indent(depth);
        printf("(null)\n");
        return;
    }
    switch (n->type) {
    case NODE_IDENTIFIER:
        print_indent(depth);
        printf("Identifier: %s\n", ((IdentifierNode *)n)->name);
        break;
    case NODE_LITERAL:
        print_indent(depth);
        printf("Literal(%s): ", literal_type_str(((LiteralNode *)n)->literal_type));
        print_literal_value((LiteralNode *)n);
        printf("\n");
        break;
    case NODE_BINARY_OP: {
        BinaryOpNode *b = (BinaryOpNode *)n;
        print_indent(depth);
        printf("BinaryOp: %s\n", binary_op_str(b->op_type));
        dump_expr(b->left, depth + 2);
        dump_expr(b->right, depth + 2);
        break;
    }
    case NODE_REFERENCE:
        print_indent(depth);
        printf("Reference: %s\n",
               ((ReferenceNode *)n)->is_mutable ? "&mut" : "&");
        dump_expr(((ReferenceNode *)n)->target, depth + 2);
        break;
    case NODE_DEREFERENCE:
        print_indent(depth);
        printf("Dereference: *\n");
        dump_expr(((DereferenceNode *)n)->operand, depth + 2);
        break;
    case NODE_SIZEOF:
        print_indent(depth);
        printf("Sizeof: ");
        print_var_type(((SizeofNode *)n)->operand_type);
        printf("\n");
        break;
    case NODE_ALIGNOF:
        print_indent(depth);
        printf("Alignof: ");
        print_var_type(((AlignofNode *)n)->operand_type);
        printf("\n");
        break;
    case NODE_OFFSETOF:
        print_indent(depth);
        printf("Offsetof: ");
        print_var_type(((OffsetofNode *)n)->operand_type);
        printf(".%s\n", ((OffsetofNode *)n)->field_name);
        break;
    case NODE_CAST: {
        CastNode *cast = (CastNode *)n;
        print_indent(depth);
        printf("Cast as ");
        print_var_type(cast->target_type);
        printf("\n");
        dump_expr(cast->expression, depth + 2);
        break;
    }
    case NODE_ARRAY_LITERAL: {
        ArrayLiteralNode *array = (ArrayLiteralNode *)n;
        print_indent(depth);
        printf("ArrayLiteral[\n");
        for (ASTNode *element = array->elements; element; element = element->next) {
            dump_expr(element, depth + 2);
        }
        if (array->is_repeat) {
            print_indent(depth + 2);
            printf("repeat: %" PRIu64 "\n", array->repeat_count);
        }
        print_indent(depth);
        printf("]\n");
        break;
    }
    case NODE_INDEX_EXPRESSION: {
        IndexExpressionNode *index = (IndexExpressionNode *)n;
        print_indent(depth);
        printf("Index\n");
        dump_expr(index->array, depth + 2);
        dump_expr(index->index, depth + 2);
        break;
    }
    case NODE_FIELD_ACCESS: {
        FieldAccessNode *access = (FieldAccessNode *)n;
        print_indent(depth);
        printf("FieldAccess: .%s\n", access->field);
        dump_expr(access->object, depth + 2);
        break;
    }
    case NODE_FUNCTION_CALL: {
        FunctionCallNode *fc = (FunctionCallNode *)n;
        print_indent(depth);
        printf("Call: %s", fc->name);
        if (fc->type_arguments) {
            printf("<");
            for (ASTNode *type = fc->type_arguments; type; type = type->next) {
                print_var_type((VarTypeNode *)type);
                if (type->next) printf(", ");
            }
            printf(">");
        }
        printf("(\n");
        if (fc->receiver) {
            print_indent(depth + 2);
            printf("receiver://n");
            dump_expr(fc->receiver, depth + 4);
        }
        for (ASTNode *a = fc->arguments; a; a = a->next) {
            dump_expr(a, depth + 2);
        }
        print_indent(depth);
        printf(")\n");
        break;
    }
    case NODE_STRUCT_LITERAL: {
        StructLiteralNode *literal = (StructLiteralNode *)n;
        print_indent(depth);
        printf("StructLiteral: %s", literal->struct_name);
        if (literal->type_arguments) {
            printf("<");
            for (ASTNode *type = literal->type_arguments; type; type = type->next) {
                print_var_type((VarTypeNode *)type);
                if (type->next) printf(", ");
            }
            printf(">");
        }
        printf(" {\n");
        for (ASTNode *field = literal->fields; field; field = field->next) {
            StructInitFieldNode *init = (StructInitFieldNode *)field;
            print_indent(depth + 2);
            printf("%s:\n", init->name);
            dump_expr(init->expression, depth + 4);
        }
        print_indent(depth);
        printf("}\n");
        break;
    }
    default:
        print_indent(depth);
        printf("(unknown expr node type %d)\n", n->type);
        break;
    }
}

static void dump_stmt(ASTNode *n, int depth);

static void dump_stmt_list(ASTNode *head, int depth) {
    for (ASTNode *s = head; s; s = s->next) {
        dump_stmt(s, depth);
    }
}

static void dump_stmt(ASTNode *n, int depth) {
    if (!n) {
        return;
    }
    switch (n->type) {
    case NODE_FUNCTION_CALL:
        dump_expr(n, depth);
        break;
    case NODE_VAR_DECL: {
        VarDeclNode *v = (VarDeclNode *)n;
        print_indent(depth);
        printf("%s: %s", v->is_const ? "ConstDecl" : "VarDecl", v->name);
        if (v->type) {
            printf(" : ");
            print_var_type(v->type);
        }
        printf("\n");
        if (v->expression) {
            print_indent(depth + 2);
            printf("init:\n");
            dump_expr(v->expression, depth + 4);
        }
        break;
    }
    case NODE_INDEX_ASSIGNMENT: {
        IndexAssignmentNode *assignment = (IndexAssignmentNode *)n;
        print_indent(depth);
        printf("IndexAssign\n");
        dump_expr((ASTNode *)assignment->target, depth + 2);
        dump_expr(assignment->expression, depth + 2);
        break;
    }
    case NODE_ASSIGNMENT: {
        AssignmentNode *assignment = (AssignmentNode *)n;
        print_indent(depth);
        printf("Assign: %s\n", assignment->name);
        dump_expr(assignment->expression, depth + 2);
        break;
    }
    case NODE_FIELD_ASSIGNMENT: {
        FieldAssignmentNode *assignment = (FieldAssignmentNode *)n;
        print_indent(depth);
        printf("FieldAssign\n");
        dump_expr((ASTNode *)assignment->target, depth + 2);
        dump_expr(assignment->expression, depth + 2);
        break;
    }
    case NODE_RETURN:
        print_indent(depth);
        printf("Return\n");
        dump_expr(((ReturnNode *)n)->expression, depth + 2);
        break;
    case NODE_ASM: {
        AsmNode *asm_node = (AsmNode *)n;
        print_indent(depth);
        printf("Asm: %s\n", asm_node->template);
        for (AsmOperandNode *operand = asm_node->operands; operand;
             operand = operand->next) {
            print_indent(depth + 2);
            const char *kind = "?";
            switch (operand->kind) {
                case ASM_OPERAND_IN: kind = "in"; break;
                case ASM_OPERAND_OUT: kind = "out"; break;
                case ASM_OPERAND_INOUT: kind = "inout"; break;
                case ASM_OPERAND_CONST: kind = "const"; break;
                case ASM_OPERAND_CLOBBER: kind = "clobber"; break;
            }
            printf("Operand %s(%s)\n", kind,
                   operand->constraint ? operand->constraint : "");
            if (operand->expression) dump_expr(operand->expression, depth + 4);
        }
        break;
    }
    case NODE_IF_STATEMENT: {
        IfStatementNode *in = (IfStatementNode *)n;
        print_indent(depth);
        printf("If\n");
        print_indent(depth + 2);
        printf("condition:\n");
        dump_expr(in->condition, depth + 4);
        print_indent(depth + 2);
        printf("then:\n");
        dump_stmt_list(in->consequence, depth + 4);
        if (in->alternative) {
            print_indent(depth + 2);
            printf("else:\n");
            // alternative 一律是语句链表（`else if` 是长度 1 的链表），照链表转储即可。
            dump_stmt_list(in->alternative, depth + 4);
        }
        break;
    }
    case NODE_FOR_STATEMENT: {
        ForStatementNode *for_node = (ForStatementNode *)n;
        print_indent(depth);
        printf("For\n");
        if (for_node->initializer) {
            print_indent(depth + 2);
            printf("initializer:\n");
            dump_stmt(for_node->initializer, depth + 4);
        }
        if (for_node->condition) {
            print_indent(depth + 2);
            printf("condition:\n");
            dump_expr(for_node->condition, depth + 4);
        }
        if (for_node->update) {
            print_indent(depth + 2);
            printf("update:\n");
            dump_stmt(for_node->update, depth + 4);
        }
        print_indent(depth + 2);
        printf("body:\n");
        dump_stmt_list(for_node->body, depth + 4);
        break;
    }
    case NODE_BREAK_STATEMENT:
        print_indent(depth);
        printf("Break\n");
        break;
    case NODE_CONTINUE_STATEMENT:
        print_indent(depth);
        printf("Continue\n");
        break;
    case NODE_MATCH_STATEMENT: {
        MatchStatementNode *match_node = (MatchStatementNode *)n;
        print_indent(depth);
        printf("Match\n");
        print_indent(depth + 2);
        printf("expression:\n");
        dump_expr(match_node->expression, depth + 4);
        for (ASTNode *arm = match_node->arms; arm; arm = arm->next) {
            MatchArmNode *match_arm = (MatchArmNode *)arm;
            print_indent(depth + 2);
            if (match_arm->variant_name) {
                printf("arm: %s.%s", match_arm->enum_name, match_arm->variant_name);
            } else {
                printf("arm: _");
            }
            if (match_arm->bindings) {
                printf("(");
                for (ASTNode *binding = match_arm->bindings;
                     binding; binding = binding->next) {
                    printf("%s", ((IdentifierNode *)binding)->name);
                    if (binding->next) printf(", ");
                }
                printf(")");
            }
            printf("\n");
            dump_stmt_list(match_arm->body, depth + 4);
        }
        break;
    }
    default:
        print_indent(depth);
        printf("(unknown stmt node type %d)\n", n->type);
        break;
    }
}

void print_ast(const ProgramNode *program) {
    printf("Program\n");
    for (ASTNode *node = program->imports; node; node = node->next) {
        if (node->type == NODE_IMPORT) {
            ImportNode *import_node = (ImportNode *)node;
            printf("  Import: %s", import_node->module_name);
            if (import_node->is_wildcard) {
                printf(".*");
            } else if (import_node->member) {
                printf(".%s", import_node->member);
            }
            if (import_node->alias) printf(" as %s", import_node->alias);
            printf("\n");
        }
    }
    for (ASTNode *node = program->traits; node; node = node->next) {
        if (node->type == NODE_TRAIT) {
            TraitNode *trait_node = (TraitNode *)node;
            printf("  Trait: %s\n", trait_node->name);
            for (ASTNode *method = trait_node->methods; method; method = method->next) {
                TraitMethodNode *signature = (TraitMethodNode *)method;
                printf("    Fn: %s(%s%s)\n", signature->name,
                       signature->self_is_reference
                           ? (signature->self_is_mutable ? "&mut self" : "&self")
                           : "self",
                       signature->param_types ? ", ..." : "");
            }
        }
    }
    for (ASTNode *node = program->impls; node; node = node->next) {
        if (node->type == NODE_IMPL) {
            ImplNode *impl_node = (ImplNode *)node;
            if (impl_node->trait_name) {
                printf("  Impl: %s for %s\n", impl_node->trait_name, impl_node->type_name);
            } else {
                printf("  Impl: %s (inherent)\n", impl_node->type_name);
            }
            for (ImplMethodLink *link = impl_node->methods; link; link = link->next) {
                const FunctionNode *method = link->function;
                printf("    Fn: %s\n",
                       method->original_name ? method->original_name : method->name);
            }
        }
    }
    for (ASTNode *node = program->enums; node; node = node->next) {
        if (node->type == NODE_ENUM) {
            EnumNode *enum_node = (EnumNode *)node;
            printf("  Enum: %s", enum_node->name);
            if (enum_node->type_params) {
                printf("<");
                for (ASTNode *type = enum_node->type_params; type; type = type->next) {
                    printf("%s", ((IdentifierNode *)type)->name);
                    if (type->next) printf(", ");
                }
                printf(">");
            }
            printf("\n");
            for (ASTNode *variant = enum_node->variants; variant; variant = variant->next) {
                if (variant->type != NODE_ENUM_VARIANT) continue;
                EnumVariantNode *enum_variant = (EnumVariantNode *)variant;
                print_indent(4);
                printf("Variant: %s", enum_variant->name);
                if (enum_variant->payload_types) {
                    printf("(");
                    for (ASTNode *type = enum_variant->payload_types;
                         type; type = type->next) {
                        print_var_type((VarTypeNode *)type);
                        if (type->next) printf(", ");
                    }
                    printf(")");
                }
                printf("\n");
            }
        }
    }
    for (ASTNode *node = program->structs; node; node = node->next) {
        if (node->type == NODE_STRUCT) {
            StructNode *struct_node = (StructNode *)node;
            printf("  Struct: %s", struct_node->name);
            if (struct_node->type_params) {
                printf("<");
                for (ASTNode *type = struct_node->type_params; type; type = type->next) {
                    printf("%s", ((IdentifierNode *)type)->name);
                    if (type->next) printf(", ");
                }
                printf(">");
            }
            printf("\n");
            for (ASTNode *field = struct_node->fields; field; field = field->next) {
                if (field->type == NODE_STRUCT_FIELD) {
                    StructFieldNode *struct_field = (StructFieldNode *)field;
                    print_indent(4);
                    printf("Field: %s : ", struct_field->name);
                    print_var_type(struct_field->field_type);
                    printf("\n");
                }
            }
        }
    }
    for (ASTNode *fn = program->functions; fn; fn = fn->next) {
        if (fn->type != NODE_FUNCTION) {
            continue;
        }
        FunctionNode *f = (FunctionNode *)fn;
        printf("  %sFunction: %s", f->is_extern ? "Extern " : "", f->name);
        if (f->is_variadic) printf(" [variadic]");
        if (f->type_params) {
            printf("<");
            for (ASTNode *type = f->type_params; type; type = type->next) {
                printf("%s", ((IdentifierNode *)type)->name);
                if (type->next) printf(", ");
            }
            printf(">");
        }
        if (f->return_type) {
            printf(" -> ");
            print_var_type(f->return_type);
        }
        printf("\n");

        ASTNode *p = f->params;
        ASTNode *pt = f->param_types;
        while (p || pt) {
            print_indent(4);
            printf("Param: ");
            if (p && p->type == NODE_IDENTIFIER) {
                printf("%s", ((IdentifierNode *)p)->name);
            } else {
                printf("?");
            }
            if (pt && pt->type == NODE_VAR_TYPE) {
                printf(" : ");
                print_var_type((VarTypeNode *)pt);
            }
            printf("\n");
            p = p ? p->next : NULL;
            pt = pt ? pt->next : NULL;
        }

        print_indent(4);
        printf("Body:\n");
        dump_stmt_list(f->body, 6);
    }
}

// 创建程序节点
ProgramNode *create_program() {
    ProgramNode *program = (ProgramNode *)calloc(1, sizeof(ProgramNode));
    if (!program) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    program->base.type = NODE_PROGRAM;
    program->base.next = NULL;
    program->imports = NULL;
    program->enums = NULL;
    program->structs = NULL;
    program->constants = NULL;
    program->functions = NULL;
    program->traits = NULL;
    program->impls = NULL;
    return program;
}

ImportNode *create_import(
    const char *module_name, const char *member, const char *alias, int is_wildcard,
    const char *filename, int line, int column) {
    ImportNode *import_node = (ImportNode *)calloc(1, sizeof(ImportNode));
    if (!import_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    import_node->base.type = NODE_IMPORT;
    import_node->base.next = NULL;
    import_node->module_name = strdup(module_name);
    import_node->member = member ? strdup(member) : NULL;
    import_node->alias = alias ? strdup(alias) : NULL;
    import_node->is_wildcard = is_wildcard;
    import_node->filename = strdup(filename);
    import_node->line = line;
    import_node->column = column;
    return import_node;
}

// 创建函数节点
FunctionNode *create_function(char *name) {
    FunctionNode *function = (FunctionNode *)calloc(1, sizeof(FunctionNode));
    if (!function) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    function->base.type = NODE_FUNCTION;
    function->base.next = NULL;
    function->name = strdup(name);
    function->original_name = NULL;
    function->filename = NULL;
    function->line = 0;
    function->column = 0;
    function->is_extern = 0;
    function->is_variadic = 0;
    function->is_pub = 0;
    function->attributes = NULL;
    function->type_params = NULL;
    function->params = NULL;
    function->param_types = NULL;
    function->body = NULL;
    function->return_type = NULL;
    return function;
}

// 创建枚举声明节点，成员稍后通过 add_enum_variant 追加。
EnumNode *create_enum(char *name) {
    EnumNode *enum_node = (EnumNode *)calloc(1, sizeof(EnumNode));
    if (!enum_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    enum_node->base.type = NODE_ENUM;
    enum_node->base.next = NULL;
    enum_node->name = strdup(name);
    enum_node->type_params = NULL;
    enum_node->variants = NULL;
    enum_node->has_payload = 0;
    enum_node->is_pub = 0;
    return enum_node;
}

// 追加一个泛型类型参数。
void add_enum_type_param(EnumNode *enum_node, IdentifierNode *type_param) {
    if (!enum_node->type_params) {
        enum_node->type_params = (ASTNode *)type_param;
        return;
    }

    ASTNode *current = enum_node->type_params;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type_param;
}

// 创建一个枚举成员声明；载荷类型后续由 add_enum_variant_payload 追加。
EnumVariantNode *create_enum_variant(char *name) {
    EnumVariantNode *variant = (EnumVariantNode *)calloc(1, sizeof(EnumVariantNode));
    if (!variant) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    variant->base.type = NODE_ENUM_VARIANT;
    variant->base.next = NULL;
    variant->name = strdup(name);
    if (!variant->name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    variant->payload_types = NULL;
    variant->tag = 0;
    variant->field_index = 0;
    return variant;
}

// 创建结构体声明节点，字段稍后通过 add_struct_field 追加。
StructNode *create_struct(char *name) {
    StructNode *struct_node = (StructNode *)calloc(1, sizeof(StructNode));
    if (!struct_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    struct_node->base.type = NODE_STRUCT;
    struct_node->base.next = NULL;
    struct_node->name = strdup(name);
    struct_node->type_params = NULL;
    struct_node->fields = NULL;
    struct_node->is_tagged_enum = 0;
    struct_node->tagged_enum_name = NULL;
    struct_node->is_pub = 0;
    struct_node->attributes = NULL;
    return struct_node;
}

// 创建结构体字段声明节点，接管 field_type 的所有权。
StructFieldNode *create_struct_field(char *name, VarTypeNode *field_type) {
    StructFieldNode *field = (StructFieldNode *)calloc(1, sizeof(StructFieldNode));
    if (!field) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    field->base.type = NODE_STRUCT_FIELD;
    field->base.next = NULL;
    field->name = strdup(name);
    field->field_type = field_type;
    field->llvm_index = 0;
    return field;
}

AttributeNode *create_attribute(const char *name, const char *filename,
                                int line, int column) {
    AttributeNode *attribute =
        (AttributeNode *)calloc(1, sizeof(AttributeNode));
    if (!attribute) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    attribute->name = strdup(name);
    if (!attribute->name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    attribute->filename = filename;
    attribute->line = line;
    attribute->column = column;
    return attribute;
}

AttributeNode *clone_attributes(const AttributeNode *attributes) {
    AttributeNode *head = NULL;
    AttributeNode **tail = &head;
    for (const AttributeNode *source = attributes; source; source = source->next) {
        AttributeNode *copy = create_attribute(
            source->name, source->filename, source->line, source->column);
        copy->int_value = source->int_value;
        if (source->string_value) {
            copy->string_value = strdup(source->string_value);
            if (!copy->string_value) {
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                exit(1);
            }
        }
        *tail = copy;
        tail = &copy->next;
    }
    return head;
}

void free_attributes(AttributeNode *attributes) {
    while (attributes) {
        AttributeNode *next = attributes->next;
        free(attributes->name);
        free(attributes->string_value);
        free(attributes);
        attributes = next;
    }
}

AttributeNode *find_attribute(const AttributeNode *attributes, const char *name) {
    for (const AttributeNode *attribute = attributes; attribute;
         attribute = attribute->next) {
        if (strcmp(attribute->name, name) == 0) return (AttributeNode *)attribute;
    }
    return NULL;
}

int tap_struct_is_packed(const StructNode *structure) {
    return structure && find_attribute(structure->attributes, "packed") != NULL;
}

unsigned tap_align_attribute(const AttributeNode *attributes) {
    AttributeNode *attribute = find_attribute(attributes, "align");
    return attribute ? (unsigned)attribute->int_value : 0;
}

const char *tap_section_attribute(const AttributeNode *attributes) {
    AttributeNode *attribute = find_attribute(attributes, "section");
    return attribute ? attribute->string_value : NULL;
}

// 创建结构体字面量节点，字段稍后通过 add_struct_init_field 追加。
StructLiteralNode *create_struct_literal(char *struct_name) {
    StructLiteralNode *literal = (StructLiteralNode *)calloc(1, sizeof(StructLiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_STRUCT_LITERAL;
    literal->base.next = NULL;
    literal->struct_name = strdup(struct_name);
    literal->type_arguments = NULL;
    literal->fields = NULL;
    return literal;
}

// 创建结构体初始化字段节点，接管 expression 的所有权。
StructInitFieldNode *create_struct_init_field(char *name, ASTNode *expression) {
    StructInitFieldNode *field =
        (StructInitFieldNode *)calloc(1, sizeof(StructInitFieldNode));
    if (!field) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    field->base.type = NODE_STRUCT_INIT_FIELD;
    field->base.next = NULL;
    field->name = strdup(name);
    field->expression = expression;
    return field;
}

// 创建标识符节点
IdentifierNode *create_identifier(char *name) {
    IdentifierNode *identifier = (IdentifierNode *)calloc(1, sizeof(IdentifierNode));
    if (!identifier) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    identifier->base.type = NODE_IDENTIFIER;
    identifier->base.next = NULL;
    identifier->name = strdup(name);
    identifier->enum_type_arguments = NULL;
    identifier->type_bounds = NULL;
    return identifier;
}

// 创建整数字面量节点
LiteralNode *create_int_literal(uint64_t value) {
    LiteralNode *literal = (LiteralNode *)calloc(1, sizeof(LiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_LITERAL;
    literal->base.next = NULL;
    literal->literal_type = LITERAL_I32;
    literal->integer_text = NULL;
    literal->value.int_value = value;
    return literal;
}

// 数字字符在指定进制下的值；不是该进制的合法数字时返回 -1。
static int literal_digit_value(char c, int base) {
    int value;
    if (c >= '0' && c <= '9') {
        value = c - '0';
    } else if (c >= 'a' && c <= 'f') {
        value = c - 'a' + 10;
    } else if (c >= 'A' && c <= 'F') {
        value = c - 'A' + 10;
    } else {
        return -1;
    }
    return value < base ? value : -1;
}

// 把 base 进制的数字串转成十进制字符串（malloc，调用方接管所有权）。
//
// 这里手写「乘 base 加一位」的十进制累加，而不是走 strtoull：十六进制的 u128 常量有
// 32 位数字，远超 64 位，strtoull 会静默截断成 ULLONG_MAX。而 integer_text 存在的
// 意义正是给 i128/u128 常量按十进制交给 LLVM。
static char *base_digits_to_decimal(const char *digits, int base) {
    size_t length = strlen(digits);
    // 每位最多贡献 2 个十进制位（二进制位太少、十六进制约 1.21 位），留足余量。
    char *buffer = (char *)calloc(length * 4 + 2, 1);
    if (!buffer) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    // 低位在 buffer[0]，最后统一反转。
    size_t used = 1;
    buffer[0] = '0';
    for (size_t i = 0; i < length; i++) {
        int carry = literal_digit_value(digits[i], base);
        for (size_t j = 0; j < used; j++) {
            int current = (buffer[j] - '0') * base + carry;
            buffer[j] = (char)('0' + current % 10);
            carry = current / 10;
        }
        while (carry > 0) {
            buffer[used++] = (char)('0' + carry % 10);
            carry /= 10;
        }
    }

    for (size_t i = 0; i < used / 2; i++) {
        char swap = buffer[i];
        buffer[i] = buffer[used - 1 - i];
        buffer[used - 1 - i] = swap;
    }
    buffer[used] = '\0';
    return buffer;
}

// 去掉数字分隔符 '_'，返回 malloc 的副本（调用方接管所有权）。
static char *strip_digit_separators(const char *text) {
    size_t length = strlen(text);
    char *clean = (char *)malloc(length + 1);
    if (!clean) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    size_t used = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] != '_') {
            clean[used++] = text[i];
        }
    }
    clean[used] = '\0';
    return clean;
}

LiteralNode *create_int_literal_text(const char *value) {
    // '_' 只是可读性糖，先剥掉：base 检测、进制归一化和 strtoull 都不用再管它。
    // 不剥的话 `1_000` 会在 '_' 处被 strtoull 截成 1。
    char *cleaned = strip_digit_separators(value);

    // 0x / 0o / 0b 前缀要归一化成十进制：integer_text 在 codegen 里是按十进制交给
    // LLVMConstIntOfStringAndSize 的，带前缀的原文喂进去只会得到 0。
    int base = 10;
    const char *digits = cleaned;
    if (cleaned[0] == '0' && cleaned[1] != '\0') {
        switch (cleaned[1]) {
            case 'x': case 'X': base = 16; digits = cleaned + 2; break;
            case 'o': case 'O': base = 8;  digits = cleaned + 2; break;
            case 'b': case 'B': base = 2;  digits = cleaned + 2; break;
            default: break;
        }
    }

    char *text;
    if (base == 10) {
        text = cleaned; // 直接接管
    } else {
        text = base_digits_to_decimal(digits, base);
        free(cleaned);
    }

    LiteralNode *literal = create_int_literal(strtoull(text, NULL, 10));
    literal->integer_text = text;
    return literal;
}

// 创建字符串字面量节点
LiteralNode *create_string_literal(char *value) {
    return create_string_literal_bytes(value, strlen(value));
}

// 带显式长度的字符串字面量。字符串转义可以产出 NUL，长度不能靠 strlen 推。
LiteralNode *create_string_literal_bytes(const char *value, size_t length) {
    LiteralNode *literal = (LiteralNode *)calloc(1, sizeof(LiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_LITERAL;
    literal->base.next = NULL;
    literal->literal_type = LITERAL_STRING;
    literal->integer_text = NULL;
    // 多留一字节给结尾 NUL：`string_value` 有些地方（调试打印、错误消息）当 C 字符串用。
    literal->value.string_value = (char *)malloc(length + 1);
    if (!literal->value.string_value) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    if (length) memcpy(literal->value.string_value, value, length);
    literal->value.string_value[length] = '\0';
    literal->string_length = length;
    return literal;
}

// 创建浮点数字面量节点
LiteralNode *create_float_literal(double value) {
    LiteralNode *literal = (LiteralNode *)calloc(1, sizeof(LiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_LITERAL;
    literal->base.next = NULL;
    literal->literal_type = LITERAL_FLOAT;
    literal->integer_text = NULL;
    literal->value.float_value = value;
    return literal;
}

// 创建布尔字面量节点
LiteralNode *create_bool_literal(int value) {
    LiteralNode *literal = (LiteralNode *)calloc(1, sizeof(LiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_LITERAL;
    literal->base.next = NULL;
    literal->literal_type = LITERAL_BOOL;
    literal->integer_text = NULL;
    literal->value.bool_value = value;
    return literal;
}

// 创建 null 字面量。类型由上下文（目标 *T）决定，这里只标记字面量种类。
LiteralNode *create_null_literal(void) {
    LiteralNode *literal = (LiteralNode *)calloc(1, sizeof(LiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_LITERAL;
    literal->base.next = NULL;
    literal->literal_type = LITERAL_NULL;
    literal->integer_text = NULL;
    return literal;
}

// 创建 Unicode 字符（码点）字面量节点。
LiteralNode *create_char_literal(uint32_t value) {
    LiteralNode *literal = (LiteralNode *)calloc(1, sizeof(LiteralNode));
    if (!literal) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    literal->base.type = NODE_LITERAL;
    literal->base.next = NULL;
    literal->literal_type = LITERAL_CHAR;
    literal->integer_text = NULL;
    literal->value.char_value = value;
    return literal;
}

// 创建返回语句节点
ReturnNode *create_return(ASTNode *expression) {
    ReturnNode *return_node = (ReturnNode *)calloc(1, sizeof(ReturnNode));
    if (!return_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    return_node->base.type = NODE_RETURN;
    return_node->base.next = NULL;
    return_node->expression = expression;
    return return_node;
}

// 创建二元操作节点
BinaryOpNode *create_binary_op(enum BinaryOpType op_type, ASTNode *left, ASTNode *right) {
    BinaryOpNode *binary_op = (BinaryOpNode *)calloc(1, sizeof(BinaryOpNode));
    if (!binary_op) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    binary_op->base.type = NODE_BINARY_OP;
    binary_op->base.next = NULL;
    binary_op->op_type = op_type;
    binary_op->left = left;
    binary_op->right = right;
    return binary_op;
}

// 创建取地址表达式节点，并接管 target 的所有权。
ReferenceNode *create_reference(ASTNode *target, int is_mutable) {
    ReferenceNode *reference = (ReferenceNode *)calloc(1, sizeof(ReferenceNode));
    if (!reference) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    reference->base.type = NODE_REFERENCE;
    reference->base.next = NULL;
    reference->target = target;
    reference->is_mutable = is_mutable ? 1 : 0;
    return reference;
}

// 创建解引用表达式节点（`*p`），并接管 operand 的所有权。
DereferenceNode *create_dereference(ASTNode *operand) {
    DereferenceNode *dereference = (DereferenceNode *)calloc(1, sizeof(DereferenceNode));
    if (!dereference) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    dereference->base.type = NODE_DEREFERENCE;
    dereference->base.next = NULL;
    dereference->operand = operand;
    return dereference;
}

// 创建 sizeof(T) 表达式节点，并接管 operand_type 的所有权。
SizeofNode *create_sizeof(VarTypeNode *operand_type) {
    SizeofNode *size_expression = (SizeofNode *)calloc(1, sizeof(SizeofNode));
    if (!size_expression) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    size_expression->base.type = NODE_SIZEOF;
    size_expression->base.next = NULL;
    size_expression->operand_type = operand_type;
    return size_expression;
}

// 创建 alignof(T) 表达式节点，并接管 operand_type 的所有权。
AlignofNode *create_alignof(VarTypeNode *operand_type) {
    AlignofNode *align_expression =
        (AlignofNode *)calloc(1, sizeof(AlignofNode));
    if (!align_expression) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    align_expression->base.type = NODE_ALIGNOF;
    align_expression->base.next = NULL;
    align_expression->operand_type = operand_type;
    return align_expression;
}

// 创建 offsetof(T, field) 表达式节点，接管 operand_type 并复制字段名。
OffsetofNode *create_offsetof(VarTypeNode *operand_type,
                              const char *field_name) {
    OffsetofNode *offset_expression =
        (OffsetofNode *)calloc(1, sizeof(OffsetofNode));
    if (!offset_expression) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    offset_expression->base.type = NODE_OFFSETOF;
    offset_expression->base.next = NULL;
    offset_expression->operand_type = operand_type;
    offset_expression->field_name = strdup(field_name ? field_name : "");
    if (!offset_expression->field_name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    return offset_expression;
}

// 创建一条内联汇编操作数，接管 expression 所有权并复制约束名。
AsmOperandNode *create_asm_operand(enum AsmOperandKind kind,
                                   const char *constraint,
                                   ASTNode *expression) {
    AsmOperandNode *operand =
        (AsmOperandNode *)calloc(1, sizeof(AsmOperandNode));
    if (!operand) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    operand->kind = kind;
    operand->constraint = strdup(constraint ? constraint : "");
    if (!operand->constraint) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    operand->expression = expression;
    operand->next = NULL;
    return operand;
}

// 创建 asm! 内联汇编语句节点，复制并接管模板字符串与操作数链表。
AsmNode *create_asm(const char *template, AsmOperandNode *operands) {
    AsmNode *asm_node = (AsmNode *)calloc(1, sizeof(AsmNode));
    if (!asm_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    asm_node->base.type = NODE_ASM;
    asm_node->base.next = NULL;
    asm_node->template = strdup(template ? template : "");
    if (!asm_node->template) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    asm_node->operands = operands;
    return asm_node;
}

// 创建显式类型转换节点，并接管 expression / target_type 的所有权。
CastNode *create_cast(ASTNode *expression, VarTypeNode *target_type) {
    CastNode *cast = (CastNode *)calloc(1, sizeof(CastNode));
    if (!cast) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    cast->base.type = NODE_CAST;
    cast->base.next = NULL;
    cast->expression = expression;
    cast->target_type = target_type;
    cast->filename = NULL;
    cast->line = 0;
    cast->column = 0;
    return cast;
}

// 创建变量类型节点
VarTypeNode *create_var_type(enum LiteralType type) {
    VarTypeNode *var_type = (VarTypeNode *)calloc(1, sizeof(VarTypeNode));
    if (!var_type) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    var_type->base.type = NODE_VAR_TYPE;
    var_type->base.next = NULL;
    var_type->type = type;
    var_type->enum_name = NULL;
    var_type->struct_name = NULL;
    var_type->type_arguments = NULL;
    var_type->is_array = 0;
    var_type->is_pointer = 0;
    var_type->is_slice = 0;
    var_type->is_reference = 0;
    var_type->reference_mutable = 0;
    var_type->is_function_pointer = 0;
    var_type->parameter_types = NULL;
    var_type->return_type = NULL;
    var_type->array_length = 0;
    var_type->element_type = NULL;
    return var_type;
}

// 创建枚举类型节点；枚举在 LLVM 中以 i32 形式存储。
VarTypeNode *create_enum_type(const char *name) {
    VarTypeNode *type = create_var_type(LITERAL_I32);
    type->enum_name = strdup(name);
    if (!type->enum_name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    return type;
}

// 创建结构体类型节点；结构体在 LLVM 中以具名 struct 降低。
VarTypeNode *create_struct_type(const char *name) {
    VarTypeNode *type = create_var_type(LITERAL_I32);
    type->struct_name = strdup(name);
    if (!type->struct_name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    return type;
}

// 创建可递归嵌套的数组类型节点。
VarTypeNode *create_array_type(VarTypeNode *element_type, uint64_t length) {
    VarTypeNode *type = create_var_type(element_type->type);
    if (element_type->enum_name) {
        type->enum_name = strdup(element_type->enum_name);
        if (!type->enum_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    if (element_type->struct_name) {
        type->struct_name = strdup(element_type->struct_name);
        if (!type->struct_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    type->is_array = 1;
    type->array_length = length;
    type->element_type = element_type;
    return type;
}

// 创建可递归嵌套的指针类型节点。
VarTypeNode *create_pointer_type(VarTypeNode *element_type) {
    VarTypeNode *type = create_var_type(element_type->type);
    if (element_type->enum_name) {
        type->enum_name = strdup(element_type->enum_name);
        if (!type->enum_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    if (element_type->struct_name) {
        type->struct_name = strdup(element_type->struct_name);
        if (!type->struct_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    type->is_pointer = 1;
    type->element_type = element_type;
    return type;
}

// 切片元素类型 `[T]`（裸切片）。
//
// 和指针一样沿用元素类型的标量种类做占位，真正的区分靠 is_slice。裸切片不是合法
// 值类型，只在解析 `&[T]` 的中间步骤出现，validate_var_type 会把没有引用的报错。
VarTypeNode *create_slice_type(VarTypeNode *element_type) {
    VarTypeNode *type = create_var_type(element_type->type);
    if (element_type->enum_name) {
        type->enum_name = strdup(element_type->enum_name);
        if (!type->enum_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    if (element_type->struct_name) {
        type->struct_name = strdup(element_type->struct_name);
        if (!type->struct_name) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            exit(1);
        }
    }
    type->is_slice = 1;
    type->element_type = element_type;
    return type;
}

// 切片借用 `&[T]` / `&mut [T]`：胖指针 `{ptr, len}`，is_pointer 保持 0。
VarTypeNode *create_slice_reference_type(VarTypeNode *element_type,
                                         int is_mutable) {
    VarTypeNode *type = create_slice_type(element_type);
    type->is_reference = 1;
    type->reference_mutable = is_mutable ? 1 : 0;
    return type;
}

// 创建借用类型节点 `&T` / `&mut T`。
//
// 表示上和 create_pointer_type 完全一致（is_pointer = 1），额外置 is_reference 让
// 类型比较和借用检查能把它和裸指针分开。这样 Codegen 一行都不用改。
//
// 例外是 `&[T]`：切片是胖指针，不能走单指针路径。这里把裸切片元素收拢成
// `&[T]` / `&mut [T]`（is_slice + is_reference，is_pointer = 0）。
VarTypeNode *create_reference_type(VarTypeNode *element_type, int is_mutable) {
    if (element_type && element_type->is_slice && !element_type->is_reference) {
        VarTypeNode *element = element_type->element_type;
        element_type->element_type = NULL;
        free_ast((ASTNode *)element_type);
        return create_slice_reference_type(element, is_mutable);
    }
    VarTypeNode *type = create_pointer_type(element_type);
    type->is_reference = 1;
    type->reference_mutable = is_mutable ? 1 : 0;
    return type;
}

// 创建函数指针类型节点。
//
// `type` 字段只是「标量种类」的占位：指针类型沿用元素类型的种类（`*i32` 的 type 是
// LITERAL_I32），这里沿用返回类型的种类，让 print 自动挑格式之类的旧路径不至于
// 拿到一个凭空的值。真正区分类型靠 is_function_pointer。
VarTypeNode *create_function_pointer_type(ASTNode *parameter_types,
                                          VarTypeNode *return_type) {
    VarTypeNode *type = create_var_type(return_type ? return_type->type : LITERAL_I32);
    type->is_function_pointer = 1;
    type->parameter_types = parameter_types;
    type->return_type = return_type;
    return type;
}

VarDeclNode *create_var_decl(
    char *name, VarTypeNode *type, ASTNode *expression, int is_const) {
    VarDeclNode *var_decl = (VarDeclNode *)calloc(1, sizeof(VarDeclNode));
    if (!var_decl) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    var_decl->base.type = NODE_VAR_DECL;
    var_decl->base.next = NULL;
    var_decl->name = strdup(name);
    var_decl->type = type;
    var_decl->expression = expression;
    var_decl->is_const = is_const;
    var_decl->is_pub = 0;
    var_decl->attributes = NULL;
    return var_decl;
}

AssignmentNode *create_assignment(const char *name, ASTNode *expression) {
    AssignmentNode *assignment = (AssignmentNode *)calloc(1, sizeof(AssignmentNode));
    if (!assignment) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    assignment->base.type = NODE_ASSIGNMENT;
    assignment->base.next = NULL;
    assignment->name = strdup(name);
    assignment->expression = expression;
    return assignment;
}

// 创建函数调用节点
ArrayLiteralNode *create_array_literal(void) {
    ArrayLiteralNode *array = (ArrayLiteralNode *)calloc(1, sizeof(ArrayLiteralNode));
    if (!array) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    array->base.type = NODE_ARRAY_LITERAL;
    return array;
}

void add_array_element(ArrayLiteralNode *array, ASTNode *element) {
    if (!array->elements) {
        array->elements = element;
    } else {
        ASTNode *current = array->elements;
        while (current->next) current = current->next;
        current->next = element;
    }
    array->count++;
}

void set_array_repeat(ArrayLiteralNode *array, uint64_t repeat_count) {
    array->is_repeat = 1;
    array->repeat_count = repeat_count;
}

IndexExpressionNode *create_index_expression(ASTNode *array, ASTNode *index) {
    IndexExpressionNode *expression =
        (IndexExpressionNode *)calloc(1, sizeof(IndexExpressionNode));
    if (!expression) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    expression->base.type = NODE_INDEX_EXPRESSION;
    expression->array = array;
    expression->index = index;
    return expression;
}

FieldAccessNode *create_field_access(ASTNode *object, const char *field) {
    FieldAccessNode *access =
        (FieldAccessNode *)calloc(1, sizeof(FieldAccessNode));
    if (!access) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    access->base.type = NODE_FIELD_ACCESS;
    access->object = object;
    access->field = strdup(field);
    return access;
}

IndexAssignmentNode *create_index_assignment(
    IndexExpressionNode *target, ASTNode *expression) {
    IndexAssignmentNode *assignment =
        (IndexAssignmentNode *)calloc(1, sizeof(IndexAssignmentNode));
    if (!assignment) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    assignment->base.type = NODE_INDEX_ASSIGNMENT;
    assignment->target = target;
    assignment->expression = expression;
    return assignment;
}

FieldAssignmentNode *create_field_assignment(
    FieldAccessNode *target, ASTNode *expression) {
    FieldAssignmentNode *assignment =
        (FieldAssignmentNode *)calloc(1, sizeof(FieldAssignmentNode));
    if (!assignment) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    assignment->base.type = NODE_FIELD_ASSIGNMENT;
    assignment->target = target;
    assignment->expression = expression;
    return assignment;
}

FunctionCallNode *create_function_call(const char *name) {
    FunctionCallNode *function_call = (FunctionCallNode *)calloc(1, sizeof(FunctionCallNode));
    if (!function_call) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    function_call->base.type = NODE_FUNCTION_CALL;
    function_call->base.next = NULL;
    function_call->filename = NULL;
    function_call->line = 0;
    function_call->column = 0;
    function_call->name = strdup(name);
    function_call->receiver = NULL;
    function_call->type_arguments = NULL;
    function_call->enum_type_arguments = NULL;
    function_call->arguments = NULL;
    function_call->forwards_variadic = 0;
    function_call->template_rewritten = 0;
    return function_call;
}

// 添加函数到程序
void add_function(ProgramNode *program, FunctionNode *function) {
    if (!program->functions) {                  // 如果程序中没有函数，直接添加
        program->functions = (ASTNode *)function;       
    } else {
        ASTNode *current = program->functions;
        while (current->next) {                 // 遍历到最后一个函数节点
            current = current->next;            
        }
        current->next = (ASTNode *)function;    // 将新函数添加到最后
    }
}

// 添加顶层常量到程序，保持源码中的声明顺序。
void add_constant(ProgramNode *program, VarDeclNode *constant) {
    if (!program->constants) {
        program->constants = (ASTNode *)constant;
        return;
    }

    ASTNode *current = program->constants;
    while (current->next) current = current->next;
    current->next = (ASTNode *)constant;
}

// 添加枚举到程序，保持源码声明顺序。
void add_enum(ProgramNode *program, EnumNode *enum_node) {
    if (!program->enums) {
        program->enums = (ASTNode *)enum_node;
        return;
    }

    ASTNode *current = program->enums;
    while (current->next) current = current->next;
    current->next = (ASTNode *)enum_node;
}

// 添加结构体到程序，保持源码声明顺序。
void add_struct(ProgramNode *program, StructNode *struct_node) {
    if (!program->structs) {
        program->structs = (ASTNode *)struct_node;
        return;
    }

    ASTNode *current = program->structs;
    while (current->next) current = current->next;
    current->next = (ASTNode *)struct_node;
}

// 向泛型结构体声明追加一个类型参数。
void add_struct_type_param(StructNode *struct_node, IdentifierNode *type_param) {
    if (!struct_node->type_params) {
        struct_node->type_params = (ASTNode *)type_param;
        return;
    }
    ASTNode *current = struct_node->type_params;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type_param;
}

// 向具名类型追加一个泛型实参。
void add_var_type_argument(VarTypeNode *type, VarTypeNode *type_argument) {
    if (!type->type_arguments) {
        type->type_arguments = (ASTNode *)type_argument;
        return;
    }
    ASTNode *current = type->type_arguments;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type_argument;
}

// 向结构体字面量追加一个泛型实参。
void add_struct_literal_type_argument(
    StructLiteralNode *literal, VarTypeNode *type_argument) {
    if (!literal->type_arguments) {
        literal->type_arguments = (ASTNode *)type_argument;
        return;
    }
    ASTNode *current = literal->type_arguments;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type_argument;
}

// 添加字段到结构体声明，保持源码中的字段顺序。
void add_struct_field(StructNode *struct_node, StructFieldNode *field) {
    if (!struct_node->fields) {
        struct_node->fields = (ASTNode *)field;
        return;
    }

    ASTNode *current = struct_node->fields;
    while (current->next) current = current->next;
    current->next = (ASTNode *)field;
}

// 添加初始化字段到结构体字面量，保持源码顺序。
void add_struct_init_field(StructLiteralNode *literal, StructInitFieldNode *field) {
    if (!literal->fields) {
        literal->fields = (ASTNode *)field;
        return;
    }

    ASTNode *current = literal->fields;
    while (current->next) current = current->next;
    current->next = (ASTNode *)field;
}

// 添加枚举成员到枚举声明，保持源码中的成员顺序。
void add_enum_variant(EnumNode *enum_node, EnumVariantNode *variant) {
    if (!enum_node->variants) {
        enum_node->variants = (ASTNode *)variant;
        return;
    }

    ASTNode *current = enum_node->variants;
    while (current->next) current = current->next;
    current->next = (ASTNode *)variant;
}

// 为枚举成员追加一个载荷类型；枚举是否带载荷由降级 pass 统一判定。
void add_enum_variant_payload(EnumVariantNode *variant, VarTypeNode *type) {
    if (!variant->payload_types) {
        variant->payload_types = (ASTNode *)type;
        return;
    }

    ASTNode *current = variant->payload_types;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type;
}

// 创建 match 解构语句节点。
MatchStatementNode *create_match_statement(ASTNode *expression) {
    MatchStatementNode *statement =
        (MatchStatementNode *)calloc(1, sizeof(MatchStatementNode));
    if (!statement) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    statement->base.type = NODE_MATCH_STATEMENT;
    statement->base.next = NULL;
    statement->expression = expression;
    statement->arms = NULL;
    return statement;
}

TryNode *create_try(ASTNode *inner) {
    TryNode *node = (TryNode *)calloc(1, sizeof(TryNode));
    if (!node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    node->base.type = NODE_TRY;
    node->base.next = NULL;
    node->inner = inner;
    node->filename = NULL;
    node->line = 0;
    node->column = 0;
    return node;
}

// 创建 match 分支；enum_name 与 variant_name 同时为 NULL 表示通配分支。
MatchArmNode *create_match_arm(char *enum_name, char *variant_name) {
    MatchArmNode *arm = (MatchArmNode *)calloc(1, sizeof(MatchArmNode));
    if (!arm) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    arm->base.type = NODE_MATCH_ARM;
    arm->base.next = NULL;
    arm->enum_name = enum_name ? strdup(enum_name) : NULL;
    arm->variant_name = variant_name ? strdup(variant_name) : NULL;
    if ((enum_name && !arm->enum_name) || (variant_name && !arm->variant_name)) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    arm->bindings = NULL;
    arm->body = NULL;
    arm->value = NULL;
    arm->filename = NULL;
    arm->line = 0;
    arm->column = 0;
    return arm;
}

void add_match_arm(MatchStatementNode *statement, MatchArmNode *arm) {
    if (!statement->arms) {
        statement->arms = (ASTNode *)arm;
        return;
    }

    ASTNode *current = statement->arms;
    while (current->next) current = current->next;
    current->next = (ASTNode *)arm;
}

void add_match_binding(MatchArmNode *arm, IdentifierNode *binding) {
    if (!arm->bindings) {
        arm->bindings = (ASTNode *)binding;
        return;
    }

    ASTNode *current = arm->bindings;
    while (current->next) current = current->next;
    current->next = (ASTNode *)binding;
}

void add_import(ProgramNode *program, ImportNode *import_node) {
    if (!program->imports) {
        program->imports = (ASTNode *)import_node;
        return;
    }

    ASTNode *current = program->imports;
    while (current->next) current = current->next;
    current->next = (ASTNode *)import_node;
}

// 添加参数到函数
void add_param(FunctionNode *function, IdentifierNode *param) {
    if (!function->params) {
        function->params = (ASTNode *)param;
    } else {
        ASTNode *current = function->params;
        while (current->next) {
            current = current->next;
        }
        current->next = (ASTNode *)param;
    }
}

// 向函数声明追加一个泛型类型参数。
void add_type_param(FunctionNode *function, IdentifierNode *type_param) {
    if (!function->type_params) {
        function->type_params = (ASTNode *)type_param;
        return;
    }
    ASTNode *current = function->type_params;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type_param;
}

// 添加参数类型到函数
void add_param_type(FunctionNode *function, VarTypeNode *type) {
    if (!function->param_types) {
        function->param_types = (ASTNode *)type;
    } else {
        ASTNode *current = function->param_types;
        while (current->next) {
            current = current->next;
        }
        current->next = (ASTNode *)type;
    }
}

// 添加语句到函数体
void add_statement(FunctionNode *function, ASTNode *statement) {
    if (!function->body) {
        function->body = statement;
    } else {
        ASTNode *current = function->body;
        while (current->next) {
            current = current->next;
        }
        current->next = statement;
    }
}

// 添加参数到函数调用
void add_argument(FunctionCallNode *function_call, ASTNode *argument) {
    if (!function_call->arguments) {
        function_call->arguments = argument;
    } else {
        ASTNode *current = function_call->arguments;
        while (current->next) {
            current = current->next;
        }
        current->next = argument;
    }
}

// 向函数调用追加一个显式泛型类型实参。
void add_type_argument(FunctionCallNode *function_call, VarTypeNode *type_argument) {
    append_type_argument(&function_call->type_arguments, type_argument);
}

// 把泛型实参追加到链表尾部；链表可能属于函数调用或标识符。
void append_type_argument(ASTNode **list, VarTypeNode *type_argument) {
    if (!*list) {
        *list = (ASTNode *)type_argument;
        return;
    }
    ASTNode *current = *list;
    while (current->next) current = current->next;
    current->next = (ASTNode *)type_argument;
}

// 把节点追加到任意 ASTNode 链表尾部。
static void append_node(ASTNode **list, ASTNode *node) {
    if (!*list) {
        *list = node;
        return;
    }
    ASTNode *current = *list;
    while (current->next) current = current->next;
    current->next = node;
}

// ---- trait / impl ----

TraitMethodNode *create_trait_method(
    const char *name, const char *filename, int line, int column) {
    TraitMethodNode *method = (TraitMethodNode *)calloc(1, sizeof(TraitMethodNode));
    if (!method) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    method->base.type = NODE_TRAIT_METHOD;
    method->base.next = NULL;
    method->name = strdup(name);
    method->has_self = 0;
    method->self_is_reference = 0;
    method->self_is_mutable = 0;
    method->param_types = NULL;
    method->return_type = NULL;
    method->filename = strdup(filename);
    method->line = line;
    method->column = column;
    return method;
}

TraitNode *create_trait(const char *name, const char *filename, int line, int column) {
    TraitNode *trait_node = (TraitNode *)calloc(1, sizeof(TraitNode));
    if (!trait_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    trait_node->base.type = NODE_TRAIT;
    trait_node->base.next = NULL;
    trait_node->name = strdup(name);
    trait_node->methods = NULL;
    trait_node->is_pub = 0;
    trait_node->filename = strdup(filename);
    trait_node->line = line;
    trait_node->column = column;
    return trait_node;
}

ImplNode *create_impl(
    const char *trait_name, const char *type_name,
    const char *filename, int line, int column) {
    ImplNode *impl_node = (ImplNode *)calloc(1, sizeof(ImplNode));
    if (!impl_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    impl_node->base.type = NODE_IMPL;
    impl_node->base.next = NULL;
    // 固有 impl（`impl Type { }`）没有 trait，这里留 NULL，所有读它的地方都要容忍。
    impl_node->trait_name = trait_name ? strdup(trait_name) : NULL;
    impl_node->type_name = strdup(type_name);
    impl_node->type_params = NULL;
    impl_node->methods = NULL;
    impl_node->filename = strdup(filename);
    impl_node->line = line;
    impl_node->column = column;
    return impl_node;
}

void add_trait(ProgramNode *program, TraitNode *trait_node) {
    append_node(&program->traits, (ASTNode *)trait_node);
}

void add_impl(ProgramNode *program, ImplNode *impl_node) {
    append_node(&program->impls, (ASTNode *)impl_node);
}

void add_trait_method(TraitNode *trait_node, TraitMethodNode *method) {
    append_node(&trait_node->methods, (ASTNode *)method);
}

void add_trait_method_param_type(TraitMethodNode *method, VarTypeNode *type) {
    append_type_argument(&method->param_types, type);
}

void add_impl_method(ImplNode *impl_node, FunctionNode *function) {
    ImplMethodLink *link = (ImplMethodLink *)calloc(1, sizeof(ImplMethodLink));
    if (!link) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    link->function = function;
    link->next = NULL;
    ImplMethodLink **tail = &impl_node->methods;
    while (*tail) tail = &(*tail)->next;
    *tail = link;
}

void add_type_param_bound(IdentifierNode *type_param, VarTypeNode *bound) {
    append_type_argument(&type_param->type_bounds, bound);
}

// 创建条件语句节点
IfStatementNode *create_if_statement(ASTNode *condition, ASTNode *consequence, ASTNode *alternative) {
    IfStatementNode *if_node = (IfStatementNode *)calloc(1, sizeof(IfStatementNode));
    if (!if_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    if_node->base.type = NODE_IF_STATEMENT;
    if_node->base.next = NULL;
    if_node->condition = condition;
    if_node->consequence = consequence;
    if_node->alternative = alternative;
    return if_node;
}

ForStatementNode *create_for_statement(
    ASTNode *initializer, ASTNode *condition, ASTNode *update, ASTNode *body) {
    ForStatementNode *for_node = (ForStatementNode *)calloc(1, sizeof(ForStatementNode));
    if (!for_node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    for_node->base.type = NODE_FOR_STATEMENT;
    for_node->base.next = NULL;
    for_node->initializer = initializer;
    for_node->condition = condition;
    for_node->update = update;
    for_node->body = body;
    return for_node;
}

static ASTNode *create_control_statement(enum NodeType type) {
    ASTNode *node = (ASTNode *)calloc(1, sizeof(ASTNode));
    if (!node) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    node->type = type;
    node->next = NULL;
    return node;
}

ASTNode *create_break_statement(void) {
    return create_control_statement(NODE_BREAK_STATEMENT);
}

ASTNode *create_continue_statement(void) {
    return create_control_statement(NODE_CONTINUE_STATEMENT);
}

// 释放AST节点
void free_ast(ASTNode *node) {
    if (!node) return;

    // 递归释放下一个节点
    free_ast(node->next);

    // 根据节点类型释放特定数据
    switch (node->type) {
        case NODE_PROGRAM: {
            ProgramNode *program = (ProgramNode *)node;
            free_ast(program->imports);
            free_ast(program->enums);
            free_ast(program->structs);
            free_ast(program->constants);
            free_ast(program->functions);
            free_ast(program->traits);
            free_ast(program->impls);
            break;
        }
        case NODE_IMPORT: {
            ImportNode *import_node = (ImportNode *)node;
            free(import_node->module_name);
            free(import_node->member);
            free(import_node->alias);
            free(import_node->filename);
            break;
        }
        case NODE_FUNCTION: {
            FunctionNode *function = (FunctionNode *)node;
            free(function->name);
            free(function->filename);
            free_attributes(function->attributes);
            free_ast(function->type_params);
            free_ast(function->params);
            free_ast(function->param_types);
            free_ast(function->body);
            free_ast((ASTNode *)function->return_type);
            break;
        }
        case NODE_ENUM: {
            EnumNode *enum_node = (EnumNode *)node;
            free(enum_node->name);
            free_ast(enum_node->type_params);
            free_ast(enum_node->variants);
            break;
        }
        case NODE_ENUM_VARIANT: {
            EnumVariantNode *variant = (EnumVariantNode *)node;
            free(variant->name);
            free_ast(variant->payload_types);
            break;
        }
        case NODE_MATCH_STATEMENT: {
            MatchStatementNode *statement = (MatchStatementNode *)node;
            free_ast(statement->expression);
            free_ast(statement->arms);
            break;
        }
        case NODE_TRY: {
            TryNode *try_node = (TryNode *)node;
            free_ast(try_node->inner);
            free(try_node->filename);
            break;
        }
        case NODE_TRAIT: {
            TraitNode *trait_node = (TraitNode *)node;
            free(trait_node->name);
            free_ast(trait_node->methods);
            free(trait_node->filename);
            break;
        }
        case NODE_TRAIT_METHOD: {
            TraitMethodNode *method = (TraitMethodNode *)node;
            free(method->name);
            free_ast(method->param_types);
            free_ast((ASTNode *)method->return_type);
            free(method->filename);
            break;
        }
        case NODE_IMPL: {
            ImplNode *impl_node = (ImplNode *)node;
            free(impl_node->trait_name);
            free(impl_node->type_name);
            // impl 头里的类型参数是这里独有的副本（方法那份是克隆出来的），要自己释放。
            free_ast(impl_node->type_params);
            // methods 只是引用，函数本身由 ProgramNode.functions 拥有，这里只释放链表节点。
            ImplMethodLink *link = impl_node->methods;
            while (link) {
                ImplMethodLink *next = link->next;
                free(link);
                link = next;
            }
            free(impl_node->filename);
            break;
        }
        case NODE_MATCH_ARM: {
            MatchArmNode *arm = (MatchArmNode *)node;
            free(arm->enum_name);
            free(arm->variant_name);
            free(arm->filename);
            free_ast(arm->bindings);
            free_ast(arm->body);
            free_ast(arm->value);
            break;
        }
        case NODE_STRUCT: {
            StructNode *struct_node = (StructNode *)node;
            free(struct_node->name);
            free_attributes(struct_node->attributes);
            free_ast(struct_node->type_params);
            free_ast(struct_node->fields);
            free(struct_node->tagged_enum_name);
            break;
        }
        case NODE_STRUCT_FIELD: {
            StructFieldNode *field = (StructFieldNode *)node;
            free(field->name);
            free_ast((ASTNode *)field->field_type);
            break;
        }
        case NODE_STRUCT_LITERAL: {
            StructLiteralNode *literal = (StructLiteralNode *)node;
            free(literal->struct_name);
            free_ast(literal->type_arguments);
            free_ast(literal->fields);
            break;
        }
        case NODE_STRUCT_INIT_FIELD: {
            StructInitFieldNode *field = (StructInitFieldNode *)node;
            free(field->name);
            free_ast(field->expression);
            break;
        }
        case NODE_IDENTIFIER: {
            IdentifierNode *identifier = (IdentifierNode *)node;
            free(identifier->name);
            free_ast(identifier->enum_type_arguments);
            free_ast(identifier->type_bounds);
            break;
        }
        case NODE_LITERAL: {
            LiteralNode *literal = (LiteralNode *)node;
            if (literal->literal_type == LITERAL_STRING) {
                free(literal->value.string_value);
            }
            free(literal->integer_text);
            break;
        }
        case NODE_RETURN: {
            ReturnNode *return_node = (ReturnNode *)node;
            free_ast(return_node->expression);
            break;
        }
        case NODE_BINARY_OP: {
            BinaryOpNode *binary_op = (BinaryOpNode *)node;
            free_ast(binary_op->left);
            free_ast(binary_op->right);
            break;
        }
        case NODE_REFERENCE:
            free_ast(((ReferenceNode *)node)->target);
            break;
        case NODE_DEREFERENCE:
            free_ast(((DereferenceNode *)node)->operand);
            break;
        case NODE_SIZEOF:
            free_ast((ASTNode *)((SizeofNode *)node)->operand_type);
            break;
        case NODE_ALIGNOF:
            free_ast((ASTNode *)((AlignofNode *)node)->operand_type);
            break;
        case NODE_OFFSETOF:
            free_ast((ASTNode *)((OffsetofNode *)node)->operand_type);
            free(((OffsetofNode *)node)->field_name);
            break;
        case NODE_ASM: {
            AsmNode *asm_node = (AsmNode *)node;
            free(asm_node->template);
            AsmOperandNode *operand = asm_node->operands;
            while (operand) {
                AsmOperandNode *next = operand->next;
                free(operand->constraint);
                free_ast(operand->expression);
                free(operand);
                operand = next;
            }
            break;
        }
        case NODE_CAST: {
            CastNode *cast = (CastNode *)node;
            free_ast(cast->expression);
            free_ast((ASTNode *)cast->target_type);
            free(cast->filename);
            break;
        }
        case NODE_VAR_TYPE: {
            // 数组类型递归拥有它的元素类型。
            VarTypeNode *var_type = (VarTypeNode *)node;
            free(var_type->enum_name);
            free(var_type->struct_name);
            free_ast(var_type->type_arguments);
            free_ast((ASTNode *)var_type->element_type);
            free_ast(var_type->parameter_types);
            free_ast((ASTNode *)var_type->return_type);
            break;
        }
        case NODE_VAR_DECL: {
            VarDeclNode *var_decl = (VarDeclNode *)node;
            free(var_decl->name);
            free_attributes(var_decl->attributes);
            free_ast((ASTNode *)var_decl->type);
            free_ast(var_decl->expression);
            break;
        }
        case NODE_ASSIGNMENT: {
            AssignmentNode *assignment = (AssignmentNode *)node;
            free(assignment->name);
            free_ast(assignment->expression);
            break;
        }
        case NODE_ARRAY_LITERAL: {
            ArrayLiteralNode *array = (ArrayLiteralNode *)node;
            free_ast(array->elements);
            break;
        }
        case NODE_INDEX_EXPRESSION: {
            IndexExpressionNode *index = (IndexExpressionNode *)node;
            free_ast(index->array);
            free_ast(index->index);
            break;
        }
        case NODE_FIELD_ACCESS: {
            FieldAccessNode *access = (FieldAccessNode *)node;
            free_ast(access->object);
            free(access->field);
            free(access->filename);
            break;
        }
        case NODE_INDEX_ASSIGNMENT: {
            IndexAssignmentNode *assignment = (IndexAssignmentNode *)node;
            free_ast((ASTNode *)assignment->target);
            free_ast(assignment->expression);
            break;
        }
        case NODE_FIELD_ASSIGNMENT: {
            FieldAssignmentNode *assignment = (FieldAssignmentNode *)node;
            free_ast((ASTNode *)assignment->target);
            free_ast(assignment->expression);
            break;
        }
        case NODE_FUNCTION_CALL: {
            FunctionCallNode *function_call = (FunctionCallNode *)node;
            free(function_call->name);
            free_ast(function_call->receiver);
            free(function_call->filename);
            free_ast(function_call->type_arguments);
            free_ast(function_call->enum_type_arguments);
            free_ast(function_call->arguments);
            break;
        }
        case NODE_IF_STATEMENT: {
            IfStatementNode *if_node = (IfStatementNode *)node;
            free_ast(if_node->condition);
            free_ast(if_node->consequence);
            free_ast(if_node->alternative);
            break;
        }
        case NODE_FOR_STATEMENT: {
            ForStatementNode *for_node = (ForStatementNode *)node;
            free_ast(for_node->initializer);
            free_ast(for_node->condition);
            free_ast(for_node->update);
            free_ast(for_node->body);
            break;
        }
        default:
            break;
    }

    // 释放缓存的完整类型。VarTypeNode 本身也是 ASTNode，递归 free_ast 会继续
    // 释放它的 element_type。
    free_ast((ASTNode *)node->resolved_type);

    // 释放节点本身
    free(node);
}
