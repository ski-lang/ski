#include "typecheck_types.h"

#include "diagnostics.h"
#include "structtype.h"
#include "static_type.h"

#include <unordered_set>

namespace ski {
namespace typecheck {
namespace detail {

namespace {

bool key_method_matches(const type_def *def, const char *name, int nparams,
                        enum type_constraint_kind result_kind) {
    ski::intrusive_ptr<function_def> method = structtype_method(def, name);
    if (!method || !method->code)
        return false;
    const function_code *code = method->code.get();
    if (code->variadic || code->nparams != nparams || !code->ret_type)
        return false;
    const TypeNode *result = type_from_constraint(code->ret_type.get());
    return result && result->kind == result_kind && !result->nullable;
}

struct KeyContractState {
    std::unordered_set<const type_def *> active;
};

KeyContract key_contract_inner(const TypeNode *type,
                               KeyContractState &state);

KeyContract key_contract_named(const TypeNode *type,
                               KeyContractState &state) {
    structtype_lookup_result lookup;
    if (!lookup_named_type(type, lookup))
        return KeyContract::Unknown;
    if (lookup.kind == STRUCTTYPE_LOOKUP_PROTOCOL)
        return KeyContract::Unknown;
    const type_def *def = lookup.kind == STRUCTTYPE_LOOKUP_STRUCT
                              ? static_cast<const type_def *>(lookup.structure)
                              : static_cast<const type_def *>(lookup.enumeration);
    if (!def)
        return KeyContract::Unknown;

    ski::intrusive_ptr<function_def> hash = structtype_method(def, "dict_hash");
    if (hash) {
        if (!key_method_matches(def, "dict_hash", 1, TYPE_INT))
            return KeyContract::No;
        ski::intrusive_ptr<function_def> eq = structtype_method(def, "key_eq");
        if (eq && !key_method_matches(def, "key_eq", 2, TYPE_BOOL))
            return KeyContract::No;
        return KeyContract::Yes;
    }

    if (!state.active.insert(def).second)
        return KeyContract::No;

    KeyContract result = KeyContract::Yes;
    auto inspect_fields = [&](const std::vector<field_def> &fields) {
        for (const field_def &field : fields) {
            KeyContract field_contract =
                key_contract_inner(type_from_constraint(&field.type), state);
            if (field_contract == KeyContract::No) {
                result = KeyContract::No;
                return;
            }
            if (field_contract == KeyContract::Unknown)
                result = KeyContract::Unknown;
        }
    };

    if (lookup.kind == STRUCTTYPE_LOOKUP_STRUCT) {
        inspect_fields(lookup.structure->fields);
    } else {
        for (const variant_def &variant : lookup.enumeration->variants)
            inspect_fields(variant.fields);
    }

    state.active.erase(def);
    return result;
}

KeyContract key_contract_inner(const TypeNode *type,
                               KeyContractState &state) {
    if (!type || type->kind == TYPE_ANY || type->kind == TYPE_VAR)
        return KeyContract::Unknown;

    switch (type->kind) {
        case TYPE_ANY:
        case TYPE_VAR:
            return KeyContract::Unknown;

        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_NUMBER:
        case TYPE_BOOL:
        case TYPE_STRING:
        case TYPE_CHAR:
        case TYPE_BYTE:
        case TYPE_BYTES:
        case TYPE_NULL:
            return KeyContract::Yes;

        case TYPE_TUPLE:
        case TYPE_PAIR: {
            KeyContract result = KeyContract::Yes;
            for (const TypeNode *arg : type->args) {
                KeyContract item = key_contract_inner(arg, state);
                if (item == KeyContract::No)
                    return KeyContract::No;
                if (item == KeyContract::Unknown)
                    result = KeyContract::Unknown;
            }
            return result;
        }

        case TYPE_UNION: {
            KeyContract result = KeyContract::Yes;
            for (const TypeNode *arg : type->args) {
                KeyContract item = key_contract_inner(arg, state);
                if (item == KeyContract::No)
                    return KeyContract::No;
                if (item == KeyContract::Unknown)
                    result = KeyContract::Unknown;
            }
            return result;
        }

        case TYPE_INTERSECTION: {
            bool all_no = true;
            for (const TypeNode *arg : type->args) {
                KeyContract item = key_contract_inner(arg, state);
                if (item == KeyContract::Yes)
                    return KeyContract::Yes;
                if (item != KeyContract::No)
                    all_no = false;
            }
            return all_no ? KeyContract::No : KeyContract::Unknown;
        }

        case TYPE_NAMED:
            return key_contract_named(type, state);

        case TYPE_REF: {
            /* Strong refs index as their target value, so the target decides
             * keyability.  Weak handles may be expired and stay rejected. */
            const TypeNode *inner = type_element(type, 0);
            if (!inner || inner->kind == TYPE_ANY)
                return KeyContract::Unknown;
            return key_contract_inner(inner, state);
        }

        case TYPE_LIST:
        case TYPE_DICT:
        case TYPE_SET:
        case TYPE_DEQUE:
        case TYPE_HEAP:
        case TYPE_WEAK:
        case TYPE_RESULT:
        case TYPE_ERROR:
        case TYPE_FUNCTION:
        case TYPE_BUILTIN:
        case TYPE_CALLABLE:
        case TYPE_USERDATA:
        case TYPE_TASK:
        case TYPE_GENERATOR:
        case TYPE_TCP_SOCKET:
        case TYPE_TCP_LISTENER:
        case TYPE_UDP_SOCKET:
        case TYPE_WEBSOCKET:
        case TYPE_SOCKET:
        case TYPE_LISTENER:
        case TYPE_STREAM:
        case TYPE_WORKER_POOL:
        case TYPE_WORKER_JOB:
        case TYPE_THREAD:
        case TYPE_THREAD_MESSAGE:
        case TYPE_THREAD_ENDPOINT:
        case TYPE_THREAD_POOL:
        case TYPE_THREAD_FUTURE:
        case TYPE_ENDPOINT:
        case TYPE_JOB:
        case TYPE_PROCESS:
        case TYPE_PROCESS_IO:
        case TYPE_PROCESS_PIPE:
        case TYPE_PROCESS_HANDLE:
        case TYPE_FILE:
        case TYPE_FS_WATCHER:
        case TYPE_TENSOR:
        case TYPE_SHARED:
        case TYPE_LOCKED:
        case TYPE_LOCKED_GUARD:
        case TYPE_VOID:
        case TYPE_INVALID:
            return KeyContract::No;
    }
    return KeyContract::Unknown;
}

} // namespace

KeyContract key_contract(const TypeNode *type) {
    KeyContractState state;
    return key_contract_inner(type, state);
}

} // namespace detail
} // namespace typecheck
} // namespace ski
