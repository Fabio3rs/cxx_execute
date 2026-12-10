// Module provider discovery along the module search path, pkg-config
// metadata and the compiler's library directories.
#include "internal.hpp"
#include "modules.hpp"
#include <algorithm>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace cxx {
namespace {
constexpr std::string_view kIndexFormat = "module-index-1";

// Index artifacts are not tied to a compiler: one fixed "toolchain" key.
const std::string &index_toolchain() {
    static const std::string key = hash("cxx_execute module index");
    return key;
}

// Files a provider is read from: regular, owned by root or this user, and
// neither the file nor its directory writable by everyone (a directory
// like /tmp would let anyone plant a module). Group-writable project
// directories are accepted, as they are for the script itself.
bool trusted_module_file(const fs::path &path, std::string &why) {
    struct stat s{};
    if (::stat(path.c_str(), &s) != 0 || !S_ISREG(s.st_mode)) {
        why = path.string() + " is not a regular file";
        return false;
    }
    if (s.st_uid != 0 && s.st_uid != ::geteuid()) {
        why = path.string() + " is owned by another user";
        return false;
    }
    if ((s.st_mode & S_IWOTH) != 0) {
        why = path.string() + " is writable by everyone";
        return false;
    }
    struct stat d{};
    if (::stat(path.parent_path().c_str(), &d) != 0 ||
        (d.st_mode & S_IWOTH) != 0) {
        why = path.parent_path().string() + " is writable by everyone";
        return false;
    }
    return true;
}

std::string encode_entry(const ModuleManifestEntry &e) {
    return pack({e.logical_name, e.source.string(), e.interface ? "1" : "0",
                 e.std_library ? "1" : "0", pack(e.flags), pack(e.packages),
                 pack(e.imports)});
}

ModuleManifestEntry decode_entry(std::string_view data) {
    auto f = unpack(data);
    if (f.size() != 7) {
        throw Error("invalid module index entry");
    }
    ModuleManifestEntry e;
    e.logical_name = f[0];
    e.source = f[1];
    e.interface = f[2] == "1";
    e.std_library = f[3] == "1";
    e.flags = unpack(f[4]);
    e.packages = unpack(f[5]);
    e.imports = unpack(f[6]);
    return e;
}

// One manifest's entries with the manifest's path.
struct Listed {
    fs::path manifest;
    ModuleManifestEntry entry;
};

std::string encode_listed(const std::vector<Listed> &list,
                          const Strings &problems) {
    Strings items;
    for (const auto &l : list) {
        items.push_back(pack({l.manifest.string(), encode_entry(l.entry)}));
    }
    return pack({std::string(kIndexFormat), pack(items), pack(problems)});
}

std::vector<Listed> decode_listed(std::string_view data, Strings &problems) {
    auto f = unpack(data);
    if (f.size() != 3 || f[0] != kIndexFormat) {
        throw Error("invalid module index");
    }
    std::vector<Listed> out;
    for (const auto &item : unpack(f[1])) {
        auto pair = unpack(item);
        if (pair.size() != 2) {
            throw Error("invalid module index");
        }
        out.push_back({pair[0], decode_entry(pair[1])});
    }
    problems = unpack(f[2]);
    return out;
}

// Looks a stored index up; nullopt when absent, stale or unreadable.
std::optional<std::string> stored_index(Cache &cache, const std::string &key,
                                        const ExecutionPolicy &policy) {
    auto store = ArtifactStore::global(cache);
    auto identity = artifact_identity(ArtifactKind::ModuleIndex,
                                      index_toolchain(), {}, key);
    auto found = store.lookup(ArtifactKind::ModuleIndex, index_toolchain(),
                              identity, policy, ValidationPolicy::External);
    if (!found) {
        return std::nullopt;
    }
    try {
        return read_file(found->path);
    } catch (const Error &) {
        return std::nullopt;
    }
}

void publish_index(Cache &cache, Log &log, const std::string &key,
                   Manifest inputs, const std::string &data) {
    try {
        Artifact artifact;
        artifact.kind = ArtifactKind::ModuleIndex;
        artifact.toolchain = index_toolchain();
        artifact.identity = artifact_identity(ArtifactKind::ModuleIndex,
                                              index_toolchain(), {}, key);
        artifact.validation = ValidationPolicy::External;
        artifact.inputs = std::move(inputs);
        ArtifactStore::global(cache).publish(
            artifact, [&](const fs::path &out) { write_file(out, data); });
    } catch (const Error &e) {
        log.message("Module index not stored: " + std::string(e.what()));
    }
}

// A directory's entries ending in suffix (one enumeration, sorted).
Strings directory_files(const fs::path &dir, bool (*accept)(std::string_view)) {
    Strings out;
    std::error_code ec;
    metrics::count(metrics::Counter::DirectoriesEnumerated);
    std::uint64_t entries = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        ++entries;
        auto name = it->path().filename().string();
        if (accept(name)) {
            out.push_back(it->path().string());
        }
    }
    metrics::count(metrics::Counter::DirectoryEntries, entries);
    std::ranges::sort(out);
    return out;
}

