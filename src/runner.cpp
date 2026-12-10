// A run of a script, in stages:
//   1. invocation: options, the units' sources; the fast lookup (exists and
//      direct receipts) executes a cached binary before anything else
//      (no toolchain discovery, workers, scanner or package query);
//   2. toolchain discovery, explicit packages, dependency scanning and
//      automatic package resolution (each only when its policy asks);
//   3. the build plan and the binary cache (a validated binary executes);
//   4. the build: the traditional single compile-and-link for one unit
//      without modules, otherwise objects and module interfaces (stored
//      artifacts) linked together; publication; execution.
#include "build.hpp"
#include "cxx_execute.hpp"
#include "default_pch.hpp"
#include "packages.hpp"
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

// Spellings of the #include directives of a file (lexical: conditional
// inclusion is not evaluated, so a spelling may be one the preprocessor
// skipped; only spellings that also name an observed file are used).
std::set<std::string> include_spellings(std::string_view text) {
    std::set<std::string> out;
    std::size_t at = 0;
    while (at < text.size()) {
        auto end = text.find('\n', at);
        auto line =
            text.substr(at, end == std::string_view::npos ? end : end - at);
        at = end == std::string_view::npos ? text.size() : end + 1;
        auto t = trim(line);
        if (!t.starts_with('#')) {
            continue;
        }
        t = trim(t.substr(1));
        if (!t.starts_with("include") || t.starts_with("include_next")) {
            continue;
        }
        t = trim(t.substr(7));
        if (t.size() < 3 || (t[0] != '<' && t[0] != '"')) {
            continue;
        }
        auto close = t.find(t[0] == '<' ? '>' : '"', 1);
        if (close != std::string::npos && close > 1) {
            out.insert(t.substr(1, close - 1));
        }
    }
    return out;
}

std::string joined(const Strings &items) {
    std::string out;
    for (const auto &item : items) {
        out += (out.empty() ? "" : ", ") + item;
    }
    return out;
}

class Invocation {
  public:
    Invocation(Options options, Log &log, Cache &cache)
        : o_(std::move(options)), base_flags_(o_.flags), log_(log),
          cache_(cache) {}

    int run();

  private:
    Options o_;
    // --compile-commands without this script's entry (or the database):
    // cached binaries are not used, so the build writes it again.
    bool database_missing_ = false;
    const Flags base_flags_; // before package flags
    Log &log_;
    Cache &cache_;
    fs::path script_;
    std::vector<BuildUnit> units_; // the script first, then sources
    std::string selection_;
    Strings program_;

    std::string exists_key_;
    fs::path exists_metadata_;
    std::string direct_key_;
    fs::path direct_metadata_;
    std::unique_ptr<Lock> direct_lock_;

    ExecutionPolicy policy_;
    Compiler compiler_;
    std::unique_ptr<PackageResolver> resolver_;
    Strings linked_packages_; // pkg-config modules whose flags apply
    Strings auto_packages_;   // of those, chosen by auto_link
    BuildPlan plan_;
    bool program_build_ = false;
    // modules = auto: the plain build failed and the scanner found module
    // directives it could not see lexically; built again with modules.
    bool modules_confirmed_ = false;

    // Stage 1.
    void read_units();
    void enable_modules(const std::string &reason);
    bool scanner_finds_modules();
    std::string policy_fields() const;
    void fast_lookup();
    void publish_exists(const fs::path &binary);
    void publish_direct(const fs::path &binary);
    // Stage 2.
    void discover_toolchain();
    PackageResolver &resolver();
    void apply_packages(const Strings &modules);
    void scan_dependencies();
    Strings
    found_header_packages(const std::vector<DependencyScanResult> &results);
    // Stage 3.
    void plan_build();
    void order_module_units();
    // Stage 4.
    int build_single();
    int build_program();
    void confirm_links(const Strings &libraries) const;
    [[noreturn]] void execute_program(const Fd &fd);
};

// ---------------------------------------------------------------------------
// Stage 1: invocation and fast lookup.

void Invocation::read_units() {
    script_ = cxx::absolute(o_.script);
    if (!fs::is_regular_file(script_)) {
        throw Error("script is not a regular file: " + o_.script);
    }
    BuildUnit main;
    main.source = script_;
    main.display = o_.script;
    main.main = true;
    main.stamp = file_stat(script_);
    main.text = read_file(script_);
    if (file_stat(script_) != main.stamp) {
        throw Error("script changed while being read; retry the invocation", 1);
    }
    units_.push_back(std::move(main));
    for (const auto &source : o_.sources) {
        if (!fs::is_regular_file(source)) {
            throw Error("source is not a regular file: " + source);
        }
        BuildUnit unit;
        unit.source = source;
        unit.display = source;
        unit.stamp = file_stat(source);
        unit.text = read_file(source);
        units_.push_back(std::move(unit));
    }
    // modules = auto: lexical evidence is enough to enable them (a unit
    // without any keeps the plain build; a failure there asks the scanner,
    // see scanner_finds_modules()).
    if (o_.modules_policy == FeaturePolicy::Automatic && !o_.modules) {
        for (const auto &u : units_) {
            if (declares_modules(u.text)) {
                enable_modules(u.display + " declares or imports modules");
                break;
            }
        }
    }
    selection_ =
        o_.pch ? (o_.pch_header.empty() ? std::string(default_pch)
                                        : cxx::absolute(o_.pch_header).string())
               : "no-pch";
    program_ = {o_.script};
    append(program_, o_.program_args);
}

