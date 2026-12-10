#!/usr/bin/env -S cxx_execute
// Real libraries consumed with no per-script flags: `import cpprequests;`,
// `import cpprequests.poco;`, `import httplib;` (cpp-httplib's own module
// interface plus a pkg-config adapter declaring cxx_modules, with OpenSSL),
// `import dotenv;` (a cxx_make_module facade in the registry: dotenv-cpp
// ships no module metadata), `import std;` with Clang and libc++, and
// headers of system packages (sqlite3, libcurl, OpenSSL) linked by
// auto_link = auto. Nothing here is known to cxx_execute: every module
// comes from installed metadata.
//
// Inputs (each case SKIPs, with the reason, when its input is missing):
//   CXX_EXECUTE_REAL_CLANG               Clang (default clang++)
//   CXX_EXECUTE_CPPREQUESTS_PREFIX       cpprequests built with Clang and
//                                        libstdc++, POCO and JSON on
//   CXX_EXECUTE_CPPREQUESTS_GCC_PREFIX   cpprequests built with GCC 14,
//                                        JSON off (GCC 14 importers hit an
//                                        ICE with nlohmann/json)
//   CXX_EXECUTE_CPPREQUESTS_LIBCXX_PREFIX  cpprequests built with Clang
//                                        and libc++ (POCO off)
//   CXX_EXECUTE_HTTPLIB_SOURCE           a cpp-httplib checkout
//   CXX_EXECUTE_DOTENV_PREFIX            dotenv-cpp installed (CMake)
// tools/real_library_prefixes.sh builds the prefixes from checkouts.
// Usage: module_real_libraries.cpp <cxx_execute> <cxx_make_module> [filter]
#include <algorithm>

#include "../tools/script_support.hpp"

using namespace script;

struct Skip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string exe, make_module, clang;
bool clang_libcxx = false; // clang can build import std with libc++

std::string input(const char *name) {
    auto e = environment();
    auto it = e.find(name);
    if (it == e.end() || it->second.empty()) {
        throw Skip(std::string(name) + " not set");
    }
    if (!fs::exists(it->second)) {
        throw Skip(std::string(name) + "=" + it->second + " does not exist");
    }
    return it->second;
}

bool has_package(const std::string &name) {
    return run({"pkg-config", "--exists", name}).code == 0;
}

struct Fixture {
    Temp temp;
    fs::path root = temp.path, src = root / "project";
    Env env = isolated(root);

    Fixture() { fs::create_directories(src); }

    fs::path file(const std::string &name, const std::string &text) const {
        auto p = src / name;
        fs::create_directories(p.parent_path());
        write(p, text);
        fs::permissions(p, fs::perms::owner_exec, fs::perm_options::add);
        return p;
    }

    void pkg_config_path(const std::vector<fs::path> &dirs) {
        std::string joined;
        for (const auto &d : dirs) {
            joined += (joined.empty() ? "" : ":") + d.string();
        }
        env["PKG_CONFIG_PATH"] = joined;
    }

    // Clang with libc++ as the configured toolchain, as a user would set
    // it once in ~/.config/cxx_execute/config.conf.
    void libcxx_config() {
        write(root / "config/cxx_execute/config.conf",
              "compiler = \"" + clang +
                  "\"\ncxxflags = [\"-stdlib=libc++\"]\n"
                  "ldflags = [\"-stdlib=libc++\"]\n");
    }

    // The script run as ./script.cpp would be (no flags), verbose.
    Result script(const fs::path &path, int code, Args flags = {}) {
        Args cmd{exe, "--verbose"};
        cmd.insert(cmd.end(), flags.begin(), flags.end());
        cmd.push_back(path.string());
        auto r = run(cmd, env, src);
        require(r.code == code, "Expected exit " + std::to_string(code) +
                                    ", got " + std::to_string(r.code) +
                                    "\nstdout:\n" + r.out + "\nstderr:\n" +
                                    r.err);
        return r;
    }
};

using Test = std::pair<std::string, std::function<void(Fixture &)>>;

// cpp-httplib header-only, with its upstream module interface (generated
// by its own generate_module.py) and an adapter .pc: what a packager adds.
fs::path httplib_prefix(Fixture &f, const fs::path &source) {
    auto prefix = f.root / "httplib-prefix";
    fs::create_directories(prefix / "include");
    fs::create_directories(prefix / "share/cpp-httplib/modules");
    fs::create_directories(prefix / "lib/pkgconfig");
    fs::copy_file(source / "httplib.h", prefix / "include/httplib.h");
    auto out = f.root / "httplib-generated";
    checked({"python3", (source / "generate_module.py").string(), "-o",
             out.string()},
            f.env, source);
    fs::copy_file(out / "httplib.cppm",
                  prefix / "share/cpp-httplib/modules/httplib.cppm");
    write(prefix / "lib/pkgconfig/cpp-httplib.pc",
          "prefix=${pcfiledir}/../..\nincludedir=${prefix}/include\n"
          "cxx_module_dir=${prefix}/share/cpp-httplib/modules\n"
          "cxx_modules=httplib\n"
          "cxx_module_httplib=${cxx_module_dir}/httplib.cppm\n\n"
          "Name: cpp-httplib\nDescription: cpp-httplib (adapter)\n"
          "Version: 0\nRequires: openssl\n"
          "Cflags: -I${includedir} -DCPPHTTPLIB_OPENSSL_SUPPORT\n"
          "Libs: -pthread\n");
    return prefix / "lib/pkgconfig";
}

