#!/usr/bin/env -S cxx_execute
// Integration tests of cxx_make_module (the experimental module facade
// generator) on the fixture library tests/fixtures/modgen, installed into
// private temporary prefixes with pkg-config metadata: generation,
// consumption through `import`, exclusions, determinism, private-prefix
// shared libraries, diagnostics, publication (replacement, failures,
// concurrency) and GCC. Needs clang++ (the AST); cases needing an absent
// tool are SKIPped with the reason.
#include <algorithm>
#include <fstream>
#include <future>

#include "../tools/script_support.hpp"

using namespace script;

struct Skip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string exe;   // cxx_make_module
std::string clang; // clang++
std::string gcc;   // GCC 14+ when installed
fs::path fixture = fs::path(__FILE__).parent_path() / "fixtures/modgen";

std::string command_line(const Args &cmd) {
    std::string s;
    for (const auto &a : cmd) {
        s += " " + a;
    }
    return s;
}

struct Fixture {
    Temp temp;
    fs::path root = temp.path;
    Env env = isolated(root);

    Fixture() {
        env["XDG_DATA_HOME"] = (root / "data").string();
        env.erase("PKG_CONFIG_PATH");
        env.erase("XDG_DATA_DIRS");
    }

    // Installs the fixture library into root/<name> with a .pc file:
    // static by default, shared on request.
    fs::path install(const std::string &name = "prefix", bool shared = false,
                     const std::string &pc_name = "fx") {
        auto prefix = root / name;
        fs::create_directories(prefix / "include/fx");
        fs::create_directories(prefix / "lib/pkgconfig");
        fs::copy_file(fixture / "include/fx/fx.hpp", prefix / "include/fx/fx.hpp",
                      fs::copy_options::overwrite_existing);
        auto object = prefix / "fx.o";
        checked({clang, "-std=c++20", "-fPIC", "-I", (prefix / "include").string(),
                 "-c", (fixture / "fx.cpp").string(), "-o", object.string()});
        if (shared) {
            checked({clang, "-shared", object.string(), "-o",
                     (prefix / "lib/libfx.so").string()});
        } else {
            checked({"ar", "rcs", (prefix / "lib/libfx.a").string(), object.string()});
        }
        fs::remove(object);
        write(prefix / "lib/pkgconfig" / (pc_name + ".pc"),
              "prefix=" + prefix.string() +
                  "\nincludedir=${prefix}/include\nlibdir=${prefix}/lib\n\n"
                  "Name: fx\nDescription: generator fixture\nVersion: 1.2.3\n"
                  "Cflags: -I${includedir}\nLibs: -L${libdir} -lfx\n");
        return prefix;
    }

    Result tool(Args args, int code, Env overrides = {}) {
        Args cmd{exe};
        cmd.insert(cmd.end(), args.begin(), args.end());
        auto e = env;
        for (auto &[k, v] : overrides) {
            e[k] = v;
        }
        auto r = run(cmd, e, root);
        require(r.code == code, "Expected exit " + std::to_string(code) +
                                    ", got " + std::to_string(r.code) +
                                    "\ncommand:" + command_line(cmd) +
                                    "\nstdout:\n" + r.out + "\nstderr:\n" + r.err);
        return r;
    }

    fs::path registry() const { return root / "data/cxx_execute/packages"; }
};

using Test = std::pair<std::string, std::function<void(Fixture &)>>;

