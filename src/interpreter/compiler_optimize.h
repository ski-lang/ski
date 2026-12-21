#ifndef SKI_COMPILER_OPTIMIZE_H
#define SKI_COMPILER_OPTIMIZE_H

#include "bytecode.h"

#include <string>

bool finalize_proto(ski::bc::Proto &proto, std::string &error);
/* True when every return in the verified Proto is proven to carry the
 * function's closed exact return type. */
bool proto_returns_exact(const ski::bc::Proto &proto);

#endif
