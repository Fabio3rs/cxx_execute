#!/usr/bin/env -S cxx_execute
// Integration tests for `cxx_execute scan` and `cxx_execute packages`:
// real preprocessors and scanners, deterministic local packages (a private
// pkg-config path and a private dpkg database through DPKG_ADMINDIR), and
// the libraries installed on this machine (SKIP with the reason if absent).
#include <algorithm>

#include "../tools/script_support.hpp"

using namespace script;

struct Skip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string exe;
Args compilers;          // g++ and clang++ found in PATH
std::string gcc_modules; // a GCC with P1689 support (14+), if any
std::string clang_compiler;
bool clang_scanning = false; // a matching clang-scan-deps exists

struct Fixture {
    Temp temp;
    fs::path root = temp.path, src = root / "src";
    Env env = isolated(root);

    Fixture() { fs::create_directories(src); }

    fs::path file(const std::string &name, const std::string &text) const {
        auto p = src / name;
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
        require(r.code == code, "Expected exit " + std::to_string(code) +
                                    ", got " + std::to_string(r.code) +
                                    "\nstdout:\n" + r.out + "\nstderr:\n" +
                                    r.err);
        return r;
    }

    Result scan(const std::string &compiler, Args args, int code,
                Env overrides = {}) {
        Args cmd{"scan", "--compiler", compiler};
        cmd.insert(cmd.end(), args.begin(), args.end());
        return cli(cmd, code, std::move(overrides));
    }
};

using Test = std::pair<std::string, std::function<void(Fixture &)>>;

std::string q(const std::string &s) { return Json::quote(s); }

void append(Args &to, const Args &from) {
    to.insert(to.end(), from.begin(), from.end());
}

// A file entry of the JSON output with its role.
std::string entry(const fs::path &p, const std::string &role) {
    return "{\"path\":" + q(p.string()) + ",\"role\":" + q(role);
}

std::size_t position(const std::string &s, const std::string &part) {
    auto at = s.find(part);
    require(at != std::string::npos, "Missing: " + part + "\nin:\n" + s);
    return at;
}

// ---------------------------------------------------------------------------
// Deterministic packages: libraries built here, .pc files on a private
// PKG_CONFIG_PATH, and a private dpkg database naming their files.
struct Packages {
    fs::path prefix, pc, admin;
    Env env;

    struct Package {
        std::string name;
        Args files; // absolute paths
    };

    explicit Packages(Fixture &f)
        : prefix(f.root / "prefix"), pc(prefix / "lib/pkgconfig"),
          admin(f.root / "dpkg") {
        fs::create_directories(pc);
        fs::create_directories(admin / "info");
        write(admin / "status", "");
        env["PKG_CONFIG_PATH"] = pc.string();
        env["DPKG_ADMINDIR"] = admin.string();
    }

    fs::path header(const std::string &relative, const std::string &text) {
        auto p = prefix / relative;
        fs::create_directories(p.parent_path());
        write(p, text);
        return p;
    }

    fs::path module(const std::string &name, const std::string &body) {
        auto p = pc / (name + ".pc");
        write(p, "prefix=" + prefix.string() +
                     "\nincludedir=${prefix}/include\nlibdir=${prefix}/lib\n"
                     "Name: " +
                     name + "\nDescription: test\nVersion: 1.2.3\n" + body);
        return p;
    }

    // Like dpkg: the list is replaced and the status file rewritten.
    void owns(const std::string &package, const Args &files) {
        std::string list;
        for (const auto &f : files) {
            list += f + "\n";
        }
        auto path = admin / "info" / (package + ".list");
        write(path.string() + "-new", list);
        fs::rename(path.string() + "-new", path);
        write(admin / "status", "Package: " + package + "\n" +
                                    std::to_string(++operations) + "\n");
    }
    unsigned operations = 0;

    void library(const std::string &compiler, const std::string &name,
                 const std::string &code, bool shared, Args flags = {}) {
        auto source = prefix / ("build/" + name + ".cpp");
        fs::create_directories(source.parent_path());
        write(source, code);
        auto object = prefix / ("build/" + name + ".o");
        Args compile{compiler, "-fPIC"};
        compile.insert(compile.end(), flags.begin(), flags.end());
        compile.insert(compile.end(),
                       {"-c", source.string(), "-o", object.string()});
        checked(compile);
        if (shared) {
            checked({compiler, "-shared", object.string(), "-o",
                     (prefix / ("lib/lib" + name + ".so")).string()});
        } else {
            checked({"ar", "rcs", (prefix / ("lib/lib" + name + ".a")).string(),
                     object.string()});
        }
    }
};

// cxxfoo (static archive) calls into cxxbar (shared, with an rpath): the
// dependency is only in Requires.private, so only static metadata links.
Packages local_packages(Fixture &f, const std::string &compiler) {
    Packages p(f);
    auto foo = p.header("include/foo-1.0/foo/foo.h",
                        "#pragma once\nint foo_value();\n");
    auto bar = p.header("include/bar/bar.h", "#pragma once\nint bar();\n");
    p.library(compiler, "cxxbar", "int bar(){return 40;}\n", true);
    p.library(compiler, "cxxfoo",
              "int bar();\nint foo_value(){return bar()+CXXFOO_EXTRA;}\n"
              "#ifndef CXXFOO_EXTRA\n#error\n#endif\n",
              false, {"-DCXXFOO_EXTRA=2"});
    auto bar_pc =
        p.module("cxxbar", "Cflags: -I${includedir}/bar -pthread\n"
                           "Libs: -L${libdir} -Wl,-rpath,${libdir} -lcxxbar "
                           "-pthread\n");
    auto foo_pc = p.module(
        "cxxfoo", "Requires.private: cxxbar\nCflags: -I${includedir}/foo-1.0 "
                  "-DCXXFOO_EXTRA=2 -pthread\nLibs: -L${libdir} -lcxxfoo\n"
                  "Libs.private: -lm\n");
    p.owns("libcxxfoo-dev", {foo.string(), foo_pc.string()});
    p.owns("libcxxbar-dev", {bar.string(), bar_pc.string()});
    return p;
}

