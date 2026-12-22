/*
 * Minimal native-provider experiment: lower a small Proto to LLVM IR, build a
 * shared library with the LLVM tools, load it and call the native entry with
 * an explicit helper table.
 */
#include "aot_lower.h"
#include "aot_provider.h"
#include "bytecode.h"
#include "valuetype.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace {

int run() {
#if defined(_WIN32)
    std::printf("ok: native provider probe skipped on Windows\n");
    return 0;
#else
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

    std::string error;
    std::string ir;
    if (!ski::aot::lower_proto_to_llvm(proto, ir, error)) {
        std::fprintf(stderr, "lowering failed: %s\n", error.c_str());
        return 1;
    }

    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / "ski_aot_probe";
    std::error_code ec;
    std::filesystem::remove_all(directory, ec);
    std::filesystem::create_directories(directory, ec);
    const std::filesystem::path ir_path = directory / "probe.ll";
    const std::filesystem::path library = directory / "probe.so";
    {
        std::ofstream out(ir_path);
        out << ir;
    }

    int status = 0;
#if defined(SKI_LLC_PATH) && defined(SKI_LLD_PATH)
    std::string ir_input = ir_path.string();
#if defined(SKI_OPT_PATH)
    const std::filesystem::path optimized = directory / "probe.opt.ll";
    const std::string opt_command =
        std::string(SKI_OPT_PATH) + " -O2 -S \"" + ir_input + "\" -o \"" +
        optimized.string() + "\"";
    status = std::system(opt_command.c_str());
    if (status == 0)
        ir_input = optimized.string();
#endif
    const std::filesystem::path object = directory / "probe.o";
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
        std::fprintf(stderr, "native code generation failed\n");
        return 1;
    }

    void *handle = dlopen(library.c_str(), RTLD_NOW);
    if (!handle) {
        std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    using entry_type = struct value_t *(*)(void *, struct value_t **);
    entry_type entry = (entry_type)dlsym(handle, "native_entry");
    if (!entry) {
        std::fprintf(stderr, "dlsym failed: %s\n", dlerror());
        dlclose(handle);
        return 1;
    }
    ski_aot_helpers helpers{};
    helpers.version = kSkiAotHelpersVersion;
    helpers.make_int = [](long long value) -> void * {
        return newintval(value);
    };
    helpers.int_value = [](void *value) -> long long {
        if (!value || ((struct value_t *)value)->type != T_int)
            return 0;
        return ((struct int_value_t *)value)->value;
    };
    helpers.add_values = [](void *left, void *right) -> void * {
        const long long a =
            left ? ((struct int_value_t *)left)->value : 0;
        const long long b =
            right ? ((struct int_value_t *)right)->value : 0;
        return newintval(a + b);
    };
    struct value_t *argument = newintval(41);
    struct value_t *arguments[1] = {argument};
    struct value_t *result = entry(&helpers, arguments);
    const bool ok =
        result && result->type == T_int &&
        ((struct int_value_t *)result)->value == 42;
    freeval(result);
    freeval(argument);
    dlclose(handle);
    std::filesystem::remove_all(directory, ec);
    if (!ok) {
        std::fprintf(stderr, "native entry returned the wrong value\n");
        return 1;
    }
    std::printf("ok: Proto -> LLVM IR -> .so -> helper table\n");
    return 0;
#endif
}

} // namespace

int main() {
    return run();
}
