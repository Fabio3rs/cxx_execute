#include "build.hpp"
#include "internal.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <elf.h>
#include <iostream>
#include <optional>
#include <sstream>
#include <thread>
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

// Whether the toolchain's discovery reads a path relative to the working
// directory: a relative operand of a path option, or a relative (or empty)
// entry of a search variable. Only then is the working directory part of
// the identity key.
bool relative_context(const Options &o, const Strings &compile_flags) {
    auto relative = [](std::string_view path) {
        return path.empty() || path.front() != '/';
    };
    constexpr std::array<std::string_view, 13> separate = {"-I",
                                                           "-iquote",
                                                           "-isystem",
                                                           "-idirafter",
                                                           "-include",
                                                           "-imacros",
                                                           "-isysroot",
                                                           "--sysroot",
                                                           "-B",
                                                           "-L",
                                                           "-T",
                                                           "--gcc-install-dir",
                                                           "--gcc-toolchain"};
    constexpr std::array<std::string_view, 11> joined = {"-iquote",
                                                         "-isystem",
                                                         "-idirafter",
                                                         "-isysroot",
                                                         "--sysroot=",
                                                         "-I",
                                                         "-B",
                                                         "-L",
                                                         "-T",
                                                         "--gcc-install-dir=",
                                                         "--gcc-toolchain="};
    auto check = [&](const Strings &flags) {
        for (std::size_t i = 0; i < flags.size(); ++i) {
            const std::string_view f = flags[i];
            if (std::ranges::find(separate, f) != separate.end()) {
                if (i + 1 < flags.size() && relative(flags[i + 1])) {
                    return true;
                }
                ++i;
                continue;
            }
            for (auto prefix : joined) {
                if (f.starts_with(prefix) && f.size() > prefix.size()) {
                    if (relative(f.substr(prefix.size()))) {
                        return true;
                    }
                    break;
                }
            }
            if (f.starts_with("-fuse-ld=") &&
                f.find('/') != std::string_view::npos &&
                relative(f.substr(9))) {
                return true;
            }
        }
        return false;
    };
    if (check(compile_flags) || check(o.flags.ld) || check(o.flags.libs)) {
        return true;
    }
    for (const auto *name :
         {"PATH", "CPATH", "CPLUS_INCLUDE_PATH", "C_INCLUDE_PATH",
          "LIBRARY_PATH", "COMPILER_PATH", "LD_LIBRARY_PATH"}) {
        auto value = env(name);
        if (value.empty()) {
            continue;
        }
        for (const auto &entry : paths(value)) {
            if (relative(entry)) {
                return true;
            }
        }
    }
    auto prefix = env("GCC_EXEC_PREFIX");
    return !prefix.empty() && relative(prefix);
}

