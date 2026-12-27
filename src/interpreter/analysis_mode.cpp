#include "analysis_mode.h"

SKI_THREAD_LOCAL bool g_check_only = false;

check_only_guard::check_only_guard() : previous(g_check_only) {
    g_check_only = true;
}

check_only_guard::~check_only_guard() { g_check_only = previous; }
