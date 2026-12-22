#include "source_compile.h"

namespace ski {
namespace source_compile {
namespace {

hooks g_hooks;

} // namespace

void install(const hooks &value) { g_hooks = value; }

const hooks &current() { return g_hooks; }

} // namespace source_compile
} // namespace ski
