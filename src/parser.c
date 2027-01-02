#include <ctype.h>
#include "parser.h"
#include "ast.h"
#include "lexer.h"
#include "helpers.h"
#include "string_methods.h"
#include "types.h"

// 辅助函数：打印token信息
void print_token(Token *token) {
    printf("Token: type=%s, lexeme='%s'\n", TokenNames[token->type], token->lexeme);
}

// 创建解析器
Parser *create_parser(Lexer *lexer) {
    Parser *parser = (Parser *)malloc(sizeof(Parser));
    if (!parser) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        tap_bail();
    }
    parser->lexer = lexer;
    parser->current_token = get_next_token(lexer);
    parser->loop_depth = 0;
    parser->variadic_depth = 0;
    parser->error_frame = NULL;
    parser->error_count = 0;
    parser->last_error_line = 0;
    return parser;
}

// 释放解析器
void free_parser(Parser *parser) {
    if (parser) {
        if (parser->current_token) {
            free_token(parser->current_token);
        }
        free(parser);
    }
}

int parser_had_error(const Parser *parser) {
    return parser && parser->error_count > 0;
}

// 前进一个 token。恢复时也要用它，所以和 consume 分开写 —— consume 校验类型，
// 这里只是「把当前这个丢掉、看下一个」。
static void advance_token(Parser *parser) {
    Token *old_token = parser->current_token;
    parser->current_token = get_next_token(parser->lexer);
    free_token(old_token);
}

// 解析错误处理
//
// 两种情况：
//   - 不在可恢复位置（`parser->error_frame` 为 NULL）—— 照旧打印后退出；
//   - 在语句/声明的循环里 —— 打印后 `longjmp` 回那个循环，由它跳过坏语句继续。
//
// 同一行只报一条：语法错了之后，一行里往往还会连带出「expected `)`」之类，
// 那些都是第一个错误的后果，报出来只会淹没真正的原因。
// 在指定源码位置报语法错误。用于属性这类「位置和当前 token 不同」的诊断：
// 报错点指属性本身（`#` 所在行列），而不是后面的声明关键字。
static void parser_error_at(Parser *parser, const char *filename, int line,
                            int column, const char *message) {
    if (parser->error_frame) {
        if (line != parser->last_error_line) {
            parser->last_error_line = line;
            parser->error_count++;
            print_diagnostic(stderr, "error", filename, line, column, "%s", message);
            if (parser->error_count >= TAP_MAX_ERRORS) report_error_limit();
        }
        longjmp(parser->error_frame->jump, 1);
    }

    print_diagnostic(stderr, "error", filename, line, column, "%s", message);
    tap_bail();
}

void parser_error(Parser *parser, const char *message) {
    parser_error_at(parser, parser->lexer->filename,
                    parser->current_token->line,
                    parser->current_token->column, message);
}


// ---------------------------------------------------------------------------
// 错误恢复
// ---------------------------------------------------------------------------
//
// 只在**语句/声明边界**恢复。语法错了之后 token 流没有可靠的同步点，在表达式内部
// 硬恢复只会产生一串级联假错误，所以干脆丢掉当前这条语句，从最近的 `;` / `}` /
// 下一个声明重新开始。

// 跳过 token 到语句末尾：消费 `;`，停在 `}`（块的结束，留给块循环）或 EOF。
//
// 至少要前进一个 token，否则「错误正好出在 `;` 上」时外层循环会原地打转。
static void recover_to_statement_end(Parser *parser) {
    while (parser->current_token->type != TOKEN_EOF) {
        if (parser->current_token->type == TOKEN_RBRACE) return;
        int is_semicolon = parser->current_token->type == TOKEN_SEMICOLON;
        advance_token(parser);
        if (is_semicolon) return;
    }
}

// 能开启一条顶层声明的 token。
static int token_starts_declaration(enum TokenType type) {
    switch (type) {
        case TOKEN_FN:
        case TOKEN_PUB:
        case TOKEN_STRUCT:
        case TOKEN_ENUM:
        case TOKEN_CONST:
        case TOKEN_TRAIT:
        case TOKEN_IMPL:
        case TOKEN_IMPORT:
        case TOKEN_EXTERN:
        case TOKEN_HASH:
            return 1;
        default:
            return 0;
    }
}

// 跳过 token 到下一个顶层声明：只在花括号深度 0 时认边界，这样函数体、impl 体、
// 结构体定义里的 `fn` 不会被误当成同步点。
//
// 先强制前进一个 token 再找边界：错误就出在 `fn` 上时（比如 `fn` 后面没有名字），
// 不前进就会在同一个位置反复报同一个错误。
static void recover_to_declaration(Parser *parser) {
    int depth = 0;
    int advanced = 0;
    while (parser->current_token->type != TOKEN_EOF) {
        if (advanced && depth == 0 &&
            token_starts_declaration(parser->current_token->type)) {
            return;
        }
        if (parser->current_token->type == TOKEN_LBRACE) {
            depth++;
        } else if (parser->current_token->type == TOKEN_RBRACE && depth > 0) {
            depth--;
        }
        advance_token(parser);
        advanced = 1;
    }
}

// 消费当前标记并获取下一个
static void consume(Parser *parser, enum TokenType expected_type) {
    if (parser->current_token->type == expected_type) {
        Token *old_token = parser->current_token;
        parser->current_token = get_next_token(parser->lexer);
        free_token(old_token);
    } else {
        char message[256];
        // snprintf(message, sizeof(message), "期望 %s 类型的标记，但得到 %s 类型", TokenNames[expected_type], TokenNames[parser->current_token->type]);
        snprintf(message, sizeof(message), "expected token `%s`, but got `%s`", TokenNames[expected_type], TokenNames[parser->current_token->type]); // 中文：期望指定标记，但得到当前标记
        parser_error(parser, message);
    }
}

// 取当前 token 的源码位置。文件名走 intern 表，节点只借用指针、不负责释放。
static SourceLoc current_location(Parser *parser) {
    SourceLoc loc;
    loc.file = intern_source_file(parser->lexer->filename);
    loc.line = (uint32_t)parser->current_token->line;
    loc.column = (uint32_t)parser->current_token->column;
    return loc;
}

// 给节点打上源码位置。已经有位置的节点不覆盖 —— 内层（更精确）优先。
//
// 只需要在 parse_statement / parse_expression 两个入口调用：递归下降里所有语句和
// 表达式都会经过它们，所以不必在 70 多处 create_* 调用点逐个设置。
static void stamp_location(ASTNode *node, SourceLoc loc) {
    if (!node || node->loc.file) return;
    node->loc = loc;
}

// ---------------------------------------------------------------------------
// 声明属性：#[used] / #[packed] / #[section("...")] / #[align(N)]
// ---------------------------------------------------------------------------

enum AttributeTarget {
    ATTR_TARGET_NONE,    // 不支持属性的声明（enum / trait / impl / import）
    ATTR_TARGET_VAR,     // let / const（顶层或局部）
    ATTR_TARGET_FN,      // 函数
    ATTR_TARGET_STRUCT   // 结构体
};

static void validate_attributes(Parser *parser, AttributeNode *attributes,
                                enum AttributeTarget target) {
    for (AttributeNode *attribute = attributes; attribute;
         attribute = attribute->next) {
        int allowed = 0;
        if (strcmp(attribute->name, "packed") == 0) {
            allowed = target == ATTR_TARGET_STRUCT;
        } else if (strcmp(attribute->name, "align") == 0) {
            allowed = target == ATTR_TARGET_VAR || target == ATTR_TARGET_STRUCT;
        } else if (strcmp(attribute->name, "section") == 0) {
            allowed = target == ATTR_TARGET_VAR || target == ATTR_TARGET_FN;
        } else if (strcmp(attribute->name, "used") == 0) {
            allowed = target == ATTR_TARGET_VAR || target == ATTR_TARGET_FN;
        }
        if (allowed) continue;

        char message[128];
        if (strcmp(attribute->name, "packed") == 0) {
            snprintf(message, sizeof(message),
                     "#[packed] can only be applied to a struct");
        } else if (strcmp(attribute->name, "align") == 0) {
            snprintf(message, sizeof(message),
                     "#[align] can only be applied to a let, const or struct");
        } else if (strcmp(attribute->name, "section") == 0) {
            snprintf(message, sizeof(message),
                     "#[section] can only be applied to a let, const or function");
        } else {
            snprintf(message, sizeof(message),
                     "#[used] can only be applied to a let, const or function");
        }
        parser_error_at(parser, attribute->filename, attribute->line,
                        attribute->column, message);
    }
}

// 解析一个属性：`#` `[` 名字 [ `(` 参数 `)` ] `]`。
static AttributeNode *parse_attribute(Parser *parser) {
    Token *hash = parser->current_token;
    int line = hash->line;
    int column = hash->column;
    const char *filename = intern_source_file(parser->lexer->filename);
    consume(parser, TOKEN_HASH);
    consume(parser, TOKEN_LBRACKET);
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected attribute name after '#['");
    }
    char *name = strdup(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);

    int known = strcmp(name, "used") == 0 || strcmp(name, "packed") == 0 ||
                strcmp(name, "section") == 0 || strcmp(name, "align") == 0;
    if (!known) {
        char message[160];
        snprintf(message, sizeof(message), "unknown attribute '%s'", name);
        parser_error_at(parser, filename, line, column, message);
    }

    int no_args = strcmp(name, "used") == 0 || strcmp(name, "packed") == 0;
    int has_paren = parser->current_token->type == TOKEN_LPAREN;
    if (no_args && has_paren) {
        char message[128];
        snprintf(message, sizeof(message), "#[%s] takes no arguments", name);
        parser_error_at(parser, filename, line, column, message);
    }
    if (!no_args && !has_paren) {
        char message[160];
        snprintf(message, sizeof(message), "#[%s] requires an argument", name);
        parser_error_at(parser, filename, line, column, message);
    }

    AttributeNode *attribute = create_attribute(name, filename, line, column);
    if (has_paren) {
        consume(parser, TOKEN_LPAREN);
        if (strcmp(name, "section") == 0) {
            if (parser->current_token->type != TOKEN_STRING ||
                !parser->current_token->value.string_value) {
                parser_error_at(parser, filename, line, column,
                                "#[section] requires a string literal");
            }
            if (parser->current_token->string_length == 0) {
                parser_error_at(parser, filename, line, column,
                                "#[section] requires a non-empty string");
            }
            attribute->string_value =
                strdup(parser->current_token->value.string_value);
            if (!attribute->string_value) {
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                tap_bail();
            }
            consume(parser, TOKEN_STRING);
        } else if (strcmp(name, "align") == 0) {
            if (parser->current_token->type != TOKEN_I32 ||
                !isdigit((unsigned char)parser->current_token->lexeme[0])) {
                parser_error_at(parser, filename, line, column,
                                "#[align] requires an integer literal");
            }
            uint64_t value = parser->current_token->value.int_value;
            if (value == 0 || (value & (value - 1)) != 0) {
                parser_error_at(parser, filename, line, column,
                                "#[align] requires a power-of-two integer");
            }
            if (value > (1ULL << 30)) {
                parser_error_at(parser, filename, line, column,
                                "#[align] value is too large");
            }
            attribute->int_value = value;
            consume(parser, TOKEN_I32);
        }
        consume(parser, TOKEN_RPAREN);
    }
    consume(parser, TOKEN_RBRACKET);
    free(name);
    return attribute;
}

// 解析连续多个属性。重复属性在这里直接报错（位置指重复的那个属性）。
static AttributeNode *parse_attributes(Parser *parser) {
    AttributeNode *head = NULL;
    AttributeNode **tail = &head;
    while (parser->current_token->type == TOKEN_HASH) {
        AttributeNode *attribute = parse_attribute(parser);
        for (AttributeNode *existing = head; existing; existing = existing->next) {
            if (strcmp(existing->name, attribute->name) == 0) {
                char message[160];
                snprintf(message, sizeof(message),
                         "duplicate attribute '%s'", attribute->name);
                parser_error_at(parser, attribute->filename, attribute->line,
                                attribute->column, message);
            }
        }
        *tail = attribute;
        tail = &attribute->next;
    }
    return head;
}

// 建一个二元节点，位置取**左操作数**的起点。
//
// 二元表达式只在最外层经过 parse_expression 的 stamp，内层的 `b * c`（`a + b * c`
// 里那个）从来盖不到位置，诊断报到它头上就只能打一句没有 `-->` 的错误。左操作数
// 一定已经被盖过（它是因子或更内层的二元节点），拿它的起点比拿整条表达式的起点更准。
static ASTNode *binary_node(enum BinaryOpType op, ASTNode *left, ASTNode *right) {
    BinaryOpNode *node = create_binary_op(op, left, right);
    if (left && left->loc.file) stamp_location((ASTNode *)node, left->loc);
    return (ASTNode *)node;
}

// 前置声明
static ASTNode *parse_expression(Parser *parser); // 解析表达式（逻辑或、逻辑与、比较、加减、乘除取模）
static ASTNode *parse_logical_or(Parser *parser); // 解析逻辑或 ||
static ASTNode *parse_logical_and(Parser *parser); // 解析逻辑与 &&
static ASTNode *parse_bitwise_or(Parser *parser); // 解析按位或 |
static ASTNode *parse_bitwise_xor(Parser *parser); // 解析按位异或 ^
static ASTNode *parse_bitwise_and(Parser *parser); // 解析按位与 &
static ASTNode *parse_shift(Parser *parser); // 解析移位 << >>
static ASTNode *parse_addition(Parser *parser);
static ASTNode *parse_term(Parser *parser); // 解析项（乘法、除法和取模）
static ASTNode *parse_factor(Parser *parser); // 解析因子（一元运算和基本表达式）
static ASTNode *parse_function_call(Parser *parser, char *function_name); // 解析函数调用
static ASTNode *parse_expression_statement(Parser *parser);
static ASTNode *parse_simple_statement(Parser *parser, int consume_semicolon);
static ASTNode *parse_match_arm_block(Parser *parser, ASTNode **value_out);
static ASTNode *parse_if_statement(Parser *parser); // 解析条件语句
static ASTNode *parse_for_statement(Parser *parser);
static ASTNode *parse_while_statement(Parser *parser);
static ASTNode *parse_loop_control_statement(Parser *parser);
static ASTNode *parse_struct_literal(Parser *parser, const char *struct_name);
static ASTNode *parse_block(Parser *parser); // 解析代码块（由花括号包围的语句序列）

// 预读下一个 token 的类型但不消费。词法层刻意不把 `<<` / `>>` 合并成双字符 token
//（合并会破坏泛型的 `<` / `>` 配对扫描），移位的识别只能靠这里做前瞻。
static enum TokenType peek_next_token_type(Parser *parser) {
    char *saved_current = parser->lexer->current;
    int saved_line = parser->lexer->line;
    int saved_column = parser->lexer->column;

    Token *token = get_next_token(parser->lexer);
    enum TokenType type = token ? token->type : TOKEN_EOF;
    if (token) free_token(token);

    parser->lexer->current = saved_current;
    parser->lexer->line = saved_line;
    parser->lexer->column = saved_column;
    return type;
}

