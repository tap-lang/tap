#include "codegen_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================ 所有权与析构 ============================
//
// tap 的所有权是编译期记账 + 运行期引用计数两层叠起来的：
//
//   编译期 —— Symbol.owns_value / moved_away / moved_owned / moved_fields 记录
//   「这个变量手里有没有一份要还的东西」「值有没有被搬走」。搬走之后就不能再析构，
//   否则同一块内存会被释放两次。匹配到带载荷的枚举、按值传参、按值返回都会触发搬家。
//
//   运行期 —— String 走引用计数（__tap_string_retain / __tap_string_release），
//   带 `impl Drop` 的类型走用户写的析构函数，两者可以嵌套（结构体字段里既有 String
//   又有 Drop 类型）。
//
// 统计口径见下面「字符串引用计数」那段注释：任意时刻每个活着的值都恰好有一份引用
// 由它的持有者负责。
//
// 这个文件只负责「还账」这一侧 —— 什么时候 retain、什么时候 release、作用域退出和
// 函数返回时怎么收尾。至于「哪些表达式会产生一个 owned 值」，那是生成阶段判断的，
// 通过 note_owned_temporary / note_expression_moved 两个钩子登记进来。

// ---- 字符串引用计数 ----
//
// 语义约定（和 runtime 的 __tap_string_retain / __tap_string_release 配合）：
//   * Runtime 每分配一个字符串，引用计数是 1，这个「+1」属于表达式的结果；
//   * 谁把值放进了持久存储位置（变量、形参槽、字段、数组元素、返回值），谁就 retain；
//   * 语句结束时，没被任何存储位置接管的临时值统一 release；
//   * 存储位置销毁（作用域结束、覆写）时 release。
// 于是任意时刻每个活着的值都恰好有一份引用由它的持有者负责。

// 类型里是否含 String。指针 / 借用的目标不归本值所有，不参与递归。
int type_contains_string(CodeGenContext *context, const VarTypeNode *type) {
    if (!type) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return 0;
    if (type->is_array) return type_contains_string(context, type->element_type);
    if (type->struct_name) {
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return 0;
        for (ASTNode *node = structure->fields; node; node = node->next) {
            if (type_contains_string(context, ((StructFieldNode *)node)->field_type)) {
                return 1;
            }
        }
        return 0;
    }
    return type->type == LITERAL_STRING;
}

static void emit_string_retain_call(CodeGenContext *context, LLVMValueRef value) {
    // --no-runtime-checks 关闭 RC 插桩：retain / release 成对跳过，避免引用计数
    // 只增不减或只减不增。代价是 String 分配的缓冲区不会释放（裸机/内核场景接受）。
    if (context->no_runtime_checks) return;
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    call_runtime_function(context, "__tap_string_retain",
                          LLVMVoidTypeInContext(context->context),
                          &value, &string_type, 1);
}

static void emit_string_release_call(CodeGenContext *context, LLVMValueRef value) {
    if (context->no_runtime_checks) return;
    LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
    call_runtime_function(context, "__tap_string_release",
                          LLVMVoidTypeInContext(context->context),
                          &value, &string_type, 1);
}

void emit_retain_value(CodeGenContext *context, LLVMValueRef value,
                              const VarTypeNode *type) {
    if (!value || !type_contains_string(context, type)) return;
    if (type->is_array) {
        for (uint64_t index = 0; index < type->array_length; index++) {
            LLVMValueRef element = LLVMBuildExtractValue(
                context->builder, value, (unsigned)index, "retain_element");
            emit_retain_value(context, element, type->element_type);
        }
        return;
    }
    if (type->struct_name) {
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return;
        for (ASTNode *node = structure->fields; node; node = node->next) {
            StructFieldNode *field = (StructFieldNode *)node;
            if (!type_contains_string(context, field->field_type)) continue;
            LLVMValueRef field_value = LLVMBuildExtractValue(
                context->builder, value, field->llvm_index, "retain_field");
            emit_retain_value(context, field_value, field->field_type);
        }
        return;
    }
    if (type->type == LITERAL_STRING) {
        emit_string_retain_call(context, value);
    }
}

