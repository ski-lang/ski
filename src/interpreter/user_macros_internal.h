#ifndef SKI_USER_MACROS_INTERNAL_H
#define SKI_USER_MACROS_INTERNAL_H

#include "user_macros.h"

#include "ast.h"
#include "diagnostics.h"
#include "static_type.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ski {
namespace user_macros_internal {


struct macro_entry {
    std::string name;
    user_macro_template body;
    /* Imported bindings are lower priority than same-file definitions. */
    bool imported = false;
};

struct exported_macro_entry {
    user_macro_template body;
    std::vector<user_macro_template> env;
};




bool macro_callee_path(const struct ast *callee,
                       std::string *path);

enum class clone_context {
    expr,
    name,
    stmt,
    arg,
    /* Base of a member access: a simple named type is usable as a name. */
    member_base,
};

char *copy_string(const char *text);

constexpr std::size_t kParamPrefixLen = sizeof(USER_MACRO_PARAM_PREFIX) - 1;
constexpr std::size_t kExpandPrefixLen = sizeof(USER_MACRO_EXPAND_PREFIX) - 1;
constexpr std::size_t kArgPrefixLen = sizeof(USER_MACRO_ARG_PREFIX) - 1;
constexpr std::size_t kPastePrefixLen = sizeof(USER_MACRO_PASTE_PREFIX) - 1;
constexpr char kPasteSep = USER_MACRO_PASTE_SEP[0];
constexpr std::size_t kStringifyPrefixLen =
    sizeof(USER_MACRO_STRINGIFY_PREFIX) - 1;

struct related_scope;
extern thread_local const related_scope *g_related_scope;

struct related_scope {
    std::vector<diagnostic_related> items;

    explicit related_scope(const user_macro_template *macro) {
        if (!macro || macro->line <= 0)
            return;
        diagnostic_related related;
        related.source = macro->source;
        related.line = macro->line;
        related.column = macro->column;
        related.message = "macro " + macro->name + " defined here";
        items.push_back(std::move(related));
        previous_ = g_related_scope;
        g_related_scope = this;
    }
    ~related_scope() {
        if (g_related_scope == this)
            g_related_scope = previous_;
    }

private:
    const related_scope *previous_ = NULL;
};

struct param_value {
    user_macro_param_kind kind = user_macro_param_kind::expr;
    struct ast *expr = NULL;
    std::string ident;
    std::vector<struct ast *> exprs;
    struct ast *block = NULL;
    struct type_constraint *type = NULL;
};

struct positional_arg {
    const param_value *value = NULL;
    std::size_t list_index = 0;
    std::string name;
};
struct expansion_state {
    const user_macro_template *macro = NULL;
    std::unordered_map<std::string, param_value> values;
    /* Loop-variable scopes for `#each(x, xs)` repetitions, innermost last.
     * A loop variable shadows a macro fragment of the same name. */
    std::vector<std::unordered_map<std::string, param_value>> loop_scopes;
    /* Call arguments in declaration order, flattened for `expr...`.  `#N`
     * inside a trailing block resolves through this table. */
    std::vector<positional_arg> positional;
    std::unordered_set<std::string> declared;
    /* Shared with fragment copies so usage inside a spliced argument still
     * counts as a use of that parameter. */
    std::shared_ptr<std::unordered_set<std::string>> used =
        std::make_shared<std::unordered_set<std::string>>();
    int expansion_id = 0;
    /* Call-site location used by diagnostics raised while cloning a built-in
     * template whose nodes carry no source location of their own. */
    int call_line = 0;
    int call_column = 0;
    bool failed = false;
    bool validate_only = false;
    /* True only while cloning the template body.  Literal generic
     * applications are allowed here, but type fragments cannot enter generic
     * argument lists; call-site fragments may contain either. */
    bool template_body = false;
    /* True only while cloning the trailing block supplied at the call site.
     * That is the sole context where `#N` is legal. */
    bool block_clone = false;
    /* While deferring a nested macro call's block, leave its `#N` untouched so
     * the nested expansion can bind it to its own arguments. */
    bool preserve_arg_placeholders = false;
};

bool placeholder_of(const char *name, std::string *out);
bool expand_placeholder_of(const char *name, std::string *out);
bool macro_arg_index_of(const char *name, std::string *out);
bool parse_macro_arg_index(const std::string &text, std::size_t *index);
bool is_expand_node(const struct ast *node, std::string *name = NULL);
bool is_internal_name(const char *name);
std::string hygienic_name(int id, const char *name);
void mark_used(expansion_state &state, const std::string &name);
/* Resolve a fragment name through loop scopes (innermost first), then the
 * macro parameters. */
const param_value *find_fragment(const expansion_state &state,
                                 const std::string &name);
void report_at(int line, int column, const char *message, const char *detail = NULL);
void report_at_numbered(int line, int column, const char *prefix, std::size_t number, const char *suffix);
void report_at_arg_text(int line, int column, const char *prefix, const std::string &text, const char *suffix);
bool paste_placeholder_of(const char *name, std::string *left, std::string *right);
bool resolve_paste_name(const char *encoded, expansion_state &state, int line, int column, std::string *out);
bool stringify_placeholder_of(const char *name, std::string *param);
bool resolve_stringify_ident(const char *encoded, expansion_state &state, int line, int column, std::string *out);
struct type_constraint *type_from_arg(const struct ast *arg, int line, int column);
bool invalid_template_generic_args(const struct generic_type_arg *args, const char *error);
struct type_constraint *substitute_type(const struct type_constraint *type, expansion_state &state, int line, int column);
struct generic_type_arg *substitute_generic_type_args( const struct generic_type_arg *args, expansion_state &state, int line, int column);

const positional_arg *find_positional_arg(expansion_state &state,
                                          std::size_t index, int line,
                                          int column);

expansion_state fragment_state_for(const expansion_state &state,
                                   bool block_clone = false);
struct ast *clone_node(const struct ast *node,
                       expansion_state &state,
                       clone_context context);

/* Windows PE/COFF cannot deduplicate the TLS init function that inline
 * thread_local variables emit, so the state is declared here and defined
 * once in user_macros_state.cpp. */
extern thread_local std::vector<macro_entry> g_macros;
extern thread_local std::vector<std::vector<macro_entry>> g_saved_macros;
extern thread_local std::unordered_map<std::string,
                                std::unordered_map<std::string,
                                                   exported_macro_entry>>
    g_exported_macros;
extern thread_local std::string g_export_key;
extern thread_local bool g_template_mode;
/* Macro calls written inside a call-site trailing block must stay deferred
 * until the enclosing macro expands; otherwise they would see `#N` before
 * that macro's argument table exists. */
extern thread_local int g_defer_block_calls;
extern thread_local int g_next_expansion_id;
extern thread_local int g_expansion_depth;

macro_entry *find_macro(const char *name);
void collect_declared(const struct ast *node,
                      std::unordered_set<std::string> &names);
void collect_macro_calls(const struct ast *node,
                         std::vector<std::string> &out);
bool macro_reaches(macro_entry *entry, const std::string &target,
                   std::unordered_set<std::string> &visited);
bool check_macro_cycle(const macro_entry &entry, const std::string &self,
                       int line, int column);
void collect_args(const struct ast *node, std::vector<struct ast *> &out);
void free_list_nodes(struct ast *node);
void free_param_values(std::unordered_map<std::string, param_value> &values);

struct ast *expand_macro_impl(struct ast *receiver,
                              struct ast *callee,
                              struct ast *args,
                              struct ast *block, int line,
                              int column, bool generator);

} // namespace user_macros_internal
} // namespace ski

#endif
