#ifndef SKI_VM_HOST_CALLS_H
#define SKI_VM_HOST_CALLS_H

/*
 * Redirect executor calls to the installed host table.  This header is only
 * included by vm.cpp so vm_bridge.cpp can still take the address of the real
 * implementations while installing them.
 */

#define bind_pattern_value (ski_vm_host().fn_bind_pattern_value)
#define free_pattern_bindings (ski_vm_host().fn_free_pattern_bindings)

#define build_struct_value (ski_vm_host().fn_build_struct_value)
#define build_enum_value (ski_vm_host().fn_build_enum_value)
#define build_struct_value_fields \
    (ski_vm_host().fn_build_struct_value_fields)
#define build_enum_value_fields (ski_vm_host().fn_build_enum_value_fields)
#define declare_struct_meta (ski_vm_host().fn_declare_struct_meta)
#define declare_enum_meta (ski_vm_host().fn_declare_enum_meta)
#define declare_protocol_meta (ski_vm_host().fn_declare_protocol_meta)
#define declare_impl_meta (ski_vm_host().fn_declare_impl_meta)

#define fiber_await_task (ski_vm_host().fn_fiber_await_task)
#define fiber_is_generator (ski_vm_host().fn_fiber_is_generator)
#define fiber_yield_value (ski_vm_host().fn_fiber_yield_value)
#define generator_next_value (ski_vm_host().fn_generator_next_value)
#define get_generator_value (ski_vm_host().fn_get_generator_value)
#define get_task_value (ski_vm_host().fn_get_task_value)

#define package_build_namespace (ski_vm_host().fn_package_build_namespace)
#define package_import (ski_vm_host().fn_package_import)
#define package_is_loading (ski_vm_host().fn_package_is_loading)
#define package_publish (ski_vm_host().fn_package_publish)


#define ski_vm_call_value_args (ski_vm_host().fn_ski_vm_call_value_args)
#define ski_vm_call_value_args_raw \
    (ski_vm_host().fn_ski_vm_call_value_args_raw)
#define ski_vm_prepare_function_body \
    (ski_vm_host().fn_ski_vm_prepare_function_body)
#define ski_vm_try_jit_call (ski_vm_host().fn_ski_vm_try_jit_call)
#define ski_vm_jit_invoke (ski_vm_host().fn_ski_vm_jit_invoke)

#endif