// 前瞻跳过 `<...>`，判断紧随其后的 token 是不是 expected。
// 泛型实参和小于号在语法上有歧义，靠这个把几种用法区分开。
//
// 只认类型实参里可能出现的 token：遇到表达式/语句的其它标记（`)`、`{`、`=`、
// `&&`、`+` 等）就立刻判定不是泛型。否则 `while (i < n) { ... if (a > (b)) ... }`
// 里的小于号会一路扫到后面那个 `>`，再看到紧跟的 `(` 就误判成泛型调用。
static int generic_arguments_followed_by(Parser *parser, enum TokenType expected) {
    if (parser->current_token->type != TOKEN_LESS_THAN) return 0;

    char *saved_current = parser->lexer->current;
    int saved_line = parser->lexer->line;
    int saved_column = parser->lexer->column;
    int depth = 1;
    int result = 0;
    int expect_type = 1;    // 下一个 token 是否处于「类型开头」位置
    int paren_depth = 0;    // fn(...) 类型的圆括号
    int bracket_depth = 0;  // [T; N] 类型的方括号

    while (depth > 0) {
        Token *token = get_next_token(parser->lexer);
        if (!token || token->type == TOKEN_EOF) {
            if (token) free_token(token);
            break;
        }
        enum TokenType type = token->type;
        int allowed = 0;
        if (type >= TOKEN_INT && type <= TOKEN_CHAR) {
            allowed = 1;
        } else if (type == TOKEN_IDENTIFIER || type == TOKEN_COMMA ||
                   type == TOKEN_COLON || type == TOKEN_FN ||
                   type == TOKEN_REFERENCE || type == TOKEN_MUT ||
                   type == TOKEN_MULTIPLY || type == TOKEN_LESS_THAN ||
                   type == TOKEN_GREATER_THAN) {
            allowed = 1;
        } else if (type == TOKEN_AND) {
            // `&&` 在类型里只能是 `&&T` 的前缀；出现在标识符后面就是表达式的逻辑与。
            allowed = expect_type;
        } else if (type == TOKEN_LPAREN) {
            paren_depth++;
            allowed = 1;
        } else if (type == TOKEN_RPAREN) {
            if (paren_depth > 0) {
                paren_depth--;
                allowed = 1;
            }
        } else if (type == TOKEN_LBRACKET) {
            bracket_depth++;
            allowed = 1;
        } else if (type == TOKEN_RBRACKET) {
            if (bracket_depth > 0) {
                bracket_depth--;
                allowed = 1;
            }
        } else if (type == TOKEN_SEMICOLON) {
            allowed = bracket_depth > 0;
        }
        if (!allowed) {
            free_token(token);
            break;
        }
        if (type == TOKEN_LESS_THAN) depth++;
        if (type == TOKEN_GREATER_THAN) depth--;
        if (type == TOKEN_IDENTIFIER || type == TOKEN_RPAREN ||
            type == TOKEN_RBRACKET || type == TOKEN_GREATER_THAN ||
            (type >= TOKEN_INT && type <= TOKEN_CHAR)) {
            expect_type = 0;
        } else {
            expect_type = 1;
        }
        free_token(token);
    }
    if (depth == 0) {
        Token *token = get_next_token(parser->lexer);
        result = token->type == expected;
        free_token(token);
    }

    parser->lexer->current = saved_current;
    parser->lexer->line = saved_line;
    parser->lexer->column = saved_column;
    return result;
}

// 泛型函数调用：`name<T>(...)`。
static int looks_like_generic_call(Parser *parser) {
    return generic_arguments_followed_by(parser, TOKEN_LPAREN);
}

// 泛型结构体字面量：`Name<T> { ... }`。
static int looks_like_generic_struct_literal(Parser *parser) {
    return generic_arguments_followed_by(parser, TOKEN_LBRACE);
}

// 泛型枚举的显式类型实参：`Enum<T>.Member(...)`。
static int looks_like_generic_variant(Parser *parser) {
    return generic_arguments_followed_by(parser, TOKEN_DOT);
}

static int is_module_component(const Token *token) {
    if ((token->type == TOKEN_STRING && token->value.string_value) ||
        !token->lexeme ||
        (!isalpha((unsigned char)token->lexeme[0]) && token->lexeme[0] != '_')) {
        return 0;
    }
    for (const char *character = token->lexeme + 1; *character; character++) {
        if (!isalnum((unsigned char)*character) && *character != '_') return 0;
    }
    return 1;
}

static char *append_name_component(char *name, const char *component) {
    size_t size = strlen(name) + strlen(component) + 2;
    char *expanded = realloc(name, size);
    if (!expanded) {
        free(name);
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        tap_bail();
    }
    strcat(expanded, ".");
    strcat(expanded, component);
    return expanded;
}

// 前瞻一个 token，不移动解析位置。调用方负责 free_token。
//
// 只改 lexer 的读取位置，`parser->current_token` 不动 —— 它已经是对应文本的 token 了。
static Token *peek_token(Parser *parser) {
    char *saved_current = parser->lexer->current;
    int saved_line = parser->lexer->line;
    int saved_column = parser->lexer->column;

    Token *token = get_next_token(parser->lexer);

    parser->lexer->current = saved_current;
    parser->lexer->line = saved_line;
    parser->lexer->column = saved_column;
    return token;
}

// 读一个可能带模块前缀的名字：`Type` 或 `alias.Type`。
//
// 类型标注（`let v: vec.Vec<i32>`）和 impl 的目标类型都走这里。点号只在**紧跟标识符**
// 时才吃 —— 类型位置的点不会出现在别处，但前瞻一下能保证将来给类型加上别的后缀语法时
// 不会把点误吞掉。名字拼成 `alias.Type` 这种整串，解析成内部符号名是 Module Loader
// 的事（见 module.c 的 resolve_type_name）。
static char *parse_qualified_name(Parser *parser, const char *expected) {
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, expected);
    }
    char *name = strdup(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);

    while (parser->current_token->type == TOKEN_DOT) {
        Token *next = peek_token(parser);
        int is_identifier = next->type == TOKEN_IDENTIFIER;
        free_token(next);
        if (!is_identifier) break;
        consume(parser, TOKEN_DOT);
        name = append_name_component(name, parser->current_token->lexeme);
        consume(parser, TOKEN_IDENTIFIER);
    }
    return name;
}

// `import a.b.{self, X, Y as Z, *};` 展开成多条 ImportNode，用 base.next 串起来。
//
// 展开后仍然写**完整点分路径**（`a.b.X`），让 Module Loader 沿用原来的
// 「整条路径优先、否则最后一段当成员」两段解析 —— 不在 parser 里复制那套
// 文件系统判断。
//
// `self` 表示模块本身（名称空间导入）。它是普通标识符，所以模块里真有个叫
// `self` 的成员时拿不到 —— 和 Rust 一样，`self` 在组内保留。
//
// 组内允许尾逗号；空组报错（写了个 `{}` 什么都没导入，几乎肯定是手误）。
static ImportNode *parse_import_group(Parser *parser, char *module_name,
                                      int line, int column) {
    consume(parser, TOKEN_LBRACE);

    ImportNode *head = NULL;
    ImportNode *tail = NULL;
    int count = 0;

    while (parser->current_token->type != TOKEN_RBRACE) {
        int is_wildcard = 0;
        int is_self = 0;
        char *member_name = NULL;
        char *full_name = NULL;
        char *alias = NULL;

        if (parser->current_token->type == TOKEN_MULTIPLY) {
            consume(parser, TOKEN_MULTIPLY);
            is_wildcard = 1;
            full_name = strdup(module_name);
        } else {
            if (!is_module_component(parser->current_token)) {
                free(module_name);
                parser_error(parser, "expected module member in import group"); // 中文：期望导入组成员
            }
            member_name = strdup(parser->current_token->lexeme);
            is_self = strcmp(member_name, "self") == 0;
            if (is_self) {
                full_name = strdup(module_name);
            } else {
                full_name = append_name_component(strdup(module_name), member_name);
            }
            consume(parser, parser->current_token->type);
        }

        if (!is_wildcard) {
            if (is_self) {
                // 和 `import a.b;` 一致：裸名取模块名最后一段。
                const char *last_dot = strrchr(module_name, '.');
                alias = strdup(last_dot ? last_dot + 1 : module_name);
            } else {
                alias = strdup(member_name);
            }
            if (parser->current_token->type == TOKEN_AS) {
                consume(parser, TOKEN_AS);
                if (!is_module_component(parser->current_token)) {
                    free(alias);
                    free(full_name);
                    free(member_name);
                    free(module_name);
                    parser_error(parser, "expected module alias"); // 中文：期望模块别名
                }
                free(alias);
                alias = strdup(parser->current_token->lexeme);
                consume(parser, parser->current_token->type);
            }
        }

        ImportNode *node = create_import(full_name, NULL, alias, is_wildcard,
                                         parser->lexer->filename, line, column);
        if (tail) {
            tail->base.next = (ASTNode *)node;
        } else {
            head = node;
        }
        tail = node;
        count++;

        free(alias);
        free(member_name);
        free(full_name);

        if (parser->current_token->type == TOKEN_COMMA) {
            consume(parser, TOKEN_COMMA);
            continue;
        }
        break;
    }

    if (count == 0) {
        free(module_name);
        parser_error(parser, "import group needs at least one member"); // 中文：导入组不能为空
    }

    consume(parser, TOKEN_RBRACE);
    consume(parser, TOKEN_SEMICOLON);
    free(module_name);
    return head;
}

static ImportNode *parse_import(Parser *parser) {
    consume(parser, TOKEN_IMPORT);
    if (!is_module_component(parser->current_token)) {
        parser_error(parser, "expected module name"); // 中文：期望模块名
    }

    int line = parser->current_token->line;
    int column = parser->current_token->column;
    char *module_name = strdup(parser->current_token->lexeme);
    consume(parser, parser->current_token->type);

    // 先按点分路径贪心读完。`mod.*` 里的 `*` 明确是通配标记，读到就停；
    // `mod.member` 的成员段这里无法和模块路径区分（两者都是标识符），
    // 留给 Module Loader 按文件系统解析：整条路径优先当模块名，找不到时
    // 再把最后一段当成员名（见 module.c 的 build_bindings）。
    //
    // 读到 `.{` 说明是分组导入：前面的路径就是模块名，交给 parse_import_group。
    int is_wildcard = 0;
    int is_group = 0;
    while (parser->current_token->type == TOKEN_DOT) {
        consume(parser, TOKEN_DOT);
        if (parser->current_token->type == TOKEN_LBRACE) {
            is_group = 1;
            break;
        }
        if (parser->current_token->type == TOKEN_MULTIPLY) {
            consume(parser, TOKEN_MULTIPLY);
            is_wildcard = 1;
            break;
        }
        if (!is_module_component(parser->current_token)) {
            free(module_name);
            parser_error(parser, "expected module path identifier"); // 中文：期望模块路径标识符
        }

        module_name = append_name_component(module_name, parser->current_token->lexeme);
        consume(parser, parser->current_token->type);
    }

    if (is_group) {
        return parse_import_group(parser, module_name, line, column);
    }

    // 默认裸名取路径最后一段：整模块导入时是模块名，单成员导入时正好是成员名。
    // 通配导入不绑定裸名，alias 置 NULL。
    const char *last_dot = strrchr(module_name, '.');
    char *alias = is_wildcard ? NULL : strdup(last_dot ? last_dot + 1 : module_name);
    if (parser->current_token->type == TOKEN_AS) {
        consume(parser, TOKEN_AS);
        if (!is_module_component(parser->current_token)) {
            free(alias);
            free(module_name);
            parser_error(parser, "expected module alias"); // 中文：期望模块别名
        }
        free(alias);
        alias = strdup(parser->current_token->lexeme);
        consume(parser, parser->current_token->type);
    }

    consume(parser, TOKEN_SEMICOLON);
    ImportNode *import_node = create_import(
        module_name, NULL, alias, is_wildcard, parser->lexer->filename, line, column);
    free(alias);
    free(module_name);
    return import_node;
}

static VarTypeNode *parse_type(Parser *parser);

// 解析 `fn(参数类型, ...)` 或 `fn(参数类型, ...): 返回类型`，调用方已经吃掉了前面的 `*`。
//
// 省略 `: T` 表示无返回值，和普通函数声明省略返回类型的规则一致（tap 没有独立的
// `void` 关键字，省略就是 void）。C 的 `void (*cb)(int)` 因此可以直写成 `*fn(i32)`，
// 不必再借一个假返回类型。
static VarTypeNode *parse_function_pointer_type(Parser *parser) {
    consume(parser, TOKEN_FN);
    consume(parser, TOKEN_LPAREN);

    ASTNode *parameter_types = NULL;
    ASTNode **tail = &parameter_types;
    if (parser->current_token->type != TOKEN_RPAREN) {
        for (;;) {
            ASTNode *parameter = (ASTNode *)parse_type(parser);
            *tail = parameter;
            tail = &parameter->next;
            if (parser->current_token->type != TOKEN_COMMA) break;
            consume(parser, TOKEN_COMMA);
        }
    }
    consume(parser, TOKEN_RPAREN);

    if (parser->current_token->type != TOKEN_COLON) {
        return create_function_pointer_type(parameter_types, NULL);
    }
    consume(parser, TOKEN_COLON);
    return create_function_pointer_type(parameter_types, parse_type(parser));
}

// 类型节点的位置由外层包装统一盖章：`validate_var_type` 报「未知类型名」时要指到
// 源码里的那一段。递归调用（`[T; N]`、`*T`、`&T`、泛型实参）走的还是 parse_type，
// 内层先盖章，外层的 stamp_location 看到已有位置就跳过，留下的都是各自最内层的起点。
static VarTypeNode *parse_type_inner(Parser *parser);

static VarTypeNode *parse_type(Parser *parser) {
    SourceLoc start = current_location(parser);
    VarTypeNode *type = parse_type_inner(parser);
    stamp_location((ASTNode *)type, start);
    return type;
}