void Invocation::enable_modules(const std::string &reason) {
    if (o_.pch) {
        throw Error(reason +
                        "; modules = auto cannot enable them with a PCH (a "
                        "prefix header cannot precede a module declaration): "
                        "use --no-pch, or --no-modules",
                    2);
    }
    o_.modules = true;
    o_.dependency_tracking = true;
    log_.message("Modules: enabled (auto: " + reason + ")");
}

// After a failed plain build with modules = auto: whether the compiler's
// own scanner sees module directives in the script (an import in an
// included header is invisible to the lexical test).
bool Invocation::scanner_finds_modules() {
    if (o_.modules_policy != FeaturePolicy::Automatic || o_.modules || o_.pch ||
        units_.size() != 1) {
        return false;
    }
    try {
        Scanner scanner(o_, compiler_, cache_, log_, policy_);
        auto backend =
            compiler_.family == "clang" ? ScanBackend::Clang : ScanBackend::Gcc;
        auto results =
            scanner.scan_all({{script_, backend, {}, o_.scan_cache}});
        const auto &r = results.front();
        return r.status != ScanStatus::Unsupported &&
               r.status != ScanStatus::Invalid &&
               (!r.provides.empty() || !r.requires_modules.empty());
    } catch (const Error &e) {
        log_.message("Modules: no confirmation from the scanner: " +
                     std::string(e.what()));
        return false;
    }
}

// Options beyond the traditional ones; empty when none is set, so receipts
// of scripts that use none keep their keys.
std::string Invocation::policy_fields() const {
    if (!o_.dependency_tracking && !o_.auto_link && !o_.modules &&
        o_.packages.empty() && o_.sources.empty() && !o_.static_link &&
        !o_.workspace_artifacts && !o_.compile_commands) {
        return {};
    }
    // compile_commands too: a run asking for the database builds it (a
    // direct hit of a run that did not would skip it).
    return pack({"policies-1", o_.dependency_tracking ? "tracking" : "",
                 o_.auto_link ? "auto-link" : "", o_.modules ? "modules" : "",
                 o_.static_link ? "static" : "",
                 o_.workspace_artifacts ? "workspace" : "global",
                 o_.compile_commands ? "compile-commands" : "",
                 pack(o_.packages), pack(o_.sources)});
}

void Invocation::fast_lookup() {
    if (o_.compile_commands &&
        !compile_commands_present(ArtifactStore::workspace(workspace_root(o_)),
                                  o_.script)) {
        database_missing_ = true;
        log_.message("Compilation database: no entry for this script");
    }
    // --cache=exists: the receipt names the binary last built or used for
    // this script path and these options; the source is not read. Keyed
    // like the direct receipt, without the contents.
    Strings exists_fields{
        std::string(format_version),
        "exists-1",
        o_.script,
        cxx::absolute(o_.script).string(),
        o_.compiler,
        pack(o_.compiler_args),
        o_.standard,
        o_.standard_explicit ? "explicit" : "automatic",
        o_.optimization,
        pack(o_.flags.ordered),
        pack(o_.flags.ld),
        pack(o_.flags.libs),
        o_.pch
            ? (o_.pch_header.empty() ? "pch-default" : "pch:" + o_.pch_header)
            : "no-pch",
        fs::current_path().string(),
        environment_identity()};
    if (auto policies = policy_fields(); !policies.empty()) {
        exists_fields.push_back(policies);
    }
    exists_key_ = hash(pack(exists_fields));
    exists_metadata_ = cache_.root / "metadata" / ("exists-" + exists_key_);
    if (o_.cache_mode == CacheMode::Exists && !o_.rebuild &&
        !database_missing_ && safe_file(exists_metadata_)) {
        auto lookup_start = Clock::now();
        try {
            auto receipt = Manifest::parse(read_file(exists_metadata_));
            std::string reason;
            bool refreshed = false;
            if (receipt.extra == Strings{exists_key_} &&
                receipt.files().size() == 1 && receipt.dirs().empty() &&
                fs::path(receipt.files()[0].path).parent_path() ==
                    cache_.root / "binaries" &&
                receipt.valid(reason, refreshed)) {
                auto fd = executable_fd(receipt.files()[0].path);
                log_.message("Binary cache: HIT (exists: source not checked)");
                log_.timing("Cache lookup", lookup_start);
                log_.report();
                Strings program{o_.script};
                append(program, o_.program_args);
                execute(fd.value, program);
            }
            log_.message(
                "Exists cache entry not usable" +
                (reason.empty() ? std::string() : " (" + reason + ")"));
        } catch (const Error &e) {
            if (e.code == 126) {
                throw;
            }
            log_.message("Exists cache entry ignored: " +
                         std::string(e.what()));
        }
    }

    read_units();

    // A small receipt lets the default policy execute before toolchain
    // discovery or external dependency validation. Only the published
    // binary itself is checked; sources and effective options are part of
    // the key.
    if (o_.cache_mode != CacheMode::Source &&
        o_.cache_mode != CacheMode::Exists) {
        return;
    }
    const auto &main = units_.front();
    Strings fields{std::string(format_version),
                   "direct-1",
                   effective_source(main.text, o_.script),
                   o_.script,
                   script_.string(),
                   o_.compiler,
                   pack(o_.compiler_args),
                   o_.standard,
                   o_.standard_explicit ? "explicit" : "automatic",
                   o_.optimization,
                   pack(o_.flags.ordered),
                   pack(o_.flags.ld),
                   pack(o_.flags.libs),
                   selection_,
                   fs::current_path().string(),
                   environment_identity()};
    if (auto policies = policy_fields(); !policies.empty()) {
        fields.push_back(policies);
        for (std::size_t i = 1; i < units_.size(); ++i) {
            fields.push_back(units_[i].text);
        }
    }
    direct_key_ = hash(pack(fields));
    direct_metadata_ = cache_.root / "metadata" / ("direct-" + direct_key_);
    direct_lock_ =
        std::make_unique<Lock>(cache_.lock_path("direct-" + direct_key_));
    auto lookup_start = Clock::now();
    if (o_.rebuild || database_missing_ || !safe_file(direct_metadata_)) {
        return;
    }
    try {
        auto receipt = Manifest::parse(read_file(direct_metadata_));
        std::string reason;
        bool refreshed = false;
        if (receipt.extra == Strings{direct_key_} &&
            receipt.files().size() == 1 && receipt.dirs().empty() &&
            fs::path(receipt.files()[0].path).parent_path() ==
                cache_.root / "binaries" &&
            receipt.valid(reason, refreshed)) {
            auto fd = executable_fd(receipt.files()[0].path);
            if (refreshed) {
                atomic_write(direct_metadata_, receipt.serialize());
            }
            publish_exists(receipt.files()[0].path);
            log_.message("Binary cache: HIT (external validation disabled)");
            log_.message("PCH: not loaded (binary HIT)");
            log_.timing("Cache lookup", lookup_start);
            log_.report();
            execute(fd.value, program_);
        }
    } catch (const Error &e) {
        if (e.code == 126) {
            throw;
        }
        log_.message("Direct cache entry ignored: " + std::string(e.what()));
    }
}

