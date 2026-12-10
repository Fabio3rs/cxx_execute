#!/usr/bin/env -S cxx_execute
// Integration tests of the run flow's build policies (GOAL 3): dependency
// tracking, explicit packages and auto-link (deterministic local packages:
// a private PKG_CONFIG_PATH and dpkg database), several translation units,
// named modules (GCC 14+ and Clang with a matching clang-scan-deps),
// incremental rebuilds, failures, concurrency, workspace stores and the
// compilation database. Cases needing an absent tool are SKIPped with the
// reason (CXX_EXECUTE_REQUIRE_SCANNERS=1 makes a missing scanner fatal).
#include <algorithm>
#include <fstream>
#include <future>

#include "../tools/script_support.hpp"

using namespace script;

struct Skip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string exe;
Args compilers;              // g++ and clang++ found in PATH
std::string gcc_modules;     // a GCC with P1689 scanning (14+)
std::string clang_modules;   // clang++ with a matching clang-scan-deps
bool libcxx_modules = false; // clang_modules can build import std

struct Fixture {
    Temp temp;
    fs::path root = temp.path, src = root / "project";
    Env env = isolated(root);

    Fixture() { fs::create_directories(src); }

    fs::path file(const std::string &name, const std::string &text) const {
        auto p = src / name;
        fs::create_directories(p.parent_path());
        write(p, text);
        return p;
    }

    fs::path cache() const { return root / "cache/cxx_execute"; }

    Result cli(Args args, int code, Env overrides = {},
               const std::string &input = "") {
        Args cmd{exe};
        cmd.insert(cmd.end(), args.begin(), args.end());
        auto e = env;
        for (auto &[k, v] : overrides) {
            e[k] = v;
        }
        auto r = run(cmd, e, src, input);
        require(
            r.code == code, "Expected exit " + std::to_string(code) + ", got " +
                                std::to_string(r.code) + "\ncommand:" +
                                [&] {
                                    std::string s;
                                    for (auto &a : cmd) {
                                        s += " " + a;
                                    }
                                    return s;
                                }() +
                                "\nstdout:\n" + r.out + "\nstderr:\n" + r.err);
        return r;
    }

    // cxx_execute --compiler c --no-pch --verbose <flags> script <args>
    Result script(const std::string &compiler, Args flags, const fs::path &path,
                  int code, Args args = {}, Env overrides = {},
                  const std::string &input = "") {
        Args cmd{"--compiler", compiler, "--no-pch", "--verbose"};
        cmd.insert(cmd.end(), flags.begin(), flags.end());
        cmd.push_back(path.string());
        cmd.insert(cmd.end(), args.begin(), args.end());
        return cli(cmd, code, std::move(overrides), input);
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

void append(Args &to, const Args &from) {
    to.insert(to.end(), from.begin(), from.end());
}

Args with(Args args, const std::string &extra) {
    args.push_back(extra);
    return args;
}

std::string trimmed(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.pop_back();
    }
    return s;
}

void remove_binaries(const fs::path &cache) {
    for (auto &b : files(cache / "binaries", ".bin")) {
        fs::remove(b);
    }
}

// Files a build may leave beside sources: none, except a workspace store.
void no_stray_files(const fs::path &directory, const Args &sources) {
    for (const auto &entry : fs::recursive_directory_iterator(directory)) {
        auto relative = fs::relative(entry.path(), directory).string();
        if (relative.starts_with(".cxxexecute") || entry.is_directory()) {
            continue;
        }
        require(std::ranges::find(sources, relative) != sources.end(),
                "stray file beside the sources: " + relative);
    }
    require(!fs::exists(directory / "gcm.cache"), "gcm.cache created");
}

// ---------------------------------------------------------------------------
// Deterministic packages: libraries built here, .pc files on a private
// PKG_CONFIG_PATH, and a private dpkg database naming their files.
struct Packages {
    fs::path prefix, pc, admin;
    Env env;
    unsigned operations = 0;

    explicit Packages(Fixture &f)
        : prefix(f.root / "prefix"), pc(prefix / "lib/pkgconfig"),
          admin(f.root / "dpkg") {
        fs::create_directories(pc);
        fs::create_directories(prefix / "lib");
        fs::create_directories(admin / "info");
        write(admin / "status", "");
        env["PKG_CONFIG_PATH"] = pc.string();
        env["PKG_CONFIG_LIBDIR"] = pc.string();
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

    // A shared library found at run time through its rpath.
    void shared(const std::string &compiler, const std::string &name,
                const std::string &code) {
        auto source = prefix / ("build/" + name + ".cpp");
        fs::create_directories(source.parent_path());
        write(source, code);
        checked({compiler, "-fPIC", "-shared", source.string(), "-o",
                 (prefix / ("lib/lib" + name + ".so")).string()});
    }
};

// cxxgreet: <greet/greet.h> under include/greet-1/, libcxxgreet.so.
Packages greet_package(Fixture &f, const std::string &compiler) {
    Packages p(f);
    auto h = p.header("include/greet-1/greet/greet.h",
                      "#pragma once\nint greet_value();\n");
    p.shared(compiler, "cxxgreet", "int greet_value(){return 42;}\n");
    auto pc = p.module("cxxgreet", "Cflags: -I${includedir}/greet-1\n"
                                   "Libs: -L${libdir} -Wl,-rpath,${libdir} "
                                   "-lcxxgreet\n");
    p.owns("libcxxgreet-dev", {h.string(), pc.string()});
    return p;
}

// ---------------------------------------------------------------------------

int main(int argc, char **argv) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: build_integration.cpp <cxx_execute> [filter]\n";
        return 2;
    }
    exe = fs::absolute(argv[1]);
    for (const auto *name : {"g++", "clang++"}) {
        if (auto c = which(name); !c.empty()) {
            compilers.push_back(c);
        }
    }
    if (compilers.empty()) {
        std::cerr << "GCC or Clang required\n";
        return 1;
    }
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
    const bool require_scanners =
        environment()["CXX_EXECUTE_REQUIRE_SCANNERS"] == "1";
    if (auto clang = which("clang++"); !clang.empty()) {
        Fixture probe;
        auto plain = probe.file("plain.cpp", "int main(){}\n");
        if (run({exe, "scan", "--compiler", clang, "--backend=clang",
                 plain.string()},
                probe.env, probe.src)
                .code == 0) {
            clang_modules = clang;
            auto manifest = run({clang, "-stdlib=libc++",
                                 "-print-library-module-manifest-path"});
            auto path = trimmed(manifest.out);
            libcxx_modules =
                manifest.code == 0 && path.starts_with('/') && fs::exists(path);
        } else if (require_scanners) {
            std::cerr << "no clang-scan-deps matching " << clang << "\n";
            return 1;
        }
    }
    if (require_scanners && gcc_modules.empty()) {
        std::cerr << "no GCC with P1689 scanning\n";
        return 1;
    }
    auto module_compilers = [] {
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
    };

