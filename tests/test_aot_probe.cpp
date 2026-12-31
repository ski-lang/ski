/*
 * Native-provider experiment: lower a BytecodeIr to LLVM IR, build a relocatable
 * object with the LLVM tools (no linker), map it through native_provider's
 * object loader and call the native entry with the runtime helper table.
 * Covers both a hand-built BytecodeIr and a real function compiled from source,
 * compared against the VM.
 */
#include "aot_lower.h"
#include "native_provider.h"
#include "bytecode.h"
#include "compiler.h"
#include "builtin_ids.h"
#include "builtins.h"
#include "eval.h"
#include "eval_context.h"
#include "error_report.h"
#include "fiber.h"
#include "gc.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "package.h"
#include "package_impl.h"
#include "platform.h"
#include "scopestack.h"
#include "script_eval.h"
#include "structtype.h"
#include "valuetype.h"
#include "vm_helpers.h"
#include "vm.h"
#include "vm_internal.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

int next_directory = 0;

struct value_t *probe_call_value(struct value_t *callee,
                                 std::vector<struct value_t *> args) {
    return call_value_args(callee, std::move(args));
}

struct value_t *probe_call_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin(functype, args);
}

struct value_t *probe_call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin_raw(functype, args);
}

struct compiled_provider {
    std::unique_ptr<ski::aot::native_provider> provider;
    std::filesystem::path directory;
    std::vector<std::uint64_t> hashes;
    std::string artifact_bytes;
};

void collect_test_irs(
    const ski::bc::BytecodeIr &ir,
    std::vector<ski::bc::BytecodeIrPtr> &owners,
    std::vector<const ski::bc::BytecodeIr *> &out,
    std::unordered_set<const ski::bc::BytecodeIr *> &seen,
    std::unordered_map<const ski::bc::BytecodeIr *, const function_code *>
        &code_owners,
    const function_code *owner = nullptr) {
    if (owner)
        code_owners[&ir] = owner;
    if (!seen.insert(&ir).second)
        return;
    out.push_back(&ir);
    auto visit_code = [&](const std::shared_ptr<function_code> &code) {
        if (!code)
            return;
        ski::bc::BytecodeIrPtr nested = ski_vm_cached_code_ir(code);
        if (!nested) {
            auto def = ski::make_intrusive<function_def>();
            def->code = code;
            nested = ski_vm_prepare_function_body(def);
        }
        if (nested) {
            owners.push_back(nested);
            collect_test_irs(*nested, owners, out, seen, code_owners,
                                code.get());
        }
        for (const ski::bc::BytecodeIrPtr &fallback :
             ski_vm_default_irs(code.get())) {
            if (!fallback)
                continue;
            owners.push_back(fallback);
            collect_test_irs(*fallback, owners, out, seen, code_owners);
        }
    };
    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind == ski::bc::ConstantKind::Function &&
            constant.function)
            visit_code(constant.function);
    }
    for (const ski::bc::BytecodeIrPtr &defer : ir.defer_irs) {
        if (defer) {
            owners.push_back(defer);
            collect_test_irs(*defer, owners, out, seen, code_owners);
        }
    }
    for (const ski::bc::PackageDesc &package : ir.packages) {
        if (package.body) {
            owners.push_back(package.body);
            collect_test_irs(*package.body, owners, out, seen,
                                code_owners);
        }
    }
    for (const ski::bc::PatternDesc &pattern : ir.patterns) {
        if (pattern.literal_expr) {
            owners.push_back(pattern.literal_expr);
            collect_test_irs(*pattern.literal_expr, owners, out, seen,
                                code_owners);
        }
    }
    for (const ski::bc::StructDeclMeta &decl : ir.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields)
            visit_code(field.default_code);
    }
    for (const ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields)
                visit_code(field.default_code);
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods)
            visit_code(method.code);
    }
    for (const ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods)
            visit_code(method.code);
    }
}

bool compile_provider(const std::vector<const ski::bc::BytecodeIr *> &irs,
                      compiled_provider &out, std::string &error) {
#if defined(_WIN32)
    (void)irs;
    (void)out;
    (void)error;
    return false;
#else
    ski::aot::native_module_builder builder;
    std::vector<ski::bc::BytecodeIrPtr> owners;
    std::vector<const ski::bc::BytecodeIr *> expanded;
    std::unordered_set<const ski::bc::BytecodeIr *> seen;
    std::unordered_map<const ski::bc::BytecodeIr *, const function_code *>
        code_owners;
    for (const ski::bc::BytecodeIr *ir : irs) {
        if (ir)
            collect_test_irs(*ir, owners, expanded, seen,
                                code_owners);
    }
    for (const ski::bc::BytecodeIr *ir : expanded) {
        std::uint64_t hash = 0;
        auto owner = code_owners.find(ir);
        const bool registered =
            owner != code_owners.end() && owner->second
                ? builder.add_function(*owner->second, *ir, hash, error)
                : builder.add(*ir, hash, error);
        if (!registered)
            return false;
        out.hashes.push_back(hash);
    }
    const std::string ir = builder.text();
    out.directory =
        std::filesystem::temp_directory_path() /
        ("ski_aot_probe_" + std::to_string(next_directory++));
    std::error_code ec;
    std::filesystem::remove_all(out.directory, ec);
    std::filesystem::create_directories(out.directory, ec);
    const std::filesystem::path ir_path = out.directory / "probe.ll";
    {
        std::ofstream stream(ir_path);
        stream << ir;
    }

    int status = 0;
#if defined(SKI_LLC_PATH)
    const std::filesystem::path object = out.directory / "probe.o";
    std::string input = ir_path.string();
#if defined(SKI_OPT_PATH)
    const std::filesystem::path optimized = out.directory / "probe.opt.ll";
    const std::string opt_command =
        std::string(SKI_OPT_PATH) + " -O2 -S \"" + input + "\" -o \"" +
        optimized.string() + "\"";
    status = std::system(opt_command.c_str());
    if (status == 0)
        input = optimized.string();
#endif
    if (status == 0) {
        const std::string llc_command =
            std::string(SKI_LLC_PATH) +
            " -filetype=obj -relocation-model=pic \"" + input + "\" -o \"" +
            object.string() + "\"";
        status = std::system(llc_command.c_str());
    }
    if (status != 0) {
        error = "native code generation failed";
        return false;
    }
    if (!platform_read_file(object.string(), out.artifact_bytes, error))
        return false;
    out.provider = std::make_unique<ski::aot::native_provider>();
    return out.provider->load_from_bytes(out.artifact_bytes, error);
#else
    /* Non-Linux probe fallback: use the platform compiler driver's shared
     * library output.  The ski CLI image builder itself always embeds an
     * unlinked relocatable object for the in-process loader. */
    const std::filesystem::path library = out.directory / "probe.so";
    const std::string command =
        std::string(SKI_CLANG_PATH) +
        " -shared -fPIC -O2 -Wno-override-module -o \"" +
        library.string() + "\" \"" + ir_path.string() + "\"";
    status = std::system(command.c_str());
    if (status != 0) {
        error = "native code generation failed";
        return false;
    }
    if (!platform_read_file(library.string(), out.artifact_bytes, error))
        return false;
    out.provider = std::make_unique<ski::aot::native_provider>();
    return out.provider->load(library.string(), error);
#endif
#endif
}

bool run_native(const ski::bc::BytecodeIr &ir,
                const std::vector<struct value_t *> &arguments,
                struct value_t *&result, std::string &error) {
#if defined(_WIN32)
    (void)ir;
    (void)arguments;
    (void)result;
    (void)error;
    return true;
#else
    compiled_provider compiled;
    if (!compile_provider({&ir}, compiled, error))
        return false;
    const ski_aot_entry *registered =
        compiled.provider->find(compiled.hashes[0]);
    if (!registered || !registered->entry) {
        error = "native entry is not registered";
        return false;
    }
    if (compiled.provider->find(compiled.hashes[0] ^ 1u)) {
        error = "native provider matched an unknown fingerprint";
        return false;
    }
    {
        const ski::ipc::CodeId expected =
            ski::ipc::code_id_from_ir(ir);
        std::uint64_t low = 0;
        std::uint64_t high = 0;
        for (int byte = 0; byte < 8; ++byte) {
            low |= static_cast<std::uint64_t>(expected.bytes[(size_t)byte])
                   << (8 * byte);
            high |= static_cast<std::uint64_t>(
                        expected.bytes[8 + (size_t)byte])
                    << (8 * byte);
        }
        if (registered->code_id_low != low ||
            registered->code_id_high != high ||
            compiled.provider->find_code(expected) != registered) {
            error = "native entry code id is not registered";
            return false;
        }
        if (compiled.provider->manifest().empty() ||
            compiled.provider->manifest().compare(0, 4, "SKAM") != 0 ||
            compiled.provider->provider_id() !=
                ski::ipc::provider_id_from_bytes(
                    compiled.provider->manifest())) {
            error = "native provider manifest/id is invalid";
            return false;
        }
        ski::aot::native_metadata_function metadata;
        if (!compiled.provider->find_metadata(expected, metadata) ||
            !metadata.ir || !metadata.ir->has_native_code_id ||
            metadata.ir->native_code_id != expected.bytes ||
            !metadata.ir->code.empty()) {
            error = "native provider manifest metadata is invalid";
            return false;
        }
    }
    using entry_type = struct value_t *(*)(void *, struct value_t **);
    entry_type entry = (entry_type)registered->entry;
    ski::aot::native_call_scope scope(&ir, nullptr);
    struct value_t *null_probe =
        (struct value_t *)compiled.provider->helpers()->null_value();
    if (!null_probe || null_probe->type != T_null) {
        error = "helper table layout mismatch";
        return false;
    }
    result = entry(compiled.provider->helpers(),
                   const_cast<struct value_t **>(arguments.data()));
    std::error_code ec;
    std::filesystem::remove_all(compiled.directory, ec);
    return true;
#endif
}

bool run_call_path(struct value_t *function,
                   const ski::intrusive_ptr<function_def> &def,
                   std::vector<struct value_t *> arguments, long long expected,
                   std::string &error) {
#if defined(_WIN32)
    free_args(arguments);
    (void)function;
    (void)def;
    (void)expected;
    (void)error;
    return true;
#else
    ski::bc::BytecodeIrPtr ir = ski_vm_prepare_function_body(def);
    if (!ir) {
        error = "function has no BytecodeIr";
        return false;
    }
    compiled_provider compiled;
    if (!compile_provider({ir.get()}, compiled, error))
        return false;
    ski::aot::set_active_native_provider(compiled.provider.get());
    const std::uint64_t before = ski::aot::native_call_count();
    struct value_t *result =
        call_value_args(function, std::move(arguments));
    ski::aot::set_active_native_provider(nullptr);
    const bool used = ski::aot::native_call_count() == before + 1;
    const bool ok = used && result && result->type == T_int &&
                    ((struct int_value_t *)result)->value == expected;
    freeval(result);
    std::error_code ec;
    std::filesystem::remove_all(compiled.directory, ec);
    if (!used)
        error = "the call path did not enter native code";
    return ok;
#endif
}

bool run_hand_built() {
    ski::bc::BytecodeIr ir;
    ir.name = "native_probe";
    ir.nparams = 1;
    ir.param_names.push_back("x");
    auto emit = [&](ski::bc::Op op, std::uint32_t b = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.b = b;
        ir.code.push_back(instruction);
    };
    emit(ski::bc::Op::LoadParam, 0);
    emit(ski::bc::Op::LoadConst, 0);
    emit(ski::bc::Op::Add);
    emit(ski::bc::Op::Return);
    ski::bc::Constant constant;
    constant.kind = ski::bc::ConstantKind::Value;
    constant.value = std::shared_ptr<struct value_t>(
        newintval(1), [](struct value_t *value) { freeval(value); });
    ir.consts.push_back(std::move(constant));

    struct value_t *argument = newintval(41);
    struct value_t *result = nullptr;
    std::string error;
    if (!run_native(ir, {argument}, result, error)) {
        std::fprintf(stderr, "hand-built probe failed: %s\n", error.c_str());
        freeval(argument);
        return false;
    }
    const bool ok =
        result && result->type == T_int &&
        ((struct int_value_t *)result)->value == 42;
    freeval(result);
    freeval(argument);
    if (!ok)
        std::fprintf(stderr, "hand-built native entry returned %s\n",
                     result ? "a wrong value" : "null");
    return ok;
}

bool run_call_helper();

bool benchmark_paths(struct value_t *function,
                     const ski::intrusive_ptr<function_def> &def) {
    constexpr int kIterations = 300;
    constexpr long long kInput = 300;
    auto call = [&]() -> long long {
        struct value_t *result =
            call_value_args(function, {newintval(kInput)});
        const long long value =
            result && result->type == T_int
                ? ((struct int_value_t *)result)->value
                : -1;
        freeval(result);
        return value;
    };
    for (int i = 0; i < 150; ++i)
        (void)call();
    const auto vm_start = std::chrono::steady_clock::now();
    long long vm_value = 0;
    for (int i = 0; i < kIterations; ++i)
        vm_value = call();
    const auto vm_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - vm_start)
                           .count();

    ski::bc::BytecodeIrPtr ir = ski_vm_prepare_function_body(def);
    if (!ir)
        return false;
    compiled_provider compiled;
    std::string error;
    if (!compile_provider({ir.get()}, compiled, error)) {
        std::fprintf(stderr, "benchmark provider failed: %s\n",
                     error.c_str());
        return false;
    }
    ski::aot::set_active_native_provider(compiled.provider.get());
    for (int i = 0; i < 150; ++i)
        (void)call();
    const auto native_start = std::chrono::steady_clock::now();
    long long native_value = 0;
    for (int i = 0; i < kIterations; ++i)
        native_value = call();
    const auto native_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - native_start)
            .count();
    ski::aot::set_active_native_provider(nullptr);
    std::error_code ec;
    std::filesystem::remove_all(compiled.directory, ec);
    std::printf("aot bench work(300): vm/jit %.0f ns/call, native %.0f "
                "ns/call\n",
                (double)vm_ns / kIterations,
                (double)native_ns / kIterations);
    return vm_value == native_value;
}

