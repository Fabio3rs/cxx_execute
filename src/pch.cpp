#include "cxx_execute.hpp"
#include "default_pch.hpp"
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace cxx {
Strings consuming_flags(const Compiler &compiler, const Pch &pch) {
    if (!pch.compiled) {
        return compiler.compile_flags;
    }

    Strings flags;
    for (std::size_t i = 0; i < compiler.compile_flags.size(); ++i) {
        const auto &flag = compiler.compile_flags[i];
        if (flag == "-include" || flag == "-imacros") {
            ++i; // Already processed when constructing the prefix PCH.
        } else {
            flags.push_back(flag);
        }
    }
    return flags;
}

namespace {
// How one compiler family builds and consumes a precompiled header. The
// compiler's own checks are a second line of defence only: whether a PCH is
// still valid is decided by the launcher's manifest (content digests of every
// input, including system headers), because neither compiler's check is
// sufficient on its own (docs/pch.md).
struct PchBackend {
    fs::path artifact;
    // An #error sentinel the compiler reads only if it rejects the artifact.
    std::optional<fs::path> sentinel;
    Strings build_flags;
    Strings use_flags;
};

// GCC looks for "<prefix>.gch" when "<prefix>" is included and silently falls
// back to the textual file if the .gch is unusable (flags differ, corrupt):
// the textual file is an #error sentinel, so a rejection fails the
// compilation, and -Werror=invalid-pch reports why. GCC never checks the
// inputs of a .gch: it accepts one whose headers changed or were removed.
PchBackend gcc_backend(const fs::path &directory) {
    auto prefix = directory / "prefix.hpp";
    auto artifact = fs::path(prefix.string() + ".gch");
    return {artifact,
            prefix,
            {},
            {"-include", prefix.string(), "-Werror=invalid-pch"}};
}

// Clang records each input's size and mtime (one-second resolution) and
// rejects the PCH when they differ; a same-size edit within the same second
// goes unnoticed. With -fpch-validate-input-files-content at build and use,
// an mtime difference is resolved by content, so a touched but identical
// header (checkout, restore) does not force a rebuild.
PchBackend clang_backend(const fs::path &directory,
                         const CompilerCapabilities &capabilities) {
    auto artifact = directory / "header.pch";
    PchBackend out{artifact, std::nullopt, {}, {"-include-pch", artifact}};
    if (capabilities.pch_content_validation == Capability::Available) {
        out.build_flags.emplace_back("-fpch-validate-input-files-content");
        out.use_flags.emplace_back("-fpch-validate-input-files-content");
    }
    return out;
}
} // namespace

Pch prepare_pch(const Options &o, Compiler &compiler, Cache &cache, Log &log,
                const fs::path &scratch, bool force) {
    Pch pch;
    if (!o.pch) {
        log.message("PCH: OFF");
        return pch;
    }

    auto begin = Clock::now();
    auto contents = o.pch_header.empty()
                        ? std::string(default_pch)
                        : "#include " +
                              quote_cpp(cxx::absolute(o.pch_header).string()) +
                              "\n";
    pch.identity = hash(
        pack({std::string(format_version), compiler.identity,
              pack(compiler.compile_flags), contents,
              o.validate_external_dependencies ? "external" : "direct",
              // Selects the backend's build flags (content hashes).
              compiler.capabilities.encode(), fs::current_path().string()}));

    auto directory = cache.root / "pch" / pch.identity;
    pch.lease = std::make_unique<Lock>(cache.lock_path("pch-" + pch.identity));
    private_dir(directory);
    pch.header = directory / "source.hpp";
    const auto backend = compiler.family == "gcc"
                             ? gcc_backend(directory)
                             : clang_backend(directory, compiler.capabilities);
    pch.artifact = backend.artifact;
    auto metadata = directory / "manifest";
    pch.use_flags = backend.use_flags;

    if (compiler.cacheable && !force && !o.rebuild_pch && safe_file(metadata) &&
        safe_file(pch.artifact)) {
        try {
            pch.manifest = Manifest::parse(read_file(metadata));
            std::string reason;
            bool refreshed = false;
            if (pch.manifest.valid(reason, refreshed,
                                   ExecutionPolicy::from_jobs(o.jobs))) {
                if (refreshed) {
                    atomic_write(metadata, pch.manifest.serialize());
                }
                ::flock(pch.lease->fd.value, LOCK_SH);
                log.message("PCH: HIT");
                pch.compiled = true;
                log.timing("PCH lookup", begin);
                return pch;
            }
            log.message("PCH: MISS (" + reason + ")");
        } catch (const Error &e) {
            log.message("PCH: MISS (" + std::string(e.what()) + ")");
        }
    } else {
        log.message("PCH: MISS");
    }

    // These source paths remain stable across atomic artifact publication
    // (important for Clang).
    if (!safe_file(pch.header) || read_file(pch.header) != contents) {
        atomic_write(pch.header, contents);
    }
    if (!o.pch_header.empty() &&
        volatile_source(read_file(o.pch_header), false)) {
        compiler.cacheable = false;
        compiler.bypass_reason =
            "custom PCH contains volatile or opaque preprocessing";
    }

    if (!compiler.cacheable) {
        pch.use_flags = {"-include", pch.header.string()};
        log.message("PCH: BYPASS (using textual prefix)");
        ::flock(pch.lease->fd.value, LOCK_SH);
        log.timing("PCH preparation", begin);
        return pch;
    }

    if (backend.sentinel) {
        atomic_write(*backend.sentinel, "#error CXX_EXECUTE_PCH_REQUIRED\n");
    }

    pch.manifest = {};
    try {
        auto roots = compiler.include_roots;
        if (!o.pch_header.empty()) {
            roots.push_back(cxx::absolute(o.pch_header).parent_path().string());
        }

        if (o.validate_external_dependencies) {
            pch.manifest.add_directories(roots, cache.root);
        }
    } catch (const std::exception &e) {
        compiler.cacheable = false;
        compiler.bypass_reason = e.what();
        pch.use_flags = {"-include", pch.header.string()};
        ::flock(pch.lease->fd.value, LOCK_SH);
        return pch;
    }

    auto temporary = directory / ("artifact-" + std::to_string(::getpid()));
    auto depfile = directory / ("deps-" + std::to_string(::getpid()));
    CompilerInvocation invocation{
        compiler.command,
        compiler.compile_flags,
        {"-x", "c++-header", pch.header.string()},
        DependencyScanner::compile_arguments(depfile, "cxx_execute_pch"),
        {},
        temporary};
    append(invocation.flags, backend.build_flags);
    const auto args = invocation.arguments();

    timespec construction_start{};
    ::clock_gettime(CLOCK_REALTIME, &construction_start);
    auto result = process(args, scratch);
    if (!result.output.empty()) {
        std::cerr << result.output;
    }
    if (result.code != 0) {
        std::error_code ec;
        fs::remove(temporary, ec);
        fs::remove(depfile, ec);
        throw Error("PCH compilation failed", result.code);
    }

    try {
        auto deps = DependencyScanner::read(depfile);
        const auto observed = observed_directories(pch.manifest);
        std::unordered_map<std::string, std::string> parent_links;
        std::string contents;
        for (const auto &path : deps) {
            pch.manifest.add_file(path, &contents);
            if (!within(path, cache.root)) {
                const auto parent = cxx::absolute(path).parent_path().string();
                auto link = parent_links.find(parent);
                if (link == parent_links.end()) {
                    link =
                        parent_links.emplace(parent, link_fingerprint(parent))
                            .first;
                }
                if (o.validate_external_dependencies &&
                    !observed.contains(link->second)) {
                    throw Error(
                        "PCH header outside observed search directories: " +
                        path);
                }

                // The recorded metadata was captured while hashing.
                const auto *record =
                    pch.manifest.find_file(cxx::absolute(path).string());
                auto after_start = [&](std::int64_t sec, std::uint32_t nsec) {
                    return sec > construction_start.tv_sec ||
                           (sec == construction_start.tv_sec &&
                            nsec >= construction_start.tv_nsec);
                };
                if (record == nullptr ||
                    after_start(record->stat.ctime_sec,
                                record->stat.ctime_nsec) ||
                    after_start(record->stat.mtime_sec,
                                record->stat.mtime_nsec)) {
                    throw Error("PCH input changed during construction; "
                                "using textual prefix");
                }

                bool system = system_header(compiler, path);
                if (volatile_source(contents, system)) {
                    compiler.cacheable = false;
                    compiler.bypass_reason =
                        "volatile input in PCH dependencies";
                }
            }
        }

        if (!o.pch_header.empty()) {
            pch.manifest.add_file(o.pch_header);
        }

        std::string reason;
        bool refreshed = false;
        if (!pch.manifest.valid(reason, refreshed)) {
            throw Error("PCH inputs changed during construction: " + reason);
        }
    } catch (const std::exception &e) {
        compiler.cacheable = false;
        compiler.bypass_reason = e.what();
    }

    Fd artifact_fd(
        ::open(temporary.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (artifact_fd.value < 0 || ::fsync(artifact_fd.value) != 0) {
        throw Error("cannot sync PCH artifact");
    }
    fs::rename(temporary, pch.artifact);
    fs::remove(depfile);
    pch.manifest.add_file(pch.artifact);
    if (backend.sentinel) {
        pch.manifest.add_file(*backend.sentinel);
    }
    if (compiler.cacheable) {
        pch.compiled = true;
        atomic_write(metadata, pch.manifest.serialize());
    } else {
        std::error_code ec;
        fs::remove(metadata, ec);
        // No reuse of an untrackable PCH, including within the script
        // compilation.
        pch.use_flags = {"-include", pch.header.string()};
    }

    ::flock(pch.lease->fd.value, LOCK_SH);
    log.timing("PCH construction", begin);
    return pch;
}

} // namespace cxx
