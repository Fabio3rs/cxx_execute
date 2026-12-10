#!/usr/bin/env -S cxx_execute
// Scripting benchmarks: a script among others, in large or repository-like
// directories, with shared modules and "import std". Every fixture is
// generated in a private temporary directory; nothing else is touched.
//
//   scripting_benchmark.cpp <cxx_execute> [--samples N] [--warmups N]
//       [--output results.json] [--groups isolated,siblings,tree,
//       repository,modules,std,cache,discovery]
//       [--dirs 1000,10000,20000,100000]
//       [--scripts 100,1000] [--entries 1000,10000,50000] [--gcc PATH]
//       [--clang PATH, empty for none]
//       [--std-clang PATH] [--baseline <other cxx_execute>]
//       [--cache-mb N]  (cache_size_mb of every launcher: a steady state
//                        without collections evicting what is measured)
//
// Scenarios (wall time of one complete invocation, spawn to exit, the
// trivial program included):
//   cold        the whole launcher cache removed before each sample
//   warm        --rebuild: toolchain, scans and stores kept
//   edit        the script's body changes (new contents every sample)
//   dependency  a header it includes changes (strict: the only mode that
//               validates headers)
//   hit         nothing changed
//   new dir     the script copied to a new directory every sample
//   new flags   a preprocessor flag never used before, every sample
//   cache N     an edit with N other scripts' binaries in the cache, with
//               the collection deferred or due (its state removed)
// The discovery group (no --modules/--source/--package anywhere): a local
// module chain found by name among 1000 sibling scripts, a pkg-config
// package's module (relocatable .pc on PKG_CONFIG_PATH) reused by new
// scripts, `modules find`, import std with both, and auto_link = auto
// finding sqlite3 after a failed link (with and without the hint).
// Each sample also records the --timings stages; one extra run per case
// records the --metrics counters. With --baseline, every case also runs
// with that launcher, interleaved sample by sample.
#include <ctime>
#include <set>

#include "../tools/script_support.hpp"

using namespace script;