// Compiles the interface and the consumer with Clang and runs it.
Result consume(Fixture &f, const fs::path &interface, const fs::path &source,
               const Args &cflags, const Args &libs, int compile_code = 0,
               const std::string &module = "fx") {
    auto dir = f.root / ("consume-" + source.stem().string());
    fs::create_directories(dir);
    auto pcm = dir / (module + ".pcm");
    Args iface{clang, "-std=c++23"};
    iface.insert(iface.end(), cflags.begin(), cflags.end());
    for (const auto &a : Args{"-fmodule-output=" + pcm.string(), "-x", "c++-module",
                              "-c", interface.string(), "-o",
                              (dir / "fx.o").string()}) {
        iface.push_back(a);
    }
    checked(iface);
    Args user{clang, "-std=c++23", "-fmodule-file=" + module + "=" + pcm.string()};
    user.insert(user.end(), cflags.begin(), cflags.end());
    for (const auto &a : Args{"-c", source.string(), "-o", (dir / "user.o").string()}) {
        user.push_back(a);
    }
    auto r = run(user);
    require(r.code == 0 ? compile_code == 0 : compile_code != 0,
            "consumer compile status " + std::to_string(r.code) + "\n" + r.err);
    if (r.code != 0) {
        return r;
    }
    Args link{clang, (dir / "user.o").string(), (dir / "fx.o").string(), "-o",
              (dir / "user").string()};
    link.insert(link.end(), libs.begin(), libs.end());
    checked(link);
    return checked({(dir / "user").string()}, environment(), dir);
}

Args pkg_config(Fixture &f, const Args &args) {
    Args cmd{"pkg-config"};
    cmd.insert(cmd.end(), args.begin(), args.end());
    auto r = run(cmd, f.env, f.root);
    require(r.code == 0, "pkg-config" + command_line(args) + ": " + r.err);
    Args out;
    std::istringstream in(r.out);
    for (std::string w; in >> w;) {
        out.push_back(w);
    }
    return out;
}

std::string tree_digest(const fs::path &dir) {
    std::string out;
    for (auto &p : files(dir, "")) {
        out += fs::relative(p, dir).string() + " " + sha256(p) + "\n";
    }
    return out;
}

