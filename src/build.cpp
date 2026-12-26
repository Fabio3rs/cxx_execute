#include "build.hpp"
#include "internal.hpp"
#include "json.hpp"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace cxx {

std::string_view task_name(TaskKind kind) {
    switch (kind) {
    case TaskKind::Scan:
        return "Scan";
    case TaskKind::Resolve:
        return "Resolve";
    case TaskKind::PreparePch:
        return "PreparePCH";
    case TaskKind::CompileAndLink:
        return "CompileAndLink";
    case TaskKind::BuildModule:
        return "BuildModule";
    case TaskKind::CompileObject:
        return "CompileObject";
    case TaskKind::Link:
        return "Link";
    case TaskKind::Execute:
        return "Execute";
    }
    return "?";
}

std::size_t BuildPlan::add(TaskKind kind, std::string subject,
                           std::vector<std::size_t> after) {
    tasks.push_back({kind, std::move(subject), std::move(after)});
    return tasks.size() - 1;
}

std::string BuildPlan::describe() const {
    std::vector<TaskKind> flow;
    for (const auto &t : tasks) {
        if (std::ranges::find(flow, t.kind) == flow.end()) {
            flow.push_back(t.kind);
        }
    }
    std::string out = "Build plan:";
    for (std::size_t i = 0; i < flow.size(); ++i) {
        out += (i == 0 ? " " : " -> ") + std::string(task_name(flow[i]));
    }
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        const auto &t = tasks[i];
        out +=
            "\n  [" + std::to_string(i) + "] " + std::string(task_name(t.kind));
        if (!t.subject.empty()) {
            out += " " + t.subject;
        }
        if (!t.after.empty()) {
            out += " (after";
            for (auto a : t.after) {
                out += " " + std::to_string(a);
            }
            out += ")";
        }
    }
    if (!artifacts.empty()) {
        out += "\n  artifacts:";
        for (const auto &a : artifacts) {
            out += " " + a + ";";
        }
        out.pop_back();
    }
    if (!effective_flags.empty()) {
        out += "\n  flags:";
        for (const auto &f : effective_flags) {
            out += " " + f;
        }
    }
    return out;
}

void run_graph(const std::vector<std::vector<std::size_t>> &after,
               unsigned limit,
               const std::function<void(std::size_t, std::stop_token)> &work) {
    const auto count = after.size();
    if (count == 0) {
        return;
    }
    std::vector<std::vector<std::size_t>> users(count);
    std::vector<std::size_t> waiting(count);
    std::deque<std::size_t> ready;
    for (std::size_t i = 0; i < count; ++i) {
        waiting[i] = after[i].size();
        for (auto d : after[i]) {
            if (d >= count) {
                throw Error("invalid task dependency");
            }
            users[d].push_back(i);
        }
        if (waiting[i] == 0) {
            ready.push_back(i);
        }
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::size_t running = 0, finished = 0;
    std::map<std::size_t, std::exception_ptr> errors;
    std::stop_source stop;
    auto worker = [&] {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] {
                return (errors.empty() && !ready.empty()) || running == 0;
            });
            if (!errors.empty() || ready.empty()) {
                return; // nothing will become ready for this worker
            }
            const auto i = ready.front();
            ready.pop_front();
            ++running;
            lock.unlock();
            std::exception_ptr error;
            bool canceled = false;
            try {
                work(i, stop.get_token());
            } catch (const TaskCanceled &) {
                canceled = true;
            } catch (...) {
                error = std::current_exception();
            }
            lock.lock();
            --running;
            ++finished;
            if (error) {
                errors.emplace(i, error);
                stop.request_stop();
            } else if (!canceled) {
                for (auto u : users[i]) {
                    if (--waiting[u] == 0) {
                        ready.push_back(u);
                    }
                }
            }
            changed.notify_all();
        }
    };

    const auto threads =
        std::max<std::size_t>(1, std::min<std::size_t>(limit, count));
    {
        std::vector<std::jthread> pool;
        for (std::size_t t = 1; t < threads; ++t) {
            pool.emplace_back(worker);
        }
        worker();
    }
    if (!errors.empty()) {
        std::rethrow_exception(errors.begin()->second);
    }
    if (finished != count) {
        throw Error("task dependencies contain a cycle");
    }
}

namespace {
struct GccLibraryLayout {
    fs::path prefix;
    std::vector<fs::path> headers; // paths relative to prefix
};

GccLibraryLayout gcc_library_layout(const Compiler &compiler) {
    const auto installation = compiler.gcc_installation.lexically_normal();
    const auto triple = installation.parent_path();
    const auto gcc = triple.parent_path();
    const auto lib = gcc.parent_path();
    if (compiler.standard_library != "libstdc++" ||
        !installation.is_absolute() || gcc.filename() != "gcc" ||
        (lib.filename() != "lib" && lib.filename() != "lib64")) {
        return {};
    }
    GccLibraryLayout layout{lib.parent_path(), {}};
    const auto version = installation.filename();
    for (const auto &path :
         {fs::path("include/c++") / version,
          fs::path("include") / triple.filename() / "c++" / version}) {
        if (std::ranges::any_of(compiler.include_roots, [&](const auto &root) {
                std::error_code ec;
                const auto expected = layout.prefix / path;
                return fs::path(root).lexically_normal() == expected ||
                       (fs::equivalent(root, expected, ec) && !ec);
            })) {
            layout.headers.push_back(path);
        }
    }
    return layout;
}

BuildUnit official_std_unit(const Compiler &compiler, const fs::path &source,
                            const std::string &name, std::string where,
                            const Strings &flags = {}) {
    BuildUnit unit;
    unit.source = source;
    unit.display = source.string();
    unit.stamp = inspect_file(unit.display, &unit.text).stat;
    unit.std_module = true;
    unit.external = true;
    unit.origin = ProviderOrigin::Toolchain;
    unit.where = std::move(where);
    unit.provides = {name};
    unit.expected = name;
    if (name == "std.compat") {
        unit.imports = {"std"};
    }
    if (compiler.family == "clang") {
        unit.extra_flags = {"-Wno-reserved-module-identifier"};
    }
    append(unit.extra_flags, flags);
    return unit;
}
} // namespace

