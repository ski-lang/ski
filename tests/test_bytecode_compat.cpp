#include "bytecode_compat.h"
#include "bytecode_ir_store.h"
#include "embed_image.h"
#include "image_store.h"
#include "platform.h"
#include "sha256.h"
#include "vm_internal.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

int failures = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                         #condition);                                        \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

using namespace ski::bc;
using namespace ski::bc::store;

std::string reseal(const std::string &body) {
    return body + ski_sha256_bytes(body);
}

void write_u16_at(std::string &data, std::size_t offset, std::uint16_t value) {
    data[offset] = (char)(value & 0xFFu);
    data[offset + 1] = (char)((value >> 8) & 0xFFu);
}

void write_u32_at(std::string &data, std::size_t offset, std::uint32_t value) {
    for (int i = 0; i < 4; ++i)
        data[offset + (std::size_t)i] =
            (char)((value >> (8 * i)) & 0xFFu);
}

std::string read_file(const std::filesystem::path &path) {
    std::string data;
    std::string error;
    if (!platform_read_file(path.string(), data, error))
        return std::string();
    return data;
}

std::string make_block(
    const std::vector<std::pair<std::uint8_t, std::string>> &entries) {
    std::string out("BCX1", 4);
    append_compat_u32(out, (std::uint32_t)entries.size());
    for (const auto &entry : entries) {
        out.push_back((char)entry.first);
        append_compat_u32(out, (std::uint32_t)entry.second.size());
        out.append(entry.second);
    }
    return out;
}

std::string with_injected_extension(const std::string &legacy,
                                    const std::string &block) {
    std::string body(legacy.data(), legacy.size() - 32);
    body.append(block);
    write_u32_at(body, 8, (std::uint32_t)body.size());
    return reseal(body);
}

bool starts_with(const std::string &text, const char *prefix) {
    return text.rfind(prefix, 0) == 0;
}

void test_extension_codec() {
    auto u32_payload = [](std::uint32_t value) {
        std::string payload;
        append_compat_u32(payload, value);
        return payload;
    };
    bytecode_requirements req;
    req.has_min_reader_version = true;
    req.min_reader_version = 3010;
    req.has_feature_flags = true;
    req.feature_flags = 0;
    const std::string block = make_compat_extension_block(req);
    CHECK(block.size() == 4 + 4 + 9 + 9);
    CHECK(block == make_block({{1, u32_payload(3010)},
                               {2, u32_payload(0)}}));

    bytecode_requirements parsed;
    compat_result result = compat_result::Ok;
    std::string error;
    CHECK(parse_compat_extension_block(block, 0, block.size(), parsed, result,
                                       error));
    CHECK(result == compat_result::Ok);
    CHECK(parsed.has_min_reader_version && parsed.min_reader_version == 3010);
    CHECK(parsed.has_feature_flags && parsed.feature_flags == 0);

    /* Empty/legacy block is valid. */
    parsed = bytecode_requirements{};
    CHECK(parse_compat_extension_block(block, block.size(), block.size(),
                                       parsed, result, error));
    CHECK(result == compat_result::Ok && !parsed.has_min_reader_version);

    const std::string optional_unknown =
        make_block({{1, u32_payload(3010)}, {0x03, "xy"}});
    CHECK(parse_compat_extension_block(optional_unknown, 0,
                                       optional_unknown.size(), parsed, result,
                                       error));
    CHECK(result == compat_result::Ok &&
          parsed.min_reader_version == 3010);

    const std::string required_unknown = make_block({{0x83, ""}});
    CHECK(!parse_compat_extension_block(required_unknown, 0,
                                        required_unknown.size(), parsed, result,
                                        error));
    CHECK(result == compat_result::TooNew);
    CHECK(error.find("newer runtime") != std::string::npos);

    CHECK(!parse_compat_extension_block("XXXX", 0, 4, parsed, result, error));
    CHECK(result == compat_result::Malformed);
    const std::string truncated = block.substr(0, block.size() - 2);
    CHECK(!parse_compat_extension_block(truncated, 0, truncated.size(), parsed,
                                        result, error));
    CHECK(result == compat_result::Malformed);
}