static VarTypeNode *parse_type_inner(Parser *parser) {
    // `&&T`：词法层把两个 `&` 合并成 `&&`（表达式里它是逻辑与），所以类型位置要自己
    // 拆开。等价于 `&(&T)` —— 外层固定是共享借用，`mut` 属于内层。
    //
    // `& &T`（带空格）走下面的普通 `&` 分支，本来就能解析；这里只是让紧凑写法也通。
    if (parser->current_token->type == TOKEN_AND) {
        consume(parser, TOKEN_AND);
        int inner_mutable = 0;
        if (parser->current_token->type == TOKEN_MUT) {
            consume(parser, TOKEN_MUT);
            inner_mutable = 1;
        }
        VarTypeNode *inner = create_reference_type(parse_type(parser), inner_mutable);
        return create_reference_type(inner, 0);
    }

    // 借用类型：`&T` 共享、`&mut T` 独占。
    //
    // 类型位置的 `&` 没有歧义（二元按位与不会出现在类型里），所以直接吃掉即可。
    // `mut` 只在这里和取地址表达式里被消费，不是变量修饰符。
    if (parser->current_token->type == TOKEN_REFERENCE) {
        consume(parser, TOKEN_REFERENCE);
        int is_mutable = 0;
        if (parser->current_token->type == TOKEN_MUT) {
            consume(parser, TOKEN_MUT);
            is_mutable = 1;
        }
        VarTypeNode *element_type = parse_type(parser);
        return create_reference_type(element_type, is_mutable);
    }

    if (parser->current_token->type == TOKEN_MULTIPLY) {
        consume(parser, TOKEN_MULTIPLY);
        // `*fn(i32, i32): i32` 是函数指针，和 `*T` 数据指针是两种东西。
        // 类型位置的 `*` 后面只会跟类型，所以看到 `fn` 就能无歧义地分开。
        if (parser->current_token->type == TOKEN_FN) {
            return parse_function_pointer_type(parser);
        }
        VarTypeNode *element_type = parse_type(parser);
        return create_pointer_type(element_type);
    }

    if (parser->current_token->type == TOKEN_LBRACKET) {
        consume(parser, TOKEN_LBRACKET);
        VarTypeNode *element_type = parse_type(parser);
        // `[T]` 是切片元素类型（必须再套 `&` / `&mut`），`[T; N]` 是定长数组。
        // 两者只差一个分号，看下一个 token 就能定。
        if (parser->current_token->type == TOKEN_RBRACKET) {
            consume(parser, TOKEN_RBRACKET);
            return create_slice_type(element_type);
        }
        consume(parser, TOKEN_SEMICOLON);
        if (parser->current_token->type != TOKEN_I32 ||
            !isdigit((unsigned char)parser->current_token->lexeme[0])) {
            free_ast((ASTNode *)element_type);
            parser_error(parser, "array length must be a positive integer literal"); // 中文：数组长度必须是正整数字面量
        }
        uint64_t length = parser->current_token->value.int_value;
        if (length == 0 || length > INT64_MAX) {
            free_ast((ASTNode *)element_type);
            parser_error(parser, "array length must be between 1 and INT64_MAX"); // 中文：数组长度必须在 1 到 INT64_MAX 之间
        }
        consume(parser, TOKEN_I32);
        consume(parser, TOKEN_RBRACKET);
        // 数组节点保留完整元素类型，从而支持多维数组。
        return create_array_type(element_type, length);
    }

    enum LiteralType type;
    enum TokenType token_type = parser->current_token->type;

    switch (token_type) {
        case TOKEN_INT: type = LITERAL_INT; break;
        case TOKEN_UINT: type = LITERAL_UINT; break;
        case TOKEN_I8: type = LITERAL_I8; break;
        case TOKEN_U8: type = LITERAL_U8; break;
        case TOKEN_I16: type = LITERAL_I16; break;
        case TOKEN_U16: type = LITERAL_U16; break;
        case TOKEN_I32: type = LITERAL_I32; break;
        case TOKEN_U32: type = LITERAL_U32; break;
        case TOKEN_I64: type = LITERAL_I64; break;
        case TOKEN_U64: type = LITERAL_U64; break;
        case TOKEN_I128: type = LITERAL_I128; break;
        case TOKEN_U128: type = LITERAL_U128; break;
        case TOKEN_F32: type = LITERAL_F32; break;
        case TOKEN_F64: type = LITERAL_F64; break;
        case TOKEN_BOOL: type = LITERAL_BOOL; break;
        // 两种字符串类型在 AST 中保持独立，后续类型检查才能限制转换方向。
        case TOKEN_STRING: type = LITERAL_STRING; break;
        case TOKEN_C_STRING: type = LITERAL_C_STRING; break;
        case TOKEN_CHAR: type = LITERAL_CHAR; break;
        case TOKEN_IDENTIFIER: {
            // 具名类型：`Point`，或带模块前缀的 `vec.Vec`（见 parse_qualified_name）。
            // 名字原样保留，解析成内部符号名交给 Module Loader。
            char *type_name = parse_qualified_name(parser, "expected type");
            VarTypeNode *named_type = create_enum_type(type_name);
            free(type_name);
            if (parser->current_token->type == TOKEN_LESS_THAN) {
                consume(parser, TOKEN_LESS_THAN);
                add_var_type_argument(named_type, parse_type(parser));
                while (parser->current_token->type == TOKEN_COMMA) {
                    consume(parser, TOKEN_COMMA);
                    add_var_type_argument(named_type, parse_type(parser));
                }
                consume(parser, TOKEN_GREATER_THAN);
            }
            return named_type;
        }
        default:
            parser_error(parser, "expected type"); // 中文：期望类型
            return NULL;
    }

    consume(parser, token_type);
    return create_var_type(type);
}

// 解析一个泛型类型参数，可选带 `: Trait` 或 `: Trait + Other` 约束。
// existing 是该类型参数列表里已有的项，用来查重。
//
// 约束用 trait 名表示，暂存成 struct_name 的 VarTypeNode —— 它不参与类型检查，
// 只在单态化时拿名字去查 impl 表。
static IdentifierNode *parse_type_parameter(Parser *parser, ASTNode *existing) {
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected generic type parameter"); // 中文：期望泛型类型参数
    }
    for (ASTNode *node = existing; node; node = node->next) {
        if (strcmp(((IdentifierNode *)node)->name,
                   parser->current_token->lexeme) == 0) {
            parser_error(parser, "duplicate generic type parameter"); // 中文：重复的泛型类型参数
        }
    }

    IdentifierNode *type_param = create_identifier(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);

    if (parser->current_token->type == TOKEN_COLON) {
        consume(parser, TOKEN_COLON);
        for (;;) {
            if (parser->current_token->type != TOKEN_IDENTIFIER) {
                parser_error(parser, "expected trait name in type parameter bound"); // 中文：期望约束里的 trait 名
            }
            add_type_param_bound(
                type_param, create_struct_type(parser->current_token->lexeme));
            consume(parser, TOKEN_IDENTIFIER);
            if (parser->current_token->type != TOKEN_PLUS) break;
            consume(parser, TOKEN_PLUS);
        }
    }
    return type_param;
}

// 解析顶层枚举声明，枚举成员可用可选尾逗号结束。
static EnumNode *parse_enum(Parser *parser) {
    consume(parser, TOKEN_ENUM);
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected enum name"); // 中文：期望枚举名称
    }

    SourceLoc enum_loc = current_location(parser);
    char *enum_name = strdup(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);
    EnumNode *enum_node = create_enum(enum_name);
    stamp_location((ASTNode *)enum_node, enum_loc);
    free(enum_name);

    // 可选的泛型类型参数，形如 enum Option<T>。
    if (parser->current_token->type == TOKEN_LESS_THAN) {
        consume(parser, TOKEN_LESS_THAN);
        for (;;) {
            add_enum_type_param(
                enum_node, parse_type_parameter(parser, enum_node->type_params));
            if (parser->current_token->type != TOKEN_COMMA) break;
            consume(parser, TOKEN_COMMA);
        }
        consume(parser, TOKEN_GREATER_THAN);
    }

    consume(parser, TOKEN_LBRACE);
    if (parser->current_token->type == TOKEN_RBRACE) {
        parser_error(parser, "enum must declare at least one variant"); // 中文：枚举必须至少声明一个成员
    }

    while (parser->current_token->type != TOKEN_RBRACE &&
           parser->current_token->type != TOKEN_EOF) {
        if (parser->current_token->type != TOKEN_IDENTIFIER) {
            parser_error(parser, "expected enum variant name"); // 中文：期望枚举成员名称
        }
        SourceLoc variant_loc = current_location(parser);
        char *variant_name = strdup(parser->current_token->lexeme);
        consume(parser, TOKEN_IDENTIFIER);
        EnumVariantNode *variant = create_enum_variant(variant_name);
        stamp_location((ASTNode *)variant, variant_loc);
        free(variant_name);

        // 可选的载荷类型列表，形如 Variant(T1, T2)。
        if (parser->current_token->type == TOKEN_LPAREN) {
            consume(parser, TOKEN_LPAREN);
            if (parser->current_token->type == TOKEN_RPAREN) {
                parser_error(parser, "variant payload must declare at least one type"); // 中文：成员载荷至少要声明一个类型
            }
            for (;;) {
                add_enum_variant_payload(variant, parse_type(parser));
                if (parser->current_token->type != TOKEN_COMMA) break;
                consume(parser, TOKEN_COMMA);
            }
            consume(parser, TOKEN_RPAREN);
        }

        add_enum_variant(enum_node, variant);

        if (parser->current_token->type == TOKEN_COMMA) {
            consume(parser, TOKEN_COMMA);
            if (parser->current_token->type == TOKEN_RBRACE) break;
            continue;
        }
        break;
    }

    consume(parser, TOKEN_RBRACE);
    return enum_node;
}

static VarDeclNode *parse_var_decl(Parser *parser, int consume_semicolon) {
    enum TokenType declaration_type = parser->current_token->type;
    int is_const = declaration_type == TOKEN_CONST;
    if (declaration_type != TOKEN_LET && declaration_type != TOKEN_CONST) {
        parser_error(parser, "expected let or const declaration"); // 中文：期望 let 或 const 声明
    }
    consume(parser, declaration_type);

    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, is_const ? "expected constant name" : "expected variable name"); // 中文：期望常量名或变量名
    }
    // 记下名字 token 的位置：let/const 关键字的位置会让符号导出和重命名整体左移。
    SourceLoc name_loc = current_location(parser);
    char *name = strdup(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);

    VarTypeNode *type = NULL;
    if (parser->current_token->type == TOKEN_COLON) {
        consume(parser, TOKEN_COLON);
        type = parse_type(parser);
    } else if (is_const) {
        free(name);
        parser_error(parser, "constant declarations require an explicit type"); // 中文：常量声明必须显式指定类型
    }

    consume(parser, TOKEN_ASSIGN);
    ASTNode *expression = parse_expression(parser);
    if (consume_semicolon) consume(parser, TOKEN_SEMICOLON);

    VarDeclNode *declaration = create_var_decl(name, type, expression, is_const);
    stamp_location((ASTNode *)declaration, name_loc);
    free(name);
    return declaration;
}

// 解析顶层结构体声明，字段以逗号分隔并支持可选尾逗号。
static StructNode *parse_struct(Parser *parser) {
    consume(parser, TOKEN_STRUCT);
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected struct name"); // 中文：期望结构体名称
    }

    SourceLoc struct_loc = current_location(parser);
    char *struct_name = strdup(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);
    StructNode *struct_node = create_struct(struct_name);
    stamp_location((ASTNode *)struct_node, struct_loc);
    free(struct_name);

    if (parser->current_token->type == TOKEN_LESS_THAN) {
        consume(parser, TOKEN_LESS_THAN);
        for (;;) {
            add_struct_type_param(
                struct_node, parse_type_parameter(parser, struct_node->type_params));
            if (parser->current_token->type != TOKEN_COMMA) break;
            consume(parser, TOKEN_COMMA);
        }
        consume(parser, TOKEN_GREATER_THAN);
    }

    // `owned` 曾经是上下文关键字（`struct Foo owned { ... }`），用来声明「这个类型握着
    // 堆资源」。现在这件事由 `impl Drop for Foo { fn drop(&mut self) }` 一个写法承包：
    // 有 Drop impl 就等于 owned（见 generics.c 的 mark_drop_impls_owned）。
    //
    // 这里仍然专门认一下这个位置上的 `owned`，只是为了一句能指导迁移的报错 —— 否则
    // 老代码只能看到「expected '{'」，猜不到该怎么改。消费掉这个标识符是为了让后面
    // 的字段照常解析，一个错误就够，不连带出一串假错。
    if (parser->current_token->type == TOKEN_IDENTIFIER &&
        strcmp(parser->current_token->lexeme, "owned") == 0) {
        parser_error(parser,
                     "`owned` is no longer a keyword; declare `impl Drop for <type>` instead"); // 中文：owned 不再是关键字，改写成 impl Drop for 类型
        consume(parser, TOKEN_IDENTIFIER);
    }

    consume(parser, TOKEN_LBRACE);
    if (parser->current_token->type == TOKEN_RBRACE) {
        parser_error(parser, "struct must declare at least one field"); // 中文：结构体必须至少声明一个字段
    }

    while (parser->current_token->type != TOKEN_RBRACE &&
           parser->current_token->type != TOKEN_EOF) {
        if (parser->current_token->type != TOKEN_IDENTIFIER) {
            parser_error(parser, "expected struct field name"); // 中文：期望结构体字段名
        }
        SourceLoc field_loc = current_location(parser);
        char *field_name = strdup(parser->current_token->lexeme);
        consume(parser, TOKEN_IDENTIFIER);
        consume(parser, TOKEN_COLON);
        VarTypeNode *field_type = parse_type(parser);
        StructFieldNode *field = create_struct_field(field_name, field_type);
        stamp_location((ASTNode *)field, field_loc);
        free(field_name);
        add_struct_field(struct_node, field);

        if (parser->current_token->type == TOKEN_COMMA) {
            consume(parser, TOKEN_COMMA);
            if (parser->current_token->type == TOKEN_RBRACE) break;
            continue;
        }
        break;
    }

    consume(parser, TOKEN_RBRACE);
    return struct_node;
}

// 解析代码块（由花括号包围的语句序列）
static ASTNode *parse_statement(Parser *parser);
static ASTNode *parse_match(Parser *parser, int as_value);

// 解析 asm! 的约束参数：`reg` / `mem` / `imm` 或字符串字面量（如 "a"、"Nd"）。
static char *parse_asm_constraint(Parser *parser, const char *kind_name) {
    if (parser->current_token->type == TOKEN_STRING) {
        const char *value = parser->current_token->value.string_value;
        if (!value || !value[0]) {
            parser_error(parser, "asm constraint must not be empty"); // 中文：汇编约束不能为空
        }
        char *copy = strdup(value);
        consume(parser, TOKEN_STRING);
        return copy;
    }
    if (parser->current_token->type == TOKEN_IDENTIFIER) {
        const char *name = parser->current_token->lexeme;
        const char *normalized = NULL;
        if (strcmp(name, "reg") == 0) normalized = "r";
        else if (strcmp(name, "mem") == 0) normalized = "m";
        else if (strcmp(name, "imm") == 0) normalized = "i";
        if (!normalized) {
            char message[256];
            snprintf(message, sizeof(message),
                     "unknown asm constraint '%s' (use reg, mem, imm or a string literal)",
                     name); // 中文：未知的汇编约束
            parser_error(parser, message);
        }
        char *copy = strdup(normalized);
        consume(parser, TOKEN_IDENTIFIER);
        return copy;
    }
    char message[128];
    snprintf(message, sizeof(message),
             "expected asm constraint in '%s(...)'", kind_name); // 中文：期望汇编约束
    parser_error(parser, message);
    return NULL;
}

