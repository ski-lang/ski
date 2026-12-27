#include "http1_pool.h"

#include "net_internal.h"

#include <memory>
#include <vector>

namespace ski {
namespace http_internal {

namespace {

std::vector<std::unique_ptr<pooled_connection>> &connection_pool() {
    static SKI_THREAD_LOCAL std::vector<std::unique_ptr<pooled_connection>> pool;
    return pool;
}

void pool_expire() {
    std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    std::vector<std::unique_ptr<pooled_connection>> &pool = connection_pool();
    for (size_t i = 0; i < pool.size();) {
        if (!pool[i]->in_use &&
            now - pool[i]->last_used > std::chrono::seconds(30)) {
            ski::builtins_internal::close_socket(pool[i]->stream);
            freeval(pool[i]->stream);
            pool.erase(pool.begin() + (std::ptrdiff_t)i);
            continue;
        }
        ++i;
    }
}

} // namespace

void pool_discard(pooled_connection *connection) {
    if (!connection)
        return;
    std::vector<std::unique_ptr<pooled_connection>> &pool = connection_pool();
    for (size_t i = 0; i < pool.size(); ++i) {
        if (pool[i].get() != connection)
            continue;
        ski::builtins_internal::close_socket(connection->stream);
        freeval(connection->stream);
        pool.erase(pool.begin() + (std::ptrdiff_t)i);
        return;
    }
}

pooled_connection *pool_acquire(const std::string &key) {
    pool_expire();
    std::vector<std::unique_ptr<pooled_connection>> &pool = connection_pool();
    for (size_t i = 0; i < pool.size(); ++i) {
        if (!pool[i]->in_use && pool[i]->key == key) {
            pool[i]->in_use = true;
            return pool[i].get();
        }
    }
    return NULL;
}

pooled_connection *pool_add(const std::string &key, value_t *stream) {
    std::unique_ptr<pooled_connection> connection(new pooled_connection());
    connection->stream = stream;
    connection->key = key;
    connection->in_use = true;
    connection->last_used = std::chrono::steady_clock::now();
    pooled_connection *result = connection.get();
    connection_pool().push_back(std::move(connection));
    return result;
}

void pool_release(pooled_connection *connection) {
    if (!connection)
        return;
    connection->in_use = false;
    connection->last_used = std::chrono::steady_clock::now();
}

void pool_shutdown() {
    std::vector<std::unique_ptr<pooled_connection>> &pool = connection_pool();
    for (size_t i = 0; i < pool.size(); ++i) {
        ski::builtins_internal::close_socket(pool[i]->stream);
        freeval(pool[i]->stream);
    }
    pool.clear();
}

} // namespace http_internal
} // namespace ski