// 当前基本块是否已经有终结指令。块被 return / break / continue 交出去之后不能再
// 追加指令，否则 IR 里终结指令会跑到块中间（LLVM 验证直接失败）。
int current_block_terminated(CodeGenContext *context) {
    LLVMBasicBlockRef block = LLVMGetInsertBlock(context->builder);
    return block && LLVMGetBasicBlockTerminator(block) != NULL;
}

void emit_release_value(CodeGenContext *context, LLVMValueRef value,
                               const VarTypeNode *type) {
    if (!value || !type_contains_string(context, type)) return;
    if (current_block_terminated(context)) return;
    if (type->is_array) {
        for (uint64_t index = 0; index < type->array_length; index++) {
            LLVMValueRef element = LLVMBuildExtractValue(
                context->builder, value, (unsigned)index, "release_element");
            emit_release_value(context, element, type->element_type);
        }
        return;
    }
    if (type->struct_name) {
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return;
        for (ASTNode *node = structure->fields; node; node = node->next) {
            StructFieldNode *field = (StructFieldNode *)node;
            if (!type_contains_string(context, field->field_type)) continue;
            LLVMValueRef field_value = LLVMBuildExtractValue(
                context->builder, value, field->llvm_index, "release_field");
            emit_release_value(context, field_value, field->field_type);
        }
        return;
    }
    if (type->type == LITERAL_STRING) {
        emit_string_release_call(context, value);
    }
}

void emit_retain_slot(CodeGenContext *context, LLVMValueRef address,
                             const VarTypeNode *type) {
    if (!address || !type_contains_string(context, type)) return;
    LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
    LLVMValueRef loaded = LLVMBuildLoad2(
        context->builder, llvm_type, address, "retain_slot");
    emit_retain_value(context, loaded, type);
}

// ---- 自动析构（drop glue）----
//
// `owned` 结构体离开作用域时要把它握着的资源还回去。和 String 的引用计数不同，
// 这一层没有统一的内联实现：资源怎么释放只有类型自己知道，所以约定按
// `drop` → `free` → `close` 的顺序找它的析构函数。
//
// 三个名字对应 std 里既有的两种写法：`free` 按值收（调用即代表用完了），
// `close` 收 `&mut`（关完把句柄置空，重复关闭安全）。这张表必须和 generics.c 的
// owned_drop_names 一致 —— 那边负责把析构函数单态化出来，这边负责调用它。
static const char *const drop_glue_names[] = {"drop", "free", "close"};

// 这个类型自带的析构函数；不是 owned 结构体就返回 NULL。
static FunctionNode *type_drop_function(CodeGenContext *context,
                                        const VarTypeNode *type) {
    if (!context || !type) return NULL;
    if (type->is_pointer || type->is_reference || type->is_array ||
        type->is_function_pointer) return NULL;
    if (!type->struct_name) return NULL;
    StructNode *structure = tap_find_struct(context->program, type->struct_name);
    if (!structure || !structure->is_owned) return NULL;
    unsigned count = sizeof(drop_glue_names) / sizeof(*drop_glue_names);
    for (unsigned index = 0; index < count; index++) {
        FunctionNode *function = find_method_function(
            context, type, drop_glue_names[index], NULL);
        if (function && !function->is_extern && !function->is_variadic) {
            return function;
        }
    }
    return NULL;
}

// 这个类型离开作用域时是否有东西要还（含嵌套字段）。
int type_is_droppable(CodeGenContext *context, const VarTypeNode *type) {
    if (!type) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return 0;
    if (type->is_array) return type_is_droppable(context, type->element_type);
    if (type->type == LITERAL_STRING) return 1;
    if (type->struct_name) {
        if (type_drop_function(context, type)) return 1;
        StructNode *structure = tap_find_struct(context->program, type->struct_name);
        if (!structure) return 0;
        for (ASTNode *node = structure->fields; node; node = node->next) {
            if (type_is_droppable(context, ((StructFieldNode *)node)->field_type)) {
                return 1;
            }
        }
    }
    return 0;
}

