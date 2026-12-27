#include "embed_image.h"
#include "sha256.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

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

using namespace ski::bc::store;

void reseal(std::string &data) {
    if (data.size() < 32)
        return;
    const std::string digest =
        ski_sha256_bytes(std::string_view(data.data(), data.size() - 32));
    std::memcpy(data.data() + data.size() - 32, digest.data(), 32);
}

void put_bytes(std::string &data, std::size_t offset, const char *bytes,
               std::size_t size) {
    if (offset + size <= data.size())
        std::memcpy(data.data() + offset, bytes, size);
}

embed_image make_image() {
    embed_image image;
    apply_embed_runtime_profile(image);
    image.typecheck_mode = 2;
    image.source_name = "main.ski";
    image.entry_name = "main";
    image.line_count = 7;
    image.entry_irs.push_back("entry-ir");
    embed_image_module first;
    first.path = "std.adapter";
    first.version = "std";
    first.key = "key-1";
    first.source_name = "<std.adapter>";
    first.payload = "module-ir-1";
    image.modules.push_back(first);
    embed_image_module second;
    second.path = "app.helper";
    second.version = "0.1.0";
    second.key = "key-2";
    second.source_name = "helper.ski";
    second.payload = "module-ir-2";
    image.modules.push_back(second);
    return image;
}

} // namespace

