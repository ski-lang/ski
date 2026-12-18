#include "vm_helpers.h"

#include "eval_context.h"
#include "vm_eval.h"
#include "vm_host.h"

#include <cstring>
#include <utility>

namespace ski {
namespace vm {

int pattern_dict_string_key_index(const dict_value_t *dict,
                                  const char *key) {
    if (!dict || !dict->payload || !key)
        return -1;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *item_key = dict->payload->items[i].first;
        if (item_key && item_key->type == T_string &&
            std::strcmp(((struct string_value_t *)item_key)->value, key) == 0)
            return static_cast<int>(i);
    }
    return -1;
}

bool pattern_fields_have_key(
    const std::vector<ski::bc::PatternFieldDesc> &fields,
    const char *key) {
    for (const auto &field : fields) {
        if (!field.rest && field.key == key)
            return true;
    }
    return false;
}

void pop_scopes_to(std::size_t mark) {
    eval_context &context = active_eval_context();
    while (context.scopes.restore_stack.size() > mark)
        ski_vm_eval_popscope();
}

void free_stack(std::vector<value_t *> &stack) {
    for (value_t *value : stack)
        freeval(value);
    stack.clear();
}

value_t *fiber_launch_host(
    value_t *callee, std::vector<value_t *> args, bool observed,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args) {
    if (!ski_vm_host().fn_fiber_launch_value) {
        for (value_t *arg : args)
            freeval(arg);
        yyerror("launch is not available");
        return NULL;
    }
    return ski_vm_host().fn_fiber_launch_value(callee, std::move(args),
                                                 observed,
                                                 std::move(type_args));
}

} // namespace vm
} // namespace ski