// Points the exists receipt at a binary just built or validated.
void Invocation::publish_exists(const fs::path &binary) {
    try {
        if (safe_file(exists_metadata_)) {
            auto current = Manifest::parse(read_file(exists_metadata_));
            std::string reason;
            bool refreshed = false;
            // Same path is not enough: a rebuild replaces the file.
            if (current.extra == Strings{exists_key_} &&
                current.files().size() == 1 &&
                current.files()[0].path == binary.string() &&
                current.valid(reason, refreshed) && !refreshed) {
                return;
            }
        }
    } catch (const Error &) {
    }
    Manifest receipt;
    receipt.extra = {exists_key_};
    receipt.add_file(binary);
    // Collection removes a metadata temporary only under its key's lock.
    Lock lock(cache_.lock_path("exists-" + exists_key_));
    atomic_write(exists_metadata_, receipt.serialize());
}

void Invocation::publish_direct(const fs::path &binary) {
    publish_exists(binary);
    if (!direct_metadata_.empty()) {
        Manifest receipt;
        receipt.extra = {direct_key_};
        receipt.add_file(binary);
        atomic_write(direct_metadata_, receipt.serialize());
    }
}

// ---------------------------------------------------------------------------
// Stage 2: toolchain, packages, scanning.

PackageResolver &Invocation::resolver() {
    if (!resolver_) {
        resolver_ = std::make_unique<PackageResolver>(o_, compiler_, cache_,
                                                      log_, policy_);
    }
    return *resolver_;
}

// The flags of every selected module replace earlier package flags; the
// toolchain is identified again with them, so they are classified and part
// of every identity (PCH, objects, interfaces, binary).
void Invocation::apply_packages(const Strings &modules) {
    auto resolution = resolver().resolve_modules(modules);
    if (resolution.confidence != Confidence::Reliable) {
        throw Error("package resolution failed: " + resolution.describe(), 2);
    }
    o_.flags = base_flags_;
    append(o_.flags.cpp, resolution.cflags);
    append(o_.flags.ordered, resolution.cflags);
    append(o_.flags.libs, resolution.libs);
    linked_packages_ = modules;
    auto begin = Clock::now();
    compiler_ = discover(o_, cache_, log_, policy_);
    log_.timing("Compiler identity (package flags)", begin);
    Strings described;
    for (std::size_t i = 0; i < resolution.modules.size(); ++i) {
        described.push_back(resolution.modules[i] +
                            (i < resolution.versions.size()
                                 ? " " + resolution.versions[i]
                                 : std::string()));
    }
    log_.message("Packages: " + joined(described));
}

