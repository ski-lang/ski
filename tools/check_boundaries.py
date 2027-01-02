#!/usr/bin/env python3
"""Check the runtime/interpreter/builtins dependency boundaries.

Two checks:

1. Source-level: runtime sources must not include evaluator/parser/CLI headers.
2. Link-level (when `nm` is available): symbols undefined in libski_runtime
   must not be provided by libski_interpreter or libski_builtins.
"""

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

RUNTIME_HEADERS = [
    "valuetype.h", "value_ops.h", "dict.h", "structtype.h", "symbol.h",
    "cycle.h", "serialization.h", "json.h", "format.h", "encoding.h",
    "unicode.h", "unicode_ident.h", "runtime_context.h", "runtime_state.h",
]

FORBIDDEN_RUNTIME_INCLUDES = {
    "eval.h", "eval_context.h", "eval_helpers.h", "ast.h", "parser.hpp",
    "package.h", "repl.h", "builtins.h", "diagnostics.h", "main.cpp",
}

RUNTIME_TARGETS = ("ski_runtime", "ski_platform", "ski_utf8proc")

# Module-layer policy is read from src/interpreter/std_layers.cpp.  The
# metadata table there is the single source of truth for module layer,
# distribution, feature, kind and visibility.
LAYER_RANK = {
    "runtime": 0,
    "data": 1,
    "service": 2,
    "compute": 3,
    "application": 4,
}
VALID_DISTRIBUTIONS = {"base", "extension", "application"}
VALID_KINDS = {"native", "script"}
VALID_VISIBILITIES = {"public_api", "internal"}
VALID_FEATURES = {
    "always", "ffi", "db", "tls", "http2", "net", "http", "http_server",
    "websocket", "threads", "process", "tensor", "cache", "kv",
}
FEATURE_DEFINE = {
    "always": None,
    "ffi": "SKI_ENABLE_FFI",
    "db": "SKI_ENABLE_DB",
    "tls": "SKI_ENABLE_TLS",
    "http2": "SKI_ENABLE_HTTP2",
    "net": "SKI_ENABLE_NET",
    "http": "SKI_ENABLE_HTTP",
    "http_server": "SKI_ENABLE_HTTP_SERVER",
    "websocket": "SKI_ENABLE_WEBSOCKET",
    "threads": "SKI_ENABLE_THREADS",
    "process": "SKI_ENABLE_PROCESS",
    "tensor": "SKI_ENABLE_TENSOR",
    "cache": "SKI_ENABLE_CACHE",
    "kv": "SKI_ENABLE_KV",
}

# compute modules may use these service modules explicitly; any other
# compute -> service dependency is rejected even though compute ranks above
# service in the layer table.
COMPUTE_SERVICE_ALLOWLIST = {
    ("std.grad", "std.env"),
    ("std.grad", "std.random"),
    ("std.nn", "std.random"),
}


def extract_array_block(text, declaration):
    pattern = re.compile(
        rf"{re.escape(declaration)}\s*=\s*\{{(.*?)\n\}};", re.S)
    match = pattern.search(text)
    return match.group(1) if match else None


def parse_layers_metadata(text, errors):
    block = extract_array_block(text, "constexpr std_layer_spec kLayers[]")
    if block is None:
        errors.append("module metadata: missing kLayers table in std_layers.cpp")
        return {}
    pattern = re.compile(
        r'\{\s*"(std\.[a-z0-9_]+)"\s*,\s*std_layer::([a-z]+)\s*,\s*'
        r'std_feature::([a-z0-9_]+)\s*,\s*std_distribution::([a-z]+)\s*,\s*'
        r'std_module_kind::([a-z]+)\s*,\s*std_visibility::([a-z_]+)\s*\}')
    entries = {}
    matched = 0
    for match in pattern.finditer(block):
        matched += 1
        module, layer, feature, distribution, kind, visibility = match.groups()
        if module in entries:
            errors.append(f"module metadata: duplicate module {module}")
        if layer not in LAYER_RANK:
            errors.append(f"module metadata: {module} has invalid layer {layer}")
        if feature not in VALID_FEATURES:
            errors.append(
                f"module metadata: {module} has invalid feature {feature}")
        if distribution not in VALID_DISTRIBUTIONS:
            errors.append(
                f"module metadata: {module} has invalid distribution "
                f"{distribution}")
        if kind not in VALID_KINDS:
            errors.append(f"module metadata: {module} has invalid kind {kind}")
        if visibility not in VALID_VISIBILITIES:
            errors.append(
                f"module metadata: {module} has invalid visibility "
                f"{visibility}")
        if distribution == "application":
            errors.append(
                f"module metadata: public std module {module} must not have "
                "application distribution")
        if visibility != "public_api":
            errors.append(
                f"module metadata: public std module {module} must have "
                "public_api visibility")
        entries[module] = {
            "layer": layer,
            "feature": feature,
            "distribution": distribution,
            "kind": kind,
            "visibility": visibility,
        }
    declared = len(re.findall(r'\{"std\.', block))
    if matched != declared:
        errors.append(
            "module metadata: malformed kLayers entry (expected module, "
            "layer, feature, distribution, kind, visibility)")
    return entries