std::vector<BuildUnit> standard_library_modules(const Compiler &compiler,
                                                std::string &why) {
    std::vector<BuildUnit> out;
    why.clear();
    const fs::path manifest = compiler.std_module_manifest;
    const auto layout = gcc_library_layout(compiler);
    if (manifest.empty() || manifest == "<NOT PRESENT>") {
        // GCC installs these interfaces inside the matching C++ include
        // tree. A source from some other include search path is ineligible.
        for (const auto &headers : layout.headers) {
            const auto root = layout.prefix / headers;
            std::error_code ec;
            const auto real_root = fs::canonical(root, ec);
            if (ec || !within(real_root, fs::canonical(layout.prefix))) {
                continue;
            }
            for (const auto *name : {"std", "std.compat"}) {
                const auto source = root / "bits" / (std::string(name) + ".cc");
                if (!fs::is_regular_file(source, ec)) {
                    continue;
                }
                const auto real_source = fs::canonical(source, ec);
                if (ec || !within(real_source, real_root) ||
                    !trusted_toolchain_file(source) ||
                    !trusted_toolchain_file(real_source)) {
                    throw Error(
                        "untrusted installed standard library source: " +
                            source.string(),
                        2);
                }
                out.push_back(official_std_unit(compiler, source, name,
                                                "installed libstdc++ source"));
            }
            if (!out.empty()) {
                return out;
            }
        }
        why = "the driver reported no standard library manifest and no "
              "official source was found in the selected headers";
        return out;
    }
    const auto manifest_name = manifest.string();
    std::error_code ec;
    const auto real_manifest = fs::canonical(manifest, ec);
    if (!manifest.is_absolute() || ec || !trusted_toolchain_file(manifest) ||
        !trusted_toolchain_file(real_manifest)) {
        throw Error(manifest_name + " is not a trusted toolchain manifest", 2);
    }

    // A Debian-layout manifest in the driver's GCC directory may retain
    // packaged /usr paths under that version's C++ header roots.
    fs::path prefix, real_prefix;
    if (!layout.prefix.empty() &&
        manifest.filename() == "libstdc++.modules.json" &&
        fs::equivalent(manifest.parent_path(), compiler.gcc_installation, ec) &&
        !ec) {
        prefix = layout.prefix;
        real_prefix = fs::canonical(prefix);
        if (!within(real_manifest, real_prefix)) {
            throw Error(manifest_name + " resolves outside its GCC prefix " +
                            prefix.string(),
                        2);
        }
    }
    auto resolve = [&](const fs::path &base, const std::string &value,
                       bool source) -> fs::path {
        if (value.empty()) {
            throw Error("empty manifest path");
        }
        const fs::path original(value);
        auto candidate = cxx::absolute(base / original);
        fs::path header_root;
        if (!prefix.empty()) {
            for (const auto &suffix : layout.headers) {
                const auto installed = prefix / suffix;
                const auto packaged = fs::path("/usr") / suffix;
                if (original.is_absolute() &&
                    within(original.lexically_normal(), packaged)) {
                    candidate = installed /
                                original.lexically_normal().lexically_relative(
                                    packaged);
                }
                std::error_code ec;
                const auto real_headers = fs::weakly_canonical(installed, ec);
                if (within(candidate, installed) ||
                    (!original.is_absolute() && !ec &&
                     within(candidate, real_headers))) {
                    header_root = installed;
                    break;
                }
            }
        }
        std::error_code error;
        const auto real = fs::canonical(candidate, error);
        bool valid = !error;
        if (valid && source) {
            valid = trusted_toolchain_file(candidate) &&
                    trusted_toolchain_file(real);
        }
        if (valid && !source) {
            valid = fs::is_directory(real);
        }
        if (valid && !prefix.empty()) {
            const auto root = fs::weakly_canonical(header_root, error);
            valid = !header_root.empty() && !error && within(real, root) &&
                    within(root, real_prefix);
        } else if (valid && compiler.standard_library == "libstdc++") {
            // A layout we cannot relocate must still refer to this driver's
            // C++ headers, rather than another GCC installation.
            valid =
                std::ranges::any_of(compiler.include_roots, [&](const auto &p) {
                    const fs::path root(p);
                    if (std::ranges::find(root, "c++") == root.end() ||
                        root == root.root_path()) {
                        return false;
                    }
                    std::error_code root_error;
                    const auto resolved = fs::canonical(root, root_error);
                    return !root_error && within(real, resolved);
                });
        }
        if (!valid) {
            throw Error("cannot resolve trusted manifest path " + value +
                        " (identified prefix: " +
                        (prefix.empty() ? "<none>" : prefix.string()) +
                        ", local candidate: " + candidate.string() + ")");
        }
        return candidate;
    };
    const auto document = read_module_manifest(manifest, resolve);
    if (!document.problems.empty()) {
        throw Error(manifest_name + ": " + document.problems.front(), 2);
    }
    if (document.modules.empty()) {
        throw Error(manifest_name + " lists no modules", 2);
    }
    for (const auto &m : document.modules) {
        if (m.interface) {
            out.push_back(official_std_unit(
                compiler, m.source, m.logical_name,
                "standard library manifest " + manifest_name, m.flags));
        }
    }
    return out;
}

