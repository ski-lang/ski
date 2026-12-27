#include "user_macros_internal.h"

/*
 * Single definition of the thread-local macro state shared by the
 * user_macros units.  Inline SKI_THREAD_LOCAL variables are not usable here:
 * the MinGW PE/COFF linker reports the per-TU TLS init function as a
 * multiple definition.
 */
namespace ski {
namespace user_macros_internal {

SKI_THREAD_LOCAL std::vector<macro_entry> g_macros;
SKI_THREAD_LOCAL std::vector<std::vector<macro_entry>> g_saved_macros;
SKI_THREAD_LOCAL std::unordered_map<std::string,
                                std::unordered_map<std::string,
                                                   exported_macro_entry>>
    g_exported_macros;
SKI_THREAD_LOCAL std::string g_export_key;
SKI_THREAD_LOCAL bool g_template_mode = false;
SKI_THREAD_LOCAL int g_defer_block_calls = 0;
SKI_THREAD_LOCAL int g_next_expansion_id = 1;
SKI_THREAD_LOCAL int g_expansion_depth = 0;

} // namespace user_macros_internal
} // namespace ski