void test_legacy_fixtures(const std::filesystem::path &dir) {
    const std::string skim = read_file(dir / "legacy_skim_v10.skim");
    const std::string skie = read_file(dir / "legacy_skie_v2.skie");
    CHECK(!skim.empty());
    CHECK(!skie.empty());

    artifact_header expected;
    apply_runtime_profile(expected);
    application_image decoded_image;
    std::string error;
    CHECK(decode_image(skim, expected, decoded_image, error));
    CHECK(decoded_image.fingerprint.std_hash == 0x12345678u);
    CHECK(decoded_image.min_reader_version == 0);
    CHECK(image_effective_min_reader_version(decoded_image) ==
          kProtoAbiVersion);

    std::string new_skim;
    application_image rebuilt_image;
    rebuilt_image.fingerprint = expected;
    rebuilt_image.min_reader_version = kProtoAbiVersion;
    CHECK(encode_image(rebuilt_image, new_skim, error));
    CHECK(new_skim.size() > skim.size());

    embed_runtime_profile expected_embed = current_embed_runtime_profile();
    expected_embed.profile = 1; /* fixture is the app profile */
    embed_image decoded_embed;
    embed_error embed_error_value;
    CHECK(decode_embed_image(skie, expected_embed, decoded_embed,
                             embed_error_value, false));
    CHECK(decoded_embed.format_version == kEmbedImageFormatVersion);
    CHECK(decoded_embed.bytecode_ir_codec_version == kProtoAbiVersion);
    CHECK(decoded_embed.std_fingerprint == 0x12345678u);
    CHECK(decoded_embed.min_reader_version == 0);
    CHECK(embed_image_effective_min_reader_version(decoded_embed) ==
          kProtoAbiVersion);

    embed_image rebuilt_embed;
    apply_embed_runtime_profile(rebuilt_embed);
    rebuilt_embed.profile = 1;
    rebuilt_embed.min_reader_version = kProtoAbiVersion;
    std::string new_skie;
    CHECK(encode_embed_image(rebuilt_embed, false, new_skie,
                             embed_error_value));
    CHECK(new_skie.size() > skie.size());

    /* Unknown optional extension on both containers is skipped; an unknown
     * required extension is a clear "newer runtime" error. */
    const std::string optional_block = make_block({{0x03, "xy"}});
    const std::string required_block = make_block({{0x83, ""}});
    const std::string skim_optional =
        with_injected_extension(skim, optional_block);
    CHECK(decode_image(skim_optional, expected, decoded_image, error));
    const std::string skim_required =
        with_injected_extension(skim, required_block);
    CHECK(!decode_image(skim_required, expected, decoded_image, error));
    CHECK(error.find("newer runtime") != std::string::npos);

    const std::string skie_optional =
        with_injected_extension(skie, optional_block);
    CHECK(decode_embed_image(skie_optional, expected_embed, decoded_embed,
                             embed_error_value, false));
    const std::string skie_required =
        with_injected_extension(skie, required_block);
    CHECK(!decode_embed_image(skie_required, expected_embed, decoded_embed,
                              embed_error_value, false));
    CHECK(embed_error_value.kind == embed_error_kind::Format);
    CHECK(embed_error_value.message.find("newer runtime") !=
          std::string::npos);

    /* Newer container formats must report a newer-runtime error. */
    std::string skim_newer(skim.data(), skim.size() - 32);
    write_u16_at(skim_newer, 6, kImageFormatVersion + 1);
    skim_newer = reseal(skim_newer);
    CHECK(!decode_image(skim_newer, expected, decoded_image, error));
    CHECK(error.find("newer runtime") != std::string::npos);

    std::string skie_newer(skie.data(), skie.size() - 32);
    write_u16_at(skie_newer, 6, kEmbedImageFormatVersion + 1);
    skie_newer = reseal(skie_newer);
    CHECK(!decode_embed_image(skie_newer, expected_embed, decoded_embed,
                              embed_error_value, false));
    CHECK(embed_error_value.kind == embed_error_kind::Format);
    CHECK(embed_error_value.message.find("newer runtime") !=
          std::string::npos);
}