// 解析一条 asm! 操作数：in/out/inout/clobber(...) 或 const 表达式。
static AsmOperandNode *parse_asm_operand(Parser *parser) {
    if (parser->current_token->type == TOKEN_CONST) {
        consume(parser, TOKEN_CONST);
        ASTNode *expression = parse_expression(parser);
        return create_asm_operand(ASM_OPERAND_CONST, "i", expression);
    }
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser,
            "expected asm operand (in, out, inout, const or clobber)"); // 中文：期望汇编操作数
    }
    const char *name = parser->current_token->lexeme;
    enum AsmOperandKind kind;
    if (strcmp(name, "in") == 0) kind = ASM_OPERAND_IN;
    else if (strcmp(name, "out") == 0) kind = ASM_OPERAND_OUT;
    else if (strcmp(name, "inout") == 0) kind = ASM_OPERAND_INOUT;
    else if (strcmp(name, "clobber") == 0) kind = ASM_OPERAND_CLOBBER;
    else {
        parser_error(parser,
            "expected asm operand (in, out, inout, const or clobber)"); // 中文：期望汇编操作数
        return NULL;
    }
    consume(parser, TOKEN_IDENTIFIER);
    consume(parser, TOKEN_LPAREN);
    if (kind == ASM_OPERAND_CLOBBER) {
        // consume() 会释放旧 token（连同 string_value / lexeme 缓冲区），
        // 所以必须在消费前复制名字，不能先存下指针再消费。
        char *copy = NULL;
        if (parser->current_token->type == TOKEN_STRING) {
            const char *text = parser->current_token->value.string_value;
            copy = strdup(text ? text : "");
            consume(parser, TOKEN_STRING);
        } else if (parser->current_token->type == TOKEN_IDENTIFIER) {
            copy = strdup(parser->current_token->lexeme);
            consume(parser, TOKEN_IDENTIFIER);
        } else {
            parser_error(parser, "clobber expects a register or memory name"); // 中文：clobber 需要名字
        }
        if (!copy || !copy[0]) {
            free(copy);
            parser_error(parser, "clobber name must not be empty"); // 中文：clobber 名字不能为空
        }
        consume(parser, TOKEN_RPAREN);
        AsmOperandNode *operand =
            create_asm_operand(ASM_OPERAND_CLOBBER, copy, NULL);
        free(copy);
        return operand;
    }
    char *constraint = parse_asm_constraint(parser, name);
    consume(parser, TOKEN_RPAREN);
    ASTNode *expression = parse_expression(parser);
    AsmOperandNode *operand = create_asm_operand(kind, constraint, expression);
    free(constraint);
    return operand;
}

// 解析内联汇编语句：`asm!("模板" [, 操作数...]);`。
// 模板是单个字符串字面量，使用目标汇编语法（x86_64 下为 AT&T），可含多条指令；
// 占位符写成 `{}` / `{N}`，字面 `$` 会自动转义。
static ASTNode *parse_asm_statement(Parser *parser) {
    consume(parser, TOKEN_ASM);
    consume(parser, TOKEN_NOT);
    consume(parser, TOKEN_LPAREN);
    Token *token = parser->current_token;
    if (token->type != TOKEN_STRING || !token->value.string_value) {
        parser_error(parser, "asm! expects a string literal template"); // 中文：asm! 需要字符串字面量模板
    }
    AsmOperandNode *operands = NULL;
    AsmOperandNode **tail = &operands;
    char *template_copy = strdup(token->value.string_value);
    consume(parser, TOKEN_STRING);
    while (parser->current_token->type == TOKEN_COMMA) {
        consume(parser, TOKEN_COMMA);
        if (parser->current_token->type == TOKEN_RPAREN) break;
        AsmOperandNode *operand = parse_asm_operand(parser);
        *tail = operand;
        tail = &operand->next;
    }
    AsmNode *asm_node = create_asm(template_copy, operands);
    free(template_copy);
    consume(parser, TOKEN_RPAREN);
    consume(parser, TOKEN_SEMICOLON);
    return (ASTNode *)asm_node;
}

// 解析一条语句；不消费包围代码块的右大括号。
static ASTNode *parse_statement(Parser *parser) {
    // 位置取语句首 token：var_decl / return / if 都会先消费关键字再建节点，
    // 那时 current_token 已经前移，所以必须在分发之前记下来。
    SourceLoc start = current_location(parser);
    ASTNode *node = NULL;

    if (parser->current_token->type == TOKEN_IMPORT) {
        // import 只有顶层一种位置：模块别名是文件级绑定，挂在 ProgramNode 的 imports
        // 链表上，写在函数体里既不会被装载，也没有任何语义。不单独拦的话会一路走到
        // 「expected assignment, increment, ...」——那句话对用户毫无指向性。
        parser_error(parser,
            "`import` is only allowed at the top level, not inside a function"); // 中文：import 只能出现在顶层
        return NULL;
    }

    if (parser->current_token->type == TOKEN_HASH) {
        AttributeNode *attributes = parse_attributes(parser);
        if (parser->current_token->type != TOKEN_LET &&
            parser->current_token->type != TOKEN_CONST) {
            parser_error(parser,
                "attributes can only be applied to let or const declarations here");
        }
        validate_attributes(parser, attributes, ATTR_TARGET_VAR);
        VarDeclNode *declaration = parse_var_decl(parser, 1);
        declaration->attributes = attributes;
        node = (ASTNode *)declaration;
    } else if (parser->current_token->type == TOKEN_LET ||
        parser->current_token->type == TOKEN_CONST) {
        node = (ASTNode *)parse_var_decl(parser, 1);
    } else if (parser->current_token->type == TOKEN_RETURN) {
        // 解析返回语句。裸 `return;` 只允许出现在无返回值函数里，语义阶段校验。
        consume(parser, TOKEN_RETURN);

        ASTNode *expression = NULL;
        if (parser->current_token->type != TOKEN_SEMICOLON) {
            expression = parse_expression(parser);
        }

        consume(parser, TOKEN_SEMICOLON);
        node = (ASTNode *)create_return(expression);
    } else if (parser->current_token->type == TOKEN_ASM) {
        node = parse_asm_statement(parser);
    } else if (parser->current_token->type == TOKEN_IF) {
        node = parse_if_statement(parser);
    } else if (parser->current_token->type == TOKEN_FOR) {
        node = parse_for_statement(parser);
    } else if (parser->current_token->type == TOKEN_WHILE) {
        node = parse_while_statement(parser);
    } else if (parser->current_token->type == TOKEN_BREAK ||
               parser->current_token->type == TOKEN_CONTINUE) {
        node = parse_loop_control_statement(parser);
    } else if (parser->current_token->type == TOKEN_MATCH) {
        node = parse_match(parser, 0);
    } else if (is_module_component(parser->current_token) ||
               parser->current_token->type == TOKEN_MULTIPLY) {
        // `*` 开头只有一种合法语句：`*p = v`（解引用写），其余形态（`*p;`）由
        // parse_simple_statement 报「expected assignment, increment, ...」。
        node = parse_expression_statement(parser);
    } else {
        parser_error(parser, "expected statement"); // 中文：期望语句
        return NULL;
    }

    stamp_location(node, start);
    return node;
}

static ASTNode *parse_block(Parser *parser) {
    // 创建一个临时的函数节点来存储代码块中的语句
    FunctionNode *block = create_function("block");

    // 解析代码块中的语句
    while (parser->current_token->type != TOKEN_RBRACE && parser->current_token->type != TOKEN_EOF) {
        // 语句级恢复点：parser_error 会 longjmp 回这里，然后由
        // recover_to_statement_end 跳到本语句的 `;` 之后，丢掉这条坏语句继续。
        // 嵌套块各设各的返回点，跳的永远是最内层那个。
        ParserErrorFrame frame;
        frame.previous = parser->error_frame;
        parser->error_frame = &frame;

        if (setjmp(frame.jump) == 0) {
            add_statement(block, parse_statement(parser));
        } else {
            recover_to_statement_end(parser);
        }

        parser->error_frame = frame.previous;
    }

    // 保存语句列表并释放临时函数节点
    ASTNode *statements = block->body;
    free(block->name);
    free(block);

    return statements;
}

// 解析条件语句（if、elseif、else）
static ASTNode *parse_if_statement(Parser *parser) {
    // 检查当前token是否是if或elseif
    if (parser->current_token->type == TOKEN_IF) {
        consume(parser, TOKEN_IF);
    } else if (parser->current_token->type == TOKEN_ELSEIF) {
        consume(parser, TOKEN_ELSEIF);
    } else {
        parser_error(parser, "expected if or elseif keyword"); // 中文：期望 if 或 elseif 关键字
        return NULL;
    }
    
    // 解析条件表达式
    consume(parser, TOKEN_LPAREN);
    ASTNode *condition = parse_expression(parser);
    consume(parser, TOKEN_RPAREN);
    
    // 解析条件为真时执行的代码块
    consume(parser, TOKEN_LBRACE);
    ASTNode *consequence = parse_block(parser);
    consume(parser, TOKEN_RBRACE);
    
    // 解析可选的 else 或 elseif 部分。
    //
    // 两条路径产出的都是「语句链表」：else 块走 parse_block，`else if` / `elseif`
    // 递归回来的是单个 if 节点（它的 next 为 NULL，天然就是长度 1 的链表）。
    // 下游因此不需要、也不应该按节点类型区分这两者（见 IfStatementNode.alternative）。
    ASTNode *alternative = NULL;
    if (parser->current_token->type == TOKEN_ELSE) {
        consume(parser, TOKEN_ELSE);

        // `else if` 与 `elseif` 等价，都继续解析下一个条件分支。
        if (parser->current_token->type == TOKEN_IF) {
            alternative = parse_if_statement(parser);
        } else {
            // 解析 else 代码块
            consume(parser, TOKEN_LBRACE);
            alternative = parse_block(parser);
            consume(parser, TOKEN_RBRACE);
        }
    } else if (parser->current_token->type == TOKEN_ELSEIF) {
        // 递归解析下一个条件分支（elseif）
        alternative = parse_if_statement(parser);
    }
    
    // 创建条件语句节点
    IfStatementNode *if_node = create_if_statement(condition, consequence, alternative);
    return (ASTNode *)if_node;
}

// 解析 match 解构语句：
//   match (value) {
//       Enum.Variant(a, b) => { ... }
//       _ => { ... }
//   }
// 分支体既可以是代码块，也可以是单条语句。
static ASTNode *parse_match(Parser *parser, int as_value) {
    consume(parser, TOKEN_MATCH);
    consume(parser, TOKEN_LPAREN);
    ASTNode *expression = parse_expression(parser);
    consume(parser, TOKEN_RPAREN);

    MatchStatementNode *statement = create_match_statement(expression);
    statement->is_expression = as_value ? 1 : 0;

    consume(parser, TOKEN_LBRACE);
    if (parser->current_token->type == TOKEN_RBRACE) {
        parser_error(parser, "match must declare at least one arm"); // 中文：match 至少要有一个分支
    }

    while (parser->current_token->type != TOKEN_RBRACE &&
           parser->current_token->type != TOKEN_EOF) {
        int arm_line = parser->current_token->line;
        int arm_column = parser->current_token->column;
        MatchArmNode *arm = NULL;

        if (parser->current_token->type == TOKEN_IDENTIFIER &&
            strcmp(parser->current_token->lexeme, "_") == 0) {
            // 通配分支。
            consume(parser, TOKEN_IDENTIFIER);
            if (parser->current_token->type == TOKEN_LPAREN) {
                parser_error(parser, "wildcard arm cannot bind payload values"); // 中文：通配分支不能绑定载荷
            }
            arm = create_match_arm(NULL, NULL);
        } else {
            // 模式是 `Enum.Variant`，枚举名可以带模块前缀（`a.Color.Red`）—— 所以整串
            // 读完再按**最后一个点**切：前面是枚举名，最后一段是成员名。
            char *full = parse_qualified_name(parser, "expected match pattern");
            const char *last_dot = strrchr(full, '.');
            if (!last_dot || last_dot == full || !last_dot[1]) {
                free(full);
                parser_error(parser, "match pattern must be Enum.Variant or _"); // 中文：match 模式必须是 Enum.Variant 或 _
            }
            size_t enum_length = (size_t)(last_dot - full);
            char *enum_name = malloc(enum_length + 1);
            if (!enum_name) {
                free(full);
                fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
                tap_bail();
            }
            memcpy(enum_name, full, enum_length);
            enum_name[enum_length] = '\0';
            char *variant_name = strdup(last_dot + 1);
            free(full);

            arm = create_match_arm(enum_name, variant_name);
            free(enum_name);
            free(variant_name);

            // 可选的载荷绑定列表。
            if (parser->current_token->type == TOKEN_LPAREN) {
                consume(parser, TOKEN_LPAREN);
                if (parser->current_token->type == TOKEN_RPAREN) {
                    parser_error(parser, "binding list must declare at least one name"); // 中文：绑定列表至少要有一个名字
                }
                for (;;) {
                    if (parser->current_token->type != TOKEN_IDENTIFIER) {
                        parser_error(parser, "expected binding name"); // 中文：期望绑定变量名
                    }
                    char *binding_name = strdup(parser->current_token->lexeme);
                    consume(parser, TOKEN_IDENTIFIER);
                    IdentifierNode *binding = create_identifier(binding_name);
                    free(binding_name);
                    add_match_binding(arm, binding);

                    if (parser->current_token->type != TOKEN_COMMA) break;
                    consume(parser, TOKEN_COMMA);
                }
                consume(parser, TOKEN_RPAREN);
            }
        }

        arm->filename = strdup(parser->lexer->filename);
        arm->line = arm_line;
        arm->column = arm_column;

        consume(parser, TOKEN_FAT_ARROW);

        if (as_value) {
            // 表达式形式：分支是值表达式，或者一个以 return / break / continue 结束的块
            // （`{ 语句...; return v; }`，块本身不产出分支值，控制流提前离开）。
            // 末尾可以写逗号或分号分隔，也可以什么都不写。
            if (parser->current_token->type == TOKEN_LBRACE) {
                consume(parser, TOKEN_LBRACE);
                arm->body = parse_match_arm_block(parser, &arm->value);
                consume(parser, TOKEN_RBRACE);
            } else {
                arm->value = parse_expression(parser);
            }
            if (parser->current_token->type == TOKEN_COMMA) {
                consume(parser, TOKEN_COMMA);
            } else if (parser->current_token->type == TOKEN_SEMICOLON) {
                consume(parser, TOKEN_SEMICOLON);
            }
        } else if (parser->current_token->type == TOKEN_LBRACE) {
            consume(parser, TOKEN_LBRACE);
            arm->body = parse_block(parser);
            consume(parser, TOKEN_RBRACE);
        } else {
            arm->body = parse_statement(parser);
        }

        add_match_arm(statement, arm);
    }

    consume(parser, TOKEN_RBRACE);
    return (ASTNode *)statement;
}

// 解析第一个参数之后的其余参数（`name: type` 序列，末尾可以跟 `...`）。
//
// 单独拆出来是因为 `&self` 走的是另一条分支，但「剩下的参数」和普通函数的写法
// 完全一样，没必要重复一遍。
static void parse_remaining_params(Parser *parser, FunctionNode *function) {
    while (parser->current_token->type == TOKEN_COMMA) {
        consume(parser, TOKEN_COMMA);

        // `...` 变参标记：必须位于参数列表末尾。extern 声明直接绑 C 的变参 ABI；
        // 普通函数的变参只能原样转发给另一个变参函数，函数体形态由 Codegen 校验。
        if (parser->current_token->type == TOKEN_ELLIPSIS) {
            function->is_variadic = 1;
            consume(parser, TOKEN_ELLIPSIS);
            if (parser->current_token->type != TOKEN_RPAREN) {
                parser_error(parser, "variadic marker `...` must be the last parameter"); // 中文：变参标记必须是最后一个参数
            }
            break;
        }

        if (parser->current_token->type != TOKEN_IDENTIFIER) {
            parser_error(parser, "expected parameter name"); // 中文：期望参数名
        }

        SourceLoc param_loc = current_location(parser);
        char *param_name = strdup(parser->current_token->lexeme);
        consume(parser, TOKEN_IDENTIFIER);
        IdentifierNode *param = create_identifier(param_name);
        stamp_location((ASTNode *)param, param_loc);
        free(param_name);
        add_param(function, param);

        // 解析参数类型；未标注时使用默认 i32，保持参数与类型链表对齐。
        VarTypeNode *param_type = create_var_type(LITERAL_I32);
        if (parser->current_token->type == TOKEN_COLON) {
            consume(parser, TOKEN_COLON);
            free(param_type);
            param_type = parse_type(parser);
        }
        add_param_type(function, param_type);
    }
}