bool pc_name(std::string_view name) {
    return name.size() > 3 && name.ends_with(".pc") &&
           !name.ends_with("-uninstalled.pc");
}

// Whether a .pc file declares module variables (a line defining
// cxx_modules or cxx_modules_manifest): only those are asked to pkg-config,
// which expands them with its own rules.
bool declares_modules_pc(const std::string &text) {
    std::size_t at = 0;
    while (at < text.size()) {
        auto end = text.find('\n', at);
        if (end == std::string::npos) {
            end = text.size();
        }
        auto line = trim(std::string_view(text).substr(at, end - at));
        at = end + 1;
        for (std::string_view key : {"cxx_modules", "cxx_modules_manifest"}) {
            if (line.starts_with(key)) {
                auto rest = trim(line.substr(key.size()));
                if (rest.starts_with('=')) {
                    return true;
                }
            }
        }
    }
    return false;
}

std::string pc_variable_key(std::string_view module) {
    std::string key(module);
    std::ranges::replace(key, '.', '_');
    std::ranges::replace(key, ':', '_');
    return key;
}

// Another description of the same interface (a .pc variable and a
// manifest entry naming one file): what one lacks, the other gives.
void merge_provider(ModuleProvider &into, const ModuleProvider &from) {
    for (const auto &p : from.packages) {
        if (std::ranges::find(into.packages, p) == into.packages.end()) {
            into.packages.push_back(p);
        }
    }
    if (into.flags.empty()) {
        into.flags = from.flags;
    }
    if (into.manifest.empty()) {
        into.manifest = from.manifest;
    }
    if (into.sources.empty()) {
        into.sources = from.sources;
    }
}

std::string canonical_string(const fs::path &p) {
    std::error_code ec;
    auto c = fs::weakly_canonical(p, ec);
    return (ec ? p : c).string();
}
} // namespace

// The manifests of one directory (point lookups are not indexed).
struct ModuleResolver::DirectoryIndex {
    fs::path directory;
    std::vector<Listed> entries;
    Strings problems;
};

// .pc files of the pkg-config search path that declare modules, each with
// its module variables as pkg-config expands them.
struct ModuleResolver::PackageIndex {
    struct Declared {
        std::string package;
        fs::path pc;
        Strings modules;
        Strings interfaces; // per module: cxx_module_<name> (may be empty)
        fs::path manifest;  // cxx_modules_manifest
        std::vector<Listed> listed;
        Strings problems;
    };
    Strings directories;
    std::vector<Declared> declared;
};

ModuleResolver::ModuleResolver(const Options &options, const Compiler &compiler,
                               Cache &cache, Log &log, ExecutionPolicy policy)
    : options_(options), compiler_(compiler), cache_(cache), log_(log),
      policy_(policy), path_(module_search_path(options)),
      pkg_config_(find_pkg_config()) {}

