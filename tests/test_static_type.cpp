#include "static_type.h"

#include <cstdio>
#include <thread>

using ski::typecheck::TypeNode;

int main() {
    const TypeNode *main_node =
        ski::typecheck::type_named("static_type_test", "CrossThread");
    const TypeNode *thread_node = nullptr;
    std::thread worker([&thread_node] {
        thread_node =
            ski::typecheck::type_named("static_type_test", "CrossThread");
    });
    worker.join();

    if (!main_node || !thread_node) {
        std::fprintf(stderr, "type interning returned null\n");
        return 1;
    }
    if (main_node != thread_node) {
        std::fprintf(stderr,
                     "type nodes are not shared across threads\n");
        return 1;
    }
    if (thread_node->name != "CrossThread") {
        std::fprintf(stderr, "unexpected type name: %s\n",
                     thread_node->name.c_str());
        return 1;
    }

    /* Read the node after the interning thread has exited; the pool must
     * keep process lifetime rather than thread lifetime. */
    const TypeNode *nullable = ski::typecheck::type_nullable(thread_node);
    if (!nullable) {
        std::fprintf(stderr, "type_nullable returned null\n");
        return 1;
    }
    const TypeNode *other =
        ski::typecheck::type_named("static_type_test", "Other");
    const TypeNode *intersection = ski::typecheck::type_container(
        TYPE_INTERSECTION, {thread_node, other});
    if (intersection->display != "CrossThread & Other") {
        std::fprintf(stderr, "unexpected intersection display: %s\n",
                     intersection->display.c_str());
        return 1;
    }
    std::printf("ok: %s -> %s\n", thread_node->name.c_str(),
                nullable->display.c_str());
    return 0;
}
