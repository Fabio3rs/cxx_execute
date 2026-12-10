#!/usr/bin/env -S cxx_execute
// Integration tests of automatic module discovery: `import name;` resolved
// without --modules/--source/--package. Local interfaces found by name
// (partitions, chains, other extensions, metadata with another name),
// the module search path's precedence and shadowing, pkg-config packages
// declaring cxx_modules (relocatable .pc, a private PKG_CONFIG_LIBDIR,
// module names that are not package names, manifests with relative paths
// and implementation units, transitive imports across packages), index
// invalidation (a provider appearing later, a .pc changed without a
// directory mtime change, manifest changes), duplicates, cycles, prebuilt
// interfaces (forwarded natively; another compiler's rejected), auto_link
// = off, opt-outs, concurrency, cross-script reuse and the `modules`
// command. Every package is built here; nothing of the user's is read.
// Cases needing an absent tool are SKIPped with the reason.
#include <algorithm>
#include <future>
#include <thread>

#include "../tools/script_support.hpp"

using namespace script;

struct Skip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string exe;
std::string gcc_modules;   // a GCC with P1689 scanning (14+)
std::string clang_modules; // clang++ with a matching clang-scan-deps

struct Fixture {
    Temp temp;
    fs::path root = temp.path, src = root / "project";
    Env env = isolated(root);

    Fixture() {
        fs::create_directories(src);
        // No system pkg-config directory, no system module directory:
        // only what the case creates.
        fs::create_directories(root / "pc-empty");
        env["PKG_CONFIG_LIBDIR"] = (root / "pc-empty").string();
        env.erase("PKG_CONFIG_PATH");
        env["XDG_DATA_DIRS"] = (root / "system-data").string();
    }

    fs::path file(const fs::path &relative, const std::string &text) const {
        auto p = relative.is_absolute() ? relative : src / relative;
        fs::create_directories(p.parent_path());
        write(p, text);
        return p;
    }

    Result cli(Args args, int code, Env overrides = {}) {
        Args cmd{exe};
        cmd.insert(cmd.end(), args.begin(), args.end());
        auto e = env;
        for (auto &[k, v] : overrides) {
            e[k] = v;
        }
        auto r = run(cmd, e, src);
        std::string line;
        for (auto &a : cmd) {
            line += " " + a;
        }
        require(r.code == code, "Expected exit " + std::to_string(code) +
                                    ", got " + std::to_string(r.code) +
                                    "\ncommand:" + line + "\nstdout:\n" +
                                    r.out + "\nstderr:\n" + r.err);
        return r;
    }

    // cxx_execute --compiler c --verbose <flags> script
    Result script(const std::string &compiler, Args flags, const fs::path &path,
                  int code, Env overrides = {}) {
        Args cmd{"--compiler", compiler, "--no-pch", "--verbose"};
        cmd.insert(cmd.end(), flags.begin(), flags.end());
        cmd.push_back(path.string());
        return cli(cmd, code, std::move(overrides));
    }
};

using Test = std::pair<std::string, std::function<void(Fixture &)>>;

std::size_t count(const std::string &s, const std::string &part) {
    std::size_t n = 0;
    for (auto at = s.find(part); at != std::string::npos;
         at = s.find(part, at + 1)) {
        ++n;
    }
    return n;
}

Args module_compilers() {
    Args out;
    if (!gcc_modules.empty()) {
        out.push_back(gcc_modules);
    }
    if (!clang_modules.empty()) {
        out.push_back(clang_modules);
    }
    if (out.empty()) {
        throw Skip("no GCC 14+ and no Clang with clang-scan-deps");
    }
    return out;
}

// A relocatable package (prefix=${pcfiledir}/../..) with a static library,
// a header and a module interface; the module's name is not the package's.
struct ModulePackage {
    fs::path prefix, pc;
};

