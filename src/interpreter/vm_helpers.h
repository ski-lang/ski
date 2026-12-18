#ifndef SKI_VM_HELPERS_H
#define SKI_VM_HELPERS_H

#include "bytecode.h"
#include "valuetype.h"
#include "vm_state.h"

#include <cstddef>
#include <vector>

struct dict_value_t;

namespace ski {
namespace vm {

int pattern_dict_string_key_index(const dict_value_t *dict,
                                  const char *key);
bool pattern_fields_have_key(
    const std::vector<ski::bc::PatternFieldDesc> &fields,
    const char *key);
void pop_scopes_to(std::size_t mark);
void free_stack(std::vector<value_t *> &stack);
value_t *fiber_launch_host(
    value_t *callee, std::vector<value_t *> args, bool observed,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args =
        {});

struct vm_unwind {
    UnwindKind kind;
    value_t *value;
};

} // namespace vm
} // namespace ski

#endif
