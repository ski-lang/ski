#include "eval.h"
#include "diagnostics.h"
#include "dict.h"
#include "eval_context.h"
#include "eval_helpers.h"
#include "fiber.h"
#include "format.h"
#include "package.h"
#include "pattern.h"
#include "cycle.h"
#include "platform.h"
#include "refvalue.h"
#include "repl.h"
#include "string_grow.h"
#include "value_ops.h"

bool power_rejects_negative_target(const struct type_constraint *type,
                                   const char *name,
                                   const struct value_t *value);
#include "runtime_context.h"
#include "scopestack.h"
#include "structeval.h"
#include "structtype.h"
#include "symbol.h"
#include "valuetype.h"
#include "unicode.h"

#include <cstring>
#include <unordered_set>

#include "eval_internal.h"

static struct ast *index_base(struct ast *a) {
    while (a && (a->nodetype == 'G' || a->nodetype == 'j')) a = a->l;
    return a;
}

/*
 * Collect the index expressions of an lvalue chain such as a[i][j].  The base
 * must be a variable; assigning through function calls or literals is not
 * allowed.  `fields` records whether each step used dot access.
 */
static bool collect_index_asts(struct ast *a, std::vector<struct ast *> &out,
                               std::vector<bool> &fields) {
    if (!a) return false;
    if (a->nodetype == 'G' || a->nodetype == 'j') {
        if (!collect_index_asts(a->l, out, fields)) return false;
        out.push_back(a->r);
        fields.push_back(a->nodetype == 'j');
        return true;
    }
    return a->nodetype == 'N';
}

/*
 * Detach a shared payload before mutating it.  The new payload owns fresh
 * wrapper values; nested containers are still shared through their own
 * copy-on-write payloads.
 */
static struct value_t *eval_slice_bounds(const struct ast_lvalue_step &step) {
    struct list_value_t *bounds = newlistval();
    struct ast *parts[3] = {step.start, step.stop, step.step};
    for (int i = 0; i < 3; ++i) {
        struct value_t *item = parts[i] ? eval(parts[i]) : newnull();
        if (!item) {
            freeval((struct value_t *)bounds);
            return NULL;
        }
        bounds->payload->items.push_back(item);
    }
    return (struct value_t *)bounds;
}

struct value_t *assign_index(struct ast *target, struct ast *value_ast,
                             bool exact) {
    std::vector<ast_lvalue_step> steps;
    struct ast *base = NULL;
    if (!ast_decompose_lvalue(target, steps, base) || !base ||
        base->nodetype != 'N' || steps.empty()) {
        yyerror("cannot assign through this expression");
        return NULL;
    }

    /*
     * Evaluate the right-hand side and every index expression before walking
     * the container.  This prevents user code from invalidating pointers into
     * a list/dict vector while we are assigning.
     */
    struct value_t *val = eval(value_ast);
    if (!val) return NULL;
    if (steps.size() == 1 && steps[0].kind != AST_LVALUE_SLICE) {
        struct value_t *idx = eval(steps[0].expr);
        if (!idx) {
            freeval(val);
            return NULL;
        }
        const char *base_name = ((struct symref *)base)->name;
        return assign_single_index_symbol(
            lookupsym(base_name), base_name, idx,
            steps[0].kind == AST_LVALUE_FIELD, false, val, true, exact);
    }

    std::vector<struct value_t *> indices;
    std::vector<bool> fields;
    std::vector<bool> slices;
    indices.reserve(steps.size());
    fields.reserve(steps.size());
    slices.reserve(steps.size());
    for (const ast_lvalue_step &step : steps) {
        struct value_t *idx = NULL;
        if (step.kind == AST_LVALUE_SLICE)
            idx = eval_slice_bounds(step);
        else
            idx = eval(step.expr);
        if (!idx) {
            freeval(val);
            free_args(indices);
            return NULL;
        }
        indices.push_back(idx);
        fields.push_back(step.kind == AST_LVALUE_FIELD);
        slices.push_back(step.kind == AST_LVALUE_SLICE);
    }

    struct symbol *s = lookupsym(((struct symref *)base)->name);
    if (!s || !s->val) {
        yyerror("symbol not found %s", ((struct symref *)base)->name);
        freeval(val);
        free_args(indices);
        return NULL;
    }
    return assign_index_symbol(s, ((struct symref *)base)->name, indices,
                               fields, slices, val);
}