int main(int argc, char **argv) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: make_module_integration.cpp <cxx_make_module> [filter]\n";
        return 2;
    }
    exe = fs::absolute(argv[1]);
    fixture = fs::absolute(fixture);
    clang = which("clang++");
    for (const auto *name : {"g++-16", "g++-15", "g++-14", "g++"}) {
        auto c = which(name);
        if (!c.empty()) {
            auto v = run({c, "-dumpversion"});
            if (v.code == 0 && std::atoi(v.out.c_str()) >= 14) {
                gcc = c;
                break;
            }
        }
    }
    auto need_clang = [] {
        if (clang.empty()) {
            throw Skip("clang++ not installed");
        }
        if (which("pkg-config").empty()) {
            throw Skip("pkg-config not installed");
        }
    };

    std::vector<Test> tests{
        {"generate_and_consume", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             auto out = f.root / "out";
             auto r = f.tool({prefix.string(), "--output", out.string(),
                              "--validate", clang},
                             0);
             contains(r.err, "valid with " + clang);
             for (auto *file : {"modules/fx.cppm", "fx.modules.json",
                                "pkgconfig/fx-modules.pc", "generation.json"}) {
                 require(fs::exists(out / file), std::string("missing ") + file);
             }
             auto text = read(out / "modules/fx.cppm");
             contains(text, "module;\n#include <fx/fx.hpp>\n\nexport module fx;");
             contains(text, "export namespace fx::inline v1 {");
             contains(text, "using ::fx::v1::green;");
             contains(text, "using ::fx::literals::operator\"\"_pt;");
             excludes(text, "helper");
             excludes(text, "hidden_constant");
             excludes(text, "foreign");
             auto gen = read(out / "generation.json");
             for (auto *part : {"\"reason\": \"internal linkage (static)\"",
                                "implementation namespace 'detail'",
                                "which the package does not define",
                                "\"ok\": true", "\"pc-files\"", "\"sha256\""}) {
                 contains(gen, part);
             }
             // fx.pc is not on the consumer's search path: the
             // complementary package carries its flags.
             auto pc = read(out / "pkgconfig/fx-modules.pc");
             excludes(pc, "Requires:");
             contains(pc, "Cflags: -I" + (prefix / "include").string());
             contains(pc, "Libs: -L" + (prefix / "lib").string() + " -lfx");
             contains(pc, "cxx_module_fx=${cxx_module_dir}/fx.cppm");
             // On the search path, it requires the conventional package.
             f.env["PKG_CONFIG_PATH"] = (prefix / "lib/pkgconfig").string();
             f.tool({"--package=fx", "--no-validate", "--output",
                     (f.root / "required").string()},
                    0);
             auto required = read(f.root / "required/pkgconfig/fx-modules.pc");
             contains(required, "Requires: fx = 1.2.3");
             contains(required, "Cflags:\nLibs:\n");
             f.env.erase("PKG_CONFIG_PATH");
             // The interface as a consumer compiles it: every kind of name.
             auto ran = consume(f, out / "modules/fx.cppm", fixture / "consumer.cpp",
                                {"-I" + (prefix / "include").string()},
                                {"-L" + (prefix / "lib").string(), "-lfx"});
             contains(ran.out, "fx consumer ok 3.5 1 7 1 2");
             // Names the module must not export are not visible.
             auto neg = consume(f, out / "modules/fx.cppm", fixture / "negative.cpp",
                                {"-I" + (prefix / "include").string()}, {}, 1);
             for (auto *name : {"helper", "impl", "hidden_constant", "FX_VERSION"}) {
                 contains(neg.err, name);
             }
         }},

        {"deterministic", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             f.tool({prefix.string(), "--no-validate", "--output",
                     (f.root / "a").string()},
                    0);
             f.tool({prefix.string(), "--no-validate", "--output",
                     (f.root / "b").string()},
                    0);
             require(read(f.root / "a/modules/fx.cppm") ==
                         read(f.root / "b/modules/fx.cppm"),
                     "interface differs between runs");
             require(read(f.root / "a/pkgconfig/fx-modules.pc") ==
                         read(f.root / "b/pkgconfig/fx-modules.pc"),
                     "pc differs between runs");
         }},

        {"shared_library_in_private_prefix", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install("shared", true);
             auto out = f.root / "out";
             f.tool({prefix.string(), "--output", out.string(), "--validate", clang}, 0);
             contains(read(out / "pkgconfig/fx-modules.pc"),
                      "-Wl,-rpath," + (prefix / "lib").string());
             // pkg-config composes the original package's flags with the
             // complementary package's: the program runs without
             // LD_LIBRARY_PATH.
             f.env["PKG_CONFIG_PATH"] =
                 (out / "pkgconfig").string() + ":" + (prefix / "lib/pkgconfig").string();
             auto cflags = pkg_config(f, {"--cflags", "fx-modules"});
             auto libs = pkg_config(f, {"--libs", "fx-modules"});
             auto iface = pkg_config(f, {"--variable=cxx_module_fx", "fx-modules"});
             require(iface.size() == 1 && fs::exists(iface[0]), "cxx_module_fx");
             auto ran = consume(f, iface[0], fixture / "consumer.cpp", cflags, libs);
             contains(ran.out, "fx consumer ok");
         }},

        {"diagnostics", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             // Two packages in one prefix: an explicit choice is required.
             fs::copy_file(prefix / "lib/pkgconfig/fx.pc", prefix / "lib/pkgconfig/fx2.pc");
             auto r = f.tool({prefix.string(), "--no-validate"}, 2);
             contains(r.err, "several pkg-config packages");
             contains(r.err, "fx, fx2");
             f.tool({prefix.string(), "--package=fx", "--no-validate", "--output",
                     (f.root / "chosen").string()},
                    0);
             contains(f.tool({"--package=no-such-package"}, 2).err, "not found");
             contains(f.tool({(f.root / "missing").string()}, 2).err, "not found");
             if (auto g = which("g++"); !g.empty()) {
                 contains(f.tool({prefix.string(), "--package=fx", "--compiler", g}, 2).err,
                          "Clang");
             }
             contains(f.tool({prefix.string(), "--package=fx", "--module=a-b",
                              "--no-validate"},
                             2)
                          .err,
                      "invalid module name");
             contains(f.tool({"--publish", "--no-validate", prefix.string()}, 2).err,
                      "requires validation");
             // Headers that do not compile: the compiler's diagnostics.
             r = f.tool({prefix.string(), "--package=fx", "--cflag=-DFX_BREAK",
                         "--no-validate"},
                        1);
             contains(r.err, "FX_BREAK");
             contains(r.err, "do not compile");
             // A package announcing its own modules is not overridden.
             auto pc = prefix / "lib/pkgconfig/fx.pc";
             write(pc, "cxx_modules=fx\ncxx_module_fx=/nowhere/fx.cppm\n" + read(pc));
             r = f.tool({prefix.string(), "--package=fx", "--no-validate"}, 2);
             contains(r.err, "already announces module interfaces");
             f.tool({prefix.string(), "--package=fx", "--no-validate", "--force",
                     "--output", (f.root / "forced").string()},
                    0);
         }},

        {"inspect", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install("shared", true);
             auto r = f.tool({"--inspect", prefix.string()}, 0);
             for (auto *part : {"\"name\": \"fx\"", "\"version\": \"1.2.3\"",
                                "\"umbrella\": [\"<fx/fx.hpp>\"]",
                                "\"library_type\": \"shared\"",
                                "\"library_dir_is_default\": false"}) {
                 contains(r.out, part);
             }
         }},

        {"publish_replace_and_failure", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             auto r = f.tool({prefix.string(), "--publish", "--validate", clang}, 0);
             contains(r.out, "Published fx");
             auto pkg = f.registry() / "fx";
             require(fs::exists(pkg / "modules/fx.cppm") &&
                         fs::exists(pkg / "pkgconfig/fx-modules.pc"),
                     "registry layout");
             struct stat st{};
             require(::stat(f.registry().c_str(), &st) == 0 &&
                         (st.st_mode & 0077) == 0,
                     "registry not private");
             auto before = tree_digest(pkg);
             // A failed generation leaves the valid package in place.
             f.tool({prefix.string(), "--publish", "--validate", clang,
                     "--cflag=-DFX_BREAK"},
                    1);
             require(tree_digest(pkg) == before, "failed generation changed the package");
             // A failed validation (an unusable flag for the compiler)
             // publishes nothing either.
             f.tool({prefix.string(), "--publish", "--validate", clang,
                     "--lib=-lno_such_library_xyz"},
                    1);
             require(tree_digest(pkg) == before, "invalid package published");
             // A new generation replaces it whole.
             f.tool({prefix.string(), "--publish", "--validate", clang, "--exclude=fx::v1::area"}, 0);
             excludes(read(pkg / "modules/fx.cppm"), "area");
             for (auto &entry : fs::directory_iterator(f.registry())) {
                 auto name = entry.path().filename().string();
                 require(name == "fx" || name.starts_with(".lock-"),
                         "leftover in registry: " + name);
             }
         }},

        {"concurrent_publication", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             std::vector<std::future<Result>> runs;
             for (int i = 0; i < 4; ++i) {
                 runs.push_back(std::async(std::launch::async, [&, i] {
                     return run({exe, prefix.string(), "--publish", "--validate", clang,
                                 i % 2 ? "--exclude=fx::v1::area" : "--exclude=fx::v1::counter"},
                                f.env, f.root);
                 }));
             }
             for (auto &r : runs) {
                 auto res = r.get();
                 require(res.code == 0, "concurrent publish failed:\n" + res.err);
             }
             auto text = read(f.registry() / "fx/modules/fx.cppm");
             // One complete generation, not a mixture.
             require((text.find("using ::fx::v1::area;") == std::string::npos) !=
                         (text.find("using ::fx::v1::counter;") == std::string::npos),
                     "mixed or incomplete package:\n" + text);
             for (auto &entry : fs::directory_iterator(f.registry())) {
                 auto name = entry.path().filename().string();
                 require(name == "fx" || name.starts_with(".lock-"),
                         "leftover in registry: " + name);
             }
         }},

        {"build_install_and_cmake_package", [&](Fixture &f) {
             need_clang();
             if (which("cmake").empty()) {
                 throw Skip("cmake not installed");
             }
             // A copy of the CMake fixture: the tool must only read it.
             auto src = f.root / "fxsrc";
             fs::create_directories(src);
             fs::copy(fixture, src, fs::copy_options::recursive);
             auto before = tree_digest(src);
             auto r = f.tool({src.string(), "--build-install", "--build-compiler", clang,
                              "--publish", "--validate", clang},
                             0);
             contains(r.err, "configuring");
             require(tree_digest(src) == before, "the source tree was modified");
             std::vector<fs::path> prefixes;
             for (auto &e : fs::directory_iterator(f.registry() / ".prefix")) {
                 prefixes.push_back(e.path());
             }
             require(prefixes.size() == 1 && prefixes[0].filename().string().starts_with("fxsrc-"),
                     "one private installation");
             require(fs::is_empty(f.registry() / ".build"), "build directory kept");
             contains(read(f.registry() / "fx/pkgconfig/fx-modules.pc"),
                      "-I" + (prefixes[0] / "include").string());
             // Unchanged source: the installation is reused, not rebuilt.
             r = f.tool({src.string(), "--build-install", "--build-compiler", clang,
                         "--no-validate", "--output", (f.root / "again").string()},
                        0);
             contains(r.err, "reusing the private installation");
             excludes(r.err, "configuring");
             // An edited source tree is a different installation.
             write(src / "fx.cpp", read(src / "fx.cpp") + "\n// edited\n");
             r = f.tool({src.string(), "--build-install", "--build-compiler", clang,
                         "--no-validate", "--output", (f.root / "edited").string()},
                        0);
             contains(r.err, "configuring");

             // CMake package evaluation: the consumer target's usage
             // requirements, never the library's private definitions.
             r = f.tool({"--inspect", "--cmake-package=fx", prefixes[0].string()}, 0);
             contains(r.out, "\"origin\": \"cmake-package\"");
             contains(r.out, "\"version\": \"1.2.3\"");
             contains(r.out, "\"library_type\": \"static\"");
             contains(r.out, "imported target fx::fx");
             excludes(r.out, "FX_BUILDING_ITSELF");
             auto out = f.root / "from-cmake";
             f.tool({"--cmake-package=fx", prefixes[0].string(), "--validate", clang,
                     "--output", out.string()},
                    0);
             auto pc = read(out / "pkgconfig/fx-modules.pc");
             excludes(pc, "Requires:");
             contains(pc, "libfx.a");
             auto archives = files(prefixes[0], ".a"); // lib or lib64
             require(archives.size() == 1, "one installed archive");
             auto ran = consume(f, out / "modules/fx.cppm", fixture / "consumer.cpp",
                                {"-I" + (prefixes[0] / "include").string()},
                                {archives[0].string()});
             contains(ran.out, "fx consumer ok");
             contains(f.tool({"--cmake-package=nofx", prefixes[0].string(), "--no-validate"}, 2).err,
                      "find_package(nofx CONFIG) failed");
             contains(f.tool({"--cmake-package=fx", "--cmake-target=fx::nope",
                              prefixes[0].string(), "--no-validate"},
                             2)
                          .err,
                      "not defined by fx");
             contains(f.tool({(f.root / "fxsrc").string(), "--no-validate"}, 2).err,
                      "--build-install");
         }},

        {"compare_with_reference", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             auto out = f.root / "out";
             auto r = f.tool({prefix.string(), "--no-validate", "--output", out.string(),
                              "--compare=" + (fixture / "reference.cppm").string()},
                             0);
             contains(r.err, "6 names in both, 35 only generated, 1 only in the reference");
             contains(r.err, "only in the reference: ::fx::extra::reference_only");
             excludes(r.err, "not_exported");
             auto gen = read(out / "generation.json");
             contains(gen, "\"common\": 6");
             contains(gen, "\"only-reference\": [\"::fx::extra::reference_only\"]");
             contains(gen, "\"::fx::v1::widget\"");
             contains(f.tool({prefix.string(), "--no-validate",
                              "--compare=" + (f.root / "none.cppm").string()},
                             2)
                          .err,
                      "--compare: no file");
         }},

        // Optional, with real libraries named by the environment (never
        // by paths in this file); the inputs are only read.
        {"real_xlnt", [&](Fixture &f) {
             need_clang();
             const char *source = std::getenv("CXX_MAKE_MODULE_XLNT_SOURCE");
             if (source == nullptr || which("cmake").empty()) {
                 throw Skip("set CXX_MAKE_MODULE_XLNT_SOURCE to an xlnt source tree");
             }
             auto r = f.tool({source, "--build-install", "--cmake-arg=-DTESTS=OFF",
                              "--cmake-arg=-DSAMPLES=OFF", "--cmake-arg=-DBENCHMARKS=OFF",
                              "--cmake-arg=-DPYTHON=OFF", "--publish"},
                             0);
             contains(r.out, "Published xlnt");
             f.env["PKG_CONFIG_PATH"] = (f.registry() / "xlnt/pkgconfig").string();
             auto iface = pkg_config(f, {"--variable=cxx_module_xlnt", "xlnt-modules"});
             auto ran = consume(f, iface.at(0), fixture / "real/xlnt_consumer.cpp",
                                pkg_config(f, {"--cflags", "xlnt-modules"}),
                                pkg_config(f, {"--libs", "xlnt-modules"}), 0, "xlnt");
             contains(ran.out, "xlnt module consumer OK");
         }},

        {"real_cpprequests", [&](Fixture &f) {
             need_clang();
             const char *prefix = std::getenv("CXX_MAKE_MODULE_CPPREQUESTS_PREFIX");
             if (prefix == nullptr) {
                 throw Skip("set CXX_MAKE_MODULE_CPPREQUESTS_PREFIX to a CppRequests "
                            "installation with its module");
             }
             fs::path pcdir;
             for (auto *sub : {"lib/pkgconfig", "lib64/pkgconfig", "share/pkgconfig"}) {
                 if (fs::exists(fs::path(prefix) / sub / "cpprequests.pc")) {
                     pcdir = fs::path(prefix) / sub;
                 }
             }
             require(!pcdir.empty(), "no cpprequests.pc under the prefix");
             f.env["PKG_CONFIG_PATH"] = pcdir.string();
             auto manual = pkg_config(f, {"--variable=cxx_module_cpprequests", "cpprequests"});
             require(manual.size() == 1, "cpprequests announces no module");
             auto out = f.root / "out";
             // Without --force the announced module is respected.
             f.tool({"--package=cpprequests", "--no-validate"}, 2);
             // The hand-written module's choices (headers, the Curl backend,
             // the dependency names it re-exports) as options: the same
             // names, from the AST of both.
             Args args{"--package=cpprequests", "--force", "--output", out.string(),
                       "--validate", clang, "--compare=" + manual[0],
                       "--prelude=#ifdef PREFER_POCO", "--prelude=#undef PREFER_POCO",
                       "--prelude=#endif"};
             for (auto *h : {"CppRequests.hpp", "CurlHttpRequest.hpp", "HttpConstants.hpp",
                             "RequestBody.hpp", "Response.hpp", "SseParser.hpp",
                             "cpprequests_config.hpp"}) {
                 args.push_back(std::string("--header=\"") + h + "\"");
             }
             for (auto *d : {"CURL", "CURLcode", "CURLoption", "curl_off_t",
                             "nlohmann::json", "nlohmann::ordered_json"}) {
                 args.push_back(std::string("--export-dependency=") + d);
             }
             auto r = f.tool(args, 0);
             contains(r.err, " 0 only generated, 0 only in the reference");
             contains(r.err, "valid with " + clang);
         }},

        {"gcc_validation", [&](Fixture &f) {
             need_clang();
             if (gcc.empty()) {
                 throw Skip("no GCC 14+");
             }
             auto prefix = f.install();
             auto out = f.root / "out";
             auto r = f.tool({prefix.string(), "--output", out.string(), "--validate",
                              clang + "," + gcc},
                             0);
             contains(r.err, "valid with " + gcc);
             auto gen = read(out / "generation.json");
             contains(gen, Json::quote(gcc));
             // GCC 14 cannot deduce class template arguments through a
             // re-declared class template: the facade guards those.
             contains(read(out / "modules/fx.cppm"),
                      "#if !defined(__GNUC__) || defined(__clang__) || __GNUC__ >= 15\n"
                      "using ::fx::v1::box;\n#endif");
         }},
    };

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