void test_requirements_roundtrip() {
    artifact_header expected;
    apply_runtime_profile(expected);
    std::string error;

    application_image image;
    image.fingerprint = expected;
    image.min_reader_version = kProtoAbiVersion;
    std::string bytes;
    CHECK(encode_image(image, bytes, error));
    application_image decoded;
    CHECK(decode_image(bytes, expected, decoded, error));
    CHECK(decoded.min_reader_version == kProtoAbiVersion);
    CHECK(decoded.feature_flags == 0);

    application_image future;
    future.fingerprint = image.fingerprint;
    future.min_reader_version = kProtoAbiVersion + 1;
    std::string future_bytes;
    CHECK(encode_image(future, future_bytes, error));
    CHECK(!decode_image(future_bytes, expected, decoded, error));
    CHECK(error.find("newer runtime") != std::string::npos);

    embed_runtime_profile embed_expected = current_embed_runtime_profile();
    embed_image embed_image_value;
    apply_embed_runtime_profile(embed_image_value);
    std::string embed_bytes;
    embed_error embed_error_value;
    CHECK(encode_embed_image(embed_image_value, false, embed_bytes,
                             embed_error_value));
    embed_image decoded_embed;
    CHECK(decode_embed_image(embed_bytes, embed_expected, decoded_embed,
                             embed_error_value, false));
    CHECK(decoded_embed.min_reader_version == kProtoAbiVersion);

    embed_image future_embed;
    apply_embed_runtime_profile(future_embed);
    future_embed.min_reader_version = kProtoAbiVersion + 1;
    std::string future_embed_bytes;
    CHECK(encode_embed_image(future_embed, false, future_embed_bytes,
                             embed_error_value));
    CHECK(!decode_embed_image(future_embed_bytes, embed_expected,
                              decoded_embed, embed_error_value, false));
    CHECK(embed_error_value.kind == embed_error_kind::Fingerprint);
    CHECK(embed_error_value.message.find("newer runtime") !=
          std::string::npos);
}

void test_opcode_and_payload_compat() {
    static_assert(static_cast<std::uint8_t>(Op::Count) <= 255u,
                  "opcode table must fit in one byte");
    CHECK(static_cast<std::uint8_t>(Op::Nop) == 0u);
    CHECK(static_cast<std::uint8_t>(Op::LoadNull) == 1u);
    CHECK(static_cast<std::uint8_t>(Op::Return) == 112u);

    auto ir = std::make_shared<BytecodeIr>();
    ir->name = "compat";
    ir->package = "compat";
    ir->version = 1;
    Instr load;
    load.op = static_cast<std::uint8_t>(Op::LoadNull);
    ir->code.push_back(load);
    Instr ret;
    ret.op = static_cast<std::uint8_t>(Op::Return);
    ir->code.push_back(ret);
    ir->locs.resize(ir->code.size());

    std::string payload;
    std::string error;
    CHECK(ski_vm_encode_proto_payload(*ir, payload, error));
    std::shared_ptr<BytecodeIr> decoded;
    CHECK(ski_vm_decode_proto_payload(payload, decoded, error));

    /* Optional payload-tail extension is accepted and skipped. */
    const std::string optional_bytes =
        payload + make_block({{0x03, "xy"}});
    CHECK(ski_vm_decode_proto_payload(optional_bytes, decoded, error));
    const std::string required_bytes = payload + make_block({{0x83, ""}});
    CHECK(!ski_vm_decode_proto_payload(required_bytes, decoded, error));
    CHECK(error.find("newer runtime") != std::string::npos);
    CHECK(!ski_vm_decode_proto_payload(payload + "garbage", decoded, error));
    CHECK(starts_with(error, "trailing bytes"));

    /* Unknown opcode is rejected with an explicit newer-runtime error. */
    std::size_t offset = 0;
    auto skip_string = [&]() -> bool {
        if (payload.size() - offset < 4)
            return false;
        const std::uint32_t length = read_compat_u32(payload, offset);
        offset += 4;
        if (length > payload.size() - offset)
            return false;
        offset += length;
        return true;
    };
    CHECK(skip_string());            /* name */
    CHECK(skip_string());            /* package */
    offset += 4 + 4 + 4;             /* def_line, def_column, version */
    offset += 4;                     /* code_count */
    CHECK(offset < payload.size());
    std::string future_opcode = payload;
    future_opcode[offset] = static_cast<char>(Op::Count);
    CHECK(!ski_vm_decode_proto_payload(future_opcode, decoded, error));
    CHECK(error.find("newer runtime") != std::string::npos);
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <fixtures-dir>\n", argv[0]);
        return 2;
    }
    test_extension_codec();
    test_legacy_fixtures(std::filesystem::path(argv[1]));
    test_requirements_roundtrip();
    test_opcode_and_payload_compat();
    if (failures != 0)
        return 1;
    std::printf("bytecode compat: all checks passed\n");
    return 0;
}