// 解析普通函数定义或无函数体的外部函数声明。
//
// self_type 非空表示「这是 impl 块里的方法」，此时允许第一个参数写成
// `&self` / `&mut self`：它没有类型标注，类型要从 impl 的目标类型补出来。
// 顶层函数和 extern 声明传 NULL。
//
// 传完整的类型节点而不是名字，是因为 `impl Vec<T>` 的接收者必须补成 `&mut Vec<T>`：
// 只拼字符串会得到 `&mut Vec`，类型实参丢了，方法查找就永远匹配不上 `Vec$i32`。
static FunctionNode *parse_function(Parser *parser, int is_extern,
                                    const VarTypeNode *self_type) {
    // 解析 fn 关键字
    consume(parser, TOKEN_FN);
    
    // 解析函数名
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected function name"); // 中文：期望函数名
    }
    char *function_name = strdup(parser->current_token->lexeme);
    int function_line = parser->current_token->line;
    int function_column = parser->current_token->column;
    consume(parser, TOKEN_IDENTIFIER);
    
    // 创建函数节点
    FunctionNode *function = create_function(function_name);
    function->filename = strdup(parser->lexer->filename);
    function->line = function_line;
    function->column = function_column;
    function->is_extern = is_extern;
    free(function_name);

    // 解析函数名后的泛型类型参数，例如 fn identity<T, U>(...) 或 fn f<T: Show>(...)。
    if (parser->current_token->type == TOKEN_LESS_THAN) {
        consume(parser, TOKEN_LESS_THAN);
        for (;;) {
            add_type_param(
                function, parse_type_parameter(parser, function->type_params));
            if (parser->current_token->type != TOKEN_COMMA) break;
            consume(parser, TOKEN_COMMA);
        }
        consume(parser, TOKEN_GREATER_THAN);
    }
    
    // 解析参数列表
    consume(parser, TOKEN_LPAREN);

    // `...` 不能单独出现：C 的变参 ABI 要求省略号之前至少有一个具名参数，
    // 否则调用方无从推断变参起始位置。
    if (parser->current_token->type == TOKEN_ELLIPSIS) {
        parser_error(parser, "variadic marker `...` requires at least one named parameter"); // 中文：变参标记前至少要有一个具名参数
    }

    // 解析参数
    if (parser->current_token->type == TOKEN_REFERENCE) {
        // `&self` / `&mut self`：impl 方法的接收者简写。
        //
        // 脱糖成一个**普通参数**：名字固定为 `self`，类型是 `&T`（T = impl 的目标类型）。
        // 这样方法体里的 `self.x` 和任何引用变量的字段访问走完全同一条路径，
        // 解析、语义、Codegen 都不需要为它开特例。
        if (!self_type) {
            parser_error(parser, "`&self` is only allowed as the first parameter of an impl method"); // 中文：&self 只能用作 impl 方法的第一个参数
        }
        consume(parser, TOKEN_REFERENCE);
        int self_is_mutable = 0;
        if (parser->current_token->type == TOKEN_MUT) {
            consume(parser, TOKEN_MUT);
            self_is_mutable = 1;
        }
        if (parser->current_token->type != TOKEN_IDENTIFIER ||
            strcmp(parser->current_token->lexeme, "self") != 0) {
            parser_error(parser, "expected `self` after `&` in the receiver position"); // 中文：`&` 之后必须是 self
        }
        SourceLoc self_loc = current_location(parser);
        consume(parser, TOKEN_IDENTIFIER);
        IdentifierNode *self_param = create_identifier("self");
        stamp_location((ASTNode *)self_param, self_loc);
        add_param(function, self_param);
        add_param_type(function, create_reference_type(
            tap_type_clone((VarTypeNode *)self_type), self_is_mutable));
        parse_remaining_params(parser, function);
    } else if (parser->current_token->type == TOKEN_IDENTIFIER) {
        // 解析第一个参数
        char *param_name = strdup(parser->current_token->lexeme);
        // impl 里的裸 `self` 是**按值接收者**，类型就是 impl 的目标类型。
        // 不这样处理它会被当成「名字叫 self、没写类型所以默认 i32 的参数」，
        // 最后报成 `takes 'i32' as its receiver`，完全指不到问题所在。
        int is_value_receiver =
            self_type && strcmp(param_name, "self") == 0;
        SourceLoc param_loc = current_location(parser);
        consume(parser, TOKEN_IDENTIFIER);
        IdentifierNode *param = create_identifier(param_name);
        stamp_location((ASTNode *)param, param_loc);
        free(param_name);
        add_param(function, param);

        // 解析参数类型；未标注时使用默认 i32，保持参数与类型链表对齐。
        VarTypeNode *param_type = create_var_type(LITERAL_I32);
        if (parser->current_token->type == TOKEN_COLON) {
            consume(parser, TOKEN_COLON);
            free(param_type);
            param_type = parse_type(parser);
        } else if (is_value_receiver) {
            free(param_type);
            param_type = tap_type_clone((VarTypeNode *)self_type);
        }
        add_param_type(function, param_type);
        
        parse_remaining_params(parser, function);
    }
    
    consume(parser, TOKEN_RPAREN);
    
    // 解析函数返回类型（如果有）
    if (parser->current_token->type == TOKEN_COLON) {
        consume(parser, TOKEN_COLON);

        function->return_type = parse_type(parser);
    }

    // External functions end after their signature and are implemented by the C Runtime.
    if (is_extern) {
        consume(parser, TOKEN_SEMICOLON);
        return function;
    }
    
    // 解析函数体：语句分派统一交给 parse_statement，避免和 parse_block 重复。
    consume(parser, TOKEN_LBRACE);
    // 函数体内允许出现 `...` 转发，靠 variadic_depth 标记作用域。
    parser->variadic_depth += function->is_variadic;
    function->body = parse_block(parser);
    parser->variadic_depth -= function->is_variadic;
    consume(parser, TOKEN_RBRACE);

    return function;
}

// 解析函数调用
static ASTNode *parse_function_call(Parser *parser, char *function_name) {
    // 创建函数调用节点
    FunctionCallNode *function_call = create_function_call(function_name);

    // 解析显式泛型实参，例如 malloc<i32>(...)。
    if (parser->current_token->type == TOKEN_LESS_THAN) {
        consume(parser, TOKEN_LESS_THAN);
        add_type_argument(function_call, parse_type(parser));
        while (parser->current_token->type == TOKEN_COMMA) {
            consume(parser, TOKEN_COMMA);
            add_type_argument(function_call, parse_type(parser));
        }
        consume(parser, TOKEN_GREATER_THAN);
    }
    
    // 解析参数列表
    consume(parser, TOKEN_LPAREN);
    
    // 解析参数
    if (parser->current_token->type == TOKEN_ELLIPSIS) {
        parser_error(parser, "`...` must follow at least one named argument"); // 中文：`...` 前面至少要有一个具名实参
    }
    if (parser->current_token->type != TOKEN_RPAREN) {
        // 解析第一个参数
        ASTNode *arg_expression = parse_expression(parser);
        add_argument(function_call, arg_expression);
        
        // 解析更多参数
        while (parser->current_token->type == TOKEN_COMMA) {
            consume(parser, TOKEN_COMMA);

            // `...` 展开：把本函数的变参原样转发给被调用者。它只在变参函数体内
            // 有意义（否则无变参可转发），而且必须是实参列表的最后一项。
            if (parser->current_token->type == TOKEN_ELLIPSIS) {
                if (parser->variadic_depth == 0) {
                    parser_error(parser, "`...` can only forward the variadic arguments of the enclosing variadic function"); // 中文：`...` 只能转发所在变参函数的变参
                }
                consume(parser, TOKEN_ELLIPSIS);
                if (parser->current_token->type != TOKEN_RPAREN) {
                    parser_error(parser, "`...` must be the last argument"); // 中文：`...` 必须是最后一个实参
                }
                function_call->forwards_variadic = 1;
                break;
            }

            arg_expression = parse_expression(parser);
            add_argument(function_call, arg_expression);
        }
    }
    
    consume(parser, TOKEN_RPAREN);
    
    return (ASTNode *)function_call;
}

static ASTNode *parse_expression_statement(Parser *parser) {
    return parse_simple_statement(parser, 1);
}

// 把已经解析出来的表达式补成一条简单语句（赋值 / 下标赋值 / 字段赋值 / 解引用赋值 /
// 自增自减 / 函数调用语句），并消费结尾分号。parse_simple_statement 和 match 块分支
// 的「语句还是分支值」判定共用这一段。
static ASTNode *finish_simple_statement(Parser *parser, ASTNode *expression,
                                        int consume_semicolon) {
    ASTNode *statement = expression;

    if (expression && expression->type == NODE_IDENTIFIER &&
        parser->current_token->type == TOKEN_ASSIGN) {
        const char *name = ((IdentifierNode *)expression)->name;
        consume(parser, TOKEN_ASSIGN);
        statement = (ASTNode *)create_assignment(name, parse_expression(parser));
        free_ast(expression);
    } else if (expression && expression->type == NODE_INDEX_EXPRESSION &&
               parser->current_token->type == TOKEN_ASSIGN) {
        consume(parser, TOKEN_ASSIGN);
        statement = (ASTNode *)create_index_assignment(
            (IndexExpressionNode *)expression, parse_expression(parser));
    } else if (expression && expression->type == NODE_FIELD_ACCESS &&
               parser->current_token->type == TOKEN_ASSIGN) {
        // `expr.field = v`：接收者不是标识符（`make().x`、`arr[0].x`、`p.inner.value`）。
        // 标识符接收者的写法 `p.x = v` 在解析期只是一串带点的名字，由 names.c 改写。
        consume(parser, TOKEN_ASSIGN);
        statement = (ASTNode *)create_field_assignment(
            (FieldAccessNode *)expression, parse_expression(parser));
    } else if (expression && expression->type == NODE_DEREFERENCE &&
               parser->current_token->type == TOKEN_ASSIGN) {
        // `*p = v` 是「写 p 指向的那个对象」，语义上就是 `p[0] = v`。
        //
        // 这里直接脱糖成下标赋值，不为它新增 AST 节点：借用检查、codegen、泛型克隆、
        // 跨模块改名都已经认 NODE_INDEX_ASSIGNMENT，走同一条路不会有「漏补某个遍历器」
        // 的风险。反过来，如果保留一个独立节点，就得在十来处 switch 里都补一遍。
        consume(parser, TOKEN_ASSIGN);
        DereferenceNode *deref = (DereferenceNode *)expression;
        ASTNode *target = deref->operand;
        SourceLoc target_loc = expression->loc;
        deref->operand = NULL; // 所有权转给下标表达式，deref 本体随后释放
        free_ast(expression);
        IndexExpressionNode *index_target = create_index_expression(
            target, (ASTNode *)create_int_literal(0));
        stamp_location((ASTNode *)index_target, target_loc);
        statement = (ASTNode *)create_index_assignment(
            index_target, parse_expression(parser));
    } else if (expression && expression->type == NODE_IDENTIFIER &&
               (parser->current_token->type == TOKEN_INCREMENT ||
                parser->current_token->type == TOKEN_DECREMENT)) {
        const char *name = ((IdentifierNode *)expression)->name;
        enum BinaryOpType operation = parser->current_token->type == TOKEN_INCREMENT
            ? OP_ADD
            : OP_SUBTRACT;
        consume(parser, parser->current_token->type);
        ASTNode *one = (ASTNode *)create_int_literal(1);
        ASTNode *updated = binary_node(operation, expression, one);
        statement = (ASTNode *)create_assignment(name, updated);
    } else if (!expression || expression->type != NODE_FUNCTION_CALL) {
        parser_error(parser, "expected assignment, increment, decrement, or function call"); // 中文：期望赋值、自增、自减或函数调用
    }

    if (consume_semicolon) consume(parser, TOKEN_SEMICOLON);
    return statement;
}

static ASTNode *parse_simple_statement(Parser *parser, int consume_semicolon) {
    return finish_simple_statement(parser, parse_expression(parser), consume_semicolon);
}

// match 表达式块分支的语句体：`{ 语句...; 末尾可选的表达式值 }`。
//
// 和普通语句块的区别只在最后一条：不是关键字开头的语句先按表达式解析，如果紧跟 `}`，
// 它就是这个块分支的值（`{ print("x"); 1 }`）；否则再按普通简单语句收尾（必须有 `;`）。
// 返回语句链表，块分支的末尾表达式通过 value_out 交出去。
static ASTNode *parse_match_arm_block(Parser *parser, ASTNode **value_out) {
    FunctionNode *block = create_function("block");
    *value_out = NULL;

    while (parser->current_token->type != TOKEN_RBRACE &&
           parser->current_token->type != TOKEN_EOF) {
        ParserErrorFrame frame;
        frame.previous = parser->error_frame;
        parser->error_frame = &frame;

        if (setjmp(frame.jump) == 0) {
            enum TokenType type = parser->current_token->type;
            int statement_keyword = type == TOKEN_LET || type == TOKEN_CONST ||
                                    type == TOKEN_RETURN || type == TOKEN_ASM ||
                                    type == TOKEN_IF || type == TOKEN_FOR ||
                                    type == TOKEN_WHILE || type == TOKEN_BREAK ||
                                    type == TOKEN_CONTINUE || type == TOKEN_MATCH ||
                                    type == TOKEN_HASH;
            if (statement_keyword) {
                add_statement(block, parse_statement(parser));
            } else {
                ASTNode *expression = parse_expression(parser);
                if (parser->current_token->type == TOKEN_RBRACE) {
                    // 末尾表达式就是分支值，块到此结束。
                    *value_out = expression;
                    parser->error_frame = frame.previous;
                    break;
                }
                add_statement(block, finish_simple_statement(parser, expression, 1));
            }
        } else {
            recover_to_statement_end(parser);
        }

        parser->error_frame = frame.previous;
    }

    ASTNode *statements = block->body;
    free(block->name);
    free(block);
    return statements;
}

static VarDeclNode *parse_for_initializer(Parser *parser) {
    return parse_var_decl(parser, 0);
}

static ASTNode *parse_for_statement(Parser *parser) {
    consume(parser, TOKEN_FOR);
    consume(parser, TOKEN_LPAREN);

    ASTNode *initializer = NULL;
    if (parser->current_token->type == TOKEN_LET ||
        parser->current_token->type == TOKEN_CONST) {
        initializer = (ASTNode *)parse_for_initializer(parser);
    } else if (parser->current_token->type != TOKEN_SEMICOLON) {
        initializer = parse_simple_statement(parser, 0);
    }
    consume(parser, TOKEN_SEMICOLON);

    ASTNode *condition = NULL;
    if (parser->current_token->type != TOKEN_SEMICOLON) {
        condition = parse_expression(parser);
    }
    consume(parser, TOKEN_SEMICOLON);

    ASTNode *update = NULL;
    if (parser->current_token->type != TOKEN_RPAREN) {
        update = parse_simple_statement(parser, 0);
    }
    consume(parser, TOKEN_RPAREN);

    consume(parser, TOKEN_LBRACE);
    parser->loop_depth++;
    ASTNode *body = parse_block(parser);
    parser->loop_depth--;
    consume(parser, TOKEN_RBRACE);

    return (ASTNode *)create_for_statement(initializer, condition, update, body);
}

