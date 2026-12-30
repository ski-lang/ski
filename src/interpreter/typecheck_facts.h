#ifndef SKI_TYPECHECK_FACTS_H
#define SKI_TYPECHECK_FACTS_H

#include "typecheck_types.h"
#include "typecheck_state.h"

#include <string>
#include <unordered_map>
#include <vector>

struct ast;

namespace ski {
namespace typecheck {

struct NarrowFacts {
    std::unordered_map<std::string, std::vector<const TypeNode *>> positive;
    std::unordered_map<std::string, std::vector<const TypeNode *>> negative;
    std::unordered_map<std::string, const TypeNode *> originals;
};

bool simple_name(const struct ast *node, std::string &name);
struct ast *lvalue_root(struct ast *target);
bool narrow_path(const struct ast *node, std::string &path);
std::string path_root(const std::string &path);
void invalidate_path_facts(detail::Env &env, const std::string &path);
void invalidate_root_facts(detail::Env &env, const std::string &root);
void invalidate_lvalue_facts(struct ast *target, detail::Env &env);
void invalidate_method_receiver(struct ast *callee, detail::Env &env);
void apply_narrow_facts(detail::Env &target, const detail::Env &source,
                        const NarrowFacts &facts);
void merge_facts(NarrowFacts &target, const NarrowFacts &source);

/* Persist the checker's inferred result type onto AST expression nodes that
 * the compiler reads for static slot/declaration hints.  `type` is an
 * interned process-lifetime TypeNode pointer; passing any/null clears the
 * stored fact so repeated checks never keep stale precision. */
void record_ast_type_fact(struct ast *expr, const TypeNode *type);

} // namespace typecheck
} // namespace ski

#endif