void Invocation::discover_toolchain() {
    auto begin = Clock::now();
    compiler_ = discover(o_, cache_, log_, policy_);
    log_.timing("Compiler identity", begin);
    // Explicit packages need no scan.
    if (!o_.packages.empty()) {
        begin = Clock::now();
        apply_packages(o_.packages);
        log_.timing("Package resolution", begin);
    }
}

Strings Invocation::found_header_packages(
    const std::vector<DependencyScanResult> &results) {
    // Headers spelled in the units' own #include directives and observed
    // in the scan: a header found only through the standard library (TBB
    // through libstdc++'s parallel algorithms) is not the script's
    // dependency.
    std::set<std::string> spelled;
    std::set<std::string> own_directories;
    for (const auto &u : units_) {
        own_directories.insert(u.source.parent_path().string());
    }
    for (const auto &r : results) {
        for (const auto &f : r.files) {
            if (f.evidence != Evidence::Observed ||
                (f.role != FileRole::Source &&
                 f.role != FileRole::LocalHeader)) {
                continue;
            }
            try {
                auto names = include_spellings(read_file(f.path));
                spelled.insert(names.begin(), names.end());
            } catch (const Error &) {
            }
        }
    }
    std::set<std::string> candidates;
    for (const auto &r : results) {
        for (const auto &f : r.files) {
            if (f.role != FileRole::SystemHeader &&
                f.role != FileRole::LocalHeader) {
                continue;
            }
            // The standard library, and the units' own headers.
            if (f.path.find("/c++/") != std::string::npos ||
                std::ranges::any_of(own_directories, [&](const auto &d) {
                    return within(f.path, d);
                })) {
                continue;
            }
            for (const auto &s : spelled) {
                if (f.path.ends_with("/" + s)) {
                    candidates.insert(f.path);
                    break;
                }
            }
        }
    }
    Strings modules;
    for (const auto &header : candidates) {
        auto resolution = resolver().find_header(header);
        if (resolution.confidence == Confidence::Reliable) {
            for (const auto &m : resolution.modules) {
                if (std::ranges::find(modules, m) == modules.end()) {
                    modules.push_back(m);
                }
            }
        } else if (resolution.confidence == Confidence::Ambiguous &&
                   std::ranges::none_of(
                       resolution.candidates, [&](const auto &c) {
                           return std::ranges::find(o_.packages, c) !=
                                  o_.packages.end();
                       })) {
            std::cerr << "cxx_execute: auto-link: " << header
                      << " is ambiguous; choose with --package or packages = "
                         "[...]:\n"
                      << resolution.describe();
        } else {
            log_.message("Auto-link: no package metadata for " + header);
        }
    }
    return modules;
}

void Invocation::scan_dependencies() {
    if (!o_.dependency_tracking) {
        return;
    }
    // Header units are refused before scanning: GCC cannot even scan an
    // import of a header unit that is not built yet.
    if (o_.modules) {
        for (const auto &u : units_) {
            if (auto d = module_directives(u.text); !d.header_units.empty()) {
                throw Error(u.display + ": header units (import " +
                                d.header_units.front() +
                                ";) are not supported; #include the header "
                                "or use a named module",
                            2);
            }
        }
    }
    auto begin = Clock::now();
    // With modules enabled the module-aware backend is used whatever the
    // units look like (the lexical selection is only a hint).
    const auto backend = o_.modules
                             ? (compiler_.family == "clang" ? ScanBackend::Clang
                                                            : ScanBackend::Gcc)
                             : ScanBackend::Auto;
    Scanner scanner(o_, compiler_, cache_, log_, policy_);
    auto scan = [&](const Strings &extra) {
        std::vector<ScanRequest> requests;
        for (const auto &u : units_) {
            requests.push_back({u.source, backend, extra, o_.scan_cache});
        }
        return scanner.scan_all(requests);
    };
    auto results = scan({});
    log_.timing("Dependency scan", begin);

    if (o_.auto_link) {
        // Package flags change the preprocessing environment (include
        // directories, macros): scan again until the selection is stable.
        begin = Clock::now();
        for (unsigned round = 0;; ++round) {
            Strings selected = o_.packages;
            auto outcome = resolver().resolve_missing(results, scan);
            for (const auto &r : outcome.resolutions) {
                if (r.confidence != Confidence::Reliable) {
                    continue;
                }
                for (const auto &m : r.modules) {
                    if (std::ranges::find(selected, m) == selected.end()) {
                        selected.push_back(m);
                    }
                }
            }
            for (const auto &m : found_header_packages(outcome.units)) {
                if (std::ranges::find(selected, m) == selected.end()) {
                    selected.push_back(m);
                }
            }
            if (selected == linked_packages_) {
                results = std::move(outcome.units);
                break;
            }
            if (round == 3) {
                throw Error("auto-link: the package selection did not "
                            "stabilize after 3 rounds",
                            2);
            }
            const auto flags_before = compiler_.compile_flags;
            apply_packages(selected);
            auto_packages_.assign(
                selected.begin() +
                    static_cast<std::ptrdiff_t>(o_.packages.size()),
                selected.end());
            if (compiler_.compile_flags == flags_before) {
                // Same preprocessing environment: the scan stands.
                results = std::move(outcome.units);
                break;
            }
            results = scan({});
        }
        log_.timing("Package resolution", begin);
        log_.message("Auto-link: " + (auto_packages_.empty()
                                          ? std::string("no package")
                                          : joined(auto_packages_)));
    }

    for (std::size_t i = 0; i < units_.size(); ++i) {
        auto &u = units_[i];
        auto &r = results[i];
        for (const auto &p : r.provides) {
            u.provides.push_back(p.name);
        }
        for (const auto &m : r.requires_modules) {
            if (m.kind == ModuleKind::HeaderUnit) {
                throw Error(u.display + ": header units (import " + m.name +
                                ";) are not supported; #include the header "
                                "or use a named module",
                            2);
            }
            if (std::ranges::find(u.imports, m.name) == u.imports.end()) {
                u.imports.push_back(m.name);
            }
        }
        if (r.status != ScanStatus::Complete) {
            log_.message("Scan " + std::string(status_name(r.status)) + ": " +
                         u.display);
            for (const auto &d : r.diagnostics) {
                log_.message("  " + d);
            }
            for (const auto &m : r.missing) {
                log_.message("  missing: " + m.spelling);
            }
        }
        if (o_.modules && r.status == ScanStatus::Unsupported) {
            throw Error("modules: " + u.display + " cannot be scanned: " +
                            (r.diagnostics.empty() ? std::string("unsupported")
                                                   : r.diagnostics.front()),
                        2);
        }
        if (!o_.modules && (!u.provides.empty() || !u.imports.empty())) {
            if (o_.modules_policy == FeaturePolicy::Automatic) {
                enable_modules("the scanner found module directives in " +
                               u.display);
                for (auto &unit : units_) {
                    unit.provides.clear();
                    unit.imports.clear();
                }
                scan_dependencies(); // again, with the modules backend
                return;
            }
            throw Error(u.display +
                            " declares or imports modules: enable modules "
                            "(--modules or modules = true)",
                        2);
        }
        u.scan = std::move(r);
    }
}

