#ifndef SKI_SOURCE_COMPILE_H
#define SKI_SOURCE_COMPILE_H

#include "compiler.h"

#include "typecheck_types.h"

#include <string>
#include <vector>

namespace ski {
namespace source_compile {

/* Entry points the exec host needs from the frontend (statement/function
 * compilation and the source-level checks that run with them).
 *
 * The standalone runtime links only the exec host: the hooks stay null and
 * every request fails with a clear error instead of an unresolved symbol.
 * The frontend installs them from its entry points. */
struct hooks {
    ski::bc::BytecodeIrPtr (*compile_statement)(struct ast *,
                                           const std::string &,
                                           std::string &) = nullptr;
    ski::bc::BytecodeIrPtr (*compile_default_expression)(
        struct function_code *, struct ast *, int, const std::string &,
        std::string &) = nullptr;
    ski::bc::BytecodeIrPtr (*compile_function_body)(struct function_code *,
                                               const std::string &,
                                               std::string &) = nullptr;
    std::shared_ptr<const compiled_pattern_set> (
        *compile_parameter_patterns)(struct function_code *,
                                     const std::string &,
                                     std::string &) = nullptr;
    bool (*validate_defer_references)(struct ast *, std::string &, int *,
                                      int *) = nullptr;
    bool (*check_default_references)(
        struct function_code *, struct ast *,
        const std::vector<std::string> &, const std::string &,
        std::string &) = nullptr;
    /* Source-level label checks for the AST backend. */
    void (*check_function_labels)(struct function_code *, struct ast *) =
        nullptr;
    /* Structural type matching, used when minimizing union types. */
    ski::typecheck::detail::MatchResult (*match_type)(
        const ski::typecheck::TypeNode *,
        const ski::typecheck::TypeNode *) = nullptr;
};

void install(const hooks &value);
const hooks &current();

} // namespace source_compile
} // namespace ski

#endif
