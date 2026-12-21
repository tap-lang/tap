// 符号导出：把 parse_program 得到的 AST 序列化成 JSON，供语言服务器建索引。
//
// 刻意只依赖 lexer / parser / ast，不碰 codegen / LLVM：调用方在模块合并、
// prelude 注入、单态化之前调用，此时 AST 里的名字和位置与用户源码一一对应。

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "lsp_dump.h"
#include "helpers.h"
#include "lexer.h"
#include "parser.h"

#define JSON_VERSION 2

// ---------------------------------------------------------------- JSON 基础

// 输出一个 JSON 字符串；NULL 输出 null。控制字符和 JSON 元字符按规范转义。
static void json_string(const char *s) {
    if (!s) {
        fputs("null", stdout);
        return;
    }
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  fputs("\\\"", stdout); break;
            case '\\': fputs("\\\\", stdout); break;
            case '\n': fputs("\\n", stdout); break;
            case '\r': fputs("\\r", stdout); break;
            case '\t': fputs("\\t", stdout); break;
            default:
                if (*p < 0x20) printf("\\u%04x", *p);
                else putchar(*p);
        }
    }
    putchar('"');
}

static const char *scalar_type_name(enum LiteralType type) {
    switch (type) {
        case LITERAL_INT:    return "int";
        case LITERAL_UINT:   return "uint";
        case LITERAL_I8:     return "i8";
        case LITERAL_U8:     return "u8";
        case LITERAL_I16:    return "i16";
        case LITERAL_U16:    return "u16";
        case LITERAL_I32:    return "i32";
        case LITERAL_U32:    return "u32";
        case LITERAL_I64:    return "i64";
        case LITERAL_U64:    return "u64";
        case LITERAL_I128:   return "i128";
        case LITERAL_U128:   return "u128";
        case LITERAL_FLOAT:  return "float";
        case LITERAL_F32:    return "f32";
        case LITERAL_F64:    return "f64";
        case LITERAL_STRING: return "String";
        case LITERAL_C_STRING: return "c_string";
        case LITERAL_BOOL:   return "bool";
        case LITERAL_CHAR:   return "char";
        case LITERAL_NULL:   return "null";
        case LITERAL_VOID:   return "void";
        default:             return "?";
    }
}

// 把类型渲染成源码里能写出来的样子，作为符号的 detail。
//
// 泛型要带上实参（`Vec<i32>`），否则 `let v: Vec<i32>` 悬停出来只是 `Vec`，
// 用户还得自己回去看声明。递归深度由嵌套的类型表达式决定，正常源码不会很深。
static void render_type(const VarTypeNode *t, char *buf, size_t size);
static void render_type_list(ASTNode *head, char *buf, size_t size);

static void render_type_list(ASTNode *head, char *buf, size_t size) {
    if (size) buf[0] = '\0';
    size_t used = 0;
    for (ASTNode *arg = head; arg && used < size; arg = arg->next) {
        char part[160];
        render_type((const VarTypeNode *)arg, part, sizeof(part));
        int written = snprintf(buf + used, size - used, "%s%s", used ? ", " : "", part);
        if (written < 0 || (size_t)written >= size - used) break;
        used += (size_t)written;
    }
}

static void render_type(const VarTypeNode *t, char *buf, size_t size) {
    if (!t || size == 0) {
        if (size) buf[0] = '\0';
        return;
    }
    if (t->struct_name || t->enum_name) {
        const char *name = t->struct_name ? t->struct_name : t->enum_name;
        if (t->type_arguments) {
            char args[192];
            render_type_list(t->type_arguments, args, sizeof(args));
            snprintf(buf, size, "%s<%s>", name, args);
        } else {
            snprintf(buf, size, "%s", name);
        }
        return;
    }
    if (t->is_function_pointer) {
        char params[192];
        render_type_list(t->parameter_types, params, sizeof(params));
        char result[160];
        render_type(t->return_type, result, sizeof(result));
        snprintf(buf, size, "fn pointer(%s)%s%s", params,
                 (result[0] ? ": " : ""), result);
        return;
    }
    if (t->is_array && t->element_type) {
        char elem[128];
        render_type(t->element_type, elem, sizeof(elem));
        snprintf(buf, size, "[%s; %llu]", elem,
                 (unsigned long long)t->array_length);
        return;
    }
    if (t->is_pointer && t->element_type) {
        char elem[128];
        render_type(t->element_type, elem, sizeof(elem));
        if (t->is_reference)
            snprintf(buf, size, "&%s%s", t->reference_mutable ? "mut " : "", elem);
        else
            snprintf(buf, size, "*%s", elem);
        return;
    }
    snprintf(buf, size, "%s", scalar_type_name(t->type));
}

typedef struct {
    const char *file;
    unsigned line;
    unsigned column;
} Pos;

// 统一取节点位置：有专门位置字段的声明优先用它，否则回落到 base.loc；
// file 缺失时回落到命令行传入的输入文件。
static Pos pos_of(const ASTNode *node, int line, int column, const char *fallback_file) {
    Pos p;
    p.file = node->loc.file ? node->loc.file : fallback_file;
    if (line > 0) {
        p.line = (unsigned)line;
        p.column = (unsigned)column;
    } else {
        p.line = node->loc.line;
        p.column = node->loc.column;
    }
    return p;
}

