#!/usr/bin/env -S cxx_execute
#include <algorithm>

#include "../tools/script_support.hpp"

using namespace script;

struct Skip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string exe;
Args compilers;

struct Fixture {
    Temp temp;
    fs::path root = temp.path, scripts = root / "scripts";
    Env env = isolated(root);

    Fixture() { fs::create_directories(scripts); }

    fs::path source(const std::string &text,
                    const std::string &name = "script.cpp") const {
        auto p = scripts / name;
        write(p, text);
        return p;
    }

    void external() const {
        write(root / "config/cxx_execute/config.conf",
              "validate_external_dependencies = true\n");
    }

    Result invoke(const std::string &compiler, const fs::path &path,
                  int code = 0, Args flags = {"--no-pch", "--verbose"},
                  Args args = {}, const std::string &input = "",
                  Env overrides = {}, const fs::path &cwd = {}) {
        Args cmd = {exe, "--compiler", compiler};
        cmd.insert(cmd.end(), flags.begin(), flags.end());
        cmd.push_back(path.string());
        cmd.insert(cmd.end(), args.begin(), args.end());

        auto e = env;
        for (auto &[k, v] : overrides) {
            e[k] = v;
        }

        auto r = run(cmd, e, cwd.empty() ? root : cwd, input);
        require(r.code == code, "Expected exit " + std::to_string(code) +
                                    ", got " + std::to_string(r.code) + "\n" +
                                    r.err);
        return r;
    }
};

using Test = std::pair<std::string, std::function<void(Fixture &)>>;

