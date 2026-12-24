#include "cpu_cache.h"

#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#elif defined(__linux__)
#include <filesystem>
#include <fstream>
#endif

#if (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#define SKI_CACHE_CPUID 1
#else
#define SKI_CACHE_CPUID 0
#endif

namespace ski {
namespace cpu {
namespace {

std::size_t next_power_of_two(std::size_t value) {
    if (value == 0)
        return 1;
    std::size_t result = 1;
    while (result < value)
        result <<= 1;
    return result;
}

#if SKI_CACHE_CPUID
/* Deterministic cache parameters (Intel leaf 4, AMD leaf 0x8000001D). */
bool cpuid_cache_topology(cache_topology &topology) {
    unsigned int max_leaf = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    if (!__get_cpuid_max(0, nullptr))
        return false;
    max_leaf = __get_cpuid_max(0, nullptr);
    bool found = false;
    auto scan = [&](unsigned int leaf) {
        for (unsigned int index = 0; index < 16; ++index) {
            unsigned int eax = 0;
            unsigned int reg_b = 0;
            unsigned int reg_c = 0;
            unsigned int reg_d = 0;
            if (!__get_cpuid_count(leaf, index, &eax, &reg_b, &reg_c, &reg_d))
                return;
            const unsigned int type = eax & 0x1F;
            if (type == 0)
                return;
            if (type != 1 && type != 3)
                continue; /* data or unified only */
            const unsigned int level = (eax >> 5) & 0x7;
            const unsigned int line = (reg_b & 0xFFF) + 1;
            const unsigned int partitions = ((reg_b >> 12) & 0x3FF) + 1;
            const unsigned int ways = ((reg_b >> 22) & 0x3FF) + 1;
            const unsigned int sets = reg_c + 1;
            const std::size_t size =
                (std::size_t)line * partitions * ways * sets;
            if (line > 0)
                topology.line_size = line;
            if (level == 1 && type == 1)
                topology.l1d = size;
            else if (level == 2)
                topology.l2 = size;
            else if (level == 3)
                topology.l3 = size;
            found = true;
        }
    };
    scan(4);
    if (max_leaf >= 0x8000001D)
        scan(0x8000001D);
    return found;
}
#endif

#if defined(__linux__)
std::size_t parse_size(const std::string &text) {
    if (text.empty())
        return 0;
    std::size_t value = std::strtoull(text.c_str(), nullptr, 10);
    const char suffix = text.back();
    if (suffix == 'K' || suffix == 'k')
        value *= 1024;
    else if (suffix == 'M' || suffix == 'm')
        value *= 1024 * 1024;
    return value;
}

bool sysfs_cache_topology(cache_topology &topology) {
    namespace fs = std::filesystem;
    const fs::path root("/sys/devices/system/cpu/cpu0/cache");
    std::error_code ec;
    if (!fs::is_directory(root, ec))
        return false;
    bool found = false;
    for (const fs::directory_entry &entry : fs::directory_iterator(root, ec)) {
        if (ec || !entry.is_directory(ec))
            continue;
        auto read = [&](const char *name) {
            std::ifstream in(entry.path() / name);
            std::string value;
            std::getline(in, value);
            return value;
        };
        const std::string level_text = read("level");
        const std::string type = read("type");
        const std::string size_text = read("size");
        const std::string line_text = read("coherency_line_size");
        if (level_text.empty() || size_text.empty())
            continue;
        const int level = std::atoi(level_text.c_str());
        const std::size_t size = parse_size(size_text);
        const std::size_t line = std::strtoull(line_text.c_str(), nullptr, 10);
        if (line > 0)
            topology.line_size = line;
        if (level == 1 && type == "Data") {
            topology.l1d = size;
            found = true;
        } else if (level == 2 && type != "Instruction") {
            topology.l2 = size;
            found = true;
        } else if (level == 3) {
            topology.l3 = size;
            found = true;
        }
    }
    return found;
}
#endif

#if defined(_WIN32)
bool windows_cache_topology(cache_topology &topology) {
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &length);
    if (length == 0)
        return false;
    std::string buffer(length, '\0');
    if (!GetLogicalProcessorInformationEx(
            RelationCache,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                buffer.data()),
            &length))
        return false;
    bool found = false;
    for (DWORD offset = 0; offset < length;) {
        const auto *info =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(
                buffer.data() + offset);
        if (info->Relationship == RelationCache) {
            const CACHE_RELATIONSHIP &cache = info->Cache;
            if (cache.Type != CacheData && cache.Type != CacheUnified) {
                offset += info->Size;
                continue;
            }
            if (cache.LineSize > 0)
                topology.line_size = cache.LineSize;
            if (cache.Level == 1 && cache.Type == CacheData)
                topology.l1d = cache.CacheSize;
            else if (cache.Level == 2)
                topology.l2 = cache.CacheSize;
            else if (cache.Level == 3)
                topology.l3 = cache.CacheSize;
            found = true;
        }
        offset += info->Size;
    }
    return found;
}
#elif defined(__APPLE__)
bool macos_cache_topology(cache_topology &topology) {
    bool found = false;
    auto query = [&](const char *name, std::size_t &target) {
        std::uint64_t value = 0;
        std::size_t size = sizeof(value);
        if (sysctlbyname(name, &value, &size, nullptr, 0) == 0 && value > 0) {
            target = static_cast<std::size_t>(value);
            found = true;
            return true;
        }
        return false;
    };
    query("hw.l1dcachesize", topology.l1d);
    query("hw.l2cachesize", topology.l2);
    /* Apple Silicon has no L3; keep zero rather than the generic fallback
     * so it can never sort below a large shared L2. */
    if (!query("hw.l3cachesize", topology.l3))
        topology.l3 = 0;
    query("hw.cachelinesize", topology.line_size);
    if (topology.l2 != 0 && topology.l2 < topology.l1d)
        topology.l2 = 0;
    if (topology.l3 != 0 && topology.l2 != 0 && topology.l3 < topology.l2)
        topology.l3 = 0;
    return found;
}
#endif

void apply_overrides(cache_topology &topology) {
    const char *raw = std::getenv("SKI_CACHE_OVERRIDE");
    if (!raw || !*raw)
        return;
    const std::string text(raw);
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find(',', start);
        const std::string item = text.substr(
            start, end == std::string::npos ? std::string::npos
                                           : end - start);
        const std::size_t equal = item.find('=');
        if (equal != std::string::npos) {
            const std::string key = item.substr(0, equal);
            const std::size_t value = std::strtoull(
                item.c_str() + equal + 1, nullptr, 10);
            if (value > 0) {
                if (key == "l1")
                    topology.l1d = value;
                else if (key == "l2")
                    topology.l2 = value;
                else if (key == "l3")
                    topology.l3 = value;
                else if (key == "line")
                    topology.line_size = value;
            }
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
}

} // namespace

cache_topology detect_cache_topology() {
    cache_topology topology;
#if defined(_WIN32)
    windows_cache_topology(topology);
#elif defined(__APPLE__)
    macos_cache_topology(topology);
#elif defined(__linux__)
    bool found = false;
#if SKI_CACHE_CPUID
    found = cpuid_cache_topology(topology);
#endif
    if (!found)
        sysfs_cache_topology(topology);
#endif
    topology.line_size = next_power_of_two(topology.line_size);
    apply_overrides(topology);
    return topology;
}

} // namespace cpu
} // namespace ski