// 调用一个 owned 类型的析构函数。
//
// 首参是 `&T` / `&mut T` 就传地址（`close(file: &mut File)` 要能改到变量本身，
// 把句柄置空）；按值收就 load 一份传过去（`free(vec: Vec<T>)` 只读指针字段）。
static void emit_owned_drop_call(CodeGenContext *context, LLVMValueRef address,
                                 const VarTypeNode *type, FunctionNode *drop) {
    LLVMValueRef function =
        LLVMGetNamedFunction(context->module, llvm_function_name(drop));
    if (!function) return;
    LLVMTypeRef function_type = LLVMGlobalGetValueType(function);
    const VarTypeNode *first = function_param_var_type(drop, 0);
    LLVMValueRef argument;
    if (first && (first->is_reference || first->is_pointer)) {
        argument = address;
    } else {
        argument = LLVMBuildLoad2(context->builder,
                                  get_llvm_var_type(context, type), address,
                                  "drop_value");
    }
    LLVMBuildCall2(context->builder, function_type, function, &argument, 1, "");
}

// 载荷枚举的析构：只有激活变体的载荷里有真值，其它变体在降级后的结构体里只是零值
// 占位。整段遍历所有字段会把零值当成真句柄 —— `Socket.fd == 0` 看着像有效 fd，一关
// 就把 stdin 关了。所以按 tag 分一遍支，只析构激活变体的字段。
static void emit_drop_enum_payloads(CodeGenContext *context, LLVMValueRef address,
                                    const char *named, StructNode *structure,
                                    int skip_owned,
                                    const unsigned char *moved_fields);

// 释放一个槽位持有的全部资源：String 引用计数、owned 结构体的析构、聚合的递归。
//
// owned 结构体只要找到了自己的析构函数就整体交给它，不再往下递归 —— 否则
// `StringBuilder { buffer: Bytes }` 会先被字段释放一次、再被 `free` 释放一次。
void emit_drop_slot_ex(CodeGenContext *context, LLVMValueRef address,
                              const VarTypeNode *type, int skip_owned,
                              const unsigned char *moved_fields) {
    if (!address || !type) return;
    if (current_block_terminated(context)) return;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return;
    if (type->is_array) {
        LLVMTypeRef array_type = get_llvm_var_type(context, type);
        LLVMValueRef zero = LLVMConstInt(
            LLVMInt32TypeInContext(context->context), 0, 0);
        for (uint64_t index = 0; index < type->array_length; index++) {
            LLVMValueRef element_index = LLVMConstInt(
                LLVMInt32TypeInContext(context->context), index, 0);
            LLVMValueRef indices[2] = {zero, element_index};
            LLVMValueRef element = LLVMBuildInBoundsGEP2(
                context->builder, array_type, address, indices, 2, "drop_element");
            emit_drop_slot_ex(context, element, type->element_type, skip_owned, NULL);
        }
        return;
    }
    if (type->type == LITERAL_STRING) {
        LLVMTypeRef string_type = get_llvm_type(context, LITERAL_STRING);
        LLVMValueRef loaded = LLVMBuildLoad2(
            context->builder, string_type, address, "drop_string");
        emit_string_release_call(context, loaded);
        return;
    }
    // 名字可能落在 struct_name 或 enum_name 上（见 types.c 的说明）。
    const char *named = type->struct_name ? type->struct_name : type->enum_name;
    if (!named) return;
    if (!skip_owned) {
        FunctionNode *drop = type_drop_function(context, type);
        if (drop) {
            emit_owned_drop_call(context, address, type, drop);
            // String 字段的引用计数没有别的出口：retain / release 是编译器私有的
            // （runtime 里的 `__tap_string_*`，tap 侧没有公开 API），析构函数体里放不掉
            // 字段里那一份引用。所以调用完析构，再把 String 字段统一 release 一次 ——
            // 和普通 Copy 聚合的收尾完全一样。
            //
            // release 对「静态字符串 / 空值 / 已经释放过」都是幂等的（见 runtime.c），
            // 所以析构函数自己把字段置空或改成字面量也不会重复释放。std 里实现了 Drop
            // 的类型都没有 String 字段，这一步对它们是无操作。
            emit_release_string_fields(context, address, type);
            return;
        }
    }
    StructNode *structure = tap_find_struct(context->program, named);
    if (!structure) return;
    EnumNode *enumeration = struct_tagged_enum(context, named);
    if (enumeration && enumeration->has_payload) {
        emit_drop_enum_payloads(context, address, named, structure, skip_owned,
                                moved_fields);
        return;
    }
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, named);
    unsigned index = 0;
    for (ASTNode *node = structure->fields; node; node = node->next, index++) {
        StructFieldNode *field = (StructFieldNode *)node;
        if (!type_is_droppable(context, field->field_type)) continue;
        // 这个字段的值已经搬给别人了（match 的载荷绑定）：既不再放 String，
        // 也不再调它自己的析构 —— 那边的绑定会完整释放一次。
        if (moved_fields && moved_fields[index]) continue;
        LLVMValueRef field_address = LLVMBuildStructGEP2(
            context->builder, struct_type, address, field->llvm_index, "drop_field");
        emit_drop_slot_ex(context, field_address, field->field_type, skip_owned, NULL);
    }
}