ModuleResolver::~ModuleResolver() = default;

std::shared_ptr<ModuleResolver::DirectoryIndex>
ModuleResolver::directory(const fs::path &dir) {
    auto key_path = dir.lexically_normal().string();
    if (auto it = directories_.find(key_path); it != directories_.end()) {
        return it->second;
    }
    auto index = std::make_shared<DirectoryIndex>();
    index->directory = dir;
    directories_.emplace(key_path, index);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return index;
    }
    const auto key =
        hash(pack({std::string(format_version), std::string(kIndexFormat),
                   "directory", key_path}));
    if (options_.scan_cache) {
        if (auto data = stored_index(cache_, key, policy_)) {
            try {
                index->entries = decode_listed(*data, index->problems);
                ++counters_.index_hits;
                return index;
            } catch (const Error &) {
            }
        }
    }
    metrics::count(metrics::Counter::ModuleIndexBuilds);
    ++counters_.directories_indexed;
    Manifest inputs;
    // Recorded before the listing: a manifest added meanwhile changes it.
    inputs.add_directory(dir);
    for (const auto &path : directory_files(dir, &module_manifest_name)) {
        std::string why;
        if (!trusted_module_file(path, why)) {
            index->problems.push_back(path + ": ignored: " + why);
            continue;
        }
        try {
            inputs.add_file(path);
            auto manifest = read_module_manifest(path);
            for (auto &e : manifest.modules) {
                index->entries.push_back({manifest.path, std::move(e)});
            }
            for (auto &p : manifest.problems) {
                index->problems.push_back(path + ": " + p);
            }
        } catch (const Error &e) {
            index->problems.push_back(path + ": " + e.what());
        }
    }
    if (options_.scan_cache) {
        publish_index(cache_, log_, key, std::move(inputs),
                      encode_listed(index->entries, index->problems));
    }
    return index;
}

Strings ModuleResolver::pc_directories() const {
    if (pkg_config_.empty()) {
        return {};
    }
    // pkg-config's compiled-in default; asked once per resolver.
    auto r = process(ProcessSpec{
        {pkg_config_, "--variable", "pc_path", "pkg-config"}, {}, false});
    metrics::count(metrics::Counter::PackageQueries);
    return pkg_config_search_path(trim(r.output));
}

