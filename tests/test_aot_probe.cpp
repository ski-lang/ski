/*
 * Native-provider experiment: lower a Proto to LLVM IR, build a shared
 * library with the LLVM tools, load it and call the native entry with the
 * runtime helper table.  Covers both a hand-built Proto and a real function
 * compiled from source, compared against the VM.
 */
#include "aot_lower.h"
#include "native_provider.h"
#include "bytecode.h"
#include "compiler.h"
#include "builtins.h"
#include "eval.h"
#include "eval_context.h"
#include "package.h"
#include "platform.h"
#include "scopestack.h"
#include "script_eval.h"
#include "valuetype.h"
#include "vm.h"
#include "vm_internal.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

int next_directory = 0;

struct compiled_provider {
    std::unique_ptr<ski::aot::native_provider> provider;
    std::filesystem::path directory;
    std::uint64_t hash = 0;
};

bool compile_provider(const ski::bc::Proto &proto, compiled_provider &out,
                      std::string &error) {
#if defined(_WIN32)
    (void)proto;
    (void)out;
    (void)error;
    return false;
#else
    std::string ir;
    if (!ski::aot::lower_proto_to_llvm(proto, ir, error))
        return false;
    out.hash = ski::aot::proto_fingerprint(proto);
    ir += "\n%aot_entry = type { i64, ptr, ptr }\n";
    ir += "%aot_table = type { i64, i64, ptr }\n";
    ir += "@probe_name = private unnamed_addr constant [13 x i8] "
          "c\"native_probe\\00\"\n";
    ir += "@probe_entries = global [1 x %aot_entry] [%aot_entry { i64 " +
          std::to_string(out.hash) +
          ", ptr @probe_name, ptr @native_entry }]\n";
    ir += "@ski_aot_entry_table = global %aot_table { i64 1, i64 1, "
          "ptr @probe_entries }\n";

    out.directory =
        std::filesystem::temp_directory_path() /
        ("ski_aot_probe_" + std::to_string(next_directory++));
    std::error_code ec;
    std::filesystem::remove_all(out.directory, ec);
    std::filesystem::create_directories(out.directory, ec);
    const std::filesystem::path ir_path = out.directory / "probe.ll";
    const std::filesystem::path library = out.directory / "probe.so";
    {
        std::ofstream stream(ir_path);
        stream << ir;
    }

    int status = 0;
#if defined(SKI_LLC_PATH) && defined(SKI_LLD_PATH)
    std::string ir_input = ir_path.string();
#if defined(SKI_OPT_PATH)
    const std::filesystem::path optimized = out.directory / "probe.opt.ll";
    const std::string opt_command =
        std::string(SKI_OPT_PATH) + " -O2 -S \"" + ir_input + "\" -o \"" +
        optimized.string() + "\"";
    status = std::system(opt_command.c_str());
    if (status == 0)
        ir_input = optimized.string();
#endif
    const std::filesystem::path object = out.directory / "probe.o";
    if (status == 0) {
        const std::string llc_command =
            std::string(SKI_LLC_PATH) + " -filetype=obj \"" + ir_input +
            "\" -o \"" + object.string() + "\"";
        status = std::system(llc_command.c_str());
    }
    if (status == 0) {
        const std::string lld_command =
            std::string(SKI_LLD_PATH) + " -shared \"" + object.string() +
            "\" -o \"" + library.string() + "\"";
        status = std::system(lld_command.c_str());
    }
#else
    const std::string command =
        std::string(SKI_CLANG_PATH) +
        " -shared -fPIC -O2 -Wno-override-module -o \"" + library.string() +
        "\" \"" + ir_path.string() + "\"";
    status = std::system(command.c_str());
#endif
    if (status != 0) {
        error = "native code generation failed";
        return false;
    }
    out.provider = std::make_unique<ski::aot::native_provider>();
    return out.provider->load(library.string(), error);
#endif
}