struct value_t *assign_ref_target(struct ast *target,
                                  struct ast *value_ast) {
    if (!target || target->nodetype != NODE_REF_TARGET) {
        yyerror("cannot assign to this expression");
        return NULL;
    }
    struct value_t *base = eval(target->l);
    struct value_t *value = value_ast ? eval(value_ast) : NULL;
    if (!base || !value) {
        freeval(base);
        freeval(value);
        return NULL;
    }
    if (!ref_replace_target(base, value)) {
        freeval(base);
        freeval(value);
        return NULL;
    }
    struct value_t *result = dupval(value);
    freeval(base);
    freeval(value);
    return result;
}

struct value_t *increment_index(struct ast *target, int delta,
                                       bool prefix) {
    std::vector<struct ast *> index_asts;
    std::vector<bool> fields;
    if (!collect_index_asts(target, index_asts, fields)) {
        yyerror("cannot assign through this expression");
        return NULL;
    }
    struct ast *base = index_base(target);
    if (!base || base->nodetype != 'N') {
        yyerror("cannot assign through this expression");
        return NULL;
    }
    if (index_asts.size() == 1) {
        struct value_t *idx = eval(index_asts[0]);
        if (!idx) return NULL;
        const char *base_name = ((struct symref *)base)->name;
        return increment_single_index_symbol(
            lookupsym(base_name), base_name, delta, prefix, idx, fields[0]);
    }

    std::vector<struct value_t *> indices;
    for (size_t i = 0; i < index_asts.size(); ++i) {
        struct value_t *idx = eval(index_asts[i]);
        if (!idx) {
            free_args(indices);
            return NULL;
        }
        indices.push_back(idx);
    }

    struct symbol *s = lookupsym(((struct symref *)base)->name);
    if (!s || !s->val) {
        yyerror("symbol not found %s", ((struct symref *)base)->name);
        free_args(indices);
        return NULL;
    }
    return increment_index_symbol(s, ((struct symref *)base)->name, delta,
                                  prefix, indices, fields);
}

struct value_t *compound_name(struct symref *ref, int op,
                                     struct ast *value_ast) {
    struct symbol *s = lookupsym(ref->name);
    if (!s) {
        yyerror("symbol not found %s", ref->name);
        return NULL;
    }
    if (s->is_const) {
        yyerror("cannot assign to constant %s", ref->name);
        return NULL;
    }
    struct value_t *rhs = eval(value_ast);
    if (!rhs) return NULL;
    if (op == 'P' && power_rejects_negative_target(&s->type, s->name, rhs)) {
        freeval(rhs);
        return NULL;
    }
    struct value_t *old = dupval(s->val);
    struct value_t *value = apply_compound_value(op, old, rhs);
    freeval(old);
    freeval(rhs);
    if (!value) return NULL;
    if (s->type.kind == TYPE_ANY) {
        value = coerce_store_unconstrained(value, s->val);
        if (!value) return NULL;
    } else {
        value = coerce_store_value(&s->type, s->val, value);
        if (!value) return NULL;
        if (!type_constraint_matches(&s->type, value)) {
            yyerror("variable %s expects %s, got %s", s->name,
                    type_constraint_name(&s->type), typename_of(value));
            freeval(value);
            return NULL;
        }
    }
    freeval(s->val);
    s->val = value;
    return dupval(value);
}

struct value_t *compound_index(struct ast *target, int op,
                                      struct ast *value_ast) {
    std::vector<struct ast *> index_asts;
    std::vector<bool> fields;
    if (!collect_index_asts(target, index_asts, fields)) {
        yyerror("cannot assign through this expression");
        return NULL;
    }
    struct ast *base = index_base(target);
    if (!base || base->nodetype != 'N') {
        yyerror("cannot assign through this expression");
        return NULL;
    }

    struct value_t *rhs = eval(value_ast);
    if (!rhs) return NULL;
    if (index_asts.size() == 1) {
        struct value_t *idx = eval(index_asts[0]);
        if (!idx) {
            freeval(rhs);
            return NULL;
        }
        const char *base_name = ((struct symref *)base)->name;
        return compound_single_index_symbol(
            lookupsym(base_name), base_name, op, idx, fields[0], rhs, nullptr);
    }

    std::vector<struct value_t *> indices;
    for (size_t i = 0; i < index_asts.size(); ++i) {
        struct value_t *idx = eval(index_asts[i]);
        if (!idx) {
            freeval(rhs);
            free_args(indices);
            return NULL;
        }
        indices.push_back(idx);
    }

    struct symbol *s = lookupsym(((struct symref *)base)->name);
    if (!s || !s->val) {
        yyerror("symbol not found %s", ((struct symref *)base)->name);
        freeval(rhs);
        free_args(indices);
        return NULL;
    }
    return compound_index_symbol(s, ((struct symref *)base)->name, op,
                                 indices, fields, rhs, nullptr);
}