def parse_private_modules_metadata(text, errors):
    block = extract_array_block(
        text, "constexpr std_private_module_spec kPrivateModules[]")
    if block is None:
        errors.append(
            "module metadata: missing kPrivateModules table in std_layers.cpp")
        return {}
    pattern = re.compile(
        r'\{\s*"(_[a-z0-9_]+)"\s*,\s*'
        r'(?:"(std\.[a-z0-9_]+)"|nullptr)\s*\}')
    entries = {}
    matched = 0
    for match in pattern.finditer(block):
        matched += 1
        private = match.group(1)
        public = match.group(2)
        if private in entries:
            errors.append(
                f"module metadata: duplicate private module {private}")
        entries[private] = public
    declared = len(re.findall(r'\{"_', block))
    if matched != declared:
        errors.append("module metadata: malformed kPrivateModules entry")
    return entries


def parse_feature_dependencies(text, errors):
    block = extract_array_block(
        text, "constexpr std_feature_dependency kFeatureDependencies[]")
    if block is None:
        errors.append(
            "module metadata: missing kFeatureDependencies table in "
            "std_layers.cpp")
        return [], []
    pattern = re.compile(
        r'\{\s*std_feature::([a-z0-9_]+)\s*,\s*'
        r'std_feature::([a-z0-9_]+)\s*,\s*'
        r'std_feature_dependency_kind::(hard|soft)\s*\}')
    seen = {}
    hard = []
    soft = []
    matched = 0
    for match in pattern.finditer(block):
        matched += 1
        source, target, kind = match.groups()
        if source not in VALID_FEATURES or source == "always":
            errors.append(
                f"module metadata: invalid feature dependency source {source}")
            continue
        if target not in VALID_FEATURES or target == "always":
            errors.append(
                f"module metadata: invalid feature dependency target {target}")
            continue
        key = (source, target)
        if key in seen and seen[key] != kind:
            errors.append(
                f"module metadata: conflicting feature dependency "
                f"{source} -> {target}")
            continue
        seen[key] = kind
        (hard if kind == "hard" else soft).append(key)
    declared = len(re.findall(r'\{std_feature::', block))
    if matched != declared:
        errors.append("module metadata: malformed kFeatureDependencies entry")
    return hard, soft


def hard_feature_closure(hard_pairs):
    closure = {source: set() for source in VALID_FEATURES}
    for source, target in hard_pairs:
        closure.setdefault(source, set()).add(target)
    changed = True
    while changed:
        changed = False
        for source, targets in list(closure.items()):
            expanded = set(targets)
            for target in list(targets):
                expanded |= closure.get(target, set())
            if expanded != targets:
                closure[source] = expanded
                changed = True
    return closure