// The part of a compiler's configuration that belongs to one script, not
// to the toolchain: its directory leads quote lookup. Never cached.
void add_script_context(Compiler &c, const Options &o) {
    auto directory = cxx::absolute(o.script).parent_path().string();
    // Source-directory quote lookup must precede user -iquote paths.
    c.compile_flags.insert(c.compile_flags.begin(), {"-iquote", directory});
    c.include_roots.insert(c.include_roots.begin(), directory);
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
constexpr std::array capability_fields = {
    &CompilerCapabilities::pch,
    &CompilerCapabilities::compiler_depfiles,
    &CompilerCapabilities::linker_depfiles,
    &CompilerCapabilities::dependency_scanning,
    &CompilerCapabilities::p1689,
    &CompilerCapabilities::missing_header_scanning,
    &CompilerCapabilities::named_modules,
    &CompilerCapabilities::module_partitions,
    &CompilerCapabilities::header_units,
    &CompilerCapabilities::std_module,
    &CompilerCapabilities::std_compat_module,
    &CompilerCapabilities::module_mapper,
    &CompilerCapabilities::reduced_bmi,
    &CompilerCapabilities::compile_std_module,
    &CompilerCapabilities::pch_with_modules,
    &CompilerCapabilities::pch_content_validation,
    &CompilerCapabilities::prebuilt_module_paths,
    &CompilerCapabilities::explicit_module_mapping,
    &CompilerCapabilities::modules_driver,
    &CompilerCapabilities::std_library_manifest,
};

bool pread_all(int fd, void *buffer, std::size_t size, std::uint64_t offset) {
    auto *out = static_cast<char *>(buffer);
    while (size != 0) {
        ssize_t n = ::pread(fd, out, size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        out += n;
        size -= static_cast<std::size_t>(n);
        offset += static_cast<std::uint64_t>(n);
    }
    return true;
}

// The executable's ELF interpreter, read with pread (tools can be hundreds
// of MiB; only the headers are needed).
struct ElfInterpreter {
    std::string loader;  // empty for a static executable
    std::string problem; // non-empty: the tool's closure is opaque
};

ElfInterpreter elf_interpreter(const std::string &path) {
    Fd fd = open_read(path);
    Elf64_Ehdr header{};
    if (fd.value < 0 || !pread_all(fd.value, &header, sizeof header, 0) ||
        std::string_view(reinterpret_cast<const char *>(header.e_ident),
                         SELFMAG) != ELFMAG ||
        header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB) {
        return {"", "opaque/non-native compiler wrapper: " + path};
    }
    if (header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 256) {
        return {"", "unrecognized executable program headers"};
    }
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr program{};
        if (!pread_all(fd.value, &program, sizeof program,
                       header.e_phoff + (i * sizeof(Elf64_Phdr)))) {
            return {"", "unrecognized executable program headers"};
        }
        if (program.p_type != PT_INTERP) {
            continue;
        }
        if (program.p_filesz < 2 || program.p_filesz > 4096) {
            return {"", "invalid executable interpreter"};
        }
        std::string loader(program.p_filesz, '\0');
        if (!pread_all(fd.value, loader.data(), loader.size(),
                       program.p_offset)) {
            return {"", "invalid executable interpreter"};
        }
        loader.pop_back();
        return {loader, ""};
    }
    return {};
}

// A tool and the files its execution depends on: the executable, its ELF
// interpreter and the shared libraries that interpreter resolves.
struct Tool {
    std::string path;
    bool link_only = false;
    Strings closure;
    ElfInterpreter elf;
};

// Resolves every tool's runtime closure; the interpreter queries run
// concurrently.
void resolve_closures(std::vector<Tool> &tools, Compiler &c,
                      const ExecutionPolicy &policy) {
    std::vector<ProcessSpec> specs;
    std::vector<std::size_t> owners;
    for (std::size_t i = 0; i < tools.size(); ++i) {
        auto &tool = tools[i];
        tool.closure = {tool.path};
        tool.elf = elf_interpreter(tool.path);
        if (!tool.elf.problem.empty()) {
            c.bypass(tool.elf.problem);
        } else if (!tool.elf.loader.empty()) {
            tool.closure.push_back(tool.elf.loader);
            specs.push_back({{tool.elf.loader, "--list", tool.path}, {}, true});
            owners.push_back(i);
        }
    }

    auto results = run_processes(specs, policy.max_subprocesses);
    for (std::size_t k = 0; k < results.size(); ++k) {
        auto &tool = tools[owners[k]];
        if (results[k].code != 0) {
            c.bypass("cannot enumerate compiler runtime libraries");
            continue;
        }
        std::istringstream lines(results[k].output);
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
                c.bypass("unresolved compiler runtime library");
                break;
            }
            tool.closure.push_back(library);
        }
    }
}

// Probes whose results are merged after all of them complete. Probes
// marked as flag-dependent use the effective compilation flags (notably
// -std) and are rerun if the automatic standard is downgraded.
enum Probe : std::size_t {
    Macros,
    Cc1plus,
    Assembler,
    Linker,
    Collect2,
    SearchPaths,
    SearchDirs,
    LinkProbe,
    ClangModule,   // an interface precompiled (Clang)
    GccModule,     // an interface compiled through a module mapper (GCC)
    ModulesDriver, // -fmodules-driver accepted (Clang)
    ReducedBmi,    // -fmodules-reduced-bmi accepted (Clang)
    LibraryMacros,
    LibraryModules,
    GccLibraryModules,
    Libstdcxx,
    Libcxx,
    Libgcc,
    CrtBegin,
    FlagDependentCount,
    Version = FlagDependentCount,
    Target,
    Specs,
    ClangConfig,
    PchContentValidation,
    ProbeCount
};

constexpr std::array<const char *, 4> helper_names = {"cc1plus", "as", "ld",
                                                      "collect2"};
} // namespace

std::string CompilerCapabilities::encode() const {
    std::string out;
    out.reserve(capability_fields.size());
    for (auto field : capability_fields) {
        out.push_back(static_cast<char>(this->*field));
    }
    return out;
}

CompilerCapabilities CompilerCapabilities::decode(std::string_view data) {
    CompilerCapabilities out;
    for (std::size_t i = 0; i < capability_fields.size() && i < data.size();
         ++i) {
        auto value = static_cast<std::uint8_t>(data[i]);
        if (value > static_cast<std::uint8_t>(Capability::Unavailable)) {
            throw Error("invalid compiler capability record");
        }
        out.*capability_fields[i] = static_cast<Capability>(value);
    }
    return out;
}

std::string find_executable(const std::string &name) { return resolve(name); }

