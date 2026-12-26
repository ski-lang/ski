#ifndef SKI_AOT_SCALAR_LOWER_H
#define SKI_AOT_SCALAR_LOWER_H

#include "bytecode.h"

#include <string>

namespace ski {
namespace aot {

/*
 * Lower a BytecodeIr with an eligible ScalarPlan into a guarded unboxed scalar
 * entry that falls back to the generic native entry on parameter guard
 * failure.  Returns false (leaving out unchanged/empty) when the BytecodeIr is
 * outside the supported scalar subset.
 */
bool lower_scalar_function(const ski::bc::BytecodeIr &proto,
                           const std::string &symbol,
                           const std::string &generic_symbol,
                           std::string &out);

} // namespace aot
} // namespace ski

#endif