const char *httplib_body = R"(
int main() {
    httplib::Server server;
    server.Get("/", [](const httplib::Request &, httplib::Response &res) {
        res.set_content("Hello!", "text/plain");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread worker([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    auto r = client.Get("/");
    httplib::SSLClient tls("localhost"); // OpenSSL support compiled in
    server.stop();
    worker.join();
    return r && r->status == 200 && r->body == "Hello!" ? 42 : 1;
}
)";

int main(int argc, char **argv) {
    if (argc < 3) {
        std::cerr << "Usage: module_real_libraries.cpp <cxx_execute> "
                     "<cxx_make_module> [filter]\n";
        return 2;
    }
    exe = fs::absolute(argv[1]);
    make_module = fs::absolute(argv[2]);
    const std::string filter = argc > 3 ? argv[3] : "";
    auto e = environment();
    clang =
        which(e.contains("CXX_EXECUTE_REAL_CLANG") ? e["CXX_EXECUTE_REAL_CLANG"]
                                                   : std::string("clang++"));
    if (!clang.empty()) {
        auto m = run(
            {clang, "-stdlib=libc++", "-print-library-module-manifest-path"});
        auto path = m.out.substr(0, m.out.find('\n'));
        clang_libcxx = m.code == 0 && path.starts_with('/') && fs::exists(path);
    }
    auto need_clang = [] {
        if (clang.empty()) {
            throw Skip("no Clang");
        }
    };
    auto need_libcxx = [&] {
        need_clang();
        if (!clang_libcxx) {
            throw Skip(clang + " has no libc++ module manifest");
        }
    };

    std::vector<Test> tests = {
        {"cpprequests_and_poco_clang",
         [&](Fixture &f) {
             need_clang();
             auto prefix = input("CXX_EXECUTE_CPPREQUESTS_PREFIX");
             f.pkg_config_path({fs::path(prefix) / "lib/pkgconfig"});
             auto s = f.file("teste.cpp", R"(#!/usr/bin/env -S cxx_execute
#include <cstdio>
import cpprequests.poco;
int main() {
    PocoHttpRequest *request = nullptr; (void)request;
    return cpprequests::config::has_poco && HttpStatus::OK == 200 ? 42 : 1;
}
)");
             auto r = f.script(s, 42, {"--compiler", clang});
             // cpprequests.poco: its own .pc; cpprequests (which it
             // re-exports) from cpprequests.pc. No library-distributed
             // interface archive is linked.
             contains(r.err, "Module cpprequests.poco: pkg-config "
                             "cpprequests-poco");
             contains(r.err, "Module cpprequests: pkg-config cpprequests");
             excludes(r.err, "libcpprequests-modules");
             contains(f.script(s, 42, {"--compiler", clang}).err,
                      "Binary cache: HIT");
         }},

        {"cpprequests_gcc",
         [&](Fixture &f) {
             auto gcc = which("g++-14");
             if (gcc.empty()) {
                 throw Skip("no g++-14");
             }
             auto prefix = input("CXX_EXECUTE_CPPREQUESTS_GCC_PREFIX");
             f.pkg_config_path({fs::path(prefix) / "lib/pkgconfig"});
             auto s = f.file("g.cpp", "import cpprequests;\nint main() { "
                                      "return cpprequests::config::"
                                      "version_major == 0 ? 42 : 1; }\n");
             f.script(s, 42, {"--compiler", gcc});
         }},

        {"import_std_with_cpprequests_libcxx",
         [&](Fixture &f) {
             need_libcxx();
             auto prefix = input("CXX_EXECUTE_CPPREQUESTS_LIBCXX_PREFIX");
             f.pkg_config_path({fs::path(prefix) / "lib/pkgconfig"});
             f.libcxx_config();
             auto s = f.file("teste.cpp", R"(#!/usr/bin/env -S cxx_execute
import std;
import cpprequests;
int main() {
    std::println("cpprequests {}.{}", cpprequests::config::version_major,
                 cpprequests::config::version_minor);
    std::jthread t([] {}); // newer libc++ symbols: the toolchain's libc++
    return 42;
}
)");
             auto r = f.script(s, 42);
             contains(r.out, "cpprequests 0.");
         }},

        {"httplib_openssl",
         [&](Fixture &f) {
             need_clang();
             if (!has_package("openssl")) {
                 throw Skip("no openssl.pc");
             }
             auto pc = httplib_prefix(f, input("CXX_EXECUTE_HTTPLIB_SOURCE"));
             f.pkg_config_path({pc});
             auto s = f.file("server.cpp",
                             std::string("#!/usr/bin/env -S cxx_execute\n"
                                         "#include <thread>\n"
                                         "import httplib;\n") +
                                 httplib_body);
             auto r = f.script(s, 42, {"--compiler", clang});
             contains(r.err, "Module httplib: pkg-config cpp-httplib");
             // The library's warnings (OpenSSL macros in the interface)
             // are not the script author's: only with --verbose.
             auto quiet =
                 run({exe, "--compiler", clang, "--rebuild", s.string()}, f.env,
                     f.src);
             require(quiet.code == 42, quiet.err);
             excludes(quiet.err, "warning:");
         }},

        {"import_std_httplib_cpprequests_sqlite_libcxx",
         [&](Fixture &f) {
             need_libcxx();
             if (!has_package("openssl") || !has_package("sqlite3")) {
                 throw Skip("openssl.pc and sqlite3.pc required");
             }
             auto cpprequests = input("CXX_EXECUTE_CPPREQUESTS_LIBCXX_PREFIX");
             auto pc = httplib_prefix(f, input("CXX_EXECUTE_HTTPLIB_SOURCE"));
             f.pkg_config_path({pc, fs::path(cpprequests) / "lib/pkgconfig"});
             f.libcxx_config();
             auto s = f.file("full.cpp", R"(#!/usr/bin/env -S cxx_execute
import std;
import httplib;
import cpprequests;
#include <sqlite3.h>
int main() {
    httplib::Server server;
    server.Get("/", [](const httplib::Request &, httplib::Response &res) {
        res.set_content("Hello!", "text/plain");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::jthread worker([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    auto r = client.Get("/");
    std::println("httplib {} cpprequests {} sqlite {}", r ? r->status : -1,
                 cpprequests::config::version_major, sqlite3_libversion());
    server.stop();
    return 42;
}
)");
             auto r = f.script(s, 42);
             contains(r.out, "httplib 200 cpprequests 0 sqlite 3.");
             contains(r.err, "Auto-link: building again with");
             auto hit = f.script(s, 42);
             contains(hit.err, "Binary cache: HIT");
         }},

        {"dotenv_facade_in_registry",
         [&](Fixture &f) {
             need_clang();
             auto prefix = input("CXX_EXECUTE_DOTENV_PREFIX");
             // dotenv-cpp has no module metadata: a facade published in
             // the registry ($XDG_DATA_HOME/cxx_execute/packages), which
             // is on the default module path.
             checked({make_module, "--compiler=" + clang,
                      "--cmake-package=dotenv", "--module=dotenv",
                      "--header=dotenv.hpp", prefix, "--publish"},
                     f.env, f.src);
             write(f.src / ".env", "APP_NAME=demo\n");
             auto s = f.file("app.cpp", R"(#!/usr/bin/env -S cxx_execute
#include <string>
import dotenv;
int main() {
    dotenv::load(".env");
    return std::string(dotenv::get("APP_NAME")) == "demo" ? 42 : 1;
}
)");
             auto r = f.script(s, 42, {"--compiler", clang});
             contains(r.err, "Module dotenv: module path (registry)");
             // Installed: built like a package (a hazard in its headers,
             // __has_include, does not make the program uncacheable).
             excludes(r.err, "Binary cache: BYPASS");
         }},

        {"system_headers_auto_link",
         [&](Fixture &f) {
             auto gcc = which("g++");
             if (gcc.empty() || !has_package("sqlite3") ||
                 !has_package("libcurl") || !has_package("openssl")) {
                 throw Skip("g++, sqlite3.pc, libcurl.pc and openssl.pc "
                            "required");
             }
             auto s = f.file("sys.cpp", R"(#include <curl/curl.h>
#include <openssl/sha.h>
#include <sqlite3.h>
int main() {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char *>("a"), 1, digest);
    return curl_version() && sqlite3_libversion() ? 42 : 1;
}
)");
             // sqlite3 and libcurl are found; openssl/sha.h belongs to
             // three .pc files (openssl, libssl, libcrypto): reported, not
             // guessed, and the link fails on libcrypto.
             auto r = f.script(s, 1, {"--compiler", gcc});
             contains(r.err, "Auto-link: enabled (auto: the build failed");
             contains(r.err, "/usr/include/openssl/sha.h is ambiguous");
             contains(r.err, "candidate: openssl");
             // Chosen: the others still come from auto-link.
             auto chosen =
                 f.script(s, 42, {"--compiler", gcc, "--package=openssl"});
             contains(chosen.err, "sqlite3");
             contains(chosen.err, "libcurl");
             // Next time: no failed attempt first.
             contains(
                 f.script(s, 42,
                          {"--compiler", gcc, "--package=openssl", "--rebuild"})
                     .err,
                 "Auto-link: enabled (auto: needed by the last build)");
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