def parse_manifest_metadata(source_dir, errors):
    path = source_dir / "lib" / "std" / "modules.ski"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        errors.append(f"cannot read {path}: {exc}")
        return {}
    entries = {}
    pattern = re.compile(
        r"^\s*module\s+([A-Za-z0-9_]+)\s*=\s*(native|script)"
        r"(?:\s+if\s+([A-Z0-9_]+))?\s*;\s*$")
    for line_number, raw in enumerate(text.splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        match = pattern.match(line)
        if not match:
            errors.append(
                f"{path}:{line_number}: invalid module manifest entry")
            continue
        name, kind, condition = match.groups()
        if name in entries:
            errors.append(
                f"{path}:{line_number}: duplicate module '{name}'")
            continue
        entries[name] = {"kind": kind, "condition": condition}
    return entries


def parse_registry_modules(source_dir, errors):
    path = source_dir / "src" / "interpreter" / "builtin_registry.cpp"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        errors.append(f"cannot read {path}: {exc}")
        return {}
    block = extract_array_block(
        text, "constexpr builtin_module_spec kModules[]")
    if block is None:
        errors.append("module metadata: missing builtin_registry kModules table")
        return {}
    pattern = re.compile(
        r'\{\s*"(_[a-z0-9_]+)"\s*,\s*'
        r'(?:"(std\.[a-z0-9_]+)"|nullptr)\s*\}')
    entries = {}
    for match in pattern.finditer(block):
        private, public = match.groups()
        if private in entries:
            errors.append(
                f"builtin registry: duplicate private module {private}")
        entries[private] = public
    return entries


def parse_metadata_from_source(source_dir, errors):
    path = source_dir / "src" / "interpreter" / "std_layers.cpp"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        errors.append(f"cannot read {path}: {exc}")
        return {}, {}, [], []
    layers = parse_layers_metadata(text, errors)
    private = parse_private_modules_metadata(text, errors)
    hard, soft = parse_feature_dependencies(text, errors)
    return layers, private, hard, soft


def check_manifest_metadata(source_dir, manifest, layers, errors):
    for name, info in sorted(manifest.items()):
        module = f"std.{name}"
        spec = layers.get(module)
        if spec is None:
            errors.append(
                f"module metadata: manifest module {module} missing from "
                "std_layers.cpp")
            continue
        if info["kind"] != spec["kind"]:
            errors.append(
                f"module metadata: {module} kind is {spec['kind']} in "
                f"std_layers.cpp but {info['kind']} in modules.ski")
        expected = FEATURE_DEFINE.get(spec["feature"])
        if info["condition"] != expected:
            errors.append(
                f"module metadata: {module} manifest condition is "
                f"{info['condition'] or 'always'}, expected "
                f"{expected or 'always'} for feature {spec['feature']}")
    for module in sorted(set(layers) - {f"std.{name}" for name in manifest}):
        errors.append(
            f"module metadata: {module} in std_layers.cpp is missing from "
            "lib/std/modules.ski")

    script_dir = source_dir / "lib" / "std"
    for module, spec in sorted(layers.items()):
        name = module[len("std."):]
        if spec["kind"] == "script":
            path = script_dir / f"{name}.ski"
            if not path.exists():
                errors.append(
                    f"module metadata: script module {module} has no source "
                    f"{path.relative_to(source_dir)}")
    for path in sorted(script_dir.glob("*.ski")):
        if path.name == "modules.ski":
            continue
        module = f"std.{path.stem}"
        spec = layers.get(module)
        if spec is None:
            errors.append(
                f"module metadata: script file {path.relative_to(source_dir)} "
                "has no std_layers.cpp entry")
        elif spec["kind"] != "script":
            errors.append(
                f"module metadata: {module} is declared {spec['kind']} but "
                f"{path.relative_to(source_dir)} exists")


def check_distribution_policy(layers, errors):
    for module, spec in sorted(layers.items()):
        if spec["distribution"] != "extension":
            continue
        if spec["kind"] != "script":
            errors.append(
                f"module metadata: extension module {module} must be script, "
                f"got {spec['kind']}")
        if spec["feature"] == "always":
            errors.append(
                f"module metadata: extension module {module} must have a "
                "non-always feature")


def check_feature_metadata(source_dir, layers, errors):
    header = source_dir / "src" / "interpreter" / "std_layers.h"
    source = source_dir / "src" / "interpreter" / "std_layers.cpp"
    package_std = source_dir / "src" / "interpreter" / "package_std.cpp"
    try:
        header_text = header.read_text(encoding="utf-8")
        source_text = source.read_text(encoding="utf-8")
        package_text = package_std.read_text(encoding="utf-8")
    except OSError as exc:
        errors.append(f"module metadata: cannot read feature metadata: {exc}")
        return
    enum_match = re.search(
        r"enum\s+class\s+std_feature\s*\{(.*?)\};", header_text, re.S)
    if not enum_match:
        errors.append("module metadata: missing std_feature enum")
        return
    enum_features = set(re.findall(r"[a-z0-9_]+", enum_match.group(1)))
    if enum_features != VALID_FEATURES:
        errors.append(
            "module metadata: std_feature enum disagrees with checker policy: "
            f"missing={sorted(enum_features - VALID_FEATURES)} "
            f"extra={sorted(VALID_FEATURES - enum_features)}")
    switch_match = re.search(
        r"bool\s+std_feature_enabled\s*\([^)]*\)\s*\{(.*?)\n\}",
        source_text, re.S)
    if not switch_match:
        errors.append("module metadata: missing std_feature_enabled")
    else:
        cases = set(re.findall(
            r"case\s+std_feature::([a-z0-9_]+)\s*:", switch_match.group(1)))
        missing_cases = sorted(enum_features - cases)
        if missing_cases:
            errors.append(
                "module metadata: std_feature_enabled missing cases: " +
                ", ".join(missing_cases))
    known_match = re.search(
        r"std_feature_known.*?static const std::set<std::string> known = "
        r"\{(.*?)\};", package_text, re.S)
    if not known_match:
        errors.append("module metadata: missing package_std std_feature_known")
    else:
        known = set(re.findall(r'"(SKI_ENABLE_[A-Z0-9_]+)"',
                               known_match.group(1)))
        expected_known = {
            FEATURE_DEFINE[feature] for feature in VALID_FEATURES
            if feature not in ("always", "http2")
        }
        if known != expected_known:
            errors.append(
                "module metadata: package_std std_feature_known disagrees with "
                f"std_feature enum: missing={sorted(expected_known - known)} "
                f"extra={sorted(known - expected_known)}")


def check_private_metadata(registry_modules, private_metadata, layers, errors):
    for private in sorted(set(registry_modules) - set(private_metadata)):
        errors.append(
            f"module metadata: private module {private} in builtin_registry "
            "missing from std_layers.cpp")
    for private in sorted(set(private_metadata) - set(registry_modules)):
        errors.append(
            f"module metadata: private module {private} in std_layers.cpp "
            "missing from builtin_registry")
    for private in sorted(set(registry_modules) & set(private_metadata)):
        registry_public = registry_modules[private]
        metadata_public = private_metadata[private]
        if registry_public != metadata_public:
            errors.append(
                f"module metadata: private module {private} maps to "
                f"{metadata_public} in std_layers.cpp but {registry_public} "
                "in builtin_registry")
    for private, public in sorted(private_metadata.items()):
        if public is not None and public not in layers:
            errors.append(
                f"module metadata: private module {private} targets unknown "
                f"public module {public}")


def check_hard_feature_dependencies(source_dir, hard_pairs, errors):
    cmake_path = source_dir / "CMakeLists.txt"
    try:
        cmake = cmake_path.read_text(encoding="utf-8")
    except OSError as exc:
        errors.append(f"cannot read {cmake_path}: {exc}")
        return
    for source, target in hard_pairs:
        source_define = FEATURE_DEFINE.get(source)
        target_define = FEATURE_DEFINE.get(target)
        if not source_define or not target_define:
            continue
        pattern = re.compile(
            rf"if\(\s*{re.escape(source_define)}\s+AND\s+NOT\s+"
            rf"{re.escape(target_define)}\s*\)")
        if not pattern.search(cmake):
            errors.append(
                f"module metadata: hard feature dependency {source} -> "
                f"{target} is not enforced in CMakeLists.txt")


def validate_dependency_edge(source, spec, target, target_spec, hard_closure,
                             soft_pairs, errors, label=""):
    prefix = f"{label}: " if label else ""
    if spec["layer"] not in LAYER_RANK or target_spec["layer"] not in LAYER_RANK:
        return
    if LAYER_RANK[spec["layer"]] < LAYER_RANK[target_spec["layer"]]:
        errors.append(
            f"{prefix}{spec['layer']} module must not depend on "
            f"{target_spec['layer']} module {target}")
        return
    if (spec["layer"] == "compute" and target_spec["layer"] == "service" and
            (source, target) not in COMPUTE_SERVICE_ALLOWLIST):
        errors.append(
            f"{prefix}compute module {source} must not depend on service "
            f"module {target} without an allowlist entry")
    if (spec["distribution"] == "base" and
            target_spec["distribution"] in ("extension", "application")):
        errors.append(
            f"{prefix}base module {source} must not depend on "
            f"{target_spec['distribution']} module {target}")
    if (spec["distribution"] == "extension" and
            target_spec["distribution"] == "application"):
        errors.append(
            f"{prefix}extension module {source} must not depend on "
            f"application module {target}")
    source_feature = spec["feature"]
    target_feature = target_spec["feature"]
    if target_feature != "always":
        if source_feature == "always":
            errors.append(
                f"{prefix}feature-always module {source} must not depend on "
                f"feature module {target} ({target_feature})")
        elif source_feature != target_feature:
            if (target_feature not in hard_closure.get(source_feature, set())
                    and (source_feature, target_feature) not in soft_pairs):
                errors.append(
                    f"{prefix}feature dependency {source_feature} -> "
                    f"{target_feature} ({source} -> {target}) is not declared "
                    "in std_layers.cpp")


def find_script_cycle(graph):
    state = {}
    stack = []

    def visit(node):
        state[node] = 1
        stack.append(node)
        for target in sorted(graph.get(node, ())):
            if state.get(target, 0) == 0:
                cycle = visit(target)
                if cycle:
                    return cycle
            elif state.get(target) == 1:
                index = stack.index(target)
                return stack[index:] + [target]
        stack.pop()
        state[node] = 2
        return None

    for node in sorted(graph):
        if state.get(node, 0) == 0:
            cycle = visit(node)
            if cycle:
                return cycle
    return None


def check_module_layers(source_dir, errors):
    layers, private_metadata, hard_pairs, soft_pairs = (
        parse_metadata_from_source(source_dir, errors))
    if not layers:
        return
    manifest = parse_manifest_metadata(source_dir, errors)
    registry_modules = parse_registry_modules(source_dir, errors)
    check_manifest_metadata(source_dir, manifest, layers, errors)
    check_distribution_policy(layers, errors)
    check_feature_metadata(source_dir, layers, errors)
    check_private_metadata(registry_modules, private_metadata, layers, errors)
    check_hard_feature_dependencies(source_dir, hard_pairs, errors)


def strip_ski_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def check_script_dependencies(source_dir, errors):
    layers, private_metadata, hard_pairs, soft_pairs = (
        parse_metadata_from_source(source_dir, errors))
    if not layers:
        return
    hard_closure = hard_feature_closure(hard_pairs)
    soft_set = set(soft_pairs)
    graph = {}
    script_dir = source_dir / "lib" / "std"
    for path in sorted(script_dir.glob("*.ski")):
        if path.name == "modules.ski":
            continue
        source_module = f"std.{path.stem}"
        spec = layers.get(source_module)
        if spec is None or spec["kind"] != "script":
            continue
        graph.setdefault(source_module, set())
        try:
            text = path.read_text(encoding="utf-8")
        except OSError as exc:
            errors.append(f"cannot read {path}: {exc}")
            continue
        text = strip_ski_comments(text)
        public_refs = set(re.findall(r"\bstd\.([a-z][a-z0-9_]*)\b", text))
        private_refs = set(re.findall(r"\bstd\.(_[a-z0-9_]+)\b", text))
        edges = set()
        for name in sorted(public_refs):
            target = f"std.{name}"
            if target == source_module:
                continue
            target_spec = layers.get(target)
            if target_spec is None:
                errors.append(f"{path}: unknown std module reference {target}")
                continue
            edges.add(target)
            validate_dependency_edge(
                source_module, spec, target, target_spec, hard_closure,
                soft_set, errors, str(path))
        for private in sorted(private_refs):
            if private == "_raw":
                errors.append(
                    f"{path}: public script module must not reference internal "
                    "std._raw")
                continue
            if private not in private_metadata:
                errors.append(
                    f"{path}: unknown private module std.{private}")
                continue
            target = private_metadata[private]
            if target is None:
                errors.append(
                    f"{path}: internal private module std.{private} cannot be "
                    "referenced by a public script module")
                continue
            if target == source_module:
                continue
            target_spec = layers.get(target)
            if target_spec is None:
                errors.append(
                    f"{path}: private module std.{private} targets unknown "
                    f"public module {target}")
                continue
            edges.add(target)
            validate_dependency_edge(
                source_module, spec, target, target_spec, hard_closure,
                soft_set, errors, str(path))
        for target in edges:
            if layers.get(target, {}).get("kind") == "script":
                graph[source_module].add(target)
    cycle = find_script_cycle(graph)
    if cycle:
        errors.append("script module dependency cycle: " + " -> ".join(cycle))


def cmake_sources(cmake_text, target):
    match = re.search(
        rf"add_library\({re.escape(target)} STATIC(.*?)\n\)", cmake_text, re.S)
    if not match:
        return []
    sources = []
    for line in match.group(1).splitlines():
        line = line.strip()
        if line.endswith(".cpp"):
            sources.append(line)
    return sources


def scan_includes(path, errors):
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        errors.append(f"cannot read {path}: {exc}")
        return
    for match in re.finditer(r'^\s*#\s*include\s+"([^"]+)"', text, re.M):
        include = match.group(1)
        if include in FORBIDDEN_RUNTIME_INCLUDES:
            errors.append(f"{path}: runtime file includes {include}")


def nm_symbols(archive, defined, errors):
    if not archive.exists():
        return set()
    command = ["nm", "-C", "--defined-only" if defined else "-u", str(archive)]
    try:
        proc = subprocess.run(command, capture_output=True, text=True)
    except OSError as exc:
        errors.append(f"cannot run nm: {exc}")
        return set()
    if proc.returncode != 0:
        errors.append(f"nm failed for {archive}: {proc.stderr.strip()}")
        return set()
    symbols = set()
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split(None, 2)
        if defined:
            if len(parts) == 3:
                symbols.add(parts[2])
        else:
            # "                 U symbol"
            if len(parts) >= 2 and parts[0] == "U":
                symbols.add(parts[1])
    return set(symbols)


def check_link_boundary(build_dir, errors, warnings):
    if shutil.which("nm") is None:
        warnings.append("nm not found; skipping link-level boundary check")
        return
    runtime_archive = build_dir / "libski_runtime.a"
    if not runtime_archive.exists():
        warnings.append("libski_runtime.a not built; skipping link check")
        return

    runtime_defined = set()
    for target in RUNTIME_TARGETS:
        runtime_defined |= nm_symbols(build_dir / f"lib{target}.a", True, errors)
    runtime_undefined = nm_symbols(runtime_archive, False, errors)
    interp_defined = nm_symbols(
        build_dir / "libski_interpreter.a", True, errors)
    builtins_defined = nm_symbols(
        build_dir / "libski_builtins.a", True, errors)

    leaked = (runtime_undefined & (interp_defined | builtins_defined))
    leaked -= runtime_defined
    for symbol in sorted(leaked):
        errors.append(
            f"runtime depends on upper-layer symbol: {symbol}")

    interpreter_undefined = nm_symbols(
        build_dir / "libski_interpreter.a", False, errors)
    if "call_builtin" in interpreter_undefined or any(
            name.startswith("call_builtin(") for name in interpreter_undefined):
        errors.append(
            "interpreter must call builtins through ski_context, not call_builtin")

    bytecode_archive = build_dir / "libski_bytecode.a"
    if bytecode_archive.exists():
        bytecode_undefined = nm_symbols(bytecode_archive, False, errors)
        leaked = (bytecode_undefined & (interp_defined | builtins_defined))
        leaked -= runtime_defined
        for symbol in sorted(leaked):
            errors.append(
                f"ski_bytecode depends on upper-layer symbol: {symbol}")

    value_archive = build_dir / "libski_value_runtime.a"
    value_defined = set()
    if value_archive.exists():
        value_defined = nm_symbols(value_archive, True, errors)
        value_undefined = nm_symbols(value_archive, False, errors)
        leaked = (value_undefined & (interp_defined | builtins_defined))
        leaked -= runtime_defined
        for symbol in sorted(leaked):
            errors.append(
                f"ski_value_runtime depends on upper-layer symbol: {symbol}")

    bytecode_defined = nm_symbols(
        build_dir / "libski_bytecode.a", True, errors)
    vm_archive = build_dir / "libski_vm.a"
    if vm_archive.exists():
        vm_undefined = nm_symbols(vm_archive, False, errors)
        leaked = (vm_undefined & (interp_defined | builtins_defined))
        leaked -= runtime_defined | value_defined | bytecode_defined
        for symbol in sorted(leaked):
            errors.append(
                f"ski_vm depends on upper-layer symbol: {symbol}")

    jit_archive = build_dir / "libski_jit.a"
    if jit_archive.exists():
        jit_undefined = nm_symbols(jit_archive, False, errors)
        leaked = (jit_undefined & (interp_defined | builtins_defined))
        leaked -= runtime_defined | value_defined | bytecode_defined
        for symbol in sorted(leaked):
            errors.append(
                f"ski_jit depends on upper-layer symbol: {symbol}")


def run_self_test():
    failures = []

    def expect_error(name, func):
        errors = []
        func(errors)
        if not errors:
            failures.append(f"{name}: expected an error")

    base = {"layer": "data", "feature": "always",
            "distribution": "base", "kind": "script",
            "visibility": "public_api"}
    ext = {"layer": "data", "feature": "always",
           "distribution": "extension", "kind": "script",
           "visibility": "public_api"}
    service = {"layer": "service", "feature": "always",
               "distribution": "base", "kind": "script",
               "visibility": "public_api"}
    compute = {"layer": "compute", "feature": "tensor",
               "distribution": "extension", "kind": "script",
               "visibility": "public_api"}
    always_service = {"layer": "service", "feature": "always",
                      "distribution": "base", "kind": "native",
                      "visibility": "public_api"}
    process_service = {"layer": "service", "feature": "process",
                       "distribution": "base", "kind": "native",
                       "visibility": "public_api"}
    tensor_data = {"layer": "data", "feature": "tensor",
                   "distribution": "base", "kind": "script",
                   "visibility": "public_api"}
    hard = [("http", "net"), ("http_server", "http"),
            ("tls", "net"), ("http2", "http")]
    closure = hard_feature_closure(hard)
    soft = {("http_server", "process")}

    expect_error(
        "base->extension",
        lambda e: validate_dependency_edge(
            "std.a", base, "std.b", ext, closure, soft, e))
    expect_error(
        "data->service",
        lambda e: validate_dependency_edge(
            "std.a", base, "std.s", service, closure, soft, e))
    expect_error(
        "compute->service without allowlist",
        lambda e: validate_dependency_edge(
            "std.nn", compute, "std.fs", always_service,
            closure, soft, e))
    expect_error(
        "always->feature",
        lambda e: validate_dependency_edge(
            "std.a", base, "std.t", tensor_data, closure, soft, e))
    expect_error(
        "undeclared feature dependency",
        lambda e: validate_dependency_edge(
            "std.cache", {"layer": "service", "feature": "cache",
                          "distribution": "base", "kind": "script",
                          "visibility": "public_api"},
            "std.kv", {"layer": "service", "feature": "kv",
                       "distribution": "base", "kind": "script",
                       "visibility": "public_api"},
            closure, soft, e))

    # Allowed edges must remain silent.
    errors = []
    validate_dependency_edge(
        "std.grad", {"layer": "compute", "feature": "tensor",
                     "distribution": "extension", "kind": "script",
                     "visibility": "public_api"},
        "std.env", always_service, closure, soft, errors)
    validate_dependency_edge(
        "std.server", {"layer": "service", "feature": "http_server",
                       "distribution": "extension", "kind": "script",
                       "visibility": "public_api"},
        "std.process", process_service, closure, soft, errors)
    if errors:
        failures.append("allowed dependency edges reported errors: " +
                        "; ".join(errors))

    cycle = find_script_cycle({
        "std.a": {"std.b"},
        "std.b": {"std.c"},
        "std.c": {"std.a"},
    })
    if not cycle:
        failures.append("script cycle was not detected")
    if "net" not in closure.get("http_server", set()):
        failures.append("hard feature closure did not include transitive net")

    malformed = """
constexpr std_layer_spec kLayers[] = {
    {"std.bad", std_layer::data, std_feature::always},
};
"""
    expect_error(
        "malformed layer metadata",
        lambda e: parse_layers_metadata(malformed, e))
    expect_error(
        "extension must be script",
        lambda e: check_distribution_policy({
            "std.bad": {"layer": "service", "feature": "net",
                        "distribution": "extension", "kind": "native",
                        "visibility": "public_api"}}, e))
    expect_error(
        "extension must be feature-gated",
        lambda e: check_distribution_policy({
            "std.bad": {"layer": "service", "feature": "always",
                        "distribution": "extension", "kind": "script",
                        "visibility": "public_api"}}, e))

    # End-to-end metadata/manifest validation on a tiny synthetic tree.
    with tempfile.TemporaryDirectory(prefix="ski-layer-self-test-") as raw:
        root = Path(raw)
        (root / "src" / "interpreter").mkdir(parents=True)
        (root / "lib" / "std").mkdir(parents=True)
        (root / "CMakeLists.txt").write_text(
            "if(SKI_ENABLE_HTTP AND NOT SKI_ENABLE_NET)\nendif()\n",
            encoding="utf-8")
        (root / "src" / "interpreter" / "std_layers.cpp").write_text("""
constexpr std_layer_spec kLayers[] = {
    {"std.foo", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
};
constexpr std_private_module_spec kPrivateModules[] = {
    {"_foo", "std.foo"},
};
constexpr std_feature_dependency kFeatureDependencies[] = {
    {std_feature::http, std_feature::net, std_feature_dependency_kind::hard},
};
""", encoding="utf-8")
        (root / "src" / "interpreter" / "builtin_registry.cpp").write_text("""
constexpr builtin_module_spec kModules[] = {
    {"_foo", "std.foo"},
};
""", encoding="utf-8")
        (root / "lib" / "std" / "modules.ski").write_text(
            "module foo = script;\n", encoding="utf-8")
        (root / "lib" / "std" / "foo.ski").write_text(
            "package foo {}\n", encoding="utf-8")
        all_features = sorted(VALID_FEATURES)
        (root / "src" / "interpreter" / "std_layers.h").write_text(
            "enum class std_feature {\n" +
            "".join(f"    {name},\n" for name in all_features) +
            "};\n",
            encoding="utf-8")
        cases = "".join(
            f"case std_feature::{name}: return true;\n"
            for name in all_features)
        (root / "src" / "interpreter" / "std_layers.cpp").write_text(
            (root / "src" / "interpreter" / "std_layers.cpp").read_text(
                encoding="utf-8") +
            "bool std_feature_enabled(std_feature feature) {\n"
            "switch (feature) {\n" + cases +
            "}\nreturn false;\n}\n",
            encoding="utf-8")
        known_features = [
            FEATURE_DEFINE[name] for name in all_features
            if name not in ("always", "http2")
        ]
        (root / "src" / "interpreter" / "package_std.cpp").write_text(
            "bool std_feature_known() {\n"
            "static const std::set<std::string> known = {\n" +
            ", ".join(f'"{name}"' for name in known_features) +
            "};\nreturn true;\n}\n",
            encoding="utf-8")
        errors = []
        check_module_layers(root, errors)
        if errors:
            failures.append("synthetic valid tree failed: " +
                            "; ".join(errors))
        (root / "lib" / "std" / "modules.ski").write_text(
            "module foo = script;\nmodule bar = script;\n",
            encoding="utf-8")
        errors = []
        check_module_layers(root, errors)
        if not errors:
            failures.append("manifest module without metadata was not detected")

    if failures:
        for message in failures:
            print(f"boundary check self-test: {message}", file=sys.stderr)
        return 1
    print("boundary check self-test: OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-dir", default=".")
    parser.add_argument("--build-dir", default="build")
    parser.add_argument("--self-test", action="store_true",
                        help="run synthetic layering policy checks")
    args = parser.parse_args()
    if args.self_test:
        return run_self_test()

    source_dir = Path(args.source_dir).resolve()
    build_dir = Path(args.build_dir).resolve()
    cmake = source_dir / "CMakeLists.txt"
    errors = []
    warnings = []

    try:
        cmake_text = cmake.read_text(encoding="utf-8")
    except OSError as exc:
        print(f"boundary check: cannot read {cmake}: {exc}", file=sys.stderr)
        return 1

    runtime_sources = cmake_sources(cmake_text, "ski_runtime")
    if not runtime_sources:
        errors.append("cannot find ski_runtime sources in CMakeLists.txt")
    for name in runtime_sources:
        scan_includes(source_dir / name, errors)
    runtime_dirs = (source_dir / "src/runtime", source_dir / "src/platform")
    for name in RUNTIME_HEADERS:
        path = next(
            (d / name for d in runtime_dirs if (d / name).exists()),
            runtime_dirs[0] / name,
        )
        if not path.exists():
            errors.append(f"missing runtime header: {name}")
            continue
        scan_includes(path, errors)

    vm_executor_files = [
        source_dir / "src" / "interpreter" / "vm.cpp",
        source_dir / "src" / "interpreter" / "vm_host.cpp",
    ]
    for vm_executor in vm_executor_files:
        if not vm_executor.exists():
            continue
        text = vm_executor.read_text(encoding="utf-8")
        for forbidden in ('#include "ast.h"', '#include "compiler.h"',
                          '#include "eval.h"', '#include "eval_internal.h"'):
            if forbidden in text:
                errors.append(
                    f"{vm_executor}: VM executor includes {forbidden}")

    value_runtime_files = [
        source_dir / "src" / "interpreter" / "value_runtime.cpp",
        source_dir / "src" / "interpreter" / "eval_context.cpp",
        source_dir / "src" / "interpreter" / "control_runtime.cpp",
        source_dir / "src" / "interpreter" / "vm_eval_runtime.cpp",
        source_dir / "src" / "interpreter" / "gc.cpp",
        source_dir / "src" / "interpreter" / "gc_roots.cpp",
        source_dir / "src" / "interpreter" / "diagnostics.cpp",
    ]
    for value_runtime in value_runtime_files:
        if not value_runtime.exists():
            continue
        text = value_runtime.read_text(encoding="utf-8")
        for forbidden in ('#include "ast.h"', '#include "compiler.h"',
                          '#include "eval.h"', '#include "eval_internal.h"'):
            if forbidden in text:
                errors.append(
                    f"{value_runtime}: value runtime includes {forbidden}")

    jit_files = list((source_dir / "src" / "jit").glob("*"))
    for jit_file in jit_files:
        if not jit_file.is_file():
            continue
        text = jit_file.read_text(encoding="utf-8")
        for forbidden in ('#include "ast.h"', '#include "compiler.h"',
                          '#include "eval.h"', '#include "eval_internal.h"'):
            if forbidden in text:
                errors.append(f"{jit_file}: JIT includes {forbidden}")

    # asmjit is an implementation detail of the optional JIT target.
    for source in (source_dir / "src").rglob("*"):
        if not source.is_file() or source.suffix not in (".h", ".hpp", ".cpp"):
            continue
        try:
            text = source.read_text(encoding="utf-8")
        except OSError:
            continue
        if "#include <asmjit" in text or '#include "asmjit' in text:
            if "src/jit" not in source.as_posix():
                errors.append(
                    f"{source}: asmjit include outside src/jit")

    check_module_layers(source_dir, errors)
    check_script_dependencies(source_dir, errors)
    check_link_boundary(build_dir, errors, warnings)

    for message in warnings:
        print(f"boundary check: warning: {message}", file=sys.stderr)
    if errors:
        for message in errors:
            print(f"boundary check: {message}", file=sys.stderr)
        return 1
    print("boundary check: runtime/interpreter/builtins boundaries and "
          "module layers OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
