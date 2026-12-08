#!/ usr / bin / env - S cxx_execute
#include <algorithm>

#include "benchmark_support.hpp"

using namespace bench;

int main(int argc, char **argv) {
    try {
        Options o(argc, argv);
        std::map<std::string, Args> profiles = {
            {"base", {}},
            {"O2", {"--cxxflag=-O2"}},
            {"pipe", {"--cxxflag=-pipe"}},
            {"lld", {"--ldflag=-fuse-ld=lld"}}};
        for (auto &p : split(o.profiles)) {
            require(profiles.contains(p), "Unknown profile: " + p);
        }
        for (auto &s : split(o.scenarios)) {
            require(s == "cold" || s == "no_pch" || s == "prepared_pch" ||
                        s == "hit" || s == "external_hit" || s == "discovery" ||
                        s == "pch_build" || s == "source_change" ||
                        s == "header_change",
                    "Unknown scenario: " + s);
        }

        Json results = Json::Object{
            {"machine", machine()},
            {"cpu", ""},
            {"launcher", first_line(checked({o.executable, "--version"}).out)},
            {"launcher_sha256", sha256(o.executable)},
            {"samples", o.samples},
            {"warmups", o.warmups},
            {"jobs", o.jobs.empty() ? std::string("default") : o.jobs},
            {"results", Json::Array{}},
            {"skips", Json::Array{}},
            {"measurement", "Parent monotonic elapsed time from before "
                            "posix_spawnp to receipt of the first-main pipe "
                            "marker, including OS scheduling."}};
        std::time_t now = std::time(nullptr);
        char date[64];
        std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ",
                      std::gmtime(&now));
        results["timestamp_utc"] = date;
        for (auto &line : split(read("/proc/cpuinfo"), '\n')) {
            if (line.starts_with("model name")) {
                results["cpu_model"] = line.substr(line.find(':') + 2);
                break;
            }
        }

        std::vector<double> startups;
        for (int i = 0; i < o.warmups + o.samples; ++i) {
            Process p({o.executable, "--version"});
            auto r = p.wait();
            require(r.code == 0, r.err);
            if (i >= o.warmups) {
                startups.push_back(milliseconds(Clock::now() - p.start));
            }
        }
        results["version_startup_ms"] = summary(startups);

        Temp temp;
        auto root = temp.path;
        auto scripts = root / "scripts";
        auto script = scripts / "bench.cpp";
        auto header = scripts / "value.hpp";
        write(script, source);
        write(header, "#define VALUE 1\n");
        auto env = isolated(root);

        for (auto &name : split(o.compilers)) {
            auto compiler = which(name);
            if (compiler.empty()) {
                results["skips"].push("compiler unavailable: " + name);
                continue;
            }
            auto version = first_line(checked({compiler, "--version"}).out);
            for (auto &profile : split(o.profiles)) {
                if (profile == "lld" && which("ld.lld").empty()) {
                    results["skips"].push("lld unavailable");
                    continue;
                }
                auto label = name;
                std::ranges::replace(label, '/', '_');
                auto cache = root / ("cache-" + label + "-" + profile);
                env["XDG_CACHE_HOME"] = cache;
                Args base = {o.executable, "--compiler", compiler, "--timings",
                             "--pch-default"};
                if (!o.jobs.empty()) {
                    base.push_back("--jobs=" + o.jobs);
                }
                base.insert(base.end(), profiles[profile].begin(),
                            profiles[profile].end());
                for (auto &scenario : split(o.scenarios)) {
                    if ((scenario == "cold" || scenario == "discovery" ||
                         scenario == "external_hit") &&
                        profile != "base") {
                        continue;
                    }
                    write(script, source);
                    write(header, "#define VALUE 1\n");
                    auto config = root / "config/cxx_execute/config.conf";
                    fs::remove(config);
                    if (scenario == "external_hit") {
                        write(config,
                              "validate_external_dependencies = true\n");
                    }
                    auto initial = base;
                    initial.push_back(script);
                    if (scenario != "cold") {
                        measure(initial, env, root);
                    }

                    std::vector<double> elapsed;
                    std::map<std::string, std::vector<double>> stages;
                    Args cmd;
                    for (int i = 0; i < o.warmups + o.samples; ++i) {
                        cmd = base;
                        if (scenario == "cold") {
                            fs::remove_all(cache);
                        } else if (scenario == "no_pch") {
                            cmd.emplace_back("--no-pch");
                            cmd.emplace_back("--rebuild");
                        } else if (scenario == "prepared_pch") {
                            cmd.emplace_back("--rebuild");
                        } else if (scenario == "pch_build") {
                            cmd.emplace_back("--rebuild-pch");
                        } else if (scenario == "discovery") {
                            // Forces toolchain discovery; PCH is excluded so
                            // the stage is not mixed with PCH construction.
                            for (auto &p :
                                 files(cache / "cxx_execute/metadata")) {
                                if (p.filename().string().starts_with(
                                        "compiler-")) {
                                    fs::remove(p);
                                }
                            }
                            cmd.emplace_back("--no-pch");
                            cmd.emplace_back("--rebuild");
                        } else if (scenario == "source_change") {
                            write(script, source + "\n// revision " +
                                              std::to_string(i) + "\n");
                        } else if (scenario == "header_change") {
                            write(header, "#define VALUE " +
                                              std::to_string(i + 2) + "\n");
                        }
                        cmd.push_back(script);
                        auto m = measure(cmd, env, root);
                        if (i >= o.warmups) {
                            elapsed.push_back(m.ms);
                            for (auto &[k, v] : m.stages) {
                                stages[k].push_back(v);
                            }
                        }
                    }

                    fs::remove(config);
                    auto cache_root = cache / "cxx_execute";
                    uintmax_t artifact_bytes = 0;
                    uintmax_t executable_bytes = 0;
                    for (auto &p : files(cache_root / "pch")) {
                        if (p.extension() == ".pch" ||
                            p.extension() == ".gch") {
                            artifact_bytes += fs::file_size(p);
                        }
                    }
                    for (auto &p : files(cache_root / "binaries", ".bin")) {
                        executable_bytes =
                            std::max(executable_bytes, fs::file_size(p));
                    }

                    auto times = summary(elapsed);
                    results["results"].push(
                        Json::Object{{"compiler", compiler},
                                     {"compiler_version", version},
                                     {"profile", profile},
                                     {"scenario", scenario},
                                     {"command", cmd},
                                     {"time_to_main_ms", times},
                                     {"stages_ms", stage_summary(stages)},
                                     {"pch_bytes", size(cache_root / "pch")},
                                     {"pch_artifact_bytes", artifact_bytes},
                                     {"cache_bytes", size(cache_root)},
                                     {"executable_bytes", executable_bytes}});
                    std::cout << name << ' ' << profile << ' ' << scenario
                              << " median=" << times["median"].dump()
                              << " ms p95=" << times["p95"].dump() << " ms\n"
                              << std::flush;
                    write(o.output, results.dump() + "\n");
                }
            }
        }

        write(o.output, results.dump() + "\n");
        std::cout << "Raw measurements: " << o.output << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