// ---------------------------------------------------------------------------
// Stage 3: plan.

// Adds the standard library modules the units import, then orders every
// unit after the providers of what it imports, rejecting missing or
// duplicate providers and cycles.
void Invocation::order_module_units() {
    const auto begin = Clock::now();
    struct Timed {
        Log &log;
        Clock::time_point begin;
        ~Timed() { log.timing("Module graph", begin); }
    } timed{log_, begin};
    std::set<std::string> provided, imported;
    for (const auto &u : units_) {
        provided.insert(u.provides.begin(), u.provides.end());
        imported.insert(u.imports.begin(), u.imports.end());
    }
    std::set<std::string> wanted;
    for (const auto *name : {"std.compat", "std"}) {
        if ((imported.contains(name) || wanted.contains("std.compat")) &&
            !provided.contains(name)) {
            wanted.insert(name);
        }
    }
    if (!wanted.empty()) {
        std::string why;
        auto available = standard_library_modules(compiler_, why);
        for (const auto *name : {"std", "std.compat"}) {
            if (wanted.contains(name) &&
                std::ranges::none_of(available, [&](const auto &u) {
                    return u.provides.front() == name;
                })) {
                auto suggestion = standard_library_suggestion(compiler_);
                throw Error(
                    std::string("import ") + name +
                        ": no standard library module source: " +
                        (why.empty() ? "the manifest does not list it" : why) +
                        (suggestion.empty() ? std::string()
                                            : "\n  hint: " + suggestion),
                    2);
            }
        }
        for (auto &u : available) {
            if (!wanted.contains(u.provides.front())) {
                continue;
            }
            DependencyScanResult synthetic;
            synthetic.source = u.source.string();
            synthetic.status = ScanStatus::Complete;
            for (const auto &p : u.provides) {
                ModuleReference provided;
                provided.name = p;
                provided.interface = true;
                provided.source_path = u.source.string();
                synthetic.provides.push_back(std::move(provided));
            }
            for (const auto &m : u.imports) {
                ModuleReference required;
                required.name = m;
                synthetic.requires_modules.push_back(std::move(required));
            }
            u.scan = std::move(synthetic);
            units_.push_back(std::move(u));
        }
    }

    DependencyGraph graph;
    for (const auto &u : units_) {
        graph.units.push_back(*u.scan);
        graph.toolchains.push_back(compiler_.identity);
    }
    std::string problems;
    for (const auto &p : graph.problems()) {
        if (p.kind == GraphProblemKind::IncompleteScan ||
            p.kind == GraphProblemKind::UnresolvedDependency) {
            continue; // the compiler reports these precisely
        }
        problems +=
            "\n  " + std::string(problem_name(p.kind)) + ": " + p.detail;
    }
    if (!problems.empty()) {
        throw Error("modules cannot be built:" + problems, 2);
    }
    auto order = graph.module_order();
    if (order.size() != units_.size()) {
        throw Error("modules cannot be built: module dependencies form a "
                    "cycle",
                    2);
    }
    std::vector<BuildUnit> ordered;
    for (auto i : order) {
        ordered.push_back(std::move(units_[i]));
    }
    units_ = std::move(ordered);
}