// 释放一个槽位持有的全部资源。skip_owned 版本留给「owned 那部分已经搬走」的变量：
// 不再调用类型自己的析构函数，但 String 引用还是要放掉。
void emit_drop_slot(CodeGenContext *context, LLVMValueRef address,
                           const VarTypeNode *type) {
    emit_drop_slot_ex(context, address, type, 0, NULL);
}

// 调用完类型自己的析构函数之后，放掉它字段里的 String 引用。
//
// 和「无析构函数的结构体」走同一套：String 是引用计数值，每个存储位置负责一份引用，
// 存储位置销毁就 release。区别只在于这里是在用户代码（drop）跑完之后补一次 ——
// 用户没法在 tap 里 release 一个 String，不补就必然漏。
void emit_release_string_fields(CodeGenContext *context,
                                       LLVMValueRef address,
                                       const VarTypeNode *type) {
    if (!type_contains_string(context, type)) return;
    if (current_block_terminated(context)) return;
    LLVMTypeRef llvm_type = get_llvm_var_type(context, type);
    LLVMValueRef value = LLVMBuildLoad2(context->builder, llvm_type, address,
                                        "drop_string_fields");
    emit_release_value(context, value, type);
}

// 按 tag 只析构激活变体的载荷字段。见前面的声明处说明。
static void emit_drop_enum_payloads(CodeGenContext *context, LLVMValueRef address,
                                    const char *named, StructNode *structure,
                                    int skip_owned,
                                    const unsigned char *moved_fields) {
    EnumNode *enumeration = struct_tagged_enum(context, named);
    if (!enumeration) return;
    LLVMTypeRef struct_type = get_llvm_struct_type_by_name(context, named);
    LLVMTypeRef i32_type = LLVMInt32TypeInContext(context->context);
    LLVMValueRef tag = LLVMBuildLoad2(context->builder, i32_type,
        LLVMBuildStructGEP2(context->builder, struct_type, address, 0,
                            "drop_tag_ptr"),
        "drop_tag");

    unsigned variant_count = 0;
    for (ASTNode *node = enumeration->variants; node; node = node->next) {
        variant_count++;
    }
    if (!variant_count) return;
    LLVMBasicBlockRef *blocks =
        malloc(sizeof(LLVMBasicBlockRef) * variant_count);
    if (!blocks) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }

    LLVMValueRef function =
        LLVMGetBasicBlockParent(LLVMGetInsertBlock(context->builder));
    LLVMBasicBlockRef end_block = LLVMAppendBasicBlockInContext(
        context->context, function, "drop_enum_end");
    LLVMValueRef dispatch =
        LLVMBuildSwitch(context->builder, tag, end_block, variant_count);

    unsigned index = 0;
    for (ASTNode *node = enumeration->variants; node; node = node->next, index++) {
        blocks[index] = LLVMAppendBasicBlockInContext(
            context->context, function, "drop_enum_arm");
        LLVMAddCase(dispatch,
                    LLVMConstInt(i32_type, ((EnumVariantNode *)node)->tag, 0),
                    blocks[index]);
    }

    index = 0;
    for (ASTNode *node = enumeration->variants; node; node = node->next, index++) {
        EnumVariantNode *variant = (EnumVariantNode *)node;
        LLVMPositionBuilderAtEnd(context->builder, blocks[index]);
        unsigned payload_count = variant_payload_count(variant);
        for (unsigned offset = 0; offset < payload_count; offset++) {
            unsigned field_index = variant->field_index + offset;
            StructFieldNode *field = struct_field_at(structure, field_index);
            if (!field || !type_is_droppable(context, field->field_type)) continue;
            if (moved_fields && moved_fields[field_index]) continue;
            LLVMValueRef field_address = LLVMBuildStructGEP2(
                context->builder, struct_type, address, field->llvm_index, "drop_payload");
            emit_drop_slot_ex(context, field_address, field->field_type, skip_owned,
                              NULL);
        }
        if (!current_block_terminated(context)) {
            LLVMBuildBr(context->builder, end_block);
        }
    }

    free(blocks);
    LLVMPositionBuilderAtEnd(context->builder, end_block);
}

