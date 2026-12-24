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
#include <iterator>
#include <map>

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

// A header-only package "px" (root/px) whose headers include a dependency
// outside it (root/dep, on the package's include path) and the standard
// library: what --ast-pch precompiles, or leaves in place.
fs::path install_px(Fixture &f, const std::map<std::string, std::string> &headers,
                    const std::map<std::string, std::string> &dependency) {
    auto prefix = f.root / "px";
    for (const auto &[name, text] : headers) {
        write(prefix / "include/px" / name, text);
    }
    for (const auto &[name, text] : dependency) {
        write(f.root / "dep/include/dep" / name, text);
    }
    // Separate packages, as installed: px requires dep.
    write(f.root / "dep/lib/pkgconfig/dep.pc",
          "prefix=" + (f.root / "dep").string() +
              "\n\nName: dep\nDescription: dependency of the fixture\n"
              "Version: 2.0\nCflags: -I${prefix}/include\nLibs:\n");
    write(prefix / "lib/pkgconfig/px.pc",
          "prefix=" + prefix.string() +
              "\n\nName: px\nDescription: precompiled prefix fixture\n"
              "Version: 1.0\nRequires: dep\nCflags: -I${prefix}/include\nLibs:\n");
    f.env["PKG_CONFIG_PATH"] = (prefix / "lib/pkgconfig").string() + ":" +
                               (f.root / "dep/lib/pkgconfig").string();
    return prefix;
}