static ASTNode *parse_while_statement(Parser *parser) {
    consume(parser, TOKEN_WHILE);
    consume(parser, TOKEN_LPAREN);
    ASTNode *condition = parse_expression(parser);
    consume(parser, TOKEN_RPAREN);

    consume(parser, TOKEN_LBRACE);
    parser->loop_depth++;
    ASTNode *body = parse_block(parser);
    parser->loop_depth--;
    consume(parser, TOKEN_RBRACE);

    return (ASTNode *)create_for_statement(NULL, condition, NULL, body);
}

static ASTNode *parse_loop_control_statement(Parser *parser) {
    enum TokenType type = parser->current_token->type;
    if (parser->loop_depth == 0) {
        parser_error(parser, type == TOKEN_BREAK
            ? "break can only be used inside a loop" // 中文：break 只能在循环中使用
            : "continue can only be used inside a loop"); // 中文：continue 只能在循环中使用
    }

    consume(parser, type);
    consume(parser, TOKEN_SEMICOLON);
    return type == TOKEN_BREAK
        ? create_break_statement()
        : create_continue_statement();
}

// 解析因子（标识符或整数）
static ASTNode *parse_array_literal(Parser *parser) {
    consume(parser, TOKEN_LBRACKET);
    ArrayLiteralNode *array = create_array_literal();
    if (parser->current_token->type != TOKEN_RBRACKET) {
        add_array_element(array, parse_expression(parser));
        if (parser->current_token->type == TOKEN_SEMICOLON) {
            consume(parser, TOKEN_SEMICOLON);
            if (parser->current_token->type != TOKEN_I32 ||
                !isdigit((unsigned char)parser->current_token->lexeme[0])) {
                free_ast((ASTNode *)array);
                parser_error(parser, "array repeat initializer length must be a positive integer literal"); // 中文：数组重复初始化长度必须是正整数数字面量
            }
            // 长度直接取词法阶段算好的值，这样 0x10 这类非十进制写法也能用。
            uint64_t repeat_count = parser->current_token->value.int_value;
            if (repeat_count == 0 || repeat_count > INT64_MAX) {
                free_ast((ASTNode *)array);
                parser_error(parser, "array repeat initializer length must be between 1 and INT64_MAX"); // 中文：数组重复初始化长度必须在 1 到 INT64_MAX 之间
            }
            consume(parser, TOKEN_I32);
            set_array_repeat(array, repeat_count);
        } else {
            while (parser->current_token->type == TOKEN_COMMA) {
                consume(parser, TOKEN_COMMA);
                add_array_element(array, parse_expression(parser));
            }
        }
    }
    consume(parser, TOKEN_RBRACKET);
    return (ASTNode *)array;
}

// 解析结构体字面量：Type { field: value, ... }。
static ASTNode *parse_struct_literal(Parser *parser, const char *struct_name) {
    StructLiteralNode *literal = create_struct_literal((char *)struct_name);
    if (parser->current_token->type == TOKEN_LESS_THAN) {
        consume(parser, TOKEN_LESS_THAN);
        add_struct_literal_type_argument(literal, parse_type(parser));
        while (parser->current_token->type == TOKEN_COMMA) {
            consume(parser, TOKEN_COMMA);
            add_struct_literal_type_argument(literal, parse_type(parser));
        }
        consume(parser, TOKEN_GREATER_THAN);
    }
    consume(parser, TOKEN_LBRACE);

    if (parser->current_token->type != TOKEN_RBRACE) {
        for (;;) {
            if (parser->current_token->type != TOKEN_IDENTIFIER) {
                free_ast((ASTNode *)literal);
                parser_error(parser, "expected struct initializer field name"); // 中文：期望结构体初始化字段名
            }
            SourceLoc field_loc = current_location(parser);
            char *field_name = strdup(parser->current_token->lexeme);
            consume(parser, TOKEN_IDENTIFIER);
            consume(parser, TOKEN_COLON);
            ASTNode *expression = parse_expression(parser);
            StructInitFieldNode *field =
                create_struct_init_field(field_name, expression);
            // 位置取字段名。字段没写 / 类型不对这类诊断报在这里才指得准。
            stamp_location((ASTNode *)field, field_loc);
            free(field_name);
            add_struct_init_field(literal, field);

            if (parser->current_token->type != TOKEN_COMMA) break;
            consume(parser, TOKEN_COMMA);
            if (parser->current_token->type == TOKEN_RBRACE) break;
        }
    }

    consume(parser, TOKEN_RBRACE);
    return (ASTNode *)literal;
}

// 解析 sizeof(T)；T 使用与变量声明相同的完整类型语法。
static ASTNode *parse_sizeof_expression(Parser *parser) {
    consume(parser, TOKEN_SIZEOF);
    consume(parser, TOKEN_LPAREN);
    VarTypeNode *operand_type = parse_type(parser);
    consume(parser, TOKEN_RPAREN);
    return (ASTNode *)create_sizeof(operand_type);
}

// 解析 alignof(T)。
static ASTNode *parse_alignof_expression(Parser *parser) {
    consume(parser, TOKEN_ALIGNOF);
    consume(parser, TOKEN_LPAREN);
    VarTypeNode *operand_type = parse_type(parser);
    consume(parser, TOKEN_RPAREN);
    return (ASTNode *)create_alignof(operand_type);
}

// 解析 offsetof(T, field)。
static ASTNode *parse_offsetof_expression(Parser *parser) {
    consume(parser, TOKEN_OFFSETOF);
    consume(parser, TOKEN_LPAREN);
    VarTypeNode *operand_type = parse_type(parser);
    if (parser->current_token->type != TOKEN_COMMA) {
        free_ast((ASTNode *)operand_type);
        parser_error(parser, "offsetof expects a field name after ','"); // 中文：offsetof 需要逗号后的字段名
    }
    consume(parser, TOKEN_COMMA);
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        free_ast((ASTNode *)operand_type);
        parser_error(parser, "offsetof expects a field name"); // 中文：offsetof 需要字段名
    }
    char *field_name = strdup(parser->current_token->lexeme);
    consume(parser, TOKEN_IDENTIFIER);
    consume(parser, TOKEN_RPAREN);
    OffsetofNode *node = create_offsetof(operand_type, field_name);
    free(field_name);
    return (ASTNode *)node;
}

static ASTNode *parse_primary(Parser *parser) {
    Token *token = parser->current_token;

    if (token->type == TOKEN_SIZEOF) {
        return parse_sizeof_expression(parser);
    }
    if (token->type == TOKEN_ALIGNOF) {
        return parse_alignof_expression(parser);
    }
    if (token->type == TOKEN_OFFSETOF) {
        return parse_offsetof_expression(parser);
    }
    if (token->type == TOKEN_I32 && isdigit((unsigned char)token->lexeme[0])) {
        LiteralNode *int_literal = create_int_literal_text(token->lexeme);
        consume(parser, TOKEN_I32);
        return (ASTNode *)int_literal;
    }
    if (token->type == TOKEN_F32 && isdigit((unsigned char)token->lexeme[0])) {
        LiteralNode *float_literal = create_float_literal(token->value.float_value);
        float_literal->literal_type = LITERAL_F32;
        consume(parser, TOKEN_F32);
        return (ASTNode *)float_literal;
    }
    if (token->type == TOKEN_NULL) {
        consume(parser, TOKEN_NULL);
        return (ASTNode *)create_null_literal();
    }

    if (token->type == TOKEN_BOOL &&
        (strcmp(token->lexeme, "true") == 0 ||
         strcmp(token->lexeme, "false") == 0)) {
        LiteralNode *bool_literal = create_bool_literal(token->value.bool_value);
        consume(parser, TOKEN_BOOL);
        return (ASTNode *)bool_literal;
    }
    if (token->type == TOKEN_STRING && token->value.string_value) {
        // 长度从 token 里拿：转义可以产出 NUL，strlen 会在那里截断。
        LiteralNode *string_literal = create_string_literal_bytes(
            token->value.string_value, token->string_length);
        consume(parser, TOKEN_STRING);
        return (ASTNode *)string_literal;
    }
    if (token->type == TOKEN_CHAR_LITERAL) {
        LiteralNode *char_literal = create_char_literal(token->value.char_value);
        consume(parser, TOKEN_CHAR_LITERAL);
        return (ASTNode *)char_literal;
    }
    if (token->type == TOKEN_LBRACKET) {
        return parse_array_literal(parser);
    }
    if (is_module_component(token)) {
        int line = token->line;
        int column = token->column;
        enum TokenType token_type = token->type;
        char *name = strdup(token->lexeme);
        consume(parser, token_type);

        // 泛型枚举的显式类型实参：`Enum<T>.Member(...)` 或 `Enum<T>.Member`。
        // 实参先收集成链表，等构造调用或标识符建好后再挂上去。
        ASTNode *explicit_arguments = NULL;
        if (looks_like_generic_variant(parser)) {
            consume(parser, TOKEN_LESS_THAN);
            for (;;) {
                append_type_argument(&explicit_arguments, parse_type(parser));
                if (parser->current_token->type != TOKEN_COMMA) break;
                consume(parser, TOKEN_COMMA);
            }
            consume(parser, TOKEN_GREATER_THAN);

            consume(parser, TOKEN_DOT);
            if (!is_module_component(parser->current_token)) {
                free(name);
                parser_error(parser, "expected variant name after type arguments"); // 中文：期望类型实参之后的成员名
            }
            name = append_name_component(name, parser->current_token->lexeme);
            consume(parser, parser->current_token->type);
        }

        while (parser->current_token->type == TOKEN_DOT) {
            consume(parser, TOKEN_DOT);
            if (!is_module_component(parser->current_token)) {
                free(name);
                parser_error(parser, "expected namespace member"); // 中文：期望名称空间成员
            }
            name = append_name_component(name, parser->current_token->lexeme);
            consume(parser, parser->current_token->type);
        }

        // 结构体字面量要放在点号循环**之后**判断：`a.Point { x: 1 }` 里的名字是
        // 循环拼完才知道的，先判断就只能看到 `a`、后面跟着 `.`，于是漏掉。
        if (parser->current_token->type == TOKEN_LBRACE ||
            looks_like_generic_struct_literal(parser)) {
            ASTNode *literal = parse_struct_literal(parser, name);
            free(name);
            return literal;
        }

        if (parser->current_token->type == TOKEN_LPAREN ||
            looks_like_generic_call(parser)) {
            ASTNode *function_call = parse_function_call(parser, name);
            FunctionCallNode *call = (FunctionCallNode *)function_call;
            call->filename = strdup(parser->lexer->filename);
            call->line = line;
            call->column = column;
            call->enum_type_arguments = explicit_arguments;
            free(name);
            return function_call;
        }

        IdentifierNode *identifier = create_identifier(name);
        identifier->enum_type_arguments = explicit_arguments;
        free(name);
        return (ASTNode *)identifier;
    }
    if (token->type == TOKEN_LPAREN) {
        consume(parser, TOKEN_LPAREN);
        ASTNode *expression = parse_expression(parser);
        consume(parser, TOKEN_RPAREN);
        return expression;
    }

    parser_error(parser, "expected factor (integer, string, array, identifier, or parenthesized expression)"); // 中文：期望因子（整数、字符串、数组、标识符或括号表达式）
    return NULL;
}

static ASTNode *parse_factor_inner(Parser *parser) {
    // match 出现在表达式位置时按「表达式形式」解析：每个分支是一个值。
    if (parser->current_token->type == TOKEN_MATCH) {
        return parse_match(parser, 1);
    }

    if (parser->current_token->type == TOKEN_REFERENCE) {
        consume(parser, TOKEN_REFERENCE);
        // `&mut x` 是独占借用；`&x` 是共享借用。词法层只有一个 `&`，`mut` 紧跟其后
        // 就一定是借用标记 —— 标识符不可能叫 `mut`（它已经是关键字）。
        int is_mutable = 0;
        if (parser->current_token->type == TOKEN_MUT) {
            consume(parser, TOKEN_MUT);
            is_mutable = 1;
        }
        return (ASTNode *)create_reference(parse_factor(parser), is_mutable);
    }

    // 前缀 `*` 解引用：`*p`、`**pp`。
    //
    // 因子位置的 `*` 只可能是前缀 —— 二元乘号由 parse_term 处理（它先取一个
    // factor，看到 `*` 才再取一个 factor），所以 `2 * *p` 也能正确解析成
    // 2 * (*p)：parse_term 拿到 2 之后，parse_factor 又会遇到前缀 `*`。
    if (parser->current_token->type == TOKEN_MULTIPLY) {
        consume(parser, TOKEN_MULTIPLY);
        return (ASTNode *)create_dereference(parse_factor(parser));
    }

    if (parser->current_token->type == TOKEN_MINUS) {
        consume(parser, TOKEN_MINUS);
        ASTNode *factor = parse_factor(parser);
        return (ASTNode *)create_binary_op(
            OP_SUBTRACT, (ASTNode *)create_int_literal(0), factor);
    }

    // 逻辑非直接降级为与 false 比较，复用已有的比较运算语义。
    if (parser->current_token->type == TOKEN_NOT) {
        consume(parser, TOKEN_NOT);
        ASTNode *factor = parse_factor(parser);
        return (ASTNode *)create_binary_op(
            OP_EQUAL, factor, (ASTNode *)create_bool_literal(0));
    }

    // 按位取反降级为 `x ^ -1`：全 1 与 x 异或就是逐位取反。
    // LLVMConstInt 对全 1 值只取低位，所以各宽度下都能得到正确的 -1。
    if (parser->current_token->type == TOKEN_BITWISE_NOT) {
        consume(parser, TOKEN_BITWISE_NOT);
        ASTNode *factor = parse_factor(parser);
        return (ASTNode *)create_binary_op(
            OP_BITWISE_XOR, factor, (ASTNode *)create_int_literal((uint64_t)-1));
    }

    // 后缀链的起点：`p[0].f` 里 `[0]` 的下标节点是内层节点，parse_expression 的
    // 收尾盖章只会盖到最外层的字段访问，所以下标节点必须在这里自己盖章 ——
    // 否则空指针守卫从下标路径进来时拿不到源码位置，消息只有一句
    // "Null pointer dereference"，没有 `--> file:line:col`。
    SourceLoc receiver_loc = current_location(parser);
    ASTNode *expression = parse_primary(parser);
    for (;;) {
        // 后缀 `?`：Result 传播，失败时从当前函数提前返回 Err。
        // 绑定最紧，`a?[0]` 读作 `(a?)[0]`。
        if (parser->current_token->type == TOKEN_QUESTION) {
            int line = parser->current_token->line;
            int column = parser->current_token->column;
            consume(parser, TOKEN_QUESTION);
            TryNode *try_node = create_try(expression);
            try_node->filename = strdup(parser->lexer->filename);
            try_node->line = line;
            try_node->column = column;
            expression = (ASTNode *)try_node;
            continue;
        }

        if (parser->current_token->type == TOKEN_LBRACKET) {
            consume(parser, TOKEN_LBRACKET);
            ASTNode *index = parse_expression(parser);
            consume(parser, TOKEN_RBRACKET);
            IndexExpressionNode *index_expression =
                create_index_expression(expression, index);
            // 用接收者的起点盖章：空指针守卫和越界检查都报这个位置。
            stamp_location((ASTNode *)index_expression, receiver_loc);
            expression = (ASTNode *)index_expression;
            continue;
        }

        // 标识符接收者会在 parse_primary 中解析为限定调用（例如 s.len()）。
        // 此处处理字符串字面量、数组元素和函数返回值：后面跟 `(` 的字符串内建方法走内建路径，
        // 其余 `.成员` 一律当字段访问（`arr[0].x`、`make().x`、`a.b.c`）。
        if (parser->current_token->type == TOKEN_DOT) {
            int line = parser->current_token->line;
            int column = parser->current_token->column;
            consume(parser, TOKEN_DOT);
            if (parser->current_token->type != TOKEN_IDENTIFIER) {
                free_ast(expression);
                parser_error(parser, "expected member name after `.`");
            }
            SourceLoc member_loc = current_location(parser);
            char *member_name = strdup(parser->current_token->lexeme);
            consume(parser, TOKEN_IDENTIFIER);

            // 字符串字面量 / 通用表达式上的内建方法：名字表在 string_methods.c，
            // 只有跟着 `(` 才按内建方法解析，否则仍然是字段访问。
            const StringMethodSpec *method = string_method_find(member_name);
            const char *internal_name = method ? method->internal : NULL;

            if (internal_name && parser->current_token->type == TOKEN_LPAREN) {
                consume(parser, TOKEN_LPAREN);
                // 将接收者作为第一个内部参数保存。
                FunctionCallNode *call = create_function_call(internal_name);
                call->filename = strdup(parser->lexer->filename);
                call->line = line;
                call->column = column;
                add_argument(call, expression);
                if (parser->current_token->type != TOKEN_RPAREN) {
                    add_argument(call, parse_expression(parser));
                }
                while (parser->current_token->type == TOKEN_COMMA) {
                    consume(parser, TOKEN_COMMA);
                    add_argument(call, parse_expression(parser));
                }
                consume(parser, TOKEN_RPAREN);
                free(member_name);
                expression = (ASTNode *)call;
                continue;
            }

            // `expr.method(...)`：接收者是任意表达式，显式记在 receiver 上。
            //
            // 解析期分不出「方法」和「模块函数」（`a.b()` 两种都可能），所以这里只负责
            // 建节点；到底是哪个由后面的阶段按接收者类型判定。标识符接收者的
            // `p.method()` 在解析期还是一串带点的名字，由 names.c 统一改写。
            if (parser->current_token->type == TOKEN_LPAREN) {
                FunctionCallNode *call = create_function_call(member_name);
                call->filename = strdup(parser->lexer->filename);
                call->line = line;
                call->column = column;
                call->receiver = expression;
                free(member_name);
                consume(parser, TOKEN_LPAREN);
                if (parser->current_token->type != TOKEN_RPAREN) {
                    add_argument(call, parse_expression(parser));
                }
                while (parser->current_token->type == TOKEN_COMMA) {
                    consume(parser, TOKEN_COMMA);
                    add_argument(call, parse_expression(parser));
                }
                consume(parser, TOKEN_RPAREN);
                stamp_location((ASTNode *)call, member_loc);
                expression = (ASTNode *)call;
                continue;
            }

            FieldAccessNode *access = create_field_access(expression, member_name);
            // 位置盖在**字段名**上：`p.y` 报「没有字段 y」时指到 y，而不是整条链的起点。
            // 内层节点（`p.y.z` 里的 `p.y`）以前从没盖过章，诊断报到它头上就没有 `-->`。
            stamp_location((ASTNode *)access, member_loc);
            access->filename = strdup(parser->lexer->filename);
            access->line = line;
            access->column = column;
            free(member_name);
            expression = (ASTNode *)access;
            continue;
        }

        // 显式类型转换：`expression as Type`。放在因子层，保证转换绑定在
        // 算术和比较运算之前，并支持链式转换（`value as i64 as String`）。
        if (parser->current_token->type == TOKEN_AS) {
            int line = parser->current_token->line;
            int column = parser->current_token->column;
            consume(parser, TOKEN_AS);
            CastNode *cast = create_cast(expression, parse_type(parser));
            cast->filename = strdup(parser->lexer->filename);
            cast->line = line;
            cast->column = column;
            expression = (ASTNode *)cast;
            continue;
        }

        break;
    }
    return expression;
}

