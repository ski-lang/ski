#include "eval_context.h"

#include "gc_roots.h"
#include "refvalue.h"
#include "structtype.h"
#include "valuetype.h"

#include <algorithm>
#include <cstring>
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

/* Frame identities only need to be unique on one thread: per-frame caches
 * keyed by them are thread-local too. */
thread_local std::uint64_t g_type_env_next_id = 1;

void bind_instance_args(std::vector<type_env_binding> &bindings,
                        const struct type_instance *instance,
                        const struct type_def *def) {
    if (!instance || !def)
        return;
    const std::size_t count =
        std::min(def->generic_params.size(), instance->args.size());
    bindings.reserve(bindings.size() + count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!instance->args[i])
            continue;
        bindings.push_back(
            {def->generic_params[i].c_str(), instance->args[i]});
    }
}

/* Generic arguments of a receiver's interned instance, in declaration
 * order.  A ref receiver contributes its target's instance, or the instance
 * kept on the handle once the target is gone. */
void fill_receiver_bindings(std::vector<type_env_binding> &bindings,
                            const struct value_t *receiver) {
    if (!receiver)
        return;
    std::unique_ptr<struct value_t, decltype(&freeval)> target(nullptr,
                                                              freeval);
    if (is_ref_value(receiver)) {
        target.reset(ref_iteration_target(
            const_cast<struct value_t *>(receiver)));
        if (target)
            receiver = target.get();
    } else if (is_weak_value(receiver)) {
        std::unique_ptr<struct value_t, decltype(&freeval)> strong(
            ref_upgrade(const_cast<struct value_t *>(receiver)), freeval);
        if (strong && is_ref_value(strong.get())) {
            target.reset(ref_iteration_target(strong.get()));
            if (target)
                receiver = target.get();
        }
    }
    if (receiver->type == T_struct) {
        const struct struct_value_t *sv =
            (const struct struct_value_t *)receiver;
        bind_instance_args(bindings, sv->instance, sv->def);
        return;
    }
    if (receiver->type == T_enum) {
        const struct enum_value_t *ev =
            (const struct enum_value_t *)receiver;
        bind_instance_args(bindings, ev->instance, ev->def);
        return;
    }
    /* The target is gone (or not a struct): the handle still knows the
     * instantiation it was created with. */
    const struct type_instance *instance = ref_value_instance(receiver);
    if (instance)
        bind_instance_args(bindings, instance, instance->def);
}

} // namespace

bool type_env_push(
    const struct value_t *receiver, const struct function_code *code,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *explicit_args) {
    eval_context &context = active_eval_context();
    const std::size_t mark = context.type_env_bindings.size();
    /* An outer frame must stay isolated even when this call binds nothing. */
    const bool need_barrier = !context.type_envs.empty();
    fill_receiver_bindings(context.type_env_bindings, receiver);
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
            context.type_env_bindings.push_back(
                {code->generic_params[i].c_str(), arg});
        }
    }
    if (context.type_env_bindings.size() == mark && !need_barrier)
        return false;
    context.type_envs.push_back({mark, g_type_env_next_id++});
    return true;
}

void type_env_pop() {
    eval_context &context = active_eval_context();
    if (context.type_envs.empty())
        return;
    const std::size_t mark = context.type_envs.back().mark;
    context.type_envs.pop_back();
    if (context.type_env_bindings.size() > mark)
        context.type_env_bindings.resize(mark);
}

std::size_t type_env_depth() {
    return active_eval_context().type_envs.size();
}

std::uint64_t type_env_frame_id() {
    const eval_context &context = active_eval_context();
    return context.type_envs.empty() ? 0 : context.type_envs.back().id;
}

void type_env_restore(eval_context &context, std::size_t depth) {
    if (context.type_envs.size() <= depth)
        return;
    const std::size_t mark = context.type_envs[depth].mark;
    context.type_envs.resize(depth);
    if (context.type_env_bindings.size() > mark)
        context.type_env_bindings.resize(mark);
}

void type_env_truncate(std::size_t depth) {
    type_env_restore(active_eval_context(), depth);
}

std::shared_ptr<const struct type_constraint> type_env_lookup(
    const char *name) {
    if (!name)
        return nullptr;
    const eval_context &context = active_eval_context();
    if (context.type_envs.empty())
        return nullptr;
    const std::size_t mark = context.type_envs.back().mark;
    for (std::size_t i = context.type_env_bindings.size(); i > mark; --i) {
        const type_env_binding &binding = context.type_env_bindings[i - 1];
        if (binding.name && std::strcmp(binding.name, name) == 0)
            return binding.type;
    }
    return nullptr;
}