// parser 只给顶层声明和语句/表达式盖位置戳，字段、变体、参数这些叶子节点没有位置。
// 回落到所属声明的起点，避免给 LSP 无效的 0:0。
static Pos pos_or_parent(Pos child, Pos parent) {
    return child.line ? child : parent;
}

// ---------------------------------------------------------------- 声明符号

// 输出一条符号，逗号由调用方用 first 标志管理（symbols 是扁平数组）。
static void emit_symbol(int *first, const char *name, const char *kind,
                        const char *detail, const char *container,
                        int is_pub, int is_extern, Pos pos) {
    if (!*first) fputs(",\n", stdout);
    *first = 0;

    fputs("    {\"name\": ", stdout);
    json_string(name);
    fputs(",\n      \"kind\": ", stdout);
    json_string(kind);
    fputs(",\n      \"line\": ", stdout);
    printf("%u", pos.line);
    fputs(",\n      \"column\": ", stdout);
    printf("%u", pos.column);
    if (detail) {
        fputs(",\n      \"detail\": ", stdout);
        json_string(detail);
    }
    if (container) {
        fputs(",\n      \"container\": ", stdout);
        json_string(container);
    }
    if (is_pub) fputs(",\n      \"isPub\": true", stdout);
    if (is_extern) fputs(",\n      \"isExtern\": true", stdout);
    fputs("\n    }", stdout);
}

static void emit_symbols(const ProgramNode *program, const char *input_file) {
    fputs("  \"symbols\": [\n", stdout);
    int first = 1;

    // 函数（含 extern）：签名带上参数，参数单独作为符号输出。
    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *f = (FunctionNode *)node;
        const char *name = f->original_name ? f->original_name : f->name;
        Pos fn_pos = pos_of(node, f->line, f->column, input_file);

        char params_text[384] = "";
        size_t params_len = 0;
        char ret[128];
        render_type(f->return_type, ret, sizeof(ret));

        for (ASTNode *p = f->params, *pt = f->param_types;
             p && pt;
             p = p->next, pt = pt->next) {
            if (p->type != NODE_IDENTIFIER) continue;
            char pdetail[160];
            render_type((VarTypeNode *)pt, pdetail, sizeof(pdetail));
            if (params_len + 1 < sizeof(params_text)) {
                const char *sep = params_len ? ", " : "";
                int written = snprintf(params_text + params_len,
                                       sizeof(params_text) - params_len,
                                       "%s%s: %s", sep,
                                       ((IdentifierNode *)p)->name, pdetail);
                if (written > 0) {
                    params_len += (size_t)written;
                    if (params_len >= sizeof(params_text))
                        params_text[sizeof(params_text) - 1] = '\0';
                }
            }
        }

        char detail[640];
        snprintf(detail, sizeof(detail), "fn %s(%s): %s", name, params_text, ret);
        emit_symbol(&first, name, f->is_extern ? "extern_function" : "function",
                    detail, NULL, f->is_pub, f->is_extern, fn_pos);

        for (ASTNode *p = f->params, *pt = f->param_types;
             p && pt;
             p = p->next, pt = pt->next) {
            if (p->type != NODE_IDENTIFIER) continue;
            IdentifierNode *param = (IdentifierNode *)p;
            char pdetail[160];
            render_type((VarTypeNode *)pt, pdetail, sizeof(pdetail));
            emit_symbol(&first, param->name, "param", pdetail, name, 0, 0,
                        pos_or_parent(pos_of((ASTNode *)param, 0, 0, input_file), fn_pos));
        }
    }

    // 结构体及其字段。
    for (ASTNode *node = program->structs; node; node = node->next) {
        if (node->type != NODE_STRUCT) continue;
        StructNode *s = (StructNode *)node;
        Pos struct_pos = pos_of(node, 0, 0, input_file);
        char detail[128];
        snprintf(detail, sizeof(detail), "struct %s", s->name);
        emit_symbol(&first, s->name, "struct", detail, NULL, s->is_pub, 0, struct_pos);

        for (ASTNode *field = s->fields; field; field = field->next) {
            if (field->type != NODE_STRUCT_FIELD) continue;
            StructFieldNode *sf = (StructFieldNode *)field;
            char fdetail[160];
            render_type(sf->field_type, fdetail, sizeof(fdetail));
            emit_symbol(&first, sf->name, "field", fdetail, s->name, 0, 0,
                        pos_or_parent(pos_of(field, 0, 0, input_file), struct_pos));
        }
    }

    // 枚举及其变体。
    for (ASTNode *node = program->enums; node; node = node->next) {
        if (node->type != NODE_ENUM) continue;
        EnumNode *e = (EnumNode *)node;
        Pos enum_pos = pos_of(node, 0, 0, input_file);
        char detail[128];
        snprintf(detail, sizeof(detail), "enum %s", e->name);
        emit_symbol(&first, e->name, "enum", detail, NULL, e->is_pub, 0, enum_pos);

        for (ASTNode *variant = e->variants; variant; variant = variant->next) {
            if (variant->type != NODE_ENUM_VARIANT) continue;
            EnumVariantNode *v = (EnumVariantNode *)variant;
            emit_symbol(&first, v->name, "variant", NULL, e->name, 0, 0,
                        pos_or_parent(pos_of(variant, 0, 0, input_file), enum_pos));
        }
    }

    // 顶层常量。
    for (ASTNode *node = program->constants; node; node = node->next) {
        if (node->type != NODE_VAR_DECL) continue;
        VarDeclNode *c = (VarDeclNode *)node;
        char detail[160];
        render_type(c->type, detail, sizeof(detail));
        emit_symbol(&first, c->name, "const", detail, NULL, c->is_pub, 0,
                    pos_of(node, 0, 0, input_file));
    }

    // trait 及其方法签名。
    for (ASTNode *node = program->traits; node; node = node->next) {
        if (node->type != NODE_TRAIT) continue;
        TraitNode *t = (TraitNode *)node;
        Pos trait_pos = pos_of(node, t->line, t->column, input_file);
        char detail[128];
        snprintf(detail, sizeof(detail), "trait %s", t->name);
        emit_symbol(&first, t->name, "trait", detail, NULL, t->is_pub, 0, trait_pos);

        for (ASTNode *m = t->methods; m; m = m->next) {
            if (m->type != NODE_TRAIT_METHOD) continue;
            TraitMethodNode *method = (TraitMethodNode *)m;
            char mdetail[256];
            char ret[128];
            render_type(method->return_type, ret, sizeof(ret));
            const char *self_kind = method->self_is_reference
                ? (method->self_is_mutable ? "&mut self" : "&self") : "self";
            snprintf(mdetail, sizeof(mdetail), "fn %s(%s): %s",
                     method->name, self_kind, ret);
            emit_symbol(&first, method->name, "method", mdetail, t->name, 0, 0,
                        pos_or_parent(pos_of(m, method->line, method->column, input_file),
                                      trait_pos));
        }
    }

    // impl 块。
    for (ASTNode *node = program->impls; node; node = node->next) {
        if (node->type != NODE_IMPL) continue;
        ImplNode *impl = (ImplNode *)node;
        char name[256];
        char detail[256];
        if (impl->trait_name) {
            snprintf(name, sizeof(name), "%s for %s", impl->trait_name, impl->type_name);
            snprintf(detail, sizeof(detail), "impl %s for %s",
                     impl->trait_name, impl->type_name);
        } else {
            snprintf(name, sizeof(name), "%s (inherent)", impl->type_name);
            snprintf(detail, sizeof(detail), "impl %s", impl->type_name);
        }
        emit_symbol(&first, name, "impl", detail, NULL, 0, 0,
                    pos_of(node, impl->line, impl->column, input_file));
    }

    fputs("\n  ],\n", stdout);
}