Strings time_trace_arguments(const Compiler &compiler, const Cache &cache,
                             const fs::path &script, const fs::path &source,
                             Log &log) {
    if (compiler.family != "clang") {
        return {"-ftime-report"};
    }
    const auto profiles = cache.root / "profiles";
    const auto directory =
        profiles / hash(cxx::absolute(script).string()).substr(0, 16);
    private_dir(profiles);
    private_dir(directory);
    const auto file =
        directory /
        (source.filename().string() + "-" +
         hash(cxx::absolute(source).string()).substr(0, 8) + ".json");
    log.message("Compiler profile: " + file.string());
    return {"-ftime-trace=" + file.string(), "-ftime-trace-granularity=500"};
}

std::string standard_library_suggestion(const Compiler &compiler) {
    // A manifest that exists, as a Clang prints it with these arguments.
    auto manifest_with = [](Strings args) {
        append(args, {"-stdlib=libc++", "-print-library-module-manifest-path"});
        auto r = process(ProcessSpec{args, {}, false});
        auto path = trim(r.output);
        return r.code == 0 && path.starts_with('/') &&
               fs::is_regular_file(path) && trusted_toolchain_file(path);
    };
    const auto config =
        (xdg("XDG_CONFIG_HOME", ".config") / "cxx_execute/config.conf")
            .string();
    const std::string abi =
        " (libc++ and libstdc++ are not ABI-compatible: C++ libraries the "
        "script links must use the same one)";
    if (compiler.family == "clang" &&
        std::ranges::find(compiler.compile_flags, "-stdlib=libc++") ==
            compiler.compile_flags.end()) {
        Strings args = compiler.command;
        append(args, compiler.compile_flags);
        if (manifest_with(args)) {
            return "this Clang's libc++ has them: pass "
                   "--cxxflag=-stdlib=libc++, or add cxxflags = "
                   "[\"-stdlib=libc++\"] to " +
                   config + abi;
        }
    }
    Strings candidates{"clang++"};
    for (int version = 30; version >= 19; --version) {
        candidates.push_back("clang++-" + std::to_string(version));
    }
    std::set<std::string> seen{fs::weakly_canonical(compiler.command.front())};
    for (const auto &name : candidates) {
        std::string path;
        try {
            path = find_executable(name);
        } catch (const Error &) {
            continue;
        }
        if (!seen.insert(fs::weakly_canonical(path).string()).second) {
            continue;
        }
        if (manifest_with({path})) {
            return path + " with libc++ has them: run with --compiler " + path +
                   " --cxxflag=-stdlib=libc++, or add compiler = \"" + path +
                   "\" and cxxflags = [\"-stdlib=libc++\"] to " + config + abi;
        }
    }
    return {};
}

fs::path compile_commands_record(const ArtifactStore &store,
                                 const fs::path &script) {
    return store.root() / "scripts" /
           (hash(cxx::absolute(script).string()) + ".commands");
}

bool compile_commands_present(const ArtifactStore &store,
                              const fs::path &script) {
    return safe_file(compile_commands_record(store, script)) &&
           safe_file(store.root() / "compile_commands.json");
}

void write_compile_commands(ArtifactStore &store, const fs::path &script,
                            const std::vector<CompileCommand> &commands,
                            Log &log) {
    auto store_lock = store.lock_store(true);
    const auto scripts = store.root() / "scripts";
    private_dir(scripts);
    // One writer at a time: each rewrite sees every record.
    Lock lock(store.root() / "locks" / "compile-commands.lock");

    const auto record = compile_commands_record(store, script);
    const auto key = record.stem().string();
    std::error_code ec;
    for (fs::directory_iterator it(scripts, ec), end; !ec && it != end;
         it.increment(ec)) {
        auto name = it->path().filename().string();
        if (name.starts_with(key + "-") && name.ends_with(".map")) {
            fs::remove(it->path(), ec);
        }
    }
    // Line 1: the script; then one database entry per line.
    std::string text = cxx::absolute(script).string() + "\n";
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const auto &c = commands[i];
        Strings arguments = c.arguments;
        if (!c.module_map.empty()) {
            auto map = scripts / (key + "-" + std::to_string(i) + ".map");
            atomic_write(map, c.module_map);
            for (auto &a : arguments) {
                if (a.starts_with("-fmodule-mapper=")) {
                    a = "-fmodule-mapper=" + map.string();
                }
            }
        }
        text += "{\"directory\": " + json::quote(c.directory) +
                ", \"file\": " + json::quote(c.file) + ", \"arguments\": [";
        for (std::size_t a = 0; a < arguments.size(); ++a) {
            text += (a != 0 ? ", " : "") + json::quote(arguments[a]);
        }
        text += "]}\n";
    }
    if (!safe_file(record) || read_file(record) != text) {
        atomic_write(record, text);
    }

    Strings records;
    for (fs::directory_iterator it(scripts, ec), end; !ec && it != end;
         it.increment(ec)) {
        auto name = it->path().filename().string();
        if (name.ends_with(".commands") && safe_file(it->path())) {
            records.push_back(it->path().string());
        }
    }
    std::ranges::sort(records);
    Strings entries;
    for (const auto &path : records) {
        Strings lines;
        {
            std::istringstream in(read_file(path));
            for (std::string line; std::getline(in, line);) {
                lines.push_back(std::move(line));
            }
        }
        if (lines.empty() || !fs::exists(lines.front())) {
            // The script is gone: so is its record.
            auto stem = fs::path(path).stem().string();
            fs::remove(path, ec);
            for (fs::directory_iterator it(scripts, ec), end; !ec && it != end;
                 it.increment(ec)) {
                auto name = it->path().filename().string();
                if (name.starts_with(stem + "-") && name.ends_with(".map")) {
                    fs::remove(it->path(), ec);
                }
            }
            continue;
        }
        for (std::size_t i = 1; i < lines.size(); ++i) {
            if (!lines[i].empty()) {
                entries.push_back("  " + lines[i]);
            }
        }
    }
    std::string database = "[\n";
    for (std::size_t i = 0; i < entries.size(); ++i) {
        database += entries[i] + (i + 1 < entries.size() ? ",\n" : "\n");
    }
    database += "]\n";
    const auto path = store.root() / "compile_commands.json";
    if (safe_file(path) && read_file(path) == database) {
        return;
    }
    atomic_write(path, database);
    log.message("Compilation database: " + path.string());
}