// match 的载荷绑定是否接管这份值的所有权。
//
// 载荷是逐字段复制进绑定槽的，没有 retain：绑定的值和被匹配值里的那份指向同一块
// 缓冲区 / 同一个句柄，所以**只能有一方**负责释放。这里让绑定负责，被匹配值那边
// 按 moved_fields 跳过这些字段（见 compute_moved_payload_fields）。
//
// 含 String 的类型也算：String 的引用计数跟着字节一起被「搬」过去，绑定退出时
// release 一次，正好抵掉被匹配值当初的那一份。
int binding_takes_ownership(CodeGenContext *context,
                                   const VarTypeNode *type) {
    if (!context || !type) return 0;
    if (type->is_pointer || type->is_reference || type->is_function_pointer) return 0;
    return tap_type_needs_drop(context->program, type);
}

// 被匹配值里哪些顶层字段已经搬进了分支绑定（见 Symbol.moved_fields）。
//
// 只有「这个分支的绑定数正好等于变体的载荷数」时才算整个字段搬走：少绑一个字段
// （`Kind.Pair(a, _)`）时另一个字段还留在被匹配值里，析构不能跳过它。
// 通配分支（没有变体名）不搬任何东西。
unsigned char *compute_moved_payload_fields(MatchStatementNode *match_node,
                                                   StructNode *structure,
                                                   EnumNode *enum_node) {
    unsigned field_count = 0;
    for (ASTNode *node = structure->fields; node; node = node->next) field_count++;
    if (!field_count) return NULL;
    unsigned char *moved = calloc(field_count, 1);
    if (!moved) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    for (ASTNode *node = match_node->arms; node; node = node->next) {
        MatchArmNode *arm = (MatchArmNode *)node;
        if (!arm->variant_name) continue;
        EnumVariantNode *variant = find_enum_variant(enum_node, arm->variant_name);
        if (!variant) continue;
        unsigned bound = 0;
        for (ASTNode *binding = arm->bindings; binding; binding = binding->next) {
            bound++;
        }
        if (bound != variant_payload_count(variant)) continue;
        for (unsigned offset = 0; offset < bound; offset++) {
            moved[variant->field_index + offset] = 1;
        }
    }
    return moved;
}

// 这个函数本身是不是某个 owned 类型的析构函数（按名字认定：drop / free / close）。
//
// 自动析构生成的调用会落到它身上，而它按值收的首参就是「要释放的东西」本身 ——
// 那个形参不能再被自动析构一次，否则 `free(vec: Vec<T>)` 在退出时会调用自己，
// 直接变成无限递归。
int function_is_drop_glue(const FunctionNode *function) {
    if (!function || function->is_extern) return 0;
    const char *base = tap_strip_module_prefix(function->name);
    if (!base) return 0;
    const char *suffix = strchr(base, '$');
    size_t length = suffix ? (size_t)(suffix - base) : strlen(base);
    unsigned count = sizeof(drop_glue_names) / sizeof(*drop_glue_names);
    for (unsigned index = 0; index < count; index++) {
        if (strlen(drop_glue_names[index]) == length &&
            strncmp(base, drop_glue_names[index], length) == 0) {
            return 1;
        }
    }
    return 0;
}

