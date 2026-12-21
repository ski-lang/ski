#include "typecheck_builtins.h"
#include "typecheck_builtins_context.h"

#include "ast.h"
#include "builtin_ids.h"
#include "builtin_registry.h"
#include "typecheck_types.h"

#include <cstdio>
#include <initializer_list>

namespace ski {
namespace typecheck {
namespace detail {

bool builtin_mutates_inferred_container(const std::string &path) {
    return path == "std.list.append" ||
           path == "std.list.insert" ||
           path == "std.dict.delete" ||
           path == "std.dict.merge" ||
           path == "std.set.add" ||
           path == "std.set.remove" ||
           path == "std.set.union" ||
           path == "std.set.intersect" ||
           path == "std.set.difference" ||
           path == "std.deque.push_back" ||
           path == "std.deque.push_front" ||
           path == "std.heap.push";
}

bool check_builtin(BuiltinContext &context, const std::string &path,
               const std::vector<struct ast *> &args,
               const TypeNode *expected, Env &env,
               const TypeNode *&result) {
    const bool tensor_path = path.rfind("std.tensor.", 0) == 0;
    /* Container `_in_place` methods are aliases of their base method and
     * share its signature.  Tensor kernels are real functions, so keep
     * their names intact. */
    std::string normalized = path;
    static const std::string kInPlace = "_in_place";
    if (!tensor_path && normalized.size() > kInPlace.size() &&
        normalized.compare(normalized.size() - kInPlace.size(),
                           kInPlace.size(), kInPlace) == 0)
        normalized.resize(normalized.size() - kInPlace.size());
    /* An unannotated inferred container stays dynamic when a mutating
     * operation inserts values of another type: open its inferred type
     * arguments before checking the builtin signature.  Explicitly typed
     * bindings stay fixed and are still checked normally. */
    if (!args.empty() && builtin_mutates_inferred_container(normalized))
        context.degrade_inferred_value(args[0], env);
    BuiltinCheck ctx{context, normalized, args, expected, env, result};
    if (path.rfind("std.thread.", 0) == 0)
        return check_thread_builtins(ctx);
    if (path.rfind("std.process.", 0) == 0)
        return check_process_builtins(ctx);

    if (path.rfind("std.worker.", 0) == 0)
        return check_worker_builtins(ctx);
    if (tensor_path)
        return check_tensor_builtins(ctx);
    if (path.rfind("std.iter.", 0) == 0)
        return check_iter_builtins(ctx);
    if (path.rfind("std.list.", 0) == 0 ||
        path.rfind("std.dict.", 0) == 0 ||
        path.rfind("std.set.", 0) == 0 ||
        path.rfind("std.deque.", 0) == 0 ||
        path.rfind("std.heap.", 0) == 0)
        return check_container_builtins(ctx);
    return check_misc_builtins(ctx);
}

} // namespace detail
} // namespace typecheck
} // namespace ski
