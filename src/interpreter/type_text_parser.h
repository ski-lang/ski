#ifndef SKI_TYPE_TEXT_PARSER_H
#define SKI_TYPE_TEXT_PARSER_H

#include <string>
#include <unordered_set>
#include <vector>

struct type_constraint;

namespace ski {
namespace typecheck {

/*
 * Parse a comma-separated type argument list from source text.  This is used
 * by the re-entrant bracket-apply reparse path; it must stay independent of
 * the global Bison parser state.  Returned constraints are owned by the
 * caller and freed with free_type_constraint().
 *
 * Names listed in `type_vars` are rebuilt as type variables (TYPE_VAR)
 * instead of named types; cross-thread transfer uses this to preserve
 * generic parameters embedded in transferred type text.
 */
bool parse_type_list_text(const std::string &text, const char *source,
                          std::vector<struct type_constraint *> &out,
                          std::string &error,
                          bool allow_named_generic = false,
                          const std::unordered_set<std::string>
                              *type_vars = nullptr);

} // namespace typecheck
} // namespace ski

#endif
