#include "runtime_context.h"

#include <atomic>

namespace {
SKI_THREAD_LOCAL ski_context *current_context = nullptr;
std::atomic<ski_builtin_method_resolver> builtin_method_resolver{nullptr};
}

ski_context *ski_context_current() {
    return current_context;
}

void ski_context_set(ski_context *ctx) {
    current_context = ctx;
}

void ski_context_set_builtin_method_resolver(
    ski_builtin_method_resolver resolver) {
    builtin_method_resolver.store(resolver, std::memory_order_release);
}

int ski_context_builtin_method_id(int receiver, const char *name) {
    ski_builtin_method_resolver resolver =
        builtin_method_resolver.load(std::memory_order_acquire);
    return resolver ? resolver(receiver, name) : -1;
}
