#include "cxx_execute.hpp"
#include "default_pch.hpp"
#include <fcntl.h>
#include <iostream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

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
    pch.identity =
        hash(pack({std::string(format_version), compiler.identity,
                   pack(compiler.compile_flags), contents,
                   o.validate_external_dependencies ? "external" : "direct",
                   fs::current_path().string()}));

    auto directory = cache.root / "pch" / pch.identity;
    pch.lease = std::make_unique<Lock>(cache.lock_path("pch-" + pch.identity));
    private_dir(directory);
    pch.header = directory / "source.hpp";
    auto prefix = directory / "prefix.hpp";
    pch.artifact = compiler.family == "gcc" ? fs::path(prefix.string() + ".gch")
                                            : directory / "header.pch";
    auto metadata = directory / "manifest";
    pch.use_flags =
        compiler.family == "gcc"
            ? Strings{"-include", prefix.string(), "-Werror=invalid-pch"}
            : Strings{"-include-pch", pch.artifact.string()};

    if (compiler.cacheable && !force && !o.rebuild_pch && safe_file(metadata) &&
        safe_file(pch.artifact)) {
        try {
            pch.manifest = Manifest::parse(read_file(metadata));
            std::string reason;
            bool refreshed = false;
            if (pch.manifest.valid(reason, refreshed)) {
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

    if (compiler.family == "gcc") {
        atomic_write(prefix, "#error CXX_EXECUTE_PCH_REQUIRED\n");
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
    auto args = compiler.command;
    append(args, compiler.compile_flags);
    append(args, {"-x", "c++-header", pch.header.string(), "-MD", "-MF",
                  depfile.string(), "-MT", "cxx_execute_pch", "-o",
                  temporary.string()});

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
        auto deps = dependencies(read_file(depfile));
        const auto observed = observed_directories(pch.manifest);
        for (const auto &path : deps) {
            pch.manifest.add_file(path);
            if (!within(path, cache.root)) {
                const auto parent = cxx::absolute(path).parent_path().string();
                if (o.validate_external_dependencies &&
                    !observed.contains(link_fingerprint(parent))) {
                    throw Error(
                        "PCH header outside observed search directories: " +
                        path);
                }

                struct stat input_stat{};
                if (::stat(path.c_str(), &input_stat) != 0) {
                    throw Error("PCH input disappeared during construction");
                }
                for (auto stamp : {input_stat.st_ctim, input_stat.st_mtim}) {
                    if (stamp.tv_sec > construction_start.tv_sec ||
                        (stamp.tv_sec == construction_start.tv_sec &&
                         stamp.tv_nsec >= construction_start.tv_nsec)) {
                        throw Error("PCH input changed during construction; "
                                    "using textual prefix");
                    }
                }

                bool system = system_header(compiler, path);
                if (volatile_source(read_file(path), system)) {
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
    if (compiler.family == "gcc") {
        pch.manifest.add_file(prefix);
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