// ---------------------------------------------------------------- 标识符出现

typedef struct {
    const char *name;      // 借用 AST 节点拥有的字符串，导出期间 AST 一直存活
    const char *role;      // def / use / call / field / variant / type
    Pos pos;
    const char *container; // 所在函数名，借用；顶层为 NULL
    // 声明处才有：声明形式（let / const / param）与写出来的类型。
    // 类型固定长度就够 —— 渲染的是源码里手写的标注，不是百万级嵌套的机器类型。
    const char *decl;
    char type[96];
} Occurrence;

typedef struct {
    Occurrence *items;
    size_t count;
    size_t cap;
} OccList;

static void occ_add(OccList *list, const char *name, const char *role,
                    Pos pos, const char *container) {
    if (!name || !*name || !pos.line) return; // 没有名字或没有有效位置的跳过
    if (list->count == list->cap) {
        size_t new_cap = list->cap ? list->cap * 2 : 32;
        Occurrence *grown = (Occurrence *)realloc(list->items, new_cap * sizeof(Occurrence));
        if (!grown) return; // 内存不足就少导出一些，不影响主流程
        list->items = grown;
        list->cap = new_cap;
    }
    Occurrence *o = &list->items[list->count++];
    o->name = name;
    o->role = role;
    o->pos = pos;
    o->container = container;
    o->decl = NULL;
    o->type[0] = '\0';
}

// 给刚加进去的声明补上「声明形式 + 类型」，供悬停显示 `let value: i32`。
// 上一次 occ_add 被跳过（没有位置）时什么也不做。
static void occ_describe(OccList *list, const VarTypeNode *type, const char *decl) {
    if (!list->count) return;
    Occurrence *o = &list->items[list->count - 1];
    o->decl = decl;
    if (type) render_type(type, o->type, sizeof(o->type));
}

static void walk_expr(OccList *list, ASTNode *n, const char *container,
                      const char *fallback_file, Pos parent);
static void walk_stmt(OccList *list, ASTNode *n, const char *container,
                      const char *fallback_file, Pos parent);
static void walk_stmt_list(OccList *list, ASTNode *head, const char *container,
                           const char *fallback_file, Pos parent);

