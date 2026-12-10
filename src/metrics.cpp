#include "cxx_execute.hpp"
#include <array>
#include <cstdio>
#include <ostream>

namespace cxx::metrics {

std::atomic<bool> active{false};

namespace {
constexpr auto counters = static_cast<std::size_t>(Counter::Count);
constexpr auto timers = static_cast<std::size_t>(Timer::Count);
std::array<std::atomic<std::uint64_t>, counters> counts{};
std::array<std::atomic<std::uint64_t>, timers> nanoseconds{};

std::uint64_t value(Counter c) {
    return counts.at(static_cast<std::size_t>(c))
        .load(std::memory_order_relaxed);
}

double ms(Timer t) {
    return static_cast<double>(nanoseconds.at(static_cast<std::size_t>(t))
                                   .load(std::memory_order_relaxed)) /
           1e6;
}

std::string format(const char *pattern, auto... values) {
    std::array<char, 160> buffer{};
    std::snprintf(buffer.data(), buffer.size(), pattern, values...);
    return buffer.data();
}
} // namespace

void enable() { active.store(true, std::memory_order_relaxed); }

void add(Counter counter, std::uint64_t amount) {
    counts.at(static_cast<std::size_t>(counter))
        .fetch_add(amount, std::memory_order_relaxed);
}

void add(Timer timer, Clock::duration elapsed) {
    nanoseconds.at(static_cast<std::size_t>(timer))
        .fetch_add(
            static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed)
                    .count()),
            std::memory_order_relaxed);
}

void report(std::ostream &out, double launcher_ms) {
    if (!active.load(std::memory_order_relaxed)) {
        return;
    }
    // Never "<name>: <number> ms" alone, the format of --timings stages.
    auto line = [&](const std::string &text) {
        out << "Metric " << text << '\n';
    };
    using C = Counter;
    using T = Timer;
    line(format("subprocesses: %llu, waited %.3f ms (scanners: %llu, %.3f "
                "ms; scanner identification %.3f ms)",
                static_cast<unsigned long long>(value(C::Subprocesses)),
                ms(T::Subprocesses),
                static_cast<unsigned long long>(value(C::ScannerProcesses)),
                ms(T::ScannerProcesses), ms(T::ScannerIdentification)));
    line(format("launcher own time: %.3f ms (until exec, minus subprocess "
                "waits)",
                launcher_ms - ms(T::Subprocesses)));
    line(format("files hashed: %llu, %.3f MiB in %.3f ms",
                static_cast<unsigned long long>(value(C::FilesHashed)),
                static_cast<double>(value(C::BytesHashed)) / 1048576.0,
                ms(T::Hashing)));
    line(format("lookups: %llu positive, %llu negative",
                static_cast<unsigned long long>(value(C::PositiveLookups)),
                static_cast<unsigned long long>(value(C::NegativeLookups))));
    line(
        format("directories enumerated: %llu, entries inspected: %llu",
               static_cast<unsigned long long>(value(C::DirectoriesEnumerated)),
               static_cast<unsigned long long>(value(C::DirectoryEntries))));
    line(format(
        "cache entries inspected: %llu",
        static_cast<unsigned long long>(value(C::CacheEntriesInspected))));
    line(format("manifests validated: %llu in %.3f ms; serialized %.3f KiB "
                "in %.3f ms",
                static_cast<unsigned long long>(value(C::ManifestsValidated)),
                ms(T::ManifestValidation),
                static_cast<double>(value(C::ManifestBytes)) / 1024.0,
                ms(T::ManifestSerialization)));
    line(format("parsing: P1689 %.3f ms, depfiles %.3f ms", ms(T::P1689Parsing),
                ms(T::DepfileParsing)));
    line(format("artifacts: %llu reused, %llu published in %.3f ms",
                static_cast<unsigned long long>(value(C::ArtifactsReused)),
                static_cast<unsigned long long>(value(C::ArtifactsPublished)),
                ms(T::Publication)));
    line(format("module providers: %llu searches in %.3f ms, %llu indexes "
                "built, %llu pkg-config queries",
                static_cast<unsigned long long>(value(C::ModuleSearches)),
                ms(T::ModuleResolution),
                static_cast<unsigned long long>(value(C::ModuleIndexBuilds)),
                static_cast<unsigned long long>(value(C::PackageQueries))));
}

} // namespace cxx::metrics
