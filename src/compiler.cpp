#include "cxx_execute.hpp"
#include <algorithm>
#include <elf.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace cxx {
namespace {
Strings paths(std::string_view text) {
    Strings out;
    std::size_t begin = 0;
    do {
        auto end = text.find(':', begin);
        out.emplace_back(text.substr(begin, end == std::string_view::npos
                                                ? text.size() - begin
                                                : end - begin));
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    } while (true);
    return out;
}

std::string resolve(const std::string &name) {
    if (name.find('/') != std::string::npos) {
        auto p = cxx::absolute(name);
        if (::access(p.c_str(), X_OK) == 0 && fs::is_regular_file(p)) {
            return p.string();
        }
    } else {
        for (const auto &part : paths(env("PATH"))) {
            auto p = cxx::absolute(fs::path(part.empty() ? "." : part) / name);
            if (::access(p.c_str(), X_OK) == 0 && fs::is_regular_file(p)) {
                return p.string();
            }
        }
    }
    throw Error("compiler or helper not found: " + name, 127);
}

} // namespace

std::string environment_identity() {
    Strings values;
    for (const auto *name : {"PATH",
                             "CPATH",
                             "CPLUS_INCLUDE_PATH",
                             "C_INCLUDE_PATH",
                             "LIBRARY_PATH",
                             "COMPILER_PATH",
                             "GCC_EXEC_PREFIX",
                             "SDKROOT",
                             "SOURCE_DATE_EPOCH",
                             "LANG",
                             "LC_ALL",
                             "LC_CTYPE",
                             "DEPENDENCIES_OUTPUT",
                             "SUNPRO_DEPENDENCIES",
                             "LD_LIBRARY_PATH",
                             "LD_PRELOAD",
                             "LD_AUDIT",
                             "CCC_OVERRIDE_OPTIONS",
                             "GCC_COMPARE_DEBUG",
                             "CLANG_NO_DEFAULT_CONFIG"}) {
        values.emplace_back(name);
        values.push_back(env(name));
    }
    return pack(values);
}

namespace {
void bypass(Compiler &c, const std::string &reason) {
    c.cacheable = false;
    if (c.bypass_reason.empty()) {
        c.bypass_reason = reason;
    }
}

void add_flat_dir(Manifest &manifest, const fs::path &path) {
    auto p = cxx::absolute(path).string();
    if (std::ranges::none_of(
            manifest.dirs, [&](const auto &item) { return item.first == p; })) {
        manifest.dirs.emplace_back(p,
                                   pack({fingerprint(p), link_fingerprint(p)}));
    }
}

void record_tool(Compiler &compiler, const std::string &path, bool link_only,
                 std::set<std::string> &link_tools) {
    auto record = [&](const std::string &file) {
        bool existed = std::ranges::any_of(
            compiler.toolchain.files, [&](const auto &entry) {
                return entry.path == cxx::absolute(file).string();
            });
        compiler.toolchain.add_file(file);
        if (link_only && !existed) {
            link_tools.insert(cxx::absolute(file).string());
        }
    };

    record(path);
    std::ifstream input(path, std::ios::binary);
    Elf64_Ehdr header{};
    input.read(reinterpret_cast<char *>(&header), sizeof header);
    if (!input ||
        std::string_view(reinterpret_cast<const char *>(header.e_ident),
                         SELFMAG) != ELFMAG ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB) {
        bypass(compiler, "opaque/non-native compiler wrapper: " + path);
        return;
    }
    if (header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 256) {
        bypass(compiler, "unrecognized executable program headers");
        return;
    }

    for (unsigned i = 0; i < header.e_phnum; ++i) {
        input.seekg(static_cast<std::streamoff>(header.e_phoff +
                                                (i * sizeof(Elf64_Phdr))));
        Elf64_Phdr program{};
        input.read(reinterpret_cast<char *>(&program), sizeof program);
        if (program.p_type != PT_INTERP) {
            continue;
        }
        if (program.p_filesz < 2 || program.p_filesz > 4096) {
            bypass(compiler, "invalid executable interpreter");
            return;
        }

        std::string loader(program.p_filesz, '\0');
        input.seekg(static_cast<std::streamoff>(program.p_offset));
        input.read(loader.data(), static_cast<std::streamsize>(loader.size()));
        loader.pop_back();
        record(loader);

        auto result = process({loader, "--list", path});
        if (result.code != 0) {
            bypass(compiler, "cannot enumerate compiler runtime libraries");
            return;
        }

        std::istringstream lines(result.output);
        std::string line;
        while (std::getline(lines, line)) {
            auto arrow = line.find("=> ");
            if (arrow == std::string::npos) {
                continue;
            }
            auto end = line.rfind(" (");
            auto library = trim(line.substr(
                arrow + 3, end == std::string::npos ? end : end - arrow - 3));
            if (!fs::path(library).is_absolute()) {
                bypass(compiler, "unresolved compiler runtime library");
                return;
            }
            record(library);
        }
        break;
    }
}

} // namespace