// 类型节点里的具名类型引用（struct/enum 名）也算出现，供「跳转到类型」使用。
static void walk_type(OccList *list, VarTypeNode *t, const char *container,
                      const char *fallback_file, Pos parent) {
    if (!t) return;
    if (t->struct_name || t->enum_name) {
        const char *name = t->struct_name ? t->struct_name : t->enum_name;
        occ_add(list, name, "type",
                pos_or_parent(pos_of((ASTNode *)t, 0, 0, fallback_file), parent),
                container);
    }
    if (t->element_type)
        walk_type(list, t->element_type, container, fallback_file, parent);
    for (ASTNode *arg = t->type_arguments; arg; arg = arg->next)
        walk_type(list, (VarTypeNode *)arg, container, fallback_file, parent);
    for (ASTNode *pt = t->parameter_types; pt; pt = pt->next)
        walk_type(list, (VarTypeNode *)pt, container, fallback_file, parent);
    if (t->return_type)
        walk_type(list, t->return_type, container, fallback_file, parent);
}

// match 既可以作语句也可以作表达式，共用一份遍历。
static void walk_match(OccList *list, MatchStatementNode *m, const char *container,
                       const char *fallback_file, Pos parent) {
    walk_expr(list, m->expression, container, fallback_file, parent);
    for (ASTNode *arm = m->arms; arm; arm = arm->next) {
        if (arm->type != NODE_MATCH_ARM) continue;
        MatchArmNode *a = (MatchArmNode *)arm;
        Pos arm_pos = pos_or_parent(pos_of(arm, a->line, a->column, fallback_file), parent);
        if (a->variant_name)
            occ_add(list, a->variant_name, "variant", arm_pos, container);
        for (ASTNode *binding = a->bindings; binding; binding = binding->next) {
            if (binding->type == NODE_IDENTIFIER)
                occ_add(list, ((IdentifierNode *)binding)->name, "def",
                        pos_or_parent(pos_of(binding, 0, 0, fallback_file), arm_pos),
                        container);
        }
        walk_stmt_list(list, a->body, container, fallback_file, arm_pos);
        walk_expr(list, a->value, container, fallback_file, arm_pos);
    }
}

static void walk_expr(OccList *list, ASTNode *n, const char *container,
                      const char *fallback_file, Pos parent) {
    if (!n) return;
    switch (n->type) {
    case NODE_IDENTIFIER:
        occ_add(list, ((IdentifierNode *)n)->name, "use",
                pos_or_parent(pos_of(n, 0, 0, fallback_file), parent), container);
        break;
    case NODE_LITERAL:
        break;
    case NODE_BINARY_OP: {
        BinaryOpNode *b = (BinaryOpNode *)n;
        walk_expr(list, b->left, container, fallback_file, parent);
        walk_expr(list, b->right, container, fallback_file, parent);
        break;
    }
    case NODE_REFERENCE:
        walk_expr(list, ((ReferenceNode *)n)->target, container, fallback_file, parent);
        break;
    case NODE_DEREFERENCE:
        walk_expr(list, ((DereferenceNode *)n)->operand, container, fallback_file, parent);
        break;
    case NODE_SIZEOF:
        walk_type(list, ((SizeofNode *)n)->operand_type, container, fallback_file, parent);
        break;
    case NODE_ALIGNOF:
        walk_type(list, ((AlignofNode *)n)->operand_type, container, fallback_file, parent);
        break;
    case NODE_OFFSETOF:
        walk_type(list, ((OffsetofNode *)n)->operand_type, container, fallback_file, parent);
        break;
    case NODE_CAST: {
        CastNode *c = (CastNode *)n;
        walk_expr(list, c->expression, container, fallback_file, parent);
        walk_type(list, c->target_type, container, fallback_file, parent);
        break;
    }
    case NODE_ARRAY_LITERAL:
        walk_expr(list, ((ArrayLiteralNode *)n)->elements, container, fallback_file, parent);
        break;
    case NODE_INDEX_EXPRESSION: {
        IndexExpressionNode *i = (IndexExpressionNode *)n;
        walk_expr(list, i->array, container, fallback_file, parent);
        walk_expr(list, i->index, container, fallback_file, parent);
        break;
    }
    case NODE_FIELD_ACCESS: {
        FieldAccessNode *a = (FieldAccessNode *)n;
        occ_add(list, a->field, "field",
                pos_of(n, a->line, a->column, fallback_file), container);
        walk_expr(list, a->object, container, fallback_file, parent);
        break;
    }
    case NODE_FUNCTION_CALL: {
        FunctionCallNode *c = (FunctionCallNode *)n;
        occ_add(list, c->name, "call",
                pos_of(n, c->line, c->column, fallback_file), container);
        walk_expr(list, c->receiver, container, fallback_file, parent);
        for (ASTNode *arg = c->arguments; arg; arg = arg->next)
            walk_expr(list, arg, container, fallback_file, parent);
        for (ASTNode *arg = c->type_arguments; arg; arg = arg->next)
            walk_type(list, (VarTypeNode *)arg, container, fallback_file, parent);
        for (ASTNode *arg = c->enum_type_arguments; arg; arg = arg->next)
            walk_type(list, (VarTypeNode *)arg, container, fallback_file, parent);
        break;
    }
    case NODE_STRUCT_LITERAL: {
        StructLiteralNode *s = (StructLiteralNode *)n;
        occ_add(list, s->struct_name, "type",
                pos_or_parent(pos_of(n, 0, 0, fallback_file), parent), container);
        for (ASTNode *arg = s->type_arguments; arg; arg = arg->next)
            walk_type(list, (VarTypeNode *)arg, container, fallback_file, parent);
        for (ASTNode *field = s->fields; field; field = field->next) {
            if (field->type != NODE_STRUCT_INIT_FIELD) continue;
            StructInitFieldNode *init = (StructInitFieldNode *)field;
            occ_add(list, init->name, "field",
                    pos_or_parent(pos_of(field, 0, 0, fallback_file), parent), container);
            walk_expr(list, init->expression, container, fallback_file, parent);
        }
        break;
    }
    case NODE_TRY:
        walk_expr(list, ((TryNode *)n)->inner, container, fallback_file, parent);
        break;
    case NODE_MATCH_STATEMENT:
        walk_match(list, (MatchStatementNode *)n, container, fallback_file, parent);
        break;
    case NODE_VAR_DECL: {
        VarDeclNode *v = (VarDeclNode *)n;
        occ_add(list, v->name, "def", pos_of(n, 0, 0, fallback_file), container);
        occ_describe(list, v->type, v->is_const ? "const" : "let");
        walk_type(list, v->type, container, fallback_file, parent);
        walk_expr(list, v->expression, container, fallback_file, parent);
        break;
    }
    default:
        // 其余表达式节点（RETURN/BLOCK 等）在 walk_stmt 里处理。
        break;
    }
}

