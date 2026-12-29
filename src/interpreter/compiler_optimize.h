#ifndef SKI_COMPILER_OPTIMIZE_H
#define SKI_COMPILER_OPTIMIZE_H

#include "bytecode.h"

#include <string>

bool finalize_ir(ski::bc::BytecodeIr &ir, std::string &error);
#endif
