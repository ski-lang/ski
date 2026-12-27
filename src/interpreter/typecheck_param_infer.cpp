#include "typecheck_param_infer.h"

#include "ast.h"
#include "ast_analysis.h"
#include "builtin_ids.h"
#include "compiler_analysis.h"
#include "static_type.h"
#include "structtype.h"
#include "symbol.h"
#include "typecheck_types.h"
#include "valuetype.h"

#include <cstdint>
#include <cstring>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace ski {
namespace typecheck {
namespace param_infer {

namespace {

using detail::MatchResult;
using detail::match_type;
using detail::minimize_union;

const char *symref_name(const struct ast *node) {
    if (!node || node->nodetype != 'N')
        return nullptr;
    const char *name = ((const struct symref *)node)->name;
    return name && *name ? name : nullptr;
}

void flatten_arg_nodes(const struct ast *node,
                       std::vector<const struct ast *> &out) {
    if (!node)
        return;
    if (node->nodetype == 'L') {
        const struct list_node *list = (const struct list_node *)node;
        flatten_arg_nodes(list->value, out);
        flatten_arg_nodes(list->next, out);
        return;
    }
    out.push_back(node);
}

const char *string_literal_value(const struct ast *node) {
    if (!node || node->nodetype != 'V')
        return nullptr;
    const struct value_t *value = ((const struct val *)node)->val;
    if (!value || value->type != T_string)
        return nullptr;
    return ((const struct string_value_t *)value)->value;
}

/* Element shape required by a destructuring loop such as
 * `for (k, v) in xs`, or null when the body is not a tuple pattern over the
 * loop variable. */
const TypeNode *pattern_loop_element(const struct forinloop *loop) {
    if (!loop || !loop->name || !loop->body ||
        loop->body->nodetype != 'X')
        return nullptr;
    const struct ast *sequence = ((const struct nscope *)loop->body)->ast;
    if (!sequence || sequence->nodetype != 'L')
        return nullptr;
    const struct ast *statement = sequence->l;
    if (!statement || statement->nodetype != NODE_DESTRUCTURE)
        return nullptr;
    const struct destructure_node *destructure =
        (const struct destructure_node *)statement;
    if (!destructure->value || destructure->value->nodetype != 'N')
        return nullptr;
    const char *value_name = ((const struct symref *)destructure->value)->name;
    if (!value_name || std::strcmp(value_name, loop->name) != 0)
        return nullptr;
    if (!destructure->pattern ||
        destructure->pattern->nodetype != NODE_PATTERN_TUPLE)
        return nullptr;
    const struct pattern_node *pattern =
        (const struct pattern_node *)destructure->pattern;
    std::size_t count = 0;
    for (const struct pattern_node *item =
             (const struct pattern_node *)pattern->items;
         item; item = (const struct pattern_node *)item->next)
        ++count;
    if (count == 0)
        return nullptr;
    std::vector<const TypeNode *> args(count, type_any());
    return type_container(TYPE_TUPLE, args);
}

/* A constraint tree made only of protocols (optionally intersected). */
bool protocol_constraint_tree(const TypeNode *type) {
    if (!type)
        return false;
    if (type->kind == TYPE_INTERSECTION) {
        if (type->args.empty())
            return false;
        for (const TypeNode *member : type->args) {
            if (!protocol_constraint_tree(member))
                return false;
        }
        return true;
    }
    if (type->kind != TYPE_NAMED)
        return false;
    structtype_lookup_result lookup;
    return detail::lookup_named_type(type, lookup) && lookup.protocol;
}

/* Two protocol constraints on the same parameter both stay in force.
 * For the same protocol the arguments are requirements from each use, so
 * each position keeps their union; distinct protocols become an
 * intersection of constraints. */
const TypeNode *merge_protocol_constraints(const TypeNode *a,
                                           const TypeNode *b) {
    if (a->kind == TYPE_NAMED && b->kind == TYPE_NAMED &&
        a->source == b->source && a->name == b->name) {
        const std::size_t count =
            a->args.size() > b->args.size() ? a->args.size()
                                           : b->args.size();
        std::vector<const TypeNode *> args;
        args.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const TypeNode *left =
                i < a->args.size() ? a->args[i] : type_any();
            const TypeNode *right =
                i < b->args.size() ? b->args[i] : type_any();
            args.push_back(minimize_union(
                detail::type_union(left, right)));
        }
        return type_named_generic(a->source.c_str(), a->name.c_str(),
                                  args, a->nullable || b->nullable);
    }
    std::vector<const TypeNode *> members;
    auto append = [&](const TypeNode *type) {
        if (type->kind == TYPE_INTERSECTION) {
            for (const TypeNode *member : type->args)
                members.push_back(member);
        } else {
            members.push_back(type);
        }
    };
    append(a);
    append(b);
    return type_container(TYPE_INTERSECTION, members);
}

/* Combine two constraints.  The result must be accepted by both use
 * sites; when neither type accepts the other we fall back to `any`
 * rather than inventing an intersection the checker cannot consume.
 *
 * A use site's set may be a union (`**` accepts `int | float | byte`).
 * The intersection then distributes over the members: keep every member
 * the other side accepts and minimize the result.  An undecided pair
 * (protocols are open) keeps the whole constraint at `any`. */
const TypeNode *intersect_constraints(const TypeNode *a, const TypeNode *b) {
    if (!a)
        return b;
    if (!b)
        return a;
    /* `any` is the top acceptable set: it imposes no requirement, so the
     * intersection keeps the other side instead of absorbing it. */
    if (a->kind == TYPE_ANY)
        return b;
    if (b->kind == TYPE_ANY)
        return a;
    if (match_type(a, b) == MatchResult::Ok)
        return a;
    if (match_type(b, a) == MatchResult::Ok)
        return b;
    if (a->kind != TYPE_UNION && b->kind != TYPE_UNION) {
        /* Distinct protocols are complementary requirements, not a
         * conflict: keep them as an intersection so every member stays
         * available inside the body and at the call site. */
        if (protocol_constraint_tree(a) && protocol_constraint_tree(b))
            return merge_protocol_constraints(a, b);
        return type_any();
    }

    std::vector<const TypeNode *> results;
    bool unknown = false;
    auto add = [&](const TypeNode *member) {
        std::vector<const TypeNode *> pending;
        pending.push_back(member);
        while (!pending.empty()) {
            const TypeNode *item = pending.back();
            pending.pop_back();
            if (!item)
                continue;
            if (item->kind == TYPE_ANY) {
                unknown = true;
                continue;
            }
            if (item->kind == TYPE_UNION) {
                for (auto it = item->args.rbegin();
                     it != item->args.rend(); ++it)
                    pending.push_back(*it);
                continue;
            }
            bool seen = false;
            for (const TypeNode *existing : results) {
                if (existing == item) {
                    seen = true;
                    break;
                }
            }
            if (!seen)
                results.push_back(item);
        }
    };
    auto intersect_member = [&](const TypeNode *x, const TypeNode *y) {
        if (const TypeNode *common = detail::type_intersect(x, y)) {
            add(common);
            return;
        }
        if (match_type(x, y) == MatchResult::Unknown ||
            match_type(y, x) == MatchResult::Unknown)
            unknown = true;
    };
    auto members_of = [](const TypeNode *type,
                         std::vector<const TypeNode *> &out) {
        if (type && type->kind == TYPE_UNION)
            out.assign(type->args.begin(), type->args.end());
        else
            out.push_back(type);
    };
    std::vector<const TypeNode *> left;
    std::vector<const TypeNode *> right;
    members_of(a, left);
    members_of(b, right);
    for (const TypeNode *x : left)
        for (const TypeNode *y : right)
            intersect_member(x, y);
    if (unknown || results.empty())
        return type_any();
    return minimize_union(type_container(TYPE_UNION, results));
}

const struct protocol_def *visible_protocol(const protocol_oracle &oracle,
                                           const char *source,
                                           const char *name) {
    if (!oracle.find)
        return nullptr;
    /* The registry epoch invalidates cached answers when packages load. */
    struct visibility_cache {
        uint64_t epoch = 0;
        std::unordered_map<std::string, const struct protocol_def *> entries;
    };
    static SKI_THREAD_LOCAL visibility_cache cache;
    const uint64_t epoch = structtype_registry_epoch();
    if (cache.epoch != epoch) {
        cache.epoch = epoch;
        cache.entries.clear();
    }
    std::string key(source ? source : "");
    key.push_back('\x1f');
    key += name ? name : "";
    auto cached = cache.entries.find(key);
    if (cached != cache.entries.end())
        return cached->second;
    const struct protocol_def *found = oracle.find(source, name);
    cache.entries.emplace(std::move(key), found);
    return found;
}

struct iterable_use {
    const struct ast *node = nullptr;
    const TypeNode *element = nullptr;
};

} // namespace

std::unordered_map<std::string, param_constraint> infer_variables(
    const struct ast *root, const std::unordered_set<std::string> &params,
    const protocol_oracle &oracle) {
    std::unordered_map<std::string, param_constraint> out;
    if (!root || params.empty())
        return out;

    struct param_state {
        int uses = 0;
        std::vector<iterable_use> iterable;
        std::vector<const struct ast *> pow_base;
        std::vector<const struct ast *> pow_exponent;
        std::vector<const struct ast *> index;
        std::vector<const struct ast *> mutable_index;
        std::vector<const struct ast *> bit_and;
        std::vector<const struct ast *> bit_or;
        std::vector<const struct ast *> bit_xor;
        std::vector<const struct ast *> shl;
        std::vector<const struct ast *> shr;
        std::vector<const struct ast *> ushr;
        std::vector<const struct ast *> add;
        std::vector<const struct ast *> sub;
        std::vector<const struct ast *> mul;
        std::vector<const struct ast *> div;
        std::vector<const struct ast *> mod;
        std::vector<const struct ast *> neg;
        std::vector<use_site> method;
    };
    std::vector<std::string_view> param_names;
    std::vector<param_state> states;
    param_names.reserve(params.size());
    states.reserve(params.size());
    for (const std::string &param : params) {
        param_names.emplace_back(param);
        states.emplace_back();
    }
    auto state_for = [&](const char *name) -> param_state * {
        if (!name)
            return nullptr;
        const std::string_view view(name);
        for (std::size_t i = 0; i < param_names.size(); ++i) {
            if (param_names[i] == view)
                return &states[i];
        }
        return nullptr;
    };
    std::unordered_set<const struct ast *> write_targets;
    ski::ast_analysis::walk_ast(
        root,
        [&](const struct ast *node) {
            if (node->nodetype == 'N') {
                if (param_state *state = state_for(symref_name(node)))
                    ++state->uses;
            } else if (node->nodetype == 'F') {
                const struct forinloop *loop =
                    (const struct forinloop *)node;
                param_state *state =
                    state_for(symref_name(loop->iterable));
                if (state) {
                    /* The element shape comes from the binding form: plain
                     * name, `(k, v)` destructuring or an explicit pair. */
                    const TypeNode *element = type_any();
                    if (loop->value_name) {
                        element = type_container(
                            TYPE_PAIR, {type_any(), type_any()});
                    } else if (const TypeNode *pattern =
                                   pattern_loop_element(loop)) {
                        element = pattern;
                    }
                    state->iterable.push_back({node, element});
                }
            } else if (node->nodetype == 'C') {
                const struct ufncall *call =
                    (const struct ufncall *)node;
                if (!call->callee)
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (call->callee->nodetype == 'j') {
                    const char *method =
                        string_literal_value(call->callee->r);
                    const char *base = symref_name(call->callee->l);
                    if (method && base && oracle.find_by_method) {
                        param_state *state = state_for(base);
                        if (!state)
                            return ski::ast_analysis::AstWalkAction::Continue;
                        const struct protocol_def *protocol =
                            oracle.find_by_method(method);
                        /* Only std.ops protocols have builtin conformance;
                         * other protocols could reject valid builtin
                         * methods. */
                        if (protocol && protocol->package == "std.ops")
                            state->method.push_back({node, protocol});
                    }
                    return ski::ast_analysis::AstWalkAction::Continue;
                }
                if (call->callee->nodetype != 'V')
                    return ski::ast_analysis::AstWalkAction::Continue;
                const struct value_t *callee =
                    ((const struct val *)call->callee)->val;
                if (!callee || callee->type != T_builtin ||
                    ((const struct builtin_value_t *)callee)->functype !=
                        B_pow_numeric)
                    return ski::ast_analysis::AstWalkAction::Continue;
                std::vector<const struct ast *> pow_args;
                flatten_arg_nodes(call->args, pow_args);
                if (pow_args.size() != 2)
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (param_state *state = state_for(
                        symref_name(pow_args[0])))
                    state->pow_base.push_back(node);
                if (param_state *state = state_for(
                        symref_name(pow_args[1])))
                    state->pow_exponent.push_back(node);
            } else if (node->nodetype == 'G') {
                const struct index_node *index =
                    (const struct index_node *)node;
                if (index->generic_candidate ||
                    index->generic_function_value ||
                    write_targets.count(node))
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (param_state *state = state_for(symref_name(index->l)))
                    state->index.push_back(node);
            } else if (node->nodetype == '=' ||
                       node->nodetype == 'a') {
                const struct ast *target =
                    node->nodetype == '='
                        ? ((const struct symasgn *)node)->target
                        : ((const struct compound_asgn *)node)->target;
                if (!target || target->nodetype != 'G')
                    return ski::ast_analysis::AstWalkAction::Continue;
                const struct index_node *index =
                    (const struct index_node *)target;
                if (index->generic_candidate ||
                    index->generic_function_value)
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (param_state *state = state_for(symref_name(index->l))) {
                    state->mutable_index.push_back(target);
                    write_targets.insert(target);
                }
            } else if (node->nodetype == '&' || node->nodetype == '|' ||
                       node->nodetype == '^' || node->nodetype == 's' ||
                       node->nodetype == 'r' ||
                       node->nodetype == NODE_BINARY_USHR) {
                param_state *state = state_for(symref_name(node->l));
                if (!state)
                    return ski::ast_analysis::AstWalkAction::Continue;
                switch (node->nodetype) {
                    case '&': state->bit_and.push_back(node); break;
                    case '|': state->bit_or.push_back(node); break;
                    case '^': state->bit_xor.push_back(node); break;
                    case 's': state->shl.push_back(node); break;
                    case 'r': state->shr.push_back(node); break;
                    default: state->ushr.push_back(node); break;
                }
            } else if (node->nodetype == '+' || node->nodetype == '-' ||
                       node->nodetype == '*' || node->nodetype == '/' ||
                       node->nodetype == '%') {
                const char *left = symref_name(node->l);
                const char *right = symref_name(node->r);
                param_state *left_state = state_for(left);
                param_state *right_state =
                    right == left ? left_state : state_for(right);
                auto append = [&](std::vector<const struct ast *>
                                      param_state::*member) {
                    if (left_state)
                        (left_state->*member).push_back(node);
                    if (right_state)
                        (right_state->*member).push_back(node);
                };
                switch (node->nodetype) {
                    case '+': append(&param_state::add); break;
                    case '-': append(&param_state::sub); break;
                    case '*': append(&param_state::mul); break;
                    case '/': append(&param_state::div); break;
                    default: append(&param_state::mod); break;
                }
            } else if (node->nodetype == 'M') {
                if (param_state *state = state_for(symref_name(node->l)))
                    state->neg.push_back(node);
            }
            return ski::ast_analysis::AstWalkAction::Continue;
        });

    auto record = [&](const std::string &name, const TypeNode *constraint,
                      const std::vector<use_site> &sites) {
        auto it = out.find(name);
        if (it == out.end()) {
            out[name] = param_constraint{constraint, sites};
            return;
        }
        it->second.type = intersect_constraints(it->second.type, constraint);
        it->second.sites.insert(it->second.sites.end(), sites.begin(),
                                sites.end());
    };
    /* A tracked use only contributes when it explains every use of the
     * parameter and the protocol exists in this program. */
    auto finish = [&](std::vector<const struct ast *> param_state::*member,
                      const char *source, const char *protocol,
                      const std::vector<const TypeNode *> &args) {
        const struct protocol_def *declared = nullptr;
        const TypeNode *constraint = nullptr;
        bool resolved = false;
        for (std::size_t i = 0; i < states.size(); ++i) {
            const std::vector<const struct ast *> &tracked =
                states[i].*member;
            if (tracked.empty())
                continue;
            if (!resolved) {
                declared = visible_protocol(oracle, source, protocol);
                constraint = type_named_generic(source, protocol, args);
                resolved = true;
            }
            if (!declared)
                continue;
            std::vector<use_site> sites;
            sites.reserve(tracked.size());
            for (const struct ast *node : tracked)
                sites.push_back({node, declared});
            record(std::string(param_names[i]), constraint, sites);
        }
    };
    for (std::size_t i = 0; i < states.size(); ++i) {
        const std::vector<iterable_use> &tracked = states[i].iterable;
        if (tracked.empty())
            continue;
        const TypeNode *element = tracked.front().element;
        bool same = true;
        for (const iterable_use &item : tracked) {
            if (item.element != element) {
                same = false;
                break;
            }
        }
        if (!same)
            continue;
        const struct protocol_def *protocol =
            visible_protocol(oracle, "std.traits", "Iterable");
        if (!protocol)
            continue;
        std::vector<use_site> sites;
        sites.reserve(tracked.size());
        for (const iterable_use &item : tracked)
            sites.push_back({item.node, protocol});
        record(std::string(param_names[i]),
               type_named_generic("std.traits", "Iterable", {element}),
               sites);
    }
    finish(&param_state::pow_base, "std.ops", "Pow",
           {type_any(), type_any()});
    finish(&param_state::pow_exponent, "std.ops", "ReversePow",
           {type_any(), type_any()});
    finish(&param_state::index, "std.ops", "Indexable",
           {type_any(), type_any()});
    finish(&param_state::mutable_index, "std.ops", "MutableIndexable",
           {type_any(), type_any(), type_any()});
    finish(&param_state::bit_and, "std.ops", "BitAnd", {type_any(), type_any()});
    finish(&param_state::bit_or, "std.ops", "BitOr", {type_any(), type_any()});
    finish(&param_state::bit_xor, "std.ops", "BitXor",
           {type_any(), type_any()});
    finish(&param_state::shl, "std.ops", "Shl", {type_any(), type_any()});
    finish(&param_state::shr, "std.ops", "Shr", {type_any(), type_any()});
    finish(&param_state::ushr, "std.ops", "Ushr", {type_any(), type_any()});
    /* `param + "literal"` pins the parameter to string or char.  This runs
     * before the generic Add fallback, which is skipped for those params. */
    for (std::size_t i = 0; i < states.size(); ++i) {
        const std::vector<const struct ast *> &tracked = states[i].add;
        if (tracked.empty())
            continue;
        bool string_literal = true;
        std::vector<use_site> sites;
        sites.reserve(tracked.size());
        for (const struct ast *node : tracked) {
            const struct ast *other = nullptr;
            const char *left = symref_name(node->l);
            const char *right = symref_name(node->r);
            if (left && param_names[i] == left)
                other = node->r;
            else if (right && param_names[i] == right)
                other = node->l;
            if (!other || other->nodetype != 'V' ||
                !((const struct val *)other)->val ||
                ((const struct val *)other)->val->type != T_string) {
                string_literal = false;
                break;
            }
            sites.push_back({node, nullptr});
        }
        if (!string_literal)
            continue;
        record(std::string(param_names[i]),
               type_container(
                   TYPE_UNION,
                   {type_builtin(TYPE_STRING), type_builtin(TYPE_CHAR),
                    type_named_generic(
                        "std.ops", "Add",
                        {type_builtin(TYPE_STRING), type_any()})}),
               sites);
        states[i].add.clear();
    }
    finish(&param_state::add, "std.ops", "Add", {type_any(), type_any()});
    finish(&param_state::sub, "std.ops", "Sub", {type_any(), type_any()});
    finish(&param_state::mul, "std.ops", "Mul", {type_any(), type_any()});
    finish(&param_state::div, "std.ops", "Div", {type_any(), type_any()});
    finish(&param_state::mod, "std.ops", "Mod", {type_any(), type_any()});
    finish(&param_state::neg, "std.ops", "Neg", {type_any()});
    for (std::size_t i = 0; i < states.size(); ++i) {
        const std::vector<use_site> &tracked = states[i].method;
        if (tracked.empty())
            continue;
        const struct protocol_def *protocol = tracked.front().protocol;
        bool unique = true;
        for (const use_site &site : tracked) {
            if (site.protocol != protocol) {
                unique = false;
                break;
            }
        }
        if (!unique)
            continue;
        std::vector<const TypeNode *> args(protocol->generic_params.size(),
                                           type_any());
        record(std::string(param_names[i]),
               type_named_generic(protocol->source.c_str(),
                                  protocol->name.c_str(), args),
               tracked);
    }
    return out;
}

std::unordered_map<std::string, param_constraint> infer_parameters(
    struct funcdef *def, const protocol_oracle &oracle) {
    if (!def || !def->ast)
        return {};
    std::unordered_set<std::string> params;
    for (struct symlist *item = def->sl; item; item = item->next) {
        const char *name =
            item->sym && item->sym->name ? item->sym->name : "";
        if (!item->type && !item->variadic && *name &&
            std::strcmp(name, "self") != 0 &&
            !symlist_pattern_ast(item))
            params.insert(name);
    }
    if (params.empty())
        return {};
    std::unordered_set<std::string> declared;
    ski::compiler_analysis::collect_local_declared_names(def->ast,
                                                         declared);
    for (auto it = params.begin(); it != params.end();) {
        if (declared.count(*it))
            it = params.erase(it);
        else
            ++it;
    }
    if (params.empty())
        return {};
    return infer_variables(def->ast, params, oracle);
}

const TypeNode *combine_constraints(const TypeNode *a, const TypeNode *b) {
    return intersect_constraints(a, b);
}

} // namespace param_infer
} // namespace typecheck
} // namespace ski
