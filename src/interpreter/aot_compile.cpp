#include "aot_compile.h"

#include "aot_lower.h"
#include "bytecode.h"
#include "embed_image.h"
#include "image_store.h"
#include "ipc_native_protocol.h"
#include "platform.h"
#include "bytecode_ir_store.h"
#include "vm.h"
#include "vm_internal.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace ski {
namespace aot {

namespace {

#ifndef SKI_NATIVE_AOT_RUNTIME

std::string compile_unique_suffix() {
    static std::atomic<std::uint64_t> counter{0};
    static const std::uint64_t seed = [] {
        std::random_device random;
        return (std::uint64_t)random() << 32 | (std::uint64_t)random();
    }();
    return std::to_string(seed) + "-" +
           std::to_string(counter.fetch_add(1)) + "-" +
           std::to_string(std::chrono::steady_clock::now()
                              .time_since_epoch()
                              .count());
}

std::string shell_quote_arg(const std::string &value) {
    std::string quoted = "\"";
    for (char c : value) {
        if (c == '\\')
            quoted += '/';
        else if (c == '"')
            quoted += "\\\"";
        else
            quoted += c;
    }
    quoted += "\"";
    return quoted;
}

bool visit_native_proto(const ski::bc::BytecodeIr &ir,
                        ski::aot::native_module_builder &builder,
                        std::unordered_set<const ski::bc::BytecodeIr *> &seen,
                        std::size_t &added, std::string &error,
                        const function_code *owner = nullptr) {
    if (!seen.insert(&ir).second)
        return true;
    std::uint64_t hash = 0;
    std::string lowering_error;
    const bool registered =
        owner ? builder.add_function(*owner, ir, hash, lowering_error)
              : builder.add(ir, hash, lowering_error);
    if (registered) {
        ++added;
    } else {
        if (std::getenv("SKI_AOT_DEBUG"))
            std::fprintf(stderr, "[aot] skip %s::%s@%d: %s\n",
                         ir.package.empty() ? "<entry>"
                                               : ir.package.c_str(),
                         ir.name.empty() ? "<top>"
                                            : ir.name.c_str(),
                         ir.def_line, lowering_error.c_str());
        error = "cannot lower ";
        error += ir.package.empty() ? "<entry>" : ir.package;
        error += "::";
        error += ir.name.empty() ? "<top>" : ir.name;
        error += "@";
        error += std::to_string(ir.def_line);
        error += " to native code: ";
        error += lowering_error;
        return false;
    }
    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind == ski::bc::ConstantKind::Function &&
            constant.function) {
            const ski::bc::BytecodeIrPtr nested =
                ski_vm_cached_code_proto(constant.function);
            if (nested &&
                !visit_native_proto(*nested, builder, seen, added, error,
                                    constant.function.get()))
                return false;
            for (const ski::bc::BytecodeIrPtr &fallback :
                 ski_vm_default_protos(constant.function.get())) {
                if (fallback &&
                    !visit_native_proto(*fallback, builder, seen, added, error))
                    return false;
            }
        }
    }
    for (const std::shared_ptr<const ski::bc::BytecodeIr> &defer :
         ir.defer_protos) {
        if (defer && !visit_native_proto(*defer, builder, seen, added, error))
            return false;
    }
    for (const ski::bc::PackageDesc &package : ir.packages) {
        if (package.body &&
            !visit_native_proto(*package.body, builder, seen, added, error))
            return false;
    }
    for (const ski::bc::PatternDesc &pattern : ir.patterns) {
        if (pattern.literal_expr &&
            !visit_native_proto(*pattern.literal_expr, builder, seen, added,
                                error))
            return false;
    }
    auto visit_code = [&](const std::shared_ptr<function_code> &code) {
        if (!code)
            return true;
        const ski::bc::BytecodeIrPtr nested = ski_vm_cached_code_proto(code);
        if (nested &&
            !visit_native_proto(*nested, builder, seen, added, error,
                                code.get()))
            return false;
        for (const ski::bc::BytecodeIrPtr &fallback :
             ski_vm_default_protos(code.get())) {
            if (fallback &&
                !visit_native_proto(*fallback, builder, seen, added, error))
                return false;
        }
        ski::bc::BytecodeIrPtr pattern;
        std::vector<std::uint32_t> roots;
        if (ski_vm_cached_param_pattern_proto(code.get(), pattern, roots) &&
            pattern) {
            for (const ski::bc::PatternDesc &item : pattern->patterns) {
                if (item.literal_expr &&
                    !visit_native_proto(*item.literal_expr, builder, seen,
                                        added, error))
                    return false;
            }
        }
        return true;
    };
    for (const ski::bc::StructDeclMeta &decl : ir.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields) {
            if (!visit_code(field.default_code))
                return false;
        }
    }
    for (const ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields) {
                if (!visit_code(field.default_code))
                    return false;
            }
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods) {
            if (!visit_code(method.code))
                return false;
        }
    }
    for (const ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods) {
            if (!visit_code(method.code))
                return false;
        }
    }
    return true;
}

