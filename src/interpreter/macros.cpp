#include "macros.h"

#include "ast.h"
#include "builtin_ids.h"
#include "user_macros.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

char *copy_text(const std::string &text) {
    const std::size_t size = text.size() + 1;
    char *copy = (char *)std::malloc(size);
    if (!copy) {
        yyerror("out of space");
        std::exit(0);
    }
    std::memcpy(copy, text.c_str(), size);
    return copy;
}

void set_location(struct ast *node, int line, int column) {
    if (!node)
        return;
    node->line = line;
    node->column = column;
}

bool macro_path(const struct ast *node, std::string &path) {
    if (!node)
        return false;
    if (node->nodetype == 'N') {
        const struct symref *ref = (const struct symref *)node;
        if (!ref->name)
            return false;
        path = ref->name;
        return true;
    }
    if (node->nodetype == 'j') {
        std::string base;
        if (!macro_path(node->l, base))
            return false;
        const struct val *field = (const struct val *)node->r;
        if (!field || field->nodetype != 'V' || !field->val ||
            field->val->type != T_string)
            return false;
        path = base + "." + ((const string_value_t *)field->val)->value;
        return true;
    }
    return false;
}

void collect_args(struct ast *node, std::vector<struct ast *> &out) {
    if (!node)
        return;
    if (node->nodetype == 'L') {
        collect_args(node->l, out);
        collect_args(node->r, out);
        return;
    }
    out.push_back(node);
}

void free_list_nodes(struct ast *node) {
    if (!node || node->nodetype != 'L')
        return;
    if (node->l && node->l->nodetype == 'L')
        free_list_nodes(node->l);
    if (node->r && node->r->nodetype == 'L')
        free_list_nodes(node->r);
    node->l = NULL;
    node->r = NULL;
    treefree(node);
}

std::vector<struct ast *> take_args(struct ast *args) {
    std::vector<struct ast *> values;
    collect_args(args, values);
    free_list_nodes(args);
    return values;
}

bool any_spread(const std::vector<struct ast *> &values) {
    for (struct ast *value : values) {
        if (value && value->nodetype == 'x')
            return true;
    }
    return false;
}

void free_values(const std::vector<struct ast *> &values) {
    for (struct ast *value : values)
        treefree(value);
}

struct ast *build_args(const std::vector<struct ast *> &values,
                       std::size_t begin) {
    if (begin >= values.size())
        return NULL;
    struct ast *result = values[begin];
    for (std::size_t i = begin + 1; i < values.size(); ++i)
        result = newast('L', result, values[i]);
    return result;
}

/* Detach the elements of a literal argument list (`[a, b]`) so they can be
 * passed as direct call arguments.  Keeping literal calls direct preserves
 * source syntax for method receivers and `&self` method write-back. */
struct ast *detach_literal_list_args(struct ast *list) {
    if (!list || list->nodetype != 'l')
        return NULL;
    struct ast *chain = NULL;
    struct ast **tail = &chain;
    struct list_node *item = (struct list_node *)list;
    while (item) {
        struct list_node *next = (struct list_node *)item->next;
        struct ast *value = item->value;
        item->value = NULL;
        item->next = NULL;
        ast_node_free(item);
        if (value) {
            struct ast *link = newast('L', value, NULL);
            link->line = list->line;
            link->column = list->column;
            *tail = link;
            tail = &link->r;
        }
        item = next;
    }
    return chain;
}

struct ast *builtin_call(int functype, struct ast *args, int line,
                         int column) {
    struct ast *call = newcall(newbuiltin(functype), args);
    set_location(call, line, column);
    return call;
}

/* Deliberately retained convenience bindings.  These are the only bare macro
 * names resolved by default; logging macros have no bare alias and must use
 * their std.log.log! / std.log.log_to! canonical paths. */
struct builtin_macro_binding {
    const char *alias;
    const char *canonical;
    bool postfix;
};