bool system_header(const Compiler &compiler, const fs::path &path) {
    return within(path, "/usr") || within(path, "/lib") ||
           within(path, "/lib64") ||
           within(
               path,
               fs::path(compiler.command.front()).parent_path().parent_path());
}

void classify_flags(Compiler &c, const Options &o) {
    auto check = [&](const Strings &flags, bool linking) {
        for (std::size_t i = 0; i < flags.size(); ++i) {
            const auto &f = flags[i];
            if (f.starts_with("-Wl,") && f != "-Wl,--as-needed" &&
                f != "-Wl,--no-as-needed" && f != "-Wl,-z,now" &&
                f != "-Wl,-z,relro" && !f.starts_with("-Wl,-rpath,")) {
                bypass(c, "opaque linker option: " + f);
            }

            if (linking && !f.empty() && f[0] == '-' &&
                !(f.starts_with("-Wl,") || f.starts_with("-L") ||
                  f.starts_with("-l") || f.starts_with("-T") ||
                  f == "-Xlinker" || f.starts_with("-fuse-ld=") ||
                  f == "-pthread" || f.starts_with("-fopenmp") ||
                  f.starts_with("-fsanitize=") ||
                  f.starts_with("-fno-sanitize=") ||
                  f.starts_with("-stdlib=") || f.starts_with("-m") ||
                  f == "-static" || f == "-pie" || f == "-no-pie" ||
                  f == "-s")) {
                bypass(
                    c,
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

            bool argument = f == "-I" || f == "-iquote" || f == "-isystem" ||
                            f == "-idirafter" || f == "-D" || f == "-U" ||
                            f == "-L" || f == "-l" || f == "-include" ||
                            f == "-imacros" || f == "-isysroot" ||
                            f == "--sysroot" || f == "-B" || f == "-T" ||
                            f == "-Xlinker";
            if (argument) {
                if (i + 1 == flags.size()) {
                    throw Error("missing operand for compiler option " + f);
                }
                if (f == "-Xlinker") {
                    bypass(c, "opaque linker argument");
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
                bypass(c, "opaque compiler option: " + f);
                continue;
            }
            if (!f.empty() && f[0] != '-') {
                if (!linking) {
                    bypass(c, "additional compiler input or wrapper: " + f);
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
                f.starts_with("--sysroot=") || f.starts_with("-fuse-ld=") ||
                f == "-pthread" || f == "-pipe" || f == "-pedantic" ||
                f == "-pedantic-errors" || f == "-ansi" || f == "-w" ||
                f == "-static" || f == "-pie" || f == "-no-pie" || f == "-s" ||
                f.starts_with("-fno-") || f == "-fexceptions" ||
                f == "-frtti" || f.starts_with("-fvisibility=") ||
                f.starts_with("-fdiagnostics-") || f == "-fPIC" ||
                f == "-fPIE" || f == "-fpic" || f == "-fpie" ||
                f.starts_with("-fsanitize=") || f.starts_with("-flto") ||
                f.starts_with("-fopenmp") || f.starts_with("-ffast-math") ||
                f.starts_with("-ffile-prefix-map=") ||
                f.starts_with("-fmacro-prefix-map=") ||
                f.starts_with("-fdebug-prefix-map=");
            if (!known) {
                bypass(c, "unclassified compiler option: " + f);
            }
        }
    };

    check(c.compile_flags, false);
    check(o.flags.ld, true);
    check(o.flags.libs, true);
    if (!o.compiler_args.empty()) {
        bypass(c, "compiler wrapper with opaque inputs");
    }

    for (const auto *name :
         {"DEPENDENCIES_OUTPUT", "SUNPRO_DEPENDENCIES", "LD_PRELOAD",
          "LD_AUDIT", "CCC_OVERRIDE_OPTIONS", "GCC_COMPARE_DEBUG"}) {
        if (!env(name).empty()) {
            bypass(c, "opaque environment variable: " + std::string(name));
        }
    }
}

Compiler discover(const Options &o, Cache &cache, Log &log) {
    Compiler c;
    std::string executable;
    if (!o.compiler.empty()) {
        executable = resolve(o.compiler);
    } else {
        for (const auto *name : {"c++", "g++", "clang++"}) {
            try {
                executable = resolve(name);
                break;
            } catch (const Error &e) {
                log.message("Compiler candidate unavailable: " +
                            std::string(e.what()));
            }
        }
    }
    if (executable.empty()) {
        throw Error("no C++ compiler found", 127);
    }

    c.command = {executable};
    append(c.command, o.compiler_args);
    c.compile_flags = {"-std=" + o.standard, "-O" + o.optimization};
    append(c.compile_flags, o.flags.ordered);

    // Some conventional link/library arguments also affect preprocessing or
    // code generation. Match their effective state when constructing the PCH.
    Strings linking = o.flags.ld;
    append(linking, o.flags.libs);
    for (const auto &flag : linking) {
        if (flag == "-pthread" || flag.starts_with("-fopenmp") ||
            flag.starts_with("-fsanitize=") ||
            flag.starts_with("-fno-sanitize=") ||
            flag.starts_with("-stdlib=") || flag.starts_with("-m")) {
            c.compile_flags.push_back(flag);
        }
    }

    // Source-directory quote lookup must precede user -iquote paths.
    c.compile_flags.insert(
        c.compile_flags.begin(),
        {"-iquote", cxx::absolute(o.script).parent_path().string()});
    classify_flags(c, o);

    auto environment = environment_identity();
    auto key = hash(pack(
        {std::string(format_version), pack(c.command), pack(c.compile_flags),
         pack(o.flags.ld), pack(o.flags.libs), environment,
         o.standard_explicit ? "explicit-standard" : "automatic-standard",
         fs::current_path().string()}));
    auto meta = cache.root / "metadata" / ("compiler-" + key);
    Lock lock(cache.lock_path("compiler-" + key));
    if (c.cacheable && safe_file(meta)) {
        try {
            auto m = Manifest::parse(read_file(meta));
            std::string reason;
            bool refreshed = false;
            if (m.extra.size() == 6 && m.valid(reason, refreshed)) {
                c.family = m.extra[0];
                c.identity = m.extra[1];
                c.include_roots = unpack(m.extra[2]);
                c.library_roots = unpack(m.extra[3]);
                c.compile_flags = unpack(m.extra[4]);
                c.link_dependencies = m.extra[5] == "yes";
                if (refreshed) {
                    atomic_write(meta, m.serialize());
                }
                c.toolchain = std::move(m);
                if (!c.link_dependencies) {
                    bypass(c, "linker cannot emit dependency files");
                }
                log.message("Compiler: " + executable + " (identity HIT)");
                return c;
            }
            log.message("Compiler identity MISS: " + reason);
        } catch (const Error &e) {
            log.message("Compiler metadata ignored: " + std::string(e.what()));
        }
    }

    TempDir temp(cache.root / "temporary");
    private_dir(temp.path / "scratch");
    auto query = [&](const Strings &flags, bool compilation = false) {
        auto args = c.command;
        if (compilation) {
            append(args, c.compile_flags);
        }
        append(args, flags);
        return process(args, temp.path / "scratch");
    };

    auto macros = query({"-dM", "-E", "-x", "c++", "/dev/null"}, true);
    bool explicit_standard =
        o.standard_explicit ||
        std::ranges::any_of(o.flags.ordered, [](const auto &f) {
            return f.starts_with("-std=");
        });
    if ((macros.code != 0) && !explicit_standard) {
        for (const auto *standard : {"c++2b", "c++20"}) {
            c.compile_flags[2] = "-std=" + std::string(standard);
            macros = query({"-dM", "-E", "-x", "c++", "/dev/null"}, true);
            if (macros.code == 0) {
                if (std::string_view(standard) == "c++20") {
                    std::cerr << "cxx_execute: compiler lacks C++23 mode; "
                                 "using C++20\n";
                }
                break;
            }
        }
    }
    if (macros.code != 0) {
        std::cerr << macros.output;
        throw Error("compiler capability probe failed", 1);
    }

    if (macros.output.find("#define __clang__") != std::string::npos) {
        c.family = "clang";
    } else if (macros.output.find("#define __GNUC__") != std::string::npos) {
        c.family = "gcc";
    } else {
        throw Error("only GCC and Clang C++ drivers are supported");
    }

    if (c.family == "gcc") {
        auto specs = query({"-print-file-name=specs"});
        auto path = trim(specs.output);
        if (specs.code == 0 && fs::is_regular_file(path)) {
            c.toolchain.add_file(path);
        }
    }

    auto version = query({"--version"});
    auto target = query({"-dumpmachine"});
    std::set<std::string> link_tools;
    record_tool(c, executable, false, link_tools);
    for (const auto *name : {"cc1plus", "as", "ld", "collect2"}) {
        auto result = query({"-print-prog-name=" + std::string(name)}, true);
        auto name_or_path = trim(result.output);
        try {
            if ((result.code == 0) && !name_or_path.empty()) {
                record_tool(c, resolve(name_or_path),
                            std::string_view(name) == "ld" ||
                                std::string_view(name) == "collect2",
                            link_tools);
            }
        } catch (const Error &) {
            if (c.family == "gcc" || (std::string_view(name) != "cc1plus" &&
                                      std::string_view(name) != "collect2")) {
                bypass(c, "unresolved compiler helper: " + name_or_path);
            }
        }
    }

    auto search = query({"-E", "-v", "-x", "c++", "/dev/null"}, true);
    if (search.code != 0) {
        std::cerr << search.output;
        throw Error("cannot discover include paths", 1);
    }
    if (c.family == "clang") {
        // Observe the search paths reported by this build of Clang. Config
        // creation invalidates discovery; active implicit configs have opaque
        // transitive inputs and therefore disable persistent reuse.
        auto config_probe = query({"--config=cxx_execute-missing-" +
                                       temp.path.filename().string() + ".cfg",
                                   "-###", "-x", "c++", "/dev/null"});
        std::istringstream config_lines(config_probe.output);
        std::string config_line;
        bool observed_search = false;
        const std::string marker = "was searched for in the directory: ";
        while (std::getline(config_lines, config_line)) {
            auto position = config_line.find(marker);
            if (position != std::string::npos) {
                auto directory =
                    trim(config_line.substr(position + marker.size()));
                add_flat_dir(c.toolchain, directory);
                std::error_code ec;
                for (fs::directory_iterator it(directory, ec), end;
                     !ec && it != end; it.increment(ec)) {
                    if (it->path().extension() == ".cfg") {
                        bypass(c,
                               "potential implicit compiler configuration: " +
                                   it->path().string());
                    }
                }
                if (ec && ec != std::errc::no_such_file_or_directory) {
                    bypass(c,
                           "cannot inspect compiler configuration directory");
                }
                observed_search = true;
            }
        }
        if (!observed_search ||
            search.output.find("Configuration file:") != std::string::npos) {
            bypass(c, "implicit compiler configuration or unobservable config "
                      "search");
        }
    }

    std::istringstream lines(search.output);
    std::string line;
    bool in_search = false;
    while (std::getline(lines, line)) {
        if (line.find("search starts here:") != std::string::npos) {
            in_search = true;
            continue;
        }
        if (line.find("End of search list.") != std::string::npos) {
            in_search = false;
            continue;
        }
        if (in_search) {
            c.include_roots.push_back(trim(line));
        }
    }

    c.include_roots.push_back(cxx::absolute(o.script).parent_path().string());
    for (std::size_t i = 0; i < c.compile_flags.size(); ++i) {
        const auto &flag = c.compile_flags[i];
        if ((flag == "-include" || flag == "-imacros") &&
            i + 1 < c.compile_flags.size()) {
            auto header = cxx::absolute(c.compile_flags[i + 1]);
            if (fs::exists(header)) {
                c.include_roots.push_back(header.parent_path().string());
            }
        }
        for (const auto *prefix : {"-iquote", "-isystem", "-idirafter", "-I"}) {
            if (flag == prefix && i + 1 < c.compile_flags.size()) {
                c.include_roots.push_back(c.compile_flags[++i]);
                break;
            }
            if (flag.starts_with(prefix) &&
                flag.size() > std::string_view(prefix).size()) {
                c.include_roots.push_back(
                    flag.substr(std::string_view(prefix).size()));
                break;
            }
        }
    }
    for (const auto *variable : {"CPATH", "CPLUS_INCLUDE_PATH"}) {
        if (!env(variable).empty()) {
            append(c.include_roots, paths(env(variable)));
        }
    }

    Strings all_link_flags = c.compile_flags;
    append(all_link_flags, o.flags.ld);
    append(all_link_flags, o.flags.libs);
    for (const auto &flag : all_link_flags) {
        if (flag.starts_with("-fuse-ld=")) {
            auto selected = flag.substr(9);
            try {
                record_tool(c,
                            resolve(selected.find('/') == std::string::npos
                                        ? "ld." + selected
                                        : selected),
                            true, link_tools);
            } catch (const Error &) {
                bypass(c, "unresolved selected linker: " + selected);
            }
        }
    }

    auto dirs = query({"-print-search-dirs"}, true);
    std::istringstream directory_lines(dirs.output);
    while (std::getline(directory_lines, line)) {
        if (line.starts_with("libraries: =")) {
            c.library_roots = paths(line.substr(12));
        }
        if (line.starts_with("install: ")) {
            add_flat_dir(c.toolchain, trim(line.substr(9)));
        }
    }
    for (const auto &p : paths(env("PATH"))) {
        add_flat_dir(c.toolchain, p.empty() ? "." : p);
    }
    for (const auto *variable : {"LD_LIBRARY_PATH", "COMPILER_PATH"}) {
        if (!env(variable).empty()) {
            for (const auto &directory : paths(env(variable))) {
                add_flat_dir(c.toolchain, directory.empty() ? "." : directory);
            }
        }
    }
    if (fs::is_regular_file("/etc/ld.so.cache")) {
        c.toolchain.add_file("/etc/ld.so.cache");
    }

    // Detect newly installed GCC toolchains selected implicitly by Clang.
    for (const auto *p :
         {"/usr/lib/gcc", "/usr/lib64/gcc", "/usr/local/lib/gcc"}) {
        add_flat_dir(c.toolchain, p);
        if (fs::is_directory(p)) {
            for (const auto &entry : fs::directory_iterator(p)) {
                if (entry.is_directory()) {
                    add_flat_dir(c.toolchain, entry.path());
                }
            }
        }
    }

    auto source = temp.path / "probe.cpp";
    write_file(source, "int main() { return 0; }\n");
    auto args = c.command;
    append(args, c.compile_flags);
    args.push_back(source.string());
    append(args, o.flags.ld);
    append(args,
           {"-Xlinker", "--dependency-file=" + (temp.path / "link.d").string(),
            "-o", (temp.path / "probe").string()});
    auto link = process(args, temp.path / "scratch");
    c.link_dependencies = link.code == 0 && fs::exists(temp.path / "link.d");
    if (!c.link_dependencies) {
        bypass(c, "linker cannot emit dependency files for these flags");
    }

    Strings identities{pack(c.command), version.output, target.output,
                       macros.output, environment};
    for (const auto &f : c.toolchain.files) {
        if (!link_tools.contains(f.path)) {
            append(identities, {f.path, f.link, f.digest});
        }
    }
    for (const auto &flag : c.compile_flags) {
        if (flag.find("native") != std::string::npos) {
            identities.push_back(read_file("/proc/sys/kernel/random/boot_id"));
            // Kernel boot identity prevents reusing native code after a
            // reboot/hardware change.
            c.toolchain.add_file("/proc/sys/kernel/random/boot_id");
            break;
        }
    }

    c.identity = hash(pack(identities));
    c.toolchain.extra = {c.family,
                         c.identity,
                         pack(c.include_roots),
                         pack(c.library_roots),
                         pack(c.compile_flags),
                         c.link_dependencies ? "yes" : "no"};
    if (c.cacheable) {
        atomic_write(meta, c.toolchain.serialize());
    }

    log.message("Compiler: " + executable + " (" + c.family +
                ", identity MISS)");
    return c;
}

} // namespace cxx
