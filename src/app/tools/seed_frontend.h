#ifndef SKI_TOOLS_SEED_FRONTEND_H
#define SKI_TOOLS_SEED_FRONTEND_H

#include <string>
#include <utility>
#include <vector>

#include "diag_collect.h"

enum class frontend_kind {
    cpp,
    seed,
};

/* Parse a frontend selector (`cpp`, `seed`, `ski`, ...). */
bool frontend_parse_kind(const std::string &value, frontend_kind &kind,
                         std::string &error);

/* Resolve the default frontend from SKI_FRONTEND (cpp when unset). */
bool frontend_default_kind(frontend_kind &kind, std::string &error);

const char *frontend_kind_name(frontend_kind kind);

struct seed_frontend_run_result {
    int status = -1;
    std::string stdout_text;
    std::string stderr_text;
    std::string error;
};

struct seed_frontend_diagnostics {
    std::vector<diagnostic_record> records;
    int error_count = 0;
    int warning_count = 0;
};

/* Run the seed frontend driver in `mode` ("lint" or "build") with the
 * remaining positional arguments.  The stage1 seed frontend image is built
 * lazily and cached by source hash so repeated invocations stay inexpensive. */
bool seed_frontend_run(const std::vector<std::string> &args,
                       const std::string &mode,
                       const std::vector<std::string> &package_dirs,
                       seed_frontend_run_result &result);

/* Parse the seed frontend diagnostic JSON array.  When `source_from` is not
 * empty, diagnostics reported against it are rewritten to `source_to` (used
 * for temporary stdin/encoding copies). */
bool seed_frontend_parse_diagnostics(
    const std::string &json, const std::string &source_from,
    const std::string &source_to, seed_frontend_diagnostics &out,
    std::string &error);

void print_seed_diagnostics_text(
    const std::vector<diagnostic_record> &records);

std::string seed_frontend_category(const std::string &code,
                                   DiagnosticSeverity severity);

#endif