ModulePackage module_package(Fixture &f, const std::string &compiler,
                             const fs::path &prefix,
                             const std::string &define = "GREET_BASE=40") {
    ModulePackage p{prefix, prefix / "lib/pkgconfig"};
    fs::create_directories(p.pc);
    fs::create_directories(prefix / "include/greet");
    write(prefix / "include/greet/greet.h",
          "#pragma once\nint greet_value();\n");
    write(prefix / "src/greet.cpp",
          "#include <greet/greet.h>\nint greet_value() { return 2; }\n");
    checked({compiler, "-c", (prefix / "src/greet.cpp").string(), "-I",
             (prefix / "include").string(), "-o",
             (prefix / "src/greet.o").string()},
            f.env);
    checked({"ar", "rcs", (prefix / "lib/libgreet.a").string(),
             (prefix / "src/greet.o").string()},
            f.env);
    // The interface: the header in the global module fragment, the names
    // re-exported; a macro from the package's Cflags is used.
    write(prefix / "share/greet/modules/greet.core.cppm",
          "module;\n#include <greet/greet.h>\nexport module greet.core;\n"
          "export using ::greet_value;\n"
          "export inline int greet_base() { return GREET_BASE; }\n");
    write(p.pc / "cxxgreet.pc",
          "prefix=${pcfiledir}/../..\nincludedir=${prefix}/include\n"
          "libdir=${prefix}/lib\n"
          "cxx_module_dir=${prefix}/share/greet/modules\n"
          "cxx_modules=greet.core\n"
          "cxx_module_greet_core=${cxx_module_dir}/greet.core.cppm\n\n"
          "Name: cxxgreet\nDescription: test\nVersion: 1.0\n"
          "Cflags: -I${includedir} -D" +
              define + "\nLibs: -L${libdir} -lgreet\n");
    return p;
}

const char *greet_script = "#include <cstdio>\nimport greet.core;\n"
                           "int main() { return greet_base() + "
                           "greet_value(); }\n";

