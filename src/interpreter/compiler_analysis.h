#ifndef SKI_COMPILER_ANALYSIS_H
#define SKI_COMPILER_ANALYSIS_H

#include <string>
#include <unordered_set>

struct ast;

namespace ski {
namespace typecheck {
struct TypeNode;
}

namespace compiler_analysis {

/* For an unannotated declaration whose initializer is one of the forms the
 * compiler turns into a runtime-enforced slot type (struct/ref literal or
 * constructor call), return the named struct type produced by that same
 * inference, or nullptr when no runtime slot type is installed.  The caller
 * still checks type_is_exact_closed() when it needs a trusted exact type. */
const ski::typecheck::TypeNode *runtime_enforced_slot_type(
    const struct ast *value);

/* True when the statement itself introduces a local binding. */
bool statement_declares_local(const struct ast *node);

/* Conservative checks used to choose the compiler's slot fast path. */
bool has_local_declarations(const struct ast *node);
bool can_use_slots(const struct ast *node);

/* Names introduced by the current block/function scope, excluding nested
 * function bodies.  Patterns and imports are included. */
void collect_local_declared_names(const struct ast *node,
                                  std::unordered_set<std::string> &names);

} // namespace compiler_analysis
} // namespace ski

#endif
