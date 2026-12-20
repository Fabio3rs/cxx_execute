#include "packages.hpp"
#include "dpkg_index.hpp"
#include "internal.hpp"
#include "json.hpp"
#include <algorithm>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>

namespace cxx {
namespace {
constexpr std::string_view kResolutionFormat = "packages-1";
constexpr unsigned kMaxResolutionRounds = 4;
// DPKG_ADMINDIR relocates the database for dpkg's own tools as well.
fs::path dpkg_admindir() {
    auto configured = env("DPKG_ADMINDIR");
    return configured.empty() ? fs::path("/var/lib/dpkg")
                              : cxx::absolute(configured);
}

Strings lines_of(std::string_view text) {
    Strings out;
    std::istringstream in{std::string(text)};
    std::string line;
    while (std::getline(in, line)) {
        if (auto t = trim(line); !t.empty()) {
            out.push_back(t);
        }
    }
    return out;
}

std::string join(const Strings &list, std::string_view separator = " ") {
    std::string out;
    for (std::size_t i = 0; i < list.size(); ++i) {
        out += (i != 0 ? std::string(separator) : "") + list[i];
    }
    return out;
}

class DpkgBackend final : public PackageOwnerBackend {
  public:
    DpkgBackend(fs::path cache_root, Log &log, ExecutionPolicy policy)
        : cache_root_(std::move(cache_root)), log_(log), policy_(policy) {}

    std::string_view name() const override { return "dpkg"; }

    bool available() const override {
        std::error_code ec;
        return fs::is_directory(info_, ec) && fs::exists(status_, ec);
    }

    // Through the SQLite index of the file lists when it is available
    // (brought up to date first); otherwise the lists are searched.
    std::vector<OwnedFile> owners(std::string_view suffix) override {
        if (auto *index = this->index()) {
            std::vector<OwnedFile> out;
            for (auto &f : index->owners(suffix)) {
                out.push_back({std::move(f.package), std::move(f.path)});
            }
            return out;
        }
        return scan_lists(suffix);
    }

    std::string refresh() override {
        auto *index = this->index();
        if (index == nullptr) {
            return "dpkg: no index (file lists are searched directly)";
        }
        last_refresh_ = index->refresh(true);
        return "dpkg index: " + std::to_string(last_refresh_.lists) +
               " package lists, " + std::to_string(last_refresh_.read) +
               " read, " + std::to_string(last_refresh_.removed) +
               " removed, " + std::to_string(last_refresh_.rows) +
               " paths added";
    }

    // The file lists dpkg-query -S reads, searched directly: dpkg-query
    // matches its glob against every line of every list (1.1-1.8 s per
    // query here), while a substring search takes a fraction of that.
    std::vector<OwnedFile> scan_lists(std::string_view suffix) {
        std::vector<fs::path> lists;
        std::error_code ec;
        for (fs::directory_iterator it(info_, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().extension() == ".list") {
                lists.push_back(it->path());
            }
        }
        if (ec || lists.empty()) {
            return query_fallback(suffix);
        }
        std::ranges::sort(lists);
        std::vector<std::vector<OwnedFile>> found(lists.size());
        parallel_for(policy_, lists.size(), [&](std::size_t i) {
            std::string text;
            try {
                text = read_file(lists[i]);
            } catch (const Error &) {
                return; // removed concurrently by dpkg
            }
            for (auto at = text.find(suffix); at != std::string::npos;
                 at = text.find(suffix, at + 1)) {
                auto end = at + suffix.size();
                if (end != text.size() && text[end] != '\n') {
                    continue;
                }
                auto start = text.rfind('\n', at);
                start = start == std::string::npos ? 0 : start + 1;
                found[i].push_back({lists[i].stem().string(),
                                    text.substr(start, end - start)});
            }
        });
        std::vector<OwnedFile> out;
        for (auto &list : found) {
            std::ranges::move(list, std::back_inserter(out));
        }
        return out;
    }

    // The same lists the owner search reads (consistent answers); then
    // dpkg-query -L.
    Strings files(const std::string &package) override {
        auto list = info_ / (package + ".list");
        if (fs::path(package).filename() == package && safe_list(list)) {
            return lines_of(read_file(list));
        }
        auto r = process(ProcessSpec{{"dpkg-query", "-L", package}, {}, false});
        return r.code == 0 ? lines_of(r.output) : Strings{};
    }