// The "ast" object of generation.json, as text.
std::string ast_record(const fs::path &out) {
    auto gen = read(out / "generation.json");
    auto at = gen.find("\"ast\": {");
    require(at != std::string::npos, "no ast record in generation.json");
    return gen.substr(at, gen.find("\"report\"", at) - at);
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
        {"mixed_linkage_overloads", [&](Fixture &f) {
             need_clang();
             auto header = f.root / "mixed.hpp";
             write(header, "namespace mixed {\n"
                           "inline int pick(int x) { return x; }\n"
                           "static inline double pick(double x) { return x; }\n"
                           "inline int choose(int x) { return x; }\n"
                           "template<class T> static T choose(T x) { return x; }\n"
                           "template<int N> static const int local_value = N;\n"
                           "template<int N> inline constexpr int public_value = N;\n"
                           "const char* const local_pointer = \"value\";\n"
                           "inline const char* const public_pointer = \"value\";\n"
                           "namespace reexports { using mixed::local_value; }\n"
                           "namespace detail { inline int implementation_api() { return 42; } }\n"
                           "using detail::implementation_api;\n"
                           "inline int public_name() { return 42; }\n}\n");
             auto out = f.root / "out";
             f.tool({header.string(), "--validate", clang, "--output", out.string()}, 0);
             const auto text = read(out / "modules/mixed.cppm");
             excludes(text, "using ::mixed::pick;");
             excludes(text, "using ::mixed::choose;");
             excludes(text, "using ::mixed::local_value;");
             excludes(text, "using ::mixed::reexports::local_value;");
             contains(text, "using ::mixed::public_value;");
             excludes(text, "using ::mixed::local_pointer;");
             contains(text, "using ::mixed::public_pointer;");
             contains(text, "using ::mixed::public_name;");
             contains(read(out / "generation.json"),
                      "exported using would name a function with internal linkage");
             excludes(text, "using ::mixed::implementation_api;");
             auto public_out = f.root / "public-usings";
             f.tool({header.string(), "--validate", clang, "--output", public_out.string(),
                     "--export-public-usings"}, 0);
             auto exported = read(public_out / "modules/mixed.cppm");
             contains(exported, "using ::mixed::implementation_api;");
             excludes(exported, "using ::mixed::detail::implementation_api;");
             excludes(exported, "using ::mixed::reexports::local_value;");
         }},
        {"validation_reports_error_after_warnings", [&](Fixture &f) {
             need_clang();
             auto header = f.root / "diagnostic.hpp";
             write(header, "struct diagnostic_api {};\n");
             auto driver = f.root / "diagnostic-clang";
             write(driver, "#!/bin/sh\n"
                           "if [ \"$1\" = --version ]; then echo 'clang version 99'; exit; fi\n"
                           "i=0\n"
                           "while [ \"$i\" -lt 20 ]; do\n"
                           "  echo 'fixture.cpp:1:1: warning: fixture warning' >&2\n"
                           "  i=$((i + 1))\n"
                           "done\n"
                           "echo 'fixture.cpp:2:1: error: fixture error' >&2\n"
                           "exit 1\n");
             fs::permissions(driver, fs::perms::owner_exec, fs::perm_options::add);
             auto out = f.root / "out";
             auto r = f.tool({header.string(), "--validate", driver.string(),
                              "--output", out.string()}, 1);
             contains(r.err, "error: fixture error");
             auto log = out / ".rejected/validation.log";
             contains(r.err, log.string());
             contains(read(log), "warning: fixture warning");
             contains(read(log), "error: fixture error");
         }},
        {"versioned_package_umbrella", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install("prefix", false, "fx4");
             auto r = f.tool({prefix.string(), "--package=fx4", "--inspect"}, 0);
             contains(r.out, "\"umbrella\": [\"<fx/fx.hpp>\"]");
         }},
        {"explicit_header_on_required_include_path", [&](Fixture &f) {
             need_clang();
             auto prefix = f.root / "fixture";
             auto inc = prefix / "include";
             auto pc = prefix / "lib/pkgconfig";
             write(inc / "surface/api.hpp", "#pragma once\n"
                   "#include <internal/dep.hpp>\n"
                   "inline int facade_value() { return dependency_value(); }\n");
             write(inc / "internal/dep.hpp", "#pragma once\n"
                   "inline int dependency_value() { return 42; }\n");
             write(pc / "header_dep.pc", "Name: header_dep\n"
                   "Description: transitive include path\nVersion: 1\n"
                   "Cflags: -I" + inc.string() + "\n");
             write(pc / "header_facade.pc", "Name: header_facade\n"
                   "Description: facade without its own Cflags\nVersion: 1\n"
                   "Requires: header_dep\n");
             f.env["PKG_CONFIG_PATH"] = pc.string();
             auto out = f.root / "out";
             f.tool({"--package=header_facade", "--header=surface/api.hpp",
                     "--validate", clang, "--output", out.string()}, 0);
             auto facade = read(out / "modules/header_facade.cppm");
             contains(facade, "using ::facade_value;");
             excludes(facade, "using ::dependency_value;");
         }},
        {"opencv_static_operator_wrappers", [&](Fixture &f) {
             need_clang();
             if (run({"pkg-config", "--exists", "opencv4"}).code != 0) {
                 throw Skip("no pkg-config package 'opencv4'");
             }
             auto pkg_flags = [](const char *option) {
                 std::istringstream stream(checked({"pkg-config", option, "opencv4"}).out);
                 return Args(std::istream_iterator<std::string>(stream), {});
             };
             auto flags = pkg_flags("--cflags");
             auto libs = pkg_flags("--libs");
             const std::string consumer =
                 "import opencv4;\n"
                 "int main() {\n"
                 "  cv::Mat1f a(1, 1, 2.f), b(1, 1, 3.f);\n"
                 "  cv::Mat1f sum = a + b;\n"
                 "  a += b + b; a -= 2.; a *= 2.; a /= 3.;\n"
                 "  cv::min(a, 5., a);\n"
                 "  cv::Vec3b pixel{2, 3, 4}; pixel *= 2.f;\n"
                 "  auto i = a.begin() + 1;\n"
                 "  auto box = cv::Rect(0, 0, 4, 4) & cv::Rect(2, 2, 4, 4);\n"
                 "  return sum(0) == 5 && a(0) == 4 && box.area() == 4 &&\n"
                 "         i == a.end() && pixel[0] == 4 && cvRound(3.6) == 4 ? 0 : 1;\n"
                 "}\n";
             for (const bool disabled : {false, true}) {
                 const auto out = f.root / (disabled ? "disabled" : "enabled");
                 Args args{"--package=opencv4", "--validate", clang, "--output", out.string()};
                 if (disabled) {
                     args.push_back("--disable-wrap-static");
                 }
                 f.tool(args, 0);
                 auto interface = out / "modules/opencv4.cppm";
                 const auto generated = read(interface);
                 contains(generated, "extern \"C++\" MatExpr operator+(");
                 if (disabled) {
                     excludes(generated, "cxx_make_module_static_operators");
                 } else {
                     contains(generated, "cxx_make_module_static_operators");
                 }
                 auto source = f.root / (disabled ? "opencv_mixed.cpp" : "opencv_import.cpp");
                 write(source, (disabled ? "#include <opencv2/core.hpp>\n" : "") + consumer);
                 consume(f, interface, source, flags, libs, 0, "opencv4");
             }
         }},
        {"exclude_direct_headers", [&](Fixture &f) {
             need_clang();
             auto prefix = f.install();
             auto headers = prefix / "include/fx";
             write(headers / "legacy.hpp", "#error obsolete header\n");
             write(headers / "configured.hpp",
                   "#pragma once\n"
                   "#ifndef FIXTURE_SETTING\n#error missing prelude\n#endif\n"
                   "inline int configured() { return FIXTURE_SETTING; }\n");
             auto r = f.tool({prefix.string(), "--print", "--validate", clang,
                              "--exclude-headers=<fx/fx.hpp>, legacy.hpp",
                              "--prelude=#define FIXTURE_SETTING 42"}, 0);
             contains(r.out, "module;\n#define FIXTURE_SETTING 42\n#include <fx/configured.hpp>");
             contains(r.out, "using ::configured;");
             excludes(r.out, "#include <fx/fx.hpp>");
             excludes(r.out, "legacy.hpp");

             r = f.tool({prefix.string(), "--print", "--validate", clang,
                         "--header=fx/fx.hpp", "--header=fx/legacy.hpp",
                         "--exclude-header", (headers / "legacy.hpp").string()}, 0);
             contains(r.out, "#include <fx/fx.hpp>");
             excludes(r.out, "legacy.hpp");

             r = f.tool({prefix.string(), "--header=fx/legacy.hpp",
                         "--exclude-header=legacy.hpp"}, 2);
             contains(r.err, "after applying header exclusions");
         }},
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

        {"publish_preexisting_registry_0750", [&](Fixture &f) {
             need_clang();
             auto data_dir = f.registry().parent_path();
             fs::create_directories(data_dir);
             require(::chmod(data_dir.c_str(), 0750) == 0, "chmod data_dir");
             auto prefix = f.install();
             auto r = f.tool({prefix.string(), "--publish", "--validate", clang}, 0);
             contains(r.out, "Published fx");
             require(fs::exists(f.registry() / "fx/modules/fx.cppm") &&
                         fs::exists(f.registry() / "fx/pkgconfig/fx-modules.pc"),
                     "registry layout");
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
             // xlnt can generate a header in its source tree during CMake
             // configuration, so each test needs its own writable copy.
             auto checkout = f.root / "xlnt-source";
             fs::create_directory(checkout);
             for (const auto &entry : fs::directory_iterator(source)) {
                 auto name = entry.path().filename();
                 if (name == ".git" || name == "build" || name == ".cache") {
                     continue;
                 }
                 fs::copy(entry.path(), checkout / name,
                          fs::copy_options::recursive |
                              fs::copy_options::copy_symlinks);
             }
             auto r = f.tool({checkout.string(), "--build-install", "--cmake-arg=-DTESTS=OFF",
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

        // --ast-pch: the dump leaves out what a precompiled prefix holds,
        // and the result is the whole unit's (verify compares both).
        {"ast_pch_equivalence", [&](Fixture &f) {
             need_clang();
             auto prefix = install_px(
                 f,
                 {{"px.hpp", "#pragma once\n#include <px/early.hpp>\n#include <px/core.hpp>\n"},
                  // Reads a macro the dependency defines later: moving
                  // feature.hpp first would declare early_feature.
                  {"early.hpp", "#pragma once\n#include <vector>\n#ifdef DEP_FEATURE\n"
                                "namespace px { struct early_feature {}; }\n#endif\n"
                                "namespace px { inline std::vector<int> numbers() "
                                "{ return {1, 2}; } }\n"},
                  {"core.hpp",
                   "#pragma once\n#include <string>\n"
                   // Configures a dependency header: it cannot move.
                   "#define PX_ENABLE_EXTRA 1\n#include <dep/config.hpp>\n"
                   "#include <dep/widget.hpp>\n#include <dep/feature.hpp>\n"
                   // Conditional inclusions.
                   "#if __has_include(<dep/optional.hpp>)\n#include <dep/optional.hpp>\n"
                   "#define PX_HAS_OPTIONAL 1\n#endif\n"
                   "#if __has_include(<dep/missing.hpp>)\n#include <dep/missing.hpp>\n#endif\n"
                   "#ifdef PX_NOT_DEFINED\n#include <dep/never.hpp>\n#endif\n"
                   // Inside braces: it stays where it is.
                   "namespace px {\n#include <dep/inner.hpp>\n"
                   "struct record { std::string name; dep::Extra extra; dep::Widget w; };\n"
                   "inline int twice(int x) { return dep::helper(x) * 2; }\n"
                   "using std::to_string;\n"
                   "#ifdef PX_HAS_OPTIONAL\nstruct with_optional { dep::Optional o; };\n#endif\n"
                   "}\nextern \"C\" {\n#include <dep/cfun.h>\n}\n"
                   "namespace px { inline int call(int x) { return dep_cfun(x); } }\n"}},
                 {{"widget.hpp", "#pragma once\n#include <string>\nnamespace dep {\n"
                                 "struct Widget { std::string name; };\n"
                                 "inline int helper(int x) { return x; }\n}\n"},
                  {"config.hpp", "#pragma once\nnamespace dep {\nstruct Base {};\n"
                                 "#ifdef PX_ENABLE_EXTRA\nstruct Extra {};\n#endif\n}\n"},
                  {"feature.hpp", "#pragma once\n#define DEP_FEATURE 1\n"
                                  "namespace dep { struct Feature {}; }\n"},
                  {"optional.hpp", "#pragma once\nnamespace dep { struct Optional {}; }\n"},
                  {"inner.hpp", "struct In { int v; };\n"},
                  {"cfun.h", "#pragma once\nint dep_cfun(int);\n"}});
             (void)prefix;
             auto out = f.root / "out";
             // dep::Widget is re-exported: its header stays in the dump.
             auto r = f.tool({"--package=px", "--header=<px/px.hpp>",
                              "--export-dependency=dep::Widget", "--ast-pch=verify",
                              "--no-validate", "--output", out.string()},
                             0);
             contains(r.err, "verified against the whole unit");
             auto ast = ast_record(out);
             for (auto *part : {"\"method\": \"precompiled-prefix\"",
                                "\"verified\": true", "dep/widget.hpp",
                                "which declares a re-exported dependency name",
                                "feature.hpp: preprocessing differs when it moves",
                                "config.hpp: preprocessing differs when it moves",
                                "included inside braces"}) {
                 contains(ast, part);
             }
             // The cause is found (the macro early.hpp names), not guessed.
             excludes(ast, "optional.hpp: preprocessing differs");
             auto text = read(out / "modules/px.cppm");
             for (auto *part : {"using ::px::record;", "using ::px::with_optional;",
                                "using ::dep::Widget;", "using ::px::numbers;"}) {
                 contains(text, part);
             }
             excludes(text, "early_feature");
             // Declared in the dependency's file (included in px): not the
             // package's, with or without the prefix.
             excludes(text, "In;");
             // The default (auto) gives the same interface, which compiles.
             auto again = f.root / "again";
             r = f.tool({"--package=px", "--header=<px/px.hpp>",
                         "--export-dependency=dep::Widget", "--validate", clang,
                         "--output", again.string()},
                        0);
             contains(r.err, "valid with " + clang);
             contains(r.err, "PCH hit");
             require(read(again / "modules/px.cppm") == text,
                     "auto and verify generated different interfaces");
         }},

        // The PCH is the launcher's: reused while every header it read is
        // unchanged, rebuilt when one changes (a macro here, same size).
        {"ast_pch_invalidation", [&](Fixture &f) {
             need_clang();
             install_px(f,
                        {{"px.hpp", "#pragma once\n#include <string>\n"
                                    "#include <dep/version.hpp>\nnamespace px {\n"
                                    "struct base { std::string s; };\n"
                                    "#if DEP_VERSION >= 2\nstruct v2_api {};\n#endif\n}\n"}},
                        {{"version.hpp", "#pragma once\n#define DEP_VERSION 1\n"
                                         "namespace dep { struct Versioned {}; }\n"}});
             Args args{"--package=px", "--header=<px/px.hpp>", "--ast-pch=on",
                       "--no-validate", "--print"};
             auto r = f.tool(args, 0);
             contains(r.err, "2 of 2 external headers precompiled, PCH built");
             excludes(r.out, "v2_api");
             r = f.tool(args, 0);
             contains(r.err, "PCH hit");
             write(f.root / "dep/include/dep/version.hpp",
                   "#pragma once\n#define DEP_VERSION 2\n"
                   "namespace dep { struct Versioned {}; }\n");
             r = f.tool(args, 0);
             contains(r.err, "PCH built");
             contains(r.out, "using ::px::v2_api;");
             args[2] = "--ast-pch=verify";
             contains(f.tool(args, 0).err, "verified against the whole unit");
         }},

        // When the prefix cannot be proven equivalent, auto reads the whole
        // unit and says why; on fails instead.
        {"ast_pch_fallbacks", [&](Fixture &f) {
             need_clang();
             auto widget = std::string("#pragma once\n#include <string>\nnamespace dep {\n"
                                       "struct Widget { std::string name; };\n"
                                       "inline int helper(int x) { return x; }\n}\n");
             Args base{"--package=px", "--header=<px/px.hpp>", "--no-validate", "--print"};
             auto with = [&](Args extra) {
                 auto a = base;
                 a.insert(a.end(), extra.begin(), extra.end());
                 return a;
             };
             // A #pragma pack would apply to the headers after it.
             install_px(f,
                        {{"px.hpp", "#pragma once\n#pragma pack(push, 1)\n"
                                    "#include <dep/widget.hpp>\n#pragma pack(pop)\n"
                                    "namespace px { struct p { dep::Widget w; }; }\n"}},
                        {{"widget.hpp", widget}});
             auto r = f.tool(base, 0);
             contains(r.err, "whole unit: no external header can be precompiled");
             contains(r.err, "#pragma pack");
             contains(r.out, "using ::px::p;");
             contains(f.tool(with({"--ast-pch=on"}), 1).err, "--ast-pch=on: ");
             // The prelude would precompile the package's own header.
             install_px(f,
                        {{"px.hpp", "#pragma once\n#include <dep/widget.hpp>\n"
                                    "namespace px { struct p { dep::Widget w; }; }\n"}},
                        {});
             contains(f.tool(with({"--prelude=#include <px/px.hpp>"}), 0).err,
                      "the prelude includes the package's header");
             // A using-declaration of a precompiled name, which the package
             // also exports under that name: only the whole unit can tell.
             install_px(f,
                        {{"px.hpp", "#pragma once\n#include <dep/widget.hpp>\n"
                                    "namespace px { int helper(int); }\n"
                                    "namespace pxu { using dep::helper; struct u {}; }\n"}},
                        {});
             r = f.tool(base, 0);
             contains(r.err, "a reference into the precompiled headers could change "
                             "the result");
             contains(r.out, "using ::px::helper;");
             // off: the whole unit, no prefix.
             r = f.tool(with({"--ast-pch=off"}), 0);
             excludes(r.err, "precompiled");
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

        {"name_option_standalone_header", [&](Fixture &f) {
             need_clang();
             auto inc = f.root / "include/mylib";
             fs::create_directories(inc);
             write(inc / "allheaders.h",
                   "#ifndef MYLIB_ALLHEADERS_H\n#define MYLIB_ALLHEADERS_H\n"
                   "int mylib_answer();\n"
                   "#endif\n");
             auto hdr = inc / "allheaders.h";
             f.tool({hdr.string(), "--name", "mylib", "--publish"}, 0);
             auto pkg_dir = f.registry() / "mylib";
             require(fs::exists(pkg_dir / "modules/mylib.cppm"),
                     "expected modules/mylib.cppm");
             require(fs::exists(pkg_dir / "mylib.modules.json"),
                     "expected mylib.modules.json");
             require(fs::exists(pkg_dir / "pkgconfig/mylib-modules.pc"),
                     "expected pkgconfig/mylib-modules.pc");
             require(!fs::exists(f.registry() / "allheaders"),
                     "should not publish under header stem allheaders");
             contains(read(pkg_dir / "modules/mylib.cppm"),
                      "export module mylib;");
             contains(read(pkg_dir / "pkgconfig/mylib-modules.pc"),
                      "Name: mylib-modules");
         }},

        {"macro_extraction_and_headers", [&](Fixture &f) {
             need_clang();
             auto inc = f.root / "include/mfx";
             fs::create_directories(inc);
             write(inc / "mfx.h",
                   "#ifndef MFX_H\n#define MFX_H\n"
                   "#define MFX_BASE 16\n"
                   "#define MFX_BLOCK (MFX_BASE * 4)\n"
                   "#define MFX_LAST (MFX_BLOCK - 8)\n"
                   "#define MFX_HEX 0x80000000UL\n"
                   "#define MFX_BIT (1ULL << 32)\n"
                   "#define MFX_VER \"3.6.0\"\n"
                   "#define MFX_WIDE L\"ok\"\n"
                   "#define MFX_LONG unsigned long long\n"
                   "#define MFX_TEMP 123\n"
                   "#undef MFX_TEMP\n"
                   "#define MFX_FEATURE_FLAG\n"
                   "#define MFX_SELF MFX_SELF\n"
                   "#define MFX_BAD (does_not_exist_xyz + 1)\n"
                   "#define MFX_SYNTAX 1;\n"
                   "#define _MFX_PRIV_CAT(a, b) a##b\n"
                   "#define MFX_CAT(a, b) _MFX_PRIV_CAT(a, b)\n"
                   "#define MFX_STR(x) #x\n"
                   "#define MFX_LINE_NOW __LINE__\n"
                   "#define MFX_VAR(fmt, ...) (fmt)\n"
                   "int mfx_collide();\n"
                   "#define mfx_collide 999\n"
                   "int mfx_func(int x);\n"
                   "#endif\n");
             auto out = f.root / "out";
             f.tool({(inc / "mfx.h").string(), "--name", "mfx",
                     "--macros=constants,types", "--emit-macro-header",
                     "--emit-compat-header", "--output", out.string(), "--publish"},
                    0);
             auto cppm = read(out / "modules/mfx.cppm");
             contains(cppm, "export module mfx;");
             contains(cppm, "inline constexpr auto MFX_BASE =");
             contains(cppm, "inline constexpr auto MFX_BLOCK =");
             contains(cppm, "inline constexpr auto MFX_LAST =");
             contains(cppm, "inline constexpr const char MFX_VER[] = \"3.6.0\";");
             contains(cppm, "inline constexpr const wchar_t MFX_WIDE[] = L\"ok\";");
             contains(cppm, "using MFX_LONG = cxx_make_module_mfx_detail::type_");
             excludes(cppm, "#undef MFX_TEMP");
             excludes(cppm, "#undef MFX_SELF");
             excludes(cppm, "#undef MFX_BAD");
             excludes(cppm, "inline constexpr auto mfx_collide");
             contains(cppm, "using ::mfx_collide;");

             auto inc_hdr = read(out / "include/mfx.inc");
             contains(inc_hdr, "#pragma once");
             contains(inc_hdr, "#define _MFX_PRIV_CAT(a, b) a##b");
             contains(inc_hdr, "#define MFX_CAT(a, b) _MFX_PRIV_CAT(a, b)");
             contains(inc_hdr, "#define MFX_STR(x) #x");
             contains(inc_hdr, "#define MFX_LINE_NOW __LINE__");
             contains(inc_hdr, "#define MFX_VAR(fmt, ...) (fmt)");
             excludes(inc_hdr, "#define MFX_H\n");

             auto compat_hdr = read(out / "include/mfx-compat.inc");
             contains(compat_hdr, "#define MFX_FEATURE_FLAG");
             contains(compat_hdr, "#define MFX_BASE 16");
             excludes(compat_hdr, "#define MFX_H\n");

             auto pc = read(out / "pkgconfig/mfx-modules.pc");
             contains(pc, "-isystem ${prefix}/include");

             auto gen = read(out / "generation.json");
             contains(gen, "\"macros\":");
             contains(gen, "\"name\": \"MFX_BASE\"");
             contains(gen, "\"strategy\": \"inline_constexpr\"");
             contains(gen, "\"strategy\": \"constexpr_char_array\"");
             contains(gen, "\"strategy\": \"using_alias\"");
             contains(gen, "\"reason\": \"collides_with_exported_declaration\"");

             // Compile a consumer importing mfx and verifying values/types + .inc.
             auto dir = f.root / "consume-mfx";
             fs::create_directories(dir);
             auto pcm = dir / "mfx.pcm";
             checked({clang, "-std=c++23", "-I" + (f.root / "include").string(),
                      "-fmodule-output=" + pcm.string(), "-x", "c++-module",
                      "-c", (out / "modules/mfx.cppm").string(), "-o",
                      (dir / "mfx.o").string()});
             auto user = dir / "user.cpp";
             write(user,
                   "#include <type_traits>\n"
                   "import mfx;\n"
                   "#include <mfx.inc>\n"
                   "static_assert(MFX_BASE == 16);\n"
                   "static_assert(MFX_BLOCK == 64);\n"
                   "static_assert(MFX_LAST == 56);\n"
                   "static_assert(MFX_HEX == 0x80000000UL);\n"
                   "static_assert(MFX_BIT == (1ULL << 32));\n"
                   "static_assert(sizeof(MFX_VER) == 6);\n"
                   "static_assert(sizeof(MFX_WIDE) == 3 * sizeof(wchar_t));\n"
                   "static_assert(std::is_same_v<MFX_LONG, unsigned long long>);\n"
                   "int MFX_CAT(fn_, 1)() { return MFX_LINE_NOW; }\n"
                   "int main() { return MFX_STR(ok)[0] == 'o' ? 0 : 1; }\n");
             checked({clang, "-std=c++23", "-fmodule-file=mfx=" + pcm.string(),
                      "-isystem", (out / "include").string(), "-fsyntax-only",
                      user.string()});
             auto launcher = fs::path(exe).parent_path() / "cxx_execute";
             auto probe = dir / "plain.cpp";
             write(probe, "int main() {}\n");
             if (run({launcher.string(), "scan", "--compiler", clang,
                      "--backend=clang", probe.string()}, f.env, dir).code == 0) {
                 auto launched = checked({launcher.string(), "--compiler", clang,
                                          "--verbose", user.string()}, f.env, dir);
                 contains(launched.err, "Auto-link: mfx-modules");
             }
         }},

        {"macro_extraction_openssl_sha", [&](Fixture &f) {
             need_clang();
             const fs::path sha = "/usr/include/openssl/sha.h";
             if (!fs::exists(sha)) {
                 throw Skip("no /usr/include/openssl/sha.h");
             }
             auto out = f.root / "out-sha";
             f.tool({sha.string(), "--name", "openssl_sha",
                     "--macros=constants,types", "--output", out.string()},
                    0);
             auto dir = f.root / "consume-sha";
             fs::create_directories(dir);
             auto pcm = dir / "openssl_sha.pcm";
             checked({clang, "-std=c++23", "-fmodule-output=" + pcm.string(),
                      "-x", "c++-module", "-c",
                      (out / "modules/openssl_sha.cppm").string(), "-o",
                      (dir / "openssl_sha.o").string()});
             auto user = dir / "user.cpp";
             write(user,
                   "#include <type_traits>\n"
                   "import openssl_sha;\n"
                   "static_assert(SHA256_DIGEST_LENGTH == 32);\n"
                   "static_assert(SHA_LBLOCK == 16);\n"
                   "static_assert(SHA_CBLOCK == 64);\n"
                   "static_assert(SHA_LAST_BLOCK == 56);\n"
                   "static_assert(std::is_same_v<SHA_LONG, unsigned int>);\n"
                   "int main() {}\n");
             checked({clang, "-std=c++23",
                      "-fmodule-file=openssl_sha=" + pcm.string(),
                      "-fsyntax-only", user.string()});
         }},

        {"package_lept_explicit_header", [&](Fixture &f) {
             need_clang();
             auto pc = run({"pkg-config", "--exists", "lept"});
             if (pc.code != 0) {
                 throw Skip("no pkg-config package 'lept'");
             }
             auto out = f.root / "out-lept";
             auto r = f.tool({"--package=lept", "--header=allheaders.h",
                              "--module=leptonica", "--macros=constants,types",
                              "--emit-macro-header", "--gcc14-unnamed-enums",
                              "--output", out.string()},
                             0);
             contains(r.err, "valid with " + clang);
             if (!gcc.empty()) {
                 contains(r.err, "valid with " + gcc);
             }
             auto lept_cppm = read(out / "modules/leptonica.cppm");
             contains(lept_cppm, "export module leptonica;");
             contains(lept_cppm, "using ::IFF_PNG;");
             contains(lept_cppm, "inline namespace cxx_make_module_leptonica_enums");
             auto lept_pc = read(out / "pkgconfig/lept-modules.pc");
             contains(lept_pc, "Requires: lept = ");
             contains(lept_pc, "Cflags: -isystem ${prefix}/include");
             require(fs::exists(out / "include/leptonica.inc"),
                     "expected include/leptonica.inc");
         }},

        {"package_requires_private_include_dirs", [&](Fixture &f) {
             need_clang();
             auto dep = f.root / "dep";
             auto main_pkg = f.root / "mainpkg";
             auto pc_dir = f.root / "pc";
             fs::create_directories(dep / "include/dep");
             fs::create_directories(main_pkg / "include/mpriv");
             fs::create_directories(pc_dir);
             write(dep / "include/dep/dep.h",
                   "#pragma once\nint dep_fn();\n");
             write(main_pkg / "include/mpriv/api.h",
                   "#pragma once\n#include <dep/dep.h>\nint mpriv_fn();\n");
             write(pc_dir / "dep.pc",
                   "prefix=" + dep.string() +
                       "\nName: dep\nDescription: dep\nVersion: 1.0\n"
                       "Cflags: -I${prefix}/include/dep -I${prefix}/include\n");
             write(pc_dir / "mpriv.pc",
                   "prefix=" + main_pkg.string() +
                       "\nName: mpriv\nDescription: mpriv\nVersion: 1.0\n"
                       "Requires.private: dep\n"
                       "Cflags: -I${prefix}/include\n");
             auto out = f.root / "out-mpriv";
             auto r = f.tool({"--package=mpriv",
                              "--pkg-config-path=" + pc_dir.string(),
                              "--header=mpriv/api.h", "--output", out.string()},
                             0);
             contains(r.err, "valid with " + clang);
             contains(read(out / "modules/mpriv.cppm"), "using ::mpriv_fn;");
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
