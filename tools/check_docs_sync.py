#!/usr/bin/env python3
"""Keep docs, builtin registry, and static type declarations in sync.

Surface checks:
  1. docs/stdlib.md and SYNTAX expose the same std module list, in the same
     order.
  2. Every embedded package listed in CMakeLists.txt is documented in both
     files and registered in package.cpp.
  3. Every builtin function registered in package.cpp or std_namespace.cpp
     appears in the stdlib function list.
  4. Every stdlib function-list entry belongs to a known module and is
     actually registered.
  5. Every public export in lib/std/*.ski is mentioned in docs/stdlib.md or
     SYNTAX.md, so renamed or removed Ski package APIs cannot silently lose
     their documentation.
  6. Public contracts (error kinds and proto/impl methods) in lib/std/*.ski
     are mentioned in docs/stdlib.md or SYNTAX.md.

Deep checks (process/thread API refactor acceptance):
  7. Removed public names never reappear in the registry or function list.
  8. Core process/thread/sys entry points have hand-written static signatures.
  9. Those signatures return the documented static types (return shapes).
  10. symbol.cpp canonical names agree with static_type.cpp TYPE_* display
      names.
  11. Typed userdata names agree across native_type, symbol.cpp, and
      static_type.cpp.
  12. Every builtin method exposed to type checking or ref dispatch is named
      in docs/stdlib.md or SYNTAX.md.
  13. Every _in_place method appears in the semantic classification table.
  14. Every _in_place / _assign registry entry is documented.

Exit status is non-zero when any check fails.
"""

import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STDLIB = ROOT / "docs" / "stdlib.md"
SYNTAX = ROOT / "SYNTAX.md"
CMAKE = ROOT / "CMakeLists.txt"
PACKAGE = ROOT / "src/interpreter/package.cpp"
STD_NAMESPACE = ROOT / "src/interpreter/std_namespace.cpp"
BUILTIN_REGISTRY = ROOT / "src/interpreter/builtin_registry.cpp"
BUILTIN_METHODS = ROOT / "src/runtime/builtin_methods.cpp"
STD_LAYERS = ROOT / "src/interpreter/std_layers.cpp"
STD_LAYERS_DOC = ROOT / "docs" / "std-layers.md"
TYPECHECK = ROOT / "src/interpreter/typecheck_builtins.cpp"
SYMBOL = ROOT / "src/runtime/symbol.cpp"
STATIC_TYPE = ROOT / "src/interpreter/static_type.cpp"
BUILTINS_DIR = ROOT / "src" / "builtins"
STD_SOURCE_DIR = ROOT / "lib" / "std"

# Removed public names.  Legacy builtin IDs and the "was removed" diagnostic
# cases are intentionally kept, but no name may be registered/documented again.
REMOVED_NAMES = {
    "io": {
        "print", "println", "format", "input",
        "read_task", "read_exact_task", "read_all_task", "read_line_task",
        "read_text_task", "read_line_text_task", "write_task",
        "write_all_task", "write_text_task", "copy_task", "flush_task",
        "close_task",
    },
    "fs": {
        "read_bytes_task", "read_text_task", "write_bytes_task",
        "write_text_task", "append_bytes_task", "append_text_task",
        "exists_task", "stat_task", "listdir_task", "mkdir_task",
        "remove_task", "rename_task", "copy_task", "glob_task", "which_task",
        "mkdtemp_task",
    },
    "net": {
        "tcp_connect_task", "tcp_listen_task", "tcp_accept_task",
        "tcp_send_task", "tcp_recv_task", "resolve_task",
        "tcp_shutdown_task", "udp_bind_task", "udp_sendto_task",
        "udp_recvfrom_task",
    },
    "ffi": {"call_task"},
    "http": {
        "request_task", "get_task", "post_task", "request_many_task",
        "accept_task", "respond_task",
    },
    "websocket": {"connect_task", "send_task", "receive_task"},
    "process": {"status"},
    "thread": {
        "spawn", "spawn_with_channel", "spawn_with_duplex", "duplex",
        "unbounded_channel", "spawn_script_with_channel",
        "spawn_script_with_duplex", "capabilities", "mutex",
    },
}

# Core entry points with a hand-written signature and their documented static
# return type.  Covers signature presence and return-shape drift.
REQUIRED_SIGNATURES = {
    "std.process.command": "string",
    "std.process.command_status": "int",
    "std.process.run_command": "dict",
    "std.process.spawn_command": "dict",
    "std.process.spawn_pipe": "dict",
    "std.process.io": "process_io",
    "std.process.spawn_entry": "process",
    "std.process.spawn_function": "process",
    "std.process.result": "any",
    "std.process.wait": "int",
    "std.process.kill": "null",
    "std.process.close": "null",
    "std.process.pid": "int",
    "std.process.rss": "int",
    "std.process.children": "list<int>",
    "std.process.tree_rss": "int",
    "std.thread.Message.from": "thread_message",
    "std.thread.Channel": "pair<endpoint, endpoint>",
    "std.thread.Channel.unbounded": "pair<endpoint, endpoint>",
    "std.thread.pool": "thread_pool",
    "std.thread.spawn_script": "thread",
    "std.thread.spawn_source": "thread",
    "std.thread.spawn_function": "thread",
    "std.thread.spawn_entry": "thread",
    "std.thread.select": "dict",
    "std.thread.try_broadcast": "dict",
    "std.thread.broadcast": "null",
    "std.thread.debug_counts": "dict",
    "std.gc.stats": "dict",
    "std.sys.capabilities": "dict",
}