// 容器用的两个「逐元素析构」内建（std/memory.tp 里只声明、没有实现）。
//
// `Vec<T>` 的元素在堆上，什么时候析构元素只有容器自己知道；可 std 是 tap 写的，
// 写不出「对 T 调一次析构」这句话 —— 交给 Codegen：在调用点按实参的元素类型内联展开，
// 于是每个 `Vec<i32>` / `Vec<Vec<String>>` 都拿到恰好合适的释放代码。
//
//   1 = `__tap_drop_elements(data: *T, length: uint)` 逐元素析构
//   2 = `__tap_drop_ptr(slot: *T)` 只析构一个槽位
//
// 认名字 + 「不是 extern」：用户自己写同名函数时仍然是普通函数（有函数体才匹配），
// 只有 std/memory.tp 的这两个声明会被替换。
int drop_intrinsic_kind(const FunctionNode *function) {
    if (!function || function->is_extern) return 0;
    if (method_name_matches(function->name, "__tap_drop_elements")) return 1;
    if (method_name_matches(function->name, "__tap_drop_ptr")) return 2;
    return 0;
}

// 组装切片胖指针的两个内建（std/memory.tp 里只声明、没有实现）。
//
//   1 = `__tap_slice<T>(data: *T, length: uint): &[T]`
//   2 = `__tap_slice_mut<T>(data: *T, length: uint): &mut [T]`
//
// 和 drop_intrinsic_kind 一样认名字 + 「不是 extern」：调用点在 Codegen 里直接
// 生成 `insertvalue` 拼出 `{ptr, i64}`，不产生真正的调用。
int slice_intrinsic_kind(const FunctionNode *function) {
    if (!function || function->is_extern) return 0;
    if (method_name_matches(function->name, "__tap_slice")) return 1;
    if (method_name_matches(function->name, "__tap_slice_mut")) return 2;
    return 0;
}

// 记录「这个表达式把某个变量的值搬走了」。
//
// 两个来源：
//   * `let b = a;` / `f(a)` / `return a` —— 整值搬走；
//   * `let items = value.items;` —— 字段搬走。Codegen 不跟踪字段路径，只能把整个
//     变量标成已搬走：其余字段会漏一次释放，但不会 double free（和分支汇合同一个
//     取舍，方向都是「泄漏优于重复释放」）。
//
// Copy 类型不算搬走：String 是引用计数、标量是纯拷贝，标了反而漏掉一次 release。
int note_expression_moved(CodeGenContext *context, ASTNode *expression,
                                 const VarTypeNode *target_type) {
    if (!context || !expression || !target_type) return 0;
    if (target_type->is_reference || target_type->is_pointer) return 0;
    ASTNode *root = expression;
    while (root && root->type == NODE_FIELD_ACCESS) {
        root = ((FieldAccessNode *)root)->object;
    }
    if (!root || root->type != NODE_IDENTIFIER) return 0;
    Symbol *symbol = find_symbol(context, ((IdentifierNode *)root)->name);
    if (!symbol || !symbol->declared_type) return 0;
    if (tap_type_is_copy(context->program, symbol->declared_type)) return 0;
    symbol->moved_away = 1;
    symbol->moved_owned = 1;
    return 1;
}

// 把一个「刚分配、还没被接管」的值记到当前语句的清单里。
void note_owned_temporary(CodeGenContext *context, LLVMValueRef value,
                                 const VarTypeNode *type) {
    if (!value || !type || !type_contains_string(context, type)) return;
    PendingOwned *entry = malloc(sizeof(*entry));
    if (!entry) {
        fprintf(stderr, "Out of memory\n"); // 中文：内存分配失败
        exit(1);
    }
    entry->value = value;
    // 类型要在清单里活到语句末。调用方给的往往是 AST 里的节点（活得够久），但
    // `generate_expression_as` 给 `?` / match 表达式的目标类型是当场 create 的、
    // 生成完就还掉的节点 —— 借用那个指针，flush 读到的是已经释放的内存，于是
    // `type_contains_string` 判断成「不含 String」，release 被静默跳过（漏一份引用）。
    entry->type = tap_type_clone(type);
    entry->next = context->pending_owned;
    context->pending_owned = entry;
}

// 临时值出清单：所有权转移（take）或语句末释放（flush）之后都不再需要它的类型。
void free_pending_owned(PendingOwned *entry) {
    free_ast((ASTNode *)entry->type);
    free(entry);
}

// 把一个临时值从清单里摘出来，表示它已经被存储位置接管（所有权转移）。
// 摘到了就不需要再 retain：这个值本来就有 +1，转移后由目标位置负责。
int take_pending_owned(CodeGenContext *context, LLVMValueRef value) {
    PendingOwned **link = &context->pending_owned;
    while (*link) {
        if ((*link)->value == value) {
            PendingOwned *entry = *link;
            *link = entry->next;
            free_pending_owned(entry);
            return 1;
        }
        link = &(*link)->next;
    }
    return 0;
}

