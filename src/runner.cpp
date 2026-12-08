#include "cxx_execute.hpp"
#include "default_pch.hpp"
#include "scan.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace cxx {
namespace {
std::string effective_source(const std::string &original,
                             const std::string &name) {
    std::string source = original;
    if (source.starts_with("#!")) {
        auto end = source.find('\n');
        source =
            end == std::string::npos ? "\n" : "\n" + source.substr(end + 1);
    }
    return "#line 1 " + quote_cpp(name) + "\n" + source;
}

bool changed_since(const Manifest &manifest, const timespec &start,
                   const fs::path &excluded) {
    auto at_or_after = [&](std::int64_t sec, std::uint32_t nsec) {
        return sec > start.tv_sec ||
               (sec == start.tv_sec && nsec >= start.tv_nsec);
    };
    for (const auto &f : manifest.files()) {
        if (within(f.path, excluded)) {
            continue;
        }
        auto now = file_stat(f.path);
        if (!now.exists || at_or_after(now.mtime_sec, now.mtime_nsec) ||
            at_or_after(now.ctime_sec, now.ctime_nsec) || now != f.stat) {
            return true;
        }
    }
    return false;
}

// Canonical parent directory of each dependency, memoized: headers share
// few parents.
class ParentLinks {
  public:
    const std::string &operator()(const std::string &path) {
        auto parent = cxx::absolute(path).parent_path().string();
        auto found = links_.find(parent);
        if (found == links_.end()) {
            found = links_.emplace(parent, link_fingerprint(parent)).first;
        }
        return found->second;
    }

  private:
    std::unordered_map<std::string, std::string> links_;
};

Fd executable_fd(const fs::path &path) {
    if (!safe_file(path)) {
        throw Error("unsafe or missing executable: " + path.string());
    }

    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (fd.value < 0) {
        throw Error("cannot open compiled executable", 126);
    }
    return fd;
}

} // namespace

