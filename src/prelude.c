#include "prelude.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define PRELUDE_PATH_MAX _MAX_PATH
#else
#define PRELUDE_PATH_MAX PATH_MAX
#endif

#include "lexer.h"
#include "parser.h"
#include "helpers.h"

static int file_exists(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    fclose(file);
    return 1;
}

static char *copy_string(const char *value) {
    size_t size = strlen(value) + 1;
    char *copy = malloc(size);
    if (!copy) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return NULL;
    }
    memcpy(copy, value, size);
    return copy;
}

static char *join_path(const char *directory, const char *suffix) {
    size_t size = strlen(directory) + strlen(suffix) + 2;
    char *path = malloc(size);
    if (!path) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return NULL;
    }
    snprintf(path, size, "%s/%s", directory, suffix);
    return path;
}

static char *compiler_directory(const char *compiler_path) {
    char resolved[PRELUDE_PATH_MAX];
    const char *path = compiler_path;

    // 优先问操作系统要可执行文件位置：靠 PATH 调用时 argv[0] 只是裸名字，
    // realpath 解析不出来，装到 <prefix>/bin 之后就找不到 ../share/tap/std。
    if (tap_executable_path(resolved, sizeof(resolved))) {
        path = resolved;
    } else {
#ifdef _WIN32
        if (_fullpath(resolved, compiler_path, PRELUDE_PATH_MAX)) path = resolved;
#else
        if (realpath(compiler_path, resolved)) path = resolved;
#endif
    }

    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *backslash = strrchr(path, '\\');
    if (!slash || (backslash && backslash > slash)) slash = backslash;
#endif
    if (!slash) return NULL;

    size_t length = (size_t)(slash - path);
    char *directory = malloc(length + 1);
    if (!directory) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        return NULL;
    }
    memcpy(directory, path, length);
    directory[length] = '\0';
    return directory;
}

static char *resolve_prelude_path(const char *compiler_path) {
    const char *std_path = getenv("TAP_STD_PATH");
    if (std_path && std_path[0] != '\0') {
        char *candidate = join_path(std_path, "prelude.tp");
        if (candidate && file_exists(candidate)) return candidate;
        free(candidate);
    }

    if (file_exists("std/prelude.tp")) return copy_string("std/prelude.tp");

    char *directory = compiler_directory(compiler_path);
    if (!directory) return NULL;

    char *candidate = join_path(directory, "../std/prelude.tp");
    if (candidate && file_exists(candidate)) {
        free(directory);
        return candidate;
    }
    free(candidate);

    candidate = join_path(directory, "../share/tap/std/prelude.tp");
    free(directory);
    if (candidate && file_exists(candidate)) return candidate;
    free(candidate);
    return NULL;
}

static FunctionNode *find_function(ASTNode *functions, const char *name) {
    for (ASTNode *node = functions; node; node = node->next) {
        if (node->type == NODE_FUNCTION &&
            strcmp(((FunctionNode *)node)->name, name) == 0) {
            return (FunctionNode *)node;
        }
    }
    return NULL;
}

static FunctionNode *find_internal_duplicate(ASTNode *functions) {
    for (ASTNode *left = functions; left; left = left->next) {
        if (left->type != NODE_FUNCTION) continue;
        const char *name = ((FunctionNode *)left)->name;
        FunctionNode *duplicate = find_function(left->next, name);
        if (duplicate) return duplicate;
    }
    return NULL;
}

static FunctionNode *find_cross_duplicate(ASTNode *prelude, ASTNode *user) {
    for (ASTNode *node = prelude; node; node = node->next) {
        if (node->type != NODE_FUNCTION) continue;
        const char *name = ((FunctionNode *)node)->name;
        FunctionNode *duplicate = find_function(user, name);
        if (duplicate) return duplicate;
    }
    return NULL;
}

// 把 source 整条链表接到 *target 前面，并让 source 不再持有它。
static void prepend_list(ASTNode **target, ASTNode **source) {
    ASTNode *head = *source;
    if (!head) return;

    ASTNode *tail = head;
    while (tail->next) tail = tail->next;
    tail->next = *target;
    *target = head;
    *source = NULL;
}

// 把 Prelude 的顶层类型、常量和函数接到程序声明链表的最前面。
// 枚举和结构体也必须接过去：Result 就声明在 Prelude 里，漏掉的话用户会拿到
// `undefined generic struct type`。
//
// trait 同理：`Drop` 声明在 Prelude 里，`impl Drop for T` 的签名校验要能查到这个
// 声明，否则整条 impl 会被当成「未知 trait」静默跳过（validate_impl_signatures 里
// 找不到 trait 就 continue），写了等于没写。
static void prepend_declarations(ProgramNode *program, ProgramNode *prelude) {
    prepend_list(&program->traits, &prelude->traits);
    prepend_list(&program->enums, &prelude->enums);
    prepend_list(&program->structs, &prelude->structs);
    prepend_list(&program->constants, &prelude->constants);
    prepend_list(&program->functions, &prelude->functions);
}

// Prelude 的名字表。只记「裸名 + 是不是类型」，够模块绑定阶段判断冲突了。
struct PreludeNames {
    char **names;
    unsigned char *is_type;
    int count;
    int capacity;
};

void prelude_names_free(PreludeNames *names);