Args as_options(const std::string &option, const Args &flags) {
    Args out;
    for (const auto &flag : flags) {
        out.push_back(option + "=" + flag);
    }
    return out;
}

// The flags of a "packages resolve" text report.
Args report_flags(const std::string &report, const std::string &label) {
    auto at = report.find("  " + label + ": ");
    if (at == std::string::npos) {
        return {};
    }
    auto start = at + label.size() + 4;
    auto line = report.substr(start, report.find('\n', start) - start);
    return split(line, ' ');
}

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "Usage: scan_integration.cpp <cxx_execute>\n";
        return 2;
    }
    exe = fs::absolute(argv[1]);
    for (const auto *name : {"g++", "clang++"}) {
        if (auto c = which(name); !c.empty()) {
            compilers.push_back(c);
        }
    }
    for (const auto *name : {"g++-16", "g++-15", "g++-14", "g++"}) {
        auto c = which(name);
        if (!c.empty() && run({c, "-fmodules-ts", "-fdeps-format=p1689r5", "-E",
                               "-x", "c++", "/dev/null", "-o", "/dev/null",
                               "-fdeps-file=/dev/null", "-fdeps-target=x",
                               "-MD", "-MF", "/dev/null"})
                                  .code == 0) {
            gcc_modules = c;
            break;
        }
    }
    clang_compiler = which("clang++");
    if (compilers.empty()) {
        std::cerr << "GCC or Clang required\n";
        return 1;
    }
    // Module cases need a clang-scan-deps from the same LLVM release as
    // clang++ (in CI: clang-tools-<n>). Without one, Clang is left out of
    // them, unless scanners are required.
    const bool require_scanners =
        environment()["CXX_EXECUTE_REQUIRE_SCANNERS"] == "1";
    if (!clang_compiler.empty()) {
        Fixture probe;
        auto plain = probe.file("plain.cpp", "int main(){}\n");
        Args cmd{exe, "scan", "--compiler", clang_compiler, "--backend=clang",
                 plain.string()};
        clang_scanning = run(cmd, probe.env, probe.src).code == 0;
        if (!clang_scanning) {
            std::cerr << "no clang-scan-deps matching " << clang_compiler
                      << "\n";
            if (require_scanners) {
                return 1;
            }
        }
    }
    if (require_scanners && gcc_modules.empty()) {
        std::cerr << "no GCC with P1689 scanning (14 or later)\n";
        return 1;
    }

    auto module_compilers = [] {
        Args out;
        if (!gcc_modules.empty()) {
            out.push_back(gcc_modules);
        }
        if (clang_scanning) {
            out.push_back(clang_compiler);
        }
        if (out.empty()) {
            throw Skip("no GCC 14+ and no Clang for P1689 scanning");
        }
        return out;
    };

    std::vector<Test> tests = {
        {"traditional_includes",
         [](Fixture &f) {
             auto local = f.file("local.hpp", "#include \"transitive.hpp\"\n");
             auto transitive = f.file("transitive.hpp", "int t();\n");
             auto macro = f.file("macro_hdr.hpp", "\n");
             auto feature = f.file("feature.hpp", "\n");
             auto disabled = f.file("disabled.hpp", "\n");
             auto first = f.file("inc/nx.hpp", "#include_next <nx.hpp>\n");
             auto next = f.file("inc2/nx.hpp", "\n");
             auto spaced = f.file("dir with space/spaced #1.hpp", "\n");
             auto forced = f.file("forced.hpp", "\n");
             auto macros = f.file("macros.hpp", "#define FROM_IMACROS 1\n");
             auto main = f.file("main.cpp", R"(#include <vector>
#include "local.hpp"
#define HDR "macro_hdr.hpp"
#include HDR
#ifdef ENABLE_FEATURE
#include "feature.hpp"
#else
#include "disabled.hpp"
#endif
#include <nx.hpp>
#include "dir with space/spaced #1.hpp"
#include "gen/generated.hpp"
int main(){}
)");
             for (auto &c : compilers) {
                 auto r = f.scan(
                     c,
                     {"--format=json", "--cppflag=-Iinc", "--cppflag=-Iinc2",
                      "--cppflag=-DENABLE_FEATURE", "--cppflag=-include",
                      "--cppflag=" + forced.string(), "--cppflag=-imacros",
                      "--cppflag=" + macros.string(), main},
                     1);
                 contains(r.out, entry(main, "source"));
                 for (auto &p : {local, transitive, macro, feature, first, next,
                                 spaced}) {
                     contains(r.out, entry(p, "local-header"));
                 }
                 contains(r.out, entry(forced, "forced-include"));
                 contains(r.out, entry(macros, "macro-file"));
                 contains(r.out, "\"role\":\"system-header\"");
                 excludes(r.out, disabled.string());
                 // -MG reports the unresolved include, which is not a file.
                 contains(r.out, "\"missing\":[{\"spelling\":"
                                 "\"gen/generated.hpp\"");
                 excludes(r.out, "\"path\":" + q((f.src / "gen").string()));
                 contains(r.out, "\"status\":\"partial\"");
                 contains(r.out, "\"kind\":\"unresolved-dependency\"");
             }
         }},

        {"complete_scan_cache_and_invalidation",
         [](Fixture &f) {
             auto header = f.file("dep.hpp", "#include \"leaf.hpp\"\n");
             auto leaf = f.file("leaf.hpp", "int leaf();\n");
             f.file("inc2/shadow.hpp", "\n");
             auto main = f.file(
                 "main.cpp",
                 "#include \"dep.hpp\"\n#include <shadow.hpp>\nint main(){}\n");
             for (auto &c : compilers) {
                 fs::remove_all(f.root / "cache");
                 fs::remove(f.src / "inc/shadow.hpp");
                 fs::remove(f.src / "extra.hpp");
                 write(leaf, "int leaf();\n");
                 Args args{"--cppflag=-Iinc", "--cppflag=-Iinc2", main};
                 fs::create_directories(f.src / "inc");

                 auto cold = f.scan(c, args, 0);
                 contains(cold.out, "status: complete\n");
                 contains(cold.out, header.string());
                 contains(cold.out, leaf.string());
                 auto hit = f.scan(c, args, 0);
                 contains(hit.out, "status: complete (cached)");

                 // A transitive header changes what it includes.
                 auto extra = f.file("extra.hpp", "\n");
                 write(leaf, "#include \"extra.hpp\"\nint leaf();\n");
                 auto changed = f.scan(c, args, 0);
                 excludes(changed.out, "(cached)");
                 contains(changed.out, extra.string());

                 // A new file earlier in the search path shadows the old one.
                 contains(f.scan(c, args, 0).out, "(cached)");
                 auto shadow = f.file("inc/shadow.hpp", "\n");
                 auto shadowed = f.scan(c, args, 0);
                 excludes(shadowed.out, "(cached)");
                 contains(shadowed.out, shadow.string());
                 excludes(shadowed.out, (f.src / "inc2/shadow.hpp").string());

                 // Different flags are a different identity.
                 excludes(f.scan(c,
                                 {"--cppflag=-DX", "--cppflag=-Iinc",
                                  "--cppflag=-Iinc2", main},
                                 0)
                              .out,
                          "(cached)");
                 // Incomplete scans are never stored.
                 auto partial = f.file("partial.cpp", "#include \"nope.h\"\n");
                 f.scan(c, {partial}, 1);
                 excludes(f.scan(c, {partial}, 1).out, "(cached)");
                 // --no-scan-cache neither reads nor writes.
                 excludes(f.scan(c,
                                 {"--no-scan-cache", "--cppflag=-Iinc",
                                  "--cppflag=-Iinc2", main},
                                 0)
                              .out,
                          "(cached)");
             }
         }},

        {"input_changed_while_scanning",
         [](Fixture &f) {
             // A native wrapper runs the real preprocessor and then rewrites
             // a header it read, before the launcher records the inputs:
             // the scan saw a.hpp while the file now names b.hpp.
             auto dep = f.file("dep.hpp", "#include \"a.hpp\"\n");
             f.file("a.hpp", "\n");
             auto b = f.file("b.hpp", "\n");
             auto main = f.file("main.cpp", "#include \"dep.hpp\"\nint main(){}\n");
             for (std::size_t i = 0; i < compilers.size(); ++i) {
                 const auto &c = compilers[i];
                 write(dep, "#include \"a.hpp\"\n");
                 auto done = f.root / ("rewritten-" + std::to_string(i));
                 // Two levels below the root: the wrapper's installation
                 // prefix (system headers) must not contain the sources.
                 auto wrapper =
                     f.root / ("tool-" + std::to_string(i)) / "bin" / "cxx";
                 fs::create_directories(wrapper.parent_path());
                 auto source = f.root / "wrapper.cpp";
                 write(source,
                       "#include <cstring>\n#include <fstream>\n"
                       "#include <sys/wait.h>\n#include <unistd.h>\n"
                       "int main(int argc, char **argv) {\n"
                       "  bool scan = false;\n"
                       "  for (int i = 1; i < argc; ++i)\n"
                       "    scan |= std::strcmp(argv[i], \"-MG\") == 0;\n"
                       "  argv[0] = const_cast<char *>(" +
                           q(c) +
                           ");\n"
                           "  if (!scan || access(" +
                           q(done.string()) +
                           ", F_OK) == 0) { execv(argv[0], argv); return 127; }\n"
                           "  pid_t pid = fork();\n"
                           "  if (pid == 0) { execv(argv[0], argv); _exit(127); }\n"
                           "  int status = 0;\n"
                           "  waitpid(pid, &status, 0);\n"
                           "  std::ofstream(" +
                           q(dep.string()) +
                           ") << \"#include \\\"b.hpp\\\"\\n\";\n"
                           "  std::ofstream(" +
                           q(done.string()) +
                           ") << 1;\n"
                           "  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;\n"
                           "}\n");
                 checked({compilers[0], source.string(), "-o", wrapper.string()});
                 auto first = f.scan(wrapper, {"--format=json", main}, 1);
                 require(fs::exists(done), "wrapper did not rewrite");
                 contains(first.out, "input changed while scanning");
                 contains(first.out, "\"status\":\"inconclusive\"");
                 // Not stored: the next scan sees the current header.
                 auto second = f.scan(wrapper, {"--format=json", main}, 0);
                 excludes(second.out, "\"cached\":true");
                 contains(second.out, entry(b, "local-header"));
                 contains(f.scan(wrapper, {main}, 0).out, "(cached)");
             }
         }},

        {"volatile_constructs_are_inconclusive",
         [](Fixture &f) {
             auto main = f.file("main.cpp", "#if __has_include(\"opt.hpp\")\n"
                                            "#include \"opt.hpp\"\n#endif\n"
                                            "int main(){}\n");
             for (auto &c : compilers) {
                 auto r = f.scan(c, {main}, 1);
                 contains(r.out, "status: inconclusive");
                 contains(r.out, "opaque or volatile");
                 // Inconclusive results are not stored either.
                 excludes(f.scan(c, {main}, 1).out, "(cached)");
             }
         }},

        {"pch_and_embed",
         [](Fixture &f) {
             auto prefix = f.file("prefix.hpp", "#include <string>\n");
             auto main = f.file("main.cpp", "int main(){}\n");
             for (auto &c : compilers) {
                 auto r =
                     f.scan(c, {"--format=json", "--pch", prefix, main}, 0);
                 contains(r.out, "{\"path\":" + q(prefix.string()) +
                                     ",\"role\":\"pch\",\"evidence\":"
                                     "\"inferred\"}");
                 contains(r.out, entry(prefix, "forced-include"));
                 auto d =
                     f.scan(c, {"--format=json", "--pch-default", main}, 0);
                 contains(d.out, "\"role\":\"pch\"");
             }
             if (clang_compiler.empty()) {
                 throw Skip("#embed: no Clang");
             }
             auto data = f.file("data.bin", "abc");
             auto embed = f.file("embed.cpp",
                                 "const char d[] = {\n#embed \"data.bin\"\n};\n"
                                 "int main(){return sizeof d;}\n");
             // The embedded resource is observed; #embed itself keeps the
             // launcher's conservative policy (its parameters can make the
             // result depend on more than the file).
             auto r = f.scan(
                 clang_compiler,
                 {"--format=json", "--cxxflag=-Wno-c23-extensions", embed}, 1);
             contains(r.out, entry(data, "local-header"));
             contains(r.out, "\"status\":\"inconclusive\"");
         }},

        {"gcc_pragma_once_identical_copies",
         [](Fixture &f) {
             auto a = f.file("a/h.hpp", "#pragma once\nint x();\n");
             auto b = f.file("b/h.hpp", "#pragma once\nint x();\n");
             fs::last_write_time(b, fs::last_write_time(a));
             auto main = f.file("main.cpp", "#include \"a/h.hpp\"\n"
                                            "#include \"b/h.hpp\"\n"
                                            "int main(){}\n");
             bool any = false;
             for (auto &c : compilers) {
                 auto r = f.scan(c, {main}, 0);
                 contains(r.out, a.string());
                 if (r.out.find("scan-deps") != std::string::npos ||
                     c.find("clang") != std::string::npos) {
                     contains(r.out, b.string()); // Clang reads both
                 } else {
                     // GCC skips the identical copy; the scan says so.
                     excludes(r.out, b.string());
                     contains(r.out, "GCC skips a #pragma once header");
                     any = true;
                 }
             }
             if (!any) {
                 throw Skip("GCC not available");
             }
         }},

        {"modules_order_and_partitions",
         [&](Fixture &f) {
             auto dep = f.file("dep.cppm",
                               "export module dep;\nexport int dep(){return "
                               "2;}\n");
             auto part = f.file("part.cppm", "export module app:part;\nexport "
                                             "int part(){return 1;}\n");
             auto app =
                 f.file("app.cppm", "export module app;\nexport import :part;\n"
                                    "import dep;\nexport int app(){return "
                                    "part()+dep();}\n");
             auto main =
                 f.file("main.cpp", "#include \"local.hpp\"\nimport "
                                    "app;\nint main(){return app();}\n");
             auto local = f.file("local.hpp", "\n");
             for (auto &c : module_compilers()) {
                 // Units in an order unrelated to the dependencies.
                 auto r = f.scan(c, {"--format=json", main, app, part, dep}, 0);
                 contains(r.out, "\"status\":\"complete\"");
                 contains(r.out, "{\"name\":\"app:part\",\"kind\":"
                                 "\"partition\",\"interface\":true");
                 contains(r.out, "{\"name\":\"dep\",\"kind\":\"named\","
                                 "\"interface\":false");
                 contains(r.out, entry(local, "local-header"));
                 auto order = r.out.substr(position(r.out, "\"module-order\""));
                 require(position(order, q(dep.string())) <
                                 position(order, q(app.string())) &&
                             position(order, q(part.string())) <
                                 position(order, q(app.string())) &&
                             position(order, q(app.string())) <
                                 position(order, q(main.string())),
                         "module order: " + order);
                 contains(r.out, "\"problems\":[]");
                 contains(
                     f.scan(c, {"--format=dot", main, app, part, dep}, 0).out,
                     "\"module:app\"");
                 if (c == clang_compiler) {
                     // Several Clang units: one compilation-database run,
                     // which also names each import's provider.
                     contains(r.out, "(compilation database)");
                     contains(r.out, "{\"name\":\"app\",\"kind\":\"named\","
                                     "\"interface\":false,\"source-path\":" +
                                         q(app.string()));
                     // A unit that fails sends all units to separate
                     // scans: the others are still complete.
                     auto broken = f.file("broken.cppm",
                                          "export module broken;\n#include "
                                          "\"absent.hpp\"\n");
                     auto mixed = f.scan(c,
                                         {"--format=json", "--no-scan-cache",
                                          main, app, part, dep, broken},
                                         1);
                     excludes(mixed.out, "(compilation database)");
                     contains(mixed.out, "\"spelling\":\"absent.hpp\"");
                     require(mixed.out.find("\"status\":\"complete\"") !=
                                 std::string::npos,
                             mixed.out);
                     fs::remove(broken);
                 }
                 // A PCH prefix cannot precede a module declaration: module
                 // units are scanned without it, importers with it.
                 auto prefix = f.file("prefix.hpp", "#include <vector>\n");
                 auto pch = f.scan(c,
                                   {"--format=json", "--no-scan-cache", "--pch",
                                    prefix, main, app, part, dep},
                                   0);
                 contains(pch.out,
                          "the PCH prefix is not applied to module units");
                 contains(pch.out, "{\"path\":" + q(prefix.string()) +
                                       ",\"role\":\"pch\"");
                 // The standard library module has no provider here.
                 auto std_user =
                     f.file("std_user.cpp", "import std;\nint main(){}\n");
                 contains(f.scan(c, {std_user}, 1).out,
                          "the standard library module must be built");
                 fs::remove(std_user);
                 // Requested explicitly, the conventional backend cannot
                 // see modules and says so.
                 contains(f.scan(c, {"--backend=legacy", app}, 1).out,
                          "status: inconclusive");
             }
         }},

        {"module_problems",
         [&](Fixture &f) {
             auto user = f.file("user.cpp", "import absent;\nimport dup;\nint "
                                            "main(){}\n");
             auto d1 = f.file("d1.cppm", "export module dup;\n");
             auto d2 = f.file("d2.cppm", "export module dup;\n");
             auto a = f.file("a.cppm", "export module a;\nimport b;\n");
             auto b = f.file("b.cppm", "export module b;\nimport a;\n");
             auto other =
                 f.file("other.cppm", "export module other;\nimport b:p;\n");
             auto bp = f.file("bp.cppm", "export module b:p;\n");
             for (auto &c : module_compilers()) {
                 auto r = f.scan(c, {"--format=json", user, d1, d2}, 1);
                 contains(r.out, "\"kind\":\"missing-provider\"");
                 contains(r.out, "absent");
                 contains(r.out, "\"kind\":\"duplicate-provider\"");
                 auto cycle = f.scan(c, {"--format=json", a, b}, 1);
                 contains(cycle.out, "\"kind\":\"module-cycle\"");
                 contains(cycle.out, "\"module-order\":[]");
                 // A partition of another module: GCC reports the import
                 // as "b:p"; clang-scan-deps reduces the ill-formed import
                 // to "b". Either way the graph rejects it.
                 auto mismatch = f.scan(c, {"--format=json", other, bp}, 1);
                 contains(mismatch.out,
                          c == clang_compiler
                              ? "\"kind\":\"missing-provider\""
                              : "\"kind\":\"partition-mismatch\"");
             }
         }},

        {"backend_selection",
         [&](Fixture &f) {
             auto plain = f.file("plain.cpp", "int main(){}\n");
             for (auto &c : compilers) {
                 contains(f.scan(c, {plain}, 0).out, "backend: legacy");
             }
             if (clang_scanning) {
                 contains(
                     f.scan(clang_compiler, {"--backend=clang", plain}, 0).out,
                     "backend: clang-scan-deps");
             }
             if (!gcc_modules.empty()) {
                 contains(f.scan(gcc_modules, {"--backend=gcc", plain}, 0).out,
                          "backend: gcc-p1689");
                 // -fmodules-ts defines __cpp_modules: said when tested.
                 auto probe = f.file("probe.cpp", "#ifdef __cpp_modules\n"
                                                  "#endif\nint main(){}\n");
                 contains(f.scan(gcc_modules, {"--backend=gcc", probe}, 0).out,
                          "which defines __cpp_modules");
             }
             // A backend the compiler cannot provide is refused, not faked.
             if (!clang_compiler.empty() && !gcc_modules.empty()) {
                 auto r = f.scan(gcc_modules, {"--backend=clang", plain}, 1);
                 contains(r.out + r.err, "unsupported");
             }
             // The automatic selection sees through leading comments, and
             // an import in an included header sends the unit to a module
             // backend instead of a complete legacy scan.
             auto commented = f.file("commented.cpp",
                                     "/* note */ import dep;\nint main(){}\n");
             auto dep = f.file("dep.cppm", "export module dep;\n");
             auto importing = f.file("importing.hpp", "import dep;\n");
             auto via_header = f.file("via_header.cpp",
                                      "#include \"importing.hpp\"\n"
                                      "int main(){}\n");
             for (auto &c : module_compilers()) {
                 auto direct = f.scan(c, {"--format=json", commented, dep}, 0);
                 excludes(direct.out, "\"backend\":\"legacy\"");
                 contains(direct.out, "{\"name\":\"dep\",\"kind\":\"named\"");
                 auto r = f.scan(c, {"--format=json", via_header, dep}, 0);
                 contains(r.out, "an included header imports modules");
                 contains(r.out, "{\"name\":\"dep\",\"kind\":\"named\"");
                 contains(r.out, "\"problems\":[]");
                 contains(f.scan(c, {"--backend=legacy", via_header}, 1).out,
                          "status: inconclusive");
             }
             f.cli({"scan", "--backend=bogus", plain}, 2);
             f.cli({"scan", "--format=yaml", plain}, 2);
             f.cli({"scan"}, 2);
         }},

        {"commands_never_run_the_program",
         [](Fixture &f) {
             auto marker = f.root / "ran";
             auto main = f.file(
                 "main.cpp", "#include <fstream>\nint main(){std::ofstream(" +
                                 q(marker.string()) + ")<<1;}\n");
             for (auto &c : compilers) {
                 f.scan(c, {main}, 0);
                 f.scan(c, {"--resolve", main}, 0);
             }
             f.cli({"packages", "find", "nonexistent/nope.h"}, 1);
             require(!fs::exists(marker), "scan ran the program");
             require(!fs::exists(f.src / ".cxxexecute"),
                     "scan created a workspace store");

             // A script named like a subcommand still runs after "--".
             auto named = f.file("scan", "#include <cstdio>\nint main(int "
                                         "c,char**v){std::puts(v[1]);}\n");
             auto r = f.cli({"--compiler", compilers[0], "--no-pch", "--",
                             named.string(), "ok"},
                            0);
             require(r.out == "ok\n", r.out);
             auto pkg = f.file("packages", "int main(){return 3;}\n");
             f.cli({"--compiler", compilers[0], "--no-pch", "--", "packages"},
                   3);
             (void)pkg;
             // Scan-only options are refused for a program run.
             f.cli({"--resolve", main.string()}, 2);
         }},

        {"local_packages_static_and_dynamic",
         [](Fixture &f) {
             auto &c = compilers[0];
             auto p = local_packages(f, c);
             auto dynamic = f.cli({"packages", "resolve", "cxxfoo"}, 0, p.env);
             contains(dynamic.out, "module: cxxfoo 1.2.3");
             auto cflags = report_flags(dynamic.out, "cflags");
             // pkg-config's order is kept as reported (Cflags of
             // Requires.private modules are always included; pkg-config
             // merges the repeated -pthread itself).
             require(cflags ==
                         Args{"-I" + (p.prefix / "include/foo-1.0").string(),
                              "-DCXXFOO_EXTRA=2",
                              "-I" + (p.prefix / "include/bar").string(),
                              "-pthread"},
                     dynamic.out);
             auto libs = report_flags(dynamic.out, "libs");
             require(std::ranges::find(libs, "-lcxxbar") == libs.end() &&
                         std::ranges::find(libs, "-lm") == libs.end(),
                     "private dependencies outside --static: " + dynamic.out);

             auto stat =
                 f.cli({"packages", "resolve", "--static", "cxxfoo"}, 0, p.env);
             auto static_libs = report_flags(stat.out, "libs");
             for (const auto *lib : {"-lcxxfoo", "-lcxxbar", "-lm"}) {
                 require(
                     std::ranges::find(static_libs, lib) != static_libs.end(),
                     std::string("static libs lack ") + lib + ": " + stat.out);
             }
             contains(stat.out, "cxxbar");

             // The resolved flags build and run a program: the archive
             // needs cxxbar, which only the static metadata names.
             auto main = f.file("use.cpp", "#include <foo/foo.h>\nint "
                                           "main(){return foo_value();}\n");
             Args run_args{"--compiler", c, "--no-pch"};
             append(run_args, as_options("--cppflag", cflags));
             auto failing = run_args;
             append(failing, as_options("--lib", libs));
             failing.push_back(main.string());
             f.cli(failing, 1, p.env);
             append(run_args, as_options("--lib", static_libs));
             run_args.push_back(main.string());
             f.cli(run_args, 42, p.env);

             // Several modules in one query.
             auto both =
                 f.cli({"packages", "resolve", "cxxfoo", "cxxbar"}, 0, p.env);
             contains(both.out, "module: cxxfoo 1.2.3");
             contains(both.out, "module: cxxbar 1.2.3");
             f.cli({"packages", "resolve", "cxxmissing"}, 1, p.env);
         }},

        {"local_packages_reverse_lookup",
         [](Fixture &f) {
             auto &c = compilers[0];
             auto p = local_packages(f, c);
             // Two modules declaring the same include directory.
             auto two = p.header("include/two/two/two.h", "int two();\n");
             auto a = p.module("cxxtwo-a", "Cflags: -I${includedir}/two\n");
             auto b = p.module("cxxtwo-b", "Cflags: -I${includedir}/two\n");
             p.owns("libtwo-dev", {two.string(), a.string(), b.string()});
             // Two modules, neither declaring the include directory.
             auto three = p.header("include/three/three/three.h", "\n");
             auto x = p.module("cxxthree-x", "Cflags: -I/elsewhere\n");
             auto y = p.module("cxxthree-y", "Cflags: -I/elsewhere2\n");
             p.owns("libthree-dev", {three.string(), x.string(), y.string()});
             // No pkg-config metadata at all.
             auto plain = p.header("include/plain/plain/plain.h", "\n");
             p.owns("libplain-dev", {plain.string()});

             auto foo = f.cli({"packages", "find", "foo/foo.h"}, 0, p.env);
             contains(foo.out, "— reliable");
             contains(foo.out, "module: cxxfoo 1.2.3");
             contains(foo.out, "dpkg: libcxxfoo-dev owns");
             contains(f.cli({"packages", "find", "foo/foo.h"}, 0, p.env).out,
                      "reliable (cached)");

             auto amb = f.cli({"packages", "find", "two/two.h"}, 1, p.env);
             contains(amb.out, "— ambiguous");
             contains(amb.out, "candidate: cxxtwo-a");
             contains(amb.out, "candidate: cxxtwo-b");
             auto amb2 = f.cli({"packages", "find", "three/three.h"}, 1, p.env);
             contains(amb2.out, "— ambiguous");
             contains(amb2.out, "candidate: cxxthree-x");
             auto none = f.cli({"packages", "find", "plain/plain.h"}, 1, p.env);
             contains(none.out, "— inconclusive");
             contains(none.out, "-I" + (p.prefix / "include/plain").string());
             contains(
                 f.cli({"packages", "find", "--format=json", "unowned/x.h"}, 1,
                       p.env)
                     .out,
                 "\"confidence\":\"inconclusive\"");

             // The SQLite index and the direct search of the lists agree.
             auto direct = p.env;
             direct["CXX_EXECUTE_DPKG_INDEX"] = "0";
             for (const auto *h : {"two/two.h", "three/three.h"}) {
                 auto indexed = f.cli(
                     {"packages", "find", "--no-scan-cache", h}, 1, p.env);
                 auto searched = f.cli(
                     {"packages", "find", "--no-scan-cache", h}, 1, direct);
                 require(indexed.out == searched.out,
                         indexed.out + "\nvs\n" + searched.out);
             }
             // A package installed later is found (incremental refresh).
             auto late = p.header("include/late/late/late.h", "\n");
             auto late_pc =
                 p.module("cxxlate", "Cflags: -I${includedir}/late\n");
             p.owns("liblate-dev", {late.string(), late_pc.string()});
             contains(f.cli({"packages", "find", "late/late.h"}, 0, p.env).out,
                      "module: cxxlate 1.2.3");
             auto refreshed = f.cli({"packages", "refresh"}, 0, p.env);
             contains(refreshed.out, "dpkg index: 6 package lists, 0 read");

             // Missing includes: resolved, then re-scanned until stable.
             auto main = f.file("use.cpp", "#include <foo/foo.h>\n#include "
                                           "<two/two.h>\nint main(){}\n");
             auto r = f.scan(c, {"--resolve", main}, 1, p.env);
             contains(r.out, "package resolution: foo/foo.h — reliable");
             contains(r.out, "package resolution: two/two.h — ambiguous");
             contains(r.out, (p.prefix / "include/foo-1.0/foo/foo.h").string());
             contains(r.out, "missing: two/two.h");
             excludes(r.out, "missing: foo/foo.h");
             // The explicit choice settles the ambiguity.
             auto chosen = f.scan(
                 c, {"--package=cxxtwo-a", "--resolve", "--format=json", main},
                 0, p.env);
             contains(chosen.out, "\"status\":\"complete\"");
             contains(chosen.out, two.string());

             // An edited .pc file invalidates stored resolutions.
             p.module("cxxbar", "Cflags: -I${includedir}/bar -DNEWFLAG\n"
                                "Libs: -L${libdir} -lcxxbar\n");
             auto edited = f.cli({"packages", "resolve", "cxxbar"}, 0, p.env);
             excludes(edited.out, "(cached)");
             contains(edited.out, "-DNEWFLAG");
             contains(f.cli({"packages", "resolve", "cxxbar"}, 0, p.env).out,
                      "(cached)");
             // A changed package database invalidates header lookups.
             p.owns("libcxxfoo-dev", {});
             auto gone = f.cli({"packages", "find", "foo/foo.h"}, 1, p.env);
             contains(gone.out, "no installed package owns");
             f.cli({"packages", "refresh"}, 0, p.env);
             excludes(f.cli({"packages", "resolve", "cxxbar"}, 0, p.env).out,
                      "(cached)");
         }},

        {"vendored_header_only_glm",
         [](Fixture &f) {
             // A GLM source tree that no package owns (GLM_INCLUDE_DIR, the
             // directory containing glm/glm.hpp): the resolver must not
             // guess; a .pc file for it makes it an ordinary header-only
             // package whose only flag is the include directory.
             auto dir = environment()["GLM_INCLUDE_DIR"];
             if (dir.empty() || !fs::exists(fs::path(dir) / "glm/glm.hpp")) {
                 throw Skip("set GLM_INCLUDE_DIR to a GLM source tree");
             }
             dir = fs::canonical(dir).string();
             auto main = f.file(
                 "glm.cpp",
                 "#include <glm/glm.hpp>\n#include "
                 "<glm/gtc/matrix_transform.hpp>\nint main(){auto "
                 "m=glm::translate(glm::mat4(1.0f),glm::vec3(1,2,3));return "
                 "m[3].y==2.0f?0:1;}\n");
             const bool system_glm =
                 run({"pkg-config", "--exists", "glm"}).code == 0;
             for (auto &c : compilers) {
                 auto missing = f.scan(c, {"--resolve", main}, 1);
                 contains(missing.out, "missing: glm/glm.hpp");
                 if (!system_glm) {
                     contains(missing.out, "no installed package owns");
                 }
             }

             auto pc = f.root / "pc";
             fs::create_directories(pc);
             write(pc / "glm.pc",
                   "includedir=" + dir +
                       "\nName: glm\nDescription: vendored\n"
                       "Version: 0.9.9\nCflags: -I${includedir}\n");
             Env e{{"PKG_CONFIG_PATH", pc.string()},
                   {"PKG_CONFIG_LIBDIR", pc.string()}};
             auto resolved = f.cli({"packages", "resolve", "glm"}, 0, e);
             contains(resolved.out, "— reliable");
             require(report_flags(resolved.out, "cflags") == Args{"-I" + dir},
                     resolved.out);
             require(report_flags(resolved.out, "libs").empty(),
                     "header-only package with link flags: " + resolved.out);
             for (auto &c : compilers) {
                 // Found and observed. GLM's setup.hpp pastes tokens
                 // (__CASSERT__##__LINE__), but no file spells the start
                 // of a clock or lookup name: complete, and runs cached.
                 auto scanned =
                     f.scan(c, {"--format=json", "--package=glm", main}, 0, e);
                 excludes(scanned.out, "\"missing\":[{");
                 contains(scanned.out,
                          entry(fs::path(dir) / "glm/glm.hpp", "local-header"));
                 contains(scanned.out, "\"status\":\"complete\"");
                 Args run{"--compiler", c, "--no-pch", "--verbose",
                          "--cppflag=-I" + dir, main.string()};
                 excludes(f.cli(run, 0, e).err, "BYPASS");
                 contains(f.cli(run, 0, e).err, "HIT");
             }
         }},

        {"installed_libraries", [](Fixture &f) {
             auto &c = compilers[0];
             struct Library {
                 std::string header, module, code;
                 Args choose; // explicit --package for ambiguous headers
             };
             const std::vector<Library> libraries = {
                 {"curl/curl.h",
                  "libcurl",
                  "return curl_version()!=nullptr?0:1;",
                  {}},
                 {"sqlite3.h",
                  "sqlite3",
                  "return sqlite3_libversion_number()>0?0:1;",
                  {}},
                 {"zlib.h", "zlib", "return zlibVersion()!=nullptr?0:1;", {}},
                 {"libxml/tree.h",
                  "libxml-2.0",
                  "xmlNodePtr n=xmlNewNode(nullptr,BAD_CAST \"a\");"
                  "xmlFreeNode(n);return 0;",
                  {}},
                 {"openssl/ssl.h",
                  "openssl",
                  "return OPENSSL_init_ssl(0,nullptr)==1?0:1;",
                  {"--package=openssl"}},
                 {"fmt/core.h",
                  "fmt",
                  "return fmt::format(\"{}\",1)==\"1\"?0:1;",
                  {}},
                 {"nlohmann/json.hpp",
                  "nlohmann_json",
                  "return nlohmann::json::parse(\"[1]\").size()==1?0:1;",
                  {}},
                 {"glm/glm.hpp", "glm", "return glm::vec3(1).x==1?0:1;", {}},
             };
             Args skipped;
             for (const auto &lib : libraries) {
                 if (run({"pkg-config", "--exists", lib.module}).code != 0) {
                     skipped.push_back(lib.module +
                                       " (no pkg-config module installed)");
                     continue;
                 }
                 auto main = f.file(fs::path(lib.module).string() + ".cpp",
                                    "#include <" + lib.header +
                                        ">\nint main(){" + lib.code + "}\n");
                 auto found = f.cli({"packages", "find", lib.header},
                                    lib.choose.empty() ? 0 : 1);
                 if (lib.choose.empty()) {
                     contains(found.out, "module: " + lib.module + " ");
                 } else {
                     contains(found.out, "— ambiguous");
                     contains(found.out, "candidate: " + lib.module);
                 }
                 Args scan{"--resolve"};
                 append(scan, lib.choose);
                 scan.push_back(main.string());
                 auto scanned = f.scan(c, scan, 0);
                 contains(scanned.out, "status: complete");

                 auto resolved = f.cli({"packages", "resolve", lib.module}, 0);
                 Args args{"--compiler", c, "--no-pch"};
                 append(args, as_options("--cppflag",
                                         report_flags(resolved.out, "cflags")));
                 append(args, as_options("--lib",
                                         report_flags(resolved.out, "libs")));
                 args.push_back(main.string());
                 f.cli(args, 0);
             }
             if (!skipped.empty()) {
                 std::string reason;
                 for (const auto &s : skipped) {
                     reason += (reason.empty() ? "" : ", ") + s;
                 }
                 throw Skip("others passed; absent: " + reason);
             }
         }}};

    int failures = 0;
    int skips = 0;
    for (auto &[name, test] : tests) {
        std::cout << name << " ... " << std::flush;
        try {
            Fixture f;
            test(f);
            std::cout << "PASS\n";
        } catch (const Skip &e) {
            ++skips;
            std::cout << "SKIP: " << e.what() << '\n';
        } catch (const std::exception &e) {
            ++failures;
            std::cout << "FAIL: " << e.what() << '\n';
        }
    }
    std::cout << tests.size() << " cases, " << failures << " failures, "
              << skips << " skips\n";
    return (failures != 0) ? 1 : 0;
}