// 因子入口：给结果节点盖上起始 token 的位置。
//
// 二元表达式的操作数不走 parse_expression（只有括号内、实参这些才走），所以它们
// 以前从来没有位置 —— `if (value == 1)` 里借用检查报到 value 头上时只能打一句
// 没有 `--> 文件:行:列` 的错误。递归进内层时内层先盖，外层看到已有位置就跳过，
// 和 parse_expression 是同一套规则。
static ASTNode *parse_factor(Parser *parser) {
    SourceLoc start = current_location(parser);
    ASTNode *node = parse_factor_inner(parser);
    stamp_location(node, start);
    return node;
}

// 解析项（乘除取模）
static ASTNode *parse_term(Parser *parser) {
    ASTNode *left = parse_factor(parser);
    
    while (parser->current_token->type == TOKEN_MULTIPLY ||
           parser->current_token->type == TOKEN_DIVIDE ||
           parser->current_token->type == TOKEN_MODULO) {
        Token *token = parser->current_token;
        if (token->type == TOKEN_MULTIPLY) {
            consume(parser, TOKEN_MULTIPLY);
            left = binary_node(OP_MULTIPLY, left, parse_factor(parser));
        } else if (token->type == TOKEN_DIVIDE) {
            consume(parser, TOKEN_DIVIDE);
            left = binary_node(OP_DIVIDE, left, parse_factor(parser));
        } else {
            consume(parser, TOKEN_MODULO);
            left = binary_node(OP_MODULO, left, parse_factor(parser));
        }
    }
    
    return left;
}

// 判断 token 是否是比较运算符。
static int is_comparison_operator(enum TokenType type) {
    return type == TOKEN_EQUAL || type == TOKEN_NOT_EQUAL ||
           type == TOKEN_LESS_THAN || type == TOKEN_GREATER_THAN ||
           type == TOKEN_LESS_THAN_OR_EQUAL || type == TOKEN_GREATER_THAN_OR_EQUAL;
}

// 解析比较表达式（==, !=, <, >, <=, >=）。
// 比较运算符不允许连续写：`a < b > c` 按左结合会算成 `(a < b) > c`，语义反直觉，
// 而且 `a < b > (c)` 的 token 序列和泛型调用 `a<b>(c)` 相同。需要多条件时用 `&&` / `||`，
// 比大小结果再比较时写括号：`(a < b) > (c)`。
static ASTNode *parse_comparison(Parser *parser) {
    ASTNode *left = parse_shift(parser);

    if (is_comparison_operator(parser->current_token->type)) {
        Token *token = parser->current_token;
        enum BinaryOpType op_type;

        switch (token->type) {
            case TOKEN_EQUAL:
                op_type = OP_EQUAL;
                break;
            case TOKEN_NOT_EQUAL:
                op_type = OP_NOT_EQUAL;
                break;
            case TOKEN_LESS_THAN:
                op_type = OP_LESS_THAN;
                break;
            case TOKEN_GREATER_THAN:
                op_type = OP_GREATER_THAN;
                break;
            case TOKEN_LESS_THAN_OR_EQUAL:
                op_type = OP_LESS_THAN_OR_EQUAL;
                break;
            case TOKEN_GREATER_THAN_OR_EQUAL:
                op_type = OP_GREATER_THAN_OR_EQUAL;
                break;
            default:
                parser_error(parser, "expected comparison operator"); // 中文：期望比较操作符
                return NULL;
        }

        consume(parser, token->type);
        left = binary_node(op_type, left, parse_shift(parser));

        if (is_comparison_operator(parser->current_token->type)) {
            parser_error(parser,
                         "comparison operators cannot be chained; "
                         "combine them with && or parentheses");
        }
    }

    return left;
}

// 解析表达式（加减）
static ASTNode *parse_addition(Parser *parser) {
    ASTNode *left = parse_term(parser);
    
    while (parser->current_token->type == TOKEN_PLUS || parser->current_token->type == TOKEN_MINUS) {
        Token *token = parser->current_token;
        if (token->type == TOKEN_PLUS) {
            consume(parser, TOKEN_PLUS);
            left = binary_node(OP_ADD, left, parse_term(parser));
        } else if (token->type == TOKEN_MINUS) {
            consume(parser, TOKEN_MINUS);
            left = binary_node(OP_SUBTRACT, left, parse_term(parser));
        }
    }
    
    return left;
}

// 解析移位（<< >>）。词法层不合并双字符，靠前瞻判断是不是成对的 `<` / `>`；
// 单个 `<` / `>` 属于比较运算，留给 parse_comparison 处理。
static ASTNode *parse_shift(Parser *parser) {
    ASTNode *left = parse_addition(parser);

    while (parser->current_token->type == TOKEN_LESS_THAN ||
           parser->current_token->type == TOKEN_GREATER_THAN) {
        enum TokenType operator_type = parser->current_token->type;
        if (peek_next_token_type(parser) != operator_type) break;

        consume(parser, operator_type);
        consume(parser, operator_type);
        left = binary_node(
            operator_type == TOKEN_LESS_THAN ? OP_SHIFT_LEFT : OP_SHIFT_RIGHT,
            left, parse_addition(parser));
    }

    return left;
}

// 解析按位与（&）。一元位置的 `&` 是取地址，在 parse_factor 里就被消耗了；
// 能走到这里的 `&` 一定是二元运算符。
static ASTNode *parse_bitwise_and(Parser *parser) {
    ASTNode *left = parse_comparison(parser);

    while (parser->current_token->type == TOKEN_REFERENCE) {
        consume(parser, TOKEN_REFERENCE);
        left = binary_node(
            OP_BITWISE_AND, left, parse_comparison(parser));
    }

    return left;
}

// 解析按位异或（^）。优先级低于按位与，高于按位或。
static ASTNode *parse_bitwise_xor(Parser *parser) {
    ASTNode *left = parse_bitwise_and(parser);

    while (parser->current_token->type == TOKEN_BITWISE_XOR) {
        consume(parser, TOKEN_BITWISE_XOR);
        left = binary_node(
            OP_BITWISE_XOR, left, parse_bitwise_and(parser));
    }

    return left;
}

// 解析按位或（|）。优先级低于按位异或，高于逻辑与。
static ASTNode *parse_bitwise_or(Parser *parser) {
    ASTNode *left = parse_bitwise_xor(parser);

    while (parser->current_token->type == TOKEN_BITWISE_OR) {
        consume(parser, TOKEN_BITWISE_OR);
        left = binary_node(
            OP_BITWISE_OR, left, parse_bitwise_xor(parser));
    }

    return left;
}

// 解析逻辑与（&&）。优先级低于比较，高于逻辑或。
static ASTNode *parse_logical_and(Parser *parser) {
    ASTNode *left = parse_bitwise_or(parser);

    while (parser->current_token->type == TOKEN_AND) {
        consume(parser, TOKEN_AND);
        left = binary_node(OP_AND, left, parse_bitwise_or(parser));
    }

    return left;
}

// 解析逻辑或（||）。优先级低于逻辑与。
static ASTNode *parse_logical_or(Parser *parser) {
    ASTNode *left = parse_logical_and(parser);

    while (parser->current_token->type == TOKEN_OR) {
        consume(parser, TOKEN_OR);
        left = binary_node(OP_OR, left, parse_logical_and(parser));
    }

    return left;
}

static ASTNode *parse_expression(Parser *parser) {
    // 位置取表达式首 token。递归进入内层时，内层会先 stamp，外层的 stamp_location
    // 看到已有位置就跳过，所以每个节点留下的是自己最内层的起始位置。
    SourceLoc start = current_location(parser);
    ASTNode *node = parse_logical_or(parser);
    stamp_location(node, start);
    return node;
}

// 解析程序
// trait 里的一个方法签名：`fn name(self, a: T) -> R;`
// `self` 是接收者标记，不带类型标注；其余参数照常写 `name: type`。
static TraitMethodNode *parse_trait_method(Parser *parser) {
    consume(parser, TOKEN_FN);
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected method name in trait"); // 中文：期望 trait 里的方法名
    }
    int line = parser->current_token->line;
    int column = parser->current_token->column;
    TraitMethodNode *method = create_trait_method(
        parser->current_token->lexeme, parser->lexer->filename, line, column);
    consume(parser, TOKEN_IDENTIFIER);

    consume(parser, TOKEN_LPAREN);
    // 方法必须有接收者：trait 约束的是「类型上能调用的方法」。
    // 三种写法：`self`（按值）、`&self`（共享借用）、`&mut self`（独占借用）。
    method->has_self = 1;
    if (parser->current_token->type == TOKEN_REFERENCE) {
        consume(parser, TOKEN_REFERENCE);
        method->self_is_reference = 1;
        if (parser->current_token->type == TOKEN_MUT) {
            consume(parser, TOKEN_MUT);
            method->self_is_mutable = 1;
        }
        if (parser->current_token->type != TOKEN_IDENTIFIER ||
            strcmp(parser->current_token->lexeme, "self") != 0) {
            parser_error(parser, "expected `self` after `&` in the receiver position"); // 中文：`&` 之后必须是 self
        }
        consume(parser, TOKEN_IDENTIFIER);
    } else {
        if (parser->current_token->type != TOKEN_IDENTIFIER ||
            strcmp(parser->current_token->lexeme, "self") != 0) {
            parser_error(parser, "trait method must take `self` as its first parameter"); // 中文：trait 方法第一个参数必须是 self
        }
        consume(parser, TOKEN_IDENTIFIER);
    }

    while (parser->current_token->type == TOKEN_COMMA) {
        consume(parser, TOKEN_COMMA);
        if (parser->current_token->type != TOKEN_IDENTIFIER) {
            parser_error(parser, "expected parameter name"); // 中文：期望参数名
        }
        consume(parser, TOKEN_IDENTIFIER);
        if (parser->current_token->type != TOKEN_COLON) {
            parser_error(parser, "expected `:` after parameter name"); // 中文：参数名后期望冒号
        }
        consume(parser, TOKEN_COLON);
        add_trait_method_param_type(method, parse_type(parser));
    }
    consume(parser, TOKEN_RPAREN);

    if (parser->current_token->type == TOKEN_COLON) {
        consume(parser, TOKEN_COLON);
        method->return_type = parse_type(parser);
    }
    consume(parser, TOKEN_SEMICOLON);
    return method;
}

// 顶层 trait 声明：`trait Name { fn m(self) -> R; ... }`
static TraitNode *parse_trait(Parser *parser) {
    consume(parser, TOKEN_TRAIT);
    if (parser->current_token->type != TOKEN_IDENTIFIER) {
        parser_error(parser, "expected trait name"); // 中文：期望 trait 名
    }
    int line = parser->current_token->line;
    int column = parser->current_token->column;
    TraitNode *trait_node = create_trait(
        parser->current_token->lexeme, parser->lexer->filename, line, column);
    consume(parser, TOKEN_IDENTIFIER);

    consume(parser, TOKEN_LBRACE);
    while (parser->current_token->type != TOKEN_RBRACE) {
        if (parser->current_token->type != TOKEN_FN) {
            parser_error(parser, "expected method signature in trait"); // 中文：期望 trait 里的方法签名
        }
        add_trait_method(trait_node, parse_trait_method(parser));
    }
    consume(parser, TOKEN_RBRACE);
    return trait_node;
}