static int add_prelude_name(PreludeNames *names, const char *name, int is_type) {
    if (!name || !name[0]) return 0;
    for (int index = 0; index < names->count; index++) {
        if (strcmp(names->names[index], name) == 0) {
            if (is_type) names->is_type[index] = 1;
            return 0;
        }
    }

    if (names->count == names->capacity) {
        int capacity = names->capacity ? names->capacity * 2 : 32;
        char **strings =
            realloc(names->names, sizeof(char *) * (size_t)capacity);
        if (!strings) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            return 1;
        }
        names->names = strings;
        unsigned char *flags = realloc(names->is_type, (size_t)capacity);
        if (!flags) {
            fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
            return 1;
        }
        names->is_type = flags;
        names->capacity = capacity;
    }

    char *copy = copy_string(name);
    if (!copy) return 1;
    names->names[names->count] = copy;
    names->is_type[names->count] = (unsigned char)(is_type ? 1 : 0);
    names->count++;
    return 0;
}

PreludeNames *collect_prelude_names(const char *compiler_path) {
    char *path = resolve_prelude_path(compiler_path);
    if (!path) return NULL; // load_prelude 会给出「找不到 prelude.tp」的完整提示

    Lexer *lexer = create_lexer(path);
    if (!lexer) {
        free(path);
        return NULL;
    }
    Parser *parser = create_parser(lexer);
    if (!parser) {
        free_lexer(lexer);
        free(path);
        return NULL;
    }

    ProgramNode *prelude = parse_program(parser);
    PreludeNames *names = calloc(1, sizeof(PreludeNames));
    int failed = names == NULL;
    if (!failed) {
        for (ASTNode *node = prelude->functions; node && !failed; node = node->next) {
            failed = add_prelude_name(names, ((FunctionNode *)node)->name, 0);
        }
        for (ASTNode *node = prelude->constants; node && !failed; node = node->next) {
            failed = add_prelude_name(names, ((VarDeclNode *)node)->name, 0);
        }
        for (ASTNode *node = prelude->structs; node && !failed; node = node->next) {
            failed = add_prelude_name(names, ((StructNode *)node)->name, 1);
        }
        for (ASTNode *node = prelude->enums; node && !failed; node = node->next) {
            failed = add_prelude_name(names, ((EnumNode *)node)->name, 1);
        }
        // trait 名也占名字：Prelude 的 `Drop` 一旦被用户自己的 `trait Drop` 盖住，
        // `impl Drop for T` 到底绑定到哪一个就要看注入顺序，析构语义会跟着变。
        for (ASTNode *node = prelude->traits; node && !failed; node = node->next) {
            failed = add_prelude_name(names, ((TraitNode *)node)->name, 1);
        }
    }

    free_ast((ASTNode *)prelude);
    free_parser(parser);
    free_lexer(lexer);
    free(path);

    if (failed) {
        prelude_names_free(names);
        return NULL;
    }
    return names;
}

int prelude_provides_name(const PreludeNames *names, const char *name,
                          int *is_type) {
    if (!names || !name) return 0;
    for (int index = 0; index < names->count; index++) {
        if (strcmp(names->names[index], name) == 0) {
            if (is_type) *is_type = names->is_type[index];
            return 1;
        }
    }
    return 0;
}

void prelude_names_free(PreludeNames *names) {
    if (!names) return;
    for (int index = 0; index < names->count; index++) {
        free(names->names[index]);
    }
    free(names->names);
    free(names->is_type);
    free(names);
}

int load_prelude(ProgramNode *program, const char *compiler_path) {
    char *path = resolve_prelude_path(compiler_path);
    if (!path) {
        fprintf(stderr,
            "error: standard library prelude.tp not found; run from the project directory or set TAP_STD_PATH\n"); // 中文：找不到标准库 prelude.tp；请从项目目录运行，或设置 TAP_STD_PATH
        return 1;
    }

    Lexer *lexer = create_lexer(path);
    if (!lexer) {
        free(path);
        return 1;
    }
    Parser *parser = create_parser(lexer);
    if (!parser) {
        free_lexer(lexer);
        free(path);
        return 1;
    }

    ProgramNode *prelude = parse_program(parser);
    // Prelude 的可见性**写在源码里**（std/prelude.tp 里每个 `fn` 都是 `pub fn`），
    // 这里不再统一改写 is_pub。它们对所有文件可见（不经过模块导出表），而方法查找的
    // 可见性检查（codegen 的 method_visible_at）只看 is_pub —— 漏写一个 pub，
    // `good.is_ok()` 这类「拿自由函数当方法」的写法就会报「模块私有」，测试会抓到。
    FunctionNode *duplicate = find_internal_duplicate(program->functions);
    if (!duplicate) duplicate = find_internal_duplicate(prelude->functions);
    if (!duplicate) duplicate = find_cross_duplicate(prelude->functions, program->functions);

    if (duplicate) {
        print_diagnostic(stderr, "error", duplicate->filename,
                         duplicate->line, duplicate->column,
                         "duplicate function definition '%s'", duplicate->name); // 中文：重复函数定义
        free_ast((ASTNode *)prelude);
        free_parser(parser);
        free_lexer(lexer);
        free(path);
        return 1;
    }

    prepend_declarations(program, prelude);
    free_ast((ASTNode *)prelude);
    free_parser(parser);
    free_lexer(lexer);
    free(path);
    return 0;
}
