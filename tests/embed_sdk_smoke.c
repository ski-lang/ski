/* Minimal host smoke used by release-package checks after `ski embed sdk`.
 * Usage: embed_sdk_smoke <expected-level>
 * The generated SDK image must call math.add(40, 2) -> 42. */
#include <ski/ski_engine.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ski_value *add(void *ud, ski_engine *engine,
                      const ski_value *const *args, size_t argc) {
    (void)ud;
    int64_t left = 0;
    int64_t right = 0;
    if (argc != 2 || !ski_engine_as_int(args[0], &left) ||
        !ski_engine_as_int(args[1], &right)) {
        ski_engine_set_error(engine, "host.bad_args", "expected two ints");
        return NULL;
    }
    return ski_engine_int(engine, left + right);
}

int main(int argc, char **argv) {
    const unsigned expected = argc > 1 ? (unsigned)atoi(argv[1]) : 0u;
    ski_engine_config config;
    ski_engine_config_init(&config);
    config.typecheck = 0;
    ski_engine *engine = ski_engine_new(&config);
    if (!engine) {
        fprintf(stderr, "ski_engine_new failed\n");
        return 1;
    }
    ski_engine_image_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (!ski_engine_embed_info(engine, &info) || info.level != expected ||
        !info.default_entry || strcmp(info.default_entry, "main") != 0) {
        fprintf(stderr, "unexpected embedded image info\n");
        ski_engine_free(engine);
        return 1;
    }
    ski_host_function functions[] = {
        {"math.add", NULL, NULL, add, NULL},
    };
    ski_value *result = NULL;
    if (ski_engine_run_entry(engine, NULL, functions, 1, &result) !=
        SKI_OK) {
        fprintf(stderr, "%s: %s\n", ski_engine_last_error_kind(engine),
                ski_engine_last_error_message(engine));
        ski_engine_free(engine);
        return 1;
    }
    int64_t value = 0;
    const int ok = result && ski_engine_as_int(result, &value) &&
                   value == 42;
    ski_engine_value_free(engine, result);
    ski_engine_free(engine);
    if (!ok) {
        fprintf(stderr, "unexpected entry result\n");
        return 1;
    }
    printf("embed sdk smoke ok level=%u\n", expected);
    return 0;
}