int main(int argc, char **argv) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: integration.cpp <cxx_execute>\n";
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

    std::vector<Test> tests = {
        {"io_arguments_and_cache",
         [](Fixture &f) {
             auto p = f.source(R"(#include <iostream>
#include <string>
int main(int argc,char** argv){std::string s;std::getline(std::cin,s);std::cout<<argv[0]<<"|"<<argc<<"|"<<argv[1]<<"|"<<s;std::cerr<<"program stderr";return 17;}
)");
             for (auto &c : compilers) {
                 auto a = f.invoke(c, p, 17, {"--no-pch", "--verbose"}, {"a b"},
                                   "stdin data\n");
                 auto b = f.invoke(c, p, 17, {"--no-pch", "--verbose"}, {"a b"},
                                   "other\n");
                 require(b.out == p.string() + "|2|a b|other", b.out);
                 contains(a.err, "program stderr");
                 contains(b.err, "Binary cache: HIT");
                 contains(b.err, "external validation disabled");
                 excludes(b.err, "Compiler:");
             }
         }},

        {"stdin_script",
         [](Fixture &f) {
             write(f.root / "value.hpp", "#define VALUE 17\n");
             write(f.root / "-.cxx.conf", "invalid option\n");
             const std::string source = R"(#!/usr/bin/env cxx_execute
#include "value.hpp"
#include <cstdio>
int main(int argc, char **argv) {
    if (argc != 2 || std::getchar() != EOF) return 1;
    std::printf("%s|%s", argv[0], argv[1]);
    return VALUE;
})";
             for (auto &c : compilers) {
                 Args flags = {"--no-pch", "--verbose",
                               "--dependency-tracking"};
                 auto a = f.invoke(c, "-", 17, flags, {"--help"}, source);
                 require(a.out == "-|--help", a.out);
                 auto b = f.invoke(c, "-", 17, flags, {"a b"}, source);
                 require(b.out == "-|a b", b.out);
                 contains(b.err, "Binary cache: HIT");
                 flags.push_back("--cache=exists");
                 f.invoke(c, "-", 23, flags, {}, "int main(){return 23;}");
                 f.invoke(c, "-", 42, flags, {}, "int main(){return 42;}");
             }
         }},

        {"source_headers_and_link_inputs",
         [](Fixture &f) {
             f.external();
             auto h = f.scripts / "nested.hpp";
             write(f.scripts / "value.hpp", "#include \"nested.hpp\"\n");
             auto p = f.source(
                 "#include \"value.hpp\"\nint main(){return VALUE;}\n");
             for (auto &c : compilers) {
                 write(h, "#define VALUE 3\n");
                 f.invoke(c, p, 3);
                 contains(f.invoke(c, p, 3).err, "Binary cache: HIT");

                 write(h, "#define VALUE 4\n");
                 contains(f.invoke(c, p, 4).err, "Binary cache: MISS");

                 auto stamp = fs::last_write_time(h);
                 write(h, "#define VALUE 5\n");
                 fs::last_write_time(h, stamp);
                 f.invoke(c, p, 5);
             }
         }},

        {"default_direct_hit_and_explicit_rebuild",
         [](Fixture &f) {
             auto h = f.scripts / "value.hpp";
             auto p = f.source(
                 "#include \"value.hpp\"\nint main(){return VALUE;}\n");
             for (auto &c : compilers) {
                 for (const Args &flags :
                      std::vector<Args>{{"--no-pch", "--verbose"},
                                        {"--pch", h, "--verbose"}}) {
                     write(h, "#pragma once\n#define VALUE 3\n");
                     auto rebuild = flags;
                     rebuild.emplace_back("--rebuild");
                     f.invoke(c, p, 3, rebuild);

                     write(h, "#pragma once\n#define VALUE 4\n");
                     auto hit = f.invoke(c, p, 3, flags);
                     contains(hit.err, "external validation disabled");
                     excludes(hit.err, "Compiler:");
                     f.invoke(c, p, 4, rebuild);
                     contains(f.invoke(c, p, 4, flags).err,
                              "Binary cache: HIT");
                 }
             }

             auto stamp = fs::last_write_time(p);
             write(p, "int main(){return 1+1;}\n");
             fs::last_write_time(p, stamp);
             contains(f.invoke(compilers[0], p, 2).err, "Binary cache: MISS");
         }},

        {"external_validation_config_precedence",
         [](Fixture &f) {
             auto h = f.scripts / "value.hpp";
             write(h, "#define VALUE 1\n");
             auto p = f.source(
                 "#include \"value.hpp\"\nint main(){return VALUE;}\n");
             const auto &c = compilers[0];
             f.invoke(c, p, 1);

             f.external();
             write(h, "#define VALUE 2\n");
             contains(f.invoke(c, p, 2).err, "Binary cache: MISS");

             auto local = p.string() + ".cxx.conf";
             write(local, "validate_external_dependencies = false\n");
             f.invoke(c, p, 2);
             write(h, "#define VALUE 3\n");
             contains(f.invoke(c, p, 2).err, "external validation disabled");

             fs::remove(local);
             f.invoke(c, p, 3);

             write(local, "validate_external_dependencies = \"false\"\n");
             contains(f.invoke(c, p, 2).err, "must be true or false");
         }},

        {"cache_without_recursive_include_scan",
         [](Fixture &f) {
             auto p = f.source("int main(){return 0;}\n");
             for (int i = 0; i < 20001; ++i) {
                 fs::create_directory(f.scripts /
                                      ("unused-" + std::to_string(i)));
             }

             for (const auto &c : compilers) {
                 for (const Args &flags :
                      std::vector<Args>{{"--no-pch", "--verbose"},
                                        {"--pch-default", "--verbose"}}) {
                     auto first = f.invoke(c, p, 0, flags);
                     excludes(first.err, "BYPASS");

                     auto second = f.invoke(c, p, 0, flags);
                     contains(second.err, "external validation disabled");
                     excludes(second.err, "Compiling...");
                 }
             }

             // Strict validation observes include lookups, not the
             // directories beside the script: it reuses the binary too.
             f.external();
             for (const auto &c : compilers) {
                 auto first = f.invoke(c, p);
                 excludes(first.err, "BYPASS");
                 excludes(first.err, "exceeds");
                 auto second = f.invoke(c, p);
                 contains(second.err, "Binary cache: HIT");
                 excludes(second.err, "Compiling...");
             }
         }},

        {"direct_hit_without_installed_compiler",
         [](Fixture &f) {
             auto c = f.root / "compiler";
             fs::create_symlink(compilers[0], c);
             auto p = f.source("int main(){return 0;}\n");
             f.invoke(c, p);
             fs::remove(c);
             contains(f.invoke(c, p).err, "external validation disabled");
             f.invoke(c, p, 127, {"--no-pch", "--rebuild"});
         }},

        {"pch_reuse_rebuild_and_syntax",
         [](Fixture &f) {
             auto p = f.source("int main(){return 0;}\n");
             for (auto &c : compilers) {
                 contains(f.invoke(c, p, 0, {"--pch-default", "--verbose"}).err,
                          "PCH: MISS");
                 contains(f.invoke(c, p, 0, {"--pch-default", "--verbose"}).err,
                          "Binary cache: HIT");
                 contains(f.invoke(c, p, 0,
                                   {"--pch-default", "--verbose", "--rebuild"})
                              .err,
                          "PCH: HIT");

                 write(p, "int main(){syntax error;}\n");
                 auto bad = f.invoke(c, p, 1, {"--pch-default", "--verbose"});
                 contains(bad.err, "PCH: HIT");
                 excludes(bad.err, "PCH rejected");

                 write(p, "int main(){return 0;}\n");
                 contains(
                     f.invoke(c, p, 0,
                              {"--pch-default", "--verbose", "--rebuild-pch"})
                         .err,
                     "PCH: MISS");
             }
         }},

        {"pch_is_opt_in_and_cli_overrides_config",
         [](Fixture &f) {
             auto p = f.source("int main(){return 0;}\n");
             auto local = p.string() + ".cxx.conf";
             write(f.scripts / "prefix.hpp", "#include <vector>\n");
             for (auto &c : compilers) {
                 fs::remove(local);
                 contains(f.invoke(c, p, 0, {"--verbose", "--rebuild"}).err,
                          "PCH: OFF");

                 write(local, "pch = true\npch_header = \"prefix.hpp\"\n");
                 contains(f.invoke(c, p, 0, {"--verbose", "--rebuild"}).err,
                          "PCH: MISS");
                 contains(
                     f.invoke(c, p, 0, {"--no-pch", "--verbose", "--rebuild"})
                         .err,
                     "PCH: OFF");

                 write(local,
                       "pch = false\npch_header = \"does-not-exist.hpp\"\n");
                 contains(f.invoke(c, p, 0,
                                   {"--pch-default", "--verbose", "--rebuild"})
                              .err,
                          "PCH: MISS");
                 f.invoke(c, p, 2, {"--no-pch", "--rebuild-pch"});
             }
         }},

        {"custom_pch_and_corruption",
         [](Fixture &f) {
             f.external();
             auto h = f.scripts / "prefix.hpp";
             auto p = f.source("int main(){return VALUE;}\n");
             for (auto &c : compilers) {
                 Args flags = {"--verbose", "--pch", h};
                 write(h, "#define VALUE 3\n");
                 f.invoke(c, p, 3, flags);

                 write(h, "#define VALUE 6\n");
                 f.invoke(c, p, 6, flags);

                 for (auto &a : files(f.root / "cache/cxx_execute/pch")) {
                     if (a.extension() == ".pch" || a.extension() == ".gch") {
                         write(a, "corrupt");
                     }
                 }

                 flags.emplace_back("--rebuild");
                 f.invoke(c, p, 6, flags);
             }
         }},

        {"pch_input_validation_matrix",
         [](Fixture &f) {
             // Launcher validation of PCH inputs, independent of what each
             // compiler checks: GCC never checks the inputs of a .gch;
             // Clang compares size and second-resolution mtime.
             f.external();
             auto dir = f.scripts / "pchdeps";
             auto prefix = dir / "prefix.hpp";
             auto first = dir / "first.hpp"; // transitive: via middle.hpp
             auto link = dir / "value.hpp";  // symlink selecting the value
             auto p = f.source("int main(){return VALUE;}\n");
             auto set_time = [](const fs::path &file, fs::file_time_type t) {
                 fs::last_write_time(file, t);
             };
             for (auto &c : compilers) {
                 fs::remove_all(dir);
                 write(prefix, "#include \"middle.hpp\"\n");
                 write(dir / "middle.hpp", "#include \"value.hpp\"\n");
                 write(first, "#define VALUE 1\n");
                 write(dir / "second.hpp", "#define VALUE 9\n");
                 fs::create_symlink("first.hpp", link);
                 Args flags = {"--verbose", "--pch", prefix};
                 Args rebuild = {"--verbose", "--rebuild", "--pch", prefix};
                 contains(f.invoke(c, p, 1, flags).err, "PCH: MISS");
                 contains(f.invoke(c, p, 1, rebuild).err, "PCH: HIT");

                 // Identical content after touch (checkout, restore): the
                 // metadata is refreshed and neither the launcher nor the
                 // compiler discards the PCH.
                 set_time(first, fs::last_write_time(first) + 3s);
                 auto r = f.invoke(c, p, 1, rebuild);
                 contains(r.err, "PCH: HIT");
                 excludes(r.err, "PCH rejected");

                 // Different content, same size and same mtime: invisible
                 // to both compilers' own checks.
                 auto stamp = fs::last_write_time(first);
                 write(first, "#define VALUE 2\n");
                 set_time(first, stamp);
                 contains(f.invoke(c, p, 2, flags).err, "PCH: MISS");

                 // Timestamp moved back.
                 write(first, "#define VALUE 3\n");
                 set_time(first, stamp - 1h);
                 contains(f.invoke(c, p, 3, flags).err, "PCH: MISS");

                 // Replaced by rename with different content.
                 write(dir / "next.hpp", "#define VALUE 4\n");
                 fs::rename(dir / "next.hpp", first);
                 contains(f.invoke(c, p, 4, flags).err, "PCH: MISS");

                 // Symlink retargeted to a file with the same metadata age.
                 fs::remove(link);
                 fs::create_symlink("second.hpp", link);
                 contains(f.invoke(c, p, 9, flags).err, "PCH: MISS");

                 // Transitive header removed: never a stale PCH hit.
                 fs::remove(dir / "second.hpp");
                 r = f.invoke(c, p, 1, flags);
                 excludes(r.err, "PCH: HIT");
                 write(dir / "second.hpp", "#define VALUE 8\n");
                 contains(f.invoke(c, p, 8, flags).err, "PCH: MISS");

                 // Replaced by rename with identical content (new inode).
                 // The directory changed too, which external validation
                 // treats as a miss; direct mode validates only the PCH's
                 // inputs and keeps it.
                 write(f.root / "config/cxx_execute/config.conf",
                       "validate_external_dependencies = false\n");
                 f.invoke(c, p, 8, rebuild);
                 write(dir / "next.hpp", "#define VALUE 8\n");
                 fs::rename(dir / "next.hpp", dir / "second.hpp");
                 r = f.invoke(c, p, 8, rebuild);
                 contains(r.err, "PCH: HIT");
                 excludes(r.err, "PCH rejected");
                 f.external();
             }
         }},

        {"pch_search_directory_shadowing",
         [](Fixture &f) {
             // A header created earlier in the search path changes what the
             // PCH would include, even though no recorded input changed.
             f.external();
             auto a = f.scripts / "first";
             auto b = f.scripts / "second";
             fs::create_directories(a);
             auto prefix = f.scripts / "prefix.hpp";
             write(prefix, "#include <select.hpp>\n");
             write(b / "select.hpp", "#define VALUE 1\n");
             auto p = f.source("int main(){return VALUE;}\n");
             Args flags = {"--verbose", "--pch", prefix,
                           "--cppflag=-I" + a.string(),
                           "--cppflag=-I" + b.string()};
             for (auto &c : compilers) {
                 fs::remove(a / "select.hpp");
                 f.invoke(c, p, 1, flags);
                 write(a / "select.hpp", "#define VALUE 2\n");
                 contains(f.invoke(c, p, 2, flags).err, "PCH: MISS");
             }
         }},

        {"pch_input_changed_during_construction",
         [](Fixture &f) {
             // A native wrapper runs the real compiler for the PCH and then
             // rewrites a header it read, before the launcher inspects the
             // result: the PCH holds VALUE 1 while the file says VALUE 2.
             auto dep = f.scripts / "dep.hpp";
             auto prefix = f.scripts / "prefix.hpp";
             write(prefix, "#include \"dep.hpp\"\n");
             auto p = f.source("int main(){return VALUE;}\n");
             for (std::size_t i = 0; i < compilers.size(); ++i) {
                 const auto &c = compilers[i];
                 auto done = f.root / ("rewritten-" + std::to_string(i));
                 auto wrapper = f.root / ("wrapper-" + std::to_string(i));
                 auto source = f.source(
                     "#include <cstring>\n#include <fstream>\n"
                     "#include <sys/wait.h>\n#include <unistd.h>\n"
                     "int main(int argc, char **argv) {\n"
                     "  bool header = false;\n"
                     "  for (int i = 1; i < argc; ++i)\n"
                     "    header |= std::strcmp(argv[i], \"c++-header\") == "
                     "0;\n"
                     "  argv[0] = const_cast<char *>(" +
                         Json::quote(c) +
                         ");\n"
                         "  if (!header || access(" +
                         Json::quote(done.string()) +
                         ", F_OK) == 0) { execv(argv[0], argv); return 127; }\n"
                         "  pid_t pid = fork();\n"
                         "  if (pid == 0) { execv(argv[0], argv); _exit(127); "
                         "}\n"
                         "  int status = 0;\n"
                         "  waitpid(pid, &status, 0);\n"
                         "  std::ofstream(" +
                         Json::quote(dep.string()) +
                         ") << \"#define VALUE 2\\n\";\n"
                         "  std::ofstream(" +
                         Json::quote(done.string()) +
                         ") << 1;\n"
                         "  return WIFEXITED(status) ? WEXITSTATUS(status) : "
                         "1;\n"
                         "}\n",
                     "wrapper.cpp");
                 checked({compilers[0], source, "-o", wrapper});
                 fs::remove(source);
                 write(dep, "#define VALUE 1\n");

                 Args flags = {"--verbose", "--pch", prefix};
                 auto r = f.invoke(wrapper, p, 2, flags);
                 contains(r.err, "changed during construction");
                 require(fs::exists(done), "wrapper did not rewrite");
                 contains(f.invoke(wrapper, p, 2, flags).err, "PCH: MISS");
                 Args rebuild = {"--verbose", "--rebuild", "--pch", prefix};
                 contains(f.invoke(wrapper, p, 2, rebuild).err, "PCH: HIT");
             }
         }},

        {"search_order_and_locations",
         [](Fixture &f) {
             write(f.root / "local.hpp", "#define VALUE 90\n");
             write(f.scripts / "local.hpp", "#define VALUE 12\n");
             auto p = f.source(
                 "#!/usr/bin/env -S cxx_execute\n#include "
                 "\"local.hpp\"\n#include <cstdio>\n#include "
                 "<source_location>\nint main(){auto "
                 "l=std::source_location::current();std::printf(\"%d|%s|%d|%s|%"
                 "u\",VALUE,__FILE__,__LINE__,l.file_name(),l.line());}\n",
                 "a \"ação\"\nfile.cpp");
             for (auto &c : compilers) {
                 auto r = f.invoke(c, p);
                 require(r.out ==
                             "12|" + p.string() + "|5|" + p.string() + "|5",
                         r.out);
                 contains(f.invoke(c, p).err, "Binary cache: HIT");
             }
         }},

        {"flags_config_and_environment",
         [](Fixture &f) {
             write(f.root / "config/cxx_execute/config.conf",
                   "cxxflags = [\"-DVALUE=1\"]\npch = false\n");
             auto p = f.source("int main(){return VALUE;}\n");
             write(p.string() + ".cxx.conf",
                   "cppflags = [\"-UVALUE\", \"-DVALUE=2\"]\n");
             for (auto &c : compilers) {
                 f.invoke(c, p, 2, {"--verbose"});
                 Env e = {{"CXXFLAGS", "-UVALUE -DVALUE=3"}};
                 f.invoke(c, p, 3, {"--verbose"}, {}, "", e);
                 f.invoke(c, p, 4, {"--cppflag=-UVALUE", "--cppflag=-DVALUE=4"},
                          {}, "", e);
             }

             write(f.root / "config/cxx_execute/config.conf",
                   "unknown = true\n");
             f.invoke(compilers[0], p, 2);
         }},

        {"failures_and_reserved_options",
         [](Fixture &f) {
             auto p = f.source("int main(){invalid syntax}\n");
             for (auto &c : compilers) {
                 f.invoke(c, p, 1);
                 f.invoke(c, p, 2, {"--cxxflag=-o"});
                 f.invoke(c, p, 2, {"--no-pch"}, {}, "",
                          {{"CXXFLAGS", "\"unterminated"}});
             }

             f.invoke("/nonexistent/compiler", p, 127);
             write(p, "extern int missing();int main(){return missing();}\n");
             f.invoke(compilers[0], p, 1);
         }},

        {"concurrency_and_clean",
         [](Fixture &f) {
             auto p = f.source("int main(){return 0;}\n");
             for (auto &c : compilers) {
                 std::vector<std::future<Result>> futures;
                 futures.reserve(6);
                 for (int i = 0; i < 6; ++i) {
                     futures.push_back(std::async(
                         std::launch::async, [&] { return f.invoke(c, p); }));
                 }

                 int count = 0;
                 for (auto &x : futures) {
                     count +=
                         x.get().err.find("Compiling...") != std::string::npos;
                 }
                 require(count == 1, "Expected exactly one compilation");
             }

             contains(checked({exe, "cache", "stats"}, f.env).out, "Total:");
             checked({exe, "cache", "clean"}, f.env);
             require(
                 files(f.root / "cache/cxx_execute/binaries", ".bin").empty(),
                 "Cache not cleaned");
         }},

        {"negative_include_query_bypasses_cache",
         [](Fixture &f) {
             // Assemble the probe name so fixture text does not disable
             // caching of the harness itself under the conservative scanner.
             auto p = f.source("#if __has_"
                               "include(\"optional.hpp\")\n#include "
                               "\"optional.hpp\"\n#else\n#define VALUE "
                               "1\n#endif\nint main(){return VALUE;}\n");
             for (auto &c : compilers) {
                 fs::remove(f.scripts / "optional.hpp");
                 contains(f.invoke(c, p, 1).err, "BYPASS");
                 write(f.scripts / "optional.hpp", "#define VALUE 2\n");
                 f.invoke(c, p, 2);
             }
         }},

        {"shebang_and_program_options",
         [](Fixture &f) {
             fs::create_directories(f.root / "bin");
             fs::create_symlink(exe, f.root / "bin/cxx_execute");
             auto p =
                 f.source("#!/usr/bin/env -S cxx_execute --no-pch\n#include "
                          "<cstring>\nint main(int n,char** a){return n==2 && "
                          "std::strcmp(a[1],\"--version\")==0 ? 7:8;}\n");
             chmod(p.c_str(), 0700);
             for (auto &c : compilers) {
                 auto e = f.env;
                 e["CXX"] = c;
                 e["PATH"] = (f.root / "bin").string() + ":" + e["PATH"];
                 auto r = run({p, "--version"}, e);
                 require(r.code == 7, r.err);
             }
         }},

        {"static_library_change_and_link_only_flags",
         [](Fixture &f) {
             f.external();
             auto src = f.scripts / "library.cpp";
             auto obj = f.scripts / "library.o";
             auto lib = f.scripts / "libvalue.a";
             auto p =
                 f.source("extern int value();int main(){return value();}\n");
             for (auto &c : compilers) {
                 for (int v : {9, 10}) {
                     write(src,
                           "int value(){return " + std::to_string(v) + ";}\n");
                     checked({c, "-c", src, "-o", obj});
                     checked({"ar", "rcs", lib, obj});
                     Args flags = {"--verbose", "--no-pch", "--lib", lib};
                     f.invoke(c, p, v, flags);
                     contains(f.invoke(c, p, v, flags).err,
                              "Binary cache: HIT");
                 }
             }

             write(p, "int main(){return 0;}\n");
             auto h = f.scripts / "prefix.hpp";
             write(h, "#include <vector>\n");
             for (auto &c : compilers) {
                 Args flags = {"--verbose", "--pch", h};
                 f.invoke(c, p, 0, flags);
                 flags.emplace_back("--ldflag=-Wl,--as-needed");
                 auto r = f.invoke(c, p, 0, flags);
                 contains(r.err, "PCH: HIT");
                 contains(r.err, "Binary cache: MISS");
             }
         }},

        {"signals_pid_and_clean_running_executable",
         [](Fixture &f) {
             auto p = f.source("#include <cstdio>\n#include <unistd.h>\nint "
                               "main(){std::printf(\"%d\\n\",getpid());std::"
                               "fflush(stdout);pause();}\n");
             Process child({exe, "--compiler", compilers[0], "--no-pch", p},
                           f.env);
             auto deadline = Clock::now() + 30s;
             while (read(child.io.path / "out").empty() && !child.poll() &&
                    Clock::now() < deadline) {
                 std::this_thread::sleep_for(10ms);
             }
             require(read(child.io.path / "out") ==
                         std::to_string(child.pid) + "\n",
                     "PID not preserved");

             auto bins = files(f.root / "cache/cxx_execute/binaries", ".bin");
             require(bins.size() == 1, "Expected one binary");
             checked({exe, "cache", "clean"}, f.env);
             require(fs::exists(bins[0]), "Clean removed running executable");

             kill(child.pid, SIGTERM);
             require(child.wait().code == -SIGTERM, "Signal status lost");
         }},

        {"no_compiler_process_on_cache_hit",
         [](Fixture &f) {
             auto tracer = which("strace");
             if (tracer.empty()) {
                 throw Skip("strace unavailable");
             }

             auto p = f.source("int main(){return 0;}\n");
             f.invoke(compilers[0], p);
             auto trace = f.root / "trace.log";
             auto r =
                 run({tracer, "-f", "-e", "trace=%file", "-o", trace, exe,
                      "--compiler", compilers[0], "--no-pch", "--verbose", p},
                     f.env, f.root);
             if (r.err.find("Operation not permitted") != std::string::npos) {
                 throw Skip("ptrace unavailable");
             }

             require(r.code == 0, r.err);
             contains(r.err, "Binary cache: HIT");
             auto s = read(trace);
             for (const auto *bad :
                  {"/usr/include", "/metadata/compiler-", "/metadata/bin-"}) {
                 excludes(s, bad);
             }
             for (const auto *call : {"execve(", "execveat("}) {
                 size_t n = 0;
                 size_t pos = 0;
                 while ((pos = s.find(call, pos)) != std::string::npos) {
                     ++n;
                     ++pos;
                 }
                 require(n == 1, s);
             }
         }},

        {"new_header_shadows_previous_search_result",
         [](Fixture &f) {
             f.external();
             auto a = f.scripts / "first";
             auto b = f.scripts / "second";
             fs::create_directories(a);
             write(b / "select.hpp", "#define VALUE 1\n");
             auto p =
                 f.source("#include <select.hpp>\nint main(){return VALUE;}\n");
             Args flags = {"--no-pch", "--verbose", "--cppflag=-I" + a.string(),
                           "--cppflag=-I" + b.string()};
             for (auto &c : compilers) {
                 fs::remove(a / "select.hpp");
                 f.invoke(c, p, 1, flags);
                 write(a / "select.hpp", "#define VALUE 2\n");
                 contains(f.invoke(c, p, 2, flags).err, "Binary cache: MISS");
             }
         }},

        {"include_lookup_controls",
         [](Fixture &f) {
             // Strict reuse follows the include lookups, not directory
             // listings: each change that alters a lookup recompiles, an
             // unrelated one does not.
             f.external();
             auto a = f.scripts / "a", b = f.scripts / "b", c = f.scripts / "c";
             auto p = f.source("#include <lib/x.hpp>\n"
                               "#include <n.hpp>\n"
                               "#define PICK <lib/y.hpp>\n"
                               "#include PICK\n"
                               "int main(){return X + N + Y;}\n");
             Args flags = {"--no-pch", "--verbose", "--cppflag=-I" + a.string(),
                           "--cppflag=-I" + b.string(),
                           "--cppflag=-I" + c.string()};
             for (auto &compiler : compilers) {
                 fs::remove_all(a);
                 fs::remove_all(b);
                 fs::remove_all(c);
                 fs::create_directories(a);
                 // x.hpp: found in b, includes "common.hpp" found in b too
                 // (its own directory has none).
                 write(b / "lib/x.hpp", "#include \"common.hpp\"\n"
                                        "#define X (1 + COMMON)\n");
                 write(b / "common.hpp", "#define COMMON 0\n");
                 // n.hpp: a's continues the search past a.
                 write(a / "n.hpp", "#include_next <n.hpp>\n");
                 write(c / "n.hpp", "#define N 10\n");
                 write(c / "lib/y.hpp", "#define Y 20\n");
                 auto expect = [&](int code, const std::string &status) {
                     auto r = f.invoke(compiler, p, code, flags);
                     contains(r.err, "Binary cache: " + status);
                     return r;
                 };
                 expect(31, "MISS");
                 expect(31, "HIT");

                 // Unrelated: new projects beside the script.
                 for (int i = 0; i < 50; ++i) {
                     write(f.scripts / ("other-" + std::to_string(i)) /
                               "src/main.cpp",
                           "int main(){}\n");
                 }
                 write(a / "unrelated.hpp", "\n");
                 expect(31, "HIT");

                 // Independent scripts beside it (a folder of small
                 // programs, not a project): creating, saving (an editor's
                 // rename over the file) and running them changes nothing.
                 auto sibling =
                     f.source("int main(){return 7;}\n", "sibling.cpp");
                 f.invoke(compiler, sibling, 7, flags);
                 write(f.scripts / "sibling.cpp.tmp",
                       "int main(){return 8;}\n");
                 fs::rename(f.scripts / "sibling.cpp.tmp", sibling);
                 f.invoke(compiler, sibling, 8, flags);
                 expect(31, "HIT");
                 contains(f.invoke(compiler, sibling, 8, flags).err,
                          "Binary cache: HIT");

                 // A header created earlier in the search path, below a
                 // directory that did not exist.
                 write(a / "lib/x.hpp", "#define X 2\n");
                 expect(32, "MISS");
                 // ... and removed again.
                 fs::remove(a / "lib/x.hpp");
                 expect(31, "MISS");
                 expect(31, "HIT");

                 // The includer's own directory comes first for "...".
                 write(b / "lib/common.hpp", "#define COMMON 3\n");
                 expect(34, "MISS");

                 // A transitive dependency changes (a package update).
                 write(b / "lib/common.hpp", "#define COMMON 4\n");
                 expect(35, "MISS");

                 // #include_next: a header appears between a and c.
                 write(b / "n.hpp", "#define N 40\n");
                 expect(65, "MISS");

                 // A macro-named include is shadowed like a literal one.
                 write(b / "lib/y.hpp", "#define Y 50\n");
                 expect(95, "MISS");

                 // A symlinked directory is retargeted.
                 fs::remove(b / "lib/y.hpp");
                 fs::remove_all(a / "lib");
                 write(f.scripts / "v1/y.hpp", "#define Y 60\n");
                 write(f.scripts / "v2/y.hpp", "#define Y 70\n");
                 fs::create_directory_symlink(f.scripts / "v1", a / "lib");
                 expect(105, "MISS");
                 expect(105, "HIT");
                 fs::remove(a / "lib");
                 fs::create_directory_symlink(f.scripts / "v2", a / "lib");
                 expect(115, "MISS");
                 fs::remove(a / "lib");
                 fs::remove_all(f.scripts / "v1");
                 fs::remove_all(f.scripts / "v2");
             }
         }},

        {"cache_security_and_incomplete_artifact",
         [](Fixture &f) {
             auto p = f.source("int main(){return 0;}\n");
             f.invoke(compilers[0], p);
             auto bin =
                 files(f.root / "cache/cxx_execute/binaries", ".bin").at(0);
             write(bin, "partial");
             f.invoke(compilers[0], p);

             auto dir = f.root / "cache/cxx_execute";
             chmod(dir.c_str(), 0750);
             f.invoke(compilers[0], p);
             chmod(dir.c_str(), 0770);
             f.invoke(compilers[0], p);

             fs::remove(bin);
             auto victim = f.root / "victim";
             write(victim, "untouched");
             fs::create_symlink(victim, bin);
             f.invoke(compilers[0], p);
             require(read(victim) == "untouched", "Symlink victim changed");
         }},

        {"cppflags_forced_header_and_cxx_extra_arguments",
         [](Fixture &f) {
             auto h = f.scripts / "forced header.hpp";
             write(h, "#define VALUE 13\n");
             auto p = f.source("int main(){return VALUE;}\n");
             for (auto &c : compilers) {
                 f.invoke(c, p, 13, {"--no-pch"}, {}, "",
                          {{"CPPFLAGS", "-include \"" + h.string() + "\""}});

                 auto e = f.env;
                 e["CXX"] = "\"" + c + "\" -DVALUE=14";
                 auto r = run({exe, "--no-pch", p}, e);
                 require(r.code == 14, r.err);
             }
         }},

        {"forced_declarations_and_pthread_with_pch",
         [](Fixture &f) {
             auto h = f.scripts / "forced.hpp";
             write(h, "inline int value(){return 19;}\n");
             auto p = f.source("int main(){return value();}\n");
             for (auto &c : compilers) {
                 Env e = {{"CPPFLAGS", "-include \"" + h.string() + "\""},
                          {"LDLIBS", "-pthread"}};
                 f.invoke(c, p, 19, {"--pch-default", "--verbose"}, {}, "", e);
                 contains(f.invoke(c, p, 19,
                                   {"--pch-default", "--verbose", "--rebuild"},
                                   {}, "", e)
                              .err,
                          "PCH: HIT");
             }
         }},

        {"compiler_rejects_incompatible_pch_and_recovers_once",
         [](Fixture &f) {
             auto h = f.scripts / "prefix.hpp";
             write(h, "#include <vector>\n");
             auto p = f.source("int main(){return 0;}\n");
             for (auto &c : compilers) {
                 Args flags = {"--verbose", "--pch", h};
                 f.invoke(c, p, 0, flags);

                 std::vector<fs::path> candidates;
                 for (auto &x : files(f.root / "cache/cxx_execute/pch")) {
                     if (x.filename() == "manifest") {
                         candidates.push_back(x);
                     }
                 }
                 auto meta = *std::ranges::max_element(
                     candidates, [](auto &a, auto &b) {
                         return fs::last_write_time(a) < fs::last_write_time(b);
                     });
                 fs::path artifact;
                 for (auto &x : files(meta.parent_path())) {
                     if (x.extension() == ".pch" || x.extension() == ".gch") {
                         artifact = x;
                     }
                 }

                 require(!artifact.empty(), "Missing PCH");
                 checked({c, "-std=c++23", "-O2", "-x", "c++-header",
                          meta.parent_path() / "source.hpp", "-o", artifact});
                 chmod(artifact.c_str(), 0600);

                 // Rewrite the artifact's record (cache format 2) so the
                 // launcher accepts it and only the compiler can reject it.
                 auto data = unpack(read(meta));
                 for (size_t i = 2; i < data.size(); ++i) {
                     auto rec = unpack(data[i]);
                     if (rec[0] == "f" && rec[1] == artifact.string()) {
                         struct stat st{};
                         require(stat(artifact.c_str(), &st) == 0,
                                 "stat failed");
                         std::string stamp(1, '\1');
                         auto put = [&](uint64_t v, int bytes) {
                             for (int b = 0; b < bytes; ++b) {
                                 stamp.push_back(char((v >> (8 * b)) & 255));
                             }
                         };
                         put(st.st_dev, 8);
                         put(st.st_ino, 8);
                         put(st.st_size, 8);
                         put(st.st_mode, 4);
                         put(st.st_mtim.tv_sec, 8);
                         put(st.st_mtim.tv_nsec, 4);
                         put(st.st_ctim.tv_sec, 8);
                         put(st.st_ctim.tv_nsec, 4);
                         rec[2] = stamp;
                         std::string digest;
                         auto hex = sha256(artifact);
                         for (size_t h = 0; h < hex.size(); h += 2) {
                             digest.push_back(char(
                                 std::stoi(hex.substr(h, 2), nullptr, 16)));
                         }
                         rec[4] = digest;
                         data[i] = pack(rec);
                     }
                 }

                 write(meta, pack(data));

                 flags.emplace_back("--rebuild");
                 auto r = f.invoke(c, p, 0, flags);
                 contains(r.err, "PCH rejected");
                 require(r.err.find("PCH rejected", r.err.find("PCH rejected") +
                                                        1) == std::string::npos,
                         r.err);
             }
         }},

        {"compiler_identity_change_and_cache_quota",
         [](Fixture &f) {
             f.external();
             auto gcc = which("g++");
             if (gcc.empty()) {
                 throw Skip("GCC required");
             }

             auto c = f.root / "g++";
             fs::copy_file(gcc, c);
             auto helper =
                 first_line(checked({gcc, "-print-prog-name=cc1plus"}).out);
             auto runtime =
                 first_line(checked({gcc, "-print-file-name=crtbegin.o"}).out);
             Env e = {{"COMPILER_PATH", fs::canonical(helper).parent_path()},
                      {"LIBRARY_PATH", fs::canonical(runtime).parent_path()}};
             auto p = f.source("int main(){return 0;}\n");
             f.invoke(c, p, 0, {"--no-pch", "--verbose"}, {}, "", e);
             contains(
                 f.invoke(c, p, 0, {"--no-pch", "--verbose"}, {}, "", e).err,
                 "Binary cache: HIT");

             {
                 std::ofstream out(c, std::ios::app | std::ios::binary);
                 out << "cxx_execute identity test";
             }
             contains(
                 f.invoke(c, p, 0, {"--no-pch", "--verbose"}, {}, "", e).err,
                 "Binary cache: MISS");

             auto cache = f.root / "cache/cxx_execute";
             auto orphan = cache / "temporary/job-abandoned";
             write(orphan / ".lease", "");
             write(orphan / "partial", "partial");
             checked({exe, "cache", "clean"}, f.env);
             require(!fs::exists(orphan), "Orphan retained");
             require(files(cache / "metadata").empty(), "Metadata retained");
         }},

        {"space_directory_relative_name_environment_and_permissions",
         [](Fixture &f) {
             auto dir = f.root / "directory with spaces";
             write(dir / "local.hpp", "#define VALUE 7\n");
             auto p = dir / "-ação.cpp";
             write(p, "#include \"local.hpp\"\n#include <cstdlib>\n#include "
                      "<cstdio>\n#include <unistd.h>\nint main(){char "
                      "cwd[4096];getcwd(cwd,sizeof "
                      "cwd);std::printf(\"%s|%s|%d\",cwd,std::getenv(\"SCRIPT_"
                      "TEST_ENV\"),VALUE);}\n");
             for (auto &c : compilers) {
                 auto r = f.invoke(c, p.filename(), 0, {"--no-pch", "--"}, {},
                                   "", {{"SCRIPT_TEST_ENV", "preserved"}}, dir);
                 require(r.out == dir.string() + "|preserved|7", r.out);
             }

             if (geteuid() != 0) {
                 chmod(p.c_str(), 0);
                 f.invoke(compilers[0], p, 2);
                 chmod(p.c_str(), 0600);
             }
         }},

        {"library_search_paths_in_compile_flags",
         [](Fixture &f) {
             f.external();
             auto a = f.root / "first library";
             auto b = f.root / "second library";
             fs::create_directories(a);
             fs::create_directories(b);
             auto src = f.root / "lib.cpp";
             auto obj = f.root / "lib.o";
             auto p =
                 f.source("extern int value();int main(){return value();}\n");
             for (auto &c : compilers) {
                 fs::remove(a / "libvalue.a");
                 Args flags = {"--no-pch", "--verbose",
                               "--cxxflag=-L" + a.string(),
                               "--cxxflag=-L" + b.string(), "--lib=-lvalue"};
                 int v = 0;
                 for (const auto &dir : {b, a}) {
                     ++v;
                     write(src,
                           "int value(){return " + std::to_string(v) + ";}\n");
                     checked({c, "-c", src, "-o", obj});
                     checked({"ar", "rcs", dir / "libvalue.a", obj});
                     contains(f.invoke(c, p, v, flags).err,
                              "Binary cache: MISS");
                 }
             }
         }},

        {"pch_relative_search_paths_follow_cwd",
         [](Fixture &f) {
             auto h = f.scripts / "prefix.hpp";
             write(h, "#include <value.hpp>\n");
             auto p = f.source("int main(){return VALUE;}\n");
             Args flags = {"--verbose", "--pch", h, "--cppflag=-Iinclude"};
             for (int i : {1, 2}) {
                 write(f.root / std::to_string(i) / "include/value.hpp",
                       "#define VALUE " + std::to_string(i) + "\n");
             }
             for (auto &c : compilers) {
                 for (int i : {1, 2}) {
                     f.invoke(c, p, i, flags, {}, "", {},
                              f.root / std::to_string(i));
                 }
             }
         }},

        {"clean_during_distinct_compilations",
         [](Fixture &f) {
             std::vector<std::future<Result>> futures;
             for (int i = 0; i < 4; ++i) {
                 auto p =
                     f.source("int main(){return " + std::to_string(i) + ";}\n",
                              "parallel-" + std::to_string(i) + ".cpp");
                 futures.push_back(std::async(std::launch::async, [&, p, i] {
                     return f.invoke(compilers[0], p, i);
                 }));
             }

             while (std::ranges::any_of(futures, [](auto &x) {
                 return x.wait_for(0s) != std::future_status::ready;
             })) {
                 checked({exe, "cache", "clean"}, f.env);
                 std::this_thread::sleep_for(50ms);
             }

             for (auto &x : futures) {
                 x.get();
             }
         }},

        {"clang_implicit_configuration_disables_reuse",
         [](Fixture &f) {
             f.external();
             auto original = which("clang++");
             if (original.empty()) {
                 throw Skip("Clang required");
             }

             auto dir = f.root / "toolchain/bin";
             fs::create_directories(dir);
             auto c = dir / "clang++";
             fs::copy_file(original, c);
             Env e = {
                 {"LD_LIBRARY_PATH",
                  (fs::canonical(original).parent_path().parent_path() / "lib")
                          .string() +
                      ":" + f.env["LD_LIBRARY_PATH"]}};
             auto p = f.source("#ifndef VALUE\n#define VALUE 1\n#endif\nint "
                               "main(){return VALUE;}\n");
             f.invoke(c, p, 1, {"--no-pch", "--verbose"}, {}, "", e);
             contains(
                 f.invoke(c, p, 1, {"--no-pch", "--verbose"}, {}, "", e).err,
                 "Binary cache: HIT");

             for (int v : {2, 3}) {
                 write(dir / "clang++.cfg",
                       "-DVALUE=" + std::to_string(v) + "\n");
                 contains(
                     f.invoke(c, p, v, {"--no-pch", "--verbose"}, {}, "", e)
                         .err,
                     "BYPASS");
             }
         }},

        {"discovery_identity_independent_of_jobs",
         [](Fixture &f) {
             // The binary key includes the toolchain identity: a hit after
             // rediscovery proves that concurrent probes and hashing merge
             // deterministically.
             f.external();
             auto p = f.source("int main(){return 0;}\n");
             auto metadata = f.root / "cache/cxx_execute/metadata";
             for (auto &c : compilers) {
                 f.invoke(c, p, 0, {"--no-pch", "--verbose", "--jobs=1"});
                 for (const auto *jobs : {"--jobs=8", "--jobs=auto"}) {
                     for (auto &m : files(metadata)) {
                         if (m.filename().string().starts_with("compiler-")) {
                             fs::remove(m);
                         }
                     }
                     auto r =
                         f.invoke(c, p, 0, {"--no-pch", "--verbose", jobs});
                     contains(r.err, "identity MISS");
                     contains(r.err, "Binary cache: HIT");
                 }
             }
             contains(f.invoke(compilers[0], p, 2, {"--jobs=0"}).err,
                      "jobs must be auto");
         }},

        {"compiler_identity_shared_across_directories",
         [](Fixture &f) {
             // The script's directory is not part of the toolchain's
             // identity: a script in another directory (or run from another
             // working directory) reuses it, and still finds its own
             // quoted headers first.
             auto script = [&](const std::string &dir, int value) {
                 write(f.scripts / dir / "local.hpp",
                       "#define VALUE " + std::to_string(value) + "\n");
                 return f.source("#include \"local.hpp\"\n"
                                 "int main(){return VALUE;}\n",
                                 dir + "/script.cpp");
             };
             auto a = script("a", 3);
             auto b = script("b", 4);
             auto elsewhere = f.root / "elsewhere";
             fs::create_directories(elsewhere);
             for (auto &c : compilers) {
                 f.invoke(c, a, 3);
                 auto r = f.invoke(c, b, 4);
                 contains(r.err, "identity HIT");
                 r = f.invoke(c, a, 3, {"--no-pch", "--verbose", "--rebuild"},
                              {}, "", {}, elsewhere);
                 contains(r.err, "identity HIT");
             }

             // A relative path in the flags is read from the working
             // directory, which then joins the identity.
             for (int v : {5, 6}) {
                 write(f.root / ("cwd" + std::to_string(v)) / "inc/v.hpp",
                       "#define V " + std::to_string(v) + "\n");
             }
             auto relative = f.source("#include <v.hpp>\n"
                                      "int main(){return V;}\n",
                                      "relative.cpp");
             for (auto &c : compilers) {
                 for (int v : {5, 6}) {
                     auto r = f.invoke(c, relative, v,
                                       {"--no-pch", "--verbose", "--rebuild",
                                        "--cppflag=-Iinc"},
                                       {}, "", {},
                                       f.root / ("cwd" + std::to_string(v)));
                     contains(r.err, "identity MISS");
                 }
             }

             // So does a relative PATH entry: the compiler found may differ.
             auto path = "bin:" + f.env["PATH"];
             for (auto &c : compilers) {
                 for (const auto &dir : {"cwd5", "cwd6"}) {
                     auto r = f.invoke(c, a, 3,
                                       {"--no-pch", "--verbose", "--rebuild"},
                                       {}, "", {{"PATH", path}}, f.root / dir);
                     contains(r.err, "identity MISS");
                 }
             }
         }},

        {"toolchain_files_shared_across_flags",
         [](Fixture &f) {
             // Other flags need their own probes, but not a second hash of
             // unchanged toolchain files; a changed file is hashed again.
             auto gcc = which("g++");
             if (gcc.empty()) {
                 throw Skip("GCC required");
             }
             auto c = f.root / "g++";
             fs::copy_file(gcc, c);
             auto helper =
                 first_line(checked({gcc, "-print-prog-name=cc1plus"}).out);
             auto runtime =
                 first_line(checked({gcc, "-print-file-name=crtbegin.o"}).out);
             Env e = {{"COMPILER_PATH", fs::canonical(helper).parent_path()},
                      {"LIBRARY_PATH", fs::canonical(runtime).parent_path()}};
             auto p = f.source("int main(){return 0;}\n");
             auto run = [&](const std::string &level) {
                 return f
                     .invoke(c, p, 0,
                             {"--no-pch", "--verbose", "--rebuild",
                              "--cxxflag=" + level},
                             {}, "", e)
                     .err;
             };
             auto first = run("-O0");
             contains(first, "identity MISS");
             contains(first, " 0 reused");
             auto other = run("-O1");
             contains(other, "identity MISS");
             contains(other, "Toolchain files: 0 hashed");

             {
                 std::ofstream out(c, std::ios::app | std::ios::binary);
                 out << "cxx_execute identity test";
             }
             auto changed = run("-O2");
             contains(changed, "Toolchain files: 1 hashed");
             contains(changed, "Binary cache: MISS");
             // -O1's identity is stale; its rediscovery finds the driver
             // hashed by -O2.
             auto again = run("-O1");
             contains(again, "identity MISS");
             contains(again, "Toolchain files: 0 hashed");
         }},

        {"amortized_cache_collection",
         [](Fixture &f) {
             // A build collects the cache only when enough was published
             // since the last collection, when it is a day old, or when
             // that state is missing or invalid; a hit never does.
             write(f.root / "config/cxx_execute/config.conf",
                   "cache_size_mb = 1\n");
             const std::uint64_t share = 1024 * 1024 / 16;
             auto cache = f.root / "cache/cxx_execute";
             auto state = cache / "metadata" / "collection";
             auto now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
             auto set_state = [&](std::uint64_t bytes, std::int64_t time) {
                 fs::remove(state);
                 write(state, "1 " + std::to_string(bytes) + " " +
                                  std::to_string(time) + "\n");
                 // As the launcher writes it: not writable by others.
                 fs::permissions(state, fs::perms::owner_read |
                                            fs::perms::owner_write);
             };
             // An old entry that exceeds the limit: evicted only by a
             // collection.
             auto stale = cache / "binaries" / (std::string(64, 'a') + ".bin");
             auto plant = [&] {
                 write(stale, std::string(2 * 1024 * 1024, 'x'));
                 write(cache / "metadata" / ("bin-" + std::string(64, 'a')),
                       "stale");
                 fs::last_write_time(stale, fs::file_time_type::clock::now() -
                                                std::chrono::hours(48));
             };
             int value = 0;
             auto build = [&] {
                 ++value;
                 auto p = f.source("int main(){return " +
                                   std::to_string(value) + ";}\n");
                 return f.invoke(compilers[0], p, value).err;
             };

             contains(build(), "Cache collection: no valid collection state");

             plant();
             auto deferred = build();
             contains(deferred, "Cache collection: deferred (");
             require(fs::exists(stale), "collected while deferred");
             // This build's binary was added to the state.
             auto text = read(state);
             require(text.starts_with("1 ") && !text.starts_with("1 0 "),
                     "publication not recorded: " + text);

             set_state(share - 1, now);
             contains(build(), "bytes published since the last collection");
             require(!fs::exists(stale), "not collected when due");
             require(read(state).starts_with("1 0 "), "state not reset");

             plant();
             set_state(0, now - 25 * 60 * 60);
             contains(build(), "s ago");
             require(!fs::exists(stale), "not collected after a day");

             plant();
             fs::remove(state);
             write(state, "garbage\n");
             fs::permissions(state,
                             fs::perms::owner_read | fs::perms::owner_write);
             contains(build(), "no valid collection state");
             require(!fs::exists(stale), "not collected without a state");

             // A hit: no collection at all.
             auto p = f.source("int main(){return " + std::to_string(value) +
                               ";}\n");
             auto hit = f.invoke(compilers[0], p, value);
             contains(hit.err, "Binary cache: HIT");
             require(!hit.err.contains("Cache collection"), hit.err);
         }},

        {"time_trace_profiles",
         [](Fixture &f) {
             // --time-trace profiles what this run compiles, in the cache
             // (Clang) or on stderr (GCC), without changing any key: the
             // next run without it is a hit.
             auto p = f.source("int main(){return 3;}\n");
             auto profiles = f.root / "cache/cxx_execute/profiles";
             for (auto &c : compilers) {
                 auto r = f.invoke(
                     c, p, 3,
                     {"--no-pch", "--verbose", "--rebuild", "--time-trace"});
                 if (c.find("clang") != std::string::npos) {
                     contains(r.err, "Compiler profile: " + profiles.string());
                     auto traces = files(profiles);
                     require(!traces.empty(), "no profile written");
                     contains(read(traces.front()), "traceEvents");
                 } else {
                     contains(r.err, "Time variable");
                 }
                 contains(f.invoke(c, p, 3).err, "Binary cache: HIT");
             }
             checked({exe, "cache", "clean"}, f.env);
             require(!fs::exists(profiles), "profiles kept by cache clean");
         }},

        {"no_artifacts_beside_sources_and_store_excluded",
         [](Fixture &f) {
             auto p = f.source("int main(){return 0;}\n");
             auto listing = [&] {
                 Args names;
                 for (auto &e : fs::directory_iterator(f.scripts)) {
                     names.push_back(e.path().filename().string());
                 }
                 std::ranges::sort(names);
                 return names;
             };
             for (auto &c : compilers) {
                 f.invoke(c, p);
                 f.invoke(c, p, 0, {"--pch-default", "--rebuild"});
                 f.invoke(c, p, 0, {"--workspace", f.scripts.string()});
                 write(p, "int main(){syntax error}\n");
                 f.invoke(c, p, 1, {"--pch-default"});
                 write(p, "int main(){return 0;}\n");
             }
             require(listing() == Args{"script.cpp"},
                     "artifacts left beside the script");
             contains(f.invoke(compilers[0], p, 2, {"--workspace="}).err,
                      "requires a directory");
             write(f.root / "config/cxx_execute/config.conf",
                   "workspace = \"elsewhere\"\n");
             contains(f.invoke(compilers[0], p, 2).err,
                      "only allowed in script configuration");

             // Publications into a workspace store never invalidate scripts
             // whose search directories contain it.
             f.external();
             fs::create_directories(f.scripts / ".cxxexecute/objects");
             for (auto &c : compilers) {
                 f.invoke(c, p);
                 write(f.scripts / ".cxxexecute/objects" /
                           fs::path(c).filename(),
                       "artifact");
                 contains(f.invoke(c, p).err, "Binary cache: HIT");
             }
         }},

        {"cache_modes",
         [](Fixture &f) {
             auto h = f.scripts / "value.hpp";
             auto p = f.source("#include \"value.hpp\"\nint main(){return "
                               "VALUE+BASE;}\n");
             auto &c = compilers[0];
             auto bins = [&] {
                 return files(f.root / "cache/cxx_execute/binaries", ".bin")
                     .size();
             };
             auto mode = [](const char *m) {
                 return Args{"--no-pch", "--verbose",
                             std::string("--cache=") + m};
             };
             write(h, "#define VALUE 1\n#define BASE 0\n");

             // off: always compiles, never stores or reuses.
             contains(f.invoke(c, p, 1, mode("off")).err,
                      "BYPASS (binary cache disabled");
             contains(f.invoke(c, p, 1, mode("off")).err,
                      "BYPASS (binary cache disabled");
             require(bins() == 0, "--cache=off stored a binary");

             // exists without a previous build compiles like source.
             contains(f.invoke(c, p, 1, mode("exists")).err,
                      "Binary cache: MISS");
             // ... then runs that build without reading the source, even
             // after the source changed (the documented trade-off).
             write(p, "#include \"value.hpp\"\nint main(){return "
                      "VALUE+BASE+1;}\n");
             contains(f.invoke(c, p, 1, mode("exists")).err,
                      "HIT (exists: source not checked)");
             // source notices the edit; exists then follows the new build.
             contains(f.invoke(c, p, 2, mode("source")).err,
                      "Binary cache: MISS");
             f.invoke(c, p, 2, mode("exists"));
             // A hit in another mode also moves the receipt.
             write(p, "#include \"value.hpp\"\nint main(){return "
                      "VALUE+BASE;}\n");
             contains(f.invoke(c, p, 1, mode("source")).err,
                      "external validation disabled");
             f.invoke(c, p, 1, mode("exists"));
             // A missing binary is never executed: exists rebuilds.
             for (auto &b :
                  files(f.root / "cache/cxx_execute/binaries", ".bin")) {
                 fs::remove(b);
             }
             contains(f.invoke(c, p, 1, mode("exists")).err,
                      "Binary cache: MISS");
             // --rebuild bypasses exists too.
             contains(f.invoke(c, p, 1,
                               {"--no-pch", "--verbose", "--cache=exists",
                                "--rebuild"})
                          .err,
                      "Binary cache: MISS");

             // source misses a header edit; strict (CLI or config) sees it.
             write(h, "#define VALUE 5\n#define BASE 0\n");
             f.invoke(c, p, 1, mode("source"));
             f.invoke(c, p, 5, mode("strict"));
             write(h, "#define VALUE 6\n#define BASE 0\n");
             write(f.root / "config/cxx_execute/config.conf",
                   "cache = \"strict\"\n");
             f.invoke(c, p, 6);
             // The command line overrides the configuration.
             write(h, "#define VALUE 7\n#define BASE 0\n");
             contains(f.invoke(c, p, 6, mode("exists")).err,
                      "source not checked");
             f.invoke(c, p, 2, mode("bogus"));
             write(f.root / "config/cxx_execute/config.conf",
                   "cache = sometimes\n");
             f.invoke(c, p, 2);
         }},

        {"compilation_interruption_does_not_publish", [](Fixture &f) {
             auto wrapper = f.root / "compiler-wrapper";
             auto marker = f.root / "started";
             auto source =
                 f.source("#include <fcntl.h>\n#include <unistd.h>\nint "
                          "main(int,char** argv){close(open(" +
                              Json::quote(marker.string()) +
                              ",O_WRONLY|O_CREAT,0600));sleep(30);argv[0]="
                              "const_cast<char*>(" +
                              Json::quote(compilers[0]) +
                              ");execv(argv[0],argv);return 127;}\n",
                          "wrapper.cpp");
             checked({compilers[0], source, "-o", wrapper});

             auto p = f.source("int main(){return 0;}\n");
             Process child({exe, "--compiler", wrapper, "--no-pch", p}, f.env);
             auto deadline = Clock::now() + 10s;
             while (!fs::exists(marker) && Clock::now() < deadline) {
                 std::this_thread::sleep_for(20ms);
             }

             require(fs::exists(marker), "Wrapper not started");

             kill(child.pid, SIGTERM);
             require(child.wait(15).code == 128 + SIGTERM,
                     "Wrong interruption status");
             require(
                 files(f.root / "cache/cxx_execute/binaries", ".bin").empty(),
                 "Interrupted binary published");
             f.invoke(compilers[0], p);
         }}};

    int failures = 0;
    int skips = 0;
    const std::string filter = argc == 3 ? argv[2] : "";
    std::erase_if(tests, [&](const auto &t) {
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
    return (failures != 0) ? 1 : 0;
}
