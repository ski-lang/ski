#ifndef SKI_STARTUP_PROFILE_H
#define SKI_STARTUP_PROFILE_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ski {
namespace startup_profile {

/* Startup profiling is enabled by setting SKI_STARTUP_STATS=1.  Marks are
 * only meaningful on the main thread while the interpreter is starting; the
 * profiler is not thread safe. */
bool enabled();
void begin();
void mark(const char *name);
void finish();

/* Bytecode-cache counters folded into the startup report.  Reads record a
 * hit or miss with the artifact size and load time; writes record the saved
 * size and save time. */
void cache_note_read(bool hit, std::size_t bytes, double milliseconds);
void cache_note_write(std::size_t bytes, double milliseconds);

/* Records the lifetime of a scope.  Spans may nest; finish() prints them with
 * indentation so a package import can be seen together with its nested work. */
class span_scope {
  public:
    explicit span_scope(const char *name);
    /* Prefix + detail: the string is only built when profiling is active. */
    span_scope(const char *prefix, const std::string &detail);
    explicit span_scope(const std::string &name);
    ~span_scope();

    span_scope(const span_scope &) = delete;
    span_scope &operator=(const span_scope &) = delete;

  private:
    bool active_;
    std::string name_;
    std::chrono::steady_clock::time_point started_;
};

/* Like span_scope, but repeated scopes with the same name are summed and
 * printed once: for work interleaved with something else (per-statement
 * type checking inside the parser). */
class accum_scope {
  public:
    explicit accum_scope(const char *name);
    ~accum_scope();

    accum_scope(const accum_scope &) = delete;
    accum_scope &operator=(const accum_scope &) = delete;

  private:
    bool active_;
    std::string name_;
    std::chrono::steady_clock::time_point started_;
};

} // namespace startup_profile
} // namespace ski

#endif
