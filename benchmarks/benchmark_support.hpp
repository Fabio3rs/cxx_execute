#pragma once
#include "../tools/script_support.hpp"

namespace bench {
using namespace script;

inline const std::string source = R"(#include <cstdlib>
#include <unistd.h>
#include <vector>
#include <string>
#include "value.hpp"
int main() {
 const char* fd=std::getenv("CXX_EXECUTE_BENCH_FD");
 if(fd){const auto n=write(std::atoi(fd),"!",1);(void)n;}
 std::vector<std::string> values={"one","two","three"};
 return values.size()!=3 || VALUE<0;
}
)";

struct Measurement {
    double ms;
    std::map<std::string, double> stages;
};

inline Measurement measure(const Args &cmd, const Env &env,
                           const fs::path &cwd) {
    auto r = run(cmd, env, cwd, "", true);
    require(r.code == 0, "Benchmark failed:\n" + r.err);

    Measurement m{.ms = r.main_ms, .stages = {}};
    std::regex pattern(R"(^([^\n]+): ([0-9.]+) ms$)");
    for (auto &line : split(r.err, '\n')) {
        std::smatch match;
        if (std::regex_match(line, match, pattern)) {
            m.stages[match[1]] = std::stod(match[2]);
        }
    }
    return m;
}

inline Json
stage_summary(const std::map<std::string, std::vector<double>> &samples) {
    Json result = Json::Object{};
    for (const auto &[k, v] : samples) {
        result[k] = summary(v);
    }
    return result;
}

struct Options {
    fs::path executable, output = "benchmarks/results.json";
    int samples = 20, warmups = 3;
    std::string compilers = "g++,clang++", profiles = "base,O2,pipe,lld",
                scenarios =
                    "cold,no_pch,prepared_pch,hit,external_hit,discovery,"
                    "pch_build,source_change,header_change";
    std::string jobs; // forwarded as --jobs when set
    bool external = false;

    Options(int argc, char **argv, bool profile = false) {
        if (profile) {
            samples = 30;
            output.clear();
        }

        for (int i = 1; i < argc; ++i) {
            std::string key = argv[i];
            if (key == "--help") {
                std::cout << "Usage: " << argv[0]
                          << " <cxx_execute> [--samples N] [--compilers "
                             "g++,clang++] [--output PATH]"
                          << (profile ? " [--validate-external]"
                                      : " [--warmups N] [--profiles "
                                        "base,O2,pipe,lld] [--scenarios "
                                        "cold,no_pch,prepared_pch,hit,external_"
                                        "hit,discovery,pch_build,source_"
                                        "change,header_change] [--jobs N|auto]")
                          << '\n';
                std::exit(0);
            }
            if (key == "--validate-external" && profile) {
                external = true;
                continue;
            }
            if (key.starts_with("--")) {
                require(i + 1 < argc, "Missing value for " + key);
                std::string value = argv[++i];
                auto number = [&] {
                    size_t end = 0;
                    int n = std::stoi(value, &end);
                    require(end == value.size(), "Invalid number: " + value);
                    return n;
                };
                if (key == "--samples") {
                    samples = number();
                } else if (key == "--output") {
                    output = value;
                } else if (key == "--compilers") {
                    compilers = value;
                } else if (key == "--warmups" && !profile) {
                    warmups = number();
                } else if (key == "--profiles" && !profile) {
                    profiles = value;
                } else if (key == "--scenarios" && !profile) {
                    scenarios = value;
                } else if (key == "--jobs" && !profile) {
                    jobs = value;
                } else {
                    throw std::runtime_error("Unknown option: " + key);
                }
            } else {
                require(executable.empty(), "Unexpected argument: " + key);
                executable = fs::absolute(key);
            }
        }

        require(!executable.empty(), "Executable required; use --help");
        require(!output.empty(), "--output required");
        require(samples > 0 && warmups >= 0,
                "samples must be positive and warmups non-negative");
        require(!compilers.empty() && !profiles.empty() && !scenarios.empty(),
                "Empty selection");
        output = fs::absolute(output);
    }
};

} // namespace bench
