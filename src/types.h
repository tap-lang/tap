#ifndef TYPES_H
#define TYPES_H

#include "ast.h"

// 完整类型（VarTypeNode）的深拷贝。
//
// 具名类型携带的泛型实参必须一起复制：丢掉实参会让 `Vec<i32>` 退化成 `Vec`，
// 之后的方法查找、字段类型比较和 LLVM 类型构造都会拿错。
VarTypeNode *tap_type_clone(const VarTypeNode *source);

// 完整类型的等价判断。
//
// 具名类型比较名字**和泛型实参**；数组比较长度和元素类型；指针比较元素类型。
//
// 单态化（generics.c）和代码生成（codegen.c）共用这一份：两边对「同一类型」
// 必须给出相同答案，否则会出现「单态化认为是同一个实例、codegen 认为是两个」
// 这类静默错误。
int tap_type_equal(const VarTypeNode *left, const VarTypeNode *right);

// 方法调用时「首参能不能接住这个接收者」。
//
// 方法首参（`self`）有两种形态，调用点允许的写法也不同：
//   首参 `T`            ← 接收者必须是 `T`（按值传，老写法）
//   首参 `&T` / `&mut T` ← 接收者可以是 `T`（调用点自动取地址），也可以是 `&T`
// 裸指针 `*T` 一律不参与：把没有任何承诺的指针当借用用，等于绕过整个借用检查。
//
// Codegen 的方法查找和 borrow.c 的借用传播必须给出同一个答案，所以只留这一份。
int tap_receiver_type_matches(const VarTypeNode *parameter,
                              const VarTypeNode *receiver);

// `&mut T` 能不能当 `&T` 用（能力收窄：独占降级成共享）。
//
// 反方向永远不行；借用和裸指针之间也不走这条（`*T` 是「遗忘借用」，另一套规则）。
// 只比较元素类型，因为两者在机器码里是同一个指针。
int tap_reference_coerces(const VarTypeNode *source, const VarTypeNode *target);

// 在程序里按名字查找声明。
//
// 单态化和 Codegen 都要查结构体 / 枚举 / 字段，两边原本各写了一份 —— 而且
// Codegen 那份多了 `node->type` 检查，行为并不完全一致。统一到这里。
StructNode *tap_find_struct(ProgramNode *program, const char *name);
EnumNode *tap_find_enum(ProgramNode *program, const char *name);
// index_out 可传 NULL；非空时回填字段在结构体里的下标（用于 GEP）。
StructFieldNode *tap_find_struct_field(StructNode *structure, const char *name,
                                       unsigned *index_out);

// 按名字查找函数声明。返回的节点归 program 所有，调用方不要 free。
//
// 同样是「五个文件各写一份」收敛出来的：原本 codegen / generics / module /
// prelude / sema 各有一份 static 实现，签名分三种（CodegenContext* / ProgramNode* /
// ASTNode*），防御性检查还不一致 —— 其中 generics 那份不检查 node->type，遇到非函数
// 节点会把别的节点当 FunctionNode 去读 name。这里统一带完整检查。
//
// _from 版本从链表任意位置开始，给「查重」这种要跳过当前节点的场合用；
// tap_find_function 是它的 program 级包装。
FunctionNode *tap_find_function_from(ASTNode *functions, const char *name);
FunctionNode *tap_find_function(ProgramNode *program, const char *name);

// 去掉模块私有前缀，只留源码里能写出来的那部分。
//
//     __tap_module_0.Circle   ->  Circle
//     __tap_module_0.E.B      ->  E.B      （枚举成员，保留内层点）
//     Circle / a.b            ->  原样返回
//
// 导出的模块符号会被改名成 `__tap_module_N.<name>`，直接打给用户看会对不上自己写的
// 标识符，诊断里一律过一遍这个函数。
//
// **只在有 `__tap_module_` 前缀时才切第一个点**，不能按「最后一个点」切：单态化会把
// 类型实参的名字嵌进方法名（`__tap_module_0.len$n___tap_module_2.Item`），模块私有枚举
// 的成员也带两个点（`__tap_module_0.E.B`）—— 按最后一个点切会丢掉前面那截。
// 没有 `__tap_module_` 前缀的名字原样返回：用户自己写的 `a.b` 不该被拆。
//
// 单态化后缀 `$r_i32` 不在这里处理 —— 那是函数独有的，调用方按需再剥。
// 返回的指针指向 name 内部（或指向空串字面量），不分配。
const char *tap_strip_module_prefix(const char *name);

// 这个类型能不能按 Copy 语义使用（赋值 / 传参 / 返回都只是复制）。
//
// 1 表示 Copy；0 表示 Move —— 值里握着堆资源（`owned` 结构体，或者含 `owned`
// 字段的聚合），按值使用等于把值搬走。Borrow 检查据此拒绝「用已经搬走的变量」。
int tap_type_is_copy(ProgramNode *program, const VarTypeNode *type);

// 这个类型离开作用域时有没有东西要释放。
//
// 1 表示有：String（引用计数 release）、`owned` 结构体，以及含这类字段的聚合。
// Codegen 的 drop glue 只对返回 1 的类型展开，避免给纯标量发空指令。
int tap_type_needs_drop(ProgramNode *program, const VarTypeNode *type);

// 把 `base.field` 形式的限定名按**最后一个**点拆开，成功返回 1。
//
// 按最后一个点切是这里的核心约定：模块私有枚举被改名成 `__tap_module_0.E.B`
// （两个点），只有从右边切才能拿到正确的 base。
// *base_out 由调用方 free；*field_out 指向 name 内部，不单独释放。
int tap_split_qualified_name(const char *name, char **base_out,
                             const char **field_out);

#endif