// ---------------------------------------------------------------------------

namespace {
std::mutex output_mutex;

void show(const Result &r) {
    if (!r.output.empty()) {
        std::lock_guard lock(output_mutex);
        std::cerr << r.output;
    }
}

// A unit's depfile. Under -fmodules-ts GCC appends module bookkeeping
// rules ("m.c++m: m.gcm", ".PHONY: m.c++m", "CXX_IMPORTS += ...",
// order-only "m.gcm:| obj") after the first rule; only those are accepted
// there, anything else stays ambiguous.
Strings unit_dependencies(const fs::path &depfile, bool gcc_modules) {
    auto text = read_file(depfile);
    if (!gcc_modules) {
        return dependencies(text);
    }
    std::size_t end = 0;
    for (;;) {
        auto newline = text.find('\n', end);
        if (newline == std::string::npos) {
            return dependencies(text);
        }
        const bool continued =
            newline > 0 && (text[newline - 1] == '\\' ||
                            (text[newline - 1] == '\r' && newline > 1 &&
                             text[newline - 2] == '\\'));
        end = newline + 1;
        if (!continued) {
            break;
        }
    }
    std::string joined;
    for (std::size_t i = end; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
            ++i;
            joined += ' ';
        } else {
            joined += text[i];
        }
    }
    std::istringstream rest(joined);
    std::string line;
    while (std::getline(rest, line)) {
        line = trim(line);
        if (line.empty() || line.find(".c++m") != std::string::npos ||
            line.starts_with(".PHONY:") || line.starts_with("CXX_IMPORTS") ||
            line.find(":|") != std::string::npos) {
            continue;
        }
        throw Error("ambiguous dependency file: " + line);
    }
    return dependencies(text.substr(0, end));
}

// Options that change what the driver links (the rest of the compilation
// flags are meaningless, and some warned about, for objects).
bool link_relevant(const std::string &f) {
    return f.starts_with("-stdlib=") || gcc_selection_flag(f) ||
           f == "-pthread" || f.starts_with("-fsanitize=") ||
           f.starts_with("-fno-sanitize=") || f.starts_with("-fopenmp") ||
           f == "-static" || f.starts_with("-static-") || f == "-pie" ||
           f == "-no-pie" || f.starts_with("-fuse-ld=") ||
           f.starts_with("--sysroot=") || (f.starts_with("-m") && f != "-m");
}
} // namespace

struct ProgramBuilder::State {
    fs::path input;  // the file given to the compiler
    fs::path object; // what the link reads
    fs::path bmi;    // what importers read
    std::string bmi_digest;
    fs::path header_unit;
    std::string header_unit_digest;
    Manifest inputs;
    CompileCommand command;
};

ProgramBuilder::ProgramBuilder(const Options &options, Compiler &compiler,
                               const Compiler &base, Cache &cache, Log &log,
                               ExecutionPolicy policy, ArtifactStore &store,
                               const fs::path &temp)
    : options_(options), compiler_(compiler), base_(base), cache_(cache),
      log_(log), policy_(policy), store_(store), temp_(temp) {}

ProgramBuilder::~ProgramBuilder() = default;

Strings ProgramBuilder::unit_flags(const BuildUnit &unit) const {
    Strings flags = unit_compiler(unit).compile_flags;
    if (flags.size() > 1 && flags[0] == "-iquote") {
        if (unit.external) {
            // Shared by every script: no script directory in its identity.
            flags.erase(flags.begin(), flags.begin() + 2);
        } else {
            // Each unit's own directory leads quote lookup, as for the
            // script.
            flags[1] = unit.source.parent_path().string();
        }
    }
    append(flags, unit.extra_flags);
    return flags;
}

Strings ProgramBuilder::module_flags(const BuildUnit &unit) {
    if (!options_.modules) {
        return {};
    }
    if (compiler_.family == "gcc") {
        return {"-fmodules-ts"};
    }
    if (unit.provides.empty()) {
        return {};
    }
    // Without timestamps the interface does not depend on file times; the
    // reduced form omits what importers do not need (implementation-only
    // changes then often leave it identical).
    Strings flags{"-Xclang", "-fno-pch-timestamp"};
    if (*reduced_bmi_ && !unit.generated_std) {
        flags.push_back("-fmodules-reduced-bmi");
    }
    return flags;
}