std::shared_ptr<ModuleResolver::PackageIndex> ModuleResolver::package_index() {
    if (packages_) {
        return packages_;
    }
    packages_ = std::make_shared<PackageIndex>();
    if (pkg_config_.empty()) {
        return packages_;
    }
    Strings environment{pkg_config_};
    for (const auto *variable :
         {"PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "PKG_CONFIG_SYSROOT_DIR",
          "PKG_CONFIG_TOP_BUILD_DIR", "PKG_CONFIG_DISABLE_UNINSTALLED"}) {
        environment.push_back(std::string(variable) + "=" + env(variable) +
                              (::getenv(variable) != nullptr ? "" : "<unset>"));
    }
    const auto key =
        hash(pack({std::string(format_version), std::string(kIndexFormat),
                   "pkg-config", pack(environment)}));
    auto decode = [](std::string_view data, PackageIndex &out) {
        auto f = unpack(data);
        if (f.size() != 3 || f[0] != kIndexFormat) {
            throw Error("invalid package module index");
        }
        out.directories = unpack(f[1]);
        for (const auto &item : unpack(f[2])) {
            auto d = unpack(item);
            if (d.size() != 7) {
                throw Error("invalid package module index");
            }
            PackageIndex::Declared declared;
            declared.package = d[0];
            declared.pc = d[1];
            declared.modules = unpack(d[2]);
            declared.interfaces = unpack(d[3]);
            declared.manifest = d[4];
            Strings problems;
            declared.listed = decode_listed(d[5], problems);
            declared.problems = unpack(d[6]);
            out.declared.push_back(std::move(declared));
        }
    };
    if (options_.scan_cache) {
        if (auto data = stored_index(cache_, key, policy_)) {
            try {
                decode(*data, *packages_);
                ++counters_.index_hits;
                return packages_;
            } catch (const Error &) {
                *packages_ = {};
            }
        }
    }
    metrics::count(metrics::Counter::ModuleIndexBuilds);
    Manifest inputs;
    // A change of the pkg-config implementation changes its expansion.
    inputs.add_file(pkg_config_);
    packages_->directories = pc_directories();
    std::set<std::string> seen_packages;
    for (const auto &dir : packages_->directories) {
        inputs.add_directory(dir);
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
            continue;
        }
        for (const auto &pc : directory_files(dir, &pc_name)) {
            ++counters_.pc_files;
            std::string text;
            try {
                // Every .pc file: an edit that adds module variables
                // without touching the directory is a change of its record.
                inputs.add_file(pc, &text);
            } catch (const Error &) {
                continue;
            }
            const auto package = fs::path(pc).stem().string();
            // pkg-config takes the first file of a name along its path.
            if (!seen_packages.insert(package).second ||
                !declares_modules_pc(text)) {
                continue;
            }
            PackageIndex::Declared declared;
            declared.package = package;
            declared.pc = pc;
            packages_->declared.push_back(std::move(declared));
        }
    }
    // Each declaring package's variables, as pkg-config expands them.
    auto variable = [&](const std::string &package, const std::string &name) {
        metrics::count(metrics::Counter::PackageQueries);
        ++counters_.pkg_config_queries;
        auto r = process(ProcessSpec{
            {pkg_config_, "--variable=" + name, package}, {}, false});
        return r.code == 0 ? trim(r.output) : std::string();
    };
    for (auto &declared : packages_->declared) {
        for (auto &m : split_args(variable(declared.package, "cxx_modules"))) {
            declared.modules.push_back(std::move(m));
        }
        declared.manifest = variable(declared.package, "cxx_modules_manifest");
        std::vector<ProcessSpec> specs;
        for (const auto &m : declared.modules) {
            specs.push_back(ProcessSpec{
                {pkg_config_, "--variable=cxx_module_" + pc_variable_key(m),
                 declared.package},
                {},
                false});
        }
        metrics::count(metrics::Counter::PackageQueries, specs.size());
        counters_.pkg_config_queries += specs.size();
        for (auto &r : run_processes(specs, policy_.max_subprocesses)) {
            declared.interfaces.push_back(r.code == 0 ? trim(r.output) : "");
        }
        if (!declared.manifest.empty()) {
            std::string why;
            if (!trusted_module_file(declared.manifest, why)) {
                declared.problems.push_back("manifest ignored: " + why);
            } else {
                try {
                    inputs.add_file(declared.manifest);
                    auto manifest = read_module_manifest(declared.manifest);
                    for (auto &e : manifest.modules) {
                        declared.listed.push_back(
                            {manifest.path, std::move(e)});
                    }
                    append(declared.problems, manifest.problems);
                } catch (const Error &e) {
                    declared.problems.push_back(e.what());
                }
            }
        }
    }
    if (options_.scan_cache) {
        Strings items;
        for (const auto &d : packages_->declared) {
            items.push_back(
                pack({d.package, d.pc.string(), pack(d.modules),
                      pack(d.interfaces), d.manifest.string(),
                      encode_listed(d.listed, {}), pack(d.problems)}));
        }
        publish_index(cache_, log_, key, std::move(inputs),
                      pack({std::string(kIndexFormat),
                            pack(packages_->directories), pack(items)}));
    }
    return packages_;
}

