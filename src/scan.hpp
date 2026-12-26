#pragma once
// Dependency discovery independent of compilation (GOAL 2). The launcher's
// normal run does not use it: it keeps reading the depfiles written while
// compiling. Scanning reports what the compiler's own preprocessor or
// scanner observed, and never invents relations those tools do not report:
// a depfile is the transitive set of files read, not the include edges.
#include "cxx_execute.hpp"
#include "json.hpp"
#include <map>
#include <mutex>

namespace cxx {

enum class ScanStatus : std::uint8_t {
    Complete,     // every dependency was observed
    Partial,      // some dependencies are missing (unresolved includes)
    Inconclusive, // observed set may be incomplete (opaque constructs)
    Unsupported,  // the backend cannot scan this unit with this toolchain
    Invalid,      // the scan failed (preprocessing error, bad output)
};

// Observed: reported by the compiler or scanner. Inferred: added by the
// launcher (inputs it passes itself, package metadata, search directories).
enum class Evidence : std::uint8_t { Observed, Inferred };

enum class FileRole : std::uint8_t {
    Source,
    LocalHeader,       // read by the preprocessor, outside system locations
    SystemHeader,      // read by the preprocessor, in system locations
    ToolchainResource, // compiler-provided headers (GCC/Clang include dirs)
    ForcedInclude,     // -include
    MacroFile,         // -imacros
    Pch,               // the prefix header standing for the PCH
    Library,
    Object,
    PackageMetadata, // .pc files, package manager records
    SearchPath,      // directory whose contents decided a lookup
};

struct FileDependency {
    std::string path;
    FileRole role = FileRole::LocalHeader;
    Evidence evidence = Evidence::Observed;

    bool operator==(const FileDependency &) const = default;
};

enum class ModuleKind : std::uint8_t { Named, Partition, HeaderUnit };

struct ModuleReference {
    std::string name; // logical name; "m:part" for partitions
    ModuleKind kind = ModuleKind::Named;
    bool interface = false;  // provides: an interface unit
    std::string source_path; // header units, and providers when reported
    std::string lookup;      // header units: include-quote/include-angle
    Evidence evidence = Evidence::Observed;

    // "m" for "m:part" and "m".
    std::string primary() const;
    bool operator==(const ModuleReference &) const = default;
};

struct MissingDependency {
    std::string spelling; // as reported (relative for -MG entries)
    std::string reason;

    bool operator==(const MissingDependency &) const = default;
};

struct DependencyScanResult {
    std::string source;
    std::string backend; // legacy, gcc-p1689, clang-scan-deps
    std::string scanner; // tool identity (path and version)
    std::vector<FileDependency> files;
    std::vector<ModuleReference> provides;
    std::vector<ModuleReference> requires_modules;
    std::vector<MissingDependency> missing;
    ScanStatus status = ScanStatus::Invalid;
    Strings diagnostics;
    bool cached = false;

    std::string serialize() const;
    static DependencyScanResult parse(std::string_view data);
};

std::string_view status_name(ScanStatus status);
std::string_view role_name(FileRole role);

enum class ScanBackend : std::uint8_t { Auto, Legacy, Gcc, Clang };
ScanBackend parse_backend(std::string_view name);

struct ScanRequest {
    fs::path source;
    ScanBackend backend = ScanBackend::Auto;
    // Additional preprocessing flags (e.g. from package resolution),
    // appended after the configured flags.
    Strings extra_flags;
    bool use_cache = true;
    // An installed module interface (package, toolchain, registry): its
    // headers are trusted like system headers (hazards).
    bool installed = false;
    const std::string *stdin_text =
        nullptr; // borrowed for the synchronous scan
};

// Module and import lines found lexically: after line splicing, outside
// comments, string/character/raw literals and # directives, at the start
// of a line, "export"(opt) then "module" followed by an identifier, ":" or
// ";", or "import" followed by an identifier, ":" (not "::"), a header name
// or a string. Conditional code is not evaluated: a hint for choosing the
// module-aware scanner, never a dependency fact.
struct ModuleDirectives {
    bool found = false;
    std::vector<std::string> header_units; // "<vector>", "\"x.hpp\""
    // The text a dependency scan depends on: every directive line (# or %:,
    // verbatim after line splicing, from the # to the end of the line) and
    // every module or import line, in order, each with its physical line
    // number. What the rest says cannot change which files are included or
    // which modules imported, so two texts with the same signature scan
    // alike given the same headers (the view clang-scan-deps itself takes
    // when it minimizes a source to its directives). None when the rest can
    // matter or this lexing may differ from the compiler's: _Pragma,
    // __pragma or __COUNTER__ outside comments and literals (preprocessor
    // state changed where they are used), an unterminated block comment or
    // raw string, or a module or import line continued on the next line.
    std::optional<std::string> signature;
};
ModuleDirectives module_directives(std::string_view source);
bool declares_modules(std::string_view source);

// Parses P1689 (r5, both GCC's and clang-scan-deps' spelling) for one rule.
void parse_p1689(std::string_view json, DependencyScanResult &out);
// One rule of a P1689 document (several when scanning a database).
void parse_p1689_rule(const json::Value &rule, DependencyScanResult &out);

// A unit's output from a clang-scan-deps compilation-database run.
struct ClangBatchEntry {
    json::Value rule;
    std::string depfile;
    std::string unit; // the file given to the scanner (see scan_input)
};

// Materialize stdin or a script with a shebang in the scan directory.
fs::path scan_input(const ScanRequest &request, std::string_view text,
                    const fs::path &directory);
// Names the source again where a scan reported its copy.
void restore_source(DependencyScanResult &result, const fs::path &unit,
                    const fs::path &source);

// Fills result.files from a depfile, classifying each entry; entries that
// do not exist are missing (-MG reports them as generated).
void apply_depfile(std::string_view depfile, const Compiler &compiler,
                   const Strings &flags, const fs::path &source,
                   DependencyScanResult &out);

class Scanner {
  public:
    Scanner(const Options &options, Compiler &compiler, Cache &cache, Log &log,
            ExecutionPolicy policy);

