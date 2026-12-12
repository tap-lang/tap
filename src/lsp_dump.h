#ifndef LSP_DUMP_H
#define LSP_DUMP_H

#include "ast.h"

// 单文件模式：读取 input_file，解析并导出 JSON 到 stdout。返回退出码：
// 0 表示没有语法错误，1 表示有（JSON 仍然是完整的）。
//
// 内部装了致命错误恢复点：词法/语法错误不会再 exit(1) 把 JSON 断在半截，
// 而是把该文件导成带 "parseError": true 的空壳（符号来自残缺树，若连残缺树
// 都没拿到则为空数组）。
int dump_file_json(const char *input_file);

// 目录模式：递归扫描 dir 下所有 .tp / .tap 文件，逐个解析并导出，输出一个带
// files 数组的合并 JSON，供一次性建立跨文件索引。每个 file 对象带 module 字段
// （路径推导的模块名）。语法错误的文件不会中断扫描：它带 "parseError": true
// 导出残缺树的符号，连残缺树都没有时导出空数组。
//
// 返回退出码：0 全部干净，1 至少有一个文件没解析干净。
int dump_workspace_json(const char *dir);

// 判断路径是否是目录，供命令行在 --dump-symbols 后区分单文件 / 目录模式。
int lsp_is_directory(const char *path);

#endif // LSP_DUMP_H