    Strings database_files() const override {
        return {info_.string(), status_.string()};
    }

    Strings package_records(const std::string &package) const override {
        auto list = info_ / (package + ".list");
        return safe_list(list) ? Strings{list.string()} : Strings{};
    }

  private:
    fs::path cache_root_;
    Log &log_;
    ExecutionPolicy policy_;
    bool index_opened_ = false;
    std::unique_ptr<DpkgIndex> index_;
    DpkgIndex::Refresh last_refresh_;
    fs::path info_ = dpkg_admindir() / "info";
    fs::path status_ = dpkg_admindir() / "status";

    // Opened and refreshed once per process. CXX_EXECUTE_DPKG_INDEX=0
    // selects the direct search (diagnostics and benchmarks).
    DpkgIndex *index() {
        if (!index_opened_) {
            index_opened_ = true;
            if (env("CXX_EXECUTE_DPKG_INDEX") != "0") {
                index_ = DpkgIndex::open(cache_root_, info_.parent_path(), log_,
                                         policy_);
            }
            if (index_) {
                try {
                    last_refresh_ = index_->refresh();
                } catch (const Error &e) {
                    log_.message("dpkg index not usable: " +
                                 std::string(e.what()));
                    index_.reset();
                }
            }
        }
        return index_.get();
    }

    static bool safe_list(const fs::path &path) {
        std::error_code ec;
        return fs::is_regular_file(fs::symlink_status(path, ec));
    }

    std::vector<OwnedFile> query_fallback(std::string_view suffix) {
        log_.message("dpkg file lists unreadable; using dpkg-query -S");
        auto r = process(ProcessSpec{
            {"dpkg-query", "-S", "*" + std::string(suffix)}, {}, false});
        std::vector<OwnedFile> out;
        for (const auto &line : lines_of(r.output)) {
            // "pkg1, pkg2: /path"; diversions are reported differently.
            auto colon = line.find(": ");
            if (colon == std::string::npos || line.starts_with("diversion")) {
                continue;
            }
            auto path = line.substr(colon + 2);
            std::istringstream packages(line.substr(0, colon));
            std::string package;
            while (std::getline(packages, package, ',')) {
                out.push_back({trim(package), path});
            }
        }
        return out;
    }
};

// Package databases not implemented yet: they report themselves
// unavailable so resolution says so instead of guessing.
class UnavailableBackend final : public PackageOwnerBackend {
  public:
    explicit UnavailableBackend(std::string_view name) : name_(name) {}
    std::string_view name() const override { return name_; }
    bool available() const override { return false; }
    std::vector<OwnedFile> owners(std::string_view) override { return {}; }
    Strings files(const std::string &) override { return {}; }
    Strings database_files() const override { return {}; }
    Strings package_records(const std::string &) const override { return {}; }

