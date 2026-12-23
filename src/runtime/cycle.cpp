#include "cycle.h"

#include "structtype.h"

const void *value_payload(const struct value_t *v) {
    if (!v)
        return NULL;
    switch (v->type) {
        case T_list:
            return ((const struct list_value_t *)v)->payload.get();
        case T_dict:
            return ((const struct dict_value_t *)v)->payload.get();
        case T_struct:
            return ((const struct struct_value_t *)v)->payload.get();
        case T_enum:
            return ((const struct enum_value_t *)v)->payload.get();
        case T_deque:
            return ((const struct deque_value_t *)v)->payload.get();
        case T_heap:
            return ((const struct heap_value_t *)v)->payload.get();
        case T_set:
            return ((const struct set_value_t *)v)->payload.get();
        default:
            return NULL;
    }
}

void for_each_value_child_raw(const struct value_t *v,
                              value_child_visit_fn fn, void *ctx) {
    if (!v)
        return;
    switch (v->type) {
        case T_list: {
            const struct list_value_t *list =
                (const struct list_value_t *)v;
            for (struct value_t *item : list->payload->items)
                fn(ctx, item);
            break;
        }
        case T_dict: {
            const struct dict_value_t *dict =
                (const struct dict_value_t *)v;
            for (const auto &entry : dict->payload->items) {
                fn(ctx, entry.first);
                fn(ctx, entry.second);
            }
            break;
        }
        case T_struct: {
            const struct struct_value_t *sv =
                (const struct struct_value_t *)v;
            for (struct value_t *field : sv->payload->fields)
                fn(ctx, field);
            break;
        }
        case T_enum: {
            const struct enum_value_t *ev = (const struct enum_value_t *)v;
            for (struct value_t *field : ev->payload->fields)
                fn(ctx, field);
            break;
        }
        case T_deque: {
            const struct deque_value_t *dv = (const struct deque_value_t *)v;
            for (std::shared_ptr<deque_node> node = dv->payload->front; node;
                 node = node->next)
                fn(ctx, node->value);
            for (std::shared_ptr<deque_node> node = dv->payload->back; node;
                 node = node->next)
                fn(ctx, node->value);
            break;
        }
        case T_heap: {
            const struct heap_value_t *hv = (const struct heap_value_t *)v;
            fn(ctx, hv->payload->less);
            std::vector<const heap_node *> pending;
            if (hv->payload->root)
                pending.push_back(hv->payload->root.get());
            while (!pending.empty()) {
                const heap_node *node = pending.back();
                pending.pop_back();
                fn(ctx, node->value);
                if (node->left)
                    pending.push_back(node->left.get());
                if (node->right)
                    pending.push_back(node->right.get());
            }
            break;
        }
        case T_set: {
            const struct set_value_t *sv = (const struct set_value_t *)v;
            std::vector<const set_node *> pending;
            if (sv->payload->root)
                pending.push_back(sv->payload->root.get());
            while (!pending.empty()) {
                const set_node *node = pending.back();
                pending.pop_back();
                for (const value_t *key : node->bucket->keys)
                    fn(ctx, key);
                if (node->left)
                    pending.push_back(node->left.get());
                if (node->right)
                    pending.push_back(node->right.get());
            }
            if (sv->payload->order) {
                for (std::shared_ptr<deque_node> node =
                         sv->payload->order->front;
                     node; node = node->next)
                    fn(ctx, node->value);
                for (std::shared_ptr<deque_node> node =
                         sv->payload->order->back;
                     node; node = node->next)
                    fn(ctx, node->value);
            }
            break;
        }
        case T_result: {
            const struct result_value_t *rv =
                (const struct result_value_t *)v;
            fn(ctx, rv->value);
            fn(ctx, rv->error);
            break;
        }
        case T_userdata: {
            const struct userdata_value_t *u =
                (const struct userdata_value_t *)v;
            if (u->meta && u->meta->for_each_child && u->data)
                u->meta->for_each_child(
                    u->data.get(), [&](const struct value_t *child) {
                        fn(ctx, child);
                    });
            break;
        }
        case T_native: {
            const struct native_function_value *native =
                (const struct native_function_value *)v;
            for (const struct value_t *child : native->children)
                fn(ctx, child);
            break;
        }
        case T_method: {
            const struct method_value_t *method =
                (const struct method_value_t *)v;
            if (method->receiver)
                fn(ctx, method->receiver);
            break;
        }
        case T_builtin: {
            const struct builtin_value_t *builtin =
                (const struct builtin_value_t *)v;
            if (builtin->receiver)
                fn(ctx, builtin->receiver);
            break;
        }
        default:
            break;
    }
}

namespace {

void visit_std_function(void *ctx, const struct value_t *child) {
    (*static_cast<const std::function<void(const struct value_t *)> *>(ctx))(
        child);
}

} // namespace

void for_each_value_child(
    const struct value_t *v,
    const std::function<void(const struct value_t *)> &fn) {
    for_each_value_child_raw(
        v, visit_std_function,
        const_cast<std::function<void(const struct value_t *)> *>(&fn));
}

bool value_reaches(const struct value_t *v, const void *target,
                   std::unordered_set<const void *> &visited) {
    if (!v)
        return false;
    const void *payload = value_payload(v);
    if (payload) {
        if (payload == target)
            return true;
        if (!visited.insert(payload).second)
            return false;
    }

    bool found = false;
    for_each_value_child(v, [&](const struct value_t *child) {
        if (!found && value_reaches(child, target, visited))
            found = true;
    });
    return found;
}

namespace {

struct reach_visited {
    static constexpr std::size_t kInline = 16;
    const void *inline_items[kInline];
    std::size_t inline_count = 0;
    std::unordered_set<const void *> overflow;

    bool insert(const void *item) {
        if (overflow.empty()) {
            for (std::size_t i = 0; i < inline_count; ++i)
                if (inline_items[i] == item)
                    return false;
            if (inline_count < kInline) {
                inline_items[inline_count++] = item;
                return true;
            }
            overflow.reserve(kInline * 2);
            for (std::size_t i = 0; i < inline_count; ++i)
                overflow.insert(inline_items[i]);
        }
        return overflow.insert(item).second;
    }
};

bool value_reaches_fast(const struct value_t *v, const void *target,
                        reach_visited &visited) {
    if (!v)
        return false;
    const void *payload = value_payload(v);
    if (payload) {
        if (payload == target)
            return true;
        if (!visited.insert(payload))
            return false;
    }
    bool found = false;
    for_each_value_child(v, [&](const struct value_t *child) {
        if (!found && value_reaches_fast(child, target, visited))
            found = true;
    });
    return found;
}

} // namespace

bool value_reaches_single(const struct value_t *v, const void *target) {
    if (!target)
        return false;
    reach_visited visited;
    return value_reaches_fast(v, target, visited);
}

bool value_reaches_any(const struct value_t *v,
                       const std::vector<const void *> &targets) {
    for (const void *target : targets) {
        if (!target)
            continue;
        if (value_reaches_single(v, target))
            return true;
    }
    return false;
}