int main() {
    const embed_runtime_profile expected = current_embed_runtime_profile();
    const embed_image source = make_image();
    std::string encoded;
    embed_error error;
    CHECK(encode_embed_image(source, false, encoded, error));
    CHECK(error.kind == embed_error_kind::None);
    CHECK(encoded.size() > 32);
    CHECK(std::memcmp(encoded.data(), kEmbedImageMagic, 6) == 0);
    CHECK(std::strcmp(embed_error_kind_name(error.kind), "none") == 0);
    CHECK(std::strcmp(embed_profile_name(source.profile),
                      SKI_PROFILE_ID == 0   ? "embed"
                      : SKI_PROFILE_ID == 1 ? "app"
                                            : "full") == 0);

    embed_image decoded;
    CHECK(decode_embed_image(encoded, expected, decoded, error, false));
    CHECK(decoded.format_version == kEmbedImageFormatVersion);
    CHECK(decoded.min_reader_version == expected.bytecode_ir_codec_version);
    CHECK(decoded.feature_flags == 0);
    CHECK(decoded.source_name == "main.ski");
    CHECK(decoded.entry_name == "main");
    CHECK(decoded.line_count == 7);
    CHECK(decoded.entry_irs.size() == 1 &&
          decoded.entry_irs[0] == "entry-ir");
    CHECK(decoded.modules.size() == 2);
    CHECK(decoded.modules[0].path == "std.adapter" &&
          decoded.modules[0].payload == "module-ir-1");
    CHECK(decoded.modules[1].path == "app.helper" &&
          decoded.modules[1].payload == "module-ir-2");

    std::string compressed;
    CHECK(encode_embed_image(source, true, compressed, error));
    CHECK(!compressed.empty());
    embed_image unpacked;
    CHECK(decode_embed_image(compressed, expected, unpacked, error, false));
    CHECK(unpacked.compressed);
    CHECK(unpacked.modules.size() == 2 &&
          unpacked.modules[1].payload == "module-ir-2");

    std::string bad = encoded;
    bad[bad.size() - 1] ^= 0x01;
    CHECK(!decode_embed_image(bad, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Checksum);
    CHECK(std::strcmp(embed_error_kind_name(error.kind), "embed.checksum") == 0);

    /* Image compatibility is governed by the supported BytecodeIr ABI range;
     * the runtime profile's std fingerprint is diagnostic metadata only. */
    embed_runtime_profile other_std = expected;
    other_std.std_fingerprint ^= 1u;
    CHECK(decode_embed_image(encoded, other_std, decoded, error, false));
    CHECK(decoded.std_fingerprint == source.std_fingerprint);

    std::string future_abi = encoded;
    const uint32_t too_new_abi = expected.bytecode_ir_codec_version + 1;
    char abi_bytes[4];
    for (int i = 0; i < 4; ++i)
        abi_bytes[i] = (char)((too_new_abi >> (8 * i)) & 0xFFu);
    put_bytes(future_abi, 20, abi_bytes, 4);
    reseal(future_abi);
    CHECK(!decode_embed_image(future_abi, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Fingerprint);
    CHECK(error.message.find("newer runtime") != std::string::npos);

    embed_runtime_profile wrong = expected;
    wrong.profile = (wrong.profile == 0) ? 1 : 0;
    CHECK(!decode_embed_image(encoded, wrong, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Fingerprint);

    embed_image future_reader = make_image();
    future_reader.min_reader_version = expected.bytecode_ir_codec_version + 1;
    std::string future_reader_encoded;
    CHECK(encode_embed_image(future_reader, false, future_reader_encoded,
                             error));
    CHECK(!decode_embed_image(future_reader_encoded, expected, decoded, error,
                              false));
    CHECK(error.kind == embed_error_kind::Fingerprint);
    CHECK(error.message.find("newer runtime") != std::string::npos);

    embed_image future_feature = make_image();
    future_feature.feature_flags = 1u;
    std::string future_feature_encoded;
    CHECK(encode_embed_image(future_feature, false, future_feature_encoded,
                             error));
    CHECK(!decode_embed_image(future_feature_encoded, expected, decoded, error,
                              false));
    CHECK(error.kind == embed_error_kind::Fingerprint);
    CHECK(error.message.find("newer runtime") != std::string::npos);

    std::string future_format = encoded;
    const char new_format[2] = {3, 0};
    put_bytes(future_format, 6, new_format, 2);
    reseal(future_format);
    CHECK(!decode_embed_image(future_format, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Format);
    CHECK(error.message.find("newer runtime") != std::string::npos);

    std::string old_format = encoded;
    const char old_format_bytes[2] = {1, 0};
    put_bytes(old_format, 6, old_format_bytes, 2);
    reseal(old_format);
    CHECK(!decode_embed_image(old_format, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Format);

    std::string format_bad = encoded;
    const char magic_x = 'X';
    put_bytes(format_bad, 0, &magic_x, 1);
    reseal(format_bad);
    CHECK(!decode_embed_image(format_bad, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Format);

    std::string flags_bad = encoded;
    const char unknown_flag[4] = {0x02, 0x00, 0x00, 0x00};
    put_bytes(flags_bad, 12, unknown_flag, 4);
    reseal(flags_bad);
    CHECK(!decode_embed_image(flags_bad, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Format);

    std::string header_bad = encoded;
    const char too_large_header[4] = {'\xFF', '\xFF', '\xFF', '\x7F'};
    put_bytes(header_bad, 8, too_large_header, 4);
    reseal(header_bad);
    CHECK(!decode_embed_image(header_bad, expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Limit);

    CHECK(!decode_embed_image(std::string_view(encoded).substr(0, 4),
                              expected, decoded, error, false));
    CHECK(error.kind == embed_error_kind::Truncated);

    /* A structurally valid container whose BytecodeIr payload is malformed must
     * fail verified decoding with embed.payload, never reach execution. */
    embed_image bad_proto = make_image();
    bad_proto.modules[0].payload = "not-a-ir";
    std::string bad_proto_encoded;
    CHECK(encode_embed_image(bad_proto, false, bad_proto_encoded, error));
    embed_image rejected;
    CHECK(!decode_embed_image(bad_proto_encoded, expected, rejected, error,
                              true));
    CHECK(error.kind == embed_error_kind::Payload);

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "ski_embed_image_test.skie";
    CHECK(write_embed_image_file(path.string(), encoded, error));
    embed_image file_decoded;
    CHECK(read_embed_image_file(path.string(), expected, file_decoded, error,
                                false));
    CHECK(file_decoded.modules.size() == 2 &&
          file_decoded.modules[0].payload == "module-ir-1");
    std::error_code ec;
    std::filesystem::remove(path, ec);

    if (failures != 0)
        return 1;
    std::printf("embed image: all checks passed\n");
    return 0;
}
