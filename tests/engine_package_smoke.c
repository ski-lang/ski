/* Release/package smoke test for the installed embedded engine.
 *
 * Usage: engine_package_smoke <script.ski>
 * The script imports std and evaluates to the integer 3.
 */
#include "ski_engine.h"

#include <stdint.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <script.ski>\n", argv[0]);
        return 2;
    }

    ski_engine_config config;
    ski_engine_config_init(&config);
    ski_engine *engine = ski_engine_new(&config);
    if (!engine) {
        fprintf(stderr, "ski_engine_new failed\n");
        return 3;
    }

    ski_value *result = NULL;
    if (ski_engine_run_file(engine, argv[1], NULL, NULL, 0, &result) !=
        SKI_OK) {
        fprintf(stderr, "%s: %s\n", ski_engine_last_error_kind(engine),
                ski_engine_last_error_message(engine));
        ski_engine_free(engine);
        return 4;
    }

    int64_t value = 0;
    const int ok = result != NULL && ski_engine_as_int(result, &value) &&
                   value == 3;
    ski_engine_value_free(engine, result);
    ski_engine_free(engine);
    if (!ok) {
        fprintf(stderr, "unexpected result (status=%d, value=%lld)\n", ok,
                (long long)value);
        return 5;
    }
    return 0;
}