bool run_from_source() {
    platform_init();
    std::string module_error;
    if (!builtins_register_modules(module_error))
        return false;
    eval_context context;
    set_active_eval_context(&context);
    struct ski_context hooks = {probe_call_value, probe_call_builtin,
                                probe_call_builtin_raw,
                                runtime_error_report};
    ski_context_set(&hooks);
    eval_begin_root_defers();
    initscope();
    ski_vm_ensure_host();
    install_frontend_source_hooks();
    package_install_default_std();

    script_eval_options options;
    options.source_name = "<aot_probe>";
    options.package_name = "main";
    options.module_name = "main";
    options.typecheck = true;
    struct value_t *function = nullptr;
    std::string error;
    const bool evaluated = script_eval(
        "func flip(n: int): int {\n"
        "  if n < 0 { return -n; }\n"
        "  return n;\n"
        "}\nflip\n",
        options, function, error);
    bool ok = evaluated && function && function->type == T_func;
    if (!ok)
        std::fprintf(stderr, "source probe failed to compile: %s\n",
                     error.c_str());
    ski::intrusive_ptr<function_def> def;
    ski::bc::BytecodeIrPtr ir;
    if (ok) {
        def = ((struct func_value_t *)function)->def;
        ir = ski_vm_prepare_function_body(def);
        ok = ir != nullptr;
    }
    for (const long long input : {-3LL, 5LL}) {
        if (!ok)
            break;
        const long long expected = input < 0 ? -input : input;
        struct value_t *vm_result =
            call_value_args(function, {newintval(input)});
        struct value_t *aot_result = nullptr;
        if (!run_native(*ir, {newintval(input)}, aot_result, error)) {
            std::fprintf(stderr, "source lowering failed: %s\n",
                         error.c_str());
            ok = false;
        } else if (!aot_result || aot_result->type != T_int ||
                   ((struct int_value_t *)aot_result)->value != expected) {
            std::fprintf(stderr, "native flip(%lld) is wrong\n", input);
            ok = false;
        }
        if (!vm_result || vm_result->type != T_int ||
            ((struct int_value_t *)vm_result)->value != expected) {
            std::fprintf(stderr, "vm flip(%lld) is wrong\n", input);
            ok = false;
        }
        freeval(vm_result);
        freeval(aot_result);
    }
    if (ok && !run_call_path(function, def, {newintval(-3)}, 3, error)) {
        std::fprintf(stderr, "call-path probe failed: %s\n",
                     error.c_str());
        ok = false;
    }
    {
        struct value_t *fact_fn = nullptr;
        std::string fact_error;
        const bool made = script_eval(
            "struct FactPoint { x: int; y: int; }\n"
            "struct FactHolder {\n"
            "  func point(self): FactPoint {\n"
            "    return FactPoint { x: 7, y: 9 };\n"
            "  }\n"
            "}\n"
            "func read_point(h: FactHolder): int { return h.point().x; }\n"
            "read_point\n",
            options, fact_fn, fact_error);
        bool fact_ok = made && fact_fn && fact_fn->type == T_func;
        if (!fact_ok) {
            std::fprintf(stderr,
                         "type-fact compile probe failed: %s\n",
                         fact_error.c_str());
            ok = false;
        } else {
            ski::intrusive_ptr<function_def> fact_def =
                ((struct func_value_t *)fact_fn)->def;
            ski::bc::BytecodeIrPtr fact_ir =
                ski_vm_prepare_function_body(fact_def);
            bool found_hint = false;
            if (fact_ir) {
                for (const ski::bc::Instr &ins : fact_ir->code) {
                    if (static_cast<ski::bc::Op>(ins.op) ==
                            ski::bc::Op::GetFieldName &&
                        ins.a == 1 &&
                        ins.b < fact_ir->consts.size() &&
                        fact_ir->consts[ins.b].kind ==
                            ski::bc::ConstantKind::Name &&
                        fact_ir->consts[ins.b].name == "x") {
                        found_hint = true;
                        break;
                    }
                }
            }
            if (!fact_ir || !found_hint) {
                std::fprintf(stderr,
                             "compiler did not consume method result type "
                             "fact for field hint\n");
                ok = false;
            }
            freeval(fact_fn);
        }
    }
    auto probe_expression =
        [&](const std::string &source,
            const std::vector<long long> &inputs,
            long long (*expected)(long long),
            const char *label = "") -> bool {
        struct value_t *fn = nullptr;
        std::string probe_error;
        if (!script_eval(source, options, fn, probe_error) || !fn ||
            fn->type != T_func) {
            std::fprintf(stderr, "probe %s compile failed: %s\n", label,
                         probe_error.c_str());
            freeval(fn);
            return false;
        }
        ski::intrusive_ptr<function_def> probe_def =
            ((struct func_value_t *)fn)->def;
        ski::bc::BytecodeIrPtr probe_proto =
            ski_vm_prepare_function_body(probe_def);
        bool probe_ok = probe_proto != nullptr;
        for (long long input : inputs) {
            if (!probe_ok)
                break;
            const long long want = expected(input);
            struct value_t *vm_result =
                call_value_args(fn, {newintval(input)});
            struct value_t *native_result = nullptr;
            if (!run_native(*probe_proto, {newintval(input)}, native_result,
                            probe_error)) {
                std::fprintf(stderr, "probe %s lowering failed: %s\n",
                             label, probe_error.c_str());
                probe_ok = false;
            } else if (!native_result ||
                       native_result->type != T_int ||
                       ((struct int_value_t *)native_result)->value !=
                           want) {
                std::fprintf(stderr, "native mismatch want=%lld got=%lld\n",
                             want, native_result &&
                                           native_result->type == T_int
                                       ? ((struct int_value_t *)
                                              native_result)
                                             ->value
                                       : -999);
                probe_ok = false;
            }
            if (!vm_result || vm_result->type != T_int ||
                ((struct int_value_t *)vm_result)->value != want) {
                std::fprintf(stderr, "vm mismatch want=%lld\n", want);
                probe_ok = false;
            }
            freeval(vm_result);
            freeval(native_result);
        }
        freeval(fn);
        return probe_ok;
    };
    if (ok) {
        const bool loop_ok = probe_expression(
            "func countdown(n: int): int {\n"
            "  while n > 0 { n = n - 1; }\n"
            "  return n;\n"
            "}\ncountdown\n",
            {3, 0}, [](long long) -> long long { return 0; });
        const bool bits_ok = probe_expression(
            "func mask(n: int): int { return (n & 3) ^ 1; }\nmask\n",
            {5, 2}, [](long long n) { return (n & 3) ^ 1; });
        /* A call inside a long loop must not grow the native stack: lowering
         * hoists temporary argument arrays to the function entry block. */
        const bool stack_ok = probe_expression(
            "func stack_loop(n: int): int {\n"
            "  let total: int = 0;\n"
            "  let i: int = 0;\n"
            "  while i < n {\n"
            "    let s = str(i);\n"
            "    total = (total + s.length()) & 255;\n"
            "    i += 1;\n"
            "  }\n"
            "  return total;\n"
            "}\nstack_loop\n",
            {800000}, [](long long n) -> long long {
                long long total = 0;
                for (long long i = 0; i < n; ++i)
                    total = (total + (long long)std::to_string(i).size()) &
                            255;
                return total;
            }, "stack_loop");
        const bool arithmetic_ok = probe_expression(
            "func arith(n: int): int {\n"
            "  let a = n * 3;\n"
            "  let b = a / 2;\n"
            "  let c = b % 7;\n"
            "  let d = (c << 3) ^ 5;\n"
            "  return d + -n;\n"
            "}\narith\n",
            {1, 4, -5}, [](long long n) -> long long {
                const long long a = n * 3;
                const long long b = a / 2;
                const long long c = b % 7;
                const long long d = (c << 3) ^ 5;
                return d + -n;
            });
        const bool slots_ok = probe_expression(
            "func total(n: int): int {\n"
            "  let t = 0;\n"
            "  while n > 0 { t = t + n; n = n - 1; }\n"
            "  return t;\n"
            "}\ntotal\n",
            {3}, [](long long) -> long long { return 6; });
        const bool list_ok = probe_expression(
            "func wrap(n: int): int { return [n, n + 1][0]; }\nwrap\n",
            {4}, [](long long n) -> long long { return n; });
        const bool dict_ok = probe_expression(
            "func pick(i: int): int {\n"
            "  let d = {1: 10, 2: 20};\n"
            "  return d[i];\n"
            "}\npick\n",
            {1, 2},
            [](long long i) -> long long { return i == 1 ? 10 : 20; });
        const bool incdec_ok = probe_expression(
            "func incdec(n: int): int {\n"
            "  let x = n;\n"
            "  x++; ++x; x--;\n"
            "  return x;\n"
            "}\nincdec\n",
            {1}, [](long long n) -> long long { return n + 1; });
        const bool param_inc_ok = probe_expression(
            "func param_inc(n: int): int { n--; return n; }\nparam_inc\n",
            {3}, [](long long n) -> long long { return n - 1; });
        const bool param_add_ok = probe_expression(
            "func param_add(n: int): int { n += 2; return n; }\nparam_add\n",
            {1}, [](long long n) -> long long { return n + 2; });
        const bool fused_ok = probe_expression(
            "func fused(a: int): int {\n"
            "  let x = a;\n"
            "  let y = 2;\n"
            "  x = x + y;\n"
            "  return x;\n"
            "}\nfused\n",
            {3}, [](long long n) -> long long { return n + 2; });
        const bool index_write_ok = probe_expression(
            "func set_first(ignored: int): int {\n"
            "  let xs = [1, 2];\n"
            "  xs[0] = 9;\n"
            "  return xs[0];\n"
            "}\nset_first\n",
            {0}, [](long long) -> long long { return 9; });
        const bool self_index_ok = probe_expression(
            "struct ProbeCounter {\n"
            "  n: int;\n"
            "  func bump(&self, d: int): int {\n"
            "    self.n += d;\n"
            "    return self.n;\n"
            "  }\n"
            "}\n"
            "func self_index(ignored: int): int {\n"
            "  let xs = [ProbeCounter { n: 1 }];\n"
            "  xs[0].bump(2);\n"
            "  return xs[0].n;\n"
            "}\nself_index\n",
            {0}, [](long long) -> long long { return 3; }, "self_index");
        const bool self_slice_ok = probe_expression(
            "struct ProbeSliceCounter {\n"
            "  n: int;\n"
            "  func bump(&self, d: int): int {\n"
            "    self.n += d;\n"
            "    return self.n;\n"
            "  }\n"
            "}\n"
            "struct ProbeSliceBox {\n"
            "  items: list;\n"
            "  func length(self): int { return self.items.length(); }\n"
            "  func slice_range(self, start: int?, stop: int?,\n"
            "                   step: int?): list {\n"
            "    let first = start == null ? 0 : start;\n"
            "    let last = stop == null ? self.items.length() : stop;\n"
            "    return self.items[first:last];\n"
            "  }\n"
            "  func set_slice_range(self, start: int?, stop: int?,\n"
            "                       step: int?, value: list): ProbeSliceBox {\n"
            "    let first = start == null ? 0 : start;\n"
            "    let last = stop == null ? self.items.length() : stop;\n"
            "    self.items[first:last] = value;\n"
            "    return self;\n"
            "  }\n"
            "}\n"
            "func self_slice(ignored: int): int {\n"
            "  let b = ProbeSliceBox { items: [ProbeSliceCounter { n: 1 }] };\n"
            "  b[0:1][0].bump(2);\n"
            "  return b.items[0].n + b[0:1].length();\n"
            "}\nself_slice\n",
            {0}, [](long long) -> long long { return 4; }, "self_slice");
        const bool self_ref_ok = probe_expression(
            "struct ProbeRefCounter {\n"
            "  n: int;\n"
            "  func bump(&self, d: int): int {\n"
            "    self.n += d;\n"
            "    return self.n;\n"
            "  }\n"
            "}\n"
            "func self_ref(ignored: int): int {\n"
            "  let r = ref ProbeRefCounter { n: 1 };\n"
            "  r.*.bump(2);\n"
            "  return r.n;\n"
            "}\nself_ref\n",
            {0}, [](long long) -> long long { return 3; }, "self_ref");
        const bool inplace_slice_ok = probe_expression(
            "func inplace_slice(ignored: int): int {\n"
            "  let xs = [3, 1, 2];\n"
            "  xs[0:2].sort_in_place();\n"
            "  return xs[0] * 10 + xs[1];\n"
            "}\ninplace_slice\n",
            {0}, [](long long) -> long long { return 13; },
            "inplace_slice");
        const bool nested_index_ok = probe_expression(
            "struct ProbeNestedCounter {\n"
            "  n: int;\n"
            "  func bump(&self, d: int): int {\n"
            "    self.n += d;\n"
            "    return self.n;\n"
            "  }\n"
            "}\n"
            "func nested_index(ignored: int): int {\n"
            "  let counters = [ProbeNestedCounter { n: 1 }];\n"
            "  let i = 0;\n"
            "  let text = str(counters[i].bump(3));\n"
            "  return text.length() + counters[0].n;\n"
            "}\nnested_index\n",
            {0}, [](long long) -> long long { return 5; },
            "nested_index");
        const bool cmp_eq_ok = probe_expression(
            "func cmp_eq(n: int): int {\n"
            "  let x = n;\n"
            "  let y = 2;\n"
            "  return x == y ? 1 : 0;\n"
            "}\ncmp_eq\n",
            {2, 3}, [](long long n) -> long long { return n == 2 ? 1 : 0; });
        const bool cmp_lt_ok = probe_expression(
            "func cmp_lt(n: int): int {\n"
            "  let x = n;\n"
            "  let y = 2;\n"
            "  return x < y ? 1 : 0;\n"
            "}\ncmp_lt\n",
            {1, 3}, [](long long n) -> long long { return n < 2 ? 1 : 0; });
        const bool text_compare_ok = probe_expression(
            "func same_text(ignored: int): int {\n"
            "  if \"a\" == \"a\" { return 1; }\n"
            "  return 0;\n"
            "}\nsame_text\n",
            {0}, [](long long) -> long long { return 1; });
        const bool handler_ok = probe_expression(
            "func risky(n: int): int {\n"
            "  let v = (n < 0 ? fail!(\"bad\") : n) on error(e) {\n"
            "    return -1;\n"
            "  };\n"
            "  return v;\n"
            "}\nrisky\n",
            {-1}, [](long long) -> long long { return -1; });
        const bool cross_fail_ok = probe_expression(
            "func boom(n: int): int {\n"
            "  if n < 0 { fail!(\"bad\"); }\n"
            "  return n;\n"
            "}\n"
            "func guarded(n: int): int {\n"
            "  let v = boom(n) on error(e) { return -1; };\n"
            "  return v;\n"
            "}\nguarded\n",
            {-1}, [](long long) -> long long { return -1; });
        const bool pass_ok = probe_expression(
            "func nested(n: int): int {\n"
            "  let v = ((n < 0 ? fail!(\"bad\") : n) on error(e) {\n"
            "    pass!;\n"
            "    return -1;\n"
            "  }) on error(e2) {\n"
            "    return -2;\n"
            "  };\n"
            "  return v;\n"
            "}\nnested\n",
            {-1}, [](long long) -> long long { return -2; });
        const bool iterate_list_ok = probe_expression(
            "func sum_list(n: int): int {\n"
            "  let total = 0;\n"
            "  for x in [n, 2, 3] { total += x; }\n"
            "  return total;\n"
            "}\nsum_list\n",
            {1}, [](long long) -> long long { return 6; }, "iterate_list");
        const bool iterate_dict_ok = probe_expression(
            "func dict_total(ignored: int): int {\n"
            "  let d = {\"a\": 1, \"b\": 2};\n"
            "  let total = 0;\n"
            "  for (k, v) in d { total += v; }\n"
            "  return total;\n"
            "}\ndict_total\n",
            {0}, [](long long) -> long long { return 3; }, "iterate_dict");
        const bool match_ok = probe_expression(
            "func classify(n: int): int {\n"
            "  return match (n) { case 1 => 10; case _ => 20; };\n"
            "}\nclassify\n",
            {1, 2},
            [](long long n) -> long long { return n == 1 ? 10 : 20; }, "match");
        const bool destructure_ok = probe_expression(
            "func first_of(n: int): int { let (a, b) = (n, 2); return a; }\n"
            "first_of\n",
            {7}, [](long long n) -> long long { return n; }, "destructure");
        const bool slot_reuse_ok = probe_expression(
            "func boxreuse(n: int): int {\n"
            "  let a = n;\n"
            "  let b = a;\n"
            "  a += 3;\n"
            "  return b * 1000 + a;\n"
            "}\nboxreuse\n",
            {7, 5000},
            [](long long n) -> long long { return n * 1000 + (n + 3); },
            "slot_reuse");
        const bool interned_reuse_ok = probe_expression(
            "func singleton_reuse(n: int): int {\n"
            "  let a = 1;\n"
            "  a += n;\n"
            "  return a;\n"
            "}\nsingleton_reuse\n",
            {1, 200}, [](long long n) -> long long { return 1 + n; },
            "singleton_reuse");
        const bool bitnot_ok = probe_expression(
            "func invert(n: int): int { return ~n; }\ninvert\n",
            {0}, [](long long) -> long long { return -1; });
        const bool self_append_ok = probe_expression(
            "func concat_at(n: int): int {\n"
            "  let xs = [n];\n"
            "  xs += [7];\n"
            "  return xs[1];\n"
            "}\nconcat_at\n",
            {3}, [](long long) -> long long { return 7; });
        const bool dynamic_index_ok = probe_expression(
            "func set_var(n: int): int {\n"
            "  let xs = [1, 2];\n"
            "  let i = n;\n"
            "  xs[i] = 9;\n"
            "  return xs[n];\n"
            "}\nset_var\n",
            {0, 1}, [](long long) -> long long { return 9; });
        const bool dynamic_compound_ok = probe_expression(
            "func add_at(n: int): int {\n"
            "  let xs = [1, 2];\n"
            "  let i = n;\n"
            "  xs[i] += 5;\n"
            "  return xs[n];\n"
            "}\nadd_at\n",
            {0}, [](long long) -> long long { return 6; });
        const bool dynamic_incdec_ok = probe_expression(
            "func post_at(n: int): int {\n"
            "  let xs = [1, 2];\n"
            "  let i = n;\n"
            "  xs[i]++;\n"
            "  return xs[n];\n"
            "}\npost_at\n",
            {1}, [](long long) -> long long { return 3; });
        const bool spread_method_ok = probe_expression(
            "struct Pair {\n"
            "  func add(self, a: int, b: int): int { return a + b; }\n"
            "}\n"
            "func call_method_spread(n: int): int {\n"
            "  let p = Pair {};\n"
            "  let xs = [n, 2];\n"
            "  return p.add(...xs);\n"
            "}\ncall_method_spread\n",
            {4}, [](long long) -> long long { return 6; });
        const bool slice_write_ok = probe_expression(
            "func slice_set(n: int): int {\n"
            "  let xs = [1, 2, 3];\n"
            "  xs[0:2] = [n, n];\n"
            "  return xs[0];\n"
            "}\nslice_set\n",
            {7}, [](long long n) -> long long { return n; });
        const bool append_self_ok = probe_expression(
            "func append_at(n: int): int {\n"
            "  let xs = [n];\n"
            "  xs = xs.append(7);\n"
            "  return xs[1];\n"
            "}\nappend_at\n",
            {1}, [](long long) -> long long { return 7; });
        const bool pass_across_ok = probe_expression(
            "func inner(n: int): int {\n"
            "  if n < 0 { fail!(\"x\"); }\n"
            "  return n;\n"
            "}\n"
            "func middle(n: int): int {\n"
            "  let v = inner(n) on error(e) { pass!; return -1; };\n"
            "  return v;\n"
            "}\n"
            "func outer(n: int): int {\n"
            "  let v = middle(n) on error(e) { return -2; };\n"
            "  return v;\n"
            "}\nouter\n",
            {-1}, [](long long) -> long long { return -2; });
        const bool recover_ok = probe_expression(
            "func recover_probe(n: int): int {\n"
            "  let v = (n < 0 ? fail!(\"bad\") : n) on error(e) {\n"
            "    recover!(42);\n"
            "  };\n"
            "  return v;\n"
            "}\nrecover_probe\n",
            {-1, 5},
            [](long long n) -> long long { return n < 0 ? 42 : n; });
        const bool switch_ok = probe_expression(
            "func choose(n: int): int {\n"
            "  switch (n) {\n"
            "    case 1 => { return 10; }\n"
            "    case 2 => { return 20; }\n"
            "    default => { return 30; }\n"
            "  }\n"
            "}\nchoose\n",
            {1, 2, 3},
            [](long long n) -> long long {
                return n == 1 ? 10 : (n == 2 ? 20 : 30);
            });
        const bool tail_ok = probe_expression(
            "func tail_id(n: int): int { return int(n); }\n"
            "tail_id\n",
            {123}, [](long long n) -> long long { return n; });
        const bool is_type_ok = probe_expression(
            "func kind(n: int): int {\n"
            "  if n is int { return 1; }\n"
            "  return 0;\n"
            "}\nkind\n",
            {3}, [](long long) -> long long { return 1; });
        const bool detail_type_ok = probe_expression(
            "func detail(ignored: int): int {\n"
            "  let xs = [1];\n"
            "  if xs is list<int> { return 1; }\n"
            "  return 0;\n"
            "}\ndetail\n",
            {0}, [](long long) -> long long { return 1; });
        const bool check_type_ok = probe_expression(
            "func checked(n: int): int { let x: int = n; return x; }\n"
            "checked\n",
            {3}, [](long long n) -> long long { return n; });
        const bool const_key_ok = probe_expression(
            "func pick_const(ignored: int): int {\n"
            "  let m = {\"a\": 1};\n"
            "  return m[\"a\"];\n"
            "}\npick_const\n",
            {0}, [](long long) -> long long { return 1; });
        const bool compound_index_ok = probe_expression(
            "func bump_at(n: int): int {\n"
            "  let xs = [n];\n"
            "  xs[0] += 2;\n"
            "  return xs[0];\n"
            "}\nbump_at\n",
            {1}, [](long long n) -> long long { return n + 2; });
        const bool incdec_index_ok = probe_expression(
            "func post_at(n: int): int {\n"
            "  let xs = [n];\n"
            "  xs[0]++;\n"
            "  return xs[0];\n"
            "}\npost_at\n",
            {1}, [](long long n) -> long long { return n + 1; });
        const bool string_ok = probe_expression(
            "func pick_text(ignored: int): int {\n"
            "  let m = {\"a\": 1};\n"
            "  let k = \"a\";\n"
            "  return m[k];\n"
            "}\npick_text\n",
            {0}, [](long long) -> long long { return 1; });
        const bool not_ok = probe_expression(
            "func sign(n: int): int {\n"
            "  if !(n > 0) { return -1; }\n"
            "  return 1;\n"
            "}\nsign\n",
            {0, 1},
            [](long long n) -> long long { return n > 0 ? 1 : -1; });
        if (!cross_fail_ok || !pass_ok || !handler_ok || !loop_ok ||
            !bits_ok || !stack_ok || !arithmetic_ok || !slots_ok ||
            !list_ok ||
            !dict_ok ||
            !dynamic_index_ok || !dynamic_compound_ok ||
            !dynamic_incdec_ok || !spread_method_ok || !slice_write_ok ||
            !append_self_ok || !pass_across_ok ||
            !recover_ok ||
            !index_write_ok || !self_index_ok || !self_slice_ok ||
            !self_ref_ok || !inplace_slice_ok || !nested_index_ok ||
            !cmp_eq_ok || !cmp_lt_ok || !text_compare_ok || !bitnot_ok ||
            !self_append_ok || !switch_ok || !tail_ok || !is_type_ok ||
            !detail_type_ok || !check_type_ok || !const_key_ok ||
            !compound_index_ok || !incdec_index_ok || !string_ok ||
            !not_ok || !incdec_ok || !param_inc_ok ||
            !param_add_ok || !fused_ok || !iterate_list_ok ||
            !iterate_dict_ok || !match_ok || !destructure_ok ||
            !slot_reuse_ok || !interned_reuse_ok) {
            std::fprintf(stderr, "extra lowering probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *closure = nullptr;
        std::string closure_error;
        const bool made = script_eval(
            "func make(n: int) {\n"
            "  return func() { return n; };\n"
            "}\nmake(5)\n",
            options, closure, closure_error);
        if (!made || !closure || closure->type != T_func) {
            std::fprintf(stderr, "closure probe failed to compile: %s\n",
                         closure_error.c_str());
            ok = false;
        } else {
            ski::intrusive_ptr<function_def> closure_def =
                ((struct func_value_t *)closure)->def;
            if (!run_call_path(closure, closure_def, {}, 5,
                               closure_error)) {
                std::fprintf(stderr, "closure probe failed: %s\n",
                             closure_error.c_str());
                ok = false;
            }
        }
        freeval(closure);
    }
    if (ok) {
        struct value_t *method_value = nullptr;
        std::string method_error;
        const bool made = script_eval(
            "struct Box {\n"
            "  n: int;\n"
            "  func add(self, d: int): int { return self.n + d; }\n"
            "}\n"
            "func make_box(n: int) { return Box { n: n }; }\n"
            "make_box(40).add\n",
            options, method_value, method_error);
        if (!made || !method_value || method_value->type != T_method) {
            std::fprintf(stderr, "method probe failed to compile: %s\n",
                         method_error.c_str());
            ok = false;
        } else {
            struct method_value_t *method =
                (struct method_value_t *)method_value;
            if (!run_call_path(method_value, method->method,
                               {newintval(2)}, 42, method_error)) {
                std::fprintf(stderr, "method probe failed: %s\n",
                             method_error.c_str());
                ok = false;
            }
        }
        freeval(method_value);
    }
    if (ok) {
        struct value_t *float_fn = nullptr;
        std::string float_error;
        const bool made = script_eval(
            "func fp(n: int): float {\n"
            "  let x: float = 0.0;\n"
            "  if n > 0 { x = 3.5; } else { x = -4.0; }\n"
            "  let y: float = x / 2.0 + 1.5;\n"
            "  return y;\n"
            "}\nfp\n",
            options, float_fn, float_error);
        bool float_ok = made && float_fn && float_fn->type == T_func;
        if (float_ok) {
            ski::intrusive_ptr<function_def> def =
                ((struct func_value_t *)float_fn)->def;
            ski::bc::BytecodeIrPtr ir = ski_vm_prepare_function_body(def);
            float_ok = ir && ir->scalar_plan.eligible;
            for (const long long input : {2LL, -2LL}) {
                if (!float_ok)
                    break;
                const double expected =
                    (input > 0 ? 3.5 : -4.0) / 2.0 + 1.5;
                struct value_t *vm_result =
                    call_value_args(float_fn, {newintval(input)});
                struct value_t *native_result = nullptr;
                if (!run_native(*ir, {newintval(input)}, native_result,
                                float_error)) {
                    std::fprintf(stderr, "float probe lowering failed: %s\n",
                                 float_error.c_str());
                    float_ok = false;
                } else if (!native_result ||
                           native_result->type != T_float ||
                           ((struct float_value_t *)native_result)->value !=
                               expected) {
                    std::fprintf(stderr, "native float mismatch\n");
                    float_ok = false;
                }
                if (!vm_result || vm_result->type != T_float ||
                    ((struct float_value_t *)vm_result)->value != expected) {
                    std::fprintf(stderr, "vm float mismatch\n");
                    float_ok = false;
                }
                freeval(vm_result);
                freeval(native_result);
            }
        } else {
            std::fprintf(stderr, "float probe compile failed: %s\n",
                         float_error.c_str());
        }
        freeval(float_fn);
        if (!float_ok) {
            std::fprintf(stderr, "float scalar probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        auto probe_scalar = [&](const std::string &source,
                                std::vector<struct value_t *> inputs,
                                int expected_type, long long expected,
                                const char *label) -> bool {
            struct value_t *fn = nullptr;
            std::string probe_error;
            bool good = script_eval(source, options, fn, probe_error) && fn &&
                        fn->type == T_func;
            if (!good) {
                std::fprintf(stderr, "%s compile failed: %s\n", label,
                             probe_error.c_str());
            } else {
                ski::intrusive_ptr<function_def> def =
                    ((struct func_value_t *)fn)->def;
                ski::bc::BytecodeIrPtr ir =
                    ski_vm_prepare_function_body(def);
                good = ir && ir->scalar_plan.eligible;
                if (!good)
                    std::fprintf(stderr, "%s missing scalar plan\n", label);
                for (std::size_t i = 0; good && i < 1; ++i) {
                    struct value_t *native_result = nullptr;
                    if (!run_native(*ir, inputs, native_result,
                                    probe_error)) {
                        std::fprintf(stderr,
                                     "%s lowering failed: %s\n", label,
                                     probe_error.c_str());
                        good = false;
                    } else if (!native_result ||
                               native_result->type != expected_type) {
                        std::fprintf(stderr, "%s type mismatch\n", label);
                        good = false;
                    } else {
                        long long actual = 0;
                        if (expected_type == T_int)
                            actual = ((struct int_value_t *)native_result)
                                         ->value;
                        else if (expected_type == T_byte)
                            actual = ((struct byte_value_t *)native_result)
                                         ->value;
                        else if (expected_type == T_bool)
                            actual = ((struct bool_value_t *)native_result)
                                             ->value
                                         ? 1
                                         : 0;
                        else if (expected_type == T_char)
                            actual = ((struct char_value_t *)native_result)
                                         ->value;
                        if (actual != expected) {
                            std::fprintf(stderr,
                                         "%s value mismatch want=%lld "
                                         "got=%lld\n",
                                         label, expected, actual);
                            good = false;
                        }
                    }
                    freeval(native_result);
                }
            }
            freeval(fn);
            for (struct value_t *input : inputs)
                freeval(input);
            return good;
        };
        const bool char_ok = probe_scalar(
            "func char_lt(a: char, b: char): bool { return a < b; }\n"
            "char_lt\n",
            {newcharval('a'), newcharval('b')}, T_bool, 1, "char_lt");
        const bool byte_add_ok = probe_scalar(
            "func byte_add(a: byte, b: byte): byte { return a + b; }\n"
            "byte_add\n",
            {newbyteval(250), newbyteval(10)}, T_byte, 4, "byte_add");
        const bool byte_mix_ok = probe_scalar(
            "func byte_mix(a: byte, b: int): int { return a + b; }\n"
            "byte_mix\n",
            {newbyteval(250), newintval(10)}, T_int, 260, "byte_mix");
        const bool byte_shift_ok = probe_scalar(
            "func byte_shift(a: byte, b: byte): byte { return a << b; }\n"
            "byte_shift\n",
            {newbyteval(3), newbyteval(4)}, T_byte, 48, "byte_shift");
        const bool byte_neg_ok = probe_scalar(
            "func byte_neg(a: byte): byte { return -a; }\nbyte_neg\n",
            {newbyteval(1)}, T_byte, 255, "byte_neg");
        const bool byte_not_ok = probe_scalar(
            "func byte_not(a: byte): byte { return ~a; }\nbyte_not\n",
            {newbyteval(1)}, T_byte, 254, "byte_not");
        const bool char_not_ok = probe_scalar(
            "func char_not(a: char): bool { return !a; }\nchar_not\n",
            {newcharval('a')}, T_bool, 0, "char_not");
        const bool byte_cmp_ok = probe_scalar(
            "func byte_cmp(a: byte, b: int): bool { return a < b; }\n"
            "byte_cmp\n",
            {newbyteval(200), newintval(300)}, T_bool, 1, "byte_cmp");
        const bool inferred_locals_ok = probe_scalar(
            "func inferred_locals(a: int, b: int): int {\n"
            "  let sum = a + b;\n"
            "  let prod = sum * 2;\n"
            "  let neg = -a;\n"
            "  let ok = prod > a;\n"
            "  let picked = ok ? (prod + neg) : (prod - b);\n"
            "  return picked;\n"
            "}\ninferred_locals\n",
            {newintval(2), newintval(3)}, T_int, 8, "inferred_locals");
        const bool inferred_return_ok = probe_scalar(
            "func inferred_return(a: int, b: int) {\n"
            "  let sum = a + b;\n"
            "  return sum * 2;\n"
            "}\ninferred_return\n",
            {newintval(2), newintval(3)}, T_int, 10,
            "inferred_return");
        const bool inferred_params_ok = probe_scalar(
            "func inferred_params(a, b) {\n"
            "  let sum = a + b;\n"
            "  return sum * 2;\n"
            "}\ninferred_params\n",
            {newintval(2), newintval(3)}, T_int, 10,
            "inferred_params");
        const bool struct_fields_ok = probe_scalar(
            "struct LocalPoint { x: int; y: int; }\n"
            "func struct_fields(n: int): int {\n"
            "  let p = LocalPoint { x: 1, y: 2 };\n"
            "  let total = 0;\n"
            "  let i = 0;\n"
            "  while (i < n) {\n"
            "    total = total + p.x + p.y;\n"
            "    i += 1;\n"
            "  }\n"
            "  return total;\n"
            "}\nstruct_fields\n",
            {newintval(4)}, T_int, 12, "struct_fields");

        auto generic_only = [&](const std::string &source,
                                const char *label) -> bool {
            struct value_t *fn = nullptr;
            std::string probe_error;
            bool good = script_eval(source, options, fn, probe_error) && fn &&
                        fn->type == T_func;
            if (good) {
                ski::intrusive_ptr<function_def> def =
                    ((struct func_value_t *)fn)->def;
                ski::bc::BytecodeIrPtr ir =
                    ski_vm_prepare_function_body(def);
                good = ir && !ir->scalar_plan.eligible;
            }
            if (!good)
                std::fprintf(stderr, "%s unexpectedly got scalar plan\n",
                             label);
            freeval(fn);
            return good;
        };
        const bool defer_boundary_ok = generic_only(
            "func with_defer(n: int): int {\n"
            "  let out: int = n;\n"
            "  defer out = out + 1;\n"
            "  return out;\n"
            "}\nwith_defer\n",
            "defer-boundary");
        const bool handler_boundary_ok = generic_only(
            "func with_handler(n: int): int {\n"
            "  let v = (n < 0 ? fail!(\"bad\") : n) on error(e) {\n"
            "    recover!(42);\n"
            "  };\n"
            "  return v;\n"
            "}\nwith_handler\n",
            "handler-boundary");
        const bool closure_boundary_ok = generic_only(
            "func make_closure(n: int) {\n"
            "  return func() { return n; };\n"
            "}\nmake_closure\n",
            "closure-boundary");
        const bool mixed_return_boundary_ok = generic_only(
            "func mixed_return(flag: bool) {\n"
            "  if flag { return 1; }\n"
            "  return 1.5;\n"
            "}\nmixed_return\n",
            "mixed-return-boundary");
        const bool explicit_any_boundary_ok = generic_only(
            "func explicit_any(x: any): any { return x; }\n"
            "explicit_any\n",
            "explicit-any-boundary");
        const bool struct_write_boundary_ok = generic_only(
            "struct LocalWritePoint { x: int; y: int; }\n"
            "func struct_write(n: int): int {\n"
            "  let p = LocalWritePoint { x: 1, y: 2 };\n"
            "  p.x = n;\n"
            "  return p.x + p.y;\n"
            "}\nstruct_write\n",
            "struct-write-boundary");
        bool recursive_plan_ok = false;
        {
            struct value_t *fn = nullptr;
            std::string recursive_error;
            recursive_plan_ok = script_eval(
                "func recursive(n) {\n"
                "  if (n < 2) { return n; }\n"
                "  return recursive(n - 1) + recursive(n - 2);\n"
                "}\nrecursive\n",
                options, fn, recursive_error) && fn && fn->type == T_func;
            if (recursive_plan_ok) {
                ski::intrusive_ptr<function_def> def =
                    ((struct func_value_t *)fn)->def;
                ski::bc::BytecodeIrPtr ir =
                    ski_vm_prepare_function_body(def);
                recursive_plan_ok =
                    ir && ir->scalar_plan.eligible &&
                    ir->scalar_plan.params.size() == 1 &&
                    ir->scalar_plan.params[0].kind ==
                        ski::bc::ScalarKind::Int &&
                    ir->scalar_plan.return_kind ==
                        ski::bc::ScalarKind::Int;
                if (!recursive_plan_ok)
                    std::fprintf(stderr,
                                 "recursive unannotated scalar plan missing\n");
            }
            freeval(fn);
        }
        bool global_index_plan_ok = false;
        {
            struct value_t *fn = nullptr;
            std::string index_error;
            script_eval_options p7_options = options;
            p7_options.isolated_scope = false;
            global_index_plan_ok = script_eval(
                "let p7_mapping = {\"key\": 3, \"other\": 5};\n"
                "let p7_xs = [10, 20, 30];\n"
                "func p7_read(n: int): int {\n"
                "  let total = 0;\n"
                "  let i = 0;\n"
                "  while (i < n) {\n"
                "    total = total + p7_mapping[\"key\"] + p7_xs[1];\n"
                "    i += 1;\n"
                "  }\n"
                "  return total;\n"
                "}\nlet p7_warm = p7_read(1);\np7_read\n",
                p7_options, fn, index_error) && fn && fn->type == T_func;
            if (global_index_plan_ok) {
                ski::intrusive_ptr<function_def> def =
                    ((struct func_value_t *)fn)->def;
                ski::bc::BytecodeIrPtr ir =
                    ski_vm_prepare_function_body(def);
                global_index_plan_ok =
                    ir && ir->scalar_plan.eligible;
                if (!global_index_plan_ok)
                    std::fprintf(stderr,
                                 "global index scalar plan missing\n");
            }
            freeval(fn);
        }
        bool value_method_plan_ok = false;
        {
            struct value_t *pair = nullptr;
            std::string method_plan_error;
            script_eval_options p8_options = options;
            p8_options.isolated_scope = false;
            value_method_plan_ok = script_eval(
                "struct ValueMethodBox {\n"
                "  n: int;\n"
                "}\n"
                "impl ValueMethodBox {\n"
                "  func add(self, d) { return self.n + d; }\n"
                "  func bump(&self, d: int): int {\n"
                "    self.n += d;\n"
                "    return self.n;\n"
                "  }\n"
                "  func label(self): string { return \"box\"; }\n"
                "}\n"
                "func value_method_run(count) {\n"
                "  let b = ValueMethodBox { n: 2 };\n"
                "  let total = 0;\n"
                "  let i = 0;\n"
                "  while (i < count) {\n"
                "    total = total + b.add(3);\n"
                "    i += 1;\n"
                "  }\n"
                "  return total;\n"
                "}\n"
                "[value_method_run, ValueMethodBox { n: 4 }]\n",
                p8_options, pair, method_plan_error) && pair &&
                pair->type == T_list &&
                ((struct list_value_t *)pair)->payload &&
                ((struct list_value_t *)pair)->payload->items.size() == 2;
            struct value_t *run_fn = nullptr;
            struct value_t *box_value = nullptr;
            if (value_method_plan_ok) {
                auto *items = &((struct list_value_t *)pair)
                                  ->payload->items;
                run_fn = (*items)[0];
                box_value = (*items)[1];
                value_method_plan_ok =
                    run_fn && run_fn->type == T_func && box_value &&
                    box_value->type == T_struct;
            }
            ski::intrusive_ptr<function_def> add_method;
            ski::intrusive_ptr<function_def> bump_method;
            ski::intrusive_ptr<function_def> label_method;
            ski::bc::BytecodeIrPtr run_ir;
            ski::bc::BytecodeIrPtr add_ir;
            if (value_method_plan_ok) {
                struct_def *def =
                    ((struct struct_value_t *)box_value)->def;
                add_method = structtype_method(def, "add");
                bump_method = structtype_method(def, "bump");
                label_method = structtype_method(def, "label");
                run_ir = ski_vm_prepare_function_body(
                    ((struct func_value_t *)run_fn)->def);
                if (add_method)
                    add_ir = ski_vm_prepare_function_body(add_method);
                uint32_t fields = 0;
                value_method_plan_ok =
                    def && add_method && bump_method && label_method &&
                    run_ir && run_ir->scalar_plan.eligible && add_ir &&
                    ski::bc::scalar_plan_flattened_method(
                        *add_ir, add_ir->scalar_plan, fields) &&
                    fields == 1 && add_ir->scalar_plan.eligible &&
                    add_ir->scalar_plan.params.size() == 2 &&
                    add_ir->scalar_plan.params[0].kind ==
                        ski::bc::ScalarKind::Int &&
                    add_ir->scalar_plan.params[1].kind ==
                        ski::bc::ScalarKind::Int &&
                    add_ir->scalar_plan.return_kind ==
                        ski::bc::ScalarKind::Int;
                ski::bc::BytecodeIrPtr bump_ir =
                    bump_method ? ski_vm_prepare_function_body(bump_method)
                                : nullptr;
                ski::bc::BytecodeIrPtr label_ir =
                    label_method ? ski_vm_prepare_function_body(label_method)
                                 : nullptr;
                value_method_plan_ok =
                    value_method_plan_ok && bump_ir && label_ir &&
                    !bump_ir->scalar_plan.eligible &&
                    !label_ir->scalar_plan.eligible;
                if (!value_method_plan_ok) {
                    std::fprintf(stderr,
                                 "readonly value receiver method scalar plan "
                                 "missing\n");
                }
            }
            if (value_method_plan_ok && run_fn && add_ir) {
                compiled_provider compiled;
                std::string compile_error;
                if (!compile_provider(
                        {run_ir.get(), add_ir.get()}, compiled,
                        compile_error)) {
                    std::fprintf(stderr,
                                 "value method provider failed: %s\n",
                                 compile_error.c_str());
                    value_method_plan_ok = false;
                } else {
                    ski::aot::set_active_native_provider(
                        compiled.provider.get());
                    struct value_t *native_result = call_value_args(
                        run_fn, {newintval(5)});
                    ski::aot::set_active_native_provider(nullptr);
                    struct value_t *vm_result = call_value_args(
                        run_fn, {newintval(5)});
                    const long long native_value =
                        native_result && native_result->type == T_int
                            ? ((struct int_value_t *)native_result)->value
                            : -1;
                    const long long vm_value =
                        vm_result && vm_result->type == T_int
                            ? ((struct int_value_t *)vm_result)->value
                            : -2;
                    if (native_value != 25 || vm_value != 25) {
                        std::fprintf(stderr,
                                     "value method result mismatch vm=%lld "
                                     "native=%lld\n",
                                     vm_value, native_value);
                        value_method_plan_ok = false;
                    }
                    freeval(native_result);
                    freeval(vm_result);
                    std::error_code ec;
                    std::filesystem::remove_all(compiled.directory, ec);
                }
            }
            freeval(pair);
        }
        bool untyped_direct_plan_ok = false;
        {
            struct value_t *pair = nullptr;
            std::string direct_error;
            untyped_direct_plan_ok = script_eval(
                "func add_untyped(a, b) { return a + b; }\n"
                "func calc_untyped(a, b) {\n"
                "  return add_untyped(a, b) * 2;\n"
                "}\n"
                "[calc_untyped, add_untyped]\n",
                options, pair, direct_error) && pair && pair->type == T_list &&
                ((struct list_value_t *)pair)->payload &&
                ((struct list_value_t *)pair)->payload->items.size() == 2;
            struct value_t *calc_fn = nullptr;
            struct value_t *add_fn = nullptr;
            if (untyped_direct_plan_ok) {
                auto *items = &((struct list_value_t *)pair)
                                  ->payload->items;
                calc_fn = (*items)[0];
                add_fn = (*items)[1];
                untyped_direct_plan_ok =
                    calc_fn && calc_fn->type == T_func && add_fn &&
                    add_fn->type == T_func;
            }
            if (untyped_direct_plan_ok) {
                ski::bc::BytecodeIrPtr calc_ir = ski_vm_prepare_function_body(
                    ((struct func_value_t *)calc_fn)->def);
                ski::bc::BytecodeIrPtr add_ir = ski_vm_prepare_function_body(
                    ((struct func_value_t *)add_fn)->def);
                untyped_direct_plan_ok =
                    calc_ir && add_ir &&
                    calc_ir->scalar_plan.eligible &&
                    add_ir->scalar_plan.eligible;
                bool direct_desc = false;
                if (calc_ir) {
                    for (const ski::bc::Instr &ins : calc_ir->code) {
                        const ski::bc::Op op =
                            static_cast<ski::bc::Op>(ins.op);
                        if (op != ski::bc::Op::Call ||
                            (ins.flags &
                             ski::bc::kInstrFlagScalarDirectCall) == 0 ||
                            ins.a >= calc_ir->call_descs.size())
                            continue;
                        const ski::bc::CallDesc &desc =
                            calc_ir->call_descs[ins.a];
                        if (desc.scalar_direct &&
                            desc.scalar_return_kind ==
                                static_cast<uint8_t>(
                                    ski::bc::ScalarKind::Int) &&
                            desc.scalar_param_kinds.size() == 2 &&
                            desc.scalar_param_kinds[0] ==
                                static_cast<uint8_t>(
                                    ski::bc::ScalarKind::Int) &&
                            desc.scalar_param_kinds[1] ==
                                static_cast<uint8_t>(
                                    ski::bc::ScalarKind::Int))
                            direct_desc = true;
                    }
                }
                untyped_direct_plan_ok =
                    untyped_direct_plan_ok && direct_desc;
            }
            if (!untyped_direct_plan_ok)
                std::fprintf(stderr,
                             "untyped direct-call scalar plan missing\n");
            freeval(pair);
        }
        if (!char_ok || !byte_add_ok || !byte_mix_ok ||
            !byte_shift_ok || !byte_neg_ok || !byte_not_ok ||
            !char_not_ok || !byte_cmp_ok || !inferred_locals_ok ||
            !inferred_return_ok || !inferred_params_ok ||
            !struct_fields_ok || !global_index_plan_ok ||
            !value_method_plan_ok ||
            !recursive_plan_ok || !untyped_direct_plan_ok ||
            !defer_boundary_ok || !handler_boundary_ok ||
            !closure_boundary_ok || !mixed_return_boundary_ok ||
            !explicit_any_boundary_ok || !struct_write_boundary_ok) {
            std::fprintf(stderr, "char/byte or boundary scalar probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *fib_fn = nullptr;
        std::string fib_error;
        const bool made = script_eval(
            "func fib(n: int): int {\n"
            "  if (n < 2) { return n; }\n"
            "  return fib(n - 1) + fib(n - 2);\n"
            "}\nfib\n",
            options, fib_fn, fib_error);
        bool fib_ok = made && fib_fn && fib_fn->type == T_func;
        if (!fib_ok) {
            std::fprintf(stderr, "recursive scalar compile failed: %s\n",
                         fib_error.c_str());
        } else {
            ski::intrusive_ptr<function_def> fib_def =
                ((struct func_value_t *)fib_fn)->def;
            ski::bc::BytecodeIrPtr fib_proto =
                ski_vm_prepare_function_body(fib_def);
            fib_ok = fib_proto && fib_proto->scalar_plan.eligible;
            if (!fib_ok)
                std::fprintf(stderr,
                             "recursive scalar probe missing scalar plan\n");
            compiled_provider compiled;
            if (fib_ok &&
                !compile_provider({fib_proto.get()}, compiled, fib_error)) {
                std::fprintf(stderr,
                             "recursive scalar lowering failed: %s\n",
                             fib_error.c_str());
                fib_ok = false;
            }
            if (fib_ok) {
                const long long inputs[] = {0, 1, 2, 5, 10};
                const long long expected[] = {0, 1, 1, 5, 55};
                for (std::size_t i = 0; i < 5 && fib_ok; ++i) {
                    struct value_t *vm_result =
                        call_value_args(fib_fn, {newintval(inputs[i])});
                    ski::aot::set_active_native_provider(
                        compiled.provider.get());
                    struct value_t *native_result = call_value_args(
                        fib_fn, {newintval(inputs[i])});
                    ski::aot::set_active_native_provider(nullptr);
                    const bool match =
                        vm_result && vm_result->type == T_int &&
                        ((struct int_value_t *)vm_result)->value ==
                            expected[i] &&
                        native_result && native_result->type == T_int &&
                        ((struct int_value_t *)native_result)->value ==
                            expected[i];
                    freeval(vm_result);
                    freeval(native_result);
                    if (!match) {
                        std::fprintf(stderr,
                                     "recursive scalar mismatch n=%lld\n",
                                     inputs[i]);
                        fib_ok = false;
                    }
                }
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(fib_fn);
        if (!fib_ok) {
            std::fprintf(stderr, "recursive scalar probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *tail_fn = nullptr;
        std::string tail_error;
        const bool made = script_eval(
            "func sum(n: int, acc: int): int {\n"
            "  if (n <= 0) { return acc; }\n"
            "  return sum(n - 1, acc + 1);\n"
            "}\n"
            "sum\n",
            options, tail_fn, tail_error);
        bool tail_ok = made && tail_fn && tail_fn->type == T_func;
        if (!tail_ok) {
            std::fprintf(stderr, "tail scalar compile failed: %s\n",
                         tail_error.c_str());
        } else {
            ski::intrusive_ptr<function_def> tail_def =
                ((struct func_value_t *)tail_fn)->def;
            ski::bc::BytecodeIrPtr tail_proto =
                ski_vm_prepare_function_body(tail_def);
            tail_ok = tail_proto && tail_proto->scalar_plan.eligible;
            if (!tail_ok)
                std::fprintf(stderr,
                             "tail scalar probe missing scalar plan\n");
            compiled_provider compiled;
            if (tail_ok &&
                !compile_provider({tail_proto.get()}, compiled,
                                  tail_error)) {
                std::fprintf(stderr,
                             "tail scalar lowering failed: %s\n",
                             tail_error.c_str());
                tail_ok = false;
            }
            if (tail_ok) {
                const long long inputs[] = {0, 5, 500};
                for (std::size_t i = 0; i < 3 && tail_ok; ++i) {
                    struct value_t *vm_result = call_value_args(
                        tail_fn, {newintval(inputs[i]), newintval(0)});
                    ski::aot::set_active_native_provider(
                        compiled.provider.get());
                    struct value_t *native_result = call_value_args(
                        tail_fn, {newintval(inputs[i]), newintval(0)});
                    ski::aot::set_active_native_provider(nullptr);
                    const bool match =
                        vm_result && vm_result->type == T_int &&
                        ((struct int_value_t *)vm_result)->value ==
                            inputs[i] &&
                        native_result && native_result->type == T_int &&
                        ((struct int_value_t *)native_result)->value ==
                            inputs[i];
                    freeval(vm_result);
                    freeval(native_result);
                    if (!match) {
                        std::fprintf(stderr,
                                     "tail scalar mismatch n=%lld\n",
                                     inputs[i]);
                        tail_ok = false;
                    }
                }
                if (tail_ok) {
                    ski::aot::set_active_native_provider(
                        compiled.provider.get());
                    struct value_t *deep = call_value_args(
                        tail_fn, {newintval(100000), newintval(0)});
                    ski::aot::set_active_native_provider(nullptr);
                    if (!deep || deep->type != T_int ||
                        ((struct int_value_t *)deep)->value != 100000) {
                        std::fprintf(stderr,
                                     "tail scalar deep mismatch\n");
                        tail_ok = false;
                    }
                    freeval(deep);
                }
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(tail_fn);
        if (!tail_ok) {
            std::fprintf(stderr, "tail scalar probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *direct_pair = nullptr;
        std::string direct_error;
        const bool made = script_eval(
            "func add(a: int, b: int) { return a + b; }\n"
            "func mul(a: int, b: int) { return a * b; }\n"
            "func calc(n: int): int { return add(n, mul(n, 2)) + 1; }\n"
            "[calc, add, mul]\n",
            options, direct_pair, direct_error);
        bool direct_ok = made && direct_pair && direct_pair->type == T_list &&
                         ((struct list_value_t *)direct_pair)->payload &&
                         ((struct list_value_t *)direct_pair)
                                 ->payload->items.size() == 3;
        struct value_t *direct_fn = nullptr;
        struct value_t *direct_add = nullptr;
        struct value_t *direct_mul = nullptr;
        if (direct_ok) {
            auto *items = &((struct list_value_t *)direct_pair)
                                ->payload->items;
            direct_fn = (*items)[0];
            direct_add = (*items)[1];
            direct_mul = (*items)[2];
            direct_ok = direct_fn && direct_fn->type == T_func &&
                        direct_add && direct_add->type == T_func &&
                        direct_mul && direct_mul->type == T_func;
        }
        if (!direct_ok) {
            std::fprintf(stderr, "direct scalar compile failed: %s\n",
                         direct_error.c_str());
        } else {
            ski::bc::BytecodeIrPtr direct_proto = ski_vm_prepare_function_body(
                ((struct func_value_t *)direct_fn)->def);
            ski::bc::BytecodeIrPtr add_proto = ski_vm_prepare_function_body(
                ((struct func_value_t *)direct_add)->def);
            ski::bc::BytecodeIrPtr mul_proto = ski_vm_prepare_function_body(
                ((struct func_value_t *)direct_mul)->def);
            direct_ok = direct_proto && add_proto && mul_proto &&
                        direct_proto->scalar_plan.eligible &&
                        add_proto->scalar_plan.eligible &&
                        mul_proto->scalar_plan.eligible;
            if (!direct_ok)
                std::fprintf(stderr,
                             "direct scalar probe missing scalar plan\n");
            compiled_provider compiled;
            if (direct_ok &&
                !compile_provider({direct_proto.get(), add_proto.get(),
                                   mul_proto.get()},
                                  compiled, direct_error)) {
                std::fprintf(stderr,
                             "direct scalar lowering failed: %s\n",
                             direct_error.c_str());
                direct_ok = false;
            }
            if (direct_ok) {
                const ski_aot_entry *entry = compiled.provider->find(
                    ski::aot::bytecode_ir_fingerprint(*direct_proto));
                direct_ok = entry && entry->entry && entry->scalar_abi;
                if (!direct_ok)
                    std::fprintf(stderr,
                                 "direct scalar ABI was not registered\n");
            }
            if (direct_ok) {
                struct value_t *vm_result =
                    call_value_args(direct_fn, {newintval(10)});
                ski::aot::set_active_native_provider(
                    compiled.provider.get());
                struct value_t *native_result =
                    call_value_args(direct_fn, {newintval(10)});
                ski::aot::set_active_native_provider(nullptr);
                const bool match =
                    vm_result && vm_result->type == T_int &&
                    ((struct int_value_t *)vm_result)->value == 31 &&
                    native_result && native_result->type == T_int &&
                    ((struct int_value_t *)native_result)->value == 31;
                freeval(vm_result);
                freeval(native_result);
                if (!match) {
                    std::fprintf(stderr,
                                 "direct scalar mismatch\n");
                    direct_ok = false;
                }
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(direct_pair);
        if (!direct_ok) {
            std::fprintf(stderr, "direct scalar probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *direct_tail_pair = nullptr;
        std::string direct_tail_error;
        const bool made = script_eval(
            "func sink(n: int, acc: int): int {\n"
            "  if (n <= 0) { return acc; }\n"
            "  return sink(n - 1, acc + 1);\n"
            "}\n"
            "func mid(n: int, acc: int): int {\n"
            "  if (n <= 0) { return sink(0, acc); }\n"
            "  return mid(n - 1, acc + 1);\n"
            "}\n"
            "func continue_after(n: int): int { return mid(n, 5) + 1; }\n"
            "[continue_after, mid, sink]\n",
            options, direct_tail_pair, direct_tail_error);
        bool direct_tail_ok = made && direct_tail_pair &&
                              direct_tail_pair->type == T_list &&
                              ((struct list_value_t *)direct_tail_pair)
                                      ->payload &&
                              ((struct list_value_t *)direct_tail_pair)
                                      ->payload->items.size() == 3;
        struct value_t *direct_tail_fn = nullptr;
        struct value_t *direct_mid = nullptr;
        struct value_t *direct_sink = nullptr;
        if (direct_tail_ok) {
            auto *items = &((struct list_value_t *)direct_tail_pair)
                                ->payload->items;
            direct_tail_fn = (*items)[0];
            direct_mid = (*items)[1];
            direct_sink = (*items)[2];
            direct_tail_ok =
                direct_tail_fn && direct_tail_fn->type == T_func &&
                direct_mid && direct_mid->type == T_func &&
                direct_sink && direct_sink->type == T_func;
        }
        if (!direct_tail_ok) {
            std::fprintf(stderr, "direct-tail scalar compile failed: %s\n",
                         direct_tail_error.c_str());
        } else {
            ski::bc::BytecodeIrPtr fn_proto = ski_vm_prepare_function_body(
                ((struct func_value_t *)direct_tail_fn)->def);
            ski::bc::BytecodeIrPtr mid_proto = ski_vm_prepare_function_body(
                ((struct func_value_t *)direct_mid)->def);
            ski::bc::BytecodeIrPtr sink_proto = ski_vm_prepare_function_body(
                ((struct func_value_t *)direct_sink)->def);
            direct_tail_ok = fn_proto && mid_proto && sink_proto &&
                             fn_proto->scalar_plan.eligible &&
                             mid_proto->scalar_plan.eligible &&
                             sink_proto->scalar_plan.eligible;
            if (!direct_tail_ok)
                std::fprintf(stderr,
                             "direct-tail scalar probe missing scalar plan\n");
            compiled_provider compiled;
            if (direct_tail_ok &&
                !compile_provider({fn_proto.get(), mid_proto.get(),
                                   sink_proto.get()},
                                  compiled, direct_tail_error)) {
                std::fprintf(stderr,
                             "direct-tail scalar lowering failed: %s\n",
                             direct_tail_error.c_str());
                direct_tail_ok = false;
            }
            if (direct_tail_ok) {
                for (const ski::bc::BytecodeIr *ir :
                     {mid_proto.get(), sink_proto.get()}) {
                    const ski_aot_entry *entry =
                        compiled.provider->find(
                            ski::aot::bytecode_ir_fingerprint(*ir));
                    if (!entry || !entry->entry || !entry->scalar_abi) {
                        std::fprintf(
                            stderr,
                            "direct-tail scalar ABI was not registered\n");
                        direct_tail_ok = false;
                    }
                }
            }
            if (direct_tail_ok) {
                struct value_t *vm_result =
                    call_value_args(direct_tail_fn, {newintval(10)});
                ski::aot::set_active_native_provider(
                    compiled.provider.get());
                struct value_t *native_result =
                    call_value_args(direct_tail_fn, {newintval(10)});
                struct value_t *native_mid = call_value_args(
                    direct_mid, {newintval(100000), newintval(0)});
                ski::aot::set_active_native_provider(nullptr);
                const bool match =
                    vm_result && vm_result->type == T_int &&
                    ((struct int_value_t *)vm_result)->value == 16 &&
                    native_result && native_result->type == T_int &&
                    ((struct int_value_t *)native_result)->value == 16 &&
                    native_mid && native_mid->type == T_int &&
                    ((struct int_value_t *)native_mid)->value == 100000;
                freeval(vm_result);
                freeval(native_result);
                freeval(native_mid);
                if (!match) {
                    std::fprintf(stderr,
                                 "direct-tail scalar mismatch\n");
                    direct_tail_ok = false;
                }
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(direct_tail_pair);
        if (!direct_tail_ok) {
            std::fprintf(stderr, "direct-tail scalar probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *guard_pair = nullptr;
        std::string guard_error;
        const bool made = script_eval(
            "func other(n: int): int { return 500 + n; }\n"
            "func f(n: int): int {\n"
            "  if (n <= 0) { return 1; }\n"
            "  return f(n - 1) + 1;\n"
            "}\n"
            "let g = f;\n"
            "f = other;\n"
            "[g, other]\n",
            options, guard_pair, guard_error);
        bool guard_ok = made && guard_pair && guard_pair->type == T_list &&
                        ((struct list_value_t *)guard_pair)->payload &&
                        ((struct list_value_t *)guard_pair)
                                ->payload->items.size() == 2;
        struct value_t *guard_fn = nullptr;
        struct value_t *other_val = nullptr;
        if (guard_ok) {
            auto *items = &((struct list_value_t *)guard_pair)
                                ->payload->items;
            guard_fn = (*items)[0];
            other_val = (*items)[1];
            guard_ok = guard_fn && guard_fn->type == T_func &&
                       other_val && other_val->type == T_func;
        }
        if (!guard_ok) {
            std::fprintf(stderr, "recursive scalar guard compile failed: %s\n",
                         guard_error.c_str());
        } else {
            ski::intrusive_ptr<function_def> guard_def =
                ((struct func_value_t *)guard_fn)->def;
            ski::bc::BytecodeIrPtr guard_proto =
                ski_vm_prepare_function_body(guard_def);
            ski::intrusive_ptr<function_def> other_def =
                ((struct func_value_t *)other_val)->def;
            ski::bc::BytecodeIrPtr other_proto =
                ski_vm_prepare_function_body(other_def);
            guard_ok = guard_proto && guard_proto->scalar_plan.eligible &&
                       other_proto;
            if (!guard_ok)
                std::fprintf(stderr,
                             "recursive scalar guard missing scalar plan\n");
            compiled_provider compiled;
            if (guard_ok &&
                !compile_provider({guard_proto.get(), other_proto.get()},
                                  compiled, guard_error)) {
                std::fprintf(stderr,
                             "recursive scalar guard lowering failed: %s\n",
                             guard_error.c_str());
                guard_ok = false;
            }
            if (guard_ok) {
                struct value_t *vm_result =
                    call_value_args(guard_fn, {newintval(3)});
                ski::aot::set_active_native_provider(
                    compiled.provider.get());
                struct value_t *native_result =
                    call_value_args(guard_fn, {newintval(3)});
                ski::aot::set_active_native_provider(nullptr);
                const bool match =
                    vm_result && vm_result->type == T_int &&
                    ((struct int_value_t *)vm_result)->value == 503 &&
                    native_result && native_result->type == T_int &&
                    ((struct int_value_t *)native_result)->value == 503;
                freeval(vm_result);
                freeval(native_result);
                if (!match) {
                    std::fprintf(stderr,
                                 "recursive scalar guard mismatch\n");
                    guard_ok = false;
                }
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(guard_pair);
        if (!guard_ok) {
            std::fprintf(stderr,
                         "recursive scalar guard probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *work = nullptr;
        std::string work_error;
        const bool made = script_eval(
            "func work(n: int): int {\n"
            "  let t = 0;\n"
            "  while n > 0 { t += n; n -= 1; }\n"
            "  return t;\n"
            "}\nwork\n",
            options, work, work_error);
        if (!made || !work || work->type != T_func ||
            !benchmark_paths(work,
                             ((struct func_value_t *)work)->def)) {
            std::fprintf(stderr, "benchmark probe failed: %s\n",
                         work_error.c_str());
            ok = false;
        } else {
            ski::intrusive_ptr<function_def> work_def =
                ((struct func_value_t *)work)->def;
            ski::bc::BytecodeIrPtr work_proto =
                ski_vm_prepare_function_body(work_def);
            if (!work_proto || !work_proto->scalar_plan.eligible) {
                std::fprintf(stderr,
                             "benchmark probe did not get a scalar plan\n");
                ok = false;
            }
        }
        freeval(work);
    }
    if (ok) {
        struct value_t *maker = nullptr;
        std::string maker_error;
        const bool made = script_eval(
            "func make(n: int) { return func() { return n; }; }\nmake\n",
            options, maker, maker_error);
        if (!made || !maker || maker->type != T_func) {
            std::fprintf(stderr, "closure-maker probe failed to compile: %s\n",
                         maker_error.c_str());
            ok = false;
        } else {
            ski::intrusive_ptr<function_def> maker_def =
                ((struct func_value_t *)maker)->def;
            ski::bc::BytecodeIrPtr maker_proto =
                ski_vm_prepare_function_body(maker_def);
            if (maker_proto && maker_proto->scalar_plan.eligible) {
                std::fprintf(stderr,
                             "closure capture must not get a scalar plan\n");
                ok = false;
            }
            compiled_provider compiled;
            if (!maker_proto ||
                !compile_provider({maker_proto.get()}, compiled,
                                  maker_error)) {
                std::fprintf(stderr, "closure-maker lowering failed: %s\n",
                             maker_error.c_str());
                ok = false;
            } else {
                ski::aot::set_active_native_provider(
                    compiled.provider.get());
                const std::uint64_t before =
                    ski::aot::native_call_count();
                struct value_t *closure =
                    call_value_args(maker, {newintval(5)});
                const bool used =
                    ski::aot::native_call_count() == before + 1;
                struct value_t *result =
                    closure && closure->type == T_func
                        ? call_value_args(closure, {})
                        : nullptr;
                const bool captured =
                    used && result && result->type == T_int &&
                    ((struct int_value_t *)result)->value == 5;
                freeval(result);
                freeval(closure);
                ski::aot::set_active_native_provider(nullptr);
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
                if (!captured) {
                    std::fprintf(stderr,
                                 "native closure creation failed\n");
                    ok = false;
                }
            }
        }
        freeval(maker);
    }
    if (ok) {
        struct value_t *boom = nullptr;
        std::string boom_error;
        const bool made = script_eval(
            "func boom(n: int): int {\n"
            "  if n < 0 { fail!(\"bad\"); }\n"
            "  return n;\n"
            "}\nboom\n",
            options, boom, boom_error);
        if (!made || !boom || boom->type != T_func) {
            ok = false;
        } else {
            ski::intrusive_ptr<function_def> boom_def =
                ((struct func_value_t *)boom)->def;
            ski::bc::BytecodeIrPtr boom_proto =
                ski_vm_prepare_function_body(boom_def);
            compiled_provider compiled;
            if (!boom_proto ||
                !compile_provider({boom_proto.get()}, compiled,
                                  boom_error)) {
                ok = false;
            } else {
                ski::aot::set_active_native_provider(
                    compiled.provider.get());
                struct value_t *good =
                    call_value_args(boom, {newintval(7)});
                bool caught = false;
                struct value_t *bad =
                    call_value_args(boom, {newintval(-1)});
                if (!bad &&
                    active_eval_context().control == EVAL_CONTROL_FAIL) {
                    caught = true;
                    struct value_t *error =
                        ski_vm_take_eval_control(EVAL_CONTROL_FAIL);
                    freeval(error);
                }
                freeval(bad);
                ski::aot::set_active_native_provider(nullptr);
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
                const bool passed =
                    good && good->type == T_int &&
                    ((struct int_value_t *)good)->value == 7 && caught;
                freeval(good);
                if (!passed) {
                    std::fprintf(stderr, "native rethrow probe failed\n");
                    ok = false;
                }
            }
        }
        freeval(boom);
    }
    auto close_defer_probe = [&](const std::string &source,
                                 long long expected) -> bool {
        struct value_t *gen_fn = nullptr;
        std::string defer_error;
        if (!script_eval(source, options, gen_fn, defer_error) || !gen_fn ||
            gen_fn->type != T_func) {
            freeval(gen_fn);
            return false;
        }
        ski::intrusive_ptr<function_def> gen_def =
            ((struct func_value_t *)gen_fn)->def;
        ski::bc::BytecodeIrPtr gen_proto = ski_vm_prepare_function_body(gen_def);
        compiled_provider compiled;
        if (!gen_proto ||
            !compile_provider({gen_proto.get()}, compiled, defer_error)) {
            freeval(gen_fn);
            return false;
        }
        ski::aot::set_active_native_provider(compiled.provider.get());
        struct value_t *gen_value = call_value_args(gen_fn, {});
        generator_ptr gen;
        bool good = gen_value && get_generator_value(gen_value, gen);
        struct value_t *ref_item = nullptr;
        if (good) {
            bool done = false;
            good = generator_next_value(gen, nullptr, ref_item, done) &&
                   !done && ref_item && is_ref_value(ref_item);
        }
        if (good)
            good = generator_close(gen);
        long long seen = -1;
        if (ref_item && is_ref_value(ref_item)) {
            struct value_t *target = ref_iteration_target(ref_item);
            if (target && target->type == T_int)
                seen = ((struct int_value_t *)target)->value;
            freeval(target);
        }
        freeval(ref_item);
        freeval(gen_value);
        ski::aot::set_active_native_provider(nullptr);
        std::error_code ec;
        std::filesystem::remove_all(compiled.directory, ec);
        freeval(gen_fn);
        return good && seen == expected;
    };
    if (ok) {
        const bool flat_ok = close_defer_probe(
            "func gen() {\n"
            "  let r = ref(0);\n"
            "  defer r.* = 1;\n"
            "  defer r.* = 2;\n"
            "  yield r;\n"
            "}\ngen\n",
            1);
        const bool nested_ok = close_defer_probe(
            "func gen() {\n"
            "  let r = ref(0);\n"
            "  {\n"
            "    defer r.* = r.* + 1;\n"
            "    defer r.* = r.* + 10;\n"
            "    yield r;\n"
            "  }\n"
            "}\ngen\n",
            11);
        if (!flat_ok || !nested_ok) {
            std::fprintf(stderr,
                         "generator defer probes: flat=%d nested=%d\n",
                         (int)flat_ok, (int)nested_ok);
            ok = false;
        }
    }
    auto run_generator_probe =
        [&](const std::string &source, const std::vector<long long> &initial,
            const std::vector<long long> &sends,
            const std::vector<long long> &expected,
            bool close_after) -> bool {
        struct value_t *fn = nullptr;
        std::string err;
        if (!script_eval(source, options, fn, err) || !fn ||
            fn->type != T_func) {
            std::fprintf(stderr, "gen eval failed: %s\n", err.c_str());
            freeval(fn);
            return false;
        }
        ski::intrusive_ptr<function_def> def =
            ((struct func_value_t *)fn)->def;
        ski::bc::BytecodeIrPtr ir = ski_vm_prepare_function_body(def);
        compiled_provider compiled;
        if (!ir || !compile_provider({ir.get()}, compiled, err)) {
            std::fprintf(stderr, "gen compile failed: %s\n", err.c_str());
            freeval(fn);
            return false;
        }
        ski::aot::set_active_native_provider(compiled.provider.get());
        std::vector<struct value_t *> initial_args;
        for (long long value : initial)
            initial_args.push_back(newintval(value));
        struct value_t *gen_value =
            call_value_args(fn, std::move(initial_args));
        generator_ptr gen;
        bool ok = gen_value && get_generator_value(gen_value, gen);
        std::vector<long long> got;
        if (ok) {
            for (std::size_t i = 0; i < expected.size(); ++i) {
                struct value_t *item = nullptr;
                bool done = false;
                struct value_t *send =
                    i < sends.size() && sends[i] >= 0
                        ? newintval(sends[i])
                        : nullptr;
                if (!generator_next_value(gen, send, item, done)) {
                    std::fprintf(stderr, "gen next failed at %zu\n", i);
                    freeval(item);
                    ok = false;
                    break;
                }
                if (done) {
                    freeval(item);
                    ok = false;
                    break;
                }
                got.push_back(item && item->type == T_int
                                  ? ((struct int_value_t *)item)->value
                                  : -1);
                freeval(item);
                /* The native frame is suspended: force a collection
                 * before resuming it. */
                collect_cycles(active_scope_context());
            }
            if (ok && close_after)
                ok = generator_close(gen);
            if (ok) {
                struct value_t *item = nullptr;
                bool done = false;
                if (!generator_next_value(gen, nullptr, item, done))
                    ok = false;
                if (!done)
                    ok = false;
                freeval(item);
            }
        }
        freeval(gen_value);
        ski::aot::set_active_native_provider(nullptr);
        std::error_code ec;
        std::filesystem::remove_all(compiled.directory, ec);
        freeval(fn);
        if (got != expected) {
            std::fprintf(stderr, "gen values:");
            for (long long value : got)
                std::fprintf(stderr, " %lld", value);
            std::fprintf(stderr, "\n");
        }
        return ok && got == expected;
    };
    if (ok) {
        const bool count_ok = run_generator_probe(
            "func count(n: int) {\n"
            "  while n > 0 { yield n; n -= 1; }\n"
            "}\ncount\n",
            {3}, {-1, -1, -1}, {3, 2, 1}, false);
        const bool send_ok = run_generator_probe(
            "func echo() {\n"
            "  let x = yield 1;\n"
            "  yield x;\n"
            "}\necho\n",
            {}, {-1, 5}, {1, 5}, false);
        const bool close_ok = run_generator_probe(
            "func forever() { while true { yield 1; } }\nforever\n",
            {}, {-1}, {1}, true);
        if (!count_ok || !send_ok || !close_ok) {
            std::fprintf(stderr,
                         "generator probes: count=%d send=%d close=%d\n",
                         (int)count_ok, (int)send_ok, (int)close_ok);
            ok = false;
        }
    }
    if (ok) {
        struct value_t *mutator = nullptr;
        std::string mut_error;
        const bool made = script_eval(
            "func make_mut(n: int) {\n"
            "  return func() {\n"
            "    n += 2;\n"
            "    n++;\n"
            "    return n;\n"
            "  };\n"
            "}\nmake_mut(1)\n",
            options, mutator, mut_error);
        bool good = made && mutator && mutator->type == T_func;
        if (good) {
            ski::intrusive_ptr<function_def> mut_def =
                ((struct func_value_t *)mutator)->def;
            ski::bc::BytecodeIrPtr mut_proto =
                ski_vm_prepare_function_body(mut_def);
            compiled_provider compiled;
            good = mut_proto &&
                   compile_provider({mut_proto.get()}, compiled,
                                    mut_error);
            if (good) {
                ski::aot::set_active_native_provider(compiled.provider.get());
                const std::uint64_t before = ski::aot::native_call_count();
                long long first = -1;
                long long second = -1;
                struct value_t *result = call_value_args(mutator, {});
                if (result && result->type == T_int)
                    first = ((struct int_value_t *)result)->value;
                freeval(result);
                result = call_value_args(mutator, {});
                if (result && result->type == T_int)
                    second = ((struct int_value_t *)result)->value;
                freeval(result);
                good = first == 4 && second == 7 &&
                       ski::aot::native_call_count() >= before + 2;
                ski::aot::set_active_native_provider(nullptr);
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(mutator);
        if (!good) {
            std::fprintf(stderr, "upvalue mutation probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        /* A subscript place whose base is an upvalue: the native closure must
         * write the &self receiver back through the upvalue cell. */
        struct value_t *place_mut = nullptr;
        std::string place_error;
        const bool made = script_eval(
            "struct PlaceCounter {\n"
            "  n: int;\n"
            "  func bump(&self): int { self.n += 1; return self.n; }\n"
            "}\n"
            "func make_place_mut() {\n"
            "  let xs = [PlaceCounter { n: 1 }];\n"
            "  let i = 0;\n"
            "  return func() {\n"
            "    xs[i].bump();\n"
            "    return xs[i].n;\n"
            "  };\n"
            "}\nmake_place_mut()\n",
            options, place_mut, place_error);
        bool good = made && place_mut && place_mut->type == T_func;
        if (good) {
            ski::intrusive_ptr<function_def> place_def =
                ((struct func_value_t *)place_mut)->def;
            ski::bc::BytecodeIrPtr place_proto =
                ski_vm_prepare_function_body(place_def);
            ski::intrusive_ptr<function_def> bump_def;
            if (struct_def *place_type = structtype_find_struct_by_name(
                    options.package_name.c_str(), "PlaceCounter"))
                bump_def = structtype_method(place_type, "bump");
            ski::bc::BytecodeIrPtr bump_proto =
                bump_def ? ski_vm_prepare_function_body(bump_def) : nullptr;
            std::vector<const ski::bc::BytecodeIr *> place_protos;
            if (place_proto)
                place_protos.push_back(place_proto.get());
            if (bump_proto)
                place_protos.push_back(bump_proto.get());
            compiled_provider compiled;
            good = place_proto && bump_proto &&
                   compile_provider(place_protos, compiled, place_error);
            if (good) {
                ski::aot::set_active_native_provider(compiled.provider.get());
                long long first = -1;
                long long second = -1;
                struct value_t *result = call_value_args(place_mut, {});
                if (result && result->type == T_int)
                    first = ((struct int_value_t *)result)->value;
                freeval(result);
                result = call_value_args(place_mut, {});
                if (result && result->type == T_int)
                    second = ((struct int_value_t *)result)->value;
                freeval(result);
                good = first == 2 && second == 3;
                ski::aot::set_active_native_provider(nullptr);
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(place_mut);
        if (!good) {
            std::fprintf(stderr, "upvalue store-back probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *reader = nullptr;
        std::string read_error;
        const bool made = script_eval(
            "func make_idx() {\n"
            "  let xs = [5, 6];\n"
            "  return func() { return xs[0]; };\n"
            "}\nmake_idx()\n",
            options, reader, read_error);
        bool good = made && reader && reader->type == T_func;
        if (good) {
            ski::intrusive_ptr<function_def> read_def =
                ((struct func_value_t *)reader)->def;
            ski::bc::BytecodeIrPtr read_ir =
                ski_vm_prepare_function_body(read_def);
            compiled_provider compiled;
            good = read_ir &&
                   compile_provider({read_ir.get()}, compiled,
                                    read_error);
            if (good) {
                ski::aot::set_active_native_provider(compiled.provider.get());
                struct value_t *result = call_value_args(reader, {});
                good = result && result->type == T_int &&
                       ((struct int_value_t *)result)->value == 5;
                freeval(result);
                ski::aot::set_active_native_provider(nullptr);
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(reader);
        if (!good) {
            std::fprintf(stderr, "upvalue index probe failed\n");
            ok = false;
        }
    }
    if (ok && !run_call_helper()) {
        std::fprintf(stderr, "call-helper probe failed\n");
        ok = false;
    }
    freeval(function);
    if (ok) {
        /* A native generator body that fails must surface as a generator
         * error, not as a C++ exception across the fiber. */
        struct value_t *broken_fn = nullptr;
        std::string broken_error;
        const bool made = script_eval(
            "func broken() {\n"
            "  yield 1;\n"
            "  fail!(\"boom\");\n"
            "}\nbroken\n",
            options, broken_fn, broken_error);
        bool good = made && broken_fn && broken_fn->type == T_func;
        if (!good)
            std::fprintf(stderr, "broken generator compile failed: %s\n",
                         broken_error.c_str());
        if (good) {
            ski::intrusive_ptr<function_def> broken_def =
                ((struct func_value_t *)broken_fn)->def;
            ski::bc::BytecodeIrPtr broken_proto =
                ski_vm_prepare_function_body(broken_def);
            compiled_provider compiled;
            good = broken_proto &&
                   compile_provider({broken_proto.get()}, compiled,
                                    broken_error);
            if (!good)
                std::fprintf(stderr, "broken generator lowering failed: %s\n",
                             broken_error.c_str());
            if (good) {
                ski::aot::set_active_native_provider(
                    compiled.provider.get());
                struct value_t *gen_value = call_value_args(broken_fn, {});
                generator_ptr gen;
                good = gen_value && get_generator_value(gen_value, gen);
                if (good) {
                    struct value_t *item = nullptr;
                    bool done = false;
                    good = generator_next_value(gen, nullptr, item, done) &&
                           !done && item && item->type == T_int &&
                           ((struct int_value_t *)item)->value == 1;
                    freeval(item);
                    item = nullptr;
                    done = false;
                    const bool raised =
                        !generator_next_value(gen, nullptr, item, done);
                    freeval(item);
                    good = good && raised;
                    if (active_eval_context().control !=
                        EVAL_CONTROL_NONE) {
                        struct value_t *control = ski_vm_take_eval_control(
                            active_eval_context().control);
                        freeval(control);
                    }
                }
                freeval(gen_value);
                ski::aot::set_active_native_provider(nullptr);
                std::error_code ec;
                std::filesystem::remove_all(compiled.directory, ec);
            }
        }
        freeval(broken_fn);
        if (!good) {
            std::fprintf(stderr, "generator error probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *driver = nullptr;
        std::string probe_error;
        const bool made = script_eval(
            "import std;\n"
            "func leaf(x: int, y: int): list<int> {\n"
            "  return [x * 2, y + 1];\n"
            "}\n"
            "func other(x: int, y: int): list<int> {\n"
            "  return [x + 100, y - 1];\n"
            "}\n"
            "func use_leaf(x: int): int {\n"
            "  let p = leaf(x, 3);\n"
            "  return p[0] + p[1];\n"
            "}\n"
            "let original_leaf = leaf;\n"
            "func rebind_case(): int {\n"
            "  leaf = original_leaf;\n"
            "  let first = use_leaf(4);\n"
            "  leaf = other;\n"
            "  let second = use_leaf(4);\n"
            "  leaf = original_leaf;\n"
            "  return first * 1000 + second;\n"
            "}\n"
            "func build(n: int): list<int> {\n"
            "  if n <= 0 { return [0, 0]; }\n"
            "  let p = build(n - 1);\n"
            "  return [p[0] + 1, p[1] + n];\n"
            "}\n"
            "func recurse_case(): int {\n"
            "  let r = build(80);\n"
            "  return r[0] * 100000 + r[1];\n"
            "}\n"
            "func make_adder(base: int) {\n"
            "  return func(x: int): int { return x + base; };\n"
            "}\n"
            "func call_closure(fn, x: int): int { return fn(x); }\n"
            "func closure_case(): int {\n"
            "  let f = make_adder(10);\n"
            "  let r1 = call_closure(f, 5);\n"
            "  f = make_adder(20);\n"
            "  let r2 = call_closure(f, 5);\n"
            "  return r1 * 100 + r2;\n"
            "}\n"
            "func fail_leaf(n: int): list<int> {\n"
            "  if n < 0 { fail!(\"negative\"); }\n"
            "  return [n, n];\n"
            "}\n"
            "func catch_case(n: int): int {\n"
            "  let p = fail_leaf(n) on error(e) { recover!([99, 0]); };\n"
            "  return p[0];\n"
            "}\n"
            "func bad_arg(): int { fail!(\"arg-error\"); }\n"
            "func pair_of(x: int): list<int> { return [x, x + 1]; }\n"
            "func stale_case(): int {\n"
            "  let p = pair_of(bad_arg()) on error(e) { recover!([1, 2]); };\n"
            "  let q = pair_of(9);\n"
            "  return p[0] + q[0] + q[1];\n"
            "}\n"
            "func three_arg(a: int, b: int, c: int): list<int> {\n"
            "  return [a, b, c];\n"
            "}\n"
            "func boxed_cases_probe(): int {\n"
            "  return rebind_case() + recurse_case() * 10 +\n"
            "         closure_case() * 100 + catch_case(5) +\n"
            "         catch_case(-1) * 10 + stale_case() * 1000 +\n"
            "         three_arg(4, 5, 6)[2] * 100;\n"
            "}\n"
            "boxed_cases_probe\n",
            options, driver, probe_error);
        bool good = made && driver && driver->type == T_func;
        if (!good) {
            std::fprintf(stderr, "boxed direct probe compile failed: %s\n",
                         probe_error.c_str());
        }
        ski::intrusive_ptr<function_def> driver_def;
        ski::bc::BytecodeIrPtr driver_proto;
        if (good) {
            driver_def = ((struct func_value_t *)driver)->def;
            driver_proto = ski_vm_prepare_function_body(driver_def);
            good = driver_proto != nullptr;
        }
        compiled_provider compiled;
        if (good) {
            std::vector<ski::bc::BytecodeIrPtr> owners;
            std::vector<const ski::bc::BytecodeIr *> roots;
            roots.push_back(driver_proto.get());
            const char *helpers[] = {
                "leaf", "other", "use_leaf", "rebind_case", "build",
                "recurse_case", "make_adder", "call_closure",
                "closure_case", "fail_leaf", "catch_case", "bad_arg",
                "pair_of", "stale_case", "three_arg",
            };
            auto find_helper_symbol =
                [&](const char *name) -> struct symbol * {
                for (struct scope_t *scope =
                         driver_def ? driver_def->closure.get() : nullptr;
                     scope; scope = scope->parent.get()) {
                    if (struct symbol *sym = scope->syms.find(name))
                        return sym;
                }
                return lookupsym(name);
            };
            for (const char *name : helpers) {
                struct symbol *sym = find_helper_symbol(name);
                if (!sym || !sym->val || sym->val->type != T_func) {
                    std::fprintf(stderr,
                                 "boxed direct probe missing helper %s\n",
                                 name);
                    good = false;
                    break;
                }
                ski::intrusive_ptr<function_def> def =
                    ((struct func_value_t *)sym->val)->def;
                ski::bc::BytecodeIrPtr ir =
                    ski_vm_prepare_function_body(def);
                if (!ir) {
                    good = false;
                    break;
                }
                owners.push_back(ir);
                roots.push_back(ir.get());
            }
            std::vector<const ski::bc::BytecodeIr *> expanded;
            if (good) {
                std::vector<ski::bc::BytecodeIrPtr> nested_owners;
                std::unordered_set<const ski::bc::BytecodeIr *> seen;
                std::unordered_map<const ski::bc::BytecodeIr *,
                                   const function_code *>
                    code_owners;
                for (const ski::bc::BytecodeIr *ir : roots)
                    collect_test_irs(*ir, nested_owners, expanded,
                                        seen, code_owners);
            }
            bool has_boxed_marker = false;
            for (const ski::bc::BytecodeIr *ir : expanded) {
                for (const ski::bc::CallDesc &desc : ir->call_descs) {
                    if (desc.scalar_direct &&
                        desc.scalar_return_kind == 0)
                        has_boxed_marker = true;
                }
            }
            if (good && !has_boxed_marker) {
                std::fprintf(stderr,
                             "boxed direct probe missing direct marker\n");
                good = false;
            }
            good = good && compile_provider(roots, compiled, probe_error);
            if (!good)
                std::fprintf(stderr,
                             "boxed direct probe lowering failed: %s\n",
                             probe_error.c_str());
        }
        if (good) {
            const long long expected = 80218601;
            struct value_t *vm_result = call_value_args(driver, {});
            const bool vm_ok =
                vm_result && vm_result->type == T_int &&
                ((struct int_value_t *)vm_result)->value == expected;
            freeval(vm_result);
            ski::aot::set_active_native_provider(compiled.provider.get());
            for (int round = 0; round < 2 && good; ++round) {
                struct value_t *native_result =
                    call_value_args(driver, {});
                const bool match =
                    native_result && native_result->type == T_int &&
                    ((struct int_value_t *)native_result)->value == expected;
                freeval(native_result);
                if (!match) {
                    std::fprintf(stderr,
                                 "boxed direct probe mismatch round %d\n",
                                 round);
                    good = false;
                }
            }
            ski::aot::set_active_native_provider(nullptr);
            if (!vm_ok) {
                std::fprintf(stderr,
                             "boxed direct probe VM mismatch\n");
                good = false;
            }
            std::error_code ec;
            std::filesystem::remove_all(compiled.directory, ec);
        }
        freeval(driver);
        if (!good) {
            std::fprintf(stderr, "boxed direct probe failed\n");
            ok = false;
        }
    }
    if (ok) {
        struct value_t *hint_fn = nullptr;
        std::string hint_error;
        const bool made = script_eval(
            "struct FieldHintBox { a: int; b: int; }\n"
            "func use_field_hint(n: int): int {\n"
            "  let box = FieldHintBox { a: n, b: n + 1 };\n"
            "  return box.a * 10 + box.b;\n"
            "}\n"
            "use_field_hint\n",
            options, hint_fn, hint_error);
        bool good = made && hint_fn && hint_fn->type == T_func;
        if (!good)
            std::fprintf(stderr, "field hint probe compile failed: %s\n",
                         hint_error.c_str());
        ski::intrusive_ptr<function_def> hint_def;
        ski::bc::BytecodeIrPtr hint_proto;
        if (good) {
            hint_def = ((struct func_value_t *)hint_fn)->def;
            hint_proto = ski_vm_prepare_function_body(hint_def);
            good = hint_proto != nullptr;
        }
        bool has_hint = false;
        if (good) {
            for (const ski::bc::IndexDesc &index : hint_proto->index_ops) {
                if (index.fields.size() == 1 && index.fields[0] &&
                    index.field_hint > 0)
                    has_hint = true;
            }
            if (!has_hint) {
                std::fprintf(stderr,
                             "field hint probe missing index field hint\n");
                good = false;
            }
        }
        compiled_provider compiled;
        if (good) {
            good = compile_provider({hint_proto.get()}, compiled,
                                    hint_error);
            if (!good)
                std::fprintf(stderr,
                             "field hint probe lowering failed: %s\n",
                             hint_error.c_str());
        }
        if (good) {
            struct value_t *vm_result =
                call_value_args(hint_fn, {newintval(7)});
            good = vm_result && vm_result->type == T_int &&
                   ((struct int_value_t *)vm_result)->value == 78;
            freeval(vm_result);
            ski::aot::set_active_native_provider(compiled.provider.get());
            struct value_t *aot_result =
                call_value_args(hint_fn, {newintval(7)});
            const bool match =
                aot_result && aot_result->type == T_int &&
                ((struct int_value_t *)aot_result)->value == 78;
            freeval(aot_result);
            ski::aot::set_active_native_provider(nullptr);
            if (!match) {
                std::fprintf(stderr,
                             "field hint probe AOT result mismatch\n");
                good = false;
            }
            std::error_code ec;
            std::filesystem::remove_all(compiled.directory, ec);
        }
        freeval(hint_fn);
        if (!good) {
            std::fprintf(stderr, "field hint probe failed\n");
            ok = false;
        }
    }
    eval_run_root_defers();
    donescope();
    set_active_eval_context(nullptr);
    ski_vm_shutdown();
    structtype_shutdown();
    return ok;
}

bool run_call_helper() {
    ski::bc::BytecodeIr apply;
    apply.name = "apply";
    apply.nparams = 2;
    apply.param_names = {"f", "x"};
    auto emit = [&](ski::bc::Op op, std::uint32_t b = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.b = b;
        apply.code.push_back(instruction);
    };
    emit(ski::bc::Op::LoadParam, 0);
    emit(ski::bc::Op::LoadParam, 1);
    emit(ski::bc::Op::Call, 1);
    emit(ski::bc::Op::Return);

    struct value_t *callable = newbuiltinval(B_str);
    struct value_t *argument = newintval(42);
    struct value_t *result = nullptr;
    std::string error;
    const bool lowered =
        run_native(apply, {callable, argument}, result, error);
    const bool ok =
        lowered && result && result->type == T_string &&
        std::string(((struct string_value_t *)result)->value) == "42";
    freeval(result);
    freeval(argument);
    freeval(callable);
    return ok;
}

bool run_iterator_frames() {
    ski::bc::BytecodeIr ir;
    ir.name = "iter_probe";
    ir.nparams = 0;
    auto emit = [&](ski::bc::Op op, std::uint32_t a = 0,
                    std::uint32_t b = 0, std::uint8_t flags = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.a = (std::uint16_t)a;
        instruction.b = b;
        instruction.flags = flags;
        ir.code.push_back(instruction);
    };
    for (int i = 0; i < 4; ++i) {
        ski::bc::Constant constant;
        constant.kind = ski::bc::ConstantKind::Value;
        constant.value = std::shared_ptr<struct value_t>(
            newintval(i), [](struct value_t *value) { freeval(value); });
        ir.consts.push_back(std::move(constant));
    }
    for (const char *name : {"x", "t"}) {
        ski::bc::SlotDesc slot;
        slot.name = name;
        type_constraint_set_any(&slot.type);
        ir.slots.push_back(slot);
    }
    ir.nlocals = 2;
    ski::bc::IterDesc desc;
    desc.key_name = "x";
    desc.value_name = "";
    desc.key_slot = 0;
    desc.value_slot = UINT32_MAX;
    desc.two_vars = false;
    ir.iters.push_back(desc);

    emit(ski::bc::Op::LoadConst, 0, 0);
    emit(ski::bc::Op::StoreSlot, 0, 1);
    emit(ski::bc::Op::Pop);
    emit(ski::bc::Op::LoadConst, 0, 1);
    emit(ski::bc::Op::LoadConst, 0, 2);
    emit(ski::bc::Op::LoadConst, 0, 3);
    emit(ski::bc::Op::NewList, 0, 3);
    emit(ski::bc::Op::IterNew, 0, 0);
    emit(ski::bc::Op::IterNext, 0, 15);
    emit(ski::bc::Op::LoadSlot, 0, 0);
    emit(ski::bc::Op::LoadSlot, 0, 1);
    emit(ski::bc::Op::Add);
    emit(ski::bc::Op::StoreSlot, 0, 1);
    emit(ski::bc::Op::Pop);
    emit(ski::bc::Op::Jump, 0, 8);
    emit(ski::bc::Op::IterEnd, 0, 0);
    emit(ski::bc::Op::LoadSlot, 0, 1);
    emit(ski::bc::Op::Return);

    struct value_t *result = nullptr;
    std::string error;
    if (!run_native(ir, {}, result, error)) {
        std::fprintf(stderr, "iterator probe failed: %s\n", error.c_str());
        return false;
    }
    const bool ok =
        result && result->type == T_int &&
        ((struct int_value_t *)result)->value == 6;
    freeval(result);
    return ok;
}

bool run_bind_name() {
    ski::bc::BytecodeIr ir;
    ir.name = "bind_probe";
    ir.nparams = 0;
    auto emit = [&](ski::bc::Op op, std::uint32_t b = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.b = b;
        ir.code.push_back(instruction);
    };
    emit(ski::bc::Op::PushScope);
    emit(ski::bc::Op::LoadConst, 1);
    emit(ski::bc::Op::BindName, 0);
    emit(ski::bc::Op::LoadName, 0);
    emit(ski::bc::Op::Return);
    ski::bc::Constant name;
    name.kind = ski::bc::ConstantKind::Name;
    name.name = "tmp";
    ir.consts.push_back(std::move(name));
    ski::bc::Constant value;
    value.kind = ski::bc::ConstantKind::Value;
    value.value = std::shared_ptr<struct value_t>(
        newintval(7), [](struct value_t *item) { freeval(item); });
    ir.consts.push_back(std::move(value));
    struct value_t *result = nullptr;
    std::string error;
    if (!run_native(ir, {}, result, error))
        return false;
    const bool ok = result && result->type == T_int &&
                    ((struct int_value_t *)result)->value == 7;
    freeval(result);
    return ok;
}

bool run_bind_func() {
    ski::bc::BytecodeIr ir;
    ir.name = "bind_func_probe";
    ir.nparams = 0;
    auto emit = [&](ski::bc::Op op, std::uint32_t b = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.b = b;
        ir.code.push_back(instruction);
    };
    emit(ski::bc::Op::PushScope);
    emit(ski::bc::Op::LoadConst, 1);
    emit(ski::bc::Op::BindFunc, 0);
    emit(ski::bc::Op::Pop);
    emit(ski::bc::Op::LoadName, 0);
    emit(ski::bc::Op::Return);
    ski::bc::Constant name;
    name.kind = ski::bc::ConstantKind::Name;
    name.name = "bound";
    ir.consts.push_back(std::move(name));
    ski::bc::Constant builtin;
    builtin.kind = ski::bc::ConstantKind::Value;
    builtin.value = std::shared_ptr<struct value_t>(
        newbuiltinval(B_str),
        [](struct value_t *item) { freeval(item); });
    ir.consts.push_back(std::move(builtin));
    struct value_t *result = nullptr;
    std::string error;
    if (!run_native(ir, {}, result, error))
        return false;
    const bool ok = result && result->type == T_builtin;
    freeval(result);
    return ok;
}

bool run_multi_entry() {
    ski::bc::BytecodeIr add_constant;
    add_constant.name = "add_constant";
    add_constant.nparams = 1;
    add_constant.param_names.push_back("x");
    auto emit = [&](ski::bc::Op op, std::uint32_t b = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.b = b;
        add_constant.code.push_back(instruction);
    };
    emit(ski::bc::Op::LoadParam, 0);
    emit(ski::bc::Op::LoadConst, 0);
    emit(ski::bc::Op::Add);
    emit(ski::bc::Op::Return);
    ski::bc::Constant constant;
    constant.kind = ski::bc::ConstantKind::Value;
    constant.value = std::shared_ptr<struct value_t>(
        newintval(1), [](struct value_t *value) { freeval(value); });
    add_constant.consts.push_back(std::move(constant));

    ski::bc::BytecodeIr negate;
    negate.name = "negate";
    negate.nparams = 1;
    negate.param_names.push_back("x");
    ski::bc::Instr load;
    load.op = (uint8_t)ski::bc::Op::LoadParam;
    negate.code.push_back(load);
    ski::bc::Instr neg;
    neg.op = (uint8_t)ski::bc::Op::Neg;
    negate.code.push_back(neg);
    ski::bc::Instr ret;
    ret.op = (uint8_t)ski::bc::Op::Return;
    negate.code.push_back(ret);

    compiled_provider compiled;
    std::string error;
    if (!compile_provider({&add_constant, &negate}, compiled, error))
        return false;
    if (compiled.hashes.size() != 2 ||
        compiled.hashes[0] == compiled.hashes[1])
        return false;
    using entry_type = struct value_t *(*)(void *, struct value_t **);
    struct value_t *argument = newintval(41);
    struct value_t *arguments[1] = {argument};
    const ski_aot_entry *add_entry =
        compiled.provider->find(compiled.hashes[0]);
    const ski_aot_entry *neg_entry =
        compiled.provider->find(compiled.hashes[1]);
    if (!add_entry || !neg_entry)
        return false;
    struct value_t *sum =
        ((entry_type)add_entry->entry)(compiled.provider->helpers(),
                                       arguments);
    struct value_t *negated =
        ((entry_type)neg_entry->entry)(compiled.provider->helpers(),
                                       arguments);
    const bool ok =
        sum && sum->type == T_int &&
        ((struct int_value_t *)sum)->value == 42 && negated &&
        negated->type == T_int &&
        ((struct int_value_t *)negated)->value == -41;
    freeval(sum);
    freeval(negated);
    freeval(argument);
    std::error_code ec;
    std::filesystem::remove_all(compiled.directory, ec);
    return ok;
}

} // namespace

int main() {
#if defined(_WIN32)
    std::printf("ok: native provider probe skipped on Windows\n");
    return 0;
#else
    /* Clear the VM caches while their owners are still alive; the
     * thread-exit destructor otherwise re-enters the cache map. */
    struct vm_shutdown_guard {
        ~vm_shutdown_guard() {
            ski_vm_shutdown();
            structtype_shutdown();
        }
    } shutdown_guard;
    if (!run_hand_built())
        return 1;
    if (!run_multi_entry())
        return 1;
    if (!run_bind_name())
        return 1;
    if (!run_bind_func())
        return 1;
    if (!run_iterator_frames())
        return 1;
    if (!run_from_source())
        return 1;
    std::printf("ok: BytecodeIr -> LLVM IR -> relocatable object -> helper table\n");
    return 0;
#endif
}