namespace {

struct Case {
    std::string group, name;
    Args command;                  // without the launcher
    fs::path cwd;                  // where it runs
    std::function<void()> before;  // untimed, before every sample
    bool cold = false;             // the launcher's cache removed first
    std::function<Args()> dynamic; // a command computed per sample
    // Untimed, before every sample of every launcher: its cache directory
    // (XDG_CACHE_HOME), the launcher, its environment.
    std::function<void(const fs::path &, const std::string &, const Env &)>
        cache_setup;
};

struct Settings {
    std::string exe, baseline, output, gcc, clang, std_clang;
    int samples = 10, warmups = 2;
    int cache_mb = 0; // cache_size_mb for every launcher; 0: the default
    std::set<std::string> groups{"isolated", "siblings", "tree",  "repository",
                                 "modules",  "std",      "cache", "discovery"};
    std::vector<int> dirs{1000, 10000, 20000, 100000};
    std::vector<int> scripts{100, 1000};
    std::vector<int> entries{1000, 10000, 50000};
};

std::vector<int> numbers(const std::string &list) {
    std::vector<int> out;
    for (const auto &n : split(list)) {
        out.push_back(std::stoi(n));
    }
    return out;
}

Settings parse(int argc, char **argv) {
    Settings s;
    for (int i = 1; i < argc; ++i) {
        std::string key = argv[i];
        if (key == "--help") {
            std::cout << "See the comment at the top of this file.\n";
            std::exit(0);
        }
        if (!key.starts_with("--")) {
            require(s.exe.empty(), "unexpected argument: " + key);
            s.exe = fs::absolute(key).string();
            continue;
        }
        require(i + 1 < argc, "missing value for " + key);
        std::string value = argv[++i];
        if (key == "--samples") {
            s.samples = std::stoi(value);
        } else if (key == "--warmups") {
            s.warmups = std::stoi(value);
        } else if (key == "--output") {
            s.output = fs::absolute(value).string();
        } else if (key == "--groups") {
            auto g = split(value);
            s.groups = {g.begin(), g.end()};
        } else if (key == "--dirs") {
            s.dirs = numbers(value);
        } else if (key == "--scripts") {
            s.scripts = numbers(value);
        } else if (key == "--entries") {
            s.entries = numbers(value);
        } else if (key == "--cache-mb") {
            s.cache_mb = std::stoi(value);
        } else if (key == "--gcc") {
            s.gcc = which(value);
        } else if (key == "--clang") {
            // Empty: no Clang group.
            s.clang = value.empty() ? std::string("-") : which(value);
        } else if (key == "--std-clang") {
            s.std_clang = which(value);
        } else if (key == "--baseline") {
            s.baseline = fs::absolute(value).string();
        } else {
            throw std::runtime_error("unknown option: " + key);
        }
    }
    require(!s.exe.empty(), "usage: scripting_benchmark.cpp <cxx_execute> ...");
    require(s.samples > 0 && s.warmups >= 0, "invalid sample counts");
    if (s.gcc.empty()) {
        s.gcc = which("g++-14");
    }
    if (s.gcc.empty()) {
        s.gcc = which("g++");
    }
    if (s.clang.empty()) {
        s.clang = which("clang++");
    } else if (s.clang == "-") {
        s.clang.clear();
    }
    return s;
}

// A small program using only the standard library.
std::string program(const std::string &tag, const std::string &include = "") {
    return "#include <string>\n#include <vector>\n" + include +
           "int main(){std::vector<std::string> v{\"" + tag +
           "\"};return v.size()==1?0:1;}\n";
}

// Directories that have nothing to do with the script.
void irrelevant_tree(const fs::path &root, int count) {
    const int fanout = 100;
    for (int i = 0; i < count; ++i) {
        fs::create_directories(root / ("project" + std::to_string(i / fanout)) /
                               ("dir" + std::to_string(i % fanout)));
    }
}

// Edits with contents never seen before (one counter for every editor:
// two cases editing the same file never reproduce each other's contents,
// which would be a cache hit).
int edits = 1000;
std::function<void()> editor(fs::path path,
                             std::function<std::string(int)> text) {
    return [=] { write(path, text(++edits)); };
}

std::string trimmed_output(const Args &cmd) {
    auto r = run(cmd);
    auto out = r.code == 0 ? r.out : std::string();
    while (!out.empty() &&
           std::isspace(static_cast<unsigned char>(out.back()))) {
        out.pop_back();
    }
    return out;
}

double median(std::vector<double> v) {
    std::ranges::sort(v);
    return (v[(v.size() - 1) / 2] + v[v.size() / 2]) / 2;
}

std::map<std::string, double> stages(const std::string &err) {
    std::map<std::string, double> out;
    std::regex pattern(R"(^([^\n]+): ([0-9.]+) ms$)");
    for (auto &line : split(err, '\n')) {
        std::smatch m;
        if (!line.starts_with("Metric ") &&
            std::regex_match(line, m, pattern)) {
            out[m[1]] = std::stod(m[2]);
        }
    }
    return out;
}

} // namespace