bool compile_payloads_to_native(
    const std::vector<std::string_view> &entry_payloads,
    const std::vector<std::string_view> &module_payloads,
    native_compile_result &out, std::string &error) {
    out = native_compile_result{};
    ski::aot::native_module_builder builder;
    std::unordered_set<const ski::bc::BytecodeIr *> seen;
    std::vector<std::shared_ptr<ski::bc::BytecodeIr>> roots;
    std::size_t added = 0;
    auto visit_payload = [&](std::string_view payload,
                             std::array<std::uint8_t, 16> *out_id) -> bool {
        std::shared_ptr<ski::bc::BytecodeIr> ir;
        std::string decode_error;
        if (!ski_vm_decode_proto_payload(std::string(payload), ir,
                                         decode_error)) {
            error = "cannot decode a BytecodeIr for native compilation: " +
                    decode_error;
            return false;
        }
        roots.push_back(ir);
        if (out_id)
            *out_id = ski::ipc::code_id_from_proto(*ir).bytes;
        return visit_native_proto(*ir, builder, seen, added, error);
    };
    out.entry_ids.reserve(entry_payloads.size());
    for (std::string_view payload : entry_payloads) {
        std::array<std::uint8_t, 16> id{};
        if (!visit_payload(payload, &id))
            return false;
        out.entry_ids.push_back(id);
    }
    out.module_ids.assign(module_payloads.size(), {});
    for (std::size_t i = 0; i < module_payloads.size(); ++i) {
        if (!module_payloads[i].empty() &&
            !visit_payload(module_payloads[i], &out.module_ids[i]))
            return false;
    }
    if (added == 0) {
        error = "no function in the image can be compiled natively";
        return false;
    }

    const fs::path directory =
        fs::temp_directory_path() /
        ("ski-native-build-" + compile_unique_suffix());
    std::error_code ec;
    fs::remove_all(directory, ec);
    fs::create_directories(directory, ec);
    if (ec) {
        error = "cannot create the native build directory";
        return false;
    }
    const fs::path ir_path = directory / "provider.ll";
    const fs::path opt_path = directory / "provider.opt.ll";
    const fs::path object = directory / "provider.o";
#if defined(_WIN32)
    const fs::path linked = directory / "provider.dll";
#endif
    {
        std::ofstream file(ir_path);
        file << builder.text();
    }
    auto run = [&](const std::string &command) -> bool {
        int status = -1;
        if (!platform_run_command_status(command, {}, status) ||
            status != 0) {
            error = "native level requires the LLVM tools on PATH "
                    "(opt, llc): " + command;
            return false;
        }
        return true;
    };
    bool ok =
        run("opt -O2 -S " + shell_quote_arg(ir_path.string()) + " -o " +
            shell_quote_arg(opt_path.string())) &&
        run("llc -filetype=obj -relocation-model=pic " +
                shell_quote_arg(opt_path.string()) + " -o " +
                shell_quote_arg(object.string()));
    if (ok) {
#if defined(_WIN32)
        ok = run("gcc -shared -o " + shell_quote_arg(linked.string()) + " " +
                 shell_quote_arg(object.string())) &&
             platform_read_file(linked.string(), out.object_bytes, error);
#else
        ok = platform_read_file(object.string(), out.object_bytes, error);
#endif
    }
    fs::remove_all(directory, ec);
    return ok;
}

#endif

} // namespace

bool compile_application_image_to_native(
    const ski::bc::store::application_image &image,
    native_compile_result &result, std::string &error) {
    error.clear();
#ifndef SKI_NATIVE_AOT_RUNTIME
    std::vector<std::string_view> entries;
    entries.reserve(image.entry.irs.size());
    for (std::string_view payload : image.entry.irs)
        entries.push_back(payload);
    std::vector<std::string_view> modules;
    modules.reserve(image.modules.size());
    for (const ski::bc::store::image_module &module : image.modules)
        modules.push_back(module.payload);
    return compile_payloads_to_native(entries, modules, result, error);
#else
    (void)image;
    (void)result;
    error = "native provider compilation is not available in the "
            "native-AOT runtime";
    return false;
#endif
}

bool compile_embed_image_to_native(const ski::bc::store::embed_image &image,
                                   native_compile_result &result,
                                   std::string &error) {
    error.clear();
#ifndef SKI_NATIVE_AOT_RUNTIME
    std::vector<std::string_view> entries;
    entries.reserve(image.entry_irs.size());
    for (const std::string &payload : image.entry_irs)
        entries.push_back(payload);
    std::vector<std::string_view> modules;
    modules.reserve(image.modules.size());
    for (const ski::bc::store::embed_image_module &module : image.modules)
        modules.push_back(module.payload);
    return compile_payloads_to_native(entries, modules, result, error);
#else
    (void)image;
    (void)result;
    error = "native provider compilation is not available in the "
            "native-AOT runtime";
    return false;
#endif
}

} // namespace aot
} // namespace ski