// 释放清单里从表头到 mark（不含）之间的临时值，并把清单截回 mark。
//
// 专门给「只在某一侧基本块里求值」的子表达式用（`&&` / `||` 的右侧）：这些临时值
// 的定义在那一侧的基本块里，语句末统一 flush 所在的块并不被它支配；如果右侧没执行
// （短路），值也根本不存在。必须在右侧基本块里、跳去汇合块之前就地释放。
void flush_owned_temporaries_since(CodeGenContext *context, PendingOwned *mark) {
    PendingOwned *entry = context->pending_owned;
    if (entry == mark) return;
    context->pending_owned = mark;
    // 基本块已经交出控制流（return / break / continue）时不能再插指令。
    LLVMBasicBlockRef block = LLVMGetInsertBlock(context->builder);
    int terminated = block && LLVMGetBasicBlockTerminator(block) != NULL;
    while (entry && entry != mark) {
        PendingOwned *next = entry->next;
        if (!terminated) {
            emit_release_value(context, entry->value, entry->type);
        }
        free_pending_owned(entry);
        entry = next;
    }
}

// 语句结束：释放这一句里产生、但没被任何存储位置接管的临时值。
void flush_owned_temporaries(CodeGenContext *context) {
    flush_owned_temporaries_since(context, NULL);
}

// 释放当前作用域链上所有仍活跃的局部变量（含形参）持有的引用。
//
// 在每个 return 之前调用：IR 里不同分支各自带一份 release，但执行路径上只会经过
// 其中一个；return 之后的语句本来也不可达，因此不会重复释放。
static void release_active_symbols(CodeGenContext *context) {
    for (Symbol *symbol = context->symbols; symbol; symbol = symbol->next) {
        if (!symbol->owns_value) continue;
        // 已经交给调用者的值不再归本地变量所有（`vec.free(v)` 之后 v 是空壳）。
        if (symbol->moved_away) continue;
        const VarTypeNode *type = symbol->declared_type
            ? symbol->declared_type
            : (symbol->type == LITERAL_STRING ? context->string_type_node : NULL);
        emit_drop_slot_ex(context, symbol->value, type, symbol->moved_owned,
                          symbol->moved_fields);
    }
}

// 释放符号表里从表头到 stop 之间的所有资源（不含 stop 那一项）。
//
// break / continue 会把控制流直接交出去，循环体块末尾的析构点根本走不到，
// 所以跳转前必须手动补一次 —— 否则 `for (...) { let v = ...; if (c) { break; } }`
// 里的 v 每跳一次漏一块。
void drop_scope_symbols(CodeGenContext *context, Symbol *stop) {
    for (Symbol *symbol = context->symbols; symbol && symbol != stop;
         symbol = symbol->next) {
        if (!symbol->owns_value || symbol->moved_away) continue;
        const VarTypeNode *type = symbol->declared_type
            ? symbol->declared_type
            : (symbol->type == LITERAL_STRING ? context->string_type_node : NULL);
        emit_drop_slot_ex(context, symbol->value, type, symbol->moved_owned,
                          symbol->moved_fields);
    }
}

// 函数退出前的统一收尾。
void emit_function_exit_cleanup(CodeGenContext *context,
                                       LLVMValueRef return_value, int has_value,
                                       int transferred) {
    if (has_value && return_value && context->current_return_var_type) {
        // 返回值要交给调用者，先确保它有一份独立引用：来自临时值就转移，来自变量
        // 就 retain（接着 release_active_symbols 会把变量那份放掉）。
        //
        // transferred 表示「值就是那个被搬走的局部变量本身」（`return holder;`）：
        // 它那份引用已经跟着搬过来了，再 retain 就变成两份，调用者还回一份、另一份
        // 永远留在堆上（`Holder { name: String }` 每调用一次漏一个字符串块）。
        if (!transferred && !take_pending_owned(context, return_value)) {
            emit_retain_value(context, return_value, context->current_return_var_type);
        }
    }
    flush_owned_temporaries(context);
    release_active_symbols(context);
}
