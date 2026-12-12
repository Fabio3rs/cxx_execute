#pragma once
// Discovery of named module providers: which file (and which installed
// package) provides a module a unit imports. The units' own scans decide
// what is imported and what a found file really declares; this layer only
// finds candidates, in a fixed order of precedence, from metadata that
// already exists (libc++-style module manifests, pkg-config variables and
// files named after the module). Nothing is downloaded, installed or
// executed: manifests and .pc files are data.
#include "cxx_execute.hpp"
#include "packages.hpp"
#include <memory>
#include <optional>

namespace cxx {

// ---------------------------------------------------------------------------
// Module manifests: the format of libc++.modules.json (the file
// `clang -print-library-module-manifest-path` names), also installed by
// libraries (cpprequests.modules.json) and written by cxx_make_module.
//
//   {"version": 1, "revision": 1, "modules": [{
//      "logical-name": "m", "source-path": "relative/to/manifest/m.cppm",
//      "is-interface": true, "is-std-library": false,
//      "local-arguments": {"include-directories": [...],
//                          "system-include-directories": [...],
//                          "definitions": [{"name": "X", "value": "1"}]},
//      "_vendor": {"pkg-config": "pkg", "imports": [...]}}]}
//
// "is-interface": false names an implementation unit of the module. A
// vendor extension (any key starting with "_") may name the pkg-config
// package whose flags the module's users need ("pkg-config").
struct ModuleManifestEntry {
    std::string logical_name;
    fs::path source; // absolute, lexically normal
    bool interface = true;
    bool std_library = false;
    // Only what the interface itself needs: -I, -isystem, -D (never an
    // arbitrary option from the manifest).
    Strings flags;
    Strings packages; // pkg-config packages named by extensions
    Strings imports;  // declared; the scanner decides what is imported
};

struct ModuleManifest {
    fs::path path;
    std::vector<ModuleManifestEntry> modules;
    Strings problems; // entries ignored, with the reason
};

// Throws Error when the file is not a manifest. The optional resolver
// applies the selected toolchain's layout and trust policy to paths.
using ManifestPathResolver =
    std::function<fs::path(const fs::path &, const std::string &, bool)>;
ModuleManifest read_module_manifest(const fs::path &path,
                                    const ManifestPathResolver &resolve = {});

// The file is a module manifest by its name (<anything>.modules.json).
bool module_manifest_name(std::string_view filename);

// ---------------------------------------------------------------------------
// The module search path: an ordered list of directories, as Python's
// sys.path. Each directory D can provide a module m through
//   - an interface named after it: D/m.cppm, .ccm, .cxxm, .c++m, .ixx, .mpp
//     (a partition m:p: D/m-p.<ext>);
//   - a manifest D/*.modules.json listing it;
// and a manifest's packages are looked up in D/pkgconfig first.
// After the directories: pkg-config metadata (cxx_modules variables), then
// manifests in the compiler's library directories.
struct ModulePathEntry {
    fs::path directory;  // absolute, lexically normal
    std::string origin;  // script, cli, env, script-config, config, default...
    bool exists = false; // a directory when the list was made
};

// In precedence order, duplicates removed (the first occurrence of a
// directory, compared after resolving symlinks, keeps its place).
std::vector<ModulePathEntry> module_search_path(const Options &options);

// Extensions recognized for interface units, in lookup order.
const Strings &module_interface_extensions();

// ---------------------------------------------------------------------------

enum class ProviderOrigin : std::uint8_t {
    Unit,       // a unit of the program already (script, --source)
    Local,      // the script's directory
    ModulePath, // a directory of the module search path
    Package,    // pkg-config metadata (cxx_modules)
    Toolchain,  // the compiler's library directories, or its std manifest
    Prebuilt,   // a precompiled interface found by the compiler itself
};

std::string_view origin_name(ProviderOrigin origin);

// One way of providing a module: its interface (and implementation units),
// what compiling and using it needs, and where that was found.
struct ModuleProvider {
    std::string name;
    fs::path interface;            // empty for Prebuilt
    std::vector<fs::path> sources; // implementation units (manifests)
    Strings packages;              // pkg-config packages (flags, libraries)
    Strings flags;                 // the interface's own (-I, -D)
    Strings pkg_config_path;       // extra .pc directories for packages
    fs::path manifest;             // the manifest that listed it, if any
    fs::path bmi;                  // Prebuilt: the interface file found
    fs::path directory;            // the search directory it came from
    ProviderOrigin origin = ProviderOrigin::ModulePath;
    std::string where; // "module path (cli): /dir"
    // Installed (pkg-config, toolchain, the default XDG and system module
    // directories, the cxx_make_module registry): built like a package,
    // in the shared store, validated as an external dependency. Otherwise
    // a project source (the script's and the configured directories).
    bool installed = false;
};

// Whether modules found in a search-path entry of this origin are
// installed ones (see ModuleProvider::installed).
bool installed_module_origin(std::string_view origin);

// The answer for one module name.
struct ProviderSearch {
    std::string name;
    std::optional<ModuleProvider> provider;
    // Providers of lower precedence (diagnostics, find --all), and the
    // candidates rejected with their reason.
    std::vector<ModuleProvider> shadowed;
    Strings rejected;
    Strings consulted; // what was looked at, in order
    // Candidate paths found absent before the provider (or all of them):
    // a file created there later would take precedence.
    std::vector<ProbeRecord> absent;
};

// Finds providers along the search path. Directory manifests and the
// pkg-config index are persistent artifacts of the global store,
// validated by their inputs (directories, .pc files, manifests) and
// rebuilt incrementally; point lookups of files named after the module
// are made every time (a stat each).
class ModuleResolver {
  public:
    ModuleResolver(const Options &options, const Compiler &compiler,
                   Cache &cache, Log &log, ExecutionPolicy policy);
    ~ModuleResolver();

    const std::vector<ModulePathEntry> &search_path() const { return path_; }

    // The provider of name; importer: the directory of the importing unit
    // (partitions are looked up there first). exclude: candidates already
    // rejected (their interface paths). all: keep searching after the
    // first provider (diagnostics) instead of stopping there.
    ProviderSearch find(const std::string &name, const fs::path &importer,
                        const std::set<std::string> &exclude = {},
                        bool all = false);
    // Every module the search path and metadata can provide (diagnostics).
    std::vector<ModuleProvider> list();
    // Drops the persistent indexes (the next lookups rebuild them).
    void refresh();

    // Directories forwarded to the compiler for prebuilt interfaces.
    Strings prebuilt_directories() const;

    struct Counters {
        std::size_t point_lookups = 0, directories_indexed = 0, index_hits = 0,
                    pc_files = 0, pkg_config_queries = 0;
    };
    const Counters &counters() const { return counters_; }

  private:
    struct DirectoryIndex;
    struct PackageIndex;
    const Options &options_;
    const Compiler &compiler_;
    Cache &cache_;
    Log &log_;
    ExecutionPolicy policy_;
    std::vector<ModulePathEntry> path_;
    std::map<std::string, std::shared_ptr<DirectoryIndex>> directories_;
    std::shared_ptr<PackageIndex> packages_;
    std::optional<Strings> library_directories_;
    Counters counters_;
    std::string pkg_config_;

    std::shared_ptr<DirectoryIndex> directory(const fs::path &dir);
    std::shared_ptr<PackageIndex> package_index();
    Strings pc_directories() const;
    void search_directory(const ModulePathEntry &entry, ProviderOrigin origin,
                          const std::string &name, ProviderSearch &out,
                          const std::set<std::string> &exclude);
};

int modules_command(const Options &options);

} // namespace cxx