void ModuleResolver::search_directory(const ModulePathEntry &entry,
                                      ProviderOrigin origin,
                                      const std::string &name,
                                      ProviderSearch &out,
                                      const std::set<std::string> &exclude) {
    const auto &dir = entry.directory;
    const std::string where =
        std::string(origin == ProviderOrigin::Local ? "script directory"
                                                    : "module path") +
        " (" + entry.origin + "): " + dir.string();
    out.consulted.push_back(where);
    auto found = [&](ModuleProvider p) {
        if (!out.provider) {
            out.provider = std::move(p);
        } else if (canonical_string(p.interface) !=
                   canonical_string(out.provider->interface)) {
            out.shadowed.push_back(std::move(p));
        }
    };
    // 1. A file named after the module (a partition m:p: m-p).
    std::string stem = name;
    std::ranges::replace(stem, ':', '-');
    for (const auto &extension : module_interface_extensions()) {
        const auto candidate = dir / (stem + extension);
        ++counters_.point_lookups;
        const auto state = path_state(candidate.string());
        if (state != PathState::File) {
            if (!out.provider) {
                out.absent.push_back({candidate.string(), state});
            }
            continue;
        }
        std::string why;
        if (exclude.contains(canonical_string(candidate))) {
            continue;
        }
        if (!trusted_module_file(candidate, why)) {
            out.rejected.push_back(candidate.string() + ": " + why);
            continue;
        }
        ModuleProvider p;
        p.name = name;
        p.interface = candidate;
        p.directory = dir;
        p.origin = origin;
        p.installed = installed_module_origin(entry.origin);
        p.where = where + " (named after the module)";
        found(std::move(p));
        if (!out.provider->interface.empty()) {
            break; // one by name per directory: the first extension
        }
    }
    if (out.provider && out.provider->directory == dir) {
        return; // a file named after the module precedes manifests
    }
    // 2. Manifests of the directory.
    auto index = directory(dir);
    for (const auto &problem : index->problems) {
        out.rejected.push_back(problem);
    }
    for (const auto &l : index->entries) {
        if (l.entry.logical_name != name || !l.entry.interface ||
            l.entry.std_library ||
            exclude.contains(canonical_string(l.entry.source))) {
            continue;
        }
        std::string why;
        if (!trusted_module_file(l.entry.source, why)) {
            out.rejected.push_back(l.manifest.string() + ": " + why);
            continue;
        }
        ModuleProvider p;
        p.name = name;
        p.interface = l.entry.source;
        p.flags = l.entry.flags;
        p.packages = l.entry.packages;
        p.manifest = l.manifest;
        p.directory = dir;
        p.origin = origin;
        p.installed = installed_module_origin(entry.origin);
        p.where = where + " (manifest " + l.manifest.filename().string() + ")";
        // The units implementing the module, listed in the same manifest.
        for (const auto &impl : index->entries) {
            if (!impl.entry.interface && impl.manifest == l.manifest &&
                impl.entry.logical_name == name) {
                p.sources.push_back(impl.entry.source);
            }
        }
        if (!p.packages.empty()) {
            std::error_code ec;
            if (fs::is_directory(dir / "pkgconfig", ec)) {
                p.pkg_config_path.push_back((dir / "pkgconfig").string());
            }
        }
        found(std::move(p));
    }
}