namespace {
// Completes the module capabilities from the interface probes: with Clang,
// an importer is compiled against the precompiled probe interface twice,
// mapped explicitly and found through a prebuilt module path.
void probe_module_capabilities(Compiler &c, bool clang_module, bool gcc_module,
                               bool driver, bool reduced, const fs::path &temp,
                               const fs::path &pcm,
                               const ExecutionPolicy &policy) {
    auto &caps = c.capabilities;
    const auto set = [](bool available) {
        return available ? Capability::Available : Capability::Unavailable;
    };
    caps.std_library_manifest = set(c.std_module_manifest.starts_with('/') &&
                                    fs::is_regular_file(c.std_module_manifest));
    caps.modules_driver = set(c.family == "clang" && driver);
    caps.reduced_bmi = set(c.family == "clang" && reduced);
    caps.module_mapper = set(c.family == "gcc" && gcc_module);
    caps.prebuilt_module_paths = Capability::Unavailable;
    caps.explicit_module_mapping = Capability::Unavailable;
    if (c.family == "gcc") {
        caps.named_modules = set(gcc_module);
        // GCC names its interfaces through the mapper: one module, one
        // file, which is an explicit mapping.
        caps.explicit_module_mapping = set(gcc_module);
        return;
    }
    caps.named_modules = set(clang_module && fs::is_regular_file(pcm));
    if (caps.named_modules != Capability::Available) {
        return;
    }
    const auto importer = temp / "probe-importer.cpp";
    write_file(importer, "import cxx_execute_probe;\n"
                         "int main() { return cxx_execute_probe_value(); }\n");
    auto spec = [&](const std::string &option) {
        ProcessSpec out{c.command, temp, true};
        append(out.args, c.compile_flags);
        append(out.args, {option, "-fsyntax-only", importer.string()});
        return out;
    };
    auto results = run_processes(
        {spec("-fmodule-file=cxx_execute_probe=" + pcm.string()),
         spec("-fprebuilt-module-path=" + pcm.parent_path().string())},
        policy.max_subprocesses);
    caps.explicit_module_mapping = set(results[0].code == 0);
    caps.prebuilt_module_paths = set(results[1].code == 0);
}
} // namespace

