#include "bytecode_ir_codec.h"
#include "bytecode_ir_store.h"
#include "image_store.h"
#include "package_internal.h"
#include "sha256.h"

#include "bytecode.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using ski::bc::Instr;
using ski::bc::Op;
using ski::bc::PackageDesc;
using ski::bc::PatternDesc;
using ski::bc::BytecodeIr;
using ski::bc::codec::bytecode_ir_codec_hooks;
using ski::transfer_codec::reader;
using ski::transfer_codec::writer;

namespace {

std::string unique_temp_suffix() {
    /* Scratch directories must stay isolated when test binaries run under
     * parallel CTest jobs. */
    static std::atomic<unsigned long long> counter{0};
#ifdef _WIN32
    const long long process_id = (long long)_getpid();
#else
    const long long process_id = (long long)getpid();
#endif
    const auto stamp = std::chrono::steady_clock::now()
                           .time_since_epoch()
                           .count();
    return std::to_string(process_id) + "-" + std::to_string(stamp) + "-" +
           std::to_string(counter.fetch_add(1));
}

std::shared_ptr<BytecodeIr> make_child(const char *name) {
    auto ir = std::make_shared<BytecodeIr>();
    ir->name = name;
    ir->package = "bytecode_ir_codec_test";
    ir->version = 1;
    return ir;
}

void append_return(BytecodeIr &ir) {
    Instr load;
    load.op = (uint8_t)Op::LoadNull;
    ir.code.push_back(load);
    Instr ret;
    ret.op = (uint8_t)Op::Return;
    ir.code.push_back(ret);
    ir.locs.resize(ir.code.size());
}

std::shared_ptr<BytecodeIr> make_root() {
    auto root = std::make_shared<BytecodeIr>();
    root->name = "root";
    root->package = "bytecode_ir_codec_test";
    root->version = 1;
    append_return(*root);

    auto child = make_child("child");
    append_return(*child);
    /* The same child appears in several sections: the object table must
     * emit it once and restore the sharing on read. */
    root->defer_protos.push_back(child);
    root->defer_protos.push_back(child);
    root->defer_captures.resize(2);

    PackageDesc first;
    first.name = "nested";
    first.body = child;
    root->packages.push_back(first);
    PackageDesc second;
    second.name = "nested2";
    second.body = child;
    root->packages.push_back(second);

    PatternDesc pattern;
    pattern.literal_expr = child;
    root->patterns.push_back(pattern);

    root->scalar_plan.eligible = true;
    root->scalar_plan.return_kind = ski::bc::ScalarKind::Char;
    root->scalar_plan.params.push_back(
        {0, ski::bc::ScalarKind::Int, true});
    root->scalar_plan.slots.push_back(
        {2, ski::bc::ScalarKind::Byte, true});
    root->scalar_plan.ops.push_back(
        {0, ski::bc::ScalarKind::Char, ski::bc::ScalarKind::Byte,
         ski::bc::ScalarKind::Bool});
    ski::bc::CallDesc direct;
    direct.scalar_direct = true;
    direct.scalar_return_kind =
        (std::uint8_t)ski::bc::ScalarKind::Bool;
    direct.scalar_param_kinds = {
        (std::uint8_t)ski::bc::ScalarKind::Int,
        (std::uint8_t)ski::bc::ScalarKind::Byte};
    root->call_descs.push_back(std::move(direct));
    ski::bc::IndexDesc field_read;
    field_read.base_name = "box";
    field_read.fields.push_back(true);
    field_read.base_kind = ski::bc::IndexBaseKind::Slot;
    field_read.base_index = 0;
    field_read.field_hint = 2;
    root->index_ops.push_back(std::move(field_read));
    return root;
}

bool fail(const char *message, const std::string &detail = std::string()) {
    std::fprintf(stderr, "%s%s%s\n", message,
                 detail.empty() ? "" : ": ", detail.c_str());
    return false;
}

bool run() {
    const std::shared_ptr<BytecodeIr> root = make_root();
    const bytecode_ir_codec_hooks hooks;

    std::string error;
    writer first;
    if (!ski::bc::codec::write_proto(first, *root, hooks, error))
        return fail("write failed", error);
    writer second;
    if (!ski::bc::codec::write_proto(second, *root, hooks, error))
        return fail("second write failed", error);
    if (first.data != second.data)
        return fail("encoding is not deterministic");

    reader in(first.data);
    std::shared_ptr<BytecodeIr> decoded;
    if (!ski::bc::codec::read_proto(in, decoded, hooks, error))
        return fail("read failed", error);
    if (in.pos != in.data.size())
        return fail("reader did not consume the whole payload");
    if (decoded->defer_protos.size() != 2 ||
        decoded->defer_protos[0] != decoded->defer_protos[1])
        return fail("defer sharing was not restored");
    if (decoded->packages.size() != 2 ||
        decoded->packages[0].body != decoded->packages[1].body)
        return fail("package sharing was not restored");
    if (decoded->patterns.empty() ||
        decoded->patterns[0].literal_expr != decoded->defer_protos[0])
        return fail("cross-section sharing was not restored");
    if (decoded->scalar_plan.version != root->scalar_plan.version ||
        decoded->scalar_plan.eligible != root->scalar_plan.eligible ||
        decoded->scalar_plan.return_kind != ski::bc::ScalarKind::Char ||
        decoded->scalar_plan.params.size() != 1 ||
        decoded->scalar_plan.params[0].index != 0 ||
        decoded->scalar_plan.params[0].kind != ski::bc::ScalarKind::Int ||
        decoded->scalar_plan.slots.size() != 1 ||
        decoded->scalar_plan.slots[0].index != 2 ||
        decoded->scalar_plan.slots[0].kind != ski::bc::ScalarKind::Byte ||
        decoded->scalar_plan.slots[0].immutable != true ||
        decoded->scalar_plan.ops.size() != 1 ||
        decoded->scalar_plan.ops[0].pc != 0 ||
        decoded->scalar_plan.ops[0].lhs_kind !=
            ski::bc::ScalarKind::Char ||
        decoded->scalar_plan.ops[0].rhs_kind != ski::bc::ScalarKind::Byte ||
        decoded->scalar_plan.ops[0].result_kind !=
            ski::bc::ScalarKind::Bool)
        return fail("scalar plan was not restored");
    if (decoded->call_descs.size() != 1 ||
        !decoded->call_descs[0].scalar_direct ||
        decoded->call_descs[0].scalar_return_kind !=
            (std::uint8_t)ski::bc::ScalarKind::Bool ||
        decoded->call_descs[0].scalar_param_kinds.size() != 2 ||
        decoded->call_descs[0].scalar_param_kinds[0] !=
            (std::uint8_t)ski::bc::ScalarKind::Int ||
        decoded->call_descs[0].scalar_param_kinds[1] !=
            (std::uint8_t)ski::bc::ScalarKind::Byte)
        return fail("scalar direct-call descriptor was not restored");
    if (decoded->index_ops.size() != 1 ||
        decoded->index_ops[0].field_hint != 2 ||
        decoded->index_ops[0].fields.size() != 1 ||
        !decoded->index_ops[0].fields[0])
        return fail("index field hint was not restored");
    if (ski::bc::disassemble(*decoded) != ski::bc::disassemble(*root))
        return fail("disassembly differs after round-trip");

    std::printf("ok: ir codec round-trip\n");
    return true;
}

bool run_store() {
    using namespace ski::bc::store;
    artifact_header header;
    apply_runtime_profile(header);
    header.typecheck_mode = 2;
    header.dep_closure_hash = 0x12345678u;
    header.build_id = 42;

    const std::vector<std::pair<Section, std::string>> sections = {
        {Section::Protos, "ir-bytes"},
        {Section::SourceMap, std::string(300, 'x')},
    };
    std::string artifact;
    std::string error;
    if (!encode_artifact(header, sections, artifact, error))
        return fail("store encode failed", error);
    std::string again;
    if (!encode_artifact(header, sections, again, error))
        return fail("store re-encode failed", error);
    if (artifact != again)
        return fail("store encoding is not deterministic");

    artifact_header expected;
    apply_runtime_profile(expected);
    expected.typecheck_mode = 2;
    expected.dep_closure_hash = 0x12345678u;
    expected.build_id = 42;
    artifact_header decoded;
    std::vector<std::pair<Section, std::string>> decoded_sections;
    if (!decode_artifact(artifact, expected, decoded, decoded_sections,
                         error))
        return fail("store decode failed", error);
    if (decoded_sections != sections)
        return fail("store sections differ after round-trip");

    expected.runtime_abi_hash ^= 1u;
    if (decode_artifact(artifact, expected, decoded, decoded_sections,
                        error))
        return fail("store accepted a mismatched fingerprint");
    expected.runtime_abi_hash ^= 1u;

    std::string corrupt = artifact;
    corrupt[corrupt.size() / 2] ^= 0x40;
    if (decode_artifact(corrupt, expected, decoded, decoded_sections, error))
        return fail("store accepted a corrupted artifact");
    if (decode_artifact(artifact.substr(0, artifact.size() - 1), expected,
                        decoded, decoded_sections, error))
        return fail("store accepted a truncated artifact");

    const std::string key = artifact_key(header);
    const std::string path = artifact_path("aa/bb", "1.2.3", key);
    if (path.find(key) == std::string::npos ||
        path.size() < 6 ||
        path.substr(path.size() - 6) != ".skibc")
        return fail("store path is malformed", path);
    return true;
}

bool run_store_file() {
    using namespace ski::bc::store;
    artifact_header header;
    apply_runtime_profile(header);
    header.typecheck_mode = 1;
    header.dep_closure_hash = 7;
    const std::vector<std::pair<Section, std::string>> sections = {
        {Section::Protos, "payload"},
    };
    std::string artifact;
    std::string error;
    if (!encode_artifact(header, sections, artifact, error))
        return fail("file artifact encode failed", error);
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("ski_bytecode_ir_store_test_" + unique_temp_suffix());
    std::filesystem::remove_all(directory);
    const std::string path = (directory / "entry.skibc").string();
    if (!write_artifact(path, artifact, error))
        return fail("artifact write failed", error);

    artifact_header expected;
    apply_runtime_profile(expected);
    expected.typecheck_mode = 1;
    expected.dep_closure_hash = 7;
    artifact_header decoded;
    std::vector<std::pair<Section, std::string>> decoded_sections;
    if (!read_artifact(path, expected, decoded, decoded_sections, error))
        return fail("artifact read failed", error);
    if (decoded_sections != sections)
        return fail("file artifact sections differ");

    std::ofstream extra(directory / "dep.ski");
    extra << "let value = 1;\n";
    extra.close();
    std::uint32_t before = 0;
    if (!dependency_hash(directory.string(), before, error))
        return fail("dependency hash failed", error);
    artifact_header module;
    if (!module_header(directory.string(), 1, module, error))
        return fail("module header failed", error);
    if (module.dep_closure_hash != before || module.typecheck_mode != 1)
        return fail("module header does not carry the dependency hash");
    std::ofstream changed(directory / "dep.ski", std::ios::trunc);
    changed << "let value = 22;\n";
    changed.close();
    std::uint32_t after = 0;
    if (!dependency_hash(directory.string(), after, error))
        return fail("second dependency hash failed", error);
    if (before == after)
        return fail("dependency hash ignored a source change");

    std::filesystem::remove_all(directory);
    return true;
}

bool run_image() {
    using namespace ski::bc::store;
    artifact_header fingerprint;
    apply_runtime_profile(fingerprint);
    fingerprint.typecheck_mode = 2;

    artifact_header module_header = fingerprint;
    module_header.dep_closure_hash = 99;
    const std::string payload = "payload";
    std::string error;

    application_image image;
    image.fingerprint = fingerprint;
    image.entry.source_name = "main.ski";
    image.entry.source = "import m;\n";
    image.native_provider = "native-bytes";
    {
        image_module module;
        module.path = "m";
        module.version = "1.0.0";
        module.key = artifact_key(module_header);
        module.payload = payload;
        image.modules.push_back(std::move(module));
    }
    std::string bytes;
    if (!encode_image(image, bytes, error))
        return fail("image encode failed", error);
    std::string again;
    if (!encode_image(image, again, error))
        return fail("image re-encode failed", error);
    if (bytes != again)
        return fail("image encoding is not deterministic");

    artifact_header expected;
    apply_runtime_profile(expected);
    expected.typecheck_mode = 2;
    application_image decoded;
    if (!decode_image(bytes, expected, decoded, error))
        return fail("image decode failed", error);
    if (decoded.entry.source != image.entry.source ||
        decoded.native_provider != image.native_provider ||
        decoded.modules.size() != 1 ||
        decoded.modules[0].payload != payload)
        return fail("image contents differ after round-trip");

    image_encode_options compress_options;
    compress_options.compress = true;
    std::string compressed;
    if (!encode_image(image, compress_options, compressed, error))
        return fail("compressed image encode failed", error);
    application_image compressed_decoded;
    if (!decode_image(compressed, expected, compressed_decoded, error))
        return fail("compressed image decode failed", error);
    if (compressed_decoded.modules.size() != 1 ||
        compressed_decoded.modules[0].payload != payload)
        return fail("compressed image contents differ");

    std::string corrupt = bytes;
    corrupt[corrupt.size() / 2] ^= 0x40;
    if (decode_image(corrupt, expected, decoded, error))
        return fail("image accepted a corrupted payload");
    /* Images are platform independent: a different platform, compiler or
     * runtime ABI must not reject them. */
    artifact_header foreign = expected;
    foreign.runtime_abi_hash ^= 1u;
    foreign.compiler_hash ^= 7u;
    foreign.platform_key = "other-os-arm64-clang";
    foreign.typecheck_mode ^= 1u;
    if (!decode_image(bytes, foreign, decoded, error))
        return fail("image rejected a foreign platform fingerprint", error);
    artifact_header other_std = foreign;
    other_std.std_hash ^= 1u;
    if (!decode_image(bytes, other_std, decoded, error))
        return fail("image rejected diagnostic-only std fingerprint metadata",
                    error);
    std::string future_abi = bytes;
    const std::uint32_t too_new_abi = kProtoAbiVersion + 1;
    for (int i = 0; i < 4; ++i)
        future_abi[20 + i] = (char)((too_new_abi >> (8 * i)) & 0xFFu);
    const std::string digest =
        ski_sha256_bytes(std::string_view(future_abi.data(),
                                          future_abi.size() - 32));
    std::memcpy(future_abi.data() + future_abi.size() - 32, digest.data(), 32);
    if (decode_image(future_abi, expected, decoded, error))
        return fail("image accepted a newer BytecodeIr ABI version");
    if (error.find("newer runtime") == std::string::npos)
        return fail("newer BytecodeIr ABI error is not actionable", error);
    return true;
}

bool run_hermetic() {
    using namespace ski::bc::store;
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("ski_image_hermetic_test_" + unique_temp_suffix());
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    {
        std::ofstream out(directory / "foo.ski");
        out << "package foo { }\n";
    }
    application_image image;
    image.entry.source_name = "main.ski";
    image.hermetic = true;
    install_active_image(image);
    ski::package_internal::resolved_package resolved;
    std::string error;
    if (ski::package_internal::resolve_package_at(directory, "foo", resolved,
                                                  error))
        return fail("hermetic image resolved an external package");
    image.hermetic = false;
    install_active_image(image);
    if (!ski::package_internal::resolve_package_at(directory, "foo", resolved,
                                                   error))
        return fail("permissive image did not resolve a package", error);
    uninstall_active_image();
    std::filesystem::remove_all(directory);
    return true;
}

} // namespace

int main() {
    return run() && run_store() && run_store_file() && run_image() &&
                   run_hermetic()
               ? 0
               : 1;
}
