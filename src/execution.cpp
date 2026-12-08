#include "cxx_execute.hpp"
#include <atomic>
#include <exception>
#include <mutex>
#include <sched.h>
#include <thread>

namespace cxx {
namespace {
// Set on threads running parallel_for work so nested calls run inline
// instead of multiplying the thread count.
thread_local bool inside_parallel = false;

unsigned available_cpus() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::sched_getaffinity(0, sizeof set, &set) == 0) {
        const int count = CPU_COUNT(&set);
        if (count > 0) {
            return static_cast<unsigned>(count);
        }
    }
    return std::max(1U, std::thread::hardware_concurrency());
}
} // namespace

ExecutionPolicy ExecutionPolicy::from_jobs(unsigned jobs) {
    if (jobs == 0) {
        // Measured on the launcher's workloads (benchmarks/RESULTS.md): past
        // eight threads, filesystem validation and hashing gain nothing.
        jobs = std::min(available_cpus(), kAutoJobsLimit);
    }
    return {jobs, jobs};
}

void parallel_for(const ExecutionPolicy &policy, std::size_t count,
                  const std::function<void(std::size_t)> &work) {
    const std::size_t workers =
        inside_parallel ? 1 : std::min<std::size_t>(policy.max_workers, count);
    if (workers <= 1) {
        for (std::size_t i = 0; i < count; ++i) {
            work(i);
        }
        return;
    }

    std::atomic<std::size_t> next{0};
    // Lowest failing index so far; later indices are skipped, earlier ones
    // still run. The reported error is therefore the one a sequential loop
    // would raise, independently of scheduling.
    std::atomic<std::size_t> first_failure{count};
    std::mutex error_mutex;
    std::exception_ptr error;

    auto run = [&] {
        inside_parallel = true;
        for (std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
             i < count; i = next.fetch_add(1, std::memory_order_relaxed)) {
            if (i > first_failure.load(std::memory_order_relaxed)) {
                continue;
            }
            try {
                work(i);
            } catch (...) {
                std::lock_guard lock(error_mutex);
                if (i < first_failure.load(std::memory_order_relaxed)) {
                    first_failure.store(i, std::memory_order_relaxed);
                    error = std::current_exception();
                }
            }
        }
        inside_parallel = false;
    };

    {
        std::vector<std::jthread> threads;
        threads.reserve(workers - 1);
        try {
            for (std::size_t i = 1; i < workers; ++i) {
                threads.emplace_back(run);
            }
        } catch (const std::system_error &) {
            // Thread creation failure (e.g. RLIMIT_NPROC) degrades to the
            // threads already started; the caller always participates.
            threads.shrink_to_fit();
        }
        run();
    }
    if (error) {
        std::rethrow_exception(error);
    }
}
} // namespace cxx
