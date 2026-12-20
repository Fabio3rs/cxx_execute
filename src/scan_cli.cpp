#include "internal.hpp"
#include "packages.hpp"
#include "scan.hpp"
#include <algorithm>
#include <iostream>
#include <iterator>

namespace cxx {

int scan_command(const Options &o) {
    Log log;
    log.verbose = o.verbose;
    log.timings = o.timings;
    if (o.metrics) {
        metrics::enable();
    }
    Cache cache(o.cache_dir);
    const auto policy = ExecutionPolicy::from_jobs(o.jobs);
    for (const auto &input : o.inputs) {
        if (!fs::is_regular_file(input)) {
            throw Error("not a regular file: " + input, 2);
        }
    }
    const auto backend = parse_backend(o.backend);

    auto begin = Clock::now();
    auto compiler = discover(o, cache, log, policy);
    log.timing("Compiler identity", begin);

    PackageResolver resolver(o, compiler, cache, log, policy);
    Strings extra;
    std::vector<PackageResolution> resolutions;
    if (!o.packages.empty()) {
        begin = Clock::now();
        auto explicit_packages = resolver.resolve_modules(o.packages);
        log.timing("Package resolution", begin);
        if (explicit_packages.confidence != Confidence::Reliable) {
            std::cerr << "cxx_execute: " << explicit_packages.describe();
            return 1;
        }
        append(extra, explicit_packages.cflags);
        resolutions.push_back(std::move(explicit_packages));
    }

    const Strings explicit_flags = extra;
    Scanner scanner(o, compiler, cache, log, policy);
    auto requests = [&] {
        std::vector<ScanRequest> out;
        for (const auto &input : o.inputs) {
            out.push_back({cxx::absolute(input), backend, extra, o.scan_cache});
        }
        return out;
    };

    begin = Clock::now();
    DependencyGraph graph;
    graph.units = scanner.scan_all(requests());
    log.timing("Dependency scan", begin);

    if (o.resolve_packages) {
        // Missing includes may belong to installed packages whose include
        // directories are not searched yet; their flags change the
        // preprocessing environment, so scan again until it stabilizes.
        begin = Clock::now();
        auto outcome =
            resolver.resolve_missing(graph.units, [&](const Strings &flags) {
                // Explicit packages stay; resolved flags come after them.
                extra = explicit_flags;
                append(extra, flags);
                return scanner.scan_all(requests());
            });
        graph.units = std::move(outcome.units);
        std::ranges::move(outcome.resolutions, std::back_inserter(resolutions));
        for (const auto &note : outcome.notes) {
            for (auto &unit : graph.units) {
                unit.diagnostics.push_back(note);
            }
        }
        log.timing("Missing include resolution", begin);
    }
    graph.toolchains.assign(graph.units.size(), compiler.identity);

    if (o.format == "json") {
        auto document = graph.json();
        std::string packages = ",\"packages\":[";
        for (std::size_t i = 0; i < resolutions.size(); ++i) {
            packages += (i != 0 ? "," : "") + resolutions[i].json();
        }
        document.insert(document.rfind('}'), packages + "]");
        std::cout << document;
    } else if (o.format == "dot") {
        std::cout << graph.dot();
    } else {
        std::cout << graph.text();
        for (const auto &r : resolutions) {
            std::cout << r.describe();
        }
    }
    log.report();
    return graph.problems().empty() ? 0 : 1;
}

} // namespace cxx
