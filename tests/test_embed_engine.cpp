#include "ski_engine.h"
#include "ski_engine_embed.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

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

bool read_file(const char *path, std::string &data) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    data.assign((std::istreambuf_iterator<char>(input)),
                std::istreambuf_iterator<char>());
    return !data.empty();
}

ski_value *host_math_add(void *, ski_engine *engine,
                         const ski_value *const *args, size_t argc) {
    if (argc != 2) {
        ski_engine_set_error(engine, "host.bad_args",
                             "math.add expects two ints");
        return nullptr;
    }
    int64_t left = 0;
    int64_t right = 0;
    if (!ski_engine_as_int(args[0], &left) ||
        !ski_engine_as_int(args[1], &right)) {
        ski_engine_set_error(engine, "host.bad_args",
                             "math.add expects two ints");
        return nullptr;
    }
    return ski_engine_int(engine, left + right);
}

bool int_value(const ski_value *value, int64_t expected) {
    int64_t actual = 0;
    return value && ski_engine_as_int(value, &actual) &&
           actual == expected;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <image.skie>\n",
                     argc > 0 ? argv[0] : "embed_engine_bytecode_test");
        return 2;
    }

    std::string image_bytes;
    if (!read_file(argv[1], image_bytes)) {
        std::fprintf(stderr, "cannot read embedded image: %s\n", argv[1]);
        return 2;
    }

    ski_engine_embedded_image descriptor{};
    descriptor.version = SKI_ENGINE_EMBEDDED_IMAGE_VERSION;
    descriptor.level = SKI_ENGINE_LEVEL_BYTECODE;
    descriptor.data =
        reinterpret_cast<const std::uint8_t *>(image_bytes.data());
    descriptor.size = image_bytes.size();
    descriptor.default_entry = "main";
    descriptor.source_name = "embed_engine_app.ski";
    ski_embed_register_image(&descriptor);

    ski_engine_config config;
    ski_engine_config_init(&config);
    config.source_name = "host-app";
    config.typecheck = 0;

    ski_engine *engine = ski_engine_new(&config);
    if (!engine) {
        std::fprintf(stderr, "ski_engine_new failed\n");
        return 1;
    }
    CHECK(ski_engine_new(&config) == nullptr);

    ski_engine_image_info info;
    std::memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    CHECK(ski_engine_embed_info(engine, &info) == 1);
    CHECK(info.size == sizeof(info));
    CHECK(info.version == SKI_ENGINE_IMAGE_INFO_VERSION);
    CHECK(info.format_version == 1);
    CHECK(info.runtime_abi_hash != 0);
    CHECK(info.bytecode_ir_codec_version != 0);
    CHECK(info.std_fingerprint != 0);
    CHECK(info.profile <= 2);
    CHECK(info.level == 0);
    CHECK(info.default_entry != nullptr &&
          std::strcmp(info.default_entry, "main") == 0);
    CHECK(info.source_name != nullptr &&
          std::strlen(info.source_name) > 0);
    CHECK(ski_engine_embed_info(engine, nullptr) == 0);
    CHECK(std::strcmp(ski_engine_last_error_kind(engine),
                      "engine.argument") == 0);

    ski_host_function functions[] = {
        {"math.add", nullptr, nullptr, host_math_add, nullptr},
    };
    ski_value *result = nullptr;
    CHECK(ski_engine_run_entry(engine, "main", functions, 1, &result) ==
          SKI_OK);
    CHECK(int_value(result, 42));
    ski_engine_value_free(engine, result);

    /* NULL entry uses the manifest/image default entry. */
    result = nullptr;
    CHECK(ski_engine_run_entry(engine, nullptr, functions, 1, &result) ==
          SKI_OK);
    CHECK(int_value(result, 42));
    ski_engine_value_free(engine, result);

    result = reinterpret_cast<ski_value *>(1);
    CHECK(ski_engine_run_entry(engine, "missing", functions, 1, &result) ==
          SKI_ERROR);
    CHECK(result == nullptr);
    CHECK(std::strcmp(ski_engine_last_error_kind(engine), "engine.entry") ==
          0);

    /* Source execution is deliberately unavailable in an embedded runtime. */
    CHECK(ski_engine_run_file(engine, "main.ski", "main", nullptr, 0,
                              &result) == SKI_ERROR);
    CHECK(std::strcmp(ski_engine_last_error_kind(engine),
                      "engine.unsupported") == 0);

    ski_status wrong_thread_status = SKI_OK;
    std::thread wrong_thread([&]() {
        wrong_thread_status =
            ski_engine_run_entry(engine, "main", functions, 1, nullptr);
    });
    wrong_thread.join();
    CHECK(wrong_thread_status == SKI_ERROR);

    ski_engine_free(engine);

    /* A fresh engine in the same thread can reuse the registered image and
     * initializes its top-level scope again. */
    engine = ski_engine_new(&config);
    CHECK(engine != nullptr);
    result = nullptr;
    CHECK(ski_engine_run_entry(engine, nullptr, functions, 1, &result) ==
          SKI_OK);
    CHECK(int_value(result, 42));
    ski_engine_value_free(engine, result);
    ski_engine_free(engine);

    if (failures != 0)
        return 1;
    std::printf("embedded bytecode engine: all checks passed\n");
    return 0;
}