  private:
    std::string_view name_;
};
} // namespace

std::unique_ptr<PackageOwnerBackend> dpkg_backend(Cache &cache, Log &log,
                                                  ExecutionPolicy policy) {
    return std::make_unique<DpkgBackend>(cache.root, log, policy);
}

std::unique_ptr<PackageOwnerBackend> rpm_backend() {
    return std::make_unique<UnavailableBackend>("rpm");
}

std::unique_ptr<PackageOwnerBackend> pacman_backend() {
    return std::make_unique<UnavailableBackend>("pacman");
}

std::string_view confidence_name(Confidence confidence) {
    switch (confidence) {
    case Confidence::Reliable:
        return "reliable";
    case Confidence::Ambiguous:
        return "ambiguous";
    case Confidence::Inconclusive:
        return "inconclusive";
    }
    return "inconclusive";
}

std::string PackageResolution::describe() const {
    std::ostringstream out;
    out << "package resolution: " << query << " — "
        << confidence_name(confidence) << (cached ? " (cached)" : "") << "\n";
    for (std::size_t i = 0; i < modules.size(); ++i) {
        out << "  module: " << modules[i]
            << (i < versions.size() ? " " + versions[i] : "") << "\n";
    }
    if (!cflags.empty()) {
        out << "  cflags: " << join(cflags) << "\n";
    }
    if (!libs.empty()) {
        out << "  libs: " << join(libs) << "\n";
    }
    for (const auto &c : candidates) {
        out << "  candidate: " << c << "\n";
    }
    for (const auto &p : provenance) {
        out << "  source: " << p << "\n";
    }
    if (!message.empty()) {
        out << "  note: " << message << "\n";
    }
    return out.str();
}

std::string PackageResolution::json() const {
    auto list = [](const Strings &items) {
        std::string out = "[";
        for (std::size_t i = 0; i < items.size(); ++i) {
            out += (i != 0 ? "," : "") + json::quote(items[i]);
        }
        return out + "]";
    };
    return "{\"query\":" + json::quote(query) +
           ",\"confidence\":" + json::quote(confidence_name(confidence)) +
           ",\"cached\":" + (cached ? "true" : "false") +
           ",\"modules\":" + list(modules) + ",\"versions\":" + list(versions) +
           ",\"cflags\":" + list(cflags) + ",\"libs\":" + list(libs) +
           ",\"candidates\":" + list(candidates) +
           ",\"provenance\":" + list(provenance) +
           ",\"metadata\":" + list(metadata) +
           ",\"message\":" + json::quote(message) + "}";
}

std::string PackageResolution::serialize() const {
    return pack({std::string(kResolutionFormat), query,
                 std::string(1, static_cast<char>(confidence)), pack(modules),
                 pack(versions), pack(cflags), pack(libs), pack(candidates),
                 pack(provenance), pack(metadata), message});
}

PackageResolution PackageResolution::parse(std::string_view data) {
    auto f = unpack(data);
    if (f.size() != 11 || f[0] != kResolutionFormat || f[2].size() != 1 ||
        static_cast<std::uint8_t>(f[2][0]) >
            static_cast<std::uint8_t>(Confidence::Inconclusive)) {
        throw Error("invalid package resolution record");
    }
    PackageResolution out;
    out.query = f[1];
    out.confidence = static_cast<Confidence>(f[2][0]);
    out.modules = unpack(f[3]);
    out.versions = unpack(f[4]);
    out.cflags = unpack(f[5]);
    out.libs = unpack(f[6]);
    out.candidates = unpack(f[7]);
    out.provenance = unpack(f[8]);
    out.metadata = unpack(f[9]);
    out.message = f[10];
    return out;
}

PackageResolver::PackageResolver(const Options &options,
                                 const Compiler &compiler, Cache &cache,
                                 Log &log, ExecutionPolicy policy)
    : options_(options), compiler_(compiler), cache_(cache), log_(log),
      policy_(policy) {
    pkg_config_ = find_pkg_config();
    owners_ = dpkg_backend(cache, log, policy);
    for (auto *factory : {&rpm_backend, &pacman_backend}) {
        if (owners_->available()) {
            break;
        }
        owners_ = (*factory)();
    }
}

PackageResolver::~PackageResolver() = default;

std::string find_pkg_config() {
    // PKG_CONFIG selects the implementation, as for build systems.
    for (const auto &candidate : {env("PKG_CONFIG"), std::string("pkg-config"),
                                  std::string("pkgconf")}) {
        if (candidate.empty()) {
            continue;
        }
        try {
            return find_executable(candidate);
        } catch (const Error &) {
        }
    }
    return {};
}

Strings pkg_config_search_path(std::string_view default_path) {
    Strings out;
    auto add = [&](std::string_view list) {
        std::size_t begin = 0;
        while (begin <= list.size()) {
            auto end = list.find(':', begin);
            if (end == std::string_view::npos) {
                end = list.size();
            }
            auto d = trim(list.substr(begin, end - begin));
            if (!d.empty() && std::ranges::find(out, d) == out.end()) {
                out.push_back(d);
            }
            begin = end + 1;
        }
    };
    add(env("PKG_CONFIG_PATH"));
    // PKG_CONFIG_LIBDIR replaces the default search path (pkg-config(1)).
    if (::getenv("PKG_CONFIG_LIBDIR") != nullptr) {
        add(env("PKG_CONFIG_LIBDIR"));
    } else {
        add(default_path);
    }
    return out;
}

std::string pkg_config_path_with(const Strings &extra) {
    std::string out;
    for (const auto &d : extra) {
        out += (out.empty() ? "" : ":") + d;
    }
    auto current = env("PKG_CONFIG_PATH");
    if (!current.empty()) {
        out += (out.empty() ? "" : ":") + current;
    }
    return out;
}

void PackageResolver::add_search_directories(const Strings &directories) {
    for (const auto &d : directories) {
        if (std::ranges::find(extra_, d) == extra_.end()) {
            extra_.push_back(d);
        }
    }
}

PackageOwnerBackend *PackageResolver::owner_backend() { return owners_.get(); }

Result PackageResolver::pkg_config(const Strings &args) const {
    Strings command{pkg_config_};
    if (options_.static_link) {
        command.emplace_back("--static");
    }
    append(command, args);
    ProcessSpec spec{command, {}, false};
    if (!extra_.empty()) {
        spec.environment = {"PKG_CONFIG_PATH=" + pkg_config_path_with(extra_)};
    }
    return process(spec);
}

Strings PackageResolver::closure(const Strings &modules) const {
    std::set<std::string> seen;
    Strings ordered;
    Strings frontier = modules;
    while (!frontier.empty()) {
        Strings next;
        for (const auto &module : frontier) {
            if (!seen.insert(module).second) {
                continue;
            }
            ordered.push_back(module);
            Strings queries{"--print-requires"};
            if (options_.static_link) {
                queries.emplace_back("--print-requires-private");
            }
            for (const auto &query : queries) {
                auto r = pkg_config({query, module});
                for (const auto &line : lines_of(r.output)) {
                    // "name >= version": the name is the first word.
                    next.push_back(line.substr(0, line.find_first_of(" <>=!")));
                }
            }
        }
        frontier = std::move(next);
    }
    return ordered;
}

Strings PackageResolver::search_directories() const {
    auto r = pkg_config({"--variable", "pc_path", "pkg-config"});
    Strings out = extra_;
    for (auto &d : pkg_config_search_path(trim(r.output))) {
        if (std::ranges::find(out, d) == out.end()) {
            out.push_back(std::move(d));
        }
    }
    return out;
}

std::string PackageResolver::cache_key(std::string_view operation,
                                       const Strings &arguments) const {
    Strings environment{pkg_config_, std::string(owners_->name()),
                        pack(extra_)};
    for (const auto *variable :
         {"PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "PKG_CONFIG_SYSROOT_DIR",
          "PKG_CONFIG_ALLOW_SYSTEM_CFLAGS", "PKG_CONFIG_ALLOW_SYSTEM_LIBS",
          "PKG_CONFIG_SYSTEM_INCLUDE_PATH", "PKG_CONFIG_SYSTEM_LIBRARY_PATH"}) {
        environment.push_back(std::string(variable) + "=" + env(variable));
    }
    return hash(
        pack({std::string(format_version), std::string(kResolutionFormat),
              std::string(operation), pack(arguments),
              options_.static_link ? "static" : "", pack(environment)}));
}

std::optional<PackageResolution>
PackageResolver::cached(const std::string &key) {
    if (!options_.scan_cache) {
        return std::nullopt;
    }
    auto store = ArtifactStore::global(cache_);
    auto identity = artifact_identity(ArtifactKind::PackageResolution,
                                      compiler_.identity, {}, key);
    auto found = store.lookup(ArtifactKind::PackageResolution,
                              compiler_.identity, identity, policy_);
    if (!found) {
        return std::nullopt;
    }
    try {
        auto resolution = PackageResolution::parse(read_file(found->path));
        resolution.cached = true;
        return resolution;
    } catch (const Error &) {
        return std::nullopt;
    }
}

void PackageResolver::store(const std::string &key,
                            const PackageResolution &resolution,
                            const Strings &extra_inputs) {
    // Inconclusive answers can come from transient tool failures: they are
    // recomputed rather than stored.
    if (!options_.scan_cache ||
        resolution.confidence == Confidence::Inconclusive) {
        return;
    }
    try {
        Artifact artifact;
        artifact.kind = ArtifactKind::PackageResolution;
        artifact.toolchain = compiler_.identity;
        artifact.identity = artifact_identity(ArtifactKind::PackageResolution,
                                              compiler_.identity, {}, key);
        artifact.validation = ValidationPolicy::External;
        artifact.inputs.add_file(pkg_config_);
        for (const auto &file : resolution.metadata) {
            artifact.inputs.add_file(file);
        }
        // A new .pc file earlier in the search path would change answers.
        for (const auto &directory : search_directories()) {
            artifact.inputs.add_directory(directory);
        }
        for (const auto &input : extra_inputs) {
            if (fs::is_directory(input)) {
                artifact.inputs.add_directory(input);
            } else {
                artifact.inputs.add_file(input);
            }
        }
        auto data = resolution.serialize();
        ArtifactStore::global(cache_).publish(
            artifact, [&](const fs::path &out) { write_file(out, data); });
    } catch (const Error &e) {
        log_.message("Package resolution not cached: " + std::string(e.what()));
    }
}

PackageResolution PackageResolver::resolve_modules(const Strings &modules) {
    PackageResolution out;
    out.query = join(modules);
    if (pkg_config_.empty()) {
        out.message = "pkg-config/pkgconf not found";
        return out;
    }
    auto key = cache_key("modules", modules);
    if (auto hit = cached(key)) {
        return *hit;
    }

    Strings args{"--exists", "--print-errors"};
    append(args, modules);
    auto exists = pkg_config(args);
    if (exists.code != 0) {
        out.message = trim(exists.stderr_output + exists.output);
        return out;
    }
    for (const auto &module : modules) {
        auto version = pkg_config({"--modversion", module});
        out.versions.push_back(trim(version.output));
    }
    // One query for all modules: pkg-config orders and merges their flags
    // (and repeated options) itself; the order is kept as reported.
    args = {"--cflags"};
    append(args, modules);
    auto cflags = pkg_config(args);
    args = {"--libs"};
    append(args, modules);
    auto libs = pkg_config(args);
    if (cflags.code != 0 || libs.code != 0) {
        out.message = trim(cflags.stderr_output + libs.stderr_output);
        return out;
    }
    out.cflags = split_args(cflags.output);
    out.libs = split_args(libs.output);
    out.modules = modules;

    auto all = closure(modules);
    args = {"--path"};
    append(args, all);
    auto paths = pkg_config(args);
    out.metadata = lines_of(paths.output);
    for (std::size_t i = 0; i < all.size() && i < out.metadata.size(); ++i) {
        out.provenance.push_back("pkg-config: " + all[i] + " from " +
                                 out.metadata[i]);
    }
    if (options_.static_link) {
        out.message = "static linking: Requires.private and Libs.private "
                      "included";
    }
    out.confidence = Confidence::Reliable;
    store(key, out, {});
    return out;
}

PackageResolution PackageResolver::find_header(const std::string &header) {
    PackageResolution out;
    out.query = header;
    auto spelling = header;
    while (spelling.starts_with("./")) {
        spelling.erase(0, 2);
    }
    const bool absolute = spelling.starts_with('/');
    if (!owners_->available()) {
        out.message = "no supported package database (" +
                      std::string(owners_->name()) + " unavailable)";
        return out;
    }
    auto key = cache_key("header", {spelling});
    if (auto hit = cached(key)) {
        return *hit;
    }

    auto begin = Clock::now();
    auto owned = owners_->owners(absolute ? spelling : "/" + spelling);
    log_.timing("Package owner lookup", begin);

    // The directory a -I option must name for this spelling to resolve.
    auto include_dir_of = [&](const OwnedFile &f) {
        return absolute ? fs::path(f.path).parent_path().string()
                        : f.path.substr(0, f.path.size() - spelling.size() - 1);
    };
    // Only regular files under an include directory: package lists also
    // name directories, and unrelated trees can end with the same suffix
    // (".../selftests/riscv/vector").
    std::erase_if(owned, [&](const OwnedFile &f) {
        std::error_code ec;
        return (absolute && f.path != spelling) ||
               !fs::is_regular_file(f.path, ec) ||
               (include_dir_of(f) + "/").find("/include/") == std::string::npos;
    });
    auto in_search_path = [&](const std::string &file) {
        return std::ranges::any_of(
            compiler_.include_roots, [&](const std::string &root) {
                auto r = cxx::absolute(root).string();
                return absolute ? within(file, r) && file != r
                                : r == cxx::absolute(file).string();
            });
    };
    auto searched = [&](const OwnedFile &f) {
        return in_search_path(absolute ? f.path : include_dir_of(f));
    };
    // When the compiler already finds a copy in its default search path,
    // that copy is the dependency, not others with the same name.
    const bool found_by_default = std::ranges::any_of(owned, searched);
    if (found_by_default) {
        std::erase_if(owned, [&](const OwnedFile &f) { return !searched(f); });
    }
    if (owned.empty()) {
        out.message = "no installed package owns " +
                      (absolute ? spelling : "*/" + spelling) +
                      " under an include directory";
        return out;
    }

    std::set<std::string> matched;
    std::set<std::string> unmatched;
    std::set<std::string> suggestions;
    std::set<std::string> owners;
    // Everything the answer was read from: a change to any of them
    // invalidates a stored lookup.
    Strings inputs = owners_->database_files();
    for (const auto &file : owned) {
        const auto include_dir = include_dir_of(file);
        const bool default_dir = searched(file);
        if (owners.insert(file.package).second) {
            append(inputs, owners_->package_records(file.package));
        }
        out.provenance.push_back(std::string(owners_->name()) + ": " +
                                 file.package + " owns " + file.path);
        Strings pcs;
        for (const auto &path : owners_->files(file.package)) {
            if (path.ends_with(".pc") &&
                fs::path(path).parent_path().filename() == "pkgconfig") {
                pcs.push_back(path);
            }
        }
        if (pcs.empty()) {
            out.provenance.push_back(file.package +
                                     " ships no pkg-config metadata");
            if (!default_dir) {
                suggestions.insert("--cppflag=-I" + include_dir);
            }
            continue;
        }
        for (const auto &pc : pcs) {
            inputs.push_back(pc);
            auto module = fs::path(pc).stem().string();
            auto r = pkg_config({"--cflags-only-I", module});
            bool declares = false;
            for (const auto &flag : split_args(r.output)) {
                if (!flag.starts_with("-I")) {
                    continue;
                }
                auto directory = cxx::absolute(flag.substr(2)).string();
                declares = declares ||
                           (absolute ? within(file.path, directory)
                                     : directory ==
                                           cxx::absolute(include_dir).string());
            }
            // A header in a default include directory needs no -I; the
            // package's only module is then the association.
            if (declares || (default_dir && pcs.size() == 1)) {
                matched.insert(module);
                out.provenance.push_back(
                    "pkg-config: " + module + " (" + pc + ") " +
                    (declares ? "declares the include directory"
                              : "is the only module of " + file.package));
            } else {
                unmatched.insert(module);
            }
        }
    }

    if (matched.size() == 1) {
        auto modules = resolve_modules({*matched.begin()});
        modules.query = header;
        modules.cached = false;
        append(modules.provenance, out.provenance);
        if (!modules.modules.empty()) {
            store(key, modules, inputs);
        }
        return modules;
    }
    if (matched.size() > 1) {
        out.confidence = Confidence::Ambiguous;
        out.candidates.assign(matched.begin(), matched.end());
        out.message = "several pkg-config modules declare this include "
                      "directory; select one with --package";
        store(key, out, inputs);
        return out;
    }
    if (!unmatched.empty()) {
        out.confidence = Confidence::Ambiguous;
        out.candidates.assign(unmatched.begin(), unmatched.end());
        out.message = "the owning package ships several pkg-config modules "
                      "and none declares this include directory; select one "
                      "with --package";
        store(key, out, inputs);
        return out;
    }
    out.message = found_by_default
                      ? "found in the compiler's default search path; owned "
                        "by a package without pkg-config metadata (no flags "
                        "are needed to find it)"
                      : "the owning package has no pkg-config metadata";
    if (!found_by_default && owners.size() == 1 && suggestions.size() == 1) {
        out.message += "; compile-only option: " + *suggestions.begin();
    } else if (owners.size() > 1) {
        out.candidates.assign(owners.begin(), owners.end());
        out.message += "; owned by several packages";
    }
    return out;
}

PackageResolver::MissingOutcome PackageResolver::resolve_missing(
    std::vector<DependencyScanResult> units,
    const std::function<std::vector<DependencyScanResult>(const Strings &)>
        &rescan) {
    MissingOutcome outcome;
    std::set<std::set<std::string>> seen_sets;
    std::set<std::string> attempted;
    Strings selected;
    for (unsigned round = 0;; ++round) {
        std::set<std::string> missing;
        for (const auto &u : units) {
            for (const auto &m : u.missing) {
                missing.insert(m.spelling);
            }
        }
        if (missing.empty()) {
            break;
        }
        if (!seen_sets.insert(missing).second) {
            outcome.notes.push_back(
                "package resolution stopped: the same includes stayed "
                "missing after adding package flags");
            break;
        }
        if (round == kMaxResolutionRounds) {
            outcome.notes.push_back("package resolution stopped after " +
                                    std::to_string(kMaxResolutionRounds) +
                                    " rounds");
            break;
        }
        bool progress = false;
        for (const auto &spelling : missing) {
            if (!attempted.insert(spelling).second) {
                continue;
            }
            auto resolution = find_header(spelling);
            if (resolution.confidence == Confidence::Reliable) {
                for (const auto &module : resolution.modules) {
                    if (std::ranges::find(selected, module) == selected.end()) {
                        selected.push_back(module);
                        progress = true;
                    }
                }
            }
            outcome.resolutions.push_back(std::move(resolution));
        }
        if (!progress) {
            outcome.notes.push_back(
                "package resolution stopped: no installed package metadata "
                "resolves the remaining includes");
            break;
        }
        auto flags = resolve_modules(selected);
        if (flags.confidence != Confidence::Reliable) {
            outcome.notes.push_back("package flags unavailable: " +
                                    flags.message);
            break;
        }
        ++outcome.rounds;
        units = rescan(flags.cflags);
    }
    outcome.units = std::move(units);
    return outcome;
}

std::string PackageResolver::refresh() {
    ArtifactStore::global(cache_).remove_kind(ArtifactKind::PackageResolution);
    return owners_->available() ? owners_->refresh() : std::string();
}

int packages_command(const Options &o) {
    Log log;
    log.verbose = o.verbose;
    log.timings = o.timings;
    if (o.metrics) {
        metrics::enable();
    }
    Cache cache(o.cache_dir);
    const auto policy = ExecutionPolicy::from_jobs(o.jobs);
    // Header lookups compare against the default include directories of
    // the selected compiler.
    Options discovery = o;
    if (discovery.script.empty()) {
        discovery.script = (fs::current_path() / "packages.cpp").string();
    }
    auto compiler = discover(discovery, cache, log, policy);
    PackageResolver resolver(o, compiler, cache, log, policy);

    const auto &operation = o.inputs.front();
    Strings arguments(o.inputs.begin() + 1, o.inputs.end());
    std::vector<PackageResolution> results;
    if (operation == "find") {
        if (arguments.empty()) {
            throw Error("packages find requires a header", 2);
        }
        for (const auto &header : arguments) {
            results.push_back(resolver.find_header(header));
        }
    } else if (operation == "resolve") {
        if (arguments.empty()) {
            throw Error("packages resolve requires a pkg-config module", 2);
        }
        results.push_back(resolver.resolve_modules(arguments));
    } else if (operation == "refresh") {
        if (!arguments.empty()) {
            throw Error("packages refresh takes no arguments", 2);
        }
        auto summary = resolver.refresh();
        std::cout << "package resolutions cleared\n";
        if (!summary.empty()) {
            std::cout << summary << "\n";
        }
        return 0;
    } else {
        throw Error("packages: expected find, resolve or refresh", 2);
    }

    bool reliable = true;
    if (o.format == "json") {
        std::cout << "[";
        for (std::size_t i = 0; i < results.size(); ++i) {
            std::cout << (i != 0 ? "," : "") << results[i].json();
        }
        std::cout << "]\n";
    }
    for (const auto &r : results) {
        if (o.format != "json") {
            std::cout << r.describe();
        }
        reliable = reliable && r.confidence == Confidence::Reliable;
    }
    log.report();
    return reliable ? 0 : 1;
}

} // namespace cxx
