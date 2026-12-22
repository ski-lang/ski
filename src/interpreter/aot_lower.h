#ifndef SKI_AOT_LOWER_H
#define SKI_AOT_LOWER_H

#include "bytecode.h"

#include <string>

namespace ski {
namespace aot {

/*
 * Lower a Proto subset to textual LLVM IR.  Supported opcodes:
 * LoadParam, LoadConst (integer), Add and Return.  The generated entry is
 *
 *   ptr @native_entry(ptr helpers, ptr args)
 *
 * where `args` is an array of value pointers and `helpers` is a
 * ski_aot_helpers table.
 */
bool lower_proto_to_llvm(const ski::bc::Proto &proto, std::string &ir,
                         std::string &error);

} // namespace aot
} // namespace ski

#endif