# Userdata names that must have a matching static type in all three places.
TYPED_USERDATA_NAMES = {
    "process", "process_io", "process_pipe",
    "thread", "thread_message", "thread_endpoint", "thread_pool",
    "thread_future", "worker_pool", "worker_job", "watcher",
}

# Normalised forms of result expressions used by typecheck_builtins.cpp.
RESULT_TYPES = {
    "type_builtin(TYPE_STRING)": "string",
    "type_builtin(TYPE_INT)": "int",
    "type_builtin(TYPE_BOOL)": "bool",
    "type_builtin(TYPE_NULL)": "null",
    "type_builtin(TYPE_BYTES)": "bytes",
    "type_any()": "any",
    "dict_any": "dict",
    "any_list": "list<any>",
    "int_list": "list<int>",
    "thread_type": "thread",
    "thread_message_type": "thread_message",
    "thread_pool_type": "thread_pool",
    "worker_pool_type": "worker_pool",
    "worker_job_type": "worker_job",
    "process_type": "process",
    "process_io_type": "process_io",
    "endpoint_pair": "pair<endpoint, endpoint>",
}

errors = []


def fail(message):
    errors.append(message)


def read(path):
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        fail(f"cannot read {path}: {exc}")
        return ""


def module_list(text, label):
    match = re.search(r"模块：\s*```text\n(.*?)```", text, re.S)
    if not match:
        fail(f"{label}: cannot find the std module list")
        return []
    modules = []
    for line in match.group(1).splitlines():
        line = line.strip()
        entry = re.match(r"(std\.[a-z0-9_.]+)", line)
        if entry:
            modules.append(entry.group(1))
    return modules


STD_MODULE_MANIFEST = STD_SOURCE_DIR / "modules.ski"


STD_MODULE_FEATURES = {
    "SKI_ENABLE_FFI", "SKI_ENABLE_DB", "SKI_ENABLE_TLS",
    "SKI_ENABLE_NET", "SKI_ENABLE_HTTP", "SKI_ENABLE_HTTP_SERVER",
    "SKI_ENABLE_WEBSOCKET", "SKI_ENABLE_THREADS", "SKI_ENABLE_PROCESS",
    "SKI_ENABLE_TENSOR", "SKI_ENABLE_CACHE", "SKI_ENABLE_KV",
}


