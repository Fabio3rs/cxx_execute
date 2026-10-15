#!/usr/bin/env -S cxx_execute
#include "benchmark_support.hpp"

using namespace bench;

int main(int argc, char **argv) {
    try {
        Options o(argc, argv, true);
        require(!which("strace").empty(), "strace required");
        require(!which("gzip").empty(), "gzip required");
        fs::create_directories(o.output);

        Temp temp;
        temp.retain = true;
        auto root = temp.path;
        auto script = root / "scripts/bench.cpp";
        std::cout << "Fixtures retained for follow-up profiling: " << root
                  << '\n'
                  << std::flush;
        write(script, source);
        write(root / "scripts/value.hpp", "#define VALUE 1\n");
        auto env = isolated(root);
        if (o.external) {
            write(root / "config/cxx_execute/config.conf",
                  "validate_external_dependencies = true\n");
        }

        Json results =
            Json::Object{{"machine", machine()},
                         {"fixture", root.string()},
                         {"samples", o.samples},
                         {"validate_external_dependencies", o.external},
                         {"launcher", o.executable.string()},
                         {"launcher_sha256", sha256(o.executable)},
                         {"measurement", "Untraced time to first main marker; "
                                         "strace timings are diagnostic only."},
                         {"cases", Json::Array{}}};

        for (auto &name : split(o.compilers)) {
            auto compiler = which(name);
            require(!compiler.empty(), "Compiler unavailable: " + name);
            for (bool pch : {true, false}) {
                std::string label = fs::path(name).filename().string() +
                                    (pch ? "-pch" : "-no-pch");
                env["XDG_CACHE_HOME"] = (root / label).string();
                Args cmd = {o.executable, "--compiler",
                            compiler,     "--timings",
                            "--verbose",  pch ? "--pch-default" : "--no-pch",
                            script};
                auto invoke = [&](Args prefix = Args{}) {
                    prefix.insert(prefix.end(), cmd.begin(), cmd.end());
                    return checked(prefix, env, root).err;
                };

                write(o.output / (label + "-cold.txt"), invoke());
                for (int i = 0; i < 3; ++i) {
                    contains(invoke(), "Binary cache: HIT");
                }

                std::vector<double> elapsed;
                std::vector<double> user;
                std::vector<double> system;
                std::map<std::string, std::vector<double>> stages;
                auto cpu = [](timeval t) {
                    return (t.tv_sec * 1000.) + (t.tv_usec / 1000.);
                };
                for (int i = 0; i < o.samples; ++i) {
                    rusage before{};
                    rusage after{};
                    getrusage(RUSAGE_CHILDREN, &before);
                    auto m = measure(cmd, env, root);
                    getrusage(RUSAGE_CHILDREN, &after);
                    require(!m.stages.contains("Compilation + linking") &&
                                !m.stages.contains("PCH preparation"),
                            "Expected binary cache hit");
                    elapsed.push_back(m.ms);
                    user.push_back(cpu(after.ru_utime) - cpu(before.ru_utime));
                    system.push_back(cpu(after.ru_stime) -
                                     cpu(before.ru_stime));
                    for (auto &[k, v] : m.stages) {
                        stages[k].push_back(v);
                    }
                }

                contains(invoke({"strace", "-f", "-c", "-o",
                                 o.output / (label + "-strace-summary.txt")}),
                         "Binary cache: HIT");
                auto trace = o.output / (label + "-strace.txt");
                auto diagnostic = invoke(
                    {"strace", "-f", "-T", "-yy", "-s", "256", "-o", trace});
                contains(diagnostic, "Binary cache: HIT");
                write(o.output / (label + "-hit.txt"), diagnostic);
                checked({"gzip", "-f", trace});

                Json manifests = Json::Array{};
                for (auto &p : files(root / label / "cxx_execute/metadata")) {
                    auto data = read(p);
                    auto entries = unpack(data);
                    int file_count = 0;
                    int dir_count = 0;
                    for (size_t i = 2; i < entries.size(); ++i) {
                        auto e = unpack(entries[i]);
                        require(!e.empty(), "Empty manifest entry");
                        file_count += static_cast<int>(e[0] == "f");
                        dir_count += static_cast<int>(e[0] == "d");
                    }
                    manifests.push(Json::Object{{"name", p.filename().string()},
                                                {"bytes", data.size()},
                                                {"files", file_count},
                                                {"directories", dir_count}});
                }

                results["cases"].push(Json::Object{
                    {"label", label},
                    {"command", cmd},
                    {"cwd", root.string()},
                    {"environment_overrides",
                     Json::Object{{"XDG_CACHE_HOME", env["XDG_CACHE_HOME"]},
                                  {"XDG_CONFIG_HOME", env["XDG_CONFIG_HOME"]}}},
                    {"compiler_version",
                     first_line(checked({compiler, "--version"}).out)},
                    {"time_to_main_ms", summary(elapsed)},
                    {"user_cpu_ms", summary(user)},
                    {"system_cpu_ms", summary(system)},
                    {"stages_ms", stage_summary(stages)},
                    {"manifests", manifests}});
                write(o.output / "results.json", results.dump() + "\n");
                std::cout << label
                          << " median ms: " << summary(elapsed)["median"].dump()
                          << '\n'
                          << std::flush;
            }
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