namespace {
struct StdHeaderUnit {
    fs::path path;
    std::string digest;
    Manifest inputs;
    std::optional<ArtifactLease> lease;
};

StdHeaderUnit build_std_header_unit(const Compiler &compiler,
                                    const Strings &base_flags,
                                    const fs::path &dir, const Cache &cache,
                                    ArtifactStore &store, bool rebuild,
                                    bool strict, ValidationPolicy validation,
                                    Log &log, std::stop_token stop) {
    Strings flags = base_flags;
    append(flags, {"-Xclang", "-fno-pch-timestamp", "-xc++-system-header",
                   "--precompile"});
    const auto identity = artifact_identity(
        ArtifactKind::HeaderUnit, compiler.identity, flags, "bits/stdc++.h");
    auto reuse = [&]() -> std::optional<StdHeaderUnit> {
        if (!compiler.cacheable || rebuild) {
            return std::nullopt;
        }
        auto lease = store.acquire(ArtifactKind::HeaderUnit, compiler.identity,
                                   identity, {1, 1}, validation);
        if (!lease) {
            return std::nullopt;
        }
        const auto &artifact = lease->artifact;
        const auto *record = artifact.inputs.find_file(artifact.path.string());
        if (record == nullptr) {
            return std::nullopt;
        }
        log.message("Header unit: cache HIT bits/stdc++.h");
        return StdHeaderUnit{artifact.path, hex(record->digest),
                             artifact.inputs, std::move(lease)};
    };
    if (auto hit = reuse()) {
        return std::move(*hit);
    }
    Lock lock(cache.lock_path("build-" + identity));
    if (auto hit = reuse()) {
        return std::move(*hit);
    }

    log.message("Header unit: cache MISS bits/stdc++.h");
    auto roots = compiler.include_roots;
    if (!roots.empty() && compiler.compile_flags.size() > 1 &&
        compiler.compile_flags.front() == "-iquote" &&
        roots.front() == compiler.compile_flags[1]) {
        roots.erase(roots.begin());
    }
    IncludeLookups lookups(roots, cache.root, false);
    lookups.add_forced(flags);
    Manifest inputs;
    if (strict && compiler.cacheable) {
        lookups.observe_search(inputs);
    }
    const auto window = InputWindow::open();
    const auto output = dir / "bits.pcm";
    const auto depfile = dir / "bits.d";
    CompilerInvocation command{
        compiler.command,
        flags,
        {"bits/stdc++.h"},
        DependencyScanner::compile_arguments(depfile, "std_header_unit"),
        {},
        output};
    auto result = process(ProcessSpec{command.arguments(), dir, true}, stop);
    if (result.code != 0 || !safe_file(output)) {
        throw BuildFailure(
            "experimental std provider could not build <bits/stdc++.h> with " +
                compiler.command.front() + " and libstdc++",
            result.code == 0 ? 1 : result.code, result.output);
    }
    PreprocessingHazards hazards;
    for (const auto &file : DependencyScanner::read(depfile)) {
        std::string contents;
        inputs.add_file(file, &contents);
        lookups.add_file(file, contents);
        hazards.add(contents, system_header(compiler, file), file);
    }
    if (strict && compiler.cacheable) {
        lookups.record(inputs, window);
    }
    if (auto changed = inputs.changed_in(window, cache.root, false);
        !changed.empty()) {
        throw Error("header unit input changed during compilation: " + changed);
    }
    const auto digest = file_hash(output);
    if (!compiler.cacheable || hazards.found()) {
        return {output, digest, std::move(inputs), std::nullopt};
    }
    Artifact artifact;
    artifact.kind = ArtifactKind::HeaderUnit;
    artifact.identity = identity;
    artifact.toolchain = compiler.identity;
    artifact.flags = std::move(flags);
    artifact.inputs = std::move(inputs);
    artifact.validation = validation;
    auto lease = store.publish(artifact, [&](const fs::path &destination) {
        fs::copy_file(output, destination);
    });
    return {lease.artifact.path, digest, lease.artifact.inputs,
            std::move(lease)};
}
} // namespace