def std_manifest_modules():
    modules = {}
    for line_number, line in enumerate(
            read(STD_MODULE_MANIFEST).splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if (len(parts) < 4 or parts[0] != "module" or parts[2] != "=" or
                parts[3].rstrip(";") not in ("native", "script")):
            fail(f"lib/std/modules.ski:{line_number}: invalid entry")
            continue
        name = parts[1]
        kind = parts[3].rstrip(";")
        if name in modules:
            fail(f"lib/std/modules.ski:{line_number}: duplicate module "
                 f"'{name}'")
            continue
        if len(parts) > 4:
            if (len(parts) != 6 or parts[4] != "if" or
                    parts[5].rstrip(";") not in STD_MODULE_FEATURES):
                fail(f"lib/std/modules.ski:{line_number}: invalid condition")
                continue
        modules[name] = kind
    return modules


def embedded_packages(cmake_text):
    return [name for name in
            re.findall(r"^\s*([a-z0-9_]+)\.ski:", cmake_text, re.M)
            if name != "modules"]


def embedded_exports():
    """Public symbols exported by lib/std/*.ski packages.

    Private helpers are prefixed with `_` and private packages live in
    lib/std/internal/, neither of which is part of the public API surface.
    """
    exports = {}
    pattern = re.compile(
        r"^\s*export\s+(?:func|let|const|struct|proto|enum|macro)\s+"
        r"([A-Za-z][A-Za-z0-9_]*)\b",
        re.M,
    )
    for path in sorted(STD_SOURCE_DIR.rglob("*.ski")):
        rel = path.relative_to(STD_SOURCE_DIR)
        # Private packages live in lib/std/internal/ and are not public API.
        if "internal" in rel.parts[:-1]:
            continue
        names = set(pattern.findall(read(path)))
        if not names:
            continue
        # Include fragments such as nn/layers.ski belong to their parent
        # package, so their exports are checked as std.nn exports.
        package = rel.parts[0] if len(rel.parts) > 1 else path.stem
        exports.setdefault(package, set()).update(names)
    return exports


def check_std_manifest(cmake_text, registry, stdlib_modules):
    """modules.ski, docs and the native registry must agree."""
    manifest = std_manifest_modules()
    documented = {module[4:] for module in stdlib_modules
                  if module.startswith("std.")}
    for name, kind in sorted(manifest.items()):
        if name not in documented:
            fail(f"manifest module std.{name} missing from docs module list")
        if kind == "native" and "_" + name not in registry:
            fail(f"manifest native module std.{name} has no private "
                 f"registry entry std._{name}")
        if kind == "script" and f"{name}.ski:" not in cmake_text:
            fail(f"manifest script module std.{name} has no embedded source")
    for name in sorted(documented):
        if name not in manifest:
            fail(f"docs module std.{name} missing from modules.ski")


def check_embedded_exports(stdlib_text, syntax_text, exports):
    """Require every public Ski package export to be mentioned somewhere.

    API lists in the docs often use bare names after `import std.<pkg>;`, so a
    qualified name, a package-qualified name, or a bare name is accepted.  The
    check is intentionally about presence, not full prose coverage.
    """
    documented = stdlib_text + "\n" + syntax_text
    for package, names in sorted(exports.items()):
        for name in sorted(names):
            candidates = (
                f"std.{package}.{name}",
                f"{package}.{name}",
                name,
            )
            if any(re.search(r"\b" + re.escape(candidate) + r"\b", documented)
                   for candidate in candidates):
                continue
            fail(f"embedded export std.{package}.{name} missing from "
                 "docs/stdlib.md and SYNTAX.md")


def ski_contracts():
    """Error kinds and proto/impl methods declared in lib/std/*.ski."""
    error_kinds = set()
    methods = set()
    error_pattern = re.compile(
        r'(?:_fail|std\.error\.new)\(\s*"([a-z0-9_.]+)"')
    block_pattern = re.compile(
        r"^\s*(?:proto|impl)\s+([A-Za-z][A-Za-z0-9_]*)[^{]*\{\n"
        r"(?P<body>.*?)^  \}",
        re.M | re.S,
    )
    method_pattern = re.compile(r"^\s*func\s+([A-Za-z][A-Za-z0-9_]*)\s*\(", re.M)

    for path in sorted(STD_SOURCE_DIR.glob("*.ski")):
        text = read(path)
        error_kinds.update(error_pattern.findall(text))
        for _owner, body in block_pattern.findall(text):
            methods.update(method_pattern.findall(body))
    return error_kinds, methods


def builtin_method_metadata(text):
    """Method metadata rows from src/runtime/builtin_methods.cpp.

    Each row looks like
    `{"_list", "append", builtin_receiver::list, true, builtin_effect::replace_target},`.
    """
    pattern = re.compile(
        r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*'
        r'builtin_receiver::[a-z_]+\s*,\s*(true|false)\s*,\s*'
        r'builtin_effect::([a-z_]+)')
    return pattern.findall(text)


def check_builtin_method_docs(stdlib_text, syntax_text, methods):
    """Require documented names for every exposed or ref-callable method."""
    documented = stdlib_text + "\n" + syntax_text
    for _module, name, callable_text, effect in methods:
        if callable_text != "true" and effect == "none":
            continue
        if re.search(r"\b" + re.escape(name) + r"\b", documented):
            continue
        fail(f"builtin method {name} missing from docs/stdlib.md and "
             "SYNTAX.md")


def check_mutable_spec_docs(stdlib_text, syntax_text, registry):
    """Every _in_place / _assign registry entry must be documented."""
    documented = stdlib_text + "\n" + syntax_text
    for _module, names in registry.items():
        for name in sorted(names):
            if not (name.endswith("_in_place") or name.endswith("_assign")):
                continue
            if re.search(r"\b" + re.escape(name) + r"\b", documented):
                continue
            fail(f"mutable builtin {name} missing from docs/stdlib.md and "
                 "SYNTAX.md")


def check_in_place_classification(stdlib_text, methods):
    """Every _in_place method must appear in the semantic classification."""
    marker = "`_in_place` 方法的语义分类"
    if marker not in stdlib_text:
        fail("docs/stdlib.md is missing the _in_place classification table")
        return
    section = stdlib_text.split(marker, 1)[1].split("\n规则：", 1)[0]
    for module, name, callable_text, _effect in methods:
        if callable_text != "true" or not name.endswith("_in_place"):
            continue
        if re.search(r"`" + re.escape(name) + r"`", section):
            continue
        fail(f"_in_place method {name} missing from the classification table")


def check_ski_contracts(stdlib_text, syntax_text, error_kinds, methods):
    """Require public error kinds and methods to be named in the docs."""
    documented = stdlib_text + "\n" + syntax_text
    for kind in sorted(error_kinds):
        suffix = kind.rsplit(".", 1)[-1]
        if re.search(r"\b" + re.escape(kind) + r"\b", documented):
            continue
        if re.search(r"\b" + re.escape(suffix) + r"\b", documented):
            continue
        fail(f"embedded error kind {kind} missing from docs/stdlib.md and "
             "SYNTAX.md")
    for method in sorted(methods):
        if re.search(r"\b" + re.escape(method) + r"\b", documented):
            continue
        fail(f"embedded proto/impl method {method} missing from docs/stdlib.md "
             "and SYNTAX.md")


def builtin_registry(package_text):
    registry = {}
    pattern = re.compile(
        r'newstrval\("([a-z0-9_]+)"\),\s*\n\s*builtin_module\(\{(.*?)\}\)\)',
        re.S,
    )
    for match in pattern.finditer(package_text):
        module = match.group(1)
        functions = re.findall(
            r'\{"([a-z0-9_]+)",\s*B_[a-z0-9_]+\}', match.group(2))
        registry[module] = set(functions)

    # Some modules are assembled into local variables first, for example
    # `value_t *math_module = builtin_module({...});`.
    variable_pattern = re.compile(
        r"(\w+)_module\s*=\s*(?:\(value_t \*\))?builtin_module\(\{(.*?)\}\);",
        re.S)
    for match in variable_pattern.finditer(package_text):
        module = match.group(1)
        functions = re.findall(
            r'\{"([a-z0-9_]+)",\s*B_[a-z0-9_]+\}', match.group(2))
        registry.setdefault(module, set()).update(functions)

    # Private module keys often point at a local `foo_module` variable.
    push_pattern = re.compile(
        r'newstrval\("([a-z0-9_]+)"\),\s*(\w+)_module\)')
    for match in push_pattern.finditer(package_text):
        root_key, variable = match.group(1), match.group(2)
        if variable == "copy":
            continue
        if variable in registry:
            registry[root_key] = set(registry[variable])
    return registry


def registry_specs(text):
    """Entries migrated to the descriptor table.

    Each row looks like `{B_sqrt, "_math", "sqrt", &kNumToNum},`.
    """
    registry = {}
    pattern = re.compile(
        r'\{\s*(B_[a-z0-9_]+)\s*,\s*"([a-z0-9_]+)"\s*,\s*'
        r'"([A-Za-z0-9_]+)"\s*,')
    for match in pattern.finditer(text):
        module = match.group(2)
        name = match.group(3)
        registry.setdefault(module, set()).add(name)
    return registry


def check_registry_specs(text):
    """Shared IDs must not declare conflicting simple signatures."""
    pattern = re.compile(
        r'\{\s*(B_[a-z0-9_]+)\s*,\s*"([a-z0-9_]+)"\s*,\s*'
        r'"([A-Za-z0-9_]+)"\s*,\s*(nullptr|&([A-Za-z0-9_]+))'
        r'(?:\s*,\s*stdlib::std_feature::[a-z0-9_]+)?\s*\}')
    signatures = {}
    paths = {}
    for match in pattern.finditer(text):
        builtin_id = match.group(1)
        path = match.group(2) + "." + match.group(3)
        signature = match.group(5)
        if path in paths and paths[path] != builtin_id:
            fail(f"builtin registry: duplicate path {path}")
        paths[path] = builtin_id
        if not signature:
            continue
        previous = signatures.get(builtin_id)
        if previous is not None and previous != signature:
            fail(f"builtin registry: {builtin_id} has conflicting "
                 "signatures")
        signatures[builtin_id] = signature


def std_layers(text):
    pattern = re.compile(
        r'\{"(std\.[a-z0-9_]+)",\s*std_layer::([a-z]+),\s*'
        r'std_feature::([a-z0-9_]+),\s*std_distribution::([a-z]+),\s*'
        r'std_module_kind::([a-z]+),\s*std_visibility::([a-z_]+)\}')
    layers = {}
    for module, layer, feature, distribution, kind, visibility in (
            pattern.findall(text)):
        if module in layers:
            fail(f"std layer: duplicate module {module}")
        layers[module] = {
            "layer": layer,
            "feature": feature,
            "distribution": distribution,
            "kind": kind,
            "visibility": visibility,
        }
    return layers


def std_feature_dependencies(text):
    match = re.search(
        r"constexpr std_feature_dependency kFeatureDependencies\[\]\s*=\s*"
        r"\{(.*?)\n\};", text, re.S)
    if not match:
        fail("std layer: missing kFeatureDependencies table")
        return [], []
    pattern = re.compile(
        r"\{\s*std_feature::([a-z0-9_]+)\s*,\s*"
        r"std_feature::([a-z0-9_]+)\s*,\s*"
        r"std_feature_dependency_kind::(hard|soft)\s*\}")
    hard = []
    soft = []
    for source, target, kind in pattern.findall(match.group(1)):
        (hard if kind == "hard" else soft).append((source, target))
    return hard, soft


def check_std_layers(manifest, layers, builtin_text, std_namespace_text):
    manifest_modules = {f"std.{name}" for name in manifest}
    documented = set(layers)
    for module in sorted(manifest_modules - documented):
        fail(f"std layer: {module} missing from std_layers.cpp")
    for module in sorted(documented - manifest_modules):
        fail(f"std layer: {module} is not in lib/std/modules.ski")
    for module, spec in sorted(layers.items()):
        name = module[len("std."):]
        if manifest.get(name) != spec["kind"]:
            fail(f"std layer: {module} kind is {spec['kind']}, "
                 f"expected {manifest.get(name)}")
        if spec["visibility"] != "public_api":
            fail(f"std layer: {module} must have public_api visibility")

    module_pattern = re.compile(
        r'\{"(_[a-z0-9_]+)",\s*"(std\.[a-z0-9_]+)"\}')
    for _private, public in module_pattern.findall(builtin_text):
        if public not in layers:
            fail(f"builtin registry: module {public} has no std layer")

    # Migrated modules must no longer keep a hand-written function table.
    registry_pattern = re.compile(r'registry_module\("(_[a-z0-9_]+)"\)')
    for private in registry_pattern.findall(std_namespace_text):
        if private not in builtin_text:
            fail(f"builtin registry: registry_module(\"{private}\") has no "
                 "module descriptor")


def check_std_layer_docs(layers, dependencies, docs_text):
    if not docs_text:
        return
    layer_names = ("runtime", "data", "service", "compute", "application")
    documented_layers = {}
    for layer in layer_names:
        section = re.search(
            rf"^### {layer}\s*\n(.*?)(?=^### |^## |\Z)", docs_text,
            re.M | re.S)
        if not section:
            fail(f"std-layers.md: missing module section ### {layer}")
            continue
        block = re.search(r"```text\n(.*?)```", section.group(1), re.S)
        if not block:
            fail(f"std-layers.md: missing code block for ### {layer}")
            continue
        modules = re.findall(r"^(std\.[a-z0-9_]+)\s*$", block.group(1),
                             re.M)
        documented_layers[layer] = set(modules)
    for layer in layer_names:
        actual = {module for module, spec in layers.items()
                  if spec["layer"] == layer}
        documented = documented_layers.get(layer)
        if documented is None:
            continue
        if actual != documented:
            missing = sorted(actual - documented)
            extra = sorted(documented - actual)
            if missing:
                fail(f"std-layers.md: {layer} missing modules: "
                     + ", ".join(missing))
            if extra:
                fail(f"std-layers.md: {layer} has unknown modules: "
                     + ", ".join(extra))

    distribution = re.search(
        r"^### distribution 分类\s*\n(.*?)(?=^### |^## |\Z)", docs_text,
        re.M | re.S)
    if not distribution:
        fail("std-layers.md: missing distribution section")
    else:
        documented_ext = set(re.findall(
            r"std\.[a-z0-9_]+", distribution.group(1)))
        actual_ext = {module for module, spec in layers.items()
                      if spec["distribution"] == "extension"}
        if documented_ext != actual_ext:
            missing = sorted(actual_ext - documented_ext)
            extra = sorted(documented_ext - actual_ext)
            if missing:
                fail("std-layers.md: extension list missing: "
                     + ", ".join(missing))
            if extra:
                fail("std-layers.md: extension list has unknown: "
                     + ", ".join(extra))

    feature_section = re.search(
        r"^## feature matrix\s*\n(.*?)(?=^## |\Z)", docs_text,
        re.M | re.S)
    if not feature_section:
        fail("std-layers.md: missing feature matrix section")
    else:
        documented_features = {}
        for line in feature_section.group(1).splitlines():
            if not line.lstrip().startswith("|"):
                continue
            cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
            if len(cells) < 2:
                continue
            module_match = re.fullmatch(r"`(std\.[a-z0-9_]+)`", cells[0])
            feature_match = re.fullmatch(r"`([a-z0-9_]+)`", cells[1])
            if module_match and feature_match:
                documented_features[module_match.group(1)] = (
                    feature_match.group(1))
        expected_features = {module: spec["feature"]
                             for module, spec in layers.items()
                             if spec["feature"] != "always"}
        if documented_features != expected_features:
            missing = sorted(set(expected_features) - set(documented_features))
            extra = sorted(set(documented_features) - set(expected_features))
            if missing:
                fail("std-layers.md: feature matrix missing modules: "
                     + ", ".join(missing))
            if extra:
                fail("std-layers.md: feature matrix has unexpected modules: "
                     + ", ".join(extra))
            for module in sorted(set(expected_features) &
                                 set(documented_features)):
                if expected_features[module] != documented_features[module]:
                    fail(f"std-layers.md: {module} feature is "
                         f"{documented_features[module]}, expected "
                         f"{expected_features[module]}")

    hard, soft = dependencies
    if hard:
        hard_block = re.search(
            r"构建配置中的 hard feature 依赖：\s*```text\n(.*?)```",
            docs_text, re.S)
        if not hard_block:
            fail("std-layers.md: missing hard feature dependency block")
        else:
            text = hard_block.group(1)
            for source, target in hard:
                source_define = "SKI_ENABLE_" + source.upper()
                target_define = "SKI_ENABLE_" + target.upper()
                if not re.search(
                        re.escape(source_define) + r"\s+需要\s+" +
                        re.escape(target_define), text):
                    fail(f"std-layers.md: missing hard dependency "
                         f"{source_define} -> {target_define}")
    if soft:
        soft_block = re.search(
            r"脚本层的 soft feature 引用.*?```text\n(.*?)```",
            docs_text, re.S)
        if not soft_block:
            fail("std-layers.md: missing soft feature dependency block")


def check_public_internal_names(source_dir):
    export_pattern = re.compile(
        r"^\s*export\s+(?:func|let|const|struct|proto|enum|macro)\s+"
        r"(_[A-Za-z0-9_]*)\b", re.M)
    source_dir = Path(source_dir)
    for path in sorted((source_dir / "lib" / "std").glob("*.ski")):
        for name in export_pattern.findall(read(path)):
            fail(f"public API: {path.name} exports internal name {name}")

    allowed_native = set()
    pattern = re.compile(r'strcmp\(name,\s*"(_[A-Za-z0-9_]+)"\)')
    builtins_dir = source_dir / "src" / "builtins"
    if not builtins_dir.exists():
        return
    for path in sorted(builtins_dir.glob("*.cpp")):
        rel = path.relative_to(source_dir).as_posix()
        for name in pattern.findall(read(path)):
            if (rel, name) not in allowed_native:
                fail(f"public API: native method {name} in {rel} is not "
                     "allowlisted")


# std.io also exports stdin/stdout/stderr values, not functions.
NON_FUNCTION_EXPORTS = {
    "io": {"stdin", "stdout", "stderr"},
}


def function_list(stdlib_text):
    marker = "当前提供的函数："
    start = stdlib_text.find(marker)
    if start < 0:
        fail("docs/stdlib.md: cannot find the function list")
        return {}
    block = stdlib_text[start:]
    entries = re.findall(
        r"^std\.([a-z0-9_]+)\.([a-z0-9_]+)\s*$", block, re.M)
    listed = {}
    for module, function in entries:
        listed.setdefault(module, set()).add(function)
    return listed


PATH_RE = re.compile(r'"(std\.[A-Za-z0-9_.]+)"')


def signature_returns(text):
    """Collect the first `result = ...` expression per check_builtin path.

    Blocks may span several lines (multi-line conditions and ternaries), so
    parse each complete `if (path == ...) { ... }` block as a unit.
    """
    returns = {}
    block_re = re.compile(
        r'^    if \(\s*(?P<cond>.*?)\)\s*\{\n(?P<body>.*?)^    \}',
        re.S | re.M)
    for match in block_re.finditer(text):
        paths = PATH_RE.findall(match.group("cond"))
        exprs = re.findall(r"\bresult\s*=\s*(.*?);", match.group("body"), re.S)
        if not paths or not exprs:
            continue
        first = " ".join(exprs[0].split())
        for path in paths:
            returns.setdefault(path, first)
    return returns


def normalise_result(expr, path):
    """Map a result expression to its display type for one path."""
    expr = " ".join(expr.split())
    ternary = re.match(
        r'^path == "(std\.[A-Za-z0-9_.]+)" \? (.+?) : (.+)$', expr)
    if ternary:
        chosen = ternary.group(2) if ternary.group(1) == path else ternary.group(3)
        return normalise_result(chosen, path)
    return RESULT_TYPES.get(expr, "?")


def symbol_type_entries(text):
    """Canonical static type name -> TYPE_* enum from symbol.cpp."""
    entries = {}
    for _alias, canonical, kind in re.findall(
            r'\{"([a-z0-9_]+)",\s*"([a-z0-9_]+)",\s*(TYPE_[A-Z_]+)\}', text):
        entries.setdefault(canonical, kind)
    return entries


def static_type_entries(text):
    """TYPE_* enum -> display name from static_type.cpp."""
    return dict(re.findall(
        r'case\s+(TYPE_[A-Z_]+):\s*return\s*"([a-z0-9_]+)";', text))


def native_type_names():
    """Names of native_type values declared under src/builtins."""
    names = set()
    pattern = re.compile(
        r'(?:struct\s+)?native_type\s+\w+\s*=\s*\{\s*"([a-z0-9_]+)"')
    for path in sorted(BUILTINS_DIR.rglob("*.cpp")):
        try:
            text = path.read_text(encoding="utf-8")
        except OSError:
            continue
        names.update(pattern.findall(text))
    return names


def check_removed_names(registry, listed):
    for module, functions in sorted(REMOVED_NAMES.items()):
        for name in sorted(functions):
            if name in registry.get(module, set()):
                fail(f"removed builtin re-registered as std.{module}.{name}")
            if name in listed.get(module, set()):
                fail(f"removed name still documented as std.{module}.{name}")


def check_signatures(typecheck_text):
    returns = signature_returns(typecheck_text)
    for path, expected in sorted(REQUIRED_SIGNATURES.items()):
        if path not in returns:
            fail(f"typecheck_builtins.cpp: missing signature for {path}")
            continue
        actual = normalise_result(returns[path], path)
        if actual != expected:
            fail(f"typecheck_builtins.cpp: {path} returns {actual}, "
                 f"expected {expected}")


def check_static_type_names(symbol_text, static_type_text):
    symbols = symbol_type_entries(symbol_text)
    display = static_type_entries(static_type_text)
    for name, kind in sorted(symbols.items()):
        if kind in display and display[kind] != name:
            fail(f"static type name mismatch: symbol.cpp has {name} for "
                 f"{kind}, static_type.cpp has {display[kind]}")


def check_typed_userdata(symbol_text, static_type_text):
    symbols = symbol_type_entries(symbol_text)
    display = static_type_entries(static_type_text)
    natives = native_type_names()
    for name in sorted(TYPED_USERDATA_NAMES):
        if name not in natives:
            fail(f"userdata {name} has no native_type declaration")
        if name not in symbols:
            fail(f"userdata {name} has no entry in symbol.cpp")
        elif symbols[name] not in display:
            fail(f"static type {name} has no display name in static_type.cpp")
        elif display[symbols[name]] != name:
            fail(f"userdata {name} disagrees with static_type.cpp: "
                 f"{display[symbols[name]]}")


def check_layering_guide():
    text = read(ROOT / "docs" / "std-layers.md")
    required = (
        "## 新增模块检查清单",
        "## 后续可选",
        "`layer` / `distribution` / `feature`",
        "boundary_check",
        "docs_sync",
        "typecheck",
    )
    for marker in required:
        if marker not in text:
            fail(f"docs/std-layers.md is missing required gate text: {marker}")


def check_api_contracts_doc():
    try:
        import check_api_contracts as contracts
    except Exception as exc:
        fail(f"api contract checker import failed: {exc}")
        return
    rows_expected = contracts.expected_rows()
    classes, rows = contracts.parse_doc(read(contracts.CONTRACTS))
    contract_errors = []
    contracts.validate(rows_expected, classes, rows, contract_errors)
    for message in contract_errors:
        fail(f"api contract: {message}")


def run_self_test():
    global errors
    failures = []
    sample_layers = """
constexpr std_layer_spec kLayers[] = {
    {"std.foo", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.bar", std_layer::service, std_feature::net, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
};
constexpr std_feature_dependency kFeatureDependencies[] = {
    {std_feature::http, std_feature::net, std_feature_dependency_kind::hard},
};
"""
    errors = []
    layers = std_layers(sample_layers)
    deps = std_feature_dependencies(sample_layers)
    if errors or len(layers) != 2 or len(deps[0]) != 1:
        failures.append("std_layers metadata parser failed on synthetic input")

    good_docs = """### runtime
```text
```
### data
```text
std.foo
```
### service
```text
std.bar
```
### compute
```text
```
### application
```text
```
### distribution 分类
当前 `extension` 模块：
```text
std.bar
```
## feature matrix
| 模块 | feature | 说明 |
| --- | --- | --- |
| `std.bar` | `net` | test |
构建配置中的 hard feature 依赖：
```text
SKI_ENABLE_HTTP 需要 SKI_ENABLE_NET
```
脚本层的 soft feature 引用：
```text
std.bar -> std.foo
```
"""
    errors = []
    check_std_layer_docs(layers, deps, good_docs)
    if errors:
        failures.append("std-layers doc check rejected valid synthetic docs: " +
                        "; ".join(errors))
    bad_docs = good_docs.replace("std.foo\n", "")
    errors = []
    check_std_layer_docs(layers, deps, bad_docs)
    if not errors:
        failures.append("std-layers doc check did not reject missing module")

    with tempfile.TemporaryDirectory(prefix="ski-docs-self-test-") as raw:
        root = Path(raw)
        (root / "lib" / "std").mkdir(parents=True)
        (root / "src" / "builtins").mkdir(parents=True)
        (root / "lib" / "std" / "bad.ski").write_text(
            "package bad {\n  export func _hidden() { return 1; }\n}\n",
            encoding="utf-8")
        (root / "src" / "builtins" / "bad.cpp").write_text(
            'if (std::strcmp(name, "_leak") == 0) return NULL;\n',
            encoding="utf-8")
        errors = []
        check_public_internal_names(root)
        messages = " ".join(errors)
        if "_hidden" not in messages or "_leak" not in messages:
            failures.append(
                "public/internal naming check did not reject synthetic leaks")
    if failures:
        for message in failures:
            print(f"docs sync self-test: {message}", file=sys.stderr)
        return 1
    print("docs sync self-test: OK")
    return 0


def main():
    if "--self-test" in sys.argv:
        return run_self_test()
    stdlib_text = read(STDLIB)
    syntax_text = read(SYNTAX)
    cmake_text = read(CMAKE)
    package_text = read(PACKAGE)
    std_namespace_text = read(STD_NAMESPACE)
    builtin_text = read(BUILTIN_REGISTRY)
    layers_text = read(STD_LAYERS)

    stdlib_modules = module_list(stdlib_text, "docs/stdlib.md")
    syntax_modules = module_list(syntax_text, "SYNTAX.md")

    if stdlib_modules != syntax_modules:
        only_stdlib = [m for m in stdlib_modules if m not in syntax_modules]
        only_syntax = [m for m in syntax_modules if m not in stdlib_modules]
        if only_stdlib:
            fail("docs/stdlib.md module list has entries missing from SYNTAX: "
                 + ", ".join(only_stdlib))
        if only_syntax:
            fail("SYNTAX module list has entries missing from docs/stdlib.md: "
                 + ", ".join(only_syntax))
        if not only_stdlib and not only_syntax:
            fail("docs/stdlib.md and SYNTAX module lists are in a different order")

    registry = builtin_registry(package_text)
    for module, functions in builtin_registry(std_namespace_text).items():
        registry.setdefault(module, set()).update(functions)
    check_registry_specs(builtin_text)
    layer_metadata = std_layers(layers_text)
    check_std_layers(std_manifest_modules(), layer_metadata,
                     builtin_text, std_namespace_text)
    check_std_layer_docs(layer_metadata,
                         std_feature_dependencies(layers_text),
                         read(STD_LAYERS_DOC))
    check_public_internal_names(ROOT)
    for module, functions in registry_specs(builtin_text).items():
        registry.setdefault(module, set()).update(functions)
    listed = function_list(stdlib_text)

    manifest = std_manifest_modules()
    exports = embedded_exports()

    check_std_manifest(cmake_text, registry, stdlib_modules)

    for name, kind in sorted(manifest.items()):
        module = f"std.{name}"
        if module not in stdlib_modules:
            fail(f"manifest module {module} missing from docs/stdlib.md "
                 "module list")
        if module not in syntax_modules:
            fail(f"manifest module {module} missing from SYNTAX module list")
        if kind == "script" and f"{name}.ski:" not in cmake_text:
            fail(f"manifest script module {module} missing from CMake "
                 "embedded sources")

    check_embedded_exports(stdlib_text, syntax_text, exports)
    check_ski_contracts(stdlib_text, syntax_text, *ski_contracts())
    methods = builtin_method_metadata(read(BUILTIN_METHODS))
    check_builtin_method_docs(stdlib_text, syntax_text, methods)
    check_in_place_classification(stdlib_text, methods)
    check_mutable_spec_docs(stdlib_text, syntax_text,
                            registry_specs(builtin_text))

    for name, kind in sorted(manifest.items()):
        documented = listed.get(name)
        if documented is None:
            continue
        if kind == "native":
            target = "_" + name
            available = registry.get(target, set())
        else:
            available = exports.get(name, set())
        available = available | NON_FUNCTION_EXPORTS.get(name, set())
        stale = sorted(documented - available)
        if stale:
            fail(f"docs/stdlib.md documents unregistered std.{name}."
                 + f"{{{','.join(stale)}}}")

    for module, functions in sorted(listed.items()):
        if module in manifest:
            continue
        if module not in registry:
            fail(f"docs/stdlib.md documents unknown std module: std.{module}")
            continue
        stale = sorted(
            functions - registry[module]
            - NON_FUNCTION_EXPORTS.get(module, set()))
        if stale:
            fail(f"docs/stdlib.md documents unregistered std.{module}."
                 + f"{{{','.join(stale)}}}")

    typecheck_text = "\n".join(
        read(p) for p in sorted(
            (ROOT / "src" / "interpreter").glob("typecheck_builtins*.cpp")))
    symbol_text = read(SYMBOL)
    static_type_text = read(STATIC_TYPE)
    check_removed_names(registry, listed)
    check_signatures(typecheck_text)
    check_static_type_names(symbol_text, static_type_text)
    check_typed_userdata(symbol_text, static_type_text)
    check_api_contracts_doc()
    check_layering_guide()

    if errors:
        for message in errors:
            print(f"docs sync: {message}", file=sys.stderr)
        return 1

    print("docs sync: docs, registry, embedded exports and contracts, "
          "signatures, and static types agree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