int main(int argc, char **argv) {
    if (argc < 2) {
        std::cerr << "Usage: module_discovery_integration.cpp <cxx_execute> "
                     "[filter]\n";
        return 2;
    }
    exe = fs::absolute(argv[1]);
    const std::string filter = argc > 2 ? argv[2] : "";
    for (const auto *name : {"g++-16", "g++-15", "g++-14", "g++"}) {
        auto c = which(name);
        if (!c.empty() &&
            run({c, "-std=c++20", "-fmodules-ts", "-fdeps-format=p1689r5", "-E",
                 "-x", "c++", "/dev/null", "-o", "/dev/null",
                 "-fdeps-file=/dev/null", "-fdeps-target=x", "-MD", "-MF",
                 "/dev/null"})
                    .code == 0) {
            gcc_modules = c;
            break;
        }
    }
    if (auto clang = which("clang++"); !clang.empty()) {
        Fixture probe;
        auto plain = probe.file("plain.cpp", "int main(){}\n");
        if (run({exe, "scan", "--compiler", clang, "--backend=clang",
                 plain.string()},
                probe.env, probe.src)
                .code == 0) {
            clang_modules = clang;
        }
    }

    std::vector<Test> tests = {
        {"local_module_by_name",
         [](Fixture &f) {
             // import database: database.cppm beside the script, which
             // imports utils (a chain). Sibling scripts, even broken ones,
             // are never compiled; nothing needs --modules or --source.
             f.file("database.cppm", "export module database;\nimport utils;\n"
                                     "export int db() { return utils() * 2; }"
                                     "\n");
             f.file(
                 "utils.cppm",
                 "export module utils;\nexport int utils() { return 21; }\n");
             f.file("broken.cpp", "this is not C++\n");
             f.file("other_script.cpp", "import missing_thing;\n");
             auto main =
                 f.file("teste.cpp", "import database;\n"
                                     "int main() { return db() == 42 ? 7 : 1; }"
                                     "\n");
             for (const auto &c : module_compilers()) {
                 auto r = f.script(c, {}, main, 7);
                 contains(r.err, "Module database: script directory");
                 contains(r.err, "Module utils: script directory");
                 excludes(r.err, "broken.cpp");
                 excludes(r.err, "other_script.cpp");
                 // The source-mode hit: no scan, no search.
                 auto hit = f.script(c, {}, main, 7);
                 contains(hit.err, "Binary cache: HIT");
                 excludes(hit.err, "Module database");
                 // An edit of a discovered interface is seen on the hit.
                 f.file("utils.cppm", "export module utils;\n"
                                      "export int utils() { return 20; }\n");
                 f.script(c, {}, main, 1);
                 f.file("utils.cppm", "export module utils;\n"
                                      "export int utils() { return 21; }\n");
             }
         }},

        {"partitions_and_extensions",
         [](Fixture &f) {
             f.file("shapes.ixx", "export module shapes;\n"
                                  "export import :circle;\nimport :detail;\n"
                                  "export int count() { return detail(); }\n");
             f.file("shapes-circle.mpp", "export module shapes:circle;\n"
                                         "export struct Circle { int r; };\n");
             f.file("shapes-detail.cppm", "module shapes:detail;\n"
                                          "int detail() { return 3; }\n");
             auto main = f.file("p.cpp", "import shapes;\n"
                                         "int main() { Circle c{4};\n"
                                         "  return count() + c.r; }\n");
             for (const auto &c : module_compilers()) {
                 auto r = f.script(c, {"--rebuild"}, main, 7);
                 contains(r.err, "Module shapes:circle");
                 contains(r.err, "Module shapes:detail");
             }
         }},

        {"names_confirmed_by_scanning",
         [](Fixture &f) {
             // A file named after the module must declare it: rejected
             // otherwise, with the declaration in the diagnostic.
             f.file("other.cppm", "export module something_else;\n");
             auto main = f.file("m.cpp", "import other;\nint main() {}\n");
             for (const auto &c : module_compilers()) {
                 auto r = f.script(c, {}, main, 2);
                 contains(r.err, "missing-provider: import other");
                 contains(r.err, "rejected (it declares module "
                                 "something_else)");
             }
             // A manifest maps a name to a file with another name; an
             // implementation unit is listed, never inferred from names.
             f.file("lib/data.modules.json",
                    R"({"version": 1, "revision": 1, "modules": [
  {"logical-name": "data.store", "source-path": "iface/store_interface.cppm",
   "is-interface": true,
   "local-arguments": {"definitions": [{"name": "STORE_BASE", "value": "5"}]}},
  {"logical-name": "data.store", "source-path": "impl/store_impl.cpp",
   "is-interface": false}]})");
             f.file("lib/iface/store_interface.cppm",
                    "export module data.store;\nexport int store();\n"
                    "export inline int base() { return STORE_BASE; }\n");
             f.file("lib/impl/store_impl.cpp",
                    "module data.store;\nint store() { return 2; }\n");
             // A .cpp named like the module beside it is not a unit.
             f.file("lib/data.store.cpp", "not C++ either\n");
             auto user = f.file("u.cpp", "import data.store;\n"
                                         "int main() { return base() + "
                                         "store(); }\n");
             for (const auto &c : module_compilers()) {
                 auto r = f.script(c, {"--module-path", "lib"}, user, 7);
                 contains(r.err, "(manifest data.modules.json)");
             }
         }},

        {"precedence_and_shadowing",
         [](Fixture &f) {
             auto iface = [](int v) {
                 return "export module pick;\nexport int pick() { return " +
                        std::to_string(v) + "; }\n";
             };
             f.file(f.root / "config-dir/pick.cppm", iface(5));
             f.file(f.root / "env-dir/pick.cppm", iface(4));
             f.file(f.root / "cli-dir/pick.cppm", iface(3));
             f.file(f.root / "data/cxx/modules/pick.cppm", iface(6));
             f.file(f.root / "config/cxx_execute/config.conf",
                    "module_paths = [\"" + (f.root / "config-dir").string() +
                        "\"]\n");
             auto main = f.file("s.cpp", "import pick;\n"
                                         "int main() { return pick(); }\n");
             const auto c = module_compilers().front();
             const Env env{{"CXX_MODULE_PATH", (f.root / "env-dir").string()}};
             f.script(c, {"--module-path", (f.root / "cli-dir").string()}, main,
                      3, env);
             f.script(c, {}, main, 4, env);
             f.script(c, {}, main, 5);
             f.script(c, {"--no-default-module-paths"}, main, 5);
             fs::remove(f.root / "config/cxx_execute/config.conf");
             auto r = f.script(c, {}, main, 6);
             contains(r.err, "module path (default)");
             f.script(c, {"--no-default-module-paths"}, main, 2);
             // A higher-precedence interface appearing later shadows the
             // one a source-mode hit was built with: the receipt records
             // the absent candidates.
             f.script(c, {}, main, 6);
             f.file("pick.cppm", iface(2));
             contains(f.script(c, {}, main, 2).err,
                      "Module pick: script directory");
             auto shadow =
                 f.cli({"--compiler", c, "modules", "find", "pick"}, 0);
             contains(shadow.out, "shadowed (lower precedence)");
         }},

        {"pkg_config_modules",
         [](Fixture &f) {
             for (const auto &c : module_compilers()) {
                 Fixture g;
                 auto pkg = module_package(
                     g, c,
                     g.root / ("prefix-" + fs::path(c).filename().string()));
                 const Env env{{"PKG_CONFIG_PATH", pkg.pc.string()}};
                 auto main = g.file("g.cpp", greet_script);
                 auto r = g.script(c, {}, main, 42, env);
                 contains(r.err, "Module greet.core: pkg-config cxxgreet");
                 contains(r.err, "Packages: cxxgreet 1.0");
                 // auto_link = off: a module needing a package not selected
                 // is refused; selected explicitly, it builds.
                 contains(
                     g.script(c, {"--auto-link=off", "--rebuild"}, main, 2, env)
                         .err,
                     "auto_link is off: pass --package=cxxgreet");
                 g.script(c, {"--auto-link=off", "--package=cxxgreet"}, main,
                          42, env);
                 // Relocated: the prefix moves, the .pc follows it.
                 fs::rename(pkg.prefix, g.root / "moved");
                 g.script(c, {}, main, 42,
                          {{"PKG_CONFIG_PATH",
                            (g.root / "moved/lib/pkgconfig").string()}});
                 // The module comes only from metadata: with the package
                 // invisible, nothing guesses it from the name (a source-mode
                 // hit does not look at packages: --rebuild builds).
                 contains(g.script(c, {"--rebuild"}, main, 2).err,
                          "missing-provider: import greet.core");
             }
         }},

        {"index_invalidation",
         [](Fixture &f) {
             const auto c = module_compilers().front();
             auto main = f.file("g.cpp", greet_script);
             const auto pc_dir = f.root / "pc";
             fs::create_directories(pc_dir);
             const Env env{{"PKG_CONFIG_PATH", pc_dir.string()}};
             // Not installed yet: missing. A provider appearing later is
             // found (the directory changed).
             f.script(c, {}, main, 2, env);
             module_package(f, c, f.root / "prefix");
             fs::copy_file(f.root / "prefix/lib/pkgconfig/cxxgreet.pc",
                           pc_dir / "cxxgreet.pc");
             auto pc = read(pc_dir / "cxxgreet.pc");
             auto fixed = pc;
             fixed.replace(fixed.find("${pcfiledir}/../.."),
                           std::string("${pcfiledir}/../..").size(),
                           (f.root / "prefix").string());
             write(pc_dir / "cxxgreet.pc", fixed);
             f.script(c, {}, main, 42, env);
             auto metrics =
                 f.script(c, {"--rebuild", "--metrics"}, main, 42, env);
             contains(metrics.err, "0 indexes built");
             // The .pc changes, the directory's mtime does not: the new
             // Cflags (GREET_BASE) are used.
             const auto dir_time = fs::last_write_time(pc_dir);
             auto changed = fixed;
             changed.replace(changed.find("GREET_BASE=40"), 13,
                             "GREET_BASE=50");
             write(pc_dir / "cxxgreet.pc", changed);
             fs::last_write_time(pc_dir, dir_time);
             // A source-mode hit does not read package metadata; a build
             // does, and its index sees the .pc changed.
             f.script(c, {}, main, 42, env);
             f.script(c, {"--rebuild"}, main, 52, env);
             // The interface edited: rebuilt, in source mode too (strict
             // revalidates installed inputs; source mode keeps the hit).
             write(f.root / "prefix/share/greet/modules/greet.core.cppm",
                   "module;\n#include <greet/greet.h>\nexport module "
                   "greet.core;\nexport using ::greet_value;\n"
                   "export inline int greet_base() { return GREET_BASE + 1; "
                   "}\n");
             f.script(c, {}, main, 52, env);
             f.script(c, {"--cache=strict"}, main, 53, env);
             // `modules refresh` clears the indexes.
             contains(
                 f.cli({"--compiler", c, "modules", "refresh"}, 0, env).out,
                 "module indexes cleared");
         }},

        {"transitive_package_modules",
         [](Fixture &f) {
             // greet.extra (package cxxgreet-extra) imports greet.core
             // (package cxxgreet): both found, both packages linked.
             for (const auto &c : module_compilers()) {
                 Fixture g;
                 auto pkg = module_package(g, c, g.root / "prefix");
                 g.file(g.root / "prefix/share/greet/extra/greet.extra.cppm",
                        "export module greet.extra;\nexport import "
                        "greet.core;\n"
                        "export inline int extra() { return greet_base() + "
                        "greet_value() + 1; }\n");
                 write(pkg.pc / "cxxgreet-extra.pc",
                       "prefix=${pcfiledir}/../..\n"
                       "cxx_modules=greet.extra\n"
                       "cxx_module_greet_extra=${prefix}/share/greet/extra/"
                       "greet.extra.cppm\n\n"
                       "Name: cxxgreet-extra\nDescription: t\nVersion: 1\n"
                       "Requires: cxxgreet\n");
                 auto main = g.file("x.cpp", "import greet.extra;\n"
                                             "int main() { return extra(); }"
                                             "\n");
                 auto r = g.script(c, {}, main, 43,
                                   {{"PKG_CONFIG_PATH", pkg.pc.string()}});
                 contains(r.err, "Module greet.extra: pkg-config "
                                 "cxxgreet-extra");
                 contains(r.err, "Module greet.core: pkg-config cxxgreet");
             }
         }},

        {"ambiguity_duplicates_and_cycles",
         [](Fixture &f) {
             const auto c = module_compilers().front();
             // Two packages, two interfaces for one module: an error
             // listing both, decided by an explicit --package.
             auto a = module_package(f, c, f.root / "pa");
             auto b = module_package(f, c, f.root / "pb", "GREET_BASE=30");
             fs::rename(b.pc / "cxxgreet.pc", b.pc / "othergreet.pc");
             auto text = read(b.pc / "othergreet.pc");
             text.replace(text.find("Name: cxxgreet"), 14, "Name: othergreet");
             write(b.pc / "othergreet.pc", text);
             const Env env{
                 {"PKG_CONFIG_PATH", a.pc.string() + ":" + b.pc.string()}};
             auto main = f.file("g.cpp", greet_script);
             auto r = f.script(c, {}, main, 2, env);
             contains(r.err, "ambiguous: several installed packages provide "
                             "greet.core");
             f.script(c, {"--package=othergreet"}, main, 32, env);
             f.script(c, {"--package=cxxgreet"}, main, 42, env);
             // A cycle through discovered interfaces.
             f.file("ca.cppm", "export module ca;\nimport cb;\n");
             f.file("cb.cppm", "export module cb;\nimport ca;\n");
             auto cyc = f.file("cyc.cpp", "import ca;\nint main() {}\n");
             contains(f.script(c, {}, cyc, 2).err, "cycle");
             // A module both given with --source and found beside the
             // script: the explicit unit provides it, no duplicate.
             f.file("dup.cppm", "export module dup;\n"
                                "export int dup() { return 9; }\n");
             auto copy = f.file("elsewhere/dup.cppm",
                                "export module dup;\n"
                                "export int dup() { return 8; }\n");
             auto d = f.file("d.cpp", "import dup;\n"
                                      "int main() { return dup(); }\n");
             f.script(c, {"--source", copy.string()}, d, 8);
         }},

        {"prebuilt_interfaces",
         [](Fixture &f) {
             // An interface with no source anywhere, prebuilt by this
             // compiler: forwarded natively. Another compiler's (or a
             // corrupt) BMI is rejected with the compiler's reason.
             if (clang_modules.empty()) {
                 throw Skip("Clang with clang-scan-deps required");
             }
             const auto c = clang_modules;
             auto pre = f.root / "pre";
             fs::create_directories(pre);
             f.file(f.root / "answer-src/a.cppm",
                    "export module answer;\n"
                    "export inline int answer() { return 7; }\n");
             checked({c, "-std=c++23", "--precompile",
                      (f.root / "answer-src/a.cppm").string(), "-o",
                      (pre / "answer.pcm").string()},
                     f.env);
             auto main = f.file("use.cpp", "import answer;\n"
                                           "int main() { return answer(); }\n");
             auto r = f.script(c, {"--module-path", pre.string()}, main, 7);
             contains(r.err, "prebuilt interface in module path (cli)");
             write(pre / "answer.pcm", "garbage");
             auto bad = f.script(c, {"--module-path", pre.string()}, main, 2);
             contains(bad.err, "this compiler cannot import it");
             if (!gcc_modules.empty()) {
                 // GCC does not read Clang's .pcm (nor looks for one).
                 contains(f.script(gcc_modules, {"--module-path", pre.string()},
                                   main, 2)
                              .err,
                          "missing-provider: import answer");
             }
         }},

        {"opt_outs",
         [](Fixture &f) {
             const auto c = module_compilers().front();
             f.file("local.cppm", "export module local;\n"
                                  "export int local() { return 3; }\n");
             auto main = f.file("o.cpp", "import local;\n"
                                         "int main() { return local(); }\n");
             // Off: the plain build, which the compiler rejects.
             auto off = f.script(c, {"--no-modules"}, main, 1);
             excludes(off.err, "Module local");
             f.script(c, {"--no-dependency-tracking"}, main, 1);
             f.script(c, {"--modules"}, main, 3);
         }},

        {"cross_script_reuse_and_concurrency",
         [](Fixture &f) {
             const auto c = module_compilers().front();
             auto pkg = module_package(f, c, f.root / "prefix");
             const Env env{{"PKG_CONFIG_PATH", pkg.pc.string()}};
             auto one = f.file("one/a.cpp", greet_script);
             auto two = f.file("two/b.cpp", greet_script);
             contains(f.script(c, {}, one, 42, env).err,
                      "Building module " +
                          (pkg.prefix / "share/greet/modules/greet.core.cppm")
                              .string());
             // Another script, another directory: the installed interface
             // is reused (no script path in its identity).
             auto r = f.script(c, {}, two, 42, env);
             excludes(r.err, "Building module");
             // Parallel first runs of new scripts share one build.
             std::vector<std::future<Result>> runs;
             for (int i = 0; i < 4; ++i) {
                 auto s =
                     f.file("par" + std::to_string(i) + "/s.cpp", greet_script);
                 runs.push_back(std::async(std::launch::async, [&f, c, s, env] {
                     auto e = f.env;
                     for (auto &[k, v] : env) {
                         e[k] = v;
                     }
                     return run({exe, "--compiler", c, "--no-pch", s.string()},
                                e, f.src);
                 }));
             }
             for (auto &r2 : runs) {
                 auto done = r2.get();
                 require(done.code == 42, "parallel run: " + done.err);
             }
         }},

        {"modules_command",
         [](Fixture &f) {
             const auto c = module_compilers().front();
             auto pkg = module_package(f, c, f.root / "prefix");
             const Env env{{"PKG_CONFIG_PATH", pkg.pc.string()}};
             auto paths = f.cli({"--compiler", c, "modules", "paths"}, 0, env);
             contains(paths.out, "Module search path (in precedence order):");
             contains(paths.out, (f.root / "data/cxx/modules").string());
             auto caps =
                 f.cli({"--compiler", c, "modules", "capabilities"}, 0, env);
             contains(caps.out, "explicit_module_mapping: yes");
             auto found = f.cli({"--compiler", c, "--format=json", "modules",
                                 "find", "greet.core"},
                                0, env);
             contains(found.out, "\"origin\":\"pkg-config\"");
             contains(found.out, "\"packages\":[\"cxxgreet\"]");
             contains(found.out, "-lgreet");
             auto absent = f.cli(
                 {"--compiler", c, "modules", "find", "nothing.here"}, 1, env);
             contains(absent.out, "nothing.here: not found");
             auto list = f.cli({"--compiler", c, "modules", "list"}, 0, env);
             contains(list.out, "greet.core");
         }},
    };

    int failures = 0, skips = 0, ran = 0;
    for (auto &[name, test] : tests) {
        if (!filter.empty() && name.find(filter) == std::string::npos) {
            continue;
        }
        ++ran;
        std::cout << name << " ... " << std::flush;
        try {
            Fixture f;
            test(f);
            std::cout << "PASS\n";
        } catch (const Skip &s) {
            ++skips;
            std::cout << "SKIP (" << s.what() << ")\n";
        } catch (const std::exception &e) {
            ++failures;
            std::cout << "FAIL: " << e.what() << "\n";
        }
    }
    std::cout << ran << " cases, " << failures << " failures, " << skips
              << " skips\n";
    return failures == 0 ? 0 : 1;
}
