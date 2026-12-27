#include "startup_profile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace ski {
namespace startup_profile {
namespace {

using clock = std::chrono::steady_clock;

struct span_record {
    std::string name;
    int depth;
    double duration;
};

bool read_enabled() {
    const char *value = std::getenv("SKI_STARTUP_STATS");
    if (!value || !*value)
        return false;
    return std::strcmp(value, "0") != 0 && std::strcmp(value, "false") != 0 &&
           std::strcmp(value, "off") != 0 && std::strcmp(value, "no") != 0;
}

double elapsed_ms(clock::time_point end, clock::time_point begin) {
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

SKI_THREAD_LOCAL bool g_enabled = false;
SKI_THREAD_LOCAL bool g_started = false;
SKI_THREAD_LOCAL clock::time_point g_begin;
SKI_THREAD_LOCAL clock::time_point g_last;
SKI_THREAD_LOCAL int g_depth = 0;
SKI_THREAD_LOCAL std::vector<std::pair<std::string, double>> g_marks;
SKI_THREAD_LOCAL std::vector<span_record> g_spans;
SKI_THREAD_LOCAL std::vector<std::pair<std::string, double>> g_accumulated;

struct cache_totals {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t read_bytes = 0;
    std::uint64_t written_bytes = 0;
    double load_ms = 0;
    double save_ms = 0;
};

SKI_THREAD_LOCAL cache_totals g_cache;

} // namespace

bool enabled() { return g_enabled; }

void begin() {
    g_enabled = read_enabled();
    g_started = g_enabled;
    g_depth = 0;
    g_marks.clear();
    g_spans.clear();
    g_accumulated.clear();
    g_cache = cache_totals{};
    if (!g_enabled)
        return;
    g_begin = clock::now();
    g_last = g_begin;
}

void mark(const char *name) {
    if (!g_started)
        return;
    const clock::time_point now = clock::now();
    g_marks.push_back(std::make_pair(std::string(name), elapsed_ms(now, g_last)));
    g_last = now;
}

void finish() {
    if (!g_started)
        return;
    g_started = false;
    const double total = elapsed_ms(clock::now(), g_begin);
    std::fprintf(stderr, "[startup] total_ms=%.3f\n", total);
    for (const auto &entry : g_marks)
        std::fprintf(stderr, "[startup] %-18s %8.3f ms\n",
                     entry.first.c_str(), entry.second);
    if (!g_spans.empty()) {
        std::fprintf(stderr, "[startup] spans:\n");
        for (const auto &entry : g_spans) {
            const std::string indent(2 + entry.depth * 2, ' ');
            std::fprintf(stderr, "[startup] %s%s  %8.3f ms\n",
                         indent.c_str(), entry.name.c_str(), entry.duration);
        }
    }
    for (const auto &entry : g_accumulated)
        std::fprintf(stderr, "[startup] %-18s %8.3f ms (total)\n",
                     entry.first.c_str(), entry.second);
    if (g_cache.hits || g_cache.misses || g_cache.written_bytes) {
        std::fprintf(
            stderr,
            "[startup] bc_cache           hit=%llu miss=%llu read=%lluB "
            "write=%lluB load=%.3f ms save=%.3f ms\n",
            (unsigned long long)g_cache.hits,
            (unsigned long long)g_cache.misses,
            (unsigned long long)g_cache.read_bytes,
            (unsigned long long)g_cache.written_bytes, g_cache.load_ms,
            g_cache.save_ms);
    }
    std::fflush(stderr);
}

void cache_note_read(bool hit, std::size_t bytes, double milliseconds) {
    if (!g_started)
        return;
    if (hit) {
        ++g_cache.hits;
        g_cache.read_bytes += bytes;
    } else {
        ++g_cache.misses;
    }
    g_cache.load_ms += milliseconds;
}

void cache_note_write(std::size_t bytes, double milliseconds) {
    if (!g_started)
        return;
    g_cache.written_bytes += bytes;
    g_cache.save_ms += milliseconds;
}

span_scope::span_scope(const char *name) : active_(false) {
    if (!g_started)
        return;
    name_ = name;
    active_ = true;
    started_ = clock::now();
    g_depth += 1;
}

span_scope::span_scope(const char *prefix, const std::string &detail)
    : active_(false) {
    if (!g_started)
        return;
    name_ = std::string(prefix) + detail;
    active_ = true;
    started_ = clock::now();
    g_depth += 1;
}

span_scope::span_scope(const std::string &name) : span_scope(name.c_str()) {}

span_scope::~span_scope() {
    if (!active_)
        return;
    const clock::time_point now = clock::now();
    g_depth -= 1;
    g_spans.push_back(
        {name_, g_depth, elapsed_ms(now, started_)});
}

accum_scope::accum_scope(const char *name) : active_(false) {
    if (!g_started)
        return;
    name_ = name;
    active_ = true;
    started_ = clock::now();
}

accum_scope::~accum_scope() {
    if (!active_)
        return;
    const double duration =
        elapsed_ms(clock::now(), started_);
    for (auto &entry : g_accumulated) {
        if (entry.first == name_) {
            entry.second += duration;
            return;
        }
    }
    g_accumulated.push_back(std::make_pair(name_, duration));
}

} // namespace startup_profile
} // namespace ski