Compiler discover(const Options &o, Cache &cache, Log &log,
                  const ExecutionPolicy &policy) {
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
    Strings linking = o.flags.ld;
    append(linking, o.flags.libs);
    auto compile_selection = extract_gcc_selection(c.compile_flags);
    auto link_selection = extract_gcc_selection(linking);
    append(c.compile_flags, compile_selection);
    append(c.compile_flags, link_selection);

    // Some conventional link/library arguments also affect preprocessing or
    // code generation. Match their effective state when constructing the PCH.
    for (const auto &flag : linking) {
        if (flag == "-pthread" || flag.starts_with("-fopenmp") ||
            flag.starts_with("-fsanitize=") ||
            flag.starts_with("-fno-sanitize=") ||
            flag.starts_with("-stdlib=") || flag.starts_with("-m")) {
            c.compile_flags.push_back(flag);
        }
    }

    // The script's directory is added last (add_script_context): the probes
    // and the identity key are the same in every directory.
    constexpr std::size_t standard_flag = 0;
    classify_flags(c, o);

    auto environment = environment_identity();
    const bool cwd_dependent = relative_context(o, c.compile_flags);
    auto key = hash(pack(
        {std::string(format_version), pack(c.command), pack(c.compile_flags),
         pack(o.flags.ld), pack(o.flags.libs), environment,
         o.standard_explicit ? "explicit-standard" : "automatic-standard",
         cwd_dependent ? "cwd:" + fs::current_path().string()
                       : std::string("cwd-independent")}));
    auto meta = cache.root / "metadata" / ("compiler-" + key);
    Lock lock(cache.lock_path("compiler-" + key));
    if (c.cacheable && safe_file(meta)) {
        try {
            auto m = Manifest::parse(read_file(meta));
            std::string reason;
            bool refreshed = false;
            // Metadata from before the module capabilities existed is
            // discovered again (their probes never ran).
            if (m.extra.size() == 10 &&
                CompilerCapabilities::decode(m.extra[5])
                        .explicit_module_mapping != Capability::Unknown &&
                m.valid(reason, refreshed, policy)) {
                c.family = m.extra[0];
                c.identity = m.extra[1];
                c.include_roots = unpack(m.extra[2]);
                c.library_roots = unpack(m.extra[3]);
                c.compile_flags = unpack(m.extra[4]);
                c.capabilities = CompilerCapabilities::decode(m.extra[5]);
                c.std_module_manifest = m.extra[6];
                c.gcc_installation = m.extra[7];
                c.runtime_library = m.extra[8];
                c.standard_library = m.extra[9];
                if (refreshed) {
                    atomic_write(meta, m.serialize());
                }
                c.toolchain = std::move(m);
                if (!c.link_dependencies()) {
                    c.bypass("linker cannot emit dependency files");
                }
                add_script_context(c, o);
                log.message("Compiler: " + executable + " (identity HIT)");
                return c;
            }
            log.message("Compiler identity MISS: " + reason);
        } catch (const Error &e) {
            log.message("Compiler metadata ignored: " + std::string(e.what()));
        }
    }

    TempDir temp(cache.root / "temporary");
    const auto scratch = temp.path / "scratch";
    private_dir(scratch);
    const auto probe_source = temp.path / "probe.cpp";
    write_file(probe_source, "int main() { return 0; }\n");
    const auto library_source = temp.path / "library.cpp";
    write_file(library_source, "#include <cstddef>\n");
    const auto probe_linkdeps = temp.path / "link.d";

    // Every probe of the toolchain is independent of the others, so all run
    // concurrently; results are merged below in a fixed order.
    std::vector<ProcessSpec> specs(ProbeCount);
    auto spec = [&](const Strings &arguments, bool compilation) {
        ProcessSpec out{c.command, scratch, true};
        if (compilation) {
            append(out.args, c.compile_flags);
        }
        append(out.args, arguments);
        return out;
    };
    auto set_flag_dependent = [&] {
        specs[Macros] = spec({"-dM", "-E", "-x", "c++", "/dev/null"}, true);
        for (std::size_t i = 0; i < helper_names.size(); ++i) {
            specs[Cc1plus + i] = spec(
                {"-print-prog-name=" + std::string(helper_names[i])}, true);
        }
        specs[SearchPaths] = spec({"-E", "-v", "-x", "c++", "/dev/null"}, true);
        specs[SearchDirs] = spec({"-print-search-dirs"}, true);
        specs[LibraryModules] =
            spec({"-print-library-module-manifest-path"}, true);
        specs[GccLibraryModules] =
            spec({"-print-file-name=libstdc++.modules.json"}, true);
        specs[LibraryMacros] =
            spec({"-dM", "-E", library_source.string()}, true);
        specs[Libstdcxx] = spec({"-print-file-name=libstdc++.so"}, true);
        specs[Libcxx] = spec({"-print-file-name=libc++.so"}, true);
        specs[Libgcc] = spec({"-print-file-name=libgcc_s.so"}, true);
        specs[CrtBegin] = spec({"-print-file-name=crtbeginS.o"}, true);
        Strings link{probe_source.string()};
        append(link, linking);
        append(link,
               {"-Xlinker", "--dependency-file=" + probe_linkdeps.string(),
                "-o", (temp.path / "probe").string()});
        specs[LinkProbe] = spec(link, true);
    };
    set_flag_dependent();
    specs[Version] = spec({"--version"}, false);
    specs[Target] = spec({"-dumpmachine"}, false);
    // Only meaningful for GCC and Clang respectively; the family is not
    // known yet, and an unneeded probe costs less than serializing.
    specs[Specs] = spec({"-print-file-name=specs"}, false);
    specs[ClangConfig] = spec({"--config=cxx_execute-missing-" +
                                   temp.path.filename().string() + ".cfg",
                               "-###", "-x", "c++", "/dev/null"},
                              false);

    // Toolchain files hashed by an earlier discovery with this driver (for
    // other flags, which need their own probes): a file with the same
    // metadata and symlink target keeps its digest, the trust of
    // Manifest::valid(), which does not reread unchanged files.
    const auto files_name =
        "compiler-files-" +
        hash(pack({std::string(format_version), executable}));
    const auto files_meta = cache.root / "metadata" / files_name;
    Manifest known_files;
    std::string known_text;
    if (c.cacheable && safe_file(files_meta)) {
        try {
            known_text = read_file(files_meta);
            known_files = Manifest::parse(known_text);
        } catch (const Error &e) {
            known_files = {};
            log.message("Toolchain file records ignored: " +
                        std::string(e.what()));
        }
    }
    auto known_record =
        [&](const std::string &path) -> std::optional<FileRecord> {
        const auto *k = known_files.find_file(path);
        if (k != nullptr && k->stat == file_stat(path) &&
            k->link == link_fingerprint(path)) {
            return *k;
        }
        return std::nullopt;
    };

    // The driver is usually the largest toolchain file (Clang: hundreds of
    // MiB) and is known before any probe: hash it while the probes run.
    const auto driver = cxx::absolute(executable).string();
    std::optional<FileRecord> driver_record = known_record(driver);
    const bool driver_known = driver_record.has_value();
    std::jthread driver_hash;
    if (!driver_record && policy.max_workers > 1) {
        driver_hash = std::jthread([&] {
            try {
                driver_record = inspect_file(driver, nullptr);
            } catch (const Error &) {
                // Hashed again below, where the error is reported.
            }
        });
    }

    specs[PchContentValidation] =
        spec({"-fpch-validate-input-files-content", "-fsyntax-only", "-x",
              "c++", "/dev/null"},
             false);

    // Native module support, probed by compiling a real interface (each
    // family rejects the other's options); importers are probed below,
    // after the interface exists. Never inferred from a version number.
    const auto probe_module = temp.path / "cxx_execute_probe.cppm";
    write_file(probe_module, "export module cxx_execute_probe;\n"
                             "export int cxx_execute_probe_value() "
                             "{ return 0; }\n");
    const auto probe_modules = temp.path / "prebuilt";
    private_dir(probe_modules);
    const auto probe_pcm = probe_modules / "cxx_execute_probe.pcm";
    const auto probe_mapper = temp.path / "probe.map";
    write_file(probe_mapper, "cxx_execute_probe " +
                                 (temp.path / "probe.gcm").string() + "\n");
    auto set_module_probes = [&] {
        specs[ClangModule] = spec({"-x", "c++-module", probe_module.string(),
                                   "--precompile", "-o", probe_pcm.string()},
                                  true);
        specs[GccModule] =
            spec({"-fmodules-ts", "-fmodule-mapper=" + probe_mapper.string(),
                  "-x", "c++", "-c", probe_module.string(), "-o",
                  (temp.path / "probe-module.o").string()},
                 true);
        specs[ModulesDriver] = spec(
            {"-fmodules-driver", "-fsyntax-only", "-x", "c++", "/dev/null"},
            true);
        specs[ReducedBmi] = spec({"-fmodules-reduced-bmi", "-E", "-x", "c++",
                                  "/dev/null", "-o", "/dev/null"},
                                 true);
    };
    set_module_probes();

    auto begin = Clock::now();
    auto results = run_processes(specs, policy.max_subprocesses);
    bool explicit_standard =
        o.standard_explicit ||
        std::ranges::any_of(o.flags.ordered, [](const auto &f) {
            return f.starts_with("-std=");
        });
    if ((results[Macros].code != 0) && !explicit_standard) {
        for (const auto *standard : {"c++2b", "c++20"}) {
            c.compile_flags[standard_flag] = "-std=" + std::string(standard);
            set_flag_dependent();
            set_module_probes();
            auto macros = process(specs[Macros]);
            if (macros.code != 0) {
                continue;
            }
            if (std::string_view(standard) == "c++20") {
                std::cerr << "cxx_execute: compiler lacks C++23 mode; "
                             "using C++20\n";
            }
            std::vector<ProcessSpec> rerun(specs.begin(),
                                           specs.begin() + FlagDependentCount);
            auto again = run_processes(rerun, policy.max_subprocesses);
            std::ranges::move(again, results.begin());
            break;
        }
    }
    log.timing("Toolchain probes", begin);

    const auto &macros = results[Macros];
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

    Strings files;
    const auto &library_macros = results[LibraryMacros];
    if (library_macros.code == 0) {
        if (library_macros.output.contains("#define _LIBCPP_VERSION ")) {
            c.standard_library = "libc++";
        } else if (library_macros.output.contains("#define __GLIBCXX__ ")) {
            c.standard_library = "libstdc++";
        }
    }
    auto driver_file = [&](Probe probe) -> fs::path {
        fs::path path = trim(results[probe].output);
        std::error_code ec;
        if (results[probe].code != 0 || !path.is_absolute() ||
            !fs::is_regular_file(path, ec)) {
            return {};
        }
        files.push_back(path.string());
        return path;
    };
    if (!c.standard_library.empty()) {
        const auto driver_library =
            driver_file(c.standard_library == "libc++" ? Libcxx : Libstdcxx);
        auto library = driver_library;
        const auto library_name = c.standard_library + ".so";
        if (results[LinkProbe].code == 0 &&
            fs::is_regular_file(probe_linkdeps)) {
            try {
                for (const auto &input :
                     DependencyScanner::read(probe_linkdeps)) {
                    auto file = scratch / input;
                    auto name = file.filename().string();
                    if ((name == library_name ||
                         name.starts_with(library_name + ".") ||
                         name.starts_with("libgcc") ||
                         name.starts_with("crt") ||
                         name.starts_with("libc++abi.so") ||
                         name.starts_with("libunwind.so")) &&
                        fs::is_regular_file(file)) {
                        files.push_back(file.string());
                        if (name == library_name) {
                            library = file;
                        }
                    }
                }
            } catch (const Error &e) {
                log.message("Toolchain link dependencies: " +
                            std::string(e.what()));
            }
        }
        if (c.standard_library == "libstdc++" && !driver_library.empty() &&
            library != driver_library &&
            (!compile_selection.empty() || !link_selection.empty()) &&
            !fs::equivalent(driver_library, library)) {
            throw Error("selected GCC uses " + driver_library.string() +
                        ", but the linker selects " + library.string() +
                        "; check the library search flags");
        }
        if (!library.empty()) {
            const auto soname = c.standard_library == "libc++"
                                    ? "libc++.so.1"
                                    : "libstdc++.so.6";
            std::error_code ec;
            const auto resolved = fs::canonical(library, ec);
            if (!ec) {
                const auto runtime = resolved.parent_path() / soname;
                c.toolchain.add_directory(runtime.parent_path());
                if (fs::is_regular_file(runtime, ec)) {
                    c.runtime_library = runtime;
                    files.push_back(runtime.string());
                    for (const auto *dependency :
                         {"libgcc_s.so.1", "libc++abi.so.1",
                          "libunwind.so.1"}) {
                        const auto sibling = runtime.parent_path() / dependency;
                        if (fs::is_regular_file(sibling, ec)) {
                            files.push_back(sibling.string());
                        }
                    }
                }
            }
        }
    }
    driver_file(Libgcc);
    driver_file(CrtBegin);
    const auto &module_probe =
        results[c.family == "clang" ? LibraryModules : GccLibraryModules];
    if (module_probe.code == 0) {
        auto path = trim(module_probe.output);
        if (path.starts_with('/')) {
            c.std_module_manifest = cxx::absolute(path).string();
            if (fs::is_regular_file(c.std_module_manifest)) {
                files.push_back(c.std_module_manifest);
            }
        } else if (c.family == "clang") {
            c.std_module_manifest = path;
        }
    }
    if (c.family == "gcc") {
        auto path = trim(results[Specs].output);
        if (results[Specs].code == 0 && fs::is_regular_file(path)) {
            files.push_back(path);
        }
    }

    std::vector<Tool> tools{{executable, false, {}, {}}};
    for (std::size_t i = 0; i < helper_names.size(); ++i) {
        const auto &result = results[Cc1plus + i];
        const std::string_view name = helper_names[i];
        auto name_or_path = trim(result.output);
        try {
            if ((result.code == 0) && !name_or_path.empty()) {
                tools.push_back({resolve(name_or_path),
                                 name == "ld" || name == "collect2",
                                 {},
                                 {}});
            }
        } catch (const Error &) {
            if (c.family == "gcc" ||
                (name != "cc1plus" && name != "collect2")) {
                c.bypass("unresolved compiler helper: " + name_or_path);
            }
        }
    }

    const auto &search = results[SearchPaths];
    if (search.code != 0) {
        std::cerr << search.output;
        throw Error("cannot discover include paths", 1);
    }
    if (c.family == "clang") {
        // Observe the search paths reported by this build of Clang. Config
        // creation invalidates discovery; active implicit configs have opaque
        // transitive inputs and therefore disable persistent reuse.
        std::istringstream config_lines(results[ClangConfig].output);
        std::string config_line;
        bool observed_search = false;
        const std::string marker = "was searched for in the directory: ";
        while (std::getline(config_lines, config_line)) {
            auto position = config_line.find(marker);
            if (position != std::string::npos) {
                auto directory =
                    trim(config_line.substr(position + marker.size()));
                c.toolchain.add_directory(directory);
                std::error_code ec;
                for (fs::directory_iterator it(directory, ec), end;
                     !ec && it != end; it.increment(ec)) {
                    if (it->path().extension() == ".cfg") {
                        c.bypass("potential implicit compiler configuration: " +
                                 it->path().string());
                    }
                }
                if (ec && ec != std::errc::no_such_file_or_directory) {
                    c.bypass("cannot inspect compiler configuration directory");
                }
                observed_search = true;
            }
        }
        if (!observed_search ||
            search.output.find("Configuration file:") != std::string::npos) {
            c.bypass("implicit compiler configuration or unobservable config "
                     "search");
        }
    }

    std::istringstream lines(search.output);
    std::string line;
    bool in_search = false;
    // Search directories the compiler skips because they do not exist: one
    // created later joins its search (they are observed absent).
    Strings absent;
    while (std::getline(lines, line)) {
        constexpr std::string_view selected = "Selected GCC installation: ";
        if (line.starts_with(selected)) {
            c.gcc_installation =
                cxx::absolute(trim(line.substr(selected.size())));
            c.toolchain.add_directory(c.gcc_installation);
        }
        constexpr std::string_view ignoring =
            "ignoring nonexistent directory \"";
        if (auto at = line.find(ignoring); at != std::string::npos) {
            auto rest = line.substr(at + ignoring.size());
            if (auto close = rest.rfind('"'); close != std::string::npos) {
                absent.push_back(rest.substr(0, close));
            }
            continue;
        }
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
    for (const auto &directory : absent) {
        c.include_roots.push_back(directory);
        c.toolchain.add_directory(directory);
    }

    Strings all_link_flags = c.compile_flags;
    append(all_link_flags, o.flags.ld);
    append(all_link_flags, o.flags.libs);
    for (const auto &flag : all_link_flags) {
        if (flag.starts_with("-fuse-ld=")) {
            auto selected = flag.substr(9);
            try {
                tools.push_back({resolve(selected.find('/') == std::string::npos
                                             ? "ld." + selected
                                             : selected),
                                 true,
                                 {},
                                 {}});
            } catch (const Error &) {
                c.bypass("unresolved selected linker: " + selected);
            }
        }
    }

    std::istringstream directory_lines(results[SearchDirs].output);
    while (std::getline(directory_lines, line)) {
        if (line.starts_with("libraries: =")) {
            c.library_roots = paths(line.substr(12));
        }
        if (line.starts_with("install: ")) {
            auto installation = trim(line.substr(9));
            c.toolchain.add_directory(installation);
            if (c.family == "gcc") {
                c.gcc_installation = cxx::absolute(installation);
                if (c.gcc_installation.filename().empty()) {
                    c.gcc_installation = c.gcc_installation.parent_path();
                }
            }
        }
    }
    if (c.family == "clang" && !c.std_module_manifest.empty() &&
        !c.std_module_manifest.starts_with('/')) {
        // Not installed: libc++'s modules installed later (in a library
        // directory) are a change of the toolchain.
        for (const auto &directory : c.library_roots) {
            if (fs::path(directory).is_absolute()) {
                c.toolchain.add_directory(directory);
            }
        }
    }
    for (const auto &p : paths(env("PATH"))) {
        c.toolchain.add_directory(p.empty() ? "." : p);
    }
    for (const auto *variable : {"LD_LIBRARY_PATH", "COMPILER_PATH"}) {
        if (!env(variable).empty()) {
            for (const auto &directory : paths(env(variable))) {
                c.toolchain.add_directory(directory.empty() ? "." : directory);
            }
        }
    }

    // Record trusted official sources alongside the manifest. Errors are
    // diagnosed when an invocation actually needs the provider.
    try {
        std::string why;
        for (const auto &unit : standard_library_modules(c, why)) {
            files.push_back(unit.source.string());
        }
    } catch (const Error &) {
    }

    // Detect newly installed GCC toolchains selected implicitly by Clang.
    for (const auto *p :
         {"/usr/lib/gcc", "/usr/lib64/gcc", "/usr/local/lib/gcc"}) {
        c.toolchain.add_directory(p);
        if (fs::is_directory(p)) {
            for (const auto &entry : fs::directory_iterator(p)) {
                if (entry.is_directory()) {
                    c.toolchain.add_directory(entry.path());
                }
            }
        }
    }

    if (!c.gcc_installation.empty() && c.standard_library == "libstdc++") {
        for (const auto &include_root : c.include_roots) {
            const fs::path root(include_root);
            if (root.is_absolute() &&
                std::ranges::find(root, "c++") != root.end()) {
                c.toolchain.add_directory(root);
            }
        }
    }
    for (const auto &flag : c.compile_flags) {
        if (gcc_selection_flag(flag)) {
            const fs::path path = flag.substr(flag.find('=') + 1);
            c.toolchain.add_directory(path);
            if (flag.starts_with("--gcc-toolchain=")) {
                for (const auto *suffix :
                     {"lib/gcc", "lib64/gcc", "lib/gcc-cross"}) {
                    const auto directory = path / suffix;
                    c.toolchain.add_directory(directory);
                    std::error_code ec;
                    for (fs::directory_iterator it(directory, ec), end;
                         !ec && it != end; it.increment(ec)) {
                        if (it->is_directory()) {
                            c.toolchain.add_directory(it->path());
                        }
                    }
                }
            }
        }
    }

    begin = Clock::now();
    resolve_closures(tools, c, policy);
    log.timing("Toolchain closure", begin);

    // Files in a fixed order: identity does not depend on scheduling. A file
    // first reached through a link-only tool is excluded from the compiler
    // identity (it is still validated).
    std::set<std::string> link_tools;
    std::set<std::string> seen;
    Strings ordered;
    auto take = [&](const std::string &file, bool link_only) {
        auto path = cxx::absolute(file).string();
        if (seen.insert(path).second) {
            ordered.push_back(path);
            if (link_only) {
                link_tools.insert(path);
            }
        }
    };
    for (const auto &file : files) {
        take(file, false);
    }
    for (const auto &tool : tools) {
        for (const auto &file : tool.closure) {
            take(file, tool.link_only);
        }
    }
    if (fs::is_regular_file("/etc/ld.so.cache")) {
        take("/etc/ld.so.cache", false);
    }
    const bool native = std::ranges::any_of(c.compile_flags, [](const auto &f) {
        return f.find("native") != std::string::npos;
    });
    if (native) {
        // Kernel boot identity prevents reusing native code after a
        // reboot/hardware change.
        take("/proc/sys/kernel/random/boot_id", false);
    }

    begin = Clock::now();
    if (driver_hash.joinable()) {
        driver_hash.join();
    }
    std::vector<FileRecord> records(ordered.size());
    std::atomic<std::size_t> reused{0};
    parallel_for(policy, ordered.size(), [&](std::size_t i) {
        if (driver_record && ordered[i] == driver) {
            records[i] = *driver_record;
        } else if (auto known = known_record(ordered[i])) {
            records[i] = *known;
            reused.fetch_add(1, std::memory_order_relaxed);
        } else {
            records[i] = inspect_file(ordered[i], nullptr);
        }
    });
    if (driver_known && std::ranges::find(ordered, driver) != ordered.end()) {
        reused.fetch_add(1, std::memory_order_relaxed);
    }
    log.message(
        "Toolchain files: " + std::to_string(ordered.size() - reused.load()) +
        " hashed, " + std::to_string(reused.load()) + " reused");
    for (const auto &record : records) {
        c.toolchain.add_record(record);
    }
    if (c.cacheable) {
        // Every record of this discovery, and earlier ones that still match
        // their file (another flag set's helpers).
        Manifest shared;
        for (const auto &record : records) {
            shared.add_record(record);
        }
        for (const auto &f : known_files.files()) {
            if (!shared.contains_file(f.path) && known_record(f.path)) {
                shared.add_record(f);
            }
        }
        if (auto text = shared.serialize(); text != known_text) {
            Lock files_lock(cache.lock_path(files_name));
            atomic_write(files_meta, text);
        }
    }
    log.timing("Toolchain hashing", begin);

    c.capabilities.pch = Capability::Available;
    c.capabilities.compiler_depfiles = Capability::Available;
    c.capabilities.pch_content_validation =
        c.family == "clang" && results[PchContentValidation].code == 0
            ? Capability::Available
            : Capability::Unavailable;
    c.capabilities.linker_depfiles =
        results[LinkProbe].code == 0 && fs::exists(probe_linkdeps)
            ? Capability::Available
            : Capability::Unavailable;
    probe_module_capabilities(
        c, results[ClangModule].code == 0, results[GccModule].code == 0,
        results[ModulesDriver].code == 0, results[ReducedBmi].code == 0,
        temp.path, probe_pcm, policy);
    if (!c.link_dependencies()) {
        c.bypass("linker cannot emit dependency files for these flags");
    }

    Strings identities{pack(c.command),
                       results[Version].output,
                       results[Target].output,
                       macros.output,
                       environment,
                       c.gcc_installation.string(),
                       pack(c.include_roots),
                       cwd_dependent ? fs::current_path().string() : ""};
    for (const auto &f : c.toolchain.files()) {
        if (!link_tools.contains(f.path)) {
            append(identities, {f.path, f.link, hex(f.digest)});
        }
    }
    if (native) {
        identities.push_back(read_file("/proc/sys/kernel/random/boot_id"));
    }

    c.identity = hash(pack(identities));
    c.toolchain.extra = {c.family,
                         c.identity,
                         pack(c.include_roots),
                         pack(c.library_roots),
                         pack(c.compile_flags),
                         c.capabilities.encode(),
                         c.std_module_manifest,
                         c.gcc_installation.string(),
                         c.runtime_library.string(),
                         c.standard_library};
    if (c.cacheable) {
        atomic_write(meta, c.toolchain.serialize());
    }
    add_script_context(c, o);

    log.message("Compiler: " + executable + " (" + c.family +
                ", identity MISS)");
    return c;
}

Strings runtime_library_flags(const Compiler &compiler) {
    auto library = compiler.runtime_library;
    // Keep the manifest-based libc++ path for drivers with limited queries.
    const fs::path manifest = compiler.std_module_manifest;
    if (library.empty() && manifest.is_absolute() &&
        manifest.filename() == "libc++.modules.json") {
        library = manifest.parent_path() / "libc++.so.1";
    }
    std::error_code ec;
    if (library.empty() || !fs::is_regular_file(library, ec)) {
        return {};
    }
    const auto directory = fs::canonical(library.parent_path(), ec);
    if (ec) {
        return {};
    }
    // The loader's default directories (ld.so.conf's multiarch ones too).
    const auto &dir = directory;
    const auto parent = dir.parent_path().string();
    const auto name = dir.filename().string();
    const bool system = dir == "/lib" || dir == "/usr/lib" || dir == "/lib64" ||
                        dir == "/usr/lib64" ||
                        ((parent == "/lib" || parent == "/usr/lib") &&
                         name.find("-linux-") != std::string::npos);
    if (system) {
        return {};
    }
    if (directory.string().contains(',')) {
        return {"-Xlinker", "-rpath", "-Xlinker", directory.string()};
    }
    return {"-Wl,-rpath," + directory.string()};
}

} // namespace cxx
