#include "tensor_parallel.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#elif defined(__linux__)
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sched.h>
#include <set>
#include <string>
#include <utility>
#endif

namespace ski {
namespace tensor_parallel {

/* Parallelism needs the thread capability (the embed profile disables it). */
#if defined(SKI_ENABLE_THREADS)
#define SKI_PARALLEL_ENABLED 1
#else
#define SKI_PARALLEL_ENABLED 0
#endif

namespace {

#if SKI_PARALLEL_ENABLED

int detect_physical_cores() {
#if defined(_WIN32)
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (length == 0)
        return 0;
    std::vector<char> buffer(length);
    if (!GetLogicalProcessorInformationEx(
            RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                buffer.data()),
            &length))
        return 0;
    int cores = 0;
    for (DWORD offset = 0; offset < length;) {
        const auto *info =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(
                buffer.data() + offset);
        if (info->Relationship == RelationProcessorCore)
            ++cores;
        offset += info->Size;
    }
    return cores;
#elif defined(__APPLE__)
    int cores = 0;
    size_t size = sizeof(cores);
    if (sysctlbyname("hw.physicalcpu", &cores, &size, nullptr, 0) == 0)
        return cores;
    return 0;
#elif defined(__linux__)
    /* One entry per unique (package, core) pair in sysfs. */
    std::error_code ec;
    const std::filesystem::path root("/sys/devices/system/cpu");
    if (!std::filesystem::is_directory(root, ec))
        return 0;
    std::set<std::pair<std::string, std::string>> cores;
    for (const std::filesystem::directory_entry &entry :
         std::filesystem::directory_iterator(root, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() <= 3 || name.rfind("cpu", 0) != 0 ||
            !std::isdigit((unsigned char)name[3]))
            continue;
        const std::filesystem::path topology = entry.path() / "topology";
        auto read_field = [&](const char *field) {
            std::ifstream in(topology / field);
            std::string value;
            std::getline(in, value);
            return value;
        };
        const std::string package = read_field("physical_package_id");
        const std::string core = read_field("core_id");
        if (!package.empty() && !core.empty())
            cores.emplace(package, core);
    }
    return (int)cores.size();
#else
    return 0;
#endif
}

/* CPUs this process may actually run on: affinity masks (Docker --cpuset,
 * taskset) and cgroup CPU quotas (Docker --cpus / KVM limits) can be smaller
 * than the machine topology. */
int allowed_cpus() {
#if defined(_WIN32)
    /* Processor groups and job limits are reflected here. */
    const DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count == 0 ? 0 : (int)count;
#elif defined(__linux__)
    int allowed = 0;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) == 0)
        allowed = CPU_COUNT(&mask);
    /* cgroup v2 CPU quota: "<max|quota> <period>". */
    std::ifstream quota_file("/sys/fs/cgroup/cpu.max");
    std::string quota;
    std::uint64_t period = 0;
    if (quota_file >> quota >> period && quota != "max" && period > 0) {
        const std::uint64_t value = std::strtoull(quota.c_str(), nullptr, 10);
        const int quota_cpus = (int)((value + period - 1) / period);
        if (quota_cpus > 0 && (allowed == 0 || quota_cpus < allowed))
            allowed = quota_cpus;
    }
    return allowed;
#else
    return 0;
#endif
}

int max_threads() {
    static const int value = [] {
        int cores = detect_physical_cores();
        if (cores <= 0)
            cores = (int)std::thread::hardware_concurrency();
        const int allowed = allowed_cpus();
        if (allowed > 0 && allowed < cores)
            cores = allowed;
        return std::max(1, cores);
    }();
    return value;
}

int default_threads() {
    static const int value = [] {
        int count = max_threads();
        if (const char *env = std::getenv("SKI_TENSOR_THREADS")) {
            const int requested = std::atoi(env);
            if (requested > 0)
                count = requested;
        }
        return count;
    }();
    return value;
}

std::atomic<int> &requested_threads() {
    static std::atomic<int> value{0};
    return value;
}

/* Fixed-size pool where the calling thread participates.  Jobs are claimed
 * dynamically from a shared index; each block owns its output range. */