int main(int argc, char **argv) {
    const auto settings = parse(argc, argv);
    Temp temp;
    const auto root = temp.path;
    // Each launcher has its own cache (and configuration): launchers of the
    // same format share keys, and one would read the other's records.
    Env env = isolated(root / "probe");
    Json skips = Json::Array{};
    std::vector<Case> cases;
    auto wants = [&](const std::string &g) {
        return settings.groups.contains(g);
    };
    auto with = [](Args a, const Args &b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };
    const Args strict{"--cache=strict"};
    const Args tracking{"--dependency-tracking"};
    struct Mode {
        std::string name;
        Args flags;
    };
    const std::vector<Mode> modes{
        {"source", {}}, {"strict", strict}, {"tracking", tracking}};
    std::vector<std::string> compilers;
    for (const auto &c : {settings.gcc, settings.clang}) {
        if (!c.empty()) {
            compilers.push_back(c);
        }
    }
    auto label = [](const std::string &compiler) {
        return fs::path(compiler).filename().string();
    };
    auto base = [](const std::string &compiler, const Args &flags,
                   const fs::path &script) {
        Args a{"--compiler", compiler, "--no-pch"};
        a.insert(a.end(), flags.begin(), flags.end());
        a.push_back(script.string());
        return a;
    };

    // 1. One script with the standard library.
    if (wants("isolated")) {
        for (const auto &c : compilers) {
            const auto dir = root / ("isolated-" + label(c));
            fs::create_directories(dir);
            const auto script = dir / "hello.cpp";
            write(script, program("x", "#include \"local.hpp\"\n"));
            write(dir / "local.hpp", "constexpr int local = 1;\n");
            const auto g = "isolated " + label(c);
            for (const auto &m : modes) {
                cases.push_back({g,
                                 m.name + " cold",
                                 base(c, m.flags, script),
                                 dir,
                                 {},
                                 true});
                cases.push_back({g, m.name + " warm",
                                 base(c, with(m.flags, {"--rebuild"}), script),
                                 dir});
                cases.push_back({g, m.name + " edit", base(c, m.flags, script),
                                 dir, editor(script, [](int n) {
                                     return program(std::to_string(n),
                                                    "#include \"local.hpp\"\n");
                                 })});
                cases.push_back(
                    {g, m.name + " hit", base(c, m.flags, script), dir});
            }
            cases.push_back({g, "strict dependency", base(c, strict, script),
                             dir, editor(dir / "local.hpp", [](int n) {
                                 return "constexpr int local = " +
                                        std::to_string(n) + ";\n";
                             })});
            auto fresh = std::make_shared<int>(0);
            cases.push_back(
                {g, "source new dir", {}, {}, {}, false, [=] {
                     auto d = dir / ("copy" + std::to_string(++*fresh));
                     fs::create_directories(d);
                     fs::copy_file(script, d / "hello.cpp");
                     fs::copy_file(dir / "local.hpp", d / "local.hpp");
                     return base(c, {}, d / "hello.cpp");
                 }});
            // Flags never seen before: the compiler's probes run again.
            auto flags = std::make_shared<int>(0);
            cases.push_back({g, "source new flags", {}, {}, {}, false, [=] {
                                 return base(c,
                                             {"--cppflag=-DCXX_EXECUTE_BENCH=" +
                                              std::to_string(++*flags)},
                                             script);
                             }});
        }
    }

    // 2. A folder of independent scripts: one of them runs; another is
    // saved meanwhile (atomic rename, as editors do).
    if (wants("siblings") && !compilers.empty()) {
        const auto &c = compilers.front();
        for (int n : settings.scripts) {
            const auto dir = root / ("siblings-" + std::to_string(n));
            fs::create_directories(dir);
            for (int i = 0; i < n; ++i) {
                write(dir / ("script" + std::to_string(i) + ".cpp"),
                      program(std::to_string(i)));
            }
            const auto target = dir / "script0.cpp";
            const auto other = dir / "script1.cpp";
            auto save_other = [=, n = std::make_shared<int>(0)] {
                auto tmp = dir / ".script1.cpp.swp";
                write(tmp, program("saved" + std::to_string(++*n)));
                fs::rename(tmp, other);
            };
            const auto g = "siblings " + std::to_string(n);
            for (const auto &m : modes) {
                cases.push_back({g, m.name + " warm",
                                 base(c, with(m.flags, {"--rebuild"}), target),
                                 dir});
                cases.push_back(
                    {g, m.name + " hit", base(c, m.flags, target), dir});
                cases.push_back({g, m.name + " hit, sibling saved",
                                 base(c, m.flags, target), dir, save_other});
            }
        }
    }

    // 3. A script beside many irrelevant directories.
    if (wants("tree") && !compilers.empty()) {
        const auto &c = compilers.front();
        for (int n : settings.dirs) {
            const auto dir = root / ("tree-" + std::to_string(n));
            irrelevant_tree(dir, n);
            const auto script = dir / "teste.cpp";
            write(script, program("tree"));
            const auto g = "tree " + std::to_string(n);
            for (const auto &m : modes) {
                cases.push_back({g, m.name + " warm",
                                 base(c, with(m.flags, {"--rebuild"}), script),
                                 dir});
                cases.push_back(
                    {g, m.name + " hit", base(c, m.flags, script), dir});
            }
        }
    }

    // 4. A repository: version control, build outputs, vendored code, a
    // local and an external header.
    if (wants("repository") && !compilers.empty()) {
        const auto &c = compilers.front();
        const auto repo = root / "repository";
        for (int i = 0; i < 256; ++i) {
            char name[3];
            std::snprintf(name, sizeof name, "%02x", i);
            auto d = repo / ".git/objects" / name;
            fs::create_directories(d);
            for (int k = 0; k < 4; ++k) {
                write(d / ("obj" + std::to_string(k)), "blob");
            }
        }
        for (int i = 0; i < 500; ++i) {
            fs::create_directories(repo / "build/CMakeFiles" /
                                   ("t" + std::to_string(i / 50)));
            write(repo / "build/CMakeFiles" / ("t" + std::to_string(i / 50)) /
                      ("f" + std::to_string(i) + ".o"),
                  "o");
        }
        for (int i = 0; i < 2000; ++i) {
            auto d = repo / "src" / ("module" + std::to_string(i / 10));
            fs::create_directories(d);
            write(d / ("file" + std::to_string(i) + ".cpp"), "int x;\n");
        }
        const auto vendor = repo / "third_party/lib/include/lib";
        fs::create_directories(vendor);
        for (int i = 0; i < 200; ++i) {
            write(vendor / ("h" + std::to_string(i) + ".hpp"),
                  "#pragma once\n");
        }
        write(vendor / "api.hpp",
              "#pragma once\ninline int api(){return 0;}\n");
        const auto tools = repo / "tools";
        fs::create_directories(tools);
        write(tools / "util.hpp", "#pragma once\nconstexpr int util = 0;\n");
        const auto script = tools / "run.cpp";
        write(script, program("repo", "#include \"util.hpp\"\n"
                                      "#include <lib/api.hpp>\n"));
        const Args include{"--cppflag=-I" +
                           (repo / "third_party/lib/include").string()};
        const auto g = std::string("repository");
        for (const auto &m : modes) {
            auto flags = with(m.flags, include);
            cases.push_back({g, m.name + " warm",
                             base(c, with(flags, {"--rebuild"}), script),
                             tools});
            cases.push_back(
                {g, m.name + " hit", base(c, flags, script), tools});
        }
        cases.push_back({g, "strict external dependency",
                         base(c, with(strict, include), script), tools,
                         editor(vendor / "api.hpp", [](int n) {
                             return "#pragma once\ninline int api(){return " +
                                    std::to_string(n) + "-" +
                                    std::to_string(n) + ";}\n";
                         })});
    }

    // 5. Scripts sharing a module.
    if (wants("modules")) {
        for (const auto &c : compilers) {
            write(root / "probe.cpp", "int main(){}\n");
            if (run({settings.exe, "scan", "--compiler", c,
                     label(c).starts_with("clang") ? "--backend=clang"
                                                   : "--backend=gcc",
                     (root / "probe.cpp").string()},
                    env, root)
                    .code != 0) {
                skips.push("modules " + label(c) + ": no module scanner");
                continue;
            }
            const auto dir = root / ("modules-" + label(c));
            fs::create_directories(dir);
            write(dir / "shared.cppm",
                  "module;\n#include <string>\n#include <vector>\n"
                  "export module shared;\nexport std::vector<std::string> "
                  "words(){return {\"a\",\"b\"};}\n");
            for (const auto *name : {"first", "second"}) {
                write(dir / (std::string(name) + ".cpp"),
                      "import shared;\nint main(){return words().size()==2?0:"
                      "1;}\n");
            }
            const Args flags{"--modules",
                             "--source=" + (dir / "shared.cppm").string()};
            const auto g = "modules " + label(c);
            // A script of its own compiled, the shared module reused.
            cases.push_back({g, "script edited, module reused",
                             base(c, flags, dir / "second.cpp"), dir,
                             editor(dir / "second.cpp", [](int n) {
                                 return "import shared;\nint main(){return "
                                        "words().size()==2?0:" +
                                        std::to_string(n) + ";}\n";
                             })});
            cases.push_back({g, "hit", base(c, flags, dir / "first.cpp"), dir});
            cases.push_back({g, "strict hit",
                             base(c, with(flags, strict), dir / "first.cpp"),
                             dir});
        }
    }

    // 6. import std (Clang with libc++'s module sources).
    if (wants("std")) {
        auto candidate =
            settings.std_clang.empty() ? settings.clang : settings.std_clang;
        auto manifest =
            candidate.empty()
                ? std::string()
                : trimmed_output({candidate, "-stdlib=libc++",
                                  "-print-library-module-manifest-path"});
        if (manifest.empty() || manifest.front() != '/') {
            skips.push("std: no Clang with libc++ modules (use --std-clang)");
        } else {
            const auto dir = root / "std";
            fs::create_directories(dir);
            const auto script = dir / "teste.cpp";
            auto text = [](int n) {
                return "#!/usr/bin/env cxx_execute\nimport std;\nint main(){"
                       "std::println(\"Quem e Python? " +
                       std::to_string(n) + "\");}\n";
            };
            write(script, text(0));
            const Args flags{"--modules", "--cxxflag=-stdlib=libc++"};
            const auto g = std::string("import std");
            // The std module built too (a cold cache).
            cases.push_back({g,
                             "cold (std module built)",
                             base(candidate, flags, script),
                             dir,
                             {},
                             true});
            cases.push_back({g, "edit (std module cached)",
                             base(candidate, flags, script), dir,
                             editor(script, text)});
            cases.push_back({g, "hit", base(candidate, flags, script), dir});
            auto fresh = std::make_shared<int>(0);
            cases.push_back({g, "new dir", {}, {}, {}, false, [=] {
                                 auto d =
                                     dir / ("copy" + std::to_string(++*fresh));
                                 fs::create_directories(d);
                                 fs::copy_file(script, d / "teste.cpp");
                                 return base(candidate, flags, d / "teste.cpp");
                             }});
        }
    }

    // 7. Automatic discovery: modules found by name and by package
    // metadata, without any per-script flag.
    if (wants("discovery")) {
        const auto pc = root / "discovery-pc";
        const auto prefix = root / "discovery-prefix";
        fs::create_directories(pc);
        fs::create_directories(prefix / "share/greet");
        write(prefix / "share/greet/greet.core.cppm",
              "module;\n#include <string>\nexport module greet.core;\n"
              "export inline std::string greet() { return \"hi\"; }\n");
        write(pc / "cxxgreet.pc",
              "prefix=" + prefix.string() +
                  "\ncxx_modules=greet.core\n"
                  "cxx_module_greet_core=${prefix}/share/greet/"
                  "greet.core.cppm\n\nName: cxxgreet\nDescription: b\n"
                  "Version: 1\n");
        for (const auto &c : compilers) {
            write(root / "probe.cpp", "int main(){}\n");
            if (run({settings.exe, "scan", "--compiler", c,
                     label(c).starts_with("clang") ? "--backend=clang"
                                                   : "--backend=gcc",
                     (root / "probe.cpp").string()},
                    env, root)
                    .code != 0) {
                skips.push("discovery " + label(c) + ": no module scanner");
                continue;
            }
            const auto dir = root / ("discovery-" + label(c));
            fs::create_directories(dir);
            for (int i = 0; i < 1000; ++i) {
                write(dir / ("sibling" + std::to_string(i) + ".cpp"),
                      program(std::to_string(i)));
            }
            write(dir / "database.cppm",
                  "export module database;\nimport utils;\n"
                  "export int db() { return utils() - 21; }\n");
            auto utils = [](int n) {
                return "export module utils;\nexport int utils() { return 21"
                       " + " +
                       std::to_string(n) + " - " + std::to_string(n) + "; }\n";
            };
            write(dir / "utils.cppm", utils(0));
            const auto local = dir / "teste.cpp";
            write(local, "import database;\nint main() { return db(); }\n");
            const auto g = "discovery " + label(c);
            // A cold case removes the whole cache before each sample: alone
            // in its group, so it does not make the others cold too.
            cases.push_back({"discovery cold " + label(c),
                             "local module, cold",
                             base(c, {}, local),
                             dir,
                             {},
                             true});
            cases.push_back({g, "local module, hit", base(c, {}, local), dir});
            cases.push_back(
                {g, "local module, strict hit", base(c, strict, local), dir});
            // Its own module: the hit cases above keep theirs unchanged.
            auto counter = [](int n) {
                return "export module counter;\nexport int counter() { "
                       "return " +
                       std::to_string(n) + " - " + std::to_string(n) + "; }\n";
            };
            write(dir / "counter.cppm", counter(0));
            const auto edited = dir / "edited.cpp";
            write(edited,
                  "import counter;\nint main() { return counter(); }\n");
            cases.push_back({g, "local interface edited", base(c, {}, edited),
                             dir, editor(dir / "counter.cppm", counter)});
            const auto pkg = dir / "pkg.cpp";
            write(pkg, "import greet.core;\nint main() { return "
                       "greet().size() == 2 ? 0 : 1; }\n");
            cases.push_back({g, "package module, hit", base(c, {}, pkg), dir});
            cases.push_back(
                {g, "package module, strict hit", base(c, strict, pkg), dir});
            auto fresh = std::make_shared<int>(0);
            cases.push_back(
                {g, "package module, new script", {}, {}, {}, false, [=] {
                     auto d = dir / ("copy" + std::to_string(++*fresh));
                     fs::create_directories(d);
                     fs::copy_file(pkg, d / "pkg.cpp");
                     return base(c, {}, d / "pkg.cpp");
                 }});
            cases.push_back({g,
                             "modules find (index reused)",
                             {"--compiler", c, "modules", "find", "greet.core"},
                             dir});
            if (run({"pkg-config", "--exists", "sqlite3"}).code == 0) {
                const auto sq = dir / "sq.cpp";
                auto sq_text = [](int n) {
                    return "#include <sqlite3.h>\nint main() { return "
                           "sqlite3_libversion() ? " +
                           std::to_string(n) + " - " + std::to_string(n) +
                           " : 1; }\n";
                };
                write(sq, sq_text(0));
                auto fresh_sq = std::make_shared<int>(0);
                cases.push_back(
                    {"discovery auto-link " + label(c),
                     "auto-link lazy, new script",
                     {},
                     {},
                     {},
                     false,
                     [=] {
                         auto d = dir / ("sq" + std::to_string(++*fresh_sq));
                         fs::create_directories(d);
                         fs::copy_file(sq, d / "sq.cpp");
                         return base(c, {}, d / "sq.cpp");
                     }});
                cases.push_back({"discovery auto-link " + label(c),
                                 "auto-link, edit with hint", base(c, {}, sq),
                                 dir, editor(sq, sq_text)});
            }
        }
        auto candidate =
            settings.std_clang.empty() ? settings.clang : settings.std_clang;
        auto manifest =
            candidate.empty()
                ? std::string()
                : trimmed_output({candidate, "-stdlib=libc++",
                                  "-print-library-module-manifest-path"});
        if (!manifest.empty() && manifest.front() == '/') {
            const auto dir = root / "discovery-std";
            fs::create_directories(dir);
            fs::copy_file(root / ("discovery-" + label(compilers.front())) /
                              "utils.cppm",
                          dir / "utils.cppm");
            fs::copy_file(root / ("discovery-" + label(compilers.front())) /
                              "database.cppm",
                          dir / "database.cppm");
            const auto script = dir / "teste.cpp";
            auto text = [](int n) {
                return "import std;\nimport database;\nimport greet.core;\n"
                       "int main() { std::println(\"{} {}\", greet(), " +
                       std::to_string(n) + "); return db(); }\n";
            };
            write(script, text(0));
            const Args flags{"--cxxflag=-stdlib=libc++",
                             "--ldflag=-stdlib=libc++"};
            const auto g = std::string("discovery import std");
            cases.push_back({"discovery import std cold",
                             "std + local + package, cold",
                             base(candidate, flags, script),
                             dir,
                             {},
                             true});
            cases.push_back({g, "std + local + package, edit",
                             base(candidate, flags, script), dir,
                             editor(script, text)});
            cases.push_back({g, "std + local + package, hit",
                             base(candidate, flags, script), dir});
        } else {
            skips.push("discovery import std: no Clang with libc++ modules");
        }
    }

    // 7. A cache holding many other scripts' binaries: what a build pays to
    // keep the cache within its limit.
    if (wants("cache") && !compilers.empty()) {
        const auto &c = compilers.front();
        for (int n : settings.entries) {
            const auto dir = root / ("cache-" + std::to_string(n));
            fs::create_directories(dir);
            const auto script = dir / "hello.cpp";
            write(script, program("x"));
            // n synthetic binaries (4 KiB each, far below the limit) with
            // their metadata, named apart from real keys; replaces those of
            // another count.
            auto seed = [=](const fs::path &cache, const std::string &launcher,
                            const Env &env) {
                const auto store = cache / "cxx_execute";
                const auto marker = store / ("synthetic-" + std::to_string(n));
                if (fs::exists(marker)) {
                    return;
                }
                if (!fs::exists(store / "binaries")) {
                    run({launcher, "cache", "stats"}, env); // creates it
                }
                for (const auto *category : {"binaries", "metadata"}) {
                    for (const auto &e :
                         fs::directory_iterator(store / category)) {
                        auto name = e.path().filename().string();
                        if (name.starts_with("5ee5") ||
                            name.starts_with("bin-5ee5") ||
                            name.starts_with("synthetic-")) {
                            fs::remove(e.path());
                        }
                    }
                }
                for (const auto &e : fs::directory_iterator(store)) {
                    if (e.path().filename().string().starts_with(
                            "synthetic-")) {
                        fs::remove(e.path());
                    }
                }
                const std::string payload(4096, 'x');
                for (int i = 0; i < n; ++i) {
                    auto index = std::to_string(i);
                    auto key =
                        "5ee5" + std::string(60 - index.size(), '0') + index;
                    write(store / "binaries" / (key + ".bin"), payload);
                    write(store / "metadata" / ("bin-" + key), "synthetic");
                }
                write(marker, "");
            };
            const auto g = "cache " + std::to_string(n);
            auto body = [](int k) { return program(std::to_string(k)); };
            cases.push_back({g,
                             "edit, collection deferred",
                             base(c, {}, script),
                             dir,
                             editor(script, body),
                             false,
                             {},
                             seed});
            cases.push_back({g,
                             "edit, collection due",
                             base(c, {}, script),
                             dir,
                             editor(script, body),
                             false,
                             {},
                             [=](const fs::path &cache,
                                 const std::string &launcher, const Env &env) {
                                 seed(cache, launcher, env);
                                 fs::remove(cache / "cxx_execute" / "metadata" /
                                            "collection");
                             }});
        }
    }

    // Runs: per group, each case warmed up, then sampled, cases (and the
    // baseline) interleaved sample by sample.
    struct Runner {
        std::string launcher, tag;
        Env env;
        fs::path cache;
    };
    auto runner = [&](const std::string &launcher, const std::string &tag) {
        auto e = isolated(root / tag);
        if (settings.cache_mb > 0) {
            write(root / tag / "config/cxx_execute/config.conf",
                  "cache_size_mb = " + std::to_string(settings.cache_mb) +
                      "\n");
        }
        if (wants("discovery")) {
            e["PKG_CONFIG_PATH"] = (root / "discovery-pc").string();
        }
        return Runner{launcher, tag, std::move(e), root / tag / "cache"};
    };
    std::vector<Runner> runners{runner(settings.exe, "current")};
    if (!settings.baseline.empty()) {
        runners.push_back(runner(settings.baseline, "baseline"));
    }
    auto command = [&](Case &c, const Runner &r, const Args &extra) {
        Args a{r.launcher};
        a.insert(a.end(), extra.begin(), extra.end());
        auto rest = c.dynamic ? c.dynamic() : c.command;
        a.insert(a.end(), rest.begin(), rest.end());
        return a;
    };
    auto cwd_of = [&](const Case &c) { return c.cwd.empty() ? root : c.cwd; };
    // An edit happens once per sample, before every launcher: each builds
    // the same contents in its own cache (and a following hit case finds
    // them built by both).
    auto edit = [&](Case &c) {
        if (c.before) {
            c.before();
        }
    };
    auto prepare = [&](Case &c, const Runner &r) {
        if (c.cold) {
            fs::remove_all(r.cache);
        }
        if (c.cache_setup) {
            c.cache_setup(r.cache, r.launcher, r.env);
        }
    };

    Json results = Json::Array{};
    std::vector<std::string> order;
    std::map<std::string, std::vector<Case *>> grouped;
    for (auto &c : cases) {
        if (!grouped.contains(c.group)) {
            order.push_back(c.group);
        }
        grouped[c.group].push_back(&c);
    }
    for (const auto &group : order) {
        auto &list = grouped[group];
        std::cout << "# " << group << std::endl;
        for (int w = 0; w < settings.warmups; ++w) {
            for (auto *c : list) {
                edit(*c);
                for (const auto &r : runners) {
                    prepare(*c, r);
                    auto result = run(command(*c, r, {}), r.env, cwd_of(*c));
                    require(result.code == 0, group + " / " + c->name +
                                                  " failed:\n" + result.err);
                }
            }
        }
        std::map<std::pair<Case *, std::string>, std::vector<double>> times;
        std::map<std::pair<Case *, std::string>,
                 std::map<std::string, std::vector<double>>>
            stage_times;
        for (int s = 0; s < settings.samples; ++s) {
            for (auto *c : list) {
                edit(*c);
                // Odd samples run the launchers in reverse: no launcher always
                // follows the other.
                for (std::size_t k = 0; k < runners.size(); ++k) {
                    const auto &r =
                        runners[s % 2 == 0 ? k : runners.size() - 1 - k];
                    prepare(*c, r);
                    auto cmd = command(*c, r, {"--timings"});
                    auto start = Clock::now();
                    auto result = run(cmd, r.env, cwd_of(*c));
                    auto elapsed = milliseconds(Clock::now() - start);
                    require(result.code == 0, group + " / " + c->name +
                                                  " failed:\n" + result.err);
                    times[{c, r.tag}].push_back(elapsed);
                    for (auto &[k, v] : stages(result.err)) {
                        stage_times[{c, r.tag}][k].push_back(v);
                    }
                }
            }
        }
        for (auto *c : list) {
            for (const auto &r : runners) {
                auto s = summary(times[{c, r.tag}]);
                s["group"] = group;
                s["name"] = c->name;
                s["launcher"] = r.tag;
                Json st = Json::Object{};
                for (auto &[k, v] : stage_times[{c, r.tag}]) {
                    st[k] = median(v);
                }
                s["stage_medians"] = st;
                if (r.tag == "current") {
                    // One more run for the counters (not timed).
                    edit(*c);
                    prepare(*c, r);
                    auto m =
                        run(command(*c, r, {"--metrics"}), r.env, cwd_of(*c));
                    Json lines = Json::Array{};
                    for (auto &line : split(m.err, '\n')) {
                        if (line.starts_with("Metric ")) {
                            lines.push(line.substr(7));
                        }
                    }
                    s["metrics"] = lines;
                }
                std::printf("%-12s %-34s %-9s median %9.2f  p95 %9.2f ms\n",
                            group.c_str(), c->name.c_str(), r.tag.c_str(),
                            std::get<double>(s["median"].value),
                            std::get<double>(s["p95"].value));
                results.push(s);
            }
        }
    }

    std::time_t now = std::time(nullptr);
    char date[64];
    std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
    Json document = Json::Object{
        {"machine", machine()},
        {"timestamp_utc", std::string(date)},
        {"launcher", first_line(checked({settings.exe, "--version"}).out)},
        {"launcher_sha256", sha256(settings.exe)},
        {"baseline", settings.baseline},
        {"samples", settings.samples},
        {"warmups", settings.warmups},
        {"measurement", "Wall time of one complete invocation, spawn to "
                        "exit; cases and launchers interleaved per sample."},
        {"results", results},
        {"skips", skips}};
    for (auto &line : split(read("/proc/cpuinfo"), '\n')) {
        if (line.starts_with("model name")) {
            document["cpu_model"] = line.substr(line.find(':') + 2);
            break;
        }
    }
    if (!settings.output.empty()) {
        write(settings.output, document.dump() + "\n");
    }
    for (auto &s : std::get<Json::Array>(skips.value)) {
        std::cout << "SKIP: " << std::get<std::string>(s.value) << "\n";
    }
    return 0;
}
