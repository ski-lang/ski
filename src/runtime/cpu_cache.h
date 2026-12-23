#ifndef SKI_CPU_CACHE_H
#define SKI_CPU_CACHE_H

#include <cstddef>

namespace ski {
namespace cpu {

/* Data-cache hierarchy of the running CPU.  Sizes are bytes; `line_size` is
 * the cache line.  Unknown levels are left at their documented defaults. */
struct cache_topology {
    std::size_t line_size = 64;
    std::size_t l1d = 32 * 1024;
    std::size_t l2 = 512 * 1024;
    std::size_t l3 = 8 * 1024 * 1024;
};

/*
 * Probe the cache hierarchy (CPUID on x86, the Windows cache API, Linux
 * sysfs or macOS sysctl elsewhere).  The result is not cached here: callers
 * that need it repeatedly should keep one copy.  SKI_CACHE_OVERRIDE
 * ("l1=32768,l2=262144,l3=8388608,line=64") replaces individual fields,
 * which keeps tuning and tests deterministic.
 */
cache_topology detect_cache_topology();

} // namespace cpu
} // namespace ski

#endif