    DependencyScanResult scan(const ScanRequest &request);
    // Independent units scanned concurrently (bounded by the policy);
    // results in request order.
    std::vector<DependencyScanResult>
    scan_all(const std::vector<ScanRequest> &requests);

    // The clang-scan-deps matching the selected Clang, if any.
    std::optional<std::string> clang_scanner();
    bool gcc_p1689();

  private:
    const Options &options_;
    Compiler &compiler_;
    Cache &cache_;
    Log &log_;
    ExecutionPolicy policy_;
    std::optional<std::optional<std::string>> clang_scanner_;
    std::mutex probe_mutex_; // lazy probes, from concurrent scans

    // A request between cache lookup and scan.
    struct Pending {
        // Opened before the source is read: inputs stamped after it may
        // have been scanned in another version than the one recorded.
        InputWindow window;
        std::string text;
        ScanBackend backend = ScanBackend::Legacy;
        std::string identity;
        // The source's dependency signature, when it keys the scan.
        std::optional<std::string> signature;
        bool cacheable = false;
        // The search directories' states, taken before the scan.
        Manifest search;
    };
    // The scan's search directories: the compiler's, the unit's own and
    // those its extra flags name.
    Strings search_roots(const ScanRequest &request) const;
    std::optional<DependencyScanResult> lookup(const ScanRequest &request,
                                               Pending &pending);
    // Downgrades for opaque toolchains, then stores complete results.
    DependencyScanResult complete(const ScanRequest &request,
                                  const Pending &pending,
                                  DependencyScanResult result);
    std::map<std::size_t, ClangBatchEntry>
    clang_batch(const std::vector<ScanRequest> &requests,
                const std::vector<Pending> &pending,
                const std::vector<std::size_t> &units);

    Strings flags_for(const ScanRequest &request) const;
    ScanBackend select(const ScanRequest &request,
                       const ModuleDirectives &directives);
    std::string cache_identity(const ScanRequest &request, ScanBackend backend);
    DependencyScanResult run(const ScanRequest &request, ScanBackend backend,
                             const std::string &text,
                             const ClangBatchEntry *prefetched = nullptr);
};

// ---------------------------------------------------------------------------
// Graph of observed dependencies between explicitly given units. It is not
// a build graph: include cycles guarded by include guards are normal and are
// not represented as edges (depfiles carry no edges). Module requirements
// are edges between units and must be acyclic.

enum class GraphProblemKind : std::uint8_t {
    MissingProvider,
    DuplicateProvider,
    ModuleCycle,
    PartitionMismatch,
    UnresolvedDependency,
    ToolchainMismatch,
    IncompleteScan,
};

struct GraphProblem {
    GraphProblemKind kind;
    std::string detail;
};

std::string_view problem_name(GraphProblemKind kind);

struct DependencyGraph {
    std::vector<DependencyScanResult> units;
    std::vector<std::string> toolchains; // per unit
    // Modules provided outside the units (prebuilt interfaces).
    std::set<std::string> external;

    std::vector<GraphProblem> problems() const;
    // Units in an order where every module provider precedes its users;
    // empty if the module requirements contain a cycle.
    std::vector<std::size_t> module_order() const;

    std::string json() const;
    std::string dot() const;
    std::string text() const;
};

int scan_command(const Options &options);
int packages_command(const Options &options);

} // namespace cxx