ProviderSearch ModuleResolver::find(const std::string &name,
                                    const fs::path &importer,
                                    const std::set<std::string> &exclude,
                                    bool all) {
    metrics::Scope timed(metrics::Timer::ModuleResolution);
    metrics::count(metrics::Counter::ModuleSearches);
    ProviderSearch out;
    out.name = name;
    // The standard library's names are reserved to the toolchain.
    if (name == "std" || name.starts_with("std.")) {
        out.consulted.push_back("toolchain (standard library manifest)");
        return out;
    }
    const bool partition = name.find(':') != std::string::npos;
    auto done = [&] { return out.provider.has_value() && !all; };
    // A partition belongs with its module: the importing unit's directory.
    if (partition && !importer.empty()) {
        search_directory({importer, "importer", true},
                         ProviderOrigin::ModulePath, name, out, exclude);
        if (done()) {
            return out;
        }
    }
    for (const auto &entry : path_) {
        search_directory(entry,
                         entry.origin == "script" ? ProviderOrigin::Local
                                                  : ProviderOrigin::ModulePath,
                         name, out, exclude);
        if (done()) {
            return out;
        }
    }

    // Installed packages: pkg-config variables, then their manifests.
    out.consulted.push_back("pkg-config (cxx_modules variables)");
    auto index = package_index();
    std::vector<ModuleProvider> candidates;
    for (const auto &d : index->declared) {
        for (const auto &p : d.problems) {
            out.rejected.push_back(d.pc.string() + ": " + p);
        }
        auto add = [&](const fs::path &interface, Strings packages,
                       Strings flags, const fs::path &manifest,
                       const std::string &how) {
            if (interface.empty() ||
                exclude.contains(canonical_string(interface))) {
                return;
            }
            std::string why;
            if (!trusted_module_file(interface, why)) {
                out.rejected.push_back(d.pc.string() + ": " + why);
                return;
            }
            ModuleProvider p;
            p.name = name;
            p.interface = interface;
            p.packages = std::move(packages);
            p.flags = std::move(flags);
            p.manifest = manifest;
            p.directory = d.pc.parent_path();
            p.origin = ProviderOrigin::Package;
            p.installed = true;
            p.where = "pkg-config " + d.package + " (" + d.pc.string() + ", " +
                      how + ")";
            for (const auto &impl : d.listed) {
                if (!impl.entry.interface && impl.entry.logical_name == name &&
                    impl.manifest == manifest) {
                    p.sources.push_back(impl.entry.source);
                }
            }
            candidates.push_back(std::move(p));
        };
        const ModuleManifestEntry *listed = nullptr;
        for (const auto &l : d.listed) {
            if (l.entry.logical_name == name && l.entry.interface &&
                !l.entry.std_library) {
                listed = &l.entry;
            }
        }
        for (std::size_t i = 0; i < d.modules.size(); ++i) {
            if (d.modules[i] != name) {
                continue;
            }
            fs::path interface =
                i < d.interfaces.size() ? fs::path(d.interfaces[i]) : "";
            if (interface.empty() && listed != nullptr) {
                interface = listed->source;
            }
            add(interface, {d.package},
                listed != nullptr ? listed->flags : Strings{},
                listed != nullptr ? d.manifest : fs::path(),
                interface.empty() ? "no interface"
                                  : "cxx_module_" + pc_variable_key(name));
            listed = nullptr; // used
        }
        if (listed != nullptr) {
            // Listed only by the package's manifest (cpprequests.poco in
            // cpprequests.modules.json): its own package, if it names one.
            add(listed->source,
                listed->packages.empty() ? Strings{d.package}
                                         : listed->packages,
                listed->flags, d.manifest,
                "manifest " + d.manifest.filename().string());
        }
    }
    // Several packages agreeing on one interface are one provider; an
    // explicitly selected package decides between different ones.
    std::vector<ModuleProvider> distinct;
    for (auto &c : candidates) {
        auto same = std::ranges::find_if(distinct, [&](const auto &d) {
            return canonical_string(d.interface) ==
                   canonical_string(c.interface);
        });
        if (same == distinct.end()) {
            distinct.push_back(std::move(c));
        } else {
            merge_provider(*same, c);
        }
    }
    if (distinct.size() > 1) {
        auto chosen = std::ranges::find_if(distinct, [&](const auto &d) {
            return std::ranges::any_of(d.packages, [&](const auto &p) {
                return std::ranges::find(options_.packages, p) !=
                       options_.packages.end();
            });
        });
        if (chosen != distinct.end()) {
            std::rotate(distinct.begin(), chosen, chosen + 1);
        } else if (!out.provider) {
            std::string list;
            for (const auto &d : distinct) {
                list += "\n    " + d.interface.string() + " (" + d.where + ")";
            }
            out.rejected.push_back(
                "ambiguous: several installed packages provide " + name + ":" +
                list + "\n    select one with --package=<pkg-config package>");
            for (auto &d : distinct) {
                out.shadowed.push_back(std::move(d));
            }
            return out;
        }
    }
    for (auto &d : distinct) {
        if (!out.provider) {
            out.provider = std::move(d);
        } else {
            out.shadowed.push_back(std::move(d));
        }
    }
    if (done()) {
        return out;
    }

    // Manifests installed beside the compiler's libraries (one level).
    if (!library_directories_) {
        library_directories_.emplace();
        std::set<std::string> seen;
        for (const auto &d : compiler_.library_roots) {
            if (d.empty() || !fs::path(d).is_absolute()) {
                continue;
            }
            auto normal = fs::path(d).lexically_normal();
            if (seen.insert(canonical_string(normal)).second) {
                library_directories_->push_back(normal.string());
            }
        }
    }
    for (const auto &d : *library_directories_) {
        // Only manifests (no file named after the module) in these.
        out.consulted.push_back("toolchain library directory: " + d);
        auto index = directory(d);
        for (const auto &l : index->entries) {
            if (l.entry.logical_name != name || !l.entry.interface ||
                l.entry.std_library ||
                exclude.contains(canonical_string(l.entry.source))) {
                continue;
            }
            std::string why;
            if (!trusted_module_file(l.entry.source, why)) {
                out.rejected.push_back(l.manifest.string() + ": " + why);
                continue;
            }
            ModuleProvider p;
            p.name = name;
            p.interface = l.entry.source;
            p.flags = l.entry.flags;
            p.packages = l.entry.packages;
            p.manifest = l.manifest;
            p.directory = d;
            p.origin = ProviderOrigin::Toolchain;
            p.installed = true;
            p.where = "toolchain library directory " + d + " (manifest " +
                      l.manifest.filename().string() + ")";
            std::error_code ec;
            if (!p.packages.empty() &&
                fs::is_directory(fs::path(d) / "pkgconfig", ec)) {
                p.pkg_config_path.push_back(
                    (fs::path(d) / "pkgconfig").string());
            }
            if (!out.provider) {
                out.provider = std::move(p);
            } else if (canonical_string(p.interface) !=
                       canonical_string(out.provider->interface)) {
                out.shadowed.push_back(std::move(p));
            }
        }
        if (done()) {
            return out;
        }
    }

    // Last: an interface the compiler already compiled (no source found
    // anywhere). The compiler finds it itself in the forwarded directory.
    const bool clang = compiler_.family == "clang";
    const bool native =
        clang ? compiler_.capabilities.prebuilt_module_paths ==
                    Capability::Available
              : compiler_.capabilities.module_mapper == Capability::Available;
    if (native && !partition) {
        for (const auto &entry : path_) {
            Strings files =
                clang
                    ? Strings{(entry.directory / (name + ".pcm")).string()}
                    : Strings{(entry.directory / (name + ".gcm")).string(),
                              (entry.directory / "gcm.cache" / (name + ".gcm"))
                                  .string()};
            for (const auto &f : files) {
                ++counters_.point_lookups;
                if (path_state(f) != PathState::File ||
                    exclude.contains(canonical_string(f))) {
                    continue;
                }
                std::string why;
                if (!trusted_module_file(f, why)) {
                    out.rejected.push_back(f + ": " + why);
                    continue;
                }
                ModuleProvider p;
                p.name = name;
                p.bmi = f;
                p.directory = entry.directory;
                p.origin = ProviderOrigin::Prebuilt;
                p.installed = installed_module_origin(entry.origin);
                p.where = "prebuilt interface in module path (" + entry.origin +
                          "): " + f;
                if (!out.provider) {
                    out.provider = std::move(p);
                } else {
                    out.shadowed.push_back(std::move(p));
                }
                if (done()) {
                    return out;
                }
            }
        }
    }
    return out;
}

