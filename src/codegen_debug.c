#include "codegen_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

void debug_info_initialize(CodeGenContext *context) {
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
void debug_info_begin_function(CodeGenContext *context, LLVMValueRef llvm_function,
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
    context->di_function_line = line;
    context->di_function_column = 1;
}

// 把后续指令的调试位置设为某一行。
void debug_set_location_at(CodeGenContext *context, unsigned line, unsigned column) {
    if (!context->di_builder) return;
    if (!context->di_current_scope) {
        LLVMSetCurrentDebugLocation2(context->builder, NULL);
        return;
    }
    // 合成语句（match 降级等）可能没带位置（line == 0）。不能因此清空当前位置：
    // 只要函数挂了 DISubprogram，LLVM 就要求函数内的调用指令必须有 !dbg，
    // 否则 IR 校验直接失败。这里退回函数起始行，保证总有合法的行号位置。
    if (!line) {
        line = context->di_function_line ? context->di_function_line : 1;
        column = context->di_function_column ? context->di_function_column : 1;
    }
    LLVMMetadataRef location = LLVMDIBuilderCreateDebugLocation(
        context->context, line, column ? column : 1, context->di_current_scope, NULL);
    LLVMSetCurrentDebugLocation2(context->builder, location);
}

// 按节点自带的位置设置调试位置；节点没有位置时清空（避免继承上一条语句的行号）。
void debug_set_location(CodeGenContext *context, const ASTNode *node) {
    if (!context->di_builder) return;
    if (!node) {
        debug_set_location_at(context, 0, 0);
        return;
    }
    debug_set_location_at(context, node->loc.line, node->loc.column);
}

void debug_info_finalize(CodeGenContext *context) {
    if (!context->di_builder) return;
    LLVMDIBuilderFinalize(context->di_builder);
}

void debug_info_dispose(CodeGenContext *context) {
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
