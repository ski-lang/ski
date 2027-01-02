#!/usr/bin/env python3
"""Golden/smoke tests for the Ski interpreter.

The individual feature groups live in tests/cases/ and share tests/harness.py.
"""

import os

import harness

from cases import (
    api_contracts,
    array_api,
    assertions,
    auth,
    build,
    cache,
    collections,
    config,
    db,
    decorators,
    diagnostics,
    embed,
    ffi_real,
    fmt,
    get,
    http_api,
    include_files,
    inference_accuracy,
    io_scripts,
    key_semantics,
    language_core,
    lint,
    logging,
    lsp,
    macros,
    match_types,
    math_pow,
    meta,
    modules,
    net,
    paths,
    qualified_types,
    route,
    runtime,
    script_eval,
    server_api,
    stdlib_builtins,
    tensor,
    tensor_i16,
    task_errors,
    task_methods,
    test_framework,
    tuple_semantics,
    typecheck,
    web,
)

MODULES = [
    api_contracts,
    array_api,
    assertions,
    auth,
    build,
    cache,
    config,
    db,
    language_core,
    math_pow,
    match_types,
    meta,
    modules,
    decorators,
    task_methods,
    collections,
    key_semantics,
    paths,
    qualified_types,
    route,
    runtime,
    script_eval,
    diagnostics,
    embed,
    task_errors,
    net,
    http_api,
    server_api,
    stdlib_builtins,
    tensor,
    tensor_i16,
    ffi_real,
    fmt,
    get,
    include_files,
    inference_accuracy,
    io_scripts,
    lint,
    logging,
    lsp,
    macros,
    test_framework,
    tuple_semantics,
    typecheck,
    web,
]


SKIP_MODULES = {
    item.strip()
    for item in os.environ.get("SKI_TEST_SKIP_MODULES", "").split(",")
    if item.strip()
}

ONLY_MODULES = {
    item.strip()
    for item in os.environ.get("SKI_TEST_ONLY_MODULES", "").split(",")
    if item.strip()
}


def main():
    for module in MODULES:
        name = module.__name__.rsplit(".", 1)[-1]
        if name in SKIP_MODULES:
            continue
        if ONLY_MODULES and name not in ONLY_MODULES:
            continue
        module.run_cases()
    print(f"all tests passed for {harness.BIN}")


if __name__ == "__main__":
    main()