bool run_native(const ski::bc::Proto &proto,
                const std::vector<struct value_t *> &arguments,
                struct value_t *&result, std::string &error) {
#if defined(_WIN32)
    (void)proto;
    (void)arguments;
    (void)result;
    (void)error;
    return true;
#else
    compiled_provider compiled;
    if (!compile_provider(proto, compiled, error))
        return false;
    const ski_aot_entry *registered = compiled.provider->find(compiled.hash);
    if (!registered || !registered->entry) {
        error = "native entry is not registered";
        return false;
    }
    if (compiled.provider->find(compiled.hash ^ 1u)) {
        error = "native provider matched an unknown fingerprint";
        return false;
    }
    using entry_type = struct value_t *(*)(void *, struct value_t **);
    entry_type entry = (entry_type)registered->entry;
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
                   const std::shared_ptr<function_def> &def, long long input,
                   long long expected, std::string &error) {
#if defined(_WIN32)
    (void)function;
    (void)def;
    (void)input;
    (void)expected;
    (void)error;
    return true;
#else
    ski::bc::ProtoPtr proto = ski_vm_prepare_function_body(def);
    if (!proto) {
        error = "function has no Proto";
        return false;
    }
    compiled_provider compiled;
    if (!compile_provider(*proto, compiled, error))
        return false;
    ski::aot::set_active_native_provider(compiled.provider.get());
    const std::uint64_t before = ski::aot::native_call_count();
    struct value_t *result =
        call_value_args(function, {newintval(input)});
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
    ski::bc::Proto proto;
    proto.name = "native_probe";
    proto.nparams = 1;
    proto.param_names.push_back("x");
    auto emit = [&](ski::bc::Op op, std::uint32_t b = 0) {
        ski::bc::Instr instruction;
        instruction.op = (uint8_t)op;
        instruction.b = b;
        proto.code.push_back(instruction);
    };
    emit(ski::bc::Op::LoadParam, 0);
    emit(ski::bc::Op::LoadConst, 0);
    emit(ski::bc::Op::Add);
    emit(ski::bc::Op::Return);
    ski::bc::Constant constant;
    constant.kind = ski::bc::ConstantKind::Value;
    constant.value = std::shared_ptr<struct value_t>(
        newintval(1), [](struct value_t *value) { freeval(value); });
    proto.consts.push_back(std::move(constant));

    struct value_t *argument = newintval(41);
    struct value_t *result = nullptr;
    std::string error;
    if (!run_native(proto, {argument}, result, error)) {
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

bool run_from_source() {
    platform_init();
    std::string module_error;
    if (!builtins_register_modules(module_error))
        return false;
    eval_context context;
    set_active_eval_context(&context);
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
    std::shared_ptr<function_def> def;
    ski::bc::ProtoPtr proto;
    if (ok) {
        def = ((struct func_value_t *)function)->def;
        proto = ski_vm_prepare_function_body(def);
        ok = proto != nullptr;
    }
    for (const long long input : {-3LL, 5LL}) {
        if (!ok)
            break;
        const long long expected = input < 0 ? -input : input;
        struct value_t *vm_result =
            call_value_args(function, {newintval(input)});
        struct value_t *aot_result = nullptr;
        if (!run_native(*proto, {newintval(input)}, aot_result, error)) {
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
    if (ok && !run_call_path(function, def, -3, 3, error)) {
        std::fprintf(stderr, "call-path probe failed: %s\n",
                     error.c_str());
        ok = false;
    }
    freeval(function);
    eval_run_root_defers();
    donescope();
    set_active_eval_context(nullptr);
    ski_vm_shutdown();
    return ok;
}

} // namespace

int main() {
#if defined(_WIN32)
    std::printf("ok: native provider probe skipped on Windows\n");
    return 0;
#else
    if (!run_hand_built())
        return 1;
    if (!run_from_source())
        return 1;
    std::printf("ok: Proto -> LLVM IR -> .so -> helper table\n");
    return 0;
#endif
}
