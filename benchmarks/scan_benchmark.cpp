#!/usr/bin/env -S cxx_execute
// GOAL 2 benchmarks: dependency scanning and package resolution.
//
//   scan_benchmark.cpp <cxx_execute> [samples] [output.json]
//
// Each measurement is the wall time of one complete launcher invocation
// (process start to exit), so it includes toolchain identification from
// the store. Comparable commands are interleaved sample by sample.
// Scenarios whose tools are missing are reported as skips with the reason.
#include <algorithm>
#include <ctime>

#include "../tools/script_support.hpp"

using namespace script;

struct Case {
    std::string name;
    Args command;
    Env env;
    std::function<void()> before; // run before every sample (not timed)
};

int main(int argc, char **argv) {
    if (argc < 2) {
        std::cerr << "Usage: scan_benchmark.cpp <cxx_execute> [samples] "
                     "[output.json]\n";
        return 2;
    }
    const std::string exe = fs::absolute(argv[1]);
    const int samples = argc > 2 ? std::stoi(argv[2]) : 15;
    const std::string output = argc > 3 ? argv[3] : "";

    Temp temp;
    const auto root = temp.path;
    const auto src = root / "src";
    fs::create_directories(src / "inc");
    Env env = isolated(root);
    Json skips = Json::Array{};

    const auto gcc = which("g++-14");
    const auto clang = which("clang++");
    const auto clang_scanner =
        clang.empty()
            ? std::string()
            : (fs::path(clang).parent_path() / "clang-scan-deps").string();

    // A conventional unit: standard library and a few local headers.
    for (int i = 0; i < 4; ++i) {
        write(src / "inc" / ("h" + std::to_string(i) + ".hpp"),
              "#pragma once\n#include <string>\ninline std::string h" +
                  std::to_string(i) + "(){return \"x\";}\n");
    }
    write(src / "unit.cpp", "#include <iostream>\n#include <vector>\n"
                            "#include <map>\n#include \"inc/h0.hpp\"\n"
                            "#include \"inc/h1.hpp\"\n#include \"inc/h2.hpp\"\n"
                            "#include \"inc/h3.hpp\"\nint main(){}\n");
    // A module interface unit and 16 independent ones.
    write(src / "mod.cppm",
          "module;\n#include <vector>\n#include <string>\nexport module "
          "mod;\nexport std::vector<std::string> names(){return {};}\n");
    Args units;
    for (int i = 0; i < 16; ++i) {
        auto p = src / ("m" + std::to_string(i) + ".cppm");
        write(p, "module;\n#include <vector>\n#include <string>\n"
                 "#include <map>\nexport module m" +
                     std::to_string(i) + ";\nexport int f" + std::to_string(i) +
                     "(){return " + std::to_string(i) + ";}\n");
        units.push_back(p.string());
    }
    write(src / "uses_packages.cpp", "#include <libxml/tree.h>\n"
                                     "#include <SDL2/SDL.h>\nint main(){}\n");

    auto scan = [&](const std::string &compiler, Args args) {
        Args cmd{exe, "scan", "--compiler", compiler};
        cmd.insert(cmd.end(), args.begin(), args.end());
        return cmd;
    };
    auto with = [&](Env e, const std::string &k, const std::string &v) {
        e[k] = v;
        return e;
    };
    const auto unit = (src / "unit.cpp").string();
    const auto mod = (src / "mod.cppm").string();
    auto concat = [](Args a, const Args &b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };

    std::vector<std::vector<Case>> groups;
    // 1. Conventional preprocessing vs P1689 (+ depfile), same unit.
    {
        std::vector<Case> g;
        for (auto &[name, compiler] :
             {std::pair{std::string("gcc"), gcc}, {"clang", clang}}) {
            if (compiler.empty()) {
                skips.push(name + ": compiler not found");
                continue;
            }
            g.push_back({"scan " + name + " legacy (-M -MG), cold",
                         scan(compiler, {"--no-scan-cache", unit}),
                         env,
                         {}});
            g.push_back(
                {"scan " + name + " P1689 + depfile, cold",
                 scan(compiler, {"--no-scan-cache", "--backend=" + name, unit}),
                 env,
                 {}});
            g.push_back({"scan " + name + " module unit P1689, cold",
                         scan(compiler, {"--no-scan-cache", mod}),
                         env,
                         {}});
            g.push_back({"scan " + name + " stored result (cache hit)",
                         scan(compiler, {unit}),
                         env,
                         {}});
        }
        groups.push_back(std::move(g));
    }
    // 2. Several units: sequential and concurrent, per unit and batched.
    {
        std::vector<Case> g;
        if (!gcc.empty()) {
            g.push_back(
                {"16 module units gcc, --jobs 1",
                 scan(gcc, concat({"--no-scan-cache", "--jobs=1"}, units)),
                 env,
                 {}});
            g.push_back({"16 module units gcc, --jobs auto",
                         scan(gcc, concat({"--no-scan-cache"}, units)),
                         env,
                         {}});
        }
        if (!clang.empty() && fs::exists(clang_scanner)) {
            auto separate = with(env, "CXX_EXECUTE_CLANG_BATCH", "0");
            g.push_back(
                {"16 module units clang, per unit, --jobs 1",
                 scan(clang, concat({"--no-scan-cache", "--jobs=1"}, units)),
                 separate,
                 {}});
            g.push_back({"16 module units clang, per unit, --jobs auto",
                         scan(clang, concat({"--no-scan-cache"}, units)),
                         separate,
                         {}});
            g.push_back(
                {"16 module units clang, compilation database, "
                 "--jobs 1",
                 scan(clang, concat({"--no-scan-cache", "--jobs=1"}, units)),
                 env,
                 {}});
            g.push_back({"16 module units clang, compilation database, "
                         "--jobs auto",
                         scan(clang, concat({"--no-scan-cache"}, units)),
                         env,
                         {}});
            g.push_back({"16 module units clang, stored results",
                         scan(clang, units),
                         env,
                         {}});
        } else {
            skips.push("clang multi-unit: clang-scan-deps not found");
        }
        groups.push_back(std::move(g));
    }
    // 3. Package resolution.
    {
        std::vector<Case> g;
        auto direct = with(env, "CXX_EXECUTE_DPKG_INDEX", "0");
        Args find{exe, "packages", "find", "--no-scan-cache", "curl/curl.h"};
        if (fs::exists("/var/lib/dpkg/info")) {
            g.push_back({"packages find curl/curl.h, dpkg-query -S",
                         {"dpkg-query", "-S", "*/curl/curl.h"},
                         env,
                         {}});
            g.push_back(
                {"packages find curl/curl.h, list search", find, direct, {}});
            g.push_back(
                {"packages find curl/curl.h, SQLite index", find, env, {}});
            g.push_back({"packages find curl/curl.h, stored resolution",
                         {exe, "packages", "find", "curl/curl.h"},
                         env,
                         {}});
        } else {
            skips.push("dpkg lookups: no dpkg database");
        }
        if (run({"pkg-config", "--exists", "libcurl"}).code == 0) {
            g.push_back(
                {"packages resolve libcurl, pkg-config",
                 {exe, "packages", "resolve", "--no-scan-cache", "libcurl"},
                 env,
                 {}});
            g.push_back({"packages resolve libcurl, stored",
                         {exe, "packages", "resolve", "libcurl"},
                         env,
                         {}});
        }
        if (!gcc.empty() &&
            run({"pkg-config", "--exists", "libxml-2.0", "sdl2"}).code == 0) {
            auto p = (src / "uses_packages.cpp").string();
            g.push_back({"scan --resolve (libxml2, SDL2), cold",
                         scan(gcc, {"--no-scan-cache", "--resolve", p}),
                         env,
                         {}});
            g.push_back({"scan --resolve (libxml2, SDL2), stored",
                         scan(gcc, {"--resolve", p}),
                         env,
                         {}});
        }
        groups.push_back(std::move(g));
    }

    Json results = Json::Array{};
    for (auto &group : groups) {
        // Warm-up: fills the stores the "stored" cases read and the page
        // cache; then the cases of a group are interleaved.
        for (auto &c : group) {
            run(c.command, c.env, src);
            run(c.command, c.env, src);
        }
        std::vector<std::vector<double>> times(group.size());
        for (int s = 0; s < samples; ++s) {
            for (std::size_t i = 0; i < group.size(); ++i) {
                auto start = Clock::now();
                auto r = run(group[i].command, group[i].env, src);
                auto elapsed = milliseconds(Clock::now() - start);
                // Scans with problems exit 1; anything else is a failure.
                require(r.code == 0 || r.code == 1,
                        group[i].name + " failed:\n" + r.err);
                times[i].push_back(elapsed);
            }
        }
        for (std::size_t i = 0; i < group.size(); ++i) {
            auto s = summary(times[i]);
            s["name"] = group[i].name;
            results.push(s);
            std::printf("%-60s median %8.2f ms\n", group[i].name.c_str(),
                        std::get<double>(s["median"].value));
        }
    }

    // Building the dpkg index from nothing (a fresh cache every sample).
    if (fs::exists("/var/lib/dpkg/info")) {
        std::vector<double> builds;
        for (int s = 0; s < std::max(3, samples / 5); ++s) {
            auto fresh = root / ("index-" + std::to_string(s));
            auto e = env;
            e["XDG_CACHE_HOME"] = fresh.string();
            auto start = Clock::now();
            run({exe, "packages", "find", "--no-scan-cache", "curl/curl.h"}, e,
                src);
            builds.push_back(milliseconds(Clock::now() - start));
            fs::remove_all(fresh);
        }
        auto s = summary(builds);
        s["name"] = "packages find, building the SQLite index";
        results.push(s);
        std::printf("%-60s median %8.2f ms\n",
                    "packages find, building the SQLite index",
                    std::get<double>(s["median"].value));
    }

    std::time_t now = std::time(nullptr);
    char date[64];
    std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
    Json document = Json::Object{
        {"machine", machine()},
        {"timestamp_utc", std::string(date)},
        {"launcher", first_line(checked({exe, "--version"}).out)},
        {"samples", samples},
        {"measurement", "Wall time of one complete invocation, from spawn to "
                        "exit; comparable cases interleaved."},
        {"results", results},
        {"skips", skips}};
    for (auto &line : split(read("/proc/cpuinfo"), '\n')) {
        if (line.starts_with("model name")) {
            document["cpu_model"] = line.substr(line.find(':') + 2);
            break;
        }
    }
    if (!output.empty()) {
        write(output, document.dump() + "\n");
    }
    for (auto &s : std::get<Json::Array>(skips.value)) {
        std::cout << "SKIP: " << std::get<std::string>(s.value) << "\n";
    }
    return 0;
}