int run(int argc, char **argv) {
    install_signals();
    auto start = Clock::now();
    auto o = options(argc, argv);
    if (o.action == "help") {
        std::cout << help();
        return 0;
    }
    if (o.action == "version") {
        std::cout << "cxx_execute 0.1.0\n";
        return 0;
    }
    if (o.action == "scan") {
        return scan_command(o);
    }
    if (o.action == "packages") {
        return packages_command(o);
    }

    Log log;
    log.start = start;
    log.verbose = o.verbose;
    log.timings = o.timings;
    log.timing("Configuration", start);

    Cache cache;
    if (o.action == "stats") {
        cache.stats();
        return 0;
    }
    if (o.action == "clean") {
        cache.clean(0, true, log);
        return 0;
    }

    auto script = cxx::absolute(o.script);
    if (!fs::is_regular_file(script)) {
        throw Error("script is not a regular file: " + o.script);
    }
    // --cache=exists: the receipt names the binary last built or used for
    // this script path and these options; the source is not read. Keyed
    // like the direct receipt, without the contents.
    const auto exists_key = hash(pack(
        {std::string(format_version), "exists-1", o.script, script.string(),
         o.compiler, pack(o.compiler_args), o.standard,
         o.standard_explicit ? "explicit" : "automatic", o.optimization,
         pack(o.flags.ordered), pack(o.flags.ld), pack(o.flags.libs),
         o.pch ? (o.pch_header.empty() ? "pch-default" : "pch:" + o.pch_header)
               : "no-pch",
         fs::current_path().string(), environment_identity()}));
    const auto exists_metadata =
        cache.root / "metadata" / ("exists-" + exists_key);
    if (o.cache_mode == CacheMode::Exists && !o.rebuild &&
        safe_file(exists_metadata)) {
        auto lookup_start = Clock::now();
        try {
            auto receipt = Manifest::parse(read_file(exists_metadata));
            std::string reason;
            bool refreshed = false;
            if (receipt.extra == Strings{exists_key} &&
                receipt.files().size() == 1 && receipt.dirs().empty() &&
                fs::path(receipt.files()[0].path).parent_path() ==
                    cache.root / "binaries" &&
                receipt.valid(reason, refreshed)) {
                auto fd = executable_fd(receipt.files()[0].path);
                log.message("Binary cache: HIT (exists: source not checked)");
                log.timing("Cache lookup", lookup_start);
                log.report();
                Strings program{o.script};
                append(program, o.program_args);
                execute(fd.value, program);
            }
            log.message("Exists cache entry not usable" +
                        (reason.empty() ? std::string() : " (" + reason + ")"));
        } catch (const Error &e) {
            if (e.code == 126) {
                throw;
            }
            log.message("Exists cache entry ignored: " + std::string(e.what()));
        }
    }
    // Points the receipt at a binary just built or validated.
    auto publish_exists = [&](const fs::path &binary) {
        try {
            if (safe_file(exists_metadata)) {
                auto current = Manifest::parse(read_file(exists_metadata));
                std::string reason;
                bool refreshed = false;
                // Same path is not enough: a rebuild replaces the file.
                if (current.extra == Strings{exists_key} &&
                    current.files().size() == 1 &&
                    current.files()[0].path == binary.string() &&
                    current.valid(reason, refreshed) && !refreshed) {
                    return;
                }
            }
        } catch (const Error &) {
        }
        Manifest receipt;
        receipt.extra = {exists_key};
        receipt.add_file(binary);
        atomic_write(exists_metadata, receipt.serialize());
    };

    auto script_stamp = file_stat(script);
    auto source = effective_source(read_file(script), o.script);
    if (file_stat(script) != script_stamp) {
        throw Error("script changed while being read; retry the invocation", 1);
    }

    auto selection =
        o.pch ? (o.pch_header.empty() ? std::string(default_pch)
                                      : cxx::absolute(o.pch_header).string())
              : "no-pch";
    Strings program{o.script};
    append(program, o.program_args);

    // A small receipt lets the default policy execute before toolchain
    // discovery or external dependency validation. Only the published binary
    // itself is checked; source and effective options are part of the key.
    fs::path direct_metadata;
    std::string direct_key;
    std::unique_ptr<Lock> direct_lock;
    if (o.cache_mode == CacheMode::Source ||
        o.cache_mode == CacheMode::Exists) {
        direct_key = hash(pack(
            {std::string(format_version), "direct-1", source, o.script,
             script.string(), o.compiler, pack(o.compiler_args), o.standard,
             o.standard_explicit ? "explicit" : "automatic", o.optimization,
             pack(o.flags.ordered), pack(o.flags.ld), pack(o.flags.libs),
             selection, fs::current_path().string(), environment_identity()}));
        direct_metadata = cache.root / "metadata" / ("direct-" + direct_key);
        direct_lock =
            std::make_unique<Lock>(cache.lock_path("direct-" + direct_key));
        auto lookup_start = Clock::now();
        if (!o.rebuild && safe_file(direct_metadata)) {
            try {
                auto receipt = Manifest::parse(read_file(direct_metadata));
                std::string reason;
                bool refreshed = false;
                if (receipt.extra == Strings{direct_key} &&
                    receipt.files().size() == 1 && receipt.dirs().empty() &&
                    fs::path(receipt.files()[0].path).parent_path() ==
                        cache.root / "binaries" &&
                    receipt.valid(reason, refreshed)) {
                    auto fd = executable_fd(receipt.files()[0].path);
                    if (refreshed) {
                        atomic_write(direct_metadata, receipt.serialize());
                    }
                    publish_exists(receipt.files()[0].path);
                    log.message(
                        "Binary cache: HIT (external validation disabled)");
                    log.message("PCH: not loaded (binary HIT)");
                    log.timing("Cache lookup", lookup_start);
                    log.report();
                    execute(fd.value, program);
                }
            } catch (const Error &e) {
                if (e.code == 126) {
                    throw;
                }
                log.message("Direct cache entry ignored: " +
                            std::string(e.what()));
            }
        }
    }

    auto publish_direct = [&](const fs::path &binary) {
        publish_exists(binary);
        if (!direct_metadata.empty()) {
            Manifest receipt;
            receipt.extra = {direct_key};
            receipt.add_file(binary);
            atomic_write(direct_metadata, receipt.serialize());
        }
    };

    // Created after the direct hit, which needs no concurrency.
    const auto policy = ExecutionPolicy::from_jobs(o.jobs);
    auto begin = Clock::now();
    auto compiler = discover(o, cache, log, policy);
    log.timing("Compiler identity", begin);
    if (o.cache_mode == CacheMode::Off) {
        compiler.bypass("binary cache disabled (--cache=off)");
    }
    if (volatile_source(source, false)) {
        compiler.bypass("volatile or opaque preprocessing in script");
    }

    auto key = hash(
        pack({std::string(format_version), source, o.script, script.string(),
              compiler.identity, pack(compiler.compile_flags), pack(o.flags.ld),
              pack(o.flags.libs), selection, fs::current_path().string()}));
    auto binary = cache.root / "binaries" / (key + ".bin");
    auto metadata = cache.root / "metadata" / ("bin-" + key);
    Lock lock(cache.lock_path("bin-" + key));
    begin = Clock::now();
    if (compiler.cacheable && !o.rebuild && safe_file(binary) &&
        safe_file(metadata)) {
        try {
            auto manifest = Manifest::parse(read_file(metadata));
            std::string reason;
            bool refreshed = false;
            bool has_binary = manifest.contains_file(binary.string());

            if (manifest.extra == Strings{key, o.validate_external_dependencies
                                                   ? "external"
                                                   : "direct"} &&
                has_binary && manifest.valid(reason, refreshed, policy)) {
                if (refreshed) {
                    atomic_write(metadata, manifest.serialize());
                }
                auto fd = executable_fd(binary);
                publish_direct(binary);
                log.message("Binary cache: HIT");
                log.message("PCH: not loaded (binary HIT)");
                log.timing("Cache lookup", begin);
                log.message("Executing...");
                log.report();
                execute(fd.value, program);
            }
            log.message("Binary cache: MISS (" + reason + ")");
        } catch (const Error &e) {
            if (e.code == 126) {
                throw;
            }
            log.message("Binary cache: MISS (" + std::string(e.what()) + ")");
        }
    } else {
        log.message(compiler.cacheable ? "Binary cache: MISS"
                                       : "Binary cache: BYPASS (" +
                                             compiler.bypass_reason + ")");
    }
    log.timing("Cache lookup", begin);

    TempDir temp(cache.root / "temporary");
    private_dir(temp.path / "source");
    private_dir(temp.path / "scratch");
    auto input = temp.path / "source" / "translation.cpp";
    write_file(input, source);
    auto output = temp.path / "program";
    auto depfile = temp.path / "compile.d";
    auto linkdeps = temp.path / "link.d";

    auto pch = prepare_pch(o, compiler, cache, log, temp.path / "scratch");
    bool recovered = false;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (file_stat(script) != script_stamp) {
            throw Error(
                "script changed during compilation; retry the invocation", 1);
        }

        Manifest manifest;
        manifest.extra = {key, o.validate_external_dependencies ? "external"
                                                                : "direct"};
        manifest.add_file(script);

        // Capture search namespaces BEFORE compilation, otherwise a newly
        // created header could be mistaken for the namespace used by the
        // compiler.
        try {
            if (compiler.cacheable && o.validate_external_dependencies) {
                manifest.add_directories(compiler.include_roots, cache.root);
                for (const auto &dir : compiler.library_roots) {
                    manifest.add_directory(dir);
                }

                Strings link_flags = compiler.compile_flags;
                append(link_flags, o.flags.ld);
                append(link_flags, o.flags.libs);
                for (std::size_t i = 0; i < link_flags.size(); ++i) {
                    if (link_flags[i] == "-L" && i + 1 < link_flags.size()) {
                        manifest.add_directory(link_flags[++i]);
                    } else if (link_flags[i].starts_with("-L")) {
                        manifest.add_directory(link_flags[i].substr(2));
                    }
                }
            }
        } catch (const std::exception &e) {
            compiler.cacheable = false;
            compiler.bypass_reason = e.what();
        }

        timespec compile_start{};
        ::clock_gettime(CLOCK_REALTIME, &compile_start);
        // Only the PCH arguments change if the PCH is rebuilt below.
        auto invocation = [&] {
            CompilerInvocation out{compiler.command,
                                   consuming_flags(compiler, pch),
                                   {input.string()},
                                   DependencyScanner::compile_arguments(
                                       depfile, "cxx_execute_object"),
                                   o.flags.ld,
                                   output};
            append(out.flags, pch.use_flags);
            append(out.link, o.flags.libs);
            if (compiler.link_dependencies()) {
                append(out.link, DependencyScanner::link_arguments(linkdeps));
            }
            return out.arguments();
        };
        auto args = invocation();

        log.message("Compiling...");
        begin = Clock::now();
        auto result = process(args, temp.path / "scratch");
        log.timing("Compilation + linking", begin);
        if ((result.code != 0) && o.pch && !pch.artifact.empty() &&
            compiler.cacheable && !recovered) {
            auto probe = compiler.command;
            append(probe, consuming_flags(compiler, pch));
            append(probe, pch.use_flags);
            append(probe, {"-x", "c++", "/dev/null", "-fsyntax-only"});
            if (process(probe, temp.path / "scratch").code != 0) {
                pch.lease.reset();
                log.message("PCH rejected: rebuilding once");
                pch = prepare_pch(o, compiler, cache, log,
                                  temp.path / "scratch", true);
                recovered = true;
                args = invocation();
                begin = Clock::now();
                result = process(args, temp.path / "scratch");
                log.timing("Compilation retry", begin);
            }
        }

        if (!result.output.empty()) {
            std::cerr << result.output;
        }
        if (result.code != 0) {
            return result.code;
        }
        if (!safe_file(output)) {
            throw Error("compiler did not produce a regular executable", 1);
        }

        begin = Clock::now();
        if (compiler.cacheable) {
            try {
                const auto observed = observed_directories(manifest);
                ParentLinks parent_link;
                std::string contents;
                for (const auto &path : DependencyScanner::read(depfile)) {
                    if (within(path, cache.root)) {
                        continue;
                    }

                    // One read hashes the header and feeds the scan for
                    // volatile tokens.
                    manifest.add_file(path, &contents);
                    if (o.validate_external_dependencies &&
                        !observed.contains(parent_link(path))) {
                        compiler.cacheable = false;
                        compiler.bypass_reason =
                            "header outside observed search directories: " +
                            path;
                    }

                    if (volatile_source(contents,
                                        system_header(compiler, path))) {
                        compiler.cacheable = false;
                        compiler.bypass_reason =
                            "volatile or opaque header: " + path;
                    }
                }

                for (const auto &path : DependencyScanner::read(linkdeps)) {
                    if (within(path, temp.path)) {
                        continue;
                    }

                    // Runtime libraries were usually hashed by toolchain
                    // discovery; identical metadata reuses that digest.
                    manifest.add_file(path, nullptr, &compiler.toolchain);
                }

                for (const auto &f : pch.manifest.files()) {
                    if (!within(f.path, cache.root)) {
                        // Keep the digest actually used to construct the PCH.
                        manifest.add_record(f);
                    }
                }

                for (const auto &f : compiler.toolchain.files()) {
                    // Discovery already hashed and validated the toolchain.
                    // Retain those exact observations, as with PCH inputs.
                    manifest.add_record(f);
                }

                // Preserve PCH namespace observations too; do not observe them
                // afresh.
                for (const auto &d : pch.manifest.dirs()) {
                    manifest.add_record(d);
                }

                std::string reason;
                bool refreshed = false;
                if (o.validate_external_dependencies &&
                    (!manifest.valid(reason, refreshed, policy) ||
                     changed_since(manifest, compile_start, cache.root))) {
                    if (attempt != 0U) {
                        throw Error(
                            "inputs changed repeatedly during compilation", 1);
                    }
                    log.message(
                        "Inputs changed during compilation; retrying once");
                    pch.lease.reset();
                    pch = prepare_pch(o, compiler, cache, log,
                                      temp.path / "scratch", true);
                    continue;
                }
            } catch (const Error &e) {
                if (e.code == 1) {
                    throw;
                }
                compiler.cacheable = false;
                compiler.bypass_reason = e.what();
            }
        }

        if (::chmod(output.c_str(), 0700) != 0) {
            throw Error("cannot set executable permissions", 1);
        }

        Fd fd;
        if (compiler.cacheable) {
            auto sync = executable_fd(output);
            if (::fsync(sync.value) != 0) {
                throw Error("cannot sync executable", 1);
            }
            fs::rename(output, binary);
            manifest.add_file(binary);
            atomic_write(metadata, manifest.serialize());
            publish_direct(binary);
            fd = executable_fd(binary);
        } else {
            log.message("Binary cache: BYPASS (" + compiler.bypass_reason +
                        ")");
            fd = executable_fd(output);
        }

        log.timing("Dependency validation + publication", begin);
        pch.lease.reset();
        begin = Clock::now();
        fs::remove_all(temp.path); // exec does not run C++ destructors.
        cache.clean(o.cache_limit, false, log);
        log.timing("Cache cleanup", begin);
        log.message("Executing...");
        log.report();
        execute(fd.value, program);
    }

    throw Error("could not obtain stable compilation inputs", 1);
}

} // namespace cxx