class pool {
  public:
    static pool &instance() {
        static pool value;
        return value;
    }

    void run(const std::function<void(std::size_t)> &job,
             std::size_t count) {
        const int workers = std::max(0, threads() - 1);
        ensure_workers((std::size_t)workers);
        if (workers == 0) {
            for (std::size_t i = 0; i < count; ++i)
                job(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            job_ = &job;
            count_ = count;
            next_.store(0, std::memory_order_relaxed);
            pending_ = (int)worker_threads_.size();
            ++generation_;
        }
        work_cv_.notify_all();
        consume();
        std::unique_lock<std::mutex> lock(mutex_);
        done_cv_.wait(lock, [&] { return pending_ == 0; });
        job_ = nullptr;
    }

  private:
    pool() = default;

    ~pool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            shutdown_ = true;
        }
        work_cv_.notify_all();
        for (std::thread &worker : worker_threads_) {
            if (worker.joinable())
                worker.join();
        }
    }

    pool(const pool &) = delete;
    pool &operator=(const pool &) = delete;

    void ensure_workers(std::size_t count) {
        std::lock_guard<std::mutex> lock(mutex_);
        while (worker_threads_.size() < count)
            worker_threads_.emplace_back([this] { worker_main(); });
    }

    void consume() {
        for (;;) {
            const std::size_t index =
                next_.fetch_add(1, std::memory_order_relaxed);
            if (index >= count_)
                return;
            (*job_)(index);
        }
    }

    void worker_main() {
        std::size_t seen = 0;
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex_);
            work_cv_.wait(lock, [&] {
                return shutdown_ || generation_ != seen;
            });
            if (shutdown_)
                return;
            seen = generation_;
            lock.unlock();
            consume();
            lock.lock();
            if (--pending_ == 0)
                done_cv_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable work_cv_;
    std::condition_variable done_cv_;
    std::vector<std::thread> worker_threads_;
    const std::function<void(std::size_t)> *job_ = nullptr;
    std::size_t count_ = 0;
    std::size_t generation_ = 0;
    int pending_ = 0;
    bool shutdown_ = false;
    std::atomic<std::size_t> next_{0};
};

SKI_THREAD_LOCAL int g_parallel_depth = 0;

#endif // SKI_PARALLEL_ENABLED

} // namespace

int threads() {
#if SKI_PARALLEL_ENABLED
    const int requested = requested_threads().load(std::memory_order_relaxed);
    const int value = requested == 0 ? default_threads() : requested;
    return std::clamp(value, 1, max_threads());
#else
    return 1;
#endif
}

void set_threads(int count) {
#if SKI_PARALLEL_ENABLED
    requested_threads().store(count, std::memory_order_relaxed);
#else
    (void)count;
#endif
}

int physical_cores() {
#if SKI_PARALLEL_ENABLED
    return max_threads();
#else
    return 1;
#endif
}

void parallel_for_blocks(std::size_t blocks,
                         const std::function<void(std::size_t)> &fn) {
    if (blocks == 0)
        return;
#if SKI_PARALLEL_ENABLED
    const int count = threads();
    if (blocks == 1 || count <= 1 || g_parallel_depth > 0) {
        for (std::size_t i = 0; i < blocks; ++i)
            fn(i);
        return;
    }
    ++g_parallel_depth;
    pool::instance().run(fn, blocks);
    --g_parallel_depth;
#else
    for (std::size_t i = 0; i < blocks; ++i)
        fn(i);
#endif
}

bool matmul_worth_parallelizing(std::size_t m, std::size_t k,
                                std::size_t n) {
    if (m < 2)
        return false;
    /* Pay for the pool scheduling only on substantial matrices.  The bound
     * is checked against overflow so huge shapes still count as "worth it". */
    constexpr std::size_t kMinWork = 1u << 20;
    if (k != 0 && n > std::numeric_limits<std::size_t>::max() / k)
        return true;
    const std::size_t kn = k * n;
    if (kn != 0 && m > std::numeric_limits<std::size_t>::max() / kn)
        return true;
    return m * kn >= kMinWork;
}

} // namespace tensor_parallel
} // namespace ski
