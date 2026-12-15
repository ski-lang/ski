#include "user_macros_internal.h"

/*
 * Single definition of the thread-local macro state shared by the
 * user_macros units.  Inline thread_local variables are not usable here:
 * the MinGW PE/COFF linker reports the per-TU TLS init function as a
 * multiple definition.
 */
namespace ski {
namespace user_macros_internal {

thread_local std::vector<macro_entry> g_macros;
thread_local std::vector<std::vector<macro_entry>> g_saved_macros;
thread_local std::unordered_map<std::string,
                                std::unordered_map<std::string,
                                                   exported_macro_entry>>
    g_exported_macros;
thread_local std::string g_export_key;
thread_local bool g_template_mode = false;
thread_local int g_defer_block_calls = 0;
thread_local int g_next_expansion_id = 1;
thread_local int g_expansion_depth = 0;

} // namespace user_macros_internal
} // namespace ski
