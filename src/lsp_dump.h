#ifndef LSP_DUMP_H
#define LSP_DUMP_H

#include "ast.h"

// 把语法分析得到的 ProgramNode 导出成 JSON 写到 stdout，供语言服务器建索引。
//
// 调用时机：parse_program 之后、模块合并 / prelude 注入 / 单态化之前。这样导出的
// 名字和位置与用户源码一一对应，也不会掺进 std 库的声明。
//
// 位置沿用编译器的 1-based 约定（见 JSON 顶层的 lineBase），由消费方换算成 LSP
// 的 0-based range。
void dump_symbols_json(const ProgramNode *program, const char *input_file);

// 目录模式：递归扫描 dir 下所有 .tp / .tap 文件，逐个解析并导出，输出一个带
// files 数组的合并 JSON，供一次性建立跨文件索引。每个 file 对象带 module 字段
// （路径推导的模块名），语法错误的文件仍导出其残缺树的符号。
void dump_workspace_json(const char *dir);

// 判断路径是否是目录，供命令行在 --dump-symbols 后区分单文件 / 目录模式。
int lsp_is_directory(const char *path);

#endif // LSP_DUMP_H
