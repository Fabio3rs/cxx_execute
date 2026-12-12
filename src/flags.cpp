#include "cxx_execute.hpp"

// Flag policy: which user options are reserved by the launcher, which are
// understood well enough to cache, and which make the invocation opaque.
namespace cxx {
void Compiler::bypass(const std::string &reason) {
    cacheable = false;
    if (bypass_reason.empty()) {
        bypass_reason = reason;
    }
}

bool system_header(const Compiler &compiler, const fs::path &path) {
    return within(path, "/usr") || within(path, "/lib") ||
           within(path, "/lib64") ||
           within(
               path,
               fs::path(compiler.command.front()).parent_path().parent_path());
}

bool gcc_selection_flag(std::string_view flag) {
    return flag == "--gcc-install-dir" || flag == "--gcc-toolchain" ||
           flag.starts_with("--gcc-install-dir=") ||
           flag.starts_with("--gcc-toolchain=");
}

bool compiler_flag_has_operand(std::string_view flag) {
    return flag == "-I" || flag == "-iquote" || flag == "-isystem" ||
           flag == "-idirafter" || flag == "-D" || flag == "-U" ||
           flag == "-L" || flag == "-l" || flag == "-include" ||
           flag == "-imacros" || flag == "-isysroot" || flag == "--sysroot" ||
           flag == "-B" || flag == "-T" || flag == "-Xlinker" ||
           flag == "--gcc-install-dir" || flag == "--gcc-toolchain";
}

// Keep one spelling and one working directory for the compile, scanner and
// linker processes, even on drivers that only accept the joined form.
Strings extract_gcc_selection(Strings &flags) {
    Strings selection, remaining;
    for (std::size_t i = 0; i < flags.size(); ++i) {
        const auto &flag = flags[i];
        const bool separate = compiler_flag_has_operand(flag);
        if (separate && i + 1 == flags.size()) {
            throw Error("missing operand for compiler option " + flag);
        }
        if (!gcc_selection_flag(flag)) {
            remaining.push_back(flag);
            if (separate) {
                remaining.push_back(flags[++i]);
            }
            continue;
        }
        const auto equal = flag.find('=');
        const auto path = separate ? flags[++i] : flag.substr(equal + 1);
        if (path.empty()) {
            throw Error("missing path for " + flag);
        }
        selection.push_back(flag.substr(0, equal) + "=" +
                            cxx::absolute(path).string());
    }
    flags = std::move(remaining);
    return selection;
}

void classify_flags(Compiler &c, const Options &o) {
    auto check = [&](const Strings &flags, bool linking) {
        for (std::size_t i = 0; i < flags.size(); ++i) {
            const auto &f = flags[i];
            if (f.starts_with("-Wl,") && f != "-Wl,--as-needed" &&
                f != "-Wl,--no-as-needed" && f != "-Wl,-z,now" &&
                f != "-Wl,-z,relro" && !f.starts_with("-Wl,-rpath,")) {
                c.bypass("opaque linker option: " + f);
            }

            if (linking && !f.empty() && f[0] == '-' &&
                !(f.starts_with("-Wl,") || f.starts_with("-L") ||
                  f.starts_with("-l") || f.starts_with("-T") ||
                  f == "-Xlinker" || f.starts_with("-fuse-ld=") ||
                  f == "-pthread" || f.starts_with("-fopenmp") ||
                  f.starts_with("-fsanitize=") ||
                  f.starts_with("-fno-sanitize=") ||
                  f.starts_with("-stdlib=") || gcc_selection_flag(f) ||
                  f.starts_with("-m") || f == "-static" || f == "-pie" ||
                  f == "-no-pie" || f == "-s")) {
                c.bypass(
                    "compile option in linker flags; use CPPFLAGS/CXXFLAGS: " +
                    f);
            }

            if (f == "-o" ||
                (f.starts_with("-o") && !f.starts_with("-openmp")) ||
                f == "--output" || f.starts_with("--output=") || f == "-c" ||
                f == "-S" || f == "-E" || f.starts_with("-M") || f == "-x" ||
                f.starts_with("--language") || f == "-" || f == "--" ||
                f == "-save-temps" || f.starts_with("-save-temps=") ||
                f.starts_with("-include-pch") || f == "-ignore-pch" ||
                f == "-fpch-preprocess" || f == "-fsyntax-only") {
                throw Error("compiler option reserved by the launcher: " + f);
            }
            if (f.starts_with("-Wl,") &&
                (f.find("--output") != std::string::npos ||
                 f.find(",-o") != std::string::npos ||
                 f.find("--dependency-file") != std::string::npos)) {
                throw Error("link output/dependency options are reserved");
            }
            if (f == "-Xlinker" && i + 1 < flags.size() &&
                (flags[i + 1].starts_with("--output") || flags[i + 1] == "-o" ||
                 flags[i + 1].starts_with("--dependency-file"))) {
                throw Error("link output/dependency options are reserved");
            }

            if (compiler_flag_has_operand(f)) {
                if (i + 1 == flags.size()) {
                    throw Error("missing operand for compiler option " + f);
                }
                if (f == "-Xlinker") {
                    c.bypass("opaque linker argument");
                }
                ++i;
                continue;
            }

            if (f.starts_with('@') || f.starts_with("-Wp,") ||
                f.starts_with("-Wa,") || f.starts_with("-X") ||
                f.starts_with("-fplugin") || f.starts_with("-specs") ||
                f.starts_with("--specs") || f.starts_with("-fmodule") ||
                f.starts_with("-fprofile") || f.starts_with("-fauto-profile") ||
                f.starts_with("-flto") || f.starts_with("-fembed")) {
                c.bypass("opaque compiler option: " + f);
                continue;
            }
            if (!f.empty() && f[0] != '-') {
                if (!linking) {
                    c.bypass("additional compiler input or wrapper: " + f);
                }
                continue;
            }

            bool known =
                f.starts_with("-std=") || f.starts_with("-O") ||
                f.starts_with("-g") || f.starts_with("-W") ||
                f.starts_with("-D") || f.starts_with("-U") ||
                f.starts_with("-I") || f.starts_with("-L") ||
                f.starts_with("-l") || f.starts_with("-m") ||
                f.starts_with("-iquote") || f.starts_with("-isystem") ||
                f.starts_with("-idirafter") || f.starts_with("-stdlib=") ||
                gcc_selection_flag(f) || f.starts_with("--sysroot=") ||
                f.starts_with("-fuse-ld=") || f == "-pthread" || f == "-pipe" ||
                f == "-pedantic" || f == "-pedantic-errors" || f == "-ansi" ||
                f == "-w" || f == "-static" || f == "-pie" || f == "-no-pie" ||
                f == "-s" || f.starts_with("-fno-") || f == "-fexceptions" ||
                f == "-frtti" || f.starts_with("-fvisibility=") ||
                f.starts_with("-fdiagnostics-") || f == "-fPIC" ||
                f == "-fPIE" || f == "-fpic" || f == "-fpie" ||
                f.starts_with("-fsanitize=") || f.starts_with("-flto") ||
                f.starts_with("-fopenmp") || f.starts_with("-ffast-math") ||
                f.starts_with("-ffile-prefix-map=") ||
                f.starts_with("-fmacro-prefix-map=") ||
                f.starts_with("-fdebug-prefix-map=");
            if (!known) {
                c.bypass("unclassified compiler option: " + f);
            }
        }
    };

    check(c.compile_flags, false);
    check(o.flags.ld, true);
    check(o.flags.libs, true);
    if (!o.compiler_args.empty()) {
        c.bypass("compiler wrapper with opaque inputs");
    }

    for (const auto *name :
         {"DEPENDENCIES_OUTPUT", "SUNPRO_DEPENDENCIES", "LD_PRELOAD",
          "LD_AUDIT", "CCC_OVERRIDE_OPTIONS", "GCC_COMPARE_DEBUG"}) {
        if (!env(name).empty()) {
            c.bypass("opaque environment variable: " + std::string(name));
        }
    }
}

} // namespace cxx
