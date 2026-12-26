#ifndef SKI_COMPILER_OPTIMIZE_H
#define SKI_COMPILER_OPTIMIZE_H

#include "bytecode.h"

#include <string>

bool finalize_proto(ski::bc::BytecodeIr &ir, std::string &error);
#endif