    std::vector<Test> tests = {
        {"policy_validation",
         [](Fixture &f) {
             auto p = f.file("p.cpp", "int main(){}\n");
             auto &c = compilers[0];
             contains(
                 f.cli({"--modules", "--no-dependency-tracking", p}, 2).err,
                 "modules = true requires dependency_tracking");
             contains(
                 f.cli({"--auto-link", "--no-dependency-tracking", p}, 2).err,
                 "auto_link = true requires dependency_tracking");
             contains(f.cli({"--modules", "--pch-default", p}, 2).err,
                      "modules cannot be combined with a PCH");
             // A PCH is a single-unit prefix: refused, not silently dropped,
             // with several translation units.
             auto unit = f.file("unit.cpp", "int unit(){return 0;}\n");
             contains(f.cli({"--pch-default", "--source", unit, p}, 2).err,
                      "a PCH applies to a single-unit script");
             contains(f.cli({"--static", p}, 2).err,
                      "it needs packages or auto_link");
             contains(f.cli({"--artifacts=bogus", p}, 2).err,
                      "artifacts must be global or workspace");
             contains(f.cli({"--package=-lfoo", p}, 2).err,
                      "invalid pkg-config module");
             // The script config carries the same keys; a source is only a
             // script-local setting.
             write(p.string() + ".cxx.conf",
                   "modules = true\ndependency_tracking = false\n");
             contains(f.cli({p}, 2).err, "requires dependency_tracking");
             write(f.root / "config/cxx_execute/config.conf",
                   "sources = [\"x.cpp\"]\n");
             fs::remove(p.string() + ".cxx.conf");
             contains(f.cli({p}, 2).err, "sources is only allowed in script");
             fs::remove(f.root / "config/cxx_execute/config.conf");
             // The command line overrides the configuration.
             write(p.string() + ".cxx.conf", "dependency_tracking = false\n");
             contains(f.script(c, {"--dependency-tracking"}, p, 0).err,
                      "Build plan: Scan");
             fs::remove(p.string() + ".cxx.conf");
             // A source that is the script itself.
             contains(f.cli({"--source", p, p}, 2).err,
                      "already a translation unit");
             contains(f.cli({"--help"}, 0).out, "--auto-link");
         }},

        {"tracking_off_is_the_traditional_path",
         [](Fixture &f) {
             auto p = f.file("t.cpp", "#include \"v.hpp\"\n"
                                      "int main(){return V;}\n");
             f.file("v.hpp", "#define V 3\n");
             for (auto &c : compilers) {
                 for (const Args &flags : std::vector<Args>{
                          {"--rebuild"},
                          {"--rebuild", "--no-dependency-tracking"}}) {
                     auto r = f.script(c, flags, p, 3);
                     contains(r.err, "Build plan: CompileAndLink -> Execute");
                     excludes(r.err, "Scan");
                     excludes(r.err, "Packages:");
                 }
                 // No workspace store unless an artifact needs one.
                 require(!fs::exists(f.src / ".cxxexecute"),
                         ".cxxexecute created by a traditional run");
             }
             no_stray_files(f.src, {"t.cpp", "v.hpp"});
         }},

        {"tracking_without_auto_link",
         [](Fixture &f) {
             auto p = f.file("t.cpp", "#include \"v.hpp\"\n"
                                      "int main(){return V;}\n");
             auto h = f.file("v.hpp", "#define V 4\n");
             for (auto &c : compilers) {
                 write(h, "#define V 4\n");
                 auto r = f.script(c, {"--dependency-tracking"}, p, 4);
                 contains(r.err, "Build plan: Scan -> CompileAndLink");
                 excludes(r.err, "Resolve");
                 contains(f.script(c, {"--dependency-tracking"}, p, 4).err,
                          "Binary cache: HIT");
                 // Strict revalidation sees the header; the scan is redone
                 // (its cached result is invalid) and the build too.
                 write(h, "#define V 5\n");
                 auto strict = f.script(
                     c, {"--dependency-tracking", "--cache=strict"}, p, 5);
                 excludes(strict.err, "Scan cache: HIT " + p.string());
                 // A missing include: the scan says so, the compiler fails.
                 auto broken = f.file("broken.cpp", "#include \"absent.hpp\"\n"
                                                    "int main(){}\n");
                 auto failed =
                     f.script(c, {"--dependency-tracking"}, broken, 1);
                 contains(failed.err, "missing: absent.hpp");
                 fs::remove(broken);
             }
         }},

        {"scan_reused_across_body_edits",
         [](Fixture &f) {
             // The stored scan is keyed on the dependency signature: an
             // edit outside directives reuses it; a directive edit, a
             // header change or a moved directive does not.
             auto h = f.file("v.hpp", "#define V 6\n");
             auto p = f.file("b.cpp", "");
             auto hit = "Scan cache: HIT " + p.string();
             for (auto &c : compilers) {
                 auto body = [&](int value) {
                     write(p, "#include \"v.hpp\"\n"
                              "int main(){return V + " +
                                  std::to_string(value) + ";}\n");
                 };
                 write(h, "#define V 6\n");
                 body(0);
                 // Strict: the default mode trusts a hit without
                 // revalidating headers.
                 auto run = [&](int expected) {
                     return f.script(c,
                                     {"--dependency-tracking", "--verbose",
                                      "--cache=strict"},
                                     p, expected);
                 };
                 run(6);
                 body(1);
                 auto edited = run(7);
                 contains(edited.err, hit);
                 contains(edited.err, "Binary cache: MISS");
                 write(h, "#define V 8\n");
                 excludes(run(9).err, hit);
                 write(p, "#include \"v.hpp\"\n#define W 1\n"
                          "int main(){return V + W;}\n");
                 excludes(run(9).err, hit);
                 write(p, "\n#include \"v.hpp\"\n#define W 1\n"
                          "int main(){return V + W;}\n");
                 excludes(run(9).err, hit);
                 // _Pragma can change macros the directives see: no reuse.
                 write(p, "#include \"v.hpp\"\n#define W 1\n"
                          "int main(){return V + W;}\n_Pragma(\"once\")\n");
                 run(9);
                 write(p, "#include \"v.hpp\"\n#define W 1\n"
                          "int main(){return V + W + 0;}\n_Pragma(\"once\")\n");
                 excludes(run(9).err, hit);
             }
         }},

        {"module_scan_reused_across_body_edits",
         [&](Fixture &f) {
             // Module units too: the importer's and the interface's scans
             // survive body edits, a directive edit is scanned again.
             auto a = f.file("a.cppm", "");
             auto main = f.file("main.cpp", "");
             write(main.string() + ".cxx.conf",
                   "modules = true\nsources = [\"a.cppm\"]\n");
             for (auto &c : module_compilers()) {
                 auto set = [&](int x, int y) {
                     write(a, "export module a;\nexport int a(){return " +
                                  std::to_string(x) + ";}\n");
                     write(main, "import a;\nint main(){return a()+" +
                                     std::to_string(y) + ";}\n");
                 };
                 set(1, 0);
                 f.script(c, {"--verbose"}, main, 1);
                 set(2, 1);
                 auto edited = f.script(c, {"--verbose"}, main, 3);
                 contains(edited.err, "Scan cache: HIT " + main.string());
                 contains(edited.err, "Scan cache: HIT " + a.string());
                 contains(edited.err, "Building module " + a.string());
                 write(main, "import a;\n#define X 1\n"
                             "int main(){return a()+X;}\n");
                 excludes(f.script(c, {"--verbose"}, main, 3).err,
                          "Scan cache: HIT " + main.string());
             }
         }},

        {"explicit_packages_need_no_scan",
         [](Fixture &f) {
             auto &c = compilers[0];
             auto pkg = greet_package(f, c);
             auto p = f.file("g.cpp", "#include <greet/greet.h>\n"
                                      "int main(){return greet_value();}\n");
             auto r = f.script(c, {"--package=cxxgreet"}, p, 42, {}, pkg.env);
             contains(r.err, "Build plan: Resolve -> CompileAndLink");
             excludes(r.err, "Scan");
             contains(r.err, "Packages: cxxgreet 1.2.3");
             contains(r.err, "Link: -lcxxgreet -> " +
                                 (pkg.prefix / "lib/libcxxgreet.so").string());
             contains(
                 f.script(c, {"--package=cxxgreet"}, p, 42, {}, pkg.env).err,
                 "Binary cache: HIT");
             // The same from the script's configuration.
             write(p.string() + ".cxx.conf", "packages = [\"cxxgreet\"]\n");
             f.script(c, {}, p, 42, {}, pkg.env);
             fs::remove(p.string() + ".cxx.conf");
             // An unknown module is an error, not a guess.
             contains(
                 f.script(c, {"--package=nonexistent"}, p, 2, {}, pkg.env).err,
                 "package resolution failed");
             // Without the package: auto_link = auto finds it after the
             // failed link, and is told to use it at once next time.
             const auto include =
                 "--cppflag=-I" + (pkg.prefix / "include/greet-1").string();
             auto lazy = f.script(c, {include}, p, 42, {}, pkg.env);
             contains(lazy.err, "Auto-link: enabled (auto: the build failed "
                                "on undefined symbols)");
             contains(lazy.err, "Auto-link: building again with cxxgreet");
             contains(
                 f.script(c, {include, "--rebuild"}, p, 42, {}, pkg.env).err,
                 "Auto-link: enabled (auto: needed by the last build)");
             // With auto-link off the link fails.
             f.script(c, {include, "--no-auto-link"}, p, 1, {}, pkg.env);
             f.script(c, {include, "--auto-link=off"}, p, 1, {}, pkg.env);
         }},

        {"auto_link_local_packages",
         [](Fixture &f) {
             auto &c = compilers[0];
             auto pkg = greet_package(f, c);
             // Found: the include directory is given, the library is not.
             auto found =
                 f.file("found.cpp", "#include <greet/greet.h>\n"
                                     "int main(){return greet_value();}\n");
             auto r = f.script(
                 c,
                 {"--auto-link",
                  "--cppflag=-I" + (pkg.prefix / "include/greet-1").string()},
                 found, 42, {}, pkg.env);
             contains(r.err, "Auto-link: cxxgreet");
             contains(r.err, "Build plan: Scan -> Resolve -> CompileAndLink");
             contains(r.err, "Link: -lcxxgreet -> ");
             // Missing: the package also supplies the include directory
             // (a second scan with its flags).
             auto missing = f.file("missing.cpp",
                                   "#include <greet/greet.h>\n"
                                   "int main(){return greet_value()-40;}\n");
             auto m = f.script(c, {"--auto-link"}, missing, 2, {}, pkg.env);
             contains(m.err, "Auto-link: cxxgreet");
             // Direct hit next time: no scan, no resolution.
             auto hit = f.script(c, {"--auto-link"}, missing, 2, {}, pkg.env);
             contains(hit.err, "Binary cache: HIT");
             excludes(hit.err, "Auto-link");
             // A header owned by no package links nothing; one in the
             // script's own directory is the script's.
             f.file("own/own.h", "inline int own(){return 7;}\n");
             auto own = f.file("own.cpp", "#include \"own/own.h\"\n"
                                          "int main(){return own();}\n");
             contains(f.script(c, {"--auto-link"}, own, 7, {}, pkg.env).err,
                      "Auto-link: no package");
         }},

        {"auto_link_system_libraries",
         [](Fixture &f) {
             // The example of the specification: libcurl and SQLite found
             // in /usr/include, which still need -lcurl and -lsqlite3.
             auto p = f.file(
                 "net.cpp",
                 "#!/usr/bin/env -S cxx_execute --auto-link\n"
                 "#include <curl/curl.h>\n#include <sqlite3.h>\n"
                 "#include <cstdio>\nint main(){sqlite3*db=nullptr;"
                 "sqlite3_open(\":memory:\",&db);sqlite3_close(db);"
                 "std::printf(\"%d\",curl_version_info(CURLVERSION_NOW)!="
                 "nullptr);}\n");
             if (run({"pkg-config", "--exists", "libcurl", "sqlite3"}).code !=
                     0 ||
                 !fs::exists("/var/lib/dpkg/status")) {
                 throw Skip("libcurl and sqlite3 development packages (dpkg "
                            "and pkg-config) required");
             }
             for (auto &c : compilers) {
                 auto r = f.script(c, {"--auto-link"}, p, 0);
                 require(r.out == "1", r.out);
                 contains(r.err, "Link: -lcurl -> ");
                 contains(r.err, "Link: -lsqlite3 -> ");
                 // TBB, read through libstdc++'s parallel algorithms, is not
                 // the script's: only spelled headers count.
                 excludes(r.err, "tbb");
             }
         }},

        {"multiple_translation_units",
         [](Fixture &f) {
             auto main = f.file("main.cpp", "int twice(int);\nint half(int);\n"
                                            "int main(){return twice(half(8));}"
                                            "\n");
             f.file("twice.cpp", "int twice(int x){return 2*x;}\n");
             auto half = f.file("half.cpp", "int half(int x){return x/2;}\n");
             write(main.string() + ".cxx.conf",
                   "sources = [\"twice.cpp\", \"half.cpp\"]\n");
             for (auto &c : compilers) {
                 auto r = f.script(c, {"--jobs=2"}, main, 8);
                 contains(r.err, "CompileObject -> Link -> Execute");
                 // Independent units: no dependency between their tasks.
                 contains(r.err, "CompileObject " +
                                     (f.src / "twice.cpp").string() + "\n");
                 require(count(r.err, "Compiling ") == 3, r.err);
                 contains(f.script(c, {}, main, 8).err,
                          "HIT (external validation disabled)");
                 // One unit changes: only it compiles.
                 write(half, "int half(int x){return x/4;}\n");
                 auto inc = f.script(c, {}, main, 4);
                 contains(inc.err, "Compiling " + half.string());
                 contains(inc.err, "Object cache: HIT " + main.string());
                 contains(inc.err, "Object cache: HIT " +
                                       (f.src / "twice.cpp").string());
                 require(count(inc.err, "Compiling ") == 1, inc.err);
                 write(half, "int half(int x){return x/2;}\n");
             }
             // Global store by default: nothing beside the sources.
             require(!fs::exists(f.src / ".cxxexecute"),
                     "workspace store without artifacts = workspace");
             no_stray_files(f.src, {"main.cpp", "main.cpp.cxx.conf",
                                    "twice.cpp", "half.cpp"});
             // The workspace store when asked.
             f.script(compilers[0], {"--artifacts=workspace", "--rebuild"},
                      main, 8);
             require(!files(f.src / ".cxxexecute/objects", ".o").empty(),
                     "objects not in the workspace store");
         }},

        {"cache_policy_transitions",
         [](Fixture &f) {
             // Objects validated under --cache=source carry no lookup
             // evidence: --cache=strict must not reuse them, while strict
             // objects serve source runs.
             auto a = f.src / "a", b = f.src / "b";
             fs::create_directories(a);
             fs::create_directories(b);
             auto main = f.file("main.cpp", "#include <cfg.hpp>\nint other();\n"
                                            "int main(){return value*10+"
                                            "other();}\n");
             auto other = f.file("other.cpp", "int other(){return 2;}\n");
             for (auto &c : compilers) {
                 fs::remove(a / "cfg.hpp");
                 write(b / "cfg.hpp", "constexpr int value = 1;\n");
                 Args flags{"--cppflag=-I" + a.string(),
                            "--cppflag=-I" + b.string(), "--source",
                            other.string()};
                 f.script(c, with(flags, "--cache=source"), main, 12);
                 // A header created earlier in the search path.
                 write(a / "cfg.hpp", "constexpr int value = 3;\n");
                 auto strict =
                     f.script(c, with(flags, "--cache=strict"), main, 32);
                 contains(strict.err, "Compiling " + main.string());
                 // strict -> source: the strict objects are reused.
                 remove_binaries(f.cache());
                 auto source =
                     f.script(c, with(flags, "--cache=source"), main, 32);
                 contains(source.err, "Object cache: HIT " + main.string());
                 contains(source.err, "Object cache: HIT " + other.string());
             }
         }},

        {"named_modules_partitions_and_chains",
         [&](Fixture &f) {
             // c <- b <- a (a chain), m with an interface partition, an
             // internal partition and an implementation unit.
             f.file("c.cppm", "export module c;\nexport int c(){return 1;}\n");
             f.file("b.cppm", "export module b;\nimport c;\n"
                              "export int b(){return c()+1;}\n");
             f.file("a.cppm", "export module a;\nexport import b;\n"
                              "export int a(){return b()+1;}\n");
             f.file("m-part.cppm", "export module m:part;\n"
                                   "export int part(){return 10;}\n");
             f.file("m-detail.cppm", "module m:detail;\n"
                                     "int detail(){return 20;}\n");
             f.file("m.cppm", "export module m;\nexport import :part;\n"
                              "export int total();\n");
             auto impl = f.file("m-impl.cpp", "module m;\nimport :detail;\n"
                                              "int total(){return part()+"
                                              "detail();}\n");
             auto main = f.file("main.cpp", "import a;\nimport m;\n"
                                            "int main(){return a()+b()+"
                                            "total();}\n");
             write(main.string() + ".cxx.conf",
                   "modules = true\nsources = [\"m-impl.cpp\", \"m.cppm\", "
                   "\"a.cppm\", \"m-detail.cppm\", \"c.cppm\", "
                   "\"m-part.cppm\", \"b.cppm\"]\n");
             for (auto &c : module_compilers()) {
                 // 3 + 2 + 30
                 auto r = f.script(c, {}, main, 35);
                 contains(r.err, "Build plan: Scan -> BuildModule");
                 require(count(r.err, "Building module ") == 6, r.err);
                 // Implementation-only change: only that unit.
                 write(impl, "module m;\nimport :detail;\n"
                             "int total(){return part()+detail()+1;}\n");
                 auto inc = f.script(c, {}, main, 36);
                 require(count(inc.err, "Compiling ") +
                                 count(inc.err, "Building module ") ==
                             1,
                         inc.err);
                 contains(inc.err, "Compiling " + impl.string());
                 // An interface change rebuilds its importers.
                 f.file("c.cppm",
                        "export module c;\nexport int c(){return 2;}\n"
                        "export int unused();\n");
                 // a() = b()+1 = c()+2 = 4, b() = 3, total() = 31
                 auto iface = f.script(c, {}, main, 38);
                 contains(iface.err,
                          "Building module " + (f.src / "b.cppm").string());
                 contains(iface.err, "Compiling " + main.string());
                 excludes(iface.err,
                          "Building module " + (f.src / "m.cppm").string());
                 f.file("c.cppm",
                        "export module c;\nexport int c(){return 1;}\n");
                 write(impl, "module m;\nimport :detail;\n"
                             "int total(){return part()+detail();}\n");
             }
             no_stray_files(f.src, {"main.cpp", "main.cpp.cxx.conf", "a.cppm",
                                    "b.cppm", "c.cppm", "m.cppm", "m-part.cppm",
                                    "m-detail.cppm", "m-impl.cpp"});
         }},

        {"gcc_interface_body_change_keeps_importers",
         [&](Fixture &f) {
             if (gcc_modules.empty()) {
                 throw Skip("no GCC 14+");
             }
             // GCC's CMI omits non-inline bodies: the importer's object is
             // reused (Clang 23 records each input's content hash in its
             // BMI, so its importers recompile; see README).
             auto iface = f.file("calc.cppm", "export module calc;\n"
                                              "export int answer(){return "
                                              "41;}\n");
             auto main = f.file("main.cpp", "import calc;\n"
                                            "int main(){return answer();}\n");
             Args flags{"--modules", "--source", iface.string()};
             f.script(gcc_modules, flags, main, 41);
             write(iface, "export module calc;\n"
                          "export int answer(){return 42;}\n");
             auto r = f.script(gcc_modules, flags, main, 42);
             contains(r.err, "Object cache: HIT " + main.string());
         }},

        {"module_problems",
         [&](Fixture &f) {
             auto user = f.file("user.cpp", "import absent;\nint main(){}\n");
             auto a = f.file("a.cppm", "export module a;\nimport b;\n");
             auto b = f.file("b.cppm", "export module b;\nimport a;\n");
             auto cyc = f.file("cyc.cpp", "import a;\nint main(){}\n");
             auto hu = f.file("hu.cpp", "import <vector>;\nint main(){}\n");
             auto plain_iface = f.file("iface.cppm", "export module iface;\n");
             auto plain = f.file("plain.cpp", "int main(){}\n");
             for (auto &c : module_compilers()) {
                 contains(f.script(c, {"--modules"}, user, 2).err,
                          "missing-provider");
                 contains(f.script(c,
                                   {"--modules", "--source", a.string(),
                                    "--source", b.string()},
                                   cyc, 2)
                              .err,
                          "cycle");
                 auto h = f.script(c, {"--modules"}, hu, 2);
                 contains(h.err, "header units");
                 // Only real import lines: text in a raw string or a
                 // comment is not a header unit.
                 auto text =
                     f.file("text.cpp", "/*\nimport <hidden>;\n*/\n"
                                        "#include <cstring>\n"
                                        "int main(){return std::strlen(R\"(\n"
                                        "import <file> loads a file\n)\") "
                                        "== 28 ? 7 : 1;}\n");
                 f.script(c, {"--modules"}, text, 7);
                 // Modules in use with modules off.
                 contains(f.script(c,
                                   {"--dependency-tracking", "--no-modules",
                                    "--source", plain_iface.string()},
                                   plain, 2)
                              .err,
                          "enable modules");
                 // modules = auto (the default): a unit declaring a module
                 // enables them.
                 contains(
                     f.script(c, {"--source", plain_iface.string()}, plain, 0)
                         .err,
                     "Modules: enabled (auto: ");
             }
             // With modules off, the traditional path (no scan) hints at
             // them when a script using modules fails to compile.
             auto hinted = f.script(compilers[0], {"--no-modules"}, cyc, 1);
             contains(hinted.err, "declares or imports C++ modules");
             contains(hinted.err, "--modules=auto");
             // --modules=off is --no-modules; other values are refused.
             contains(f.script(compilers[0], {"--modules=off"}, cyc, 1).err,
                      "modules are off");
             contains(f.script(compilers[0], {"--modules=maybe"}, cyc, 2).err,
                      "--modules must be on, off or auto");
             if (!gcc_modules.empty()) {
                 auto s = f.file("s.cpp", "import std;\nint main(){}\n");
                 contains(f.script(gcc_modules, {"--modules"}, s, 2).err,
                          "import std");
             }
         }},

        {"modules_auto",
         [&](Fixture &f) {
             // Without any setting: a script importing a module of its
             // sources builds with modules; a plain script keeps the plain
             // build.
             f.file("m.cppm", "export module m;\nexport int m(){return 4;}\n");
             auto main = f.file("main.cpp", "import m;\n"
                                            "int main(){return m();}\n");
             write(main.string() + ".cxx.conf", "sources = [\"m.cppm\"]\n");
             auto plain = f.file("plain.cpp", "int main(){return 5;}\n");
             for (auto &c : module_compilers()) {
                 auto r = f.script(c, {}, main, 4);
                 contains(r.err, "Modules: enabled (auto: ");
                 contains(r.err, "Build plan: Scan -> BuildModule");
                 auto p = f.script(c, {}, plain, 5);
                 require(!p.err.contains("Modules: enabled"), p.err);
                 require(!p.err.contains("Build plan: Scan"), p.err);
                 // Configuration values: modules = "auto" | true | false.
                 write(main.string() + ".cxx.conf",
                       "sources = [\"m.cppm\"]\nmodules = false\n");
                 f.script(c, {"--rebuild"}, main, 1);
                 write(main.string() + ".cxx.conf",
                       "sources = [\"m.cppm\"]\nmodules = \"auto\"\n");
                 f.script(c, {"--rebuild"}, main, 4);
                 write(main.string() + ".cxx.conf", "sources = [\"m.cppm\"]\n");
                 // dependency_tracking = false leaves only the plain build.
                 f.script(c, {"--rebuild", "--no-dependency-tracking"}, main,
                          1);
             }

             if (!clang_modules.empty()) {
                 f.file("dep.cppm", "export module dep;\nexport int "
                                    "hidden_value(){return 6;}\n");
                 f.file("hidden_import.hpp", "import dep;\n");
                 auto from_header = f.file(
                     "from_header.cpp", "#include \"hidden_import.hpp\"\n"
                                        "int main(){return hidden_value();}\n");
                 for (const auto *mode : {"source", "strict", "exists"}) {
                     auto cache = "--cache=" + std::string(mode);
                     f.script(clang_modules, {cache, "--modules=off"},
                              from_header, 1);
                     f.script(clang_modules, {cache, "--modules=auto"},
                              from_header, 6);
                     f.script(clang_modules, {cache, "--modules=off"},
                              from_header, 1);
                 }
             }

             // An import the lexical test cannot see (in an included
             // header): the plain build fails, the scanner confirms, and
             // the build runs again with modules.
             if (!libcxx_modules) {
                 return;
             }
             f.file("std.hpp", "import std;\n");
             auto hidden = f.file("hidden.cpp", "#include \"std.hpp\"\n"
                                                "int main(){std::println("
                                                "\"hidden\");return 6;}\n");
             auto r = f.script(clang_modules, {"--cxxflag=-stdlib=libc++"},
                               hidden, 6);
             require(r.out == "hidden\n", r.out);
             contains(r.err, "the scanner found module directives");
             require(!r.err.contains("error:"),
                     "plain build diagnostics shown: " + r.err);
         }},

        {"import_std_without_flags",
         [&](Fixture &f) {
             // The goal: chmod +x teste.cpp; ./teste.cpp, once a toolchain
             // with standard library modules is configured. Before that,
             // the error says which configuration would provide them;
             // nothing switches the library or the compiler by itself.
             if (!libcxx_modules) {
                 throw Skip("Clang with libc++ module sources required");
             }
             auto teste = f.file("teste.cpp",
                                 "#!/usr/bin/env cxx_execute\n\nimport std;\n\n"
                                 "int main() {\n"
                                 "    std::println(\"Quem é Python?\");\n"
                                 "    std::println(\"Conheço apenas Monty "
                                 "Python\");\n}\n");
             fs::permissions(teste, fs::perms::owner_exec,
                             fs::perm_options::add);

             // This Clang, with libstdc++: libc++ suggested, with the ABI
             // caveat.
             auto r = f.script(clang_modules, {}, teste, 2);
             contains(r.err, "import std: no standard library module source");
             contains(r.err, "hint: this Clang's libc++ has them");
             contains(r.err, "cxxflags = [\"-stdlib=libc++\"]");
             contains(r.err, "ABI");
             // GCC: a Clang on PATH that has them.
             if (!gcc_modules.empty()) {
                 auto g = f.script(gcc_modules, {}, teste, 2);
                 contains(g.err, "hint: ");
                 contains(g.err, "with libc++ has them: run with --compiler ");
             }

             // Configured once, globally: then no flag at all.
             write(f.root / "config/cxx_execute/config.conf",
                   "compiler = \"" + clang_modules +
                       "\"\ncxxflags = [\"-stdlib=libc++\"]\n");
             Env path{{"PATH", fs::path(exe).parent_path().string() + ":" +
                                   f.env["PATH"]}};
             auto e = f.env;
             e["PATH"] = path["PATH"];
             auto direct = run({teste.string()}, e, f.src);
             require(direct.code == 0, direct.err);
             require(direct.out ==
                         "Quem é Python?\nConheço apenas Monty Python\n",
                     direct.out);
             // Again: a direct hit.
             auto hit = run({teste.string()}, e, f.src);
             require(hit.code == 0 && hit.out == direct.out, hit.err);
         }},

        {"scanner_identity_kept",
         [](Fixture &f) {
             // clang-scan-deps is identified once per toolchain, and again
             // when a directory it was looked up in changes.
             if (clang_modules.empty()) {
                 throw Skip("Clang with a matching clang-scan-deps required");
             }
             f.file("m.cppm", "export module m;\nexport int m(){return 4;}\n");
             auto main = f.file("main.cpp", "import m;\n"
                                            "int main(){return m();}\n");
             write(main.string() + ".cxx.conf",
                   "modules = true\nsources = [\"m.cppm\"]\n");
             auto bin = f.root / "bin";
             fs::create_directories(bin);
             Env e{{"PATH", bin.string() + ":" + f.env["PATH"]}};
             // "Scanner: <path> (<version>) (identity HIT|MISS)"
             contains(f.script(clang_modules, {}, main, 4, {}, e).err,
                      ") (identity MISS)");
             auto hit = f.script(clang_modules, {"--rebuild"}, main, 4, {}, e);
             contains(hit.err, "clang-scan-deps");
             contains(hit.err, ") (identity HIT)");
             require(!hit.err.contains("Scanner identity MISS"), hit.err);
             write(bin / "unrelated", "");
             auto again =
                 f.script(clang_modules, {"--rebuild"}, main, 4, {}, e);
             contains(again.err, "Scanner identity MISS: search directory "
                                 "changed: " +
                                     bin.string());

             // The scanner itself changes (here, a wrapper beside a link to
             // the driver, found first): identified again.
             auto tc = f.root / "toolchain";
             fs::create_directories(tc);
             fs::create_symlink(fs::canonical(clang_modules), tc / "clang++");
             auto real =
                 fs::canonical(clang_modules).parent_path() / "clang-scan-deps";
             if (!fs::exists(real)) {
                 return; // the matching scanner is elsewhere on PATH
             }
             auto wrapper = tc / "clang-scan-deps";
             write(wrapper, "#!/bin/sh\nexec '" + real.string() + "' \"$@\"\n");
             fs::permissions(wrapper, fs::perms::owner_all);
             auto linked = (tc / "clang++").string();
             auto own = f.script(linked, {}, main, 4, {}, e);
             contains(own.err, "Scanner: " + wrapper.string());
             contains(f.script(linked, {"--rebuild"}, main, 4, {}, e).err,
                      ") (identity HIT)");
             {
                 // In place: the directory is unchanged.
                 std::ofstream out(wrapper, std::ios::app);
                 out << "# second\n";
             }
             contains(f.script(linked, {"--rebuild"}, main, 4, {}, e).err,
                      "Scanner identity MISS: search directory changed: " +
                          wrapper.string());
         }},

        {"import_std_with_libcxx",
         [](Fixture &f) {
             if (!libcxx_modules) {
                 throw Skip("Clang with libc++ module sources required");
             }
             auto p = f.file("s.cpp", "import std;\nint main(int argc,char**)"
                                      "{std::println(\"args {}\",argc);"
                                      "return 3;}\n");
             Args flags{"--modules", "--cxxflag=-stdlib=libc++"};
             auto r = f.script(clang_modules, flags, p, 3, {"x"});
             require(r.out == "args 2\n", r.out);
             contains(r.err, "Building module ");
             contains(r.err, "std.cppm");
             // Another script reuses the standard library module.
             auto q = f.file("q.cpp", "import std;\nint main(){"
                                      "std::println(\"q\");}\n");
             auto second = f.script(clang_modules, flags, q, 0);
             contains(second.err, "Object cache: HIT ");
             contains(second.err, "std.cppm");
             // std.compat brings std with it.
             auto compat =
                 f.file("compat.cpp", "import std.compat;\nint main(){"
                                      "::printf(\"c\");}\n");
             require(f.script(clang_modules, flags, compat, 0).out == "c",
                     "std.compat");
         }},

        {"link_and_compile_failures",
         [](Fixture &f) {
             auto main = f.file("main.cpp", "int missing();\n"
                                            "int main(){return missing();}\n");
             auto other = f.file("other.cpp", "int present(){return 1;}\n");
             for (auto &c : compilers) {
                 auto published = files(f.cache() / "binaries", ".bin").size();
                 auto r = f.script(c, {"--source", other.string()}, main, 1);
                 contains(r.err, "link failed");
                 require(files(f.cache() / "binaries", ".bin").size() ==
                             published,
                         "binary published after a link failure");
                 // A compile error in one unit: the other unit's object is
                 // kept; once fixed, only the broken unit compiles.
                 write(other, "int missing(){return 5;} syntax error\n");
                 auto err = f.script(c, {"--source", other.string()}, main, 1);
                 contains(err.err, "compilation failed");
                 write(other, "int missing(){return 5;}\n");
                 auto fixed =
                     f.script(c, {"--source", other.string()}, main, 5);
                 contains(fixed.err, "Object cache: HIT " + main.string());
                 write(other, "int present(){return 1;}\n");
             }
         }},

        {"corrupted_and_removed_artifacts",
         [](Fixture &f) {
             auto main = f.file("main.cpp", "int v();\nint main(){return v();}"
                                            "\n");
             auto other = f.file("v.cpp", "int v(){return 6;}\n");
             auto &c = compilers[0];
             Args flags{"--artifacts=workspace", "--source", other.string()};
             f.script(c, flags, main, 6);
             // A tampered object is not reused (the binary removed, so the
             // objects are looked up).
             auto objects = files(f.src / ".cxxexecute/objects", ".o");
             require(objects.size() == 2, "two stored objects");
             for (auto &o : objects) {
                 write(o, "garbage");
             }
             remove_binaries(f.cache());
             auto r = f.script(c, flags, main, 6);
             require(count(r.err, "Compiling ") == 2, r.err);
             // The store removed entirely: rebuilt and recreated.
             checked({exe, "cache", "clean-workspace", f.src.string()}, f.env);
             require(!fs::exists(f.src / ".cxxexecute"), "store removed");
             remove_binaries(f.cache());
             auto again = f.script(c, flags, main, 6);
             require(count(again.err, "Compiling ") == 2, again.err);
             require(fs::exists(f.src / ".cxxexecute"), "store recreated");
             // The binary removed: relinked from the stored objects.
             remove_binaries(f.cache());
             auto relink = f.script(c, flags, main, 6);
             contains(relink.err, "Object cache: HIT " + main.string());
             require(count(relink.err, "Compiling ") == 0, relink.err);
             // cache clean evicts global artifacts too.
             f.script(c, {"--source", other.string()}, main, 6);
             require(!files(f.cache() / "artifacts/objects", ".o").empty(),
                     "global objects");
             checked({exe, "cache", "clean"}, f.env);
             require(files(f.cache() / "artifacts/objects", ".o").empty(),
                     "cache clean kept global objects");
         }},

        {"concurrent_runs",
         [](Fixture &f) {
             auto &c = compilers[0];
             // One project, four concurrent runs; two other projects sharing
             // an identical unit.
             auto main = f.file("main.cpp", "int v();\nint main(){return v();}"
                                            "\n");
             auto other = f.file("v.cpp", "int v(){return 9;}\n");
             std::vector<std::future<Result>> runs;
             for (int i = 0; i < 4; ++i) {
                 runs.push_back(std::async(std::launch::async, [&] {
                     return run({exe, "--compiler", c, "--no-pch", "--source",
                                 other.string(), main.string()},
                                f.env, f.src);
                 }));
             }
             for (int i = 0; i < 2; ++i) {
                 auto dir = f.root / ("other-" + std::to_string(i));
                 fs::create_directories(dir);
                 write(dir / "main.cpp", "int v();\nint main(){return v()+" +
                                             std::to_string(i) + ";}\n");
                 write(dir / "v.cpp", "int v(){return 9;}\n");
                 runs.push_back(std::async(std::launch::async, [&, dir] {
                     return run({exe, "--compiler", c, "--no-pch",
                                 "--artifacts=workspace", "--source",
                                 (dir / "v.cpp").string(),
                                 (dir / "main.cpp").string()},
                                f.env, dir);
                 }));
             }
             for (std::size_t i = 0; i < runs.size(); ++i) {
                 auto r = runs[i].get();
                 int expected = i < 4 ? 9 : 9 + static_cast<int>(i - 4);
                 require(r.code == expected,
                         "concurrent run " + std::to_string(i) + ": " +
                             std::to_string(r.code) + "\n" + r.err);
             }
             require(files(f.cache() / "temporary").empty() ||
                         std::ranges::all_of(files(f.cache() / "temporary"),
                                             [](const fs::path &p) {
                                                 return p.filename() ==
                                                        ".lease";
                                             }),
                     "temporaries left");
         }},

        {"workspace_cleanup",
         [](Fixture &f) {
             auto main = f.file("main.cpp", "int main(){return 0;}\n");
             auto other = f.file("o.cpp", "int o(){return 0;}\n");
             f.script(compilers[0],
                      {"--artifacts=workspace", "--source", other.string()},
                      main, 0);
             require(fs::exists(f.src / ".cxxexecute/.gitignore"),
                     "store .gitignore");
             auto r = f.cli({"cache", "clean-workspace"}, 0);
             contains(r.out, "removed " + (f.src / ".cxxexecute").string());
             require(!fs::exists(f.src / ".cxxexecute"), "store kept");
             contains(f.cli({"cache", "clean-workspace"}, 0).out,
                      "no workspace store");
             // Never anything that is not a store.
             fs::create_directories(f.src / ".cxxexecute");
             write(f.src / ".cxxexecute/mine", "user data");
             contains(
                 f.cli({"cache", "clean-workspace", f.src.string()}, 2).err,
                 "not a cxx_execute workspace store");
             require(fs::exists(f.src / ".cxxexecute/mine"), "user data lost");
         }},

        {"direct_hit_runs_nothing_else",
         [&](Fixture &f) {
             auto tracer = which("strace");
             if (tracer.empty()) {
                 throw Skip("strace unavailable");
             }
             auto main = f.file("main.cpp", "int v();\nint main(){return v();}"
                                            "\n");
             auto other = f.file("v.cpp", "int v(){return 0;}\n");
             Args flags{"--compiler",  compilers[0],
                        "--no-pch",    "--artifacts=workspace",
                        "--auto-link", "--source",
                        other.string()};
             if (!gcc_modules.empty() || !clang_modules.empty()) {
                 flags[1] = gcc_modules.empty() ? clang_modules : gcc_modules;
                 append(flags, {"--modules"});
             }
             Args first{exe};
             append(first, flags);
             first.push_back(main.string());
             // The same working directory (part of every key).
             require(run(first, f.env, f.src).code == 0, "first run");
             auto trace = f.root / "trace.log";
             Args traced{tracer, "-f",           "-e", "trace=%file,%process",
                         "-o",   trace.string(), exe,  "--verbose"};
             append(traced, flags);
             traced.push_back(main.string());
             auto r = run(traced, f.env, f.src);
             if (r.err.find("Operation not permitted") != std::string::npos) {
                 throw Skip("ptrace unavailable");
             }
             require(r.code == 0, r.err);
             contains(r.err, "HIT (external validation disabled)");
             auto s = read(trace);
             // No compiler, scanner, package query or store access: one
             // execve for the launcher, one for the program.
             require(count(s, "execve(") + count(s, "execveat(") == 2, s);
             for (const auto *bad : {".cxxexecute", "/metadata/compiler-",
                                     "/artifacts/", "pkg-config", "clone("}) {
                 excludes(s, bad);
             }
         }},

        {"arguments_stdio_and_signals",
         [](Fixture &f) {
             auto main = f.file(
                 "main.cpp",
                 "#include <csignal>\n#include <iostream>\n#include <string>\n"
                 "int tail(int);\nint main(int argc,char**argv){"
                 "std::string line;std::getline(std::cin,line);"
                 "std::cout<<argv[0]<<'|'<<argc<<'|'<<argv[1]<<'|'<<line;"
                 "std::cerr<<\"err\";if(argc>2)std::raise(SIGTERM);"
                 "return tail(17);}\n");
             auto other = f.file("tail.cpp", "int tail(int x){return x;}\n");
             for (auto &c : compilers) {
                 auto r = f.script(c, {"--source", other.string()}, main, 17,
                                   {"a b"}, {}, "input\n");
                 require(r.out == "main.cpp|2|a b|input" ||
                             r.out == main.string() + "|2|a b|input",
                         r.out);
                 contains(r.err, "err");
                 auto killed =
                     run({exe, "--compiler", c, "--no-pch", "--source",
                          other.string(), main.string(), "x", "y"},
                         f.env, f.src, "\n");
                 // The launcher execs the program: its signal is the
                 // child's own (no shell maps it to 128 + n).
                 require(killed.code == -SIGTERM ||
                             killed.code == 128 + SIGTERM,
                         "signal status " + std::to_string(killed.code));
             }
         }},

        {"compile_commands",
         [](Fixture &f) {
             auto main = f.file("main.cpp", "#!/usr/bin/env -S cxx_execute\n"
                                            "int v();\nint main(){return v();}"
                                            "\n");
             auto other = f.file("v.cpp", "int v(){return 0;}\n");
             auto &c = compilers[0];
             f.script(c, {"--source", other.string()}, main, 0);
             require(!fs::exists(f.src / ".cxxexecute"),
                     "compilation database without the option");
             f.script(c, {"--compile-commands", "--source", other.string()},
                      main, 0);
             auto db = f.src / ".cxxexecute/compile_commands.json";
             auto text = read(db);
             // Original sources, not the launcher's copies.
             contains(text, "\"file\": " + Json::quote(main.string()));
             contains(text, "\"file\": " + Json::quote(other.string()));
             excludes(text, "/temporary/");
             // A direct hit does not rewrite it.
             auto stamp = fs::last_write_time(db);
             f.script(c, {"--compile-commands", "--source", other.string()},
                      main, 0);
             require(fs::last_write_time(db) == stamp, "rewritten on a hit");
             // A single-unit script too.
             auto single = f.file("single.cpp", "int main(){return 0;}\n");
             f.script(c, {"--compile-commands"}, single, 0);
             contains(read(db), "\"file\": " + Json::quote(single.string()));
             // Independent scripts: running one keeps the others' entries.
             contains(read(db), "\"file\": " + Json::quote(main.string()));
             contains(read(db), "\"file\": " + Json::quote(other.string()));
             // A removed database is written again although the binary is
             // cached, with every script's entries.
             fs::remove(db);
             f.script(c, {"--compile-commands"}, single, 0);
             contains(read(db), "\"file\": " + Json::quote(main.string()));
             contains(read(db), "\"file\": " + Json::quote(single.string()));
             // A script that no longer exists leaves the database at its
             // next rewrite (a hit rewrites nothing).
             fs::remove(main);
             write(single, "int main(){return 0;} // edited\n");
             f.script(c, {"--compile-commands"}, single, 0);
             excludes(read(db), "\"file\": " + Json::quote(main.string()));
             // GCC module mappers: persistent, naming stored interfaces.
             if (!gcc_modules.empty()) {
                 auto iface = f.file("m.cppm", "export module m;\n"
                                               "export int m(){return 0;}\n");
                 auto user = f.file("u.cpp", "import m;\nint main(){return "
                                             "m();}\n");
                 f.script(gcc_modules,
                          {"--modules", "--compile-commands", "--source",
                           iface.string()},
                          user, 0);
                 auto text = read(db);
                 excludes(text, "/temporary/");
                 auto at = text.find("-fmodule-mapper=");
                 require(at != std::string::npos, text);
                 auto end = text.find('"', at);
                 fs::path map = text.substr(at + 16, end - at - 16);
                 auto lines = read(map);
                 require(lines.starts_with("m ") &&
                             lines.find(".bmi") != std::string::npos,
                         lines);
                 fs::path bmi = trimmed(lines.substr(2, lines.find('\n') - 2));
                 require(fs::exists(bmi),
                         "mapper names a missing BMI: " + bmi.string());
                 contains(text, "\"file\": " + Json::quote(single.string()));
             }
         }},

        {"policy_combinations",
         [&](Fixture &f) {
             auto main = f.file("main.cpp", "int v();\nint main(){return v();}"
                                            "\n");
             auto other = f.file("v.cpp", "int v(){return 11;}\n");
             auto single = f.file("one.cpp", "#include <vector>\n"
                                             "int main(){return 12;}\n");
             int combinations = 0;
             for (auto &c : compilers) {
                 for (bool tracking : {false, true}) {
                     for (bool workspace : {false, true}) {
                         for (const auto *cache : {"source", "strict", "off"}) {
                             Args flags{std::string("--cache=") + cache};
                             if (tracking) {
                                 flags.push_back("--dependency-tracking");
                             }
                             if (workspace) {
                                 flags.push_back("--artifacts=workspace");
                             }
                             auto program = flags;
                             append(program, {"--source", other.string()});
                             f.script(c, program, main, 11);
                             f.script(c, program, main, 11);
                             // PCH applies to single units.
                             Args cmd{"--compiler", c, "--verbose",
                                      "--pch-default"};
                             append(cmd, flags);
                             cmd.push_back(single.string());
                             auto r = f.cli(cmd, 12);
                             if (tracking) {
                                 contains(r.err, "Scan -> PreparePCH -> "
                                                 "CompileAndLink");
                             }
                             ++combinations;
                         }
                     }
                 }
             }
             require(combinations == 12 * static_cast<int>(compilers.size()),
                     "combinations");
             for (auto &c : module_compilers()) {
                 auto iface = f.file("k.cppm", "export module k;\n"
                                               "export int k(){return 13;}\n");
                 auto user = f.file("k.cpp", "import k;\nint main(){return "
                                             "k();}\n");
                 for (const auto *cache : {"source", "strict", "off"}) {
                     for (const auto *artifacts : {"global", "workspace"}) {
                         Args flags{"--modules",
                                    std::string("--cache=") + cache,
                                    std::string("--artifacts=") + artifacts,
                                    "--source", iface.string()};
                         f.script(c, flags, user, 13);
                         f.script(c, flags, user, 13);
                     }
                 }
             }
         }},

        {"huge_source_tree_strict_modules",
         [&](Fixture &f) {
             // A script beside many unrelated projects: the build must not
             // fail (nor its cache stop), whatever the size of its directory.
             for (int i = 0; i < 20100; ++i) {
                 fs::create_directories(f.src /
                                        ("p" + std::to_string(i / 100)) /
                                        ("d" + std::to_string(i % 100)));
             }
             for (auto &c : module_compilers()) {
                 auto iface = f.file("h.cppm", "export module h;\n"
                                               "export int h(){return 14;}\n");
                 auto user = f.file("h.cpp", "import h;\nint main(){return "
                                             "h();}\n");
                 Args flags{"--modules", "--cache=strict", "--source",
                            iface.string()};
                 excludes(f.script(c, flags, user, 14).err, "exceeds");
                 // Lookups, not listings: the strict cache is reused.
                 contains(f.script(c, flags, user, 14).err,
                          "Binary cache: HIT");
             }
         }},

        {"interruption_publishes_nothing", [](Fixture &f) {
             auto wrapper = f.root / "tool/bin/cxx";
             fs::create_directories(wrapper.parent_path());
             auto marker = f.root / "started";
             auto source = f.root / "wrapper.cpp";
             write(
                 source,
                 "#include <cstring>\n#include <fcntl.h>\n#include <unistd.h>\n"
                 "int main(int argc,char** argv){bool unit=false;"
                 "for(int i=1;i<argc;++i)unit|=std::strcmp(argv[i],"
                 "\"cxx_execute_unit\")==0;"
                 "if(unit){close(open(" +
                     Json::quote(marker.string()) +
                     ",O_WRONLY|O_CREAT,0600));sleep(30);}"
                     "argv[0]=const_cast<char*>(" +
                     Json::quote(compilers[0]) +
                     ");execv(argv[0],argv);return 127;}\n");
             checked({compilers[0], source.string(), "-o", wrapper.string()});
             auto main = f.file("main.cpp", "int v();\nint main(){return v();}"
                                            "\n");
             auto other = f.file("v.cpp", "int v(){return 0;}\n");
             Process child({exe, "--compiler", wrapper.string(), "--no-pch",
                            "--artifacts=workspace", "--source", other.string(),
                            main.string()},
                           f.env);
             auto deadline = Clock::now() + 20s;
             while (!fs::exists(marker) && Clock::now() < deadline) {
                 std::this_thread::sleep_for(20ms);
             }
             require(fs::exists(marker), "wrapper not started");
             kill(child.pid, SIGTERM);
             auto stopped = child.wait(60);
             require(stopped.code == 128 + SIGTERM,
                     "wrong interruption status " +
                         std::to_string(stopped.code) + "\n" + stopped.err);
             require(files(f.cache() / "binaries", ".bin").empty(),
                     "binary published");
             require(!fs::exists(f.src / ".cxxexecute/objects") ||
                         files(f.src / ".cxxexecute/objects", ".o").empty(),
                     "object published");
         }}};

    int failures = 0;
    int skips = 0;
    const std::string filter = argc == 3 ? argv[2] : "";
    std::erase_if(tests, [&](const Test &t) {
        return t.first.find(filter) == std::string::npos;
    });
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
    return failures != 0 ? 1 : 0;
}
