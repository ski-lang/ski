#ifndef SKI_TYPECHECK_SUSPEND_H
#define SKI_TYPECHECK_SUSPEND_H

#include <string>
#include <vector>

struct ast;

namespace ski {
namespace typecheck {
namespace detail {

struct suspend_unit {
    const struct ast *node = nullptr;
    std::string source;
    std::string package;
};

/* Warn when an inout (&self) method may suspend while holding the receiver
 * snapshot, or when a ref/weak binding is used on both sides of a suspension
 * point.  Conservative semantic lint over deferred source statements. */
void check_suspension_safety(const std::vector<suspend_unit> &items);

} // namespace detail
} // namespace typecheck
} // namespace ski

#endif