static void walk_stmt_list(OccList *list, ASTNode *head, const char *container,
                           const char *fallback_file, Pos parent) {
    for (ASTNode *s = head; s; s = s->next)
        walk_stmt(list, s, container, fallback_file, parent);
}

static void walk_stmt(OccList *list, ASTNode *n, const char *container,
                      const char *fallback_file, Pos parent) {
    if (!n) return;
    switch (n->type) {
    case NODE_FUNCTION_CALL:
    case NODE_IDENTIFIER:
    case NODE_LITERAL:
    case NODE_BINARY_OP:
    case NODE_REFERENCE:
    case NODE_DEREFERENCE:
    case NODE_SIZEOF:
    case NODE_ALIGNOF:
    case NODE_OFFSETOF:
    case NODE_CAST:
    case NODE_ARRAY_LITERAL:
    case NODE_INDEX_EXPRESSION:
    case NODE_FIELD_ACCESS:
    case NODE_STRUCT_LITERAL:
    case NODE_TRY:
        walk_expr(list, n, container, fallback_file, parent);
        break;
    case NODE_VAR_DECL:
        walk_expr(list, n, container, fallback_file, parent);
        break;
    case NODE_ASSIGNMENT: {
        AssignmentNode *a = (AssignmentNode *)n;
        occ_add(list, a->name, "use", pos_of(n, 0, 0, fallback_file), container);
        walk_expr(list, a->expression, container, fallback_file, parent);
        break;
    }
    case NODE_INDEX_ASSIGNMENT: {
        IndexAssignmentNode *a = (IndexAssignmentNode *)n;
        walk_expr(list, (ASTNode *)a->target, container, fallback_file, parent);
        walk_expr(list, a->expression, container, fallback_file, parent);
        break;
    }
    case NODE_FIELD_ASSIGNMENT: {
        FieldAssignmentNode *a = (FieldAssignmentNode *)n;
        walk_expr(list, (ASTNode *)a->target, container, fallback_file, parent);
        walk_expr(list, a->expression, container, fallback_file, parent);
        break;
    }
    case NODE_RETURN:
        walk_expr(list, ((ReturnNode *)n)->expression, container, fallback_file, parent);
        break;
    case NODE_IF_STATEMENT: {
        IfStatementNode *in = (IfStatementNode *)n;
        walk_expr(list, in->condition, container, fallback_file, parent);
        walk_stmt_list(list, in->consequence, container, fallback_file, parent);
        walk_stmt_list(list, in->alternative, container, fallback_file, parent);
        break;
    }
    case NODE_FOR_STATEMENT: {
        ForStatementNode *f = (ForStatementNode *)n;
        walk_stmt(list, f->initializer, container, fallback_file, parent);
        walk_expr(list, f->condition, container, fallback_file, parent);
        walk_stmt(list, f->update, container, fallback_file, parent);
        walk_stmt_list(list, f->body, container, fallback_file, parent);
        break;
    }
    case NODE_MATCH_STATEMENT:
        walk_match(list, (MatchStatementNode *)n, container, fallback_file, parent);
        break;
    case NODE_ASM: {
        AsmNode *asm_node = (AsmNode *)n;
        for (AsmOperandNode *operand = asm_node->operands; operand;
             operand = operand->next) {
            if (operand->expression) {
                walk_expr(list, operand->expression, container, fallback_file, parent);
            }
        }
        break;
    }
    case NODE_BREAK_STATEMENT:
    case NODE_CONTINUE_STATEMENT:
        break;
    default:
        break;
    }
}