static const builtin_macro_binding kBuiltinMacroBindings[] = {
    {"capture", "std.result.capture", false},
    {"assert", "std.assert.that", false},
    {"assert_schema", "std.assert.schema", false},
    {"lock", "std.sync.lock", false},
    {"lock_as", "std.sync.lock_as", false},
    {"fail", "std.error.fail", false},
    {"recover", "std.error.recover", false},
    {"pass", "std.error.pass", false},
    {"wait", "std.task.wait", false},
    {"try", "std.error.try", false},
    {"catch", "std.error.catch", true},
    {"test", "std.test.equal", false},
    {"std.test", "std.test.equal", false},
};

std::string canonical_builtin_path(const std::string &name) {
    for (const auto &entry : kBuiltinMacroBindings) {
        if (name == entry.alias)
            return entry.canonical;
    }
    return name;
}

struct ast *fail_expansion(const char *name, const char *message,
                           struct ast *callee, struct ast *args,
                           struct ast *block) {
    yyerror("macro %s %s", name, message);
    treefree(callee);
    treefree(args);
    treefree(block);
    return NULL;
}

struct ast *control_flow_macro(const std::string &name, struct ast *args,
                               struct ast *block, std::size_t arg_count,
                               int line, int column) {
    if (block)
        return fail_expansion(name.c_str(), "does not accept a block", NULL,
                              args, block);
    if (arg_count > 1)
        return fail_expansion(name.c_str(), "expects 0 or 1 arguments", NULL,
                              args, block);

    std::vector<struct ast *> values = take_args(args);
    if (any_spread(values)) {
        free_values(values);
        return fail_expansion(name.c_str(), "does not accept spread arguments",
                              NULL, NULL, NULL);
    }
    struct ast *value = values.empty() ? NULL : values[0];
    struct ast *result = NULL;
    if (name == "std.error.fail")
        result = newfail(value);
    else if (name == "std.error.recover")
        result = newrecover(value);
    else
        result = newpass(value);
    set_location(result, line, column);
    return result;
}

struct ast *wait_macro(struct ast *args, struct ast *block,
                       std::size_t arg_count, int line, int column) {
    if (block)
        return fail_expansion("wait", "does not accept a block", NULL, args,
                              block);
    if (arg_count != 1)
        return fail_expansion("wait", "expects 1 expression argument", NULL,
                              args, block);

    std::vector<struct ast *> values = take_args(args);
    if (any_spread(values)) {
        free_values(values);
        return fail_expansion("wait", "does not accept spread arguments", NULL,
                              NULL, NULL);
    }
    struct ast *result = new_wait_call(values[0]);
    set_location(result, line, column);
    return result;
}

/*
 * lock!(target) { body }      -> target.lock(func(target) {
 *                                  { body }; return target; })
 * lock_as!(place, name) { body } -> place.lock(func(name) {
 *                                    { body }; return name; })
 * The closure parameter shadows the target inside the block, and the final
 * value is written back by the mutex.
 */
struct ast *lock_macro(const std::string &name, struct ast *args,
                       struct ast *block, std::size_t arg_count,
                       int line, int column) {
    const bool as_form = name == "std.sync.lock_as";
    const std::size_t expected = as_form ? 2 : 1;
    if (!block)
        return fail_expansion(name.c_str(), "expects a block", NULL, args,
                              NULL);
    if (arg_count != expected)
        return fail_expansion(
            name.c_str(),
            as_form ? "expects a place and a binding name"
                    : "expects 1 target argument",
            NULL, args, block);
    std::vector<struct ast *> values = take_args(args);
    if (any_spread(values)) {
        free_values(values);
        treefree(block);
        return fail_expansion(name.c_str(), "does not accept spread arguments",
                              NULL, NULL, NULL);
    }

    struct ast *target = values[0];
    std::string binding;
    if (as_form) {
        struct ast *name_node = values[1];
        if (!name_node || name_node->nodetype != 'N' ||
            !((const struct symref *)name_node)->name ||
            ((const struct symref *)name_node)->name[0] == '#') {
            free_values(values);
            treefree(block);
            return fail_expansion(name.c_str(),
                                  "binding name must be an identifier",
                                  NULL, NULL, NULL);
        }
        binding = ((const struct symref *)name_node)->name;
        treefree(name_node);
    } else {
        if (!target || target->nodetype != 'N' ||
            !((const struct symref *)target)->name ||
            ((const struct symref *)target)->name[0] == '#') {
            free_values(values);
            treefree(block);
            return fail_expansion(
                name.c_str(),
                "target must be a simple identifier; use lock_as! for "
                "fields and indexes",
                NULL, NULL, NULL);
        }
        binding = ((const struct symref *)target)->name;
    }

    struct ast *body = newast(
        'L', newscope(block), newret(newref(copy_text(binding))));
    struct symlist *params =
        newsymlist(newsym(binding.c_str()), NULL, NULL);
    struct ast *closure = newfunc(NULL, params, body, false, false, NULL);
    struct ast *callee = newast('j', target, newstr("lock"));
    struct ast *call = newcall(callee, closure);
    set_location(closure, line, column);
    set_location(callee, line, column);
    set_location(call, line, column);
    return call;
}

} // namespace

