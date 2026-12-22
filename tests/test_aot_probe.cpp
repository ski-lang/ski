/*
 * Minimal native-provider experiment: lower a tiny Proto (integer constant +
 * return) to LLVM IR, build a shared library with clang, load it and call the
 * native entry with an explicit helper table.
 *
 * The helper table is the ABI boundary: the generated code never links
 * against the runtime directly.
 */
#include "bytecode.h"
#include "valuetype.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace {

struct helper_table {
    struct value_t *(*make_int)(long long);
};

std::string lower(const ski::bc::Proto &proto, std::string &error) {
    std::string body;
    int next = 0;
    std::string last;
    for (const ski::bc::Instr &instruction : proto.code) {
        const ski::bc::Op op = (ski::bc::Op)instruction.op;
        if (op == ski::bc::Op::LoadConst) {
            if (instruction.b >= proto.consts.size()) {
                error = "constant index out of range";
                return std::string();
            }
            const ski::bc::Constant &constant = proto.consts[instruction.b];
            if (constant.kind != ski::bc::ConstantKind::Value ||
                !constant.value || constant.value->type != T_int) {
                error = "only integer constants are supported";
                return std::string();
            }
            const long long value =
                ((const struct int_value_t *)constant.value.get())->value;
            last = "%v" + std::to_string(next++);
            body += "  " + last + " = call ptr %fn(i64 " +
                    std::to_string(value) + ")\n";
        } else if (op == ski::bc::Op::Return) {
            if (last.empty()) {
                error = "return without a value";
                return std::string();
            }
            body += "  ret ptr " + last + "\n";
        } else {
            error = "unsupported opcode in the native probe";
            return std::string();
        }
    }
    if (body.find("ret ptr") == std::string::npos) {
        error = "the native probe has no return";
        return std::string();
    }
    std::string ir;
    ir += "define ptr @native_entry(ptr %table) {\nentry:\n";
    ir += "  %fn = load ptr, ptr %table\n";
    ir += body;
    ir += "}\n";
    return ir;
}

int run() {
#if defined(_WIN32)
    std::printf("ok: native provider probe skipped on Windows\n");
    return 0;
#else
    ski::bc::Proto proto;
    proto.name = "native_probe";
    ski::bc::Instr load;
    load.op = (uint8_t)ski::bc::Op::LoadConst;
    load.b = 0;
    proto.code.push_back(load);
    ski::bc::Instr ret;
    ret.op = (uint8_t)ski::bc::Op::Return;
    proto.code.push_back(ret);
    ski::bc::Constant constant;
    constant.kind = ski::bc::ConstantKind::Value;
    constant.value = std::shared_ptr<struct value_t>(
        newintval(42), [](struct value_t *value) { freeval(value); });
    proto.consts.push_back(std::move(constant));

    std::string error;
    const std::string ir = lower(proto, error);
    if (ir.empty()) {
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
        std::string(SKI_CLANG_PATH) + " -shared -fPIC -O2 -Wno-override-module -o \"" +
        library.string() + "\" \"" + ir_path.string() + "\"";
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
    using entry_type = struct value_t *(*)(void *);
    entry_type entry = (entry_type)dlsym(handle, "native_entry");
    if (!entry) {
        std::fprintf(stderr, "dlsym failed: %s\n", dlerror());
        dlclose(handle);
        return 1;
    }
    helper_table table;
    table.make_int = [](long long value) -> struct value_t * {
        return newintval(value);
    };
    struct value_t *result = entry(&table);
    const bool ok =
        result && result->type == T_int &&
        ((struct int_value_t *)result)->value == 42;
    freeval(result);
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