// 收集整棵 Program 的标识符出现。
static OccList collect_occurrences(const ProgramNode *program, const char *input_file) {
    OccList list = {0};

    // 函数：参数名(def) + 参数类型(type) + 返回类型(type) + 函数体。
    for (ASTNode *node = program->functions; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        FunctionNode *f = (FunctionNode *)node;
        const char *name = f->original_name ? f->original_name : f->name;
        Pos fn_pos = pos_of(node, f->line, f->column, input_file);
        // params 与 param_types 是并行列表：第 i 个参数名的类型是第 i 个类型节点。
        // 变参的 `...` 没有对应类型节点，循环里按需前进即可。
        ASTNode *param_type = f->param_types;
        for (ASTNode *p = f->params; p; p = p->next) {
            if (p->type == NODE_IDENTIFIER) {
                // 参数名用节点自身的 loc（parser 已盖章），缺失时再回落到函数起点。
                occ_add(&list, ((IdentifierNode *)p)->name, "def",
                        pos_or_parent(pos_of(p, 0, 0, input_file), fn_pos), name);
                occ_describe(&list, (VarTypeNode *)param_type, "param");
            }
            if (param_type) param_type = param_type->next;
        }
        for (ASTNode *pt = f->param_types; pt; pt = pt->next)
            walk_type(&list, (VarTypeNode *)pt, name, input_file, fn_pos);
        walk_type(&list, f->return_type, name, input_file, fn_pos);
        walk_stmt_list(&list, f->body, name, input_file, fn_pos);
    }

    // 顶层常量的初始化表达式。
    for (ASTNode *node = program->constants; node; node = node->next) {
        if (node->type != NODE_VAR_DECL) continue;
        VarDeclNode *c = (VarDeclNode *)node;
        Pos pos = pos_of(node, 0, 0, input_file);
        walk_type(&list, c->type, NULL, input_file, pos);
        walk_expr(&list, c->expression, NULL, input_file, pos);
    }

    // 结构体字段 / 枚举载荷 / trait 方法签名里的类型引用。
    for (ASTNode *node = program->structs; node; node = node->next) {
        if (node->type != NODE_STRUCT) continue;
        StructNode *s = (StructNode *)node;
        Pos pos = pos_of(node, 0, 0, input_file);
        for (ASTNode *field = s->fields; field; field = field->next) {
            if (field->type == NODE_STRUCT_FIELD)
                walk_type(&list, ((StructFieldNode *)field)->field_type,
                          NULL, input_file, pos);
        }
    }
    for (ASTNode *node = program->enums; node; node = node->next) {
        if (node->type != NODE_ENUM) continue;
        EnumNode *e = (EnumNode *)node;
        Pos pos = pos_of(node, 0, 0, input_file);
        for (ASTNode *variant = e->variants; variant; variant = variant->next) {
            if (variant->type != NODE_ENUM_VARIANT) continue;
            for (ASTNode *pt = ((EnumVariantNode *)variant)->payload_types; pt; pt = pt->next)
                walk_type(&list, (VarTypeNode *)pt, NULL, input_file, pos);
        }
    }
    for (ASTNode *node = program->traits; node; node = node->next) {
        if (node->type != NODE_TRAIT) continue;
        TraitNode *t = (TraitNode *)node;
        Pos pos = pos_of(node, t->line, t->column, input_file);
        for (ASTNode *m = t->methods; m; m = m->next) {
            if (m->type != NODE_TRAIT_METHOD) continue;
            TraitMethodNode *method = (TraitMethodNode *)m;
            for (ASTNode *pt = method->param_types; pt; pt = pt->next)
                walk_type(&list, (VarTypeNode *)pt, NULL, input_file, pos);
            walk_type(&list, method->return_type, NULL, input_file, pos);
        }
    }

    return list;
}

static void emit_occurrences(const OccList *list) {
    fputs("  \"occurrences\": [\n", stdout);
    for (size_t i = 0; i < list->count; i++) {
        const Occurrence *o = &list->items[i];
        if (i) fputs(",\n", stdout);
        fputs("    {\"name\": ", stdout);
        json_string(o->name);
        fputs(", \"role\": ", stdout);
        json_string(o->role);
        fputs(", \"line\": ", stdout);
        printf("%u", o->pos.line);
        fputs(", \"column\": ", stdout);
        printf("%u", o->pos.column);
        if (o->container) {
            fputs(", \"container\": ", stdout);
            json_string(o->container);
        }
        if (o->decl) {
            fputs(", \"decl\": ", stdout);
            json_string(o->decl);
        }
        if (o->type[0]) {
            fputs(", \"type\": ", stdout);
            json_string(o->type);
        }
        fputs("}", stdout);
    }
    fputs("\n  ],\n", stdout);
}

// ---------------------------------------------------------------- 导入关系