// impl 里的方法在脱糖成普通函数时，名字加上类型后缀（`show$Point`），这样多个类型实现
// 同一个 trait 时不会撞名。Codegen 的方法匹配（method_name_matches）按第一个 `$` 切分，
// 所以 `x.show()` 仍然能解析到它。
static char *impl_method_name(const char *method_name, const char *type_name) {
    size_t size = strlen(method_name) + strlen(type_name) + 2;
    char *name = malloc(size);
    if (!name) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        tap_bail();
    }
    snprintf(name, size, "%s$%s", method_name, type_name);
    return name;
}

// 往类型参数链表尾部追加一个节点。
static void append_type_param_node(ASTNode **head, IdentifierNode *param) {
    ASTNode **tail = head;
    while (*tail) tail = &(*tail)->next;
    *tail = (ASTNode *)param;
}

// 复制一个类型参数（名字 + 约束）。
//
// impl 头里的参数要和块内方法各存一份：方法那份会被单态化改名后释放，impl 自己那份
// 还要留给 `&self` 拼接接收者类型、以及模块改名时跳过。
static IdentifierNode *clone_type_param(const IdentifierNode *source) {
    IdentifierNode *copy = create_identifier(source->name);
    for (ASTNode *node = source->type_bounds; node; node = node->next) {
        add_type_param_bound(copy, tap_type_clone((VarTypeNode *)node));
    }
    return copy;
}

// 把 impl 头里的类型参数插到方法原有类型参数的**前面**。
//
// 顺序固定成「impl 的在前」，所有方法实例化出来的后缀顺序才一致：一个造 `drop$Vec$i32`
// 一个造 `show$Vec$i32`，按接收者类型查找时才对得上。
static void prepend_type_params(FunctionNode *function, ASTNode *params) {
    if (!params) return;
    ASTNode *tail = params;
    while (tail->next) tail = tail->next;
    tail->next = function->type_params;
    function->type_params = params;
}

// 由 impl 的目标类型拼出完整类型节点：`Vec` + `<T>` → `Vec<T>`。
//
// 必须用 create_enum_type 而不是 create_struct_type：AST 里「还没解析到声明的具名类型」
// 一律挂在 enum_name 上（parse_type 就是这么建的），单态化靠 `enum_name 是类型参数名`
// 来识别 `T`。写成 struct_name 的话 `unify_type` 会把 `T` 当成一个叫 T 的具体结构体，
// 绑定收集不到，实例化出来的名字里就永远缺实参。
static VarTypeNode *impl_self_type(const ImplNode *impl_node) {
    VarTypeNode *type = create_enum_type(impl_node->type_name);
    ASTNode **tail = &type->type_arguments;
    for (ASTNode *node = impl_node->type_params; node; node = node->next) {
        VarTypeNode *argument =
            create_enum_type(((IdentifierNode *)node)->name);
        *tail = (ASTNode *)argument;
        tail = &argument->base.next;
    }
    return type;
}

// 顶层 impl 块，两种写法：
//
//   impl Trait for Type { fn m(v: Type, ...): R { ... } ... }   // trait 实现
//   impl Type { fn m(v: Type, ...): R { ... } ... }             // 固有实现（没有 trait）
//
// 两种写法都允许目标类型带类型参数（`impl Drop for Vec<T>` / `impl Vec<T>`）：头里的
// `<T>` 解析成 ImplNode.type_params，随后**并进块内每个方法的 type_params**，于是
// 脱糖出来的 `drop$Vec` 会被现有的单态化改成 `drop$Vec$i32`，与结构体实例名
// （`Vec$i32`）共用同一套 `type_key` 后缀。方法查找、约束检查、Codegen 都不需要为
// 「impl 自己带参数」开新分支。
//
// 块内的方法直接脱糖成顶层函数（改名 + 挂进 program->functions），impl 节点只记归属信息。
// 两种写法脱糖结果完全一样，区别只有 `trait_name` 是不是 NULL：方法查找按「类型 + 方法名」
// 走（见 borrow.c 的 find_method_function_for、codegen 的 method_name_matches），本来就不看
// trait，所以固有 impl 的方法天然可调用。trait 侧只影响两件事：泛型约束
// （type_implements_trait 只认有 trait 名的 impl）和签名比对（validate_impl_signatures 跳过
// 没有 trait 的 impl）。
static ImplNode *parse_impl(Parser *parser, ProgramNode *program) {
    consume(parser, TOKEN_IMPL);
    int line = parser->current_token->line;
    int column = parser->current_token->column;
    // 两种写法都可能带模块前缀：`impl a.Point { }` / `impl Show for a.Point { }`。
    // 前缀只对目标类型有意义（trait 名不参与模块私有改名），但用同一个读法不影响
    // `impl Trait for Type`：trait 名后面跟的是 `for`，点号循环不会触发。
    char *first_name = parse_qualified_name(
        parser, "expected a trait or type name after `impl`");

    // 第一个名字后面跟 `for` 就是 `impl Trait for Type`，否则它是固有 impl 的目标类型。
    char *trait_name = NULL;
    char *type_name = NULL;
    if (parser->current_token->type == TOKEN_FOR) {
        consume(parser, TOKEN_FOR);
        trait_name = first_name;
        type_name = parse_qualified_name(parser, "expected type name after `for`");
    } else {
        type_name = first_name;
        first_name = NULL;
    }
    // 目标类型可以带类型参数：`impl Drop for Vec<T>` / `impl Vec<T>`。
    //
    // 只接受类型参数名，不接受具体实参：`impl Show for Vec<i32>` 表示「只为这一个实例
    // 实现」，那需要和模板 impl 一起做重叠判定（coherence），现在还没有。这里给一条
    // 指得清楚的诊断，而不是让它掉进「expected generic type parameter」。
    ASTNode *type_params = NULL;
    if (parser->current_token->type == TOKEN_LESS_THAN) {
        consume(parser, TOKEN_LESS_THAN);
        for (;;) {
            if (parser->current_token->type != TOKEN_IDENTIFIER) {
                parser_error(parser,
                             "impl for a concrete generic type is not supported yet; "
                             "use a type parameter instead (e.g. `impl Show for Vec<T>`)"); // 中文：暂不支持为具体泛型实例实现 trait
            }
            append_type_param_node(
                &type_params, parse_type_parameter(parser, type_params));
            if (parser->current_token->type != TOKEN_COMMA) break;
            consume(parser, TOKEN_COMMA);
        }
        consume(parser, TOKEN_GREATER_THAN);
    }

    ImplNode *impl_node = create_impl(
        trait_name, type_name, parser->lexer->filename, line, column);
    impl_node->type_params = type_params;
    free(trait_name);
    free(type_name);

    // `&self` / 按值 `self` 要补成 `&mut Vec<T>` / `Vec<T>`，所以先把完整类型拼一次。
    VarTypeNode *self_type = impl_self_type(impl_node);

    // 每个方法一份 impl 类型参数的克隆，循环里每次重新拼。
    ASTNode *inserted = NULL;

    consume(parser, TOKEN_LBRACE);
    while (parser->current_token->type != TOKEN_RBRACE) {
        AttributeNode *attributes = NULL;
        if (parser->current_token->type == TOKEN_HASH) {
            attributes = parse_attributes(parser);
        }
        // `pub` 只对**固有 impl** 有意义（`impl Type { pub fn m() }`）。trait impl 的
        // 方法是 trait 契约的一部分，可见性跟着 trait 走，所以那里写 pub 是冗余的。
        int is_pub = 0;
        if (parser->current_token->type == TOKEN_PUB) {
            is_pub = 1;
            consume(parser, TOKEN_PUB);
            if (parser->current_token->type == TOKEN_HASH) {
                SourceLoc attr_loc = current_location(parser);
                parser_error_at(parser, attr_loc.file, attr_loc.line,
                                attr_loc.column,
                                "attributes must be placed before 'pub'");
            }
        }
        if (parser->current_token->type != TOKEN_FN) {
            parser_error(parser, "expected method definition in impl"); // 中文：期望 impl 里的方法定义
        }
        validate_attributes(parser, attributes, ATTR_TARGET_FN);
        FunctionNode *method = parse_function(parser, 0, self_type);
        method->attributes = attributes;
        // 方法自己的 `<U>` 已经解析完，把 impl 的 `<T>` 插到前面：单态化按这个顺序
        // 追加 `$实参`，所有方法的后缀顺序才一致。
        for (ASTNode *node = impl_node->type_params; node; node = node->next) {
            append_type_param_node(&inserted,
                                   clone_type_param((IdentifierNode *)node));
        }
        prepend_type_params(method, inserted);
        inserted = NULL;
        // 可见性：trait impl 的方法随 trait 一起可见（trait 本身是 pub 才导得进来），
        // 固有 impl 的方法默认模块私有，写 pub 才跨模块。以前这里根本没看 is_pub ——
        // 写 `pub fn` 反而语法错误，不写的反而哪都能调，正好反了。
        method->is_pub = impl_node->trait_name ? 1 : is_pub;
        // 记下源语言里的方法名：函数名随后会被改成 `show$Point`，诊断要用原名。
        method->original_name = strdup(method->name);
        add_impl_method(impl_node, method);
        char *renamed = impl_method_name(method->name, impl_node->type_name);
        free(method->name);
        method->name = renamed;
        add_function(program, method);
    }
    free_ast((ASTNode *)self_type);
    consume(parser, TOKEN_RBRACE);
    return impl_node;
}

ProgramNode *parse_program(Parser *parser) {
    ProgramNode *program = create_program();
    
    // 解析所有模块导入、顶层常量和函数定义
    while (parser->current_token->type != TOKEN_EOF) {
        // 顶层声明级恢复点。语法错误（包括函数签名、struct 字段、impl 方法里的）
        // 都跳回这里，由 recover_to_declaration 跳到下一个顶层声明继续。
        ParserErrorFrame frame;
        frame.previous = parser->error_frame;
        parser->error_frame = &frame;

        if (setjmp(frame.jump) != 0) {
            recover_to_declaration(parser);
            parser->error_frame = frame.previous;
            continue;
        }

        // 顶层声明不走 parse_statement，所以位置要在这里单独记下来并 stamp 到节点上；
        // 否则 duplicate struct / duplicate enum 这类诊断拿不到位置。
        SourceLoc start = current_location(parser);

        AttributeNode *attributes = NULL;
        if (parser->current_token->type == TOKEN_HASH) {
            attributes = parse_attributes(parser);
        }

        // `pub` 是顶层可见性修饰符：只有带 pub 的顶层声明才能被其他模块导入。
        // 不写 pub 的顶层符号会改名成模块私有符号，外部既看不到、也不占用全局名字。
        int is_pub = 0;
        if (parser->current_token->type == TOKEN_PUB) {
            is_pub = 1;
            consume(parser, TOKEN_PUB);
            if (parser->current_token->type == TOKEN_HASH) {
                SourceLoc attr_loc = current_location(parser);
                parser_error_at(parser, attr_loc.file, attr_loc.line,
                                attr_loc.column,
                                "attributes must be placed before 'pub'");
            }
            if (parser->current_token->type == TOKEN_IMPORT) {
                parser_error(parser, "`pub` cannot be applied to an import"); // 中文：import 不能用 pub 修饰
            }
        }

        if (parser->current_token->type == TOKEN_IMPORT) {
            validate_attributes(parser, attributes, ATTR_TARGET_NONE);
            // 分组导入会展开成多条节点，逐条挂到 program->imports。
            ImportNode *imports = parse_import(parser);
            while (imports) {
                ImportNode *next = (ImportNode *)imports->base.next;
                imports->base.next = NULL;
                add_import(program, imports);
                imports = next;
            }
        } else if (parser->current_token->type == TOKEN_ENUM) {
            validate_attributes(parser, attributes, ATTR_TARGET_NONE);
            EnumNode *enum_node = parse_enum(parser);
            enum_node->is_pub = is_pub;
            add_enum(program, enum_node);
            stamp_location((ASTNode *)enum_node, start);
        } else if (parser->current_token->type == TOKEN_STRUCT) {
            validate_attributes(parser, attributes, ATTR_TARGET_STRUCT);
            StructNode *struct_node = parse_struct(parser);
            struct_node->is_pub = is_pub;
            struct_node->attributes = attributes;
            add_struct(program, struct_node);
            stamp_location((ASTNode *)struct_node, start);
        } else if (parser->current_token->type == TOKEN_CONST) {
            validate_attributes(parser, attributes, ATTR_TARGET_VAR);
            VarDeclNode *constant = parse_var_decl(parser, 1);
            constant->is_pub = is_pub;
            constant->attributes = attributes;
            add_constant(program, constant);
            stamp_location((ASTNode *)constant, start);
        } else if (parser->current_token->type == TOKEN_LET) {
            validate_attributes(parser, attributes, ATTR_TARGET_VAR);
            // 顶层 `let`：可变全局变量。和顶层常量放在同一条链表里（都是 NODE_VAR_DECL，
            // 靠 is_const 区分），模块导出、类型校验和名字改写因此自动覆盖全局变量。
            VarDeclNode *global = parse_var_decl(parser, 1);
            if (!global->type) {
                parser_error(parser, "global variable declarations require an explicit type"); // 中文：全局变量声明必须显式指定类型
            }
            global->is_pub = is_pub;
            global->attributes = attributes;
            add_constant(program, global);
            stamp_location((ASTNode *)global, start);
        } else if (parser->current_token->type == TOKEN_EXTERN) {
            validate_attributes(parser, attributes, ATTR_TARGET_FN);
            // Only functions are supported by the first external ABI version.
            consume(parser, TOKEN_EXTERN);
            if (parser->current_token->type != TOKEN_FN) {
                parser_error(parser, "extern must be followed by a function declaration"); // 中文：extern 后必须是函数声明
            }
            FunctionNode *function = parse_function(parser, 1, NULL);
            function->is_pub = is_pub;
            function->attributes = attributes;
            add_function(program, function);
            stamp_location((ASTNode *)function, start);
        } else if (parser->current_token->type == TOKEN_FN) {
            validate_attributes(parser, attributes, ATTR_TARGET_FN);
            FunctionNode *function = parse_function(parser, 0, NULL);
            function->is_pub = is_pub;
            function->attributes = attributes;
            add_function(program, function);
            stamp_location((ASTNode *)function, start);
        } else if (parser->current_token->type == TOKEN_TRAIT) {
            validate_attributes(parser, attributes, ATTR_TARGET_NONE);
            TraitNode *trait_node = parse_trait(parser);
            trait_node->is_pub = is_pub;
            add_trait(program, trait_node);
            stamp_location((ASTNode *)trait_node, start);
        } else if (parser->current_token->type == TOKEN_IMPL) {
            validate_attributes(parser, attributes, ATTR_TARGET_NONE);
            if (is_pub) {
                parser_error(parser, "`pub` cannot be applied to an impl block"); // 中文：impl 不能用 pub 修饰
            }
            ImplNode *impl_node = parse_impl(parser, program);
            add_impl(program, impl_node);
            stamp_location((ASTNode *)impl_node, start);
        } else if (is_pub) {
            parser_error(parser, "`pub` must be followed by a function, constant, variable, enum, struct or trait declaration"); // 中文：pub 后必须是函数、常量、变量、枚举、结构体或 trait 声明
        } else {
            parser_error(parser, "expected module import, enum declaration, struct declaration, constant declaration, variable declaration, trait declaration, impl block, or function definition"); // 中文：期望模块导入、枚举声明、结构体声明、常量声明、变量声明、trait 声明、impl 块或函数定义
        }

        parser->error_frame = frame.previous;
    }
    
    return program;
}
