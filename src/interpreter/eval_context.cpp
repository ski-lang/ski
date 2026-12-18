#include "eval_context.h"

#include "gc_roots.h"
#include "refvalue.h"
#include "structtype.h"
#include "valuetype.h"

#include <algorithm>
#include <memory>

namespace {

eval_context &default_context() {
    static thread_local eval_context context;
    return context;
}

thread_local eval_context *current_context = NULL;

void visit_eval_context_roots(void *ctx, gc_mark_fn mark,
                              void *mark_ctx) {
    eval_context *context = static_cast<eval_context *>(ctx);
    if (context && context->control_value)
        mark(mark_ctx, context->control_value);
    if (context && context->eval_statement_result)
        mark(mark_ctx, context->eval_statement_result);
}

} // namespace

eval_context::eval_context() {
    gc_root_mark = gc_roots_push_visitor(
        scopes, this, &visit_eval_context_roots);
}

eval_context::~eval_context() {
    gc_roots_pop(scopes, gc_root_mark);
    if (control_value) {
        freeval(control_value);
        control_value = NULL;
    }
    if (eval_statement_result) {
        freeval(eval_statement_result);
        eval_statement_result = NULL;
    }
    donescope(scopes);
}

eval_context &active_eval_context() {
    if (!current_context)
        set_active_eval_context(&default_context());
    return *current_context;
}

void set_active_eval_context(eval_context *context) {
    current_context = context ? context : &default_context();
    set_active_scope_context(&current_context->scopes);
}

namespace {

/* Generic arguments of a receiver's interned instance, in declaration
 * order.  A ref receiver contributes its target's instance. */
void fill_receiver_bindings(type_env_frame &frame,
                            const struct value_t *receiver) {
    if (!receiver)
        return;
    std::unique_ptr<struct value_t, decltype(&freeval)> target(nullptr,
                                                              freeval);
    if (is_ref_value(receiver)) {
        target.reset(ref_iteration_target(
            const_cast<struct value_t *>(receiver)));
        if (!target)
            return;
        receiver = target.get();
    }
    const struct type_instance *instance = nullptr;
    const struct type_def *def = nullptr;
    if (receiver->type == T_struct) {
        const struct struct_value_t *sv =
            (const struct struct_value_t *)receiver;
        instance = sv->instance;
        def = sv->def;
    } else if (receiver->type == T_enum) {
        const struct enum_value_t *ev =
            (const struct enum_value_t *)receiver;
        instance = ev->instance;
        def = ev->def;
    }
    if (!instance || !def)
        return;
    const std::size_t count =
        std::min(def->generic_params.size(), instance->args.size());
    frame.bindings.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!instance->args[i])
            continue;
        frame.bindings.push_back(
            {def->generic_params[i], instance->args[i]});
    }
}

} // namespace

void type_env_push(
    const struct value_t *receiver, const struct function_code *code,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *explicit_args) {
    type_env_frame frame;
    fill_receiver_bindings(frame, receiver);
    if (code && explicit_args) {
        const std::size_t count =
            std::min(code->generic_params.size(), explicit_args->size());
        for (std::size_t i = 0; i < count; ++i) {
            const std::shared_ptr<const struct type_constraint> &arg =
                (*explicit_args)[i];
            if (!arg)
                continue;
            /* Explicit arguments are appended after the receiver's, so a
             * same-named method parameter shadows the struct parameter. */
            frame.bindings.push_back({code->generic_params[i], arg});
        }
    }
    active_eval_context().type_envs.push_back(std::move(frame));
}

void type_env_pop() {
    auto &envs = active_eval_context().type_envs;
    if (!envs.empty())
        envs.pop_back();
}

std::size_t type_env_depth() {
    return active_eval_context().type_envs.size();
}

void type_env_truncate(std::size_t depth) {
    auto &envs = active_eval_context().type_envs;
    if (envs.size() > depth)
        envs.resize(depth);
}

std::shared_ptr<const struct type_constraint> type_env_lookup(
    const char *name) {
    if (!name)
        return nullptr;
    const auto &envs = active_eval_context().type_envs;
    if (envs.empty())
        return nullptr;
    const type_env_frame &frame = envs.back();
    for (auto it = frame.bindings.rbegin(); it != frame.bindings.rend(); ++it) {
        if (it->name == name)
            return it->type;
    }
    return nullptr;
}