static void emit_imports(const ProgramNode *program) {
    fputs("  \"imports\": [\n", stdout);
    int first = 1;
    for (ASTNode *node = program->imports; node; node = node->next) {
        if (node->type != NODE_IMPORT) continue;
        ImportNode *imp = (ImportNode *)node;
        if (!first) fputs(",\n", stdout);
        first = 0;

        fputs("    {\"module\": ", stdout);
        json_string(imp->module_name);
        fputs(",\n      \"member\": ", stdout);
        json_string(imp->member);
        fputs(",\n      \"alias\": ", stdout);
        json_string(imp->alias);
        fputs(",\n      \"wildcard\": ", stdout);
        fputs(imp->is_wildcard ? "true" : "false", stdout);
        fputs(",\n      \"line\": ", stdout);
        printf("%d", imp->line);
        fputs(",\n      \"column\": ", stdout);
        printf("%d", imp->column);
        fputs("\n    }", stdout);
    }
    fputs("\n  ]\n", stdout);
}

// ---------------------------------------------------------------- 单文件导出

// 解析一个文件的产物。`bailed` 为真时表示解析中途撞上致命错误（lexer 的
// 未闭合字符串、不可恢复的语法错等），此时 program 为 NULL，只有空壳可导出。
typedef struct {
    Lexer *lexer;
    Parser *parser;
    ProgramNode *program;
    int had_error; // parser 报过错；可能已经恢复，program 仍是残缺但可用的树
    int bailed;    // 触发了致命错误，没有可用的 AST
} ParsedFile;

// 下面三个指针要在 longjmp 之后读回来，必须放在静态存储里。
// C 标准规定：setjmp 之后被修改的**自动变量**，longjmp 回来后的值是不确定的
// （可能还留在寄存器里）—— `volatile` 能救，但那会把所有使用点都染上限定符，
// 不如直接用文件级静态变量，语义清楚、代价也一样。
static Lexer *parsing_lexer = NULL;
static Parser *parsing_parser = NULL;
static ProgramNode *parsing_program = NULL;

static ParsedFile parse_file_recovering(const char *path) {
    ParsedFile result = {NULL, NULL, NULL, 0, 0};
    jmp_buf frame;

    parsing_lexer = NULL;
    parsing_parser = NULL;
    parsing_program = NULL;

    if (setjmp(frame) == 0) {
        tap_recovery_install(&frame);
        parsing_lexer = create_lexer(path);
        if (parsing_lexer) {
            parsing_parser = create_parser(parsing_lexer);
            if (parsing_parser) parsing_program = parse_program(parsing_parser);
        }
        tap_recovery_remove();
    } else {
        // 恢复点已被 tap_bail 摘掉，这里不用再 remove。已经建到一半的 AST
        // 没有句柄可以回收（parse_program 就不返回了），只能泄漏这一棵 ——
        // 导出进程随即结束，代价可以接受。
        result.bailed = 1;
    }

    result.lexer = parsing_lexer;
    result.parser = parsing_parser;
    result.program = parsing_program;
    if (result.bailed) result.had_error = 1;
    else if (result.parser && parser_had_error(result.parser)) result.had_error = 1;
    return result;
}

static void free_parsed_file(ParsedFile *parsed) {
    if (parsed->program) free_ast((ASTNode *)parsed->program);
    if (parsed->parser) free_parser(parsed->parser);
    if (parsed->lexer) free_lexer(parsed->lexer);
    parsed->program = NULL;
    parsed->parser = NULL;
    parsed->lexer = NULL;
}

// 输出一个文件的对象内容（不含外层花括号），供单文件模式和目录模式共用。
//
// `parse_error` 只影响元数据：这个文件有语法错误，符号是从残缺树上摘的，
// 索引侧据此知道「这份符号不完整」而不是「这个文件没有声明」。
static void emit_file_body(const ProgramNode *program, const char *input_file,
                           const char *module, int parse_error) {
    fputs("\"file\": ", stdout);
    json_string(input_file);
    fputs(",\n  \"module\": ", stdout);
    json_string(module);
    if (parse_error) fputs(",\n  \"parseError\": true", stdout);
    fputs(",\n", stdout);

    if (!program) {
        // 文件在中途被放弃：给一个空壳，索引照样能记下「这个文件存在」，
        // 外层 JSON 也不会断在半截。
        fputs("  \"symbols\": [],\n  \"occurrences\": [],\n  \"imports\": []\n", stdout);
        return;
    }

    emit_symbols(program, input_file);

    OccList occurrences = collect_occurrences(program, input_file);
    emit_occurrences(&occurrences);
    free(occurrences.items);

    emit_imports(program);
}

int dump_file_json(const char *input_file) {
    ParsedFile parsed = parse_file_recovering(input_file);
    if (!parsed.lexer) {
        fprintf(stderr, "error: cannot read %s\n", input_file); // 中文：无法读取文件
        return 1;
    }

    printf("{\n  \"version\": %d,\n  \"lineBase\": 1,\n", JSON_VERSION);
    emit_file_body(parsed.program, input_file, NULL, parsed.had_error);
    fputs("}\n", stdout);

    int exit_code = parsed.had_error ? 1 : 0;
    free_parsed_file(&parsed);
    return exit_code;
}