void Invocation::plan_build() {
    const auto planning = Clock::now();
    // The task every later one waits for (scan, resolution, PCH), if any.
    std::optional<std::size_t> previous;
    auto after_previous = [&] {
        return previous ? std::vector<std::size_t>(1, *previous)
                        : std::vector<std::size_t>();
    };
    if (o_.dependency_tracking) {
        Strings names;
        for (const auto &u : units_) {
            names.push_back(u.display);
        }
        previous = plan_.add(TaskKind::Scan, joined(names));
    }
    if (!linked_packages_.empty() || o_.auto_link) {
        previous =
            plan_.add(TaskKind::Resolve,
                      linked_packages_.empty() ? "(no package)"
                                               : joined(linked_packages_),
                      after_previous());
    }

    const bool uses_modules = std::ranges::any_of(units_, [](const auto &u) {
        return !u.provides.empty() || !u.imports.empty();
    });
    program_build_ = units_.size() > 1 || uses_modules;
    if (uses_modules) {
        order_module_units();
    }
    std::size_t last = 0;
    if (!program_build_) {
        if (o_.pch) {
            previous = plan_.add(TaskKind::PreparePch,
                                 o_.pch_header.empty() ? "built-in prefix"
                                                       : o_.pch_header,
                                 after_previous());
            plan_.artifacts.push_back("pch");
        }
        last = plan_.add(TaskKind::CompileAndLink, o_.script, after_previous());
    } else {
        std::map<std::string, std::size_t> provider_task;
        std::vector<std::size_t> objects;
        for (const auto &u : units_) {
            auto after = after_previous();
            for (const auto &m : u.imports) {
                if (auto p = provider_task.find(m); p != provider_task.end()) {
                    after.push_back(p->second);
                }
            }
            const bool provides = !u.provides.empty();
            auto task = plan_.add(provides ? TaskKind::BuildModule
                                           : TaskKind::CompileObject,
                                  u.display, after);
            for (const auto &p : u.provides) {
                provider_task.emplace(p, task);
                plan_.artifacts.push_back("module " + p);
            }
            plan_.artifacts.push_back("object " + u.source.filename().string());
            objects.push_back(task);
        }
        last = plan_.add(TaskKind::Link, o_.script, objects);
    }
    plan_.artifacts.push_back("executable");
    plan_.add(TaskKind::Execute, o_.script, {last});
    plan_.effective_flags = compiler_.compile_flags;
    append(plan_.effective_flags, o_.flags.ld);
    append(plan_.effective_flags, o_.flags.libs);
    log_.timing("Build planning", planning);
    log_.message(plan_.describe());
}

// ---------------------------------------------------------------------------
// Stage 4: build, publication, execution.

void Invocation::execute_program(const Fd &fd) {
    log_.message("Executing...");
    log_.report();
    execute(fd.value, program_);
}

// The link depfile confirms which libraries of the selected packages the
// linker actually read.
void Invocation::confirm_links(const Strings &libraries) const {
    if (!o_.auto_link && o_.packages.empty()) {
        return;
    }
    for (const auto &flag : o_.flags.libs) {
        if (!flag.starts_with("-l") || flag.size() < 3) {
            continue;
        }
        const auto prefix = "lib" + flag.substr(2) + ".";
        auto read = std::ranges::find_if(libraries, [&](const auto &path) {
            return fs::path(path).filename().string().starts_with(prefix);
        });
        log_.message("Link: " + flag +
                     (read != libraries.end() ? " -> " + *read
                                              : " (not read by the linker)"));
    }
}

int Invocation::run() {
    fast_lookup();

    // Created after the direct hit, which needs no concurrency.
    policy_ = ExecutionPolicy::from_jobs(o_.jobs);
    discover_toolchain();
    scan_dependencies();
    plan_build();
    if (program_build_) {
        return build_program();
    }
    auto code = build_single();
    if (!modules_confirmed_) {
        return code;
    }
    // The plain build failed for want of modules: again, with them.
    scan_dependencies();
    plan_ = {};
    plan_build();
    return program_build_ ? build_program() : build_single();
}