std::vector<ModuleProvider> ModuleResolver::list() {
    std::vector<ModuleProvider> out;
    auto add_entry = [&](const Listed &l, const fs::path &dir,
                         ProviderOrigin origin, const std::string &where,
                         bool installed) {
        if (!l.entry.interface || l.entry.std_library) {
            return;
        }
        ModuleProvider p;
        p.name = l.entry.logical_name;
        p.interface = l.entry.source;
        p.packages = l.entry.packages;
        p.flags = l.entry.flags;
        p.manifest = l.manifest;
        p.directory = dir;
        p.origin = origin;
        p.installed = installed || origin == ProviderOrigin::Package;
        p.where = where;
        out.push_back(std::move(p));
    };
    for (const auto &entry : path_) {
        const auto origin = entry.origin == "script"
                                ? ProviderOrigin::Local
                                : ProviderOrigin::ModulePath;
        if (entry.exists) {
            for (const auto &f :
                 directory_files(entry.directory, [](std::string_view n) {
                     return std::ranges::any_of(
                         module_interface_extensions(),
                         [&](const auto &e) { return n.ends_with(e); });
                 })) {
                ModuleProvider p;
                auto stem = fs::path(f).stem().string();
                if (auto dash = stem.find('-'); dash != std::string::npos) {
                    stem[dash] = ':';
                }
                p.name = stem;
                p.interface = f;
                p.directory = entry.directory;
                p.origin = origin;
                p.installed = installed_module_origin(entry.origin);
                p.where = entry.origin + " " + entry.directory.string() +
                          " (named after the module; unconfirmed)";
                out.push_back(std::move(p));
            }
        }
        for (const auto &l : directory(entry.directory)->entries) {
            add_entry(l, entry.directory, origin,
                      entry.origin + " " + entry.directory.string() +
                          " (manifest)",
                      installed_module_origin(entry.origin));
        }
    }
    for (const auto &d : package_index()->declared) {
        for (std::size_t i = 0; i < d.modules.size(); ++i) {
            ModuleProvider p;
            p.name = d.modules[i];
            p.interface = i < d.interfaces.size() ? d.interfaces[i] : "";
            p.packages = {d.package};
            p.directory = d.pc.parent_path();
            p.origin = ProviderOrigin::Package;
            p.installed = true;
            p.where = "pkg-config " + d.package + " (" + d.pc.string() + ")";
            out.push_back(std::move(p));
        }
        for (const auto &l : d.listed) {
            if (std::ranges::find(d.modules, l.entry.logical_name) ==
                d.modules.end()) {
                add_entry(l, d.pc.parent_path(), ProviderOrigin::Package,
                          "pkg-config " + d.package + " (manifest)", true);
            }
        }
    }
    // Package descriptions of one interface are one provider, as in find().
    std::vector<ModuleProvider> merged;
    for (auto &p : out) {
        auto same = p.origin != ProviderOrigin::Package
                        ? merged.end()
                        : std::ranges::find_if(merged, [&](const auto &m) {
                              return m.origin == ProviderOrigin::Package &&
                                     m.name == p.name &&
                                     canonical_string(m.interface) ==
                                         canonical_string(p.interface);
                          });
        if (same == merged.end()) {
            merged.push_back(std::move(p));
        } else {
            merge_provider(*same, p);
        }
    }
    return merged;
}

void ModuleResolver::refresh() {
    ArtifactStore::global(cache_).remove_kind(ArtifactKind::ModuleIndex);
    directories_.clear();
    packages_.reset();
}

Strings ModuleResolver::prebuilt_directories() const {
    Strings out;
    for (const auto &entry : path_) {
        if (entry.exists) {
            out.push_back(entry.directory.string());
        }
    }
    return out;
}

} // namespace cxx