// ---------------------------------------------------------------- 目录模式

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} FileList;

static void file_list_add(FileList *list, char *path) {
    if (list->count == list->cap) {
        size_t new_cap = list->cap ? list->cap * 2 : 16;
        char **grown = (char **)realloc(list->items, new_cap * sizeof(char *));
        if (!grown) { free(path); return; }
        list->items = grown;
        list->cap = new_cap;
    }
    list->items[list->count++] = path;
}

static int has_tap_extension(const char *name) {
    size_t len = strlen(name);
    return (len >= 3 && strcmp(name + len - 3, ".tp") == 0) ||
           (len >= 4 && strcmp(name + len - 4, ".tap") == 0);
}

static char *join_path(const char *dir, const char *name) {
    size_t dlen = strlen(dir), nlen = strlen(name);
    int need_sep = dlen && dir[dlen - 1] != '/' && dir[dlen - 1] != '\\';
    char *path = (char *)malloc(dlen + (size_t)need_sep + nlen + 1);
    if (!path) return NULL;
    memcpy(path, dir, dlen);
    if (need_sep) path[dlen] = '/';
    memcpy(path + dlen + need_sep, name, nlen + 1);
    return path;
}

#ifdef _WIN32
static void scan_dir(FileList *list, const char *dir) {
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    WIN32_FIND_DATAA data;
    HANDLE handle = FindFirstFileA(pattern, &data);
    if (handle == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0)
            continue;
        char *path = join_path(dir, data.cFileName);
        if (!path) continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_dir(list, path);
            free(path);
        } else if (has_tap_extension(data.cFileName)) {
            file_list_add(list, path);
        } else {
            free(path);
        }
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
}

int lsp_is_directory(const char *path) {
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}
#else
static void scan_dir(FileList *list, const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char *path = join_path(dir, entry->d_name);
        if (!path) continue;
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            scan_dir(list, path);
            free(path);
        } else if (has_tap_extension(entry->d_name)) {
            file_list_add(list, path);
        } else {
            free(path);
        }
    }
    closedir(d);
}

int lsp_is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
#endif

static int compare_paths(const void *a, const void *b) {
    return strcmp(*(const char **)a, *(const char **)b);
}

// 从文件路径推导模块名：去掉 dir 前缀和扩展名，路径分隔符换成点。
// 例如 dir="/proj", file="/proj/std/math.tp" → "std.math"。
static char *module_for_file(const char *dir, const char *file) {
    const char *rel = file;
    size_t dlen = strlen(dir);
    if (strncmp(file, dir, dlen) == 0 &&
        (file[dlen] == '/' || file[dlen] == '\\')) {
        rel = file + dlen + 1;
    }
    size_t len = strlen(rel);
    if (len >= 4 && strcmp(rel + len - 4, ".tap") == 0) len -= 4;
    else if (len >= 3 && strcmp(rel + len - 3, ".tp") == 0) len -= 3;

    char *module = (char *)malloc(len + 1);
    if (!module) return NULL;
    for (size_t i = 0; i < len; i++)
        module[i] = (rel[i] == '/' || rel[i] == '\\') ? '.' : rel[i];
    module[len] = '\0';
    return module;
}

int dump_workspace_json(const char *dir) {
    FileList files = {0};
    scan_dir(&files, dir);
    if (files.count > 1)
        qsort(files.items, files.count, sizeof(char *), compare_paths);

    printf("{\n  \"version\": %d,\n  \"lineBase\": 1,\n  \"files\": [\n", JSON_VERSION);
    size_t emitted = 0;
    size_t failed = 0;
    for (size_t i = 0; i < files.count; i++) {
        const char *path = files.items[i];

        // 关键：每个文件都套一层恢复点。语法错误、lexer 致命错误都只影响
        // 这一个文件 —— 它导出一个 parseError 空壳，循环继续，JSON 始终合法。
        // 以前是 exit(1)，整个 workspace 的索引会断在坏文件那一行。
        ParsedFile parsed = parse_file_recovering(path);
        if (!parsed.lexer) continue; // 文件读不到（权限/竞态删除），跳过

        if (emitted) fputs(",\n", stdout);
        emitted++;
        fputs("  {\n", stdout);
        char *module = module_for_file(dir, path);
        emit_file_body(parsed.program, path, module ? module : "", parsed.had_error);
        fputs("\n  }", stdout);
        free(module);

        if (parsed.had_error) failed++;
        free_parsed_file(&parsed);
    }
    fputs("\n  ]\n}\n", stdout);

    for (size_t i = 0; i < files.count; i++) free(files.items[i]);
    free(files.items);

    // 诊断细节已经由 lexer/parser 逐条打到 stderr 了，这里只给一句总结，
    // 免得调用方（语言服务器）看到一堆报错却不知道影响面。
    if (failed) {
        fprintf(stderr, "note: %zu of %zu file(s) had syntax errors; "
                        "exported with parseError\n",
                failed, emitted); // 中文：部分文件有语法错误，已按 parseError 导出
    }
    return failed ? 1 : 0;
}