std::string default_macro_path(const std::string &name) {
    return canonical_builtin_path(name);
}

bool builtin_macro_is_defined(const char *name) {
    if (!name)
        return false;
    const std::string canonical = canonical_builtin_path(name);
    if (canonical != name)
        return true;
    for (const auto &entry : kBuiltinMacroBindings) {
        if (canonical == entry.canonical)
            return true;
    }
    return false;
}

bool builtin_macro_is_postfix(const char *name) {
    if (!name)
        return false;
    return canonical_builtin_path(name) == "std.error.catch";
}

struct ast *expand_builtin_macro(struct ast *receiver, struct ast *callee,
                                 struct ast *args, struct ast *block,
                                 int line, int column, bool is_generator) {
    std::string name;
    if (!macro_path(callee, name)) {
        yyerror("macro name must be an identifier or dotted path");
        treefree(receiver);
        treefree(callee);
        treefree(args);
        treefree(block);
        return NULL;
    }
    name = default_macro_path(name);

    /* Only `std.error.catch` is a postfix built-in; every other built-in macro
     * rejects a receiver before its own argument validation. */
    if (receiver && name != "std.error.catch") {
        yyerror("macro %s does not accept a postfix receiver", name.c_str());
        treefree(receiver);
        treefree(callee);
        treefree(args);
        treefree(block);
        return NULL;
    }

    std::vector<struct ast *> checked_args;
    collect_args(args, checked_args);
    for (struct ast *value : checked_args) {
        if (value && value->nodetype == NODE_MACRO_TYPE_ARG) {
            yyerror("macro %s does not accept type arguments", name.c_str());
            treefree(receiver);
            treefree(callee);
            treefree(args);
            treefree(block);
            return NULL;
        }
    }
    const std::size_t arg_count = checked_args.size();

    treefree(callee);

    if (name == "std.assert.that") {
        if (block)
            return fail_expansion(name.c_str(), "does not accept a block",
                                  NULL, args, block);
        if (arg_count < 1 || arg_count > 2)
            return fail_expansion(name.c_str(),
                                  "expects 1 or 2 expression arguments",
                                  NULL, args, block);
        std::vector<struct ast *> values = take_args(args);
        if (any_spread(values)) {
            free_values(values);
            return fail_expansion(name.c_str(),
                                  "does not accept spread arguments", NULL,
                                  NULL, NULL);
        }
        return builtin_call(B_assert_that, build_args(values, 0), line,
                            column);
    }

    if (name == "std.assert.schema") {
        if (block)
            return fail_expansion(name.c_str(), "does not accept a block",
                                  NULL, args, block);
        if (arg_count != 2)
            return fail_expansion(name.c_str(),
                                  "expects 2 expression arguments", NULL,
                                  args, block);
        std::vector<struct ast *> values = take_args(args);
        if (any_spread(values)) {
            free_values(values);
            return fail_expansion(name.c_str(),
                                  "does not accept spread arguments", NULL,
                                  NULL, NULL);
        }
        return builtin_call(B_assert_schema, build_args(values, 0), line,
                            column);
    }

    if (name == "std.test.equal") {
        if (block)
            return fail_expansion(name.c_str(), "does not accept a block",
                                  NULL, args, block);
        if (arg_count != 3)
            return fail_expansion(
                name.c_str(),
                "expects a function, an argument list and an expected value",
                NULL, args, block);
        std::vector<struct ast *> values = take_args(args);
        if (any_spread(values)) {
            free_values(values);
            return fail_expansion(name.c_str(),
                                  "does not accept spread arguments", NULL,
                                  NULL, NULL);
        }
        /* Expand to `target(arguments...) == expected`.  Literal argument
         * lists become direct call arguments; runtime list expressions use
         * call-site spread.  Calling the target expression directly keeps
         * method receivers writable for `&self` write-back and ref arguments
         * shared. */
        struct ast *target = values[0];
        struct ast *argument_list = values[1];
        struct ast *expected = values[2];
        /* Literal argument lists are expanded into direct call arguments;
         * runtime list expressions use call-site spread.  Keeping literal
         * calls direct also keeps `&self` method receivers writable. */
        struct ast *call_args = NULL;
        if (argument_list && argument_list->nodetype == 'l')
            call_args = detach_literal_list_args(argument_list);
        else
            call_args = newast('L', newspread(argument_list), NULL);
        struct ast *call = newcall(target, call_args);
        set_location(call, line, column);
        struct ast *comparison = newcmp(4, call, expected);
        set_location(comparison, line, column);
        return comparison;
    }

    if (name == "std.result.capture") {
        if (!block)
            return fail_expansion(name.c_str(), "expects a block", NULL,
                                  args, NULL);
        if (arg_count != 0)
            return fail_expansion(name.c_str(),
                                  "does not accept expression arguments",
                                  NULL, args, block);
        treefree(args);
        set_location(block, line, column);
        struct ast *thunk =
            newfunc(NULL, NULL, block, false, is_generator, NULL);
        set_location(thunk, line, column);
        return builtin_call(B_result_capture, thunk, line, column);
    }

    if (name == "std.error.try") {
        if (!block)
            return fail_expansion(name.c_str(), "expects a block", NULL, args,
                                  NULL);
        if (arg_count != 0)
            return fail_expansion(name.c_str(),
                                  "does not accept expression arguments", NULL,
                                  args, block);
        treefree(args);
        struct ast *scope = newscope(block);
        set_location(scope, line, column);
        return scope;
    }

    if (name == "std.error.catch") {
        if (!receiver) {
            yyerror("postfix macro %s requires a receiver", name.c_str());
            treefree(args);
            treefree(block);
            return NULL;
        }
        if (!block) {
            yyerror("macro %s expects a block", name.c_str());
            treefree(receiver);
            treefree(args);
            return NULL;
        }
        if (arg_count != 1) {
            yyerror("macro %s expects 1 identifier argument", name.c_str());
            treefree(receiver);
            treefree(args);
            treefree(block);
            return NULL;
        }
        std::vector<struct ast *> values = take_args(args);
        struct ast *arg = values[0];
        if (any_spread(values) || !arg || arg->nodetype != 'N' ||
            !((const struct symref *)arg)->name) {
            yyerror("macro %s expects 1 identifier argument", name.c_str());
            free_values(values);
            treefree(receiver);
            treefree(block);
            return NULL;
        }
        char *error_name = copy_text(((const struct symref *)arg)->name);
        treefree(arg);
        struct ast *scope = newscope(block);
        struct ast *result = newonerror(receiver, error_name, scope);
        set_location(result, line, column);
        return result;
    }

    if (name == "std.sync.lock" || name == "std.sync.lock_as")
        return lock_macro(name, args, block, arg_count, line, column);

    if (name == "std.error.fail" || name == "std.error.recover" ||
        name == "std.error.pass")
        return control_flow_macro(name, args, block, arg_count, line, column);

    if (name == "std.task.wait")
        return wait_macro(args, block, arg_count, line, column);

    /* Syntax-only tools skip macro resolution, so an imported macro is not
     * bound yet.  Keep the call as a deferred node instead of reporting a
     * false unknown-macro diagnostic. */
    if (!g_resolve_imported_macros)
        return new_user_macro_call(NULL,
                                   newref(copy_text(name.c_str())), args,
                                   block, line, column, is_generator);
    return fail_expansion(name.c_str(),
                          "is not a known built-in or user-defined macro", NULL,
                          args, block);
}
