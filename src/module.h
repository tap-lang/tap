#ifndef MODULE_H
#define MODULE_H

#include "ast.h"

// Prelude 的名字表（定义在 prelude.h）。绑定阶段用它拦住「导入的裸名盖住 Prelude」。
typedef struct PreludeNames PreludeNames;

int load_modules(ProgramNode *program, const char *input_file, const char *compiler_path,
                 const PreludeNames *prelude_names);

#endif