static bool is_read_only(const struct ast *a) {
    if (!a) return true;
    switch (a->nodetype) {
        case 'V':
        case 'N':
            return true;
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '&':
        case '|':
        case '^':
        case 'A':
        case 'Q':
        case 's':
        case 'r':
        case NODE_BINARY_USHR:
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case 'M':
        case '!':
        case '~':
        case 'b':
        case 'G':
        case 'j':
            return is_read_only(a->l) && is_read_only(a->r);
        default:
            return false;
    }
}

/*
 * Read one indexing step without copying the container.  For lists and
 * dictionaries `next` points into the container and stays borrowed; for
 * strings a new one-character string is returned and must be freed.
 */
static bool index_read_step(struct value_t *container, struct value_t *index,
                            struct value_t **next, bool *next_owned) {
    *next = NULL;
    *next_owned = false;

    if (container->type == T_list) {
        if (index->type != T_int) {
            yyerror("list index must be an integer, got %s",
                    typename_of(index));
            return false;
        }
        long long i = ((struct int_value_t *)index)->value;
        const long long original = i;
        struct list_value_t *lv = (struct list_value_t *)container;
        if (i < 0)
            i += (long long)lv->payload->items.size();
        if (i < 0 || (unsigned long long)i >= lv->payload->items.size()) {
            yyerror("list index %lld out of range", original);
            return false;
        }
        *next = lv->payload->items[(size_t)i];
        return true;
    }

    if (container->type == T_string) {
        if (index->type != T_int) {
            yyerror("string index must be an integer, got %s",
                    typename_of(index));
            return false;
        }
        long long i = ((struct int_value_t *)index)->value;
        const long long original = i;
        struct string_value_t *text = (struct string_value_t *)container;
        size_t len = string_length(text);
        if (i < 0)
            i += (long long)len;
        if (i < 0 || (unsigned long long)i >= len) {
            yyerror("string index %lld out of range", original);
            return false;
        }
        unsigned int codepoint = 0;
        if (!string_codepoint_at(text, (size_t)i, codepoint))
            return false;
        *next = newcharval(codepoint);
        *next_owned = true;
        return true;
    }

    if (container->type == T_bytes) {
        if (index->type != T_int) {
            yyerror("bytes index must be an integer, got %s",
                    typename_of(index));
            return false;
        }
        long long i = ((struct int_value_t *)index)->value;
        const long long original = i;
        const std::string &data = ((struct bytes_value_t *)container)->value.read();
        if (i < 0)
            i += (long long)data.size();
        if (i < 0 || (unsigned long long)i >= data.size()) {
            yyerror("bytes index %lld out of range", original);
            return false;
        }
        *next = newbyteval((unsigned char)data[(size_t)i]);
        *next_owned = true;
        return true;
    }

    if (container->type == T_dict) {
        struct dict_value_t *dv = (struct dict_value_t *)container;
        if (!dict_key_allowed(index)) {
            yyerror("%s, got %s", dict_key_error(), typename_of(index));
            return false;
        }
        int found = dict_find_index(dv, index);
        if (found >= 0) {
            *next = dv->payload->items[(size_t)found].second;
            return true;
        }
        yyerror("key not found");
        return false;
    }

    if (container->type == T_userdata) {
        if (is_weak_value(container)) {
            value_t *strong = ref_upgrade(container);
            if (strong && strong->type != T_null &&
                ref_generic_target(strong)) {
                bool ok = index_read_step(strong, index, next, next_owned);
                freeval(strong);
                if (ok && !*next_owned) {
                    *next = dupval(*next);
                    *next_owned = true;
                }
                return ok;
            }
            freeval(strong);
        }
        if (value_t *target = ref_generic_target(container)) {
            bool ok = index_read_step(target, index, next, next_owned);
            /* `target` lives in the ref object; keep the result alive if the
             * ref itself is an owned temporary. */
            if (ok && !*next_owned) {
                *next = dupval(*next);
                *next_owned = true;
            }
            return ok;
        }
    }

    yyerror("cannot index %s", typename_of(container));
    return false;
}

/*
 * Fast read path for expressions rooted at a variable, e.g. a[i] or a[i][j].
 * It borrows the variable's container instead of duplicating the whole value.
 * Only used when every index expression is side-effect free, so evaluating
 * the indices cannot invalidate the borrowed container.
 */
