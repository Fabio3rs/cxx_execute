// Build: g++ -O3 -std=c++23 -Iinclude benchmarks/profile_manifest.cpp
//        build/libcxx_execute_lib.a -o build/profile_manifest
// Run: build/profile_manifest /absolute/path/to/metadata/bin-KEY
// Isolates existing production routines; subsets are diagnostics, not safe
// alternative cache validation policies. Times exclude manifest destruction.
#include "cxx_execute.hpp"
#include <iostream>

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "usage: profile_manifest MANIFEST\n";
        return 2;
    }

    try {
        const auto data = cxx::read_file(argv[1]);
        const auto original = cxx::Manifest::parse(data);

        std::cout << "phase,sample,ms\n";
        const auto parallel = cxx::ExecutionPolicy::from_jobs(0);
        for (const auto *phase :
             {"read_parse", "parse", "validate_all", "validate_all_parallel",
              "validate_directories", "validate_files"}) {
            for (int i = -3; i < 30; ++i) {
                auto manifest = original;
                const std::string mode(phase);
                if (mode == "validate_directories") {
                    manifest.clear_files();
                }
                if (mode == "validate_files") {
                    manifest.clear_dirs();
                }

                bool refreshed = false;
                std::string reason;
                const auto start = cxx::Clock::now();
                if (mode == "read_parse") {
                    manifest = cxx::Manifest::parse(cxx::read_file(argv[1]));
                } else if (mode == "parse") {
                    manifest = cxx::Manifest::parse(data);
                } else if (!manifest.valid(reason, refreshed,
                                           mode == "validate_all_parallel"
                                               ? parallel
                                               : cxx::ExecutionPolicy{}) ||
                           refreshed) {
                    throw cxx::Error("fixture changed: " + reason);
                }

                const auto ms = std::chrono::duration<double, std::milli>(
                                    cxx::Clock::now() - start)
                                    .count();
                if (i >= 0) {
                    std::cout << phase << ',' << i << ',' << ms << '\n';
                }
            }
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
