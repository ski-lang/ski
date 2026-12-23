#ifndef SKI_VM_HOST_H
#define SKI_VM_HOST_H

#include "fiber.h"
#include "package.h"
#include "pattern.h"
#include "structeval.h"
#include "vm_eval.h"
#include "vm_internal.h"

/*
 * Host services used by the bytecode executor.  vm.cpp must not link against
 * the AST evaluator, fiber runtime, package loader or struct metadata layer;
 * the interpreter installs the real implementations into this table before
 * executing bytecode.
 */
struct vm_host {
    decltype(&bind_pattern_value) fn_bind_pattern_value = nullptr;
    decltype(&free_pattern_bindings) fn_free_pattern_bindings = nullptr;

    decltype(&resolve_qualified_literal_type) fn_resolve_qualified_literal_type =
        nullptr;

    decltype(&build_struct_value) fn_build_struct_value = nullptr;
    decltype(&build_enum_value) fn_build_enum_value = nullptr;
    decltype(&build_struct_value_fields) fn_build_struct_value_fields =
        nullptr;
    decltype(&build_enum_value_fields) fn_build_enum_value_fields = nullptr;
    decltype(&declare_struct_meta) fn_declare_struct_meta = nullptr;
    decltype(&declare_enum_meta) fn_declare_enum_meta = nullptr;
    decltype(&declare_protocol_meta) fn_declare_protocol_meta = nullptr;
    decltype(&declare_impl_meta) fn_declare_impl_meta = nullptr;

    decltype(&fiber_await_task) fn_fiber_await_task = nullptr;
    decltype(&fiber_launch_value) fn_fiber_launch_value = nullptr;
    decltype(&fiber_is_generator) fn_fiber_is_generator = nullptr;
    decltype(&fiber_yield_value) fn_fiber_yield_value = nullptr;
    decltype(&generator_next_value) fn_generator_next_value = nullptr;
    decltype(&get_generator_value) fn_get_generator_value = nullptr;
    decltype(&get_task_value) fn_get_task_value = nullptr;

    decltype(&package_build_namespace) fn_package_build_namespace = nullptr;
    decltype(&package_import) fn_package_import = nullptr;
    /* Optional native-code provider hook; null in a plain VM link. */
    struct value_t *(*fn_try_native_call)(
        struct value_t *, struct value_t *const *, std::size_t,
        const std::vector<std::shared_ptr<const struct type_constraint>> *,
        bool &, bool) = nullptr;
    decltype(&package_is_loading) fn_package_is_loading = nullptr;
    decltype(&package_publish) fn_package_publish = nullptr;


    decltype(&ski_vm_call_value_args) fn_ski_vm_call_value_args = nullptr;
    decltype(&ski_vm_call_value_args_typed)
        fn_ski_vm_call_value_args_typed = nullptr;
    decltype(&ski_vm_call_value_args_raw)
        fn_ski_vm_call_value_args_raw = nullptr;
    decltype(&ski_vm_call_value_args_raw_typed)
        fn_ski_vm_call_value_args_raw_typed = nullptr;
    decltype(&ski_vm_prepare_function_body)
        fn_ski_vm_prepare_function_body = nullptr;

    /*
     * Optional JIT hooks.  They stay null when SKI_ENABLE_JIT is off.
     * try_jit_call borrows the callee and takes ownership of the args when it
     * returns true; jit_invoke always consumes the callee and args.
     */
    bool (*fn_ski_vm_try_jit_call)(
        struct value_t *, struct value_t **, uint32_t, struct value_t **,
        const std::vector<std::shared_ptr<const struct type_constraint>> *,
        uint64_t) = nullptr;
    struct value_t *(*fn_ski_vm_jit_invoke)(struct value_t *,
                                              struct value_t **,
                                              uint32_t) = nullptr;
};

/* Returns the process-wide host table.  Fields are null until installed. */
vm_host &ski_vm_host();

#endif