bool read_index_chain(struct ast *a, struct value_t *&out) {
    std::vector<struct ast *> index_asts;
    std::vector<bool> fields;
    if (!collect_index_asts(a, index_asts, fields))
        return false;
    /* Dot access has its own validation; use the slow path for it. */
    for (bool field : fields)
        if (field)
            return false;
    for (struct ast *idx : index_asts) {
        if (!is_read_only(idx))
            return false;
    }

    struct ast *base = index_base(a);
    struct symbol *sym = lookupsym(((struct symref *)base)->name);
    if (!sym || !sym->val) {
        yyerror("symbol not found %s", ((struct symref *)base)->name);
        out = NULL;
        return true;
    }

    struct value_t *container = sym->val;
    bool container_owned = false;
    bool container_readonly = value_is_readonly(container);

    for (size_t k = 0; k < index_asts.size(); ++k) {
        if (container->type == T_struct ||
            (container->type == T_userdata &&
             !ref_generic_target(container))) {
            if (container_owned) freeval(container);
            return false;
        }
        struct value_t *idx = eval(index_asts[k]);
        if (!idx) {
            if (container_owned) freeval(container);
            out = NULL;
            return true;
        }

        struct value_t *next = NULL;
        bool next_owned = false;
        bool ok = index_read_step(container, idx, &next, &next_owned);
        freeval(idx);
        if (!ok) {
            if (container_owned) freeval(container);
            out = NULL;
            return true;
        }

        const bool next_readonly =
            container_readonly || value_is_readonly(container);
        if (k + 1 == index_asts.size()) {
            out = next_owned ? next : dupval(next);
            if (next_readonly)
                value_mark_readonly(out);
            else if (out->type != T_userdata)
                value_set_readonly(out, false);
            if (container_owned) freeval(container);
            return true;
        }

        /*
         * A borrowed child of an owned string cannot occur in the current
         * type system, but duplicate defensively if it ever does.
         */
        if (container_owned && !next_owned) {
            next = dupval(next);
            next_owned = true;
        }
        if (next_owned && next_readonly)
            value_mark_readonly(next);
        if (container_owned) freeval(container);
        container = next;
        container_owned = next_owned;
        container_readonly = next_readonly;
    }

    out = NULL;
    return true;
}

struct value_t *assign_name(struct symref *ref, struct ast *value_ast,
                            bool exact) {
    struct symbol *s = lookupsym(ref->name);
    if (!s) {
        yyerror("symbol not found %s", ref->name);
        return NULL;
    }
    if (s->is_const) {
        yyerror("cannot assign to constant %s", ref->name);
        return NULL;
    }
    struct value_t *v = eval(value_ast);
    if (!v) return NULL;
    if (v->type == T_return || v->type == T_break ||
        v->type == T_continue)
        return v;
    if (exact) {
        v = coerce_store_exact(v);
        if (!v)
            return NULL;
    } else if (s->type.kind == TYPE_ANY) {
        v = coerce_store_unconstrained(v, s->val);
        if (!v)
            return NULL;
    } else {
        v = coerce_store_value(&s->type, s->val, v);
        if (!v)
            return NULL;
        if (!type_constraint_matches(&s->type, v)) {
            yyerror("variable %s expects %s, got %s", s->name,
                    type_constraint_name(&s->type), typename_of(v));
            freeval(v);
            return NULL;
        }
    }
    freeval(s->val);
    s->val = v;
    return dupval(v);
}

value_t *string_append_name(struct symref *ref, struct ast *literal) {
    struct symbol *s = lookupsym(ref->name);
    if (!s) {
        yyerror("symbol not found %s", ref->name);
        return NULL;
    }
    if (s->is_const) {
        yyerror("cannot assign to constant %s", ref->name);
        return NULL;
    }
    value_t *rhs = eval(literal);
    if (!rhs)
        return NULL;
    if (s->val && s->val->type == T_string &&
        (rhs->type == T_string || rhs->type == T_char)) {
        string_append_in_place(s->val, rhs);
        freeval(rhs);
        return dupval(s->val);
    }
    value_t *left = dupval(s->val);
    value_t *result = apply_binary_value('+', left, rhs);
    freeval(left);
    freeval(rhs);
    if (!result)
        return NULL;
    if (!type_constraint_matches(&s->type, result)) {
        yyerror("variable %s expects %s, got %s", s->name,
                type_constraint_name(&s->type), typename_of(result));
        freeval(result);
        return NULL;
    }
    freeval(s->val);
    s->val = result;
    return dupval(result);
}

struct value_t *increment_name(struct symref *ref, int delta,
                                      bool prefix) {
    struct symbol *s = lookupsym(ref->name);
    if (!s) {
        yyerror("symbol not found %s", ref->name);
        return NULL;
    }
    return increment_symbol_direct(s, delta, prefix);
}
