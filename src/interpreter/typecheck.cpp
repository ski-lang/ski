#include "typecheck.h"

#include "typecheck_builtins.h"
#include "typecheck_state.h"
#include "typecheck_generic.h"
#include "typecheck_mode.h"
#include "typecheck_narrow.h"
#include "typecheck_facts.h"
#include "typecheck_compound.h"
#include "typecheck_fields.h"
#include "typecheck_types.h"

#include "ast.h"
#include "ast_analysis.h"
#include "builtin_ids.h"
#include "diagnostics.h"
#include "scopestack.h"
#include "static_type.h"
#include "structeval.h"
#include "structtype.h"
#include "valuetype.h"

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "typecheck_checker.h"

namespace ski {
namespace typecheck {

using namespace detail;

bool check_statement(struct ast *statement) {
    if (suppressed() || mode() == Mode::Off || !statement)
        return true;
    Checker checker(diag_current_source_name(),
                    diag_current_package_name());
    Env env;
    auto saved = g_persistent_bindings.find(checker.source);
    if (saved != g_persistent_bindings.end())
        env.vars = saved->second;
    bool ok = checker.check_stmt(statement, env);
    if (ok && !checker.error_) {
        g_persistent_bindings[checker.source] = env.vars;
    }
    return ok && !checker.error_;
}

void forget_source(const std::string &source_name) {
    g_import_aliases.erase(source_name);
    g_selective_imports.erase(source_name);
    g_selective_import_names.erase(source_name);
    g_persistent_bindings.erase(source_name);
    g_exported_types.erase(source_name);
}

} // namespace typecheck
} // namespace ski
