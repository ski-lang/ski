#include "ski_engine.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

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

bool int_value(ski_value *value, int64_t expected) {
    int64_t actual = 0;
    const bool ok = ski_engine_as_int(value, &actual) && actual == expected;
    return ok;
}

std::string write_script(const std::string &source) {
    /* Unique per process/call so the AST and VM CTest targets can run in
     * parallel without replacing each other's temporary entry script. */
    static std::atomic<unsigned long long> script_counter{0};
#ifdef _WIN32
    const long long process_id = (long long)_getpid();
#else
    const long long process_id = (long long)getpid();
#endif
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("ski_engine_api_test_" + std::to_string(process_id) + "_" +
         std::to_string(script_counter.fetch_add(1)) + ".ski");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << source;
    return path.string();
}

ski_status run_script(ski_engine *engine, const std::string &source,
                      const char *entry, ski_value **result,
                      bool expect_failure = false) {
    const std::string path = write_script(source);
    const ski_status status = ski_engine_run_file(
        engine, path.c_str(), entry, nullptr, 0, result);
    if (status != SKI_OK && !expect_failure) {
        std::fprintf(stderr,
                     "run_script failed (%s, entry %s): %s: %s\n",
                     path.c_str(), entry ? entry : "<none>",
                     ski_engine_last_error_kind(engine),
                     ski_engine_last_error_message(engine));
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return status;
}

} // namespace

extern "C" int ski_engine_header_compile_check(void);

