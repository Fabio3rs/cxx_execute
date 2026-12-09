#!/usr/bin/env -S cxx_execute
// GOAL 3 benchmarks: the build policies of the run flow.
//
//   build_benchmark.cpp <cxx_execute> [samples] [output.json] [baseline]
//
// baseline: another launcher (e.g. built from the commit before GOAL 3)
// whose default direct hit is interleaved with this one's.
// Each measurement is the wall time of one complete launcher invocation
// (spawn to exit, the trivial program included). Comparable cases are
// interleaved sample by sample after two warm-up runs. Groups:
//   1. direct hits: is the default path unchanged, and what does a policy
//      cost once its binary is published?
//   2. full builds (--rebuild: no object reuse; scans and toolchain from the
//      store) of one unit, 8 units and 8 modules, --jobs 1 against auto;
//   3. incremental builds after editing one unit or one interface;
//   4. auto-link of the system's libcurl and SQLite.
// Scenarios whose tools are missing are reported as skips with the reason.
#include <ctime>

#include "../tools/script_support.hpp"

using namespace script;

struct Case {
    std::string name;
    Args command;
    std::function<void()> before; // run before every sample (not timed)
};

int main(int argc, char **argv) {
    if (argc < 2) {
        std::cerr << "Usage: build_benchmark.cpp <cxx_execute> [samples] "
                     "[output.json]\n";
        return 2;
    }
    const std::string exe = fs::absolute(argv[1]);
    const int samples = argc > 2 ? std::stoi(argv[2]) : 15;
    const std::string output = argc > 3 ? argv[3] : "";
    const std::string baseline = argc > 4 ? fs::absolute(argv[4]).string() : "";

    Temp temp;
    const auto root = temp.path;
    const auto src = root / "src";
    fs::create_directories(src);
    Env env = isolated(root);
    Json skips = Json::Array{};

    const auto gcc = which("g++-14");
    const auto clang = which("clang++");
    bool clang_modules = false;
    if (!clang.empty()) {
        write(src / "probe.cpp", "int main(){}\n");
        clang_modules = run({exe, "scan", "--compiler", clang,
                             "--backend=clang", (src / "probe.cpp").string()},
                            env, src)
                            .code == 0;
    }

    // One unit with some of the standard library.
    write(src / "one.cpp", "#include <string>\n#include <vector>\n"
                           "int main(){std::vector<std::string> v{\"a\"};"
                           "return v.size()==1?0:1;}\n");
    // A program of 8 units, each with a bit of the standard library.
    Args sources;
    std::string declarations, calls;
    for (int i = 0; i < 7; ++i) {
        auto n = std::to_string(i);
        auto p = src / ("u" + n + ".cpp");
        write(p, "#include <string>\n#include <map>\nint u" + n +
                     "(){std::map<std::string,int> m{{\"k\"," + n +
                     "}};return m.size()-1;}\n");
        sources.push_back("--source=" + p.string());
        declarations += "int u" + n + "();\n";
        calls += "+u" + n + "()";
    }
    write(src / "program.cpp",
          declarations + "int main(){return 0" + calls + ";}\n");
    // 7 interfaces (a chain of 3 and 4 leaves) and an importer.
    Args interfaces;
    std::string imports;
    for (int i = 0; i < 7; ++i) {
        auto n = std::to_string(i);
        auto p = src / ("m" + n + ".cppm");
        std::string body = "export module m" + n + ";\n";
        if (i == 1 || i == 2) {
            body += "import m" + std::to_string(i - 1) + ";\n";
        }
        body += "export int f" + n + "(){return " +
                (i == 1 || i == 2 ? "f" + std::to_string(i - 1) + "()" : "0") +
                ";}\n";
        write(p, body);
        interfaces.push_back("--source=" + p.string());
        imports += "import m" + n + ";\n";
    }
    write(src / "modules.cpp", imports + "int main(){return f2()+f6();}\n");
    write(src / "net.cpp",
          "#include <curl/curl.h>\n#include <sqlite3.h>\nint main(){"
          "sqlite3*db=nullptr;sqlite3_open(\":memory:\",&db);sqlite3_close(db);"
          "return curl_version_info(CURLVERSION_NOW)!=nullptr?0:1;}\n");

    auto launch = [&](const std::string &compiler, Args flags,
                      const std::string &script) {
        Args cmd{exe, "--compiler", compiler, "--no-pch"};
        cmd.insert(cmd.end(), flags.begin(), flags.end());
        cmd.push_back((src / script).string());
        return cmd;
    };
    auto concat = [](Args a, const Args &b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };
    // Writes a new content every time (never one seen before: a content
    // already built would be a binary cache hit, not an incremental build).
    auto editor = [](fs::path path,
                     std::function<std::string(const std::string &)> text) {
        auto counter = std::make_shared<int>(100);
        return [=] { write(path, text(std::to_string(++*counter))); };
    };

    std::vector<std::pair<std::string, std::vector<Case>>> groups;
    struct Toolchain {
        std::string name, compiler;
        bool modules;
    };
    std::vector<Toolchain> toolchains;
    if (!gcc.empty()) {
        toolchains.push_back({"gcc", gcc, true});
    } else {
        skips.push("gcc: g++-14 not found");
    }
    if (!clang.empty()) {
        toolchains.push_back({"clang", clang, clang_modules});
        if (!clang_modules) {
            skips.push("clang modules: no matching clang-scan-deps");
        }
    }

    for (const auto &t : toolchains) {
        const auto &c = t.compiler;
        std::vector<Case> hits{
            {t.name + " hit: one unit, no policy",
             launch(c, {}, "one.cpp"),
             {}},
            {t.name + " hit: one unit, dependency tracking",
             launch(c, {"--dependency-tracking"}, "one.cpp"),
             {}},
            {t.name + " hit: one unit, strict cache",
             launch(c, {"--cache=strict"}, "one.cpp"),
             {}},
            {t.name + " hit: 8 units", launch(c, sources, "program.cpp"), {}},
            {t.name + " hit: 8 units, workspace store",
             launch(c, concat(sources, {"--artifacts=workspace"}),
                    "program.cpp"),
             {}},
        };
        if (!baseline.empty()) {
            auto cmd = launch(c, {}, "one.cpp");
            cmd[0] = baseline;
            hits.insert(
                hits.begin() + 1,
                Case{t.name + " hit: one unit, baseline launcher", cmd, {}});
        }
        if (t.modules) {
            hits.push_back(
                {t.name + " hit: 7 modules + importer",
                 launch(c, concat(interfaces, {"--modules"}), "modules.cpp"),
                 {}});
        }
        groups.emplace_back("direct hits " + t.name, std::move(hits));

        std::vector<Case> builds{
            {t.name + " build: one unit, no policy",
             launch(c, {"--rebuild"}, "one.cpp"),
             {}},
            {t.name + " build: one unit, dependency tracking",
             launch(c, {"--rebuild", "--dependency-tracking"}, "one.cpp"),
             {}},
            {t.name + " build: 8 units, --jobs 1",
             launch(c, concat(sources, {"--rebuild", "--jobs=1"}),
                    "program.cpp"),
             {}},
            {t.name + " build: 8 units, --jobs auto",
             launch(c, concat(sources, {"--rebuild"}), "program.cpp"),
             {}},
        };
        if (t.modules) {
            builds.push_back(
                {t.name + " build: 7 modules + importer, --jobs 1",
                 launch(
                     c,
                     concat(interfaces, {"--modules", "--rebuild", "--jobs=1"}),
                     "modules.cpp"),
                 {}});
            builds.push_back(
                {t.name + " build: 7 modules + importer, --jobs auto",
                 launch(c, concat(interfaces, {"--modules", "--rebuild"}),
                        "modules.cpp"),
                 {}});
        }
        groups.emplace_back("full builds " + t.name, std::move(builds));

        // Incremental: one of 8 units, an implementation-only edit of a
        // leaf interface, and the root of the chain (2 importers).
        std::vector<Case> incremental{
            {t.name + " incremental: 1 of 8 units edited",
             launch(c, sources, "program.cpp"),
             editor(src / "u3.cpp",
                    [](const std::string &n) {
                        return "#include <string>\n#include <map>\nint u3(){"
                               "std::map<std::string,int> m{{\"k\"," +
                               n + "}};return m.size()-1;}\n";
                    })},
        };
        if (t.modules) {
            auto module_case =
                [&](const std::string &name, const std::string &file,
                    std::function<std::string(const std::string &)> text) {
                    return Case{t.name + " incremental: " + name,
                                launch(c, concat(interfaces, {"--modules"}),
                                       "modules.cpp"),
                                editor(src / file, std::move(text))};
                };
            incremental.push_back(module_case(
                "leaf interface body edited", "m5.cppm",
                [](const std::string &n) {
                    return "export module m5;\nexport int f5(){return " + n +
                           "-" + n + ";}\n";
                }));
            incremental.push_back(module_case(
                "chain root interface edited", "m0.cppm",
                [](const std::string &n) {
                    return "export module m0;\nexport int f0(){return 0;}\n"
                           "export int g" +
                           n + "();\n";
                }));
        }
        groups.emplace_back("incremental " + t.name, std::move(incremental));
    }

    if (run({"pkg-config", "--exists", "libcurl", "sqlite3"}).code == 0 &&
        fs::exists("/var/lib/dpkg/status") && !toolchains.empty()) {
        const auto &c = toolchains.front().compiler;
        groups.emplace_back(
            "auto-link",
            std::vector<Case>{
                {"auto-link curl+sqlite: build (scan, resolution stored)",
                 launch(c, {"--auto-link", "--rebuild"}, "net.cpp"),
                 {}},
                {"explicit packages curl+sqlite: build",
                 launch(c,
                        {"--package=libcurl", "--package=sqlite3", "--rebuild"},
                        "net.cpp"),
                 {}},
                {"manual -lcurl -lsqlite3: build",
                 launch(c, {"--lib=-lcurl", "--lib=-lsqlite3", "--rebuild"},
                        "net.cpp"),
                 {}},
                {"auto-link curl+sqlite: direct hit",
                 launch(c, {"--auto-link"}, "net.cpp"),
                 {}},
            });
    } else {
        skips.push("auto-link: libcurl and sqlite3 (pkg-config, dpkg) needed");
    }

    Json results = Json::Array{};
    for (auto &[title, group] : groups) {
        std::cout << "# " << title << "\n";
        // Interleaved like the samples, so that whatever one case leaves
        // (a workspace store in a search directory) precedes them all.
        for (int w = 0; w < 2; ++w) {
            for (auto &c : group) {
                if (c.before) {
                    c.before();
                }
                auto r = run(c.command, env, src);
                require(r.code == 0, c.name + " failed:\n" + r.err);
            }
        }
        std::vector<std::vector<double>> times(group.size());
        for (int s = 0; s < samples; ++s) {
            for (std::size_t i = 0; i < group.size(); ++i) {
                if (group[i].before) {
                    group[i].before();
                }
                auto start = Clock::now();
                auto r = run(group[i].command, env, src);
                auto elapsed = milliseconds(Clock::now() - start);
                require(r.code == 0, group[i].name + " failed:\n" + r.err);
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

    std::time_t now = std::time(nullptr);
    char date[64];
    std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
    Json document = Json::Object{
        {"machine", machine()},
        {"timestamp_utc", std::string(date)},
        {"launcher", first_line(checked({exe, "--version"}).out)},
        {"baseline", baseline},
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
