#include "ski_engine.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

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

int main() {
    ski_engine_config config;
    ski_engine_config_init(&config);
    config.source_name = "native-host";
    config.typecheck = 0;

    ski_engine *engine = ski_engine_new(&config);
    if (!engine) {
        std::fprintf(stderr, "ski_engine_new failed: embedded native "
                             "provider did not attach\n");
        return 1;
    }

    ski_engine_image_info info;
    std::memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    CHECK(ski_engine_embed_info(engine, &info) == 1);
    CHECK(info.version == SKI_ENGINE_IMAGE_INFO_VERSION);
    CHECK(info.format_version == 1);
    CHECK(info.level == 1);
    CHECK(info.default_entry != nullptr &&
          std::strcmp(info.default_entry, "main") == 0);

    ski_host_function functions[] = {
        {"math.add", nullptr, nullptr, host_math_add, nullptr},
    };
    ski_value *result = nullptr;
    CHECK(ski_engine_run_entry(engine, "main", functions, 1, &result) ==
          SKI_OK);
    CHECK(int_value(result, 42));
    ski_engine_value_free(engine, result);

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

    CHECK(ski_engine_run_file(engine, "main.ski", "main", nullptr, 0,
                              &result) == SKI_ERROR);
    CHECK(std::strcmp(ski_engine_last_error_kind(engine),
                      "engine.unsupported") == 0);

    ski_engine_free(engine);

    /* A fresh engine can reuse the linked static provider. */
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
    std::printf("embedded native engine: all checks passed\n");
    return 0;
}