int main() {
    CHECK(ski_engine_header_compile_check() == 0);

    ski_engine_config config;
    ski_engine_config_init(&config);
    CHECK(config.size == sizeof(config));
    CHECK(config.typecheck == 2);
    CHECK(config.source_path == nullptr);
    CHECK(config.package_paths == nullptr);
    CHECK(config.package_path_count == 0);

    ski_engine *engine = ski_engine_new(&config);
    CHECK(engine != nullptr);
    if (!engine)
        return 1;

    /* One engine per thread. */
    CHECK(ski_engine_new(&config) == nullptr);

    ski_value *result = nullptr;
    CHECK(run_script(engine, "func main(host) { return 1 + 2; }", "main",
                     &result) == SKI_OK);
    CHECK(int_value(result, 3));
    ski_engine_value_free(engine, result);

    CHECK(run_script(engine,
                     "let x = 4;\nfunc main2(host) { return x * 3; }",
                     "main2", &result) == SKI_OK);
    CHECK(int_value(result, 12));
    ski_engine_value_free(engine, result);

    CHECK(run_script(engine,
                     "func add(a, b) { return a + b; }\n"
                     "func main3(host) { return add(2, 3); }",
                     "main3", &result) == SKI_OK);
    CHECK(int_value(result, 5));
    ski_engine_value_free(engine, result);

    CHECK(run_script(engine,
                     "import std;\n"
                     "func main4(host) { return std.string.trim(\"  hi  \"); }",
                     "main4", &result) == SKI_OK);
    CHECK(result != nullptr &&
          std::strcmp(ski_engine_as_string(result), "hi") == 0);
    ski_engine_value_free(engine, result);

    /* Without an entry the file's last value is returned. */
    CHECK(run_script(engine, "1 + 2", nullptr, &result) == SKI_OK);
    CHECK(int_value(result, 3));
    ski_engine_value_free(engine, result);

    /* A missing entry is reported by name. */
    CHECK(run_script(engine, "func other(host) { return 1; }", "main_missing",
                     &result, true) == SKI_ERROR);
    CHECK(result == nullptr);
    CHECK(std::strcmp(ski_engine_last_error_kind(engine), "engine.entry") ==
          0);

    result = (ski_value *)1;
    CHECK(run_script(engine, "let broken = ;", nullptr, &result, true) ==
          SKI_ERROR);
    CHECK(result == nullptr);
    CHECK(std::strlen(ski_engine_last_error_kind(engine)) > 0);
    CHECK(std::strstr(ski_engine_last_error_message(engine),
                      "syntax error") != nullptr);

    CHECK(run_script(engine, "missing_symbol_value", nullptr, &result, true) ==
          SKI_ERROR);
    CHECK(result == nullptr);
    CHECK(std::strlen(ski_engine_last_error_kind(engine)) > 0);

    ski_value *list = ski_engine_list(engine);
    CHECK(list != nullptr);
    CHECK(ski_engine_list_push(engine, list, ski_engine_int(engine, 7)));
    CHECK(ski_engine_list_push(engine, list, ski_engine_int(engine, 8)));
    CHECK(ski_engine_list_len(list) == 2);
    ski_value *item = ski_engine_list_get(engine, list, 1);
    CHECK(int_value(item, 8));
    ski_engine_value_free(engine, item);
    CHECK(ski_engine_list_get(engine, list, 2) == nullptr);
    ski_engine_value_free(engine, list);

    ski_value *dict = ski_engine_dict(engine);
    CHECK(dict != nullptr);
    CHECK(ski_engine_dict_set(engine, dict, "answer",
                              ski_engine_int(engine, 41)));
    CHECK(ski_engine_dict_set(engine, dict, "answer",
                              ski_engine_int(engine, 42)));
    CHECK(ski_engine_dict_len(dict) == 1);
    ski_value *entry = ski_engine_dict_get(engine, dict, "answer");
    CHECK(int_value(entry, 42));
    ski_engine_value_free(engine, entry);
    CHECK(ski_engine_dict_get(engine, dict, "absent") == nullptr);
    ski_engine_value_free(engine, dict);

    ski_value *boolean = ski_engine_bool(engine, 1);
    int bool_out = 0;
    CHECK(ski_engine_as_bool(boolean, &bool_out) && bool_out == 1);
    ski_engine_value_free(engine, boolean);

    ski_value *floating = ski_engine_float(engine, 2.5);
    double float_out = 0;
    CHECK(ski_engine_as_float(floating, &float_out) &&
          std::fabs(float_out - 2.5) < 1e-9);
    ski_engine_value_free(engine, floating);

    const char payload[] = {'a', '\0', 'b'};
    ski_value *bytes = ski_engine_bytes(engine, payload, sizeof payload);
    size_t bytes_len = 0;
    const void *bytes_data = ski_engine_as_bytes(bytes, &bytes_len);
    CHECK(bytes_data != nullptr && bytes_len == sizeof payload &&
          std::memcmp(bytes_data, payload, sizeof payload) == 0);
    ski_engine_value_free(engine, bytes);

    ski_value *null_value = ski_engine_null(engine);
    CHECK(ski_engine_is_null(null_value));
    ski_engine_value_free(engine, null_value);

    /* Calls from a non-owner thread must be rejected, not executed. */
    const std::string thread_script = write_script("1 + 1");
    ski_status thread_status = SKI_OK;
    bool wrong_thread_dup_null = false;
    ski_value *owner_value = ski_engine_int(engine, 99);
    CHECK(int_value(owner_value, 99));
    std::thread other([&]() {
        wrong_thread_dup_null =
            ski_engine_value_dup(engine, owner_value) == nullptr;
        ski_engine_value_free(engine, owner_value);
        thread_status = ski_engine_run_file(
            engine, thread_script.c_str(), nullptr, nullptr, 0, nullptr);
    });
    other.join();
    std::error_code thread_ec;
    std::filesystem::remove(thread_script, thread_ec);
    CHECK(wrong_thread_dup_null);
    CHECK(int_value(owner_value, 99));
    ski_engine_value_free(engine, owner_value);
    CHECK(thread_status == SKI_ERROR);
    CHECK(std::strstr(ski_engine_last_error_message(engine),
                      "owner thread") != nullptr);

    ski_engine_free(engine);

    /* A fresh engine in the same thread can reuse the process setup. */
    engine = ski_engine_new(&config);
    CHECK(engine != nullptr);
    if (engine) {
        CHECK(run_script(engine, "\"again\"", nullptr, &result) == SKI_OK);
        CHECK(result != nullptr &&
              std::strcmp(ski_engine_as_string(result), "again") == 0);
        ski_engine_value_free(engine, result);
        ski_engine_free(engine);
    }

    if (failures) {
        std::fprintf(stderr, "engine C API: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("engine C API: all checks passed\n");
    return 0;
}