LinkedProgram
ProgramBuilder::build(const std::vector<BuildUnit> &units, Manifest base,
                      const std::vector<PrebuiltModule> &prebuilt) {
    const auto count = units.size();
    const bool clang = compiler_.family == "clang";
    // Probed with the toolchain (identity metadata): no process here.
    reduced_bmi_ =
        clang && compiler_.capabilities.reduced_bmi == Capability::Available;

    std::map<std::string, std::size_t> provider;
    for (std::size_t i = 0; i < count; ++i) {
        for (const auto &name : units[i].provides) {
            if (!provider.emplace(name, i).second) {
                throw Error("module " + name + " is provided by " +
                                units[provider[name]].display + " and " +
                                units[i].display,
                            2);
            }
        }
    }
    // Direct providers, and every module each unit's compilation reads
    // (Clang needs the transitive closure named explicitly).
    std::map<std::string, const PrebuiltModule *> external_bmi;
    for (const auto &p : prebuilt) {
        external_bmi.emplace(p.name, &p);
    }
    std::vector<std::vector<std::size_t>> after(count);
    std::vector<std::set<std::string>> needed(count);
    // Prebuilt interfaces each unit reads (found by the compiler itself).
    std::vector<std::set<std::string>> needed_prebuilt(count);
    for (std::size_t i = 0; i < count; ++i) {
        for (const auto &name : units[i].imports) {
            auto p = provider.find(name);
            if (p == provider.end() && external_bmi.contains(name)) {
                needed_prebuilt[i].insert(name);
                continue;
            }
            if (p == provider.end()) {
                throw Error(units[i].display + " imports " + name +
                                ", which no unit provides",
                            2);
            }
            if (p->second >= i) {
                throw Error("module dependencies are not ordered (cycle "
                            "through " +
                                name + ")",
                            2);
            }
            after[i].push_back(p->second);
            needed[i].insert(name);
            needed[i].insert(needed[p->second].begin(),
                             needed[p->second].end());
            needed_prebuilt[i].insert(needed_prebuilt[p->second].begin(),
                                      needed_prebuilt[p->second].end());
        }
    }

    std::vector<State> states(count);
    std::mutex leases_mutex;
    // compiler_ is read by every unit: a bypass is applied after them.
    std::string bypass;
    const auto strict = options_.validate_external_dependencies;
    const auto validation =
        strict ? ValidationPolicy::External : ValidationPolicy::Direct;
    const auto unit_policy = ExecutionPolicy{1, 1};

    auto build_unit = [&](std::size_t i, std::stop_token stop) {
        check_interrupted();
        const auto &unit = units[i];
        auto validate_std_source = [&] {
            if (unit.std_module && !unit.generated_std &&
                file_stat(unit.source) != unit.stamp) {
                throw Error("standard library module source changed: " +
                            unit.display);
            }
        };
        validate_std_source();
        auto &state = states[i];
        // The standard library's modules serve every project: always in
        // the user cache.
        auto store = unit.external ? ArtifactStore::global(cache_) : store_;
        const auto &toolchain = unit_compiler(unit);
        const auto dir = temp_ / ("unit-" + std::to_string(i));
        private_dir(dir);

        // The script, and any unit starting with "#!", compile from a copy
        // naming the original (#line) without that line.
        if (unit.generated_std) {
            state.input = unit.source;
            Lock source_lock(cache_.lock_path(unit.source.filename().string()));
            if (!safe_file(state.input) ||
                read_file(state.input) != unit.text) {
                atomic_write(state.input, unit.text);
            }
        } else if (unit.main || unit.text.starts_with("#!")) {
            state.input = dir / unit.source.filename();
            write_file(state.input, effective_source(unit.text, unit.display));
        } else {
            state.input = unit.source;
        }
        const bool interface = !unit.provides.empty();
        const std::string language = interface && clang ? "c++-module" : "c++";
        Strings flags = unit_flags(unit);
        std::optional<StdHeaderUnit> header;
        if (unit.generated_std) {
            header = build_std_header_unit(toolchain, flags, dir, cache_, store,
                                           options_.rebuild, strict, validation,
                                           log_, stop);
            state.header_unit = header->path;
            state.header_unit_digest = header->digest;
            if (header->lease) {
                std::lock_guard lock(leases_mutex);
                leases_.push_back(std::move(*header->lease));
            }
        }
        append(flags, module_flags(unit));
        append(flags, {"-x", language});

        Strings requires_modules;
        Strings maps, header_arguments;
        auto add_header = [&](const State &producer) {
            if (!producer.header_unit.empty()) {
                requires_modules.push_back("bits/stdc++.h=" +
                                           producer.header_unit_digest);
                header_arguments.push_back("-fmodule-file=" +
                                           producer.header_unit.string());
            }
        };
        add_header(state);
        for (const auto &name : needed[i]) {
            const auto &p = states[provider.at(name)];
            add_header(p);
            requires_modules.push_back(name + "=" + p.bmi_digest);
            maps.push_back(name + "=" + p.bmi.string());
        }
        // Prebuilt interfaces: identified by their contents, found by the
        // compiler in their (forwarded) directories.
        Strings forwarded;
        for (const auto &name : needed_prebuilt[i]) {
            const auto *p = external_bmi.at(name);
            requires_modules.push_back(name + "=" + p->bmi_digest);
            if (std::ranges::find(forwarded, p->directory.string()) ==
                forwarded.end()) {
                forwarded.push_back(p->directory.string());
            }
        }
        const auto input_key =
            hash(pack({unit.source.string(), unit.display, unit.text}));
        const auto object_id =
            artifact_identity(ArtifactKind::ObjectFile, toolchain.identity,
                              flags, input_key, requires_modules);
        const auto bmi_id =
            artifact_identity(ArtifactKind::ModuleInterface, toolchain.identity,
                              flags, input_key, requires_modules);

        // Arguments that name module interfaces of this build.
        Strings module_arguments = header_arguments;
        fs::path mapper;
        if (clang) {
            for (const auto &m : maps) {
                module_arguments.push_back("-fmodule-file=" + m);
            }
            // Native lookup for what no source provides; explicit
            // mappings take precedence over it.
            for (const auto &d : forwarded) {
                module_arguments.push_back("-fprebuilt-module-path=" + d);
            }
        } else if (options_.modules) {
            mapper = dir / "module.map";
            module_arguments.push_back("-fmodule-mapper=" + mapper.string());
        }
        auto record_command = [&] {
            state.command.directory = fs::current_path().string();
            state.command.file = unit.source.string();
            state.command.arguments = compiler_.command;
            append(state.command.arguments, flags);
            append(state.command.arguments, module_arguments);
            append(state.command.arguments, {"-c", unit.source.string()});
            if (!mapper.empty()) {
                // The interfaces as stored (the build's mapper names its
                // own output in a temporary directory).
                for (const auto &name : needed[i]) {
                    state.command.module_map +=
                        name + " " + states[provider.at(name)].bmi.string() +
                        "\n";
                }
                for (const auto &name : needed_prebuilt[i]) {
                    state.command.module_map +=
                        name + " " + external_bmi.at(name)->bmi.string() + "\n";
                }
                for (const auto &name : unit.provides) {
                    state.command.module_map +=
                        name + " " + state.bmi.string() + "\n";
                }
            }
        };

        auto reuse = [&]() -> bool {
            if (!compiler_.cacheable || options_.rebuild ||
                (header && !header->lease)) {
                return false;
            }
            auto object =
                store.acquire(ArtifactKind::ObjectFile, toolchain.identity,
                              object_id, unit_policy, validation);
            if (!object) {
                return false;
            }
            std::optional<ArtifactLease> bmi;
            if (interface) {
                bmi = store.acquire(ArtifactKind::ModuleInterface,
                                    toolchain.identity, bmi_id, unit_policy,
                                    validation);
                if (!bmi) {
                    return false;
                }
                const auto *record =
                    bmi->artifact.inputs.find_file(bmi->artifact.path.string());
                if (record == nullptr) {
                    return false;
                }
                state.bmi = bmi->artifact.path;
                state.bmi_digest = hex(record->digest);
            }
            state.object = object->artifact.path;
            state.inputs = object->artifact.inputs;
            std::lock_guard lock(leases_mutex);
            leases_.push_back(std::move(*object));
            if (bmi) {
                leases_.push_back(std::move(*bmi));
            }
            return true;
        };
        if (reuse()) {
            log_.message("Object cache: HIT " + unit.display);
            record_command();
            return;
        }
        // One build per identity at a time (concurrent runs, projects
        // sharing the standard library module): the others then reuse it.
        Lock building(cache_.lock_path("build-" + object_id));
        if (reuse()) {
            log_.message("Object cache: HIT " + unit.display +
                         " (built concurrently)");
            record_command();
            return;
        }

        const auto object_out = dir / "object.o";
        const auto bmi_out = dir / (clang ? "interface.pcm" : "interface.gcm");
        const auto depfile = dir / "unit.d";
        if (!mapper.empty()) {
            std::string lines;
            for (const auto &name : needed[i]) {
                lines +=
                    name + " " + states[provider.at(name)].bmi.string() + "\n";
            }
            for (const auto &name : needed_prebuilt[i]) {
                lines +=
                    name + " " + external_bmi.at(name)->bmi.string() + "\n";
            }
            for (const auto &name : unit.provides) {
                lines += name + " " + bmi_out.string() + "\n";
            }
            write_file(mapper, lines);
        }

        Manifest manifest;
        if (header) {
            for (const auto &file : header->inputs.files()) {
                if (!within(file.path, cache_.root)) {
                    manifest.add_record(file);
                }
            }
            for (const auto &directory : header->inputs.dirs()) {
                manifest.add_record(directory);
            }
        }
        bool cacheable = compiler_.cacheable;
        std::string reason;
        if (header && !header->lease) {
            cacheable = false;
            reason = "header unit cannot be reused";
        }
        // Search directories are observed before compiling (one created
        // meanwhile is not mistaken for one the compiler saw); the lookups
        // made in them after, from the files it read.
        Strings roots = toolchain.include_roots;
        if (unit.external && !roots.empty() &&
            !compiler_.include_roots.empty() &&
            roots.front() == compiler_.include_roots.front()) {
            roots.erase(roots.begin()); // the script's directory
        }
        roots.push_back(unit.source.parent_path().string());
        for (std::size_t f = 0; f < unit.extra_flags.size(); ++f) {
            const auto &flag = unit.extra_flags[f];
            for (std::string_view prefix : {"-isystem", "-idirafter", "-I"}) {
                if (flag == prefix && f + 1 < unit.extra_flags.size()) {
                    roots.push_back(unit.extra_flags[++f]);
                    break;
                }
                if (flag.starts_with(prefix) && flag.size() > prefix.size()) {
                    roots.push_back(flag.substr(prefix.size()));
                    break;
                }
            }
        }
        IncludeLookups lookups(roots, cache_.root, !clang);
        lookups.add_forced(flags);
        if (cacheable && strict) {
            lookups.observe_search(manifest);
        }

        CompilerInvocation invocation{
            compiler_.command,
            flags,
            {state.input.string()},
            DependencyScanner::compile_arguments(depfile, "cxx_execute_unit"),
            {},
            object_out};
        append(invocation.flags, module_arguments);
        if (!clang && options_.modules) {
            // Module relationships are already in the build graph. The
            // depfile needs only file inputs, across GCC rule formats.
            invocation.dependencies.push_back("-Mno-modules");
        }
        if (options_.time_trace) {
            append(invocation.flags,
                   time_trace_arguments(compiler_, cache_, options_.script,
                                        unit.source, log_));
        }
        invocation.flags.push_back("-c");
        if (interface && clang) {
            invocation.flags.push_back("-fmodule-output=" + bmi_out.string());
        }
        log_.message(
            std::string(interface ? "Building module " : "Compiling ") +
            unit.display);
        const auto window = InputWindow::open();
        // GCC writes its build time into a CMI unless SOURCE_DATE_EPOCH is
        // set: fixed, identical interfaces are identical files (importers
        // are keyed by their digest). A unit using clock macros is then
        // compiled again without it, as written.
        const bool fixed_epoch = interface && !clang && options_.modules;
        auto compile = [&](bool epoch) {
            ProcessSpec spec{invocation.arguments(), dir, true};
            if (epoch) {
                spec.environment = {"SOURCE_DATE_EPOCH=0"};
            }
            return process(spec, stop);
        };
        auto result = compile(fixed_epoch);
        validate_std_source();
        if (result.code != 0) {
            throw BuildFailure("compilation failed: " + unit.display,
                               result.code, result.output);
        }
        // Warnings: an installed interface's are the library's (shown
        // with --verbose); the others are the script author's.
        if (!unit.external) {
            show(result);
        } else if (!result.output.empty()) {
            log_.message("Warnings from " + unit.display + ":\n" +
                         result.output);
        }
        if (!safe_file(object_out) || (interface && !safe_file(bmi_out))) {
            throw Error("the compiler did not produce the outputs of " +
                            unit.display,
                        1);
        }

        try {
            PreprocessingHazards hazards;
            hazards.add(unit.text, unit.external, unit.display);
            if (!unit.generated_std && !unit.from_stdin() &&
                state.input != unit.source) {
                manifest.add_file(unit.source);
            }
            lookups.add_source(unit.source, unit.text);
            // Prebuilt interfaces read through the compiler's own lookup.
            for (const auto &name : needed_prebuilt[i]) {
                manifest.add_record(external_bmi.at(name)->record);
            }
            std::string contents;
            for (const auto &path :
                 unit_dependencies(depfile, options_.modules && !clang)) {
                // Module interfaces of this build (identified by digest)
                // and GCC's module targets ("m.c++-module") are not inputs.
                if (within(path, cache_.root) || within(path, store.root()) ||
                    within(path, store_.root()) || !fs::is_regular_file(path)) {
                    continue;
                }
                manifest.add_file(path, &contents);
                lookups.add_file(path, contents);
                if (!hazards.found()) {
                    hazards.add(contents,
                                unit.external || system_header(compiler_, path),
                                path);
                }
            }
            if (hazards.found()) {
                cacheable = false;
                reason = "volatile or opaque header: " + hazards.reason();
                if (fixed_epoch) {
                    auto again = compile(false);
                    if (again.code != 0) {
                        show(again);
                        throw Error("compilation failed: " + unit.display,
                                    again.code);
                    }
                }
            }
            if (strict && cacheable) {
                lookups.record(manifest, window);
                if (!lookups.fallback().empty()) {
                    log_.message("Include lookups (" + unit.display +
                                 "): " + lookups.fallback() +
                                 "; search directories traversed");
                }
            }
            if (auto changed = manifest.changed_in(window, cache_.root, false);
                !changed.empty()) {
                cacheable = false;
                reason = "input changed during compilation: " + changed;
            }
        } catch (const Error &e) {
            cacheable = false;
            reason = e.what();
        }

        if (!cacheable) {
            if (compiler_.cacheable) {
                log_.message("Object cache: BYPASS " + unit.display + " (" +
                             reason + ")");
                std::lock_guard lock(leases_mutex);
                if (bypass.empty()) {
                    bypass = reason;
                }
            }
            state.object = object_out;
            if (interface) {
                state.bmi = bmi_out;
                state.bmi_digest = hex(digest_of(read_file(bmi_out)));
            }
            state.inputs = std::move(manifest);
            record_command();
            return;
        }

        auto publish = [&](ArtifactKind kind, const std::string &identity,
                           const fs::path &produced) {
            Artifact artifact;
            artifact.kind = kind;
            artifact.identity = identity;
            artifact.toolchain = toolchain.identity;
            artifact.flags = flags;
            artifact.inputs = manifest;
            artifact.requires_artifacts = requires_modules;
            artifact.validation = validation;
            // A copy: the store may be on another filesystem (workspace).
            return store.publish(artifact, [&](const fs::path &out) {
                fs::copy_file(produced, out);
            });
        };
        auto object = publish(ArtifactKind::ObjectFile, object_id, object_out);
        state.object = object.artifact.path;
        std::optional<ArtifactLease> bmi;
        if (interface) {
            bmi = publish(ArtifactKind::ModuleInterface, bmi_id, bmi_out);
            state.bmi = bmi->artifact.path;
            const auto *record =
                bmi->artifact.inputs.find_file(state.bmi.string());
            state.bmi_digest = record != nullptr
                                   ? hex(record->digest)
                                   : hex(digest_of(read_file(state.bmi)));
        }
        state.inputs = std::move(manifest);
        record_command();
        std::lock_guard lock(leases_mutex);
        leases_.push_back(std::move(object));
        if (bmi) {
            leases_.push_back(std::move(*bmi));
        }
    };

    auto begin = Clock::now();
    run_graph(after, std::max(1U, policy_.max_subprocesses), build_unit);
    log_.timing("Unit compilation", begin);
    if (!bypass.empty()) {
        compiler_.bypass(bypass);
    }

    // Link: one driver invocation over every object.
    begin = Clock::now();
    LinkedProgram linked;
    linked.executable = temp_ / "program";
    const auto linkdeps = temp_ / "link.d";
    Strings link_flags;
    for (std::size_t i = 0; i < compiler_.compile_flags.size(); ++i) {
        const auto &f = compiler_.compile_flags[i];
        if (link_relevant(f)) {
            link_flags.push_back(f);
        }
        if (compiler_flag_has_operand(f)) {
            ++i;
        }
    }
    CompilerInvocation invocation{compiler_.command, link_flags,       {}, {},
                                  options_.flags.ld, linked.executable};
    for (const auto &s : states) {
        invocation.inputs.push_back(s.object.string());
    }
    append(invocation.link, options_.flags.libs);
    extract_gcc_selection(invocation.link);
    append(invocation.link, runtime_library_flags(compiler_));
    if (compiler_.link_dependencies()) {
        append(invocation.link, DependencyScanner::link_arguments(linkdeps));
    }
    log_.message("Linking " + std::to_string(count) + " objects");
    auto result = process(invocation.arguments(), temp_);
    if (result.code != 0) {
        throw BuildFailure("link failed", result.code, result.output);
    }
    show(result);
    if (!safe_file(linked.executable)) {
        throw Error("the linker did not produce a regular executable", 1);
    }

    linked.manifest = std::move(base);
    const auto global_root = ArtifactStore::global(cache_).root();
    for (const auto &s : states) {
        for (const auto &f : s.inputs.files()) {
            if (!within(f.path, cache_.root) &&
                !within(f.path, store_.root())) {
                linked.manifest.add_record(f);
            }
        }
        for (const auto &d : s.inputs.dirs()) {
            linked.manifest.add_record(d);
        }
        linked.commands.push_back(s.command);
    }
    if (compiler_.link_dependencies()) {
        for (const auto &path : DependencyScanner::read(linkdeps)) {
            if (within(path, cache_.root) || within(path, store_.root()) ||
                within(path, global_root) || within(path, temp_)) {
                continue;
            }
            linked.manifest.add_file(path, nullptr, &compiler_.toolchain);
            linked.libraries.push_back(path);
        }
    }
    log_.timing("Link", begin);
    return linked;
}

} // namespace cxx