// The traditional path: one compiler invocation compiles and links.
int Invocation::build_single() {
    auto &o = o_;
    auto &log = log_;
    auto &cache = cache_;
    auto &compiler = compiler_;
    const auto &script = script_;
    const auto script_stamp = units_.front().stamp;
    const auto source = effective_source(units_.front().text, o.script);
    const auto &selection = selection_;
    const auto &policy = policy_;

    if (o.cache_mode == CacheMode::Off) {
        compiler.bypass("binary cache disabled (--cache=off)");
    }
    {
        PreprocessingHazards hazards;
        hazards.add(source, false, o.script);
        if (hazards.found()) {
            compiler.bypass("volatile or opaque preprocessing in script: " +
                            hazards.reason());
        }
    }

    auto key = hash(
        pack({std::string(format_version), source, o.script, script.string(),
              compiler.identity, pack(compiler.compile_flags), pack(o.flags.ld),
              pack(o.flags.libs), selection, fs::current_path().string()}));
    auto binary = cache.root / "binaries" / (key + ".bin");
    auto metadata = cache.root / "metadata" / ("bin-" + key);
    Lock lock(cache.lock_path("bin-" + key));
    auto begin = Clock::now();
    if (compiler.cacheable && !o.rebuild && !database_missing_ &&
        safe_file(binary) && safe_file(metadata)) {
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
                execute_program(fd);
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

        // The search directories are observed BEFORE compilation (one
        // created meanwhile is not mistaken for one the compiler saw); the
        // lookups made in them only after, from the files it read.
        IncludeLookups lookups(compiler.include_roots, cache.root,
                               compiler.family == "gcc");
        lookups.add_forced(compiler.compile_flags);
        try {
            if (compiler.cacheable && o.validate_external_dependencies) {
                lookups.observe_search(manifest);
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

        const auto window = InputWindow::open();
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
            if (o.time_trace) {
                append(out.flags, time_trace_arguments(compiler, cache,
                                                       o.script, script, log));
            }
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

        if (result.code != 0 && scanner_finds_modules()) {
            // Its diagnostics are those of a build without modules.
            enable_modules("the scanner found module directives in " +
                           o.script +
                           " or the headers it includes (set "
                           "modules = true in its .cxx.conf to skip the "
                           "plain attempt)");
            modules_confirmed_ = true;
            return result.code;
        }
        if (!result.output.empty()) {
            std::cerr << result.output;
        }
        if (result.code != 0) {
            // The traditional path compiles without module support: a
            // failing script that declares or imports modules gets a hint
            // (only after a failure, so a success costs nothing).
            if (o.modules_policy == FeaturePolicy::Disabled &&
                declares_modules(source)) {
                std::cerr << "cxx_execute: note: " << o.script
                          << " declares or imports C++ modules, but modules "
                             "are off; run it with --modules=auto (or "
                             "modules = \"auto\" in its .cxx.conf)\n";
            }
            return result.code;
        }
        if (!safe_file(output)) {
            throw Error("compiler did not produce a regular executable", 1);
        }

        begin = Clock::now();
        Strings libraries;
        if (compiler.cacheable) {
            try {
                std::string contents;
                lookups.add_source(script, source);
                // The whole translation unit: pasting in one file can use
                // an identifier spelled in another.
                PreprocessingHazards hazards;
                hazards.add(source, false, o.script);
                for (const auto &path : DependencyScanner::read(depfile)) {
                    if (within(path, cache.root)) {
                        continue;
                    }

                    // One read hashes the header and feeds the scan for
                    // volatile tokens.
                    manifest.add_file(path, &contents);
                    lookups.add_file(path, contents);

                    if (!hazards.found()) {
                        hazards.add(contents, system_header(compiler, path),
                                    path);
                        if (hazards.found()) {
                            compiler.cacheable = false;
                            compiler.bypass_reason =
                                "volatile or opaque header: " +
                                hazards.reason();
                        }
                    }
                }

                for (const auto &path : DependencyScanner::read(linkdeps)) {
                    if (within(path, temp.path)) {
                        continue;
                    }

                    // Runtime libraries were usually hashed by toolchain
                    // discovery; identical metadata reuses that digest.
                    manifest.add_file(path, nullptr, &compiler.toolchain);
                    libraries.push_back(path);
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
                for (const auto &p : pch.manifest.probes()) {
                    manifest.add_probe(p);
                }
                if (o.validate_external_dependencies && compiler.cacheable) {
                    lookups.record(manifest, window);
                    if (!lookups.fallback().empty()) {
                        log.message("Include lookups: " + lookups.fallback() +
                                    "; search directories traversed");
                    }
                }

                std::string reason;
                bool refreshed = false;
                if (o.validate_external_dependencies &&
                    (!manifest.valid(reason, refreshed, policy) ||
                     !manifest.changed_in(window, cache.root, false).empty())) {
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
        confirm_links(libraries);

        if (::chmod(output.c_str(), 0700) != 0) {
            throw Error("cannot set executable permissions", 1);
        }

        if (o.compile_commands) {
            // The script as clangd sees it: its "#!" line is not C++ to a
            // compiler reading the file itself (see README).
            CompileCommand command{fs::current_path().string(),
                                   script.string(),
                                   compiler.command,
                                   {}};
            append(command.arguments, consuming_flags(compiler, pch));
            append(command.arguments, pch.use_flags);
            append(command.arguments, {"-c", script.string()});
            auto store = ArtifactStore::workspace(workspace_root(o));
            write_compile_commands(store, o.script, {command}, log);
        }

        Fd fd;
        if (compiler.cacheable) {
            auto sync = executable_fd(output);
            if (::fsync(sync.value) != 0) {
                throw Error("cannot sync executable", 1);
            }
            fs::rename(output, binary);
            note_publication(file_stat(binary).size);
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
        cache.collect(o.cache_limit, log);
        log.timing("Cache cleanup", begin);
        execute_program(fd);
    }

    throw Error("could not obtain stable compilation inputs", 1);
}

// Several units or modules: objects and interfaces are artifacts of a
// store, reused independently; the binary is keyed by every unit.
int Invocation::build_program() {
    if (o_.cache_mode == CacheMode::Off) {
        compiler_.bypass("binary cache disabled (--cache=off)");
    }
    Strings fields{std::string(format_version),
                   "program-1",
                   o_.script,
                   script_.string(),
                   compiler_.identity,
                   pack(compiler_.compile_flags),
                   pack(o_.flags.ld),
                   pack(o_.flags.libs),
                   selection_,
                   fs::current_path().string(),
                   policy_fields()};
    for (const auto &u : units_) {
        append(fields, {u.source.string(), u.display, u.text});
    }
    const auto key = hash(pack(fields));
    const std::string mode =
        o_.validate_external_dependencies ? "external" : "direct";
    auto binary = cache_.root / "binaries" / (key + ".bin");
    auto metadata = cache_.root / "metadata" / ("bin-" + key);
    Lock lock(cache_.lock_path("bin-" + key));
    auto begin = Clock::now();
    if (compiler_.cacheable && !o_.rebuild && !database_missing_ &&
        safe_file(binary) && safe_file(metadata)) {
        try {
            auto manifest = Manifest::parse(read_file(metadata));
            std::string reason;
            bool refreshed = false;
            if (manifest.extra == Strings{key, mode} &&
                manifest.contains_file(binary.string()) &&
                manifest.valid(reason, refreshed, policy_)) {
                if (refreshed) {
                    atomic_write(metadata, manifest.serialize());
                }
                auto fd = executable_fd(binary);
                publish_direct(binary);
                log_.message("Binary cache: HIT");
                log_.timing("Cache lookup", begin);
                execute_program(fd);
            }
            log_.message("Binary cache: MISS (" + reason + ")");
        } catch (const Error &e) {
            if (e.code == 126) {
                throw;
            }
            log_.message("Binary cache: MISS (" + std::string(e.what()) + ")");
        }
    } else {
        log_.message(compiler_.cacheable ? "Binary cache: MISS"
                                         : "Binary cache: BYPASS (" +
                                               compiler_.bypass_reason + ")");
    }
    log_.timing("Cache lookup", begin);

    auto store = o_.workspace_artifacts
                     ? ArtifactStore::workspace(workspace_root(o_))
                     : ArtifactStore::global(cache_);
    TempDir temp(cache_.root / "temporary");
    Manifest base;
    base.extra = {key, mode};
    for (const auto &u : units_) {
        if (!u.std_module) {
            base.add_file(u.source);
        }
    }
    if (o_.validate_external_dependencies && compiler_.cacheable) {
        for (const auto &dir : compiler_.library_roots) {
            base.add_directory(dir);
        }
    }
    for (const auto &f : compiler_.toolchain.files()) {
        base.add_record(f);
    }

    ProgramBuilder builder(o_, compiler_, cache_, log_, policy_, store,
                           temp.path);
    // A failing compiler or linker has shown its diagnostics; its status
    // is the launcher's.
    auto linked = builder.build(units_, std::move(base));
    for (const auto &u : units_) {
        if (!u.std_module && file_stat(u.source) != u.stamp) {
            compiler_.bypass("source changed during the build: " +
                             u.source.string());
        }
    }
    if (o_.compile_commands) {
        auto workspace = ArtifactStore::workspace(workspace_root(o_));
        write_compile_commands(workspace, o_.script, linked.commands, log_);
    }
    confirm_links(linked.libraries);

    begin = Clock::now();
    if (::chmod(linked.executable.c_str(), 0700) != 0) {
        throw Error("cannot set executable permissions", 1);
    }
    Fd fd;
    if (compiler_.cacheable) {
        auto sync = executable_fd(linked.executable);
        if (::fsync(sync.value) != 0) {
            throw Error("cannot sync executable", 1);
        }
        fs::rename(linked.executable, binary);
        note_publication(file_stat(binary).size);
        linked.manifest.add_file(binary);
        atomic_write(metadata, linked.manifest.serialize());
        publish_direct(binary);
        fd = executable_fd(binary);
    } else {
        log_.message("Binary cache: BYPASS (" + compiler_.bypass_reason + ")");
        fd = executable_fd(linked.executable);
    }
    log_.timing("Publication", begin);
    // Leases end before collection: this build's artifacts are recent.
    builder.release();
    begin = Clock::now();
    fs::remove_all(temp.path); // exec does not run C++ destructors.
    cache_.collect(o_.cache_limit, log_);
    log_.timing("Cache cleanup", begin);
    execute_program(fd);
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
    if (o.metrics) {
        metrics::enable();
    }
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
    if (o.action == "clean-workspace") {
        // The given directory, otherwise the current one: never searched
        // upwards, and only a store this launcher created is removed.
        auto store = ArtifactStore::workspace(
            o.workspace.empty() ? fs::current_path() : fs::path(o.workspace));
        if (!store.exists()) {
            std::cout << "no workspace store: " << store.root().string()
                      << "\n";
            return 0;
        }
        store.remove();
        std::cout << "removed " << store.root().string() << "\n";
        return 0;
    }

    Invocation invocation(std::move(o), log, cache);
    return invocation.run();
}

} // namespace cxx
