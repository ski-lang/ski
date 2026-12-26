#ifndef SKI_VERIFIER_H
#define SKI_VERIFIER_H

#include "bytecode.h"

#include <cstdint>
#include <string>

namespace ski {
namespace bc {

/*
 * Validate a single BytecodeIr before execution.
 *
 * Returns false and fills `error` with a stable diagnostic when the BytecodeIr is
 * malformed.  `max_stack` receives the maximum operand-stack depth reached by
 * the reachable control-flow graph.
 */
bool verify(const BytecodeIr &proto, std::string &error,
            uint32_t *max_stack = nullptr);

/* Verify a BytecodeIr and all Protos reachable through packages/defer/patterns. */
bool verify_tree(const BytecodeIr &proto, std::string &error);

} // namespace bc
} // namespace ski

#endif
