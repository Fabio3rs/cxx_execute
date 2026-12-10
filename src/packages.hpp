#pragma once
// Package resolution, independent of the scanner: the scanner reports what
// code depends on; the resolver maps it to installed package metadata and
// the flags that metadata declares. Nothing is installed or downloaded, and
// no third-party configuration script (curl-config, ...) is executed:
// pkg-config reads .pc data files.
#include "scan.hpp"
#include <functional>
#include <memory>

namespace cxx {

enum class Confidence : std::uint8_t {
    Reliable,     // one answer, confirmed by metadata
    Ambiguous,    // several answers; an explicit --package selects one
    Inconclusive, // no usable metadata
};

std::string_view confidence_name(Confidence confidence);

struct PackageResolution {
    std::string query; // header spelling or requested modules
    Confidence confidence = Confidence::Inconclusive;
    Strings modules;    // pkg-config modules selected
    Strings versions;   // per selected module
    Strings cflags;     // pkg-config order, repeated options kept
    Strings libs;       // pkg-config order, repeated options kept
    Strings candidates; // alternatives when ambiguous
    Strings provenance; // where each fact came from
    Strings metadata;   // .pc files consulted (transitively)
    std::string message;
    bool cached = false;

    std::string describe() const;
    std::string json() const;
    std::string serialize() const;
    static PackageResolution parse(std::string_view data);
};

// A file owned by an installed package.
struct OwnedFile {
    std::string package;
    std::string path;
};

// Header/file ownership in a system package database. Debian (dpkg) is
// implemented; RPM and Pacman report themselves unavailable until
// implemented.
class PackageOwnerBackend {
  public:
    virtual ~PackageOwnerBackend() = default;
    virtual std::string_view name() const = 0;
    virtual bool available() const = 0;
    // Installed files whose path ends with suffix ("/curl/curl.h").
    virtual std::vector<OwnedFile> owners(std::string_view suffix) = 0;
    virtual Strings files(const std::string &package) = 0;
    // Files and directories whose change invalidates answers.
    virtual Strings database_files() const = 0;
    // Brings any index the backend keeps up to date; a summary line.
    virtual std::string refresh() { return {}; }
    // The database records describing one package (its file list).
    virtual Strings package_records(const std::string &package) const = 0;
};

std::unique_ptr<PackageOwnerBackend> dpkg_backend(Cache &cache, Log &log,
                                                  ExecutionPolicy policy);
std::unique_ptr<PackageOwnerBackend> rpm_backend();
std::unique_ptr<PackageOwnerBackend> pacman_backend();

// The pkg-config executable: PKG_CONFIG, else pkg-config, else pkgconf;
// empty when none is found.
std::string find_pkg_config();
// The directories pkg-config searches, in order: PKG_CONFIG_PATH, then
// PKG_CONFIG_LIBDIR when set (it replaces the default), otherwise
// default_path (pkg-config's own pc_path, colon separated).
Strings pkg_config_search_path(std::string_view default_path);
// PKG_CONFIG_PATH for a query with extra directories first.
std::string pkg_config_path_with(const Strings &extra);

class PackageResolver {
  public:
    PackageResolver(const Options &options, const Compiler &compiler,
                    Cache &cache, Log &log, ExecutionPolicy policy);
    ~PackageResolver();

    // Layer 1: pkg-config modules named explicitly.
    PackageResolution resolve_modules(const Strings &modules);
    // Layer 2: header spelling (or absolute path) -> owning package ->
    // pkg-config module whose include directories contain it.
    PackageResolution find_header(const std::string &header);

    // Layer 3: missing includes of scanned units. rescan() is called with
    // the accumulated flags; rounds stop when nothing is missing, when no
    // new module is found, or when a set of missing includes repeats.
    struct MissingOutcome {
        std::vector<DependencyScanResult> units;
        std::vector<PackageResolution> resolutions;
        Strings notes;
        unsigned rounds = 0;
    };
    MissingOutcome resolve_missing(
        std::vector<DependencyScanResult> units,
        const std::function<std::vector<DependencyScanResult>(const Strings &)>
            &rescan);

    // Drops cached resolutions and refreshes package indexes.
    std::string refresh();
    // .pc directories searched before PKG_CONFIG_PATH (a module
    // directory's pkgconfig/): part of every later query and its key.
    void add_search_directories(const Strings &directories);
    const Strings &extra_search_directories() const { return extra_; }
    PackageOwnerBackend *owner_backend();

  private:
    const Options &options_;
    const Compiler &compiler_;
    Cache &cache_;
    Log &log_;
    ExecutionPolicy policy_;
    std::unique_ptr<PackageOwnerBackend> owners_;
    std::string pkg_config_;
    Strings extra_;

    Result pkg_config(const Strings &args) const;
    Strings closure(const Strings &modules) const;
    Strings search_directories() const;
    std::string cache_key(std::string_view operation,
                          const Strings &arguments) const;
    std::optional<PackageResolution> cached(const std::string &key);
    void store(const std::string &key, const PackageResolution &resolution,
               const Strings &extra_inputs);
};

} // namespace cxx
