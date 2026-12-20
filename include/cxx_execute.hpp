#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cxx {
namespace fs = std::filesystem;
using Strings = std::vector<std::string>;
using Clock = std::chrono::steady_clock;

// Version 2: typed binary file metadata and raw digests in manifests.
inline constexpr std::string_view format_version = "cxx_execute-cache-3";

struct Error : std::runtime_error {
    int code;

    explicit Error(const std::string &message, int status = 2)
        : std::runtime_error(message), code(status) {}
};

struct Fd {
    int value = -1;

    explicit Fd(int descriptor = -1) : value(descriptor) {}
    ~Fd();

    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;

    Fd(Fd &&other) noexcept;
    Fd &operator=(Fd &&other) noexcept;
};

std::string env(std::string_view name);
std::string read_file(const fs::path &path);
void write_file(const fs::path &path, std::string_view contents,
                unsigned mode = 0600);
void atomic_write(const fs::path &path, std::string_view contents);

std::string hash(std::string_view data);
std::string file_hash(const fs::path &path);
std::string pack(const Strings &fields);
Strings unpack(std::string_view data);

using Digest = std::array<std::uint8_t, 32>;

// Metadata that identifies a file version: device, inode, size, permissions
// and nanosecond mtime/ctime. Serialized explicitly (little endian, fixed
// widths), never as a memory image.
struct FileStat {
    bool exists = false;
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint64_t size = 0;
    std::uint32_t mode = 0;
    std::int64_t mtime_sec = 0;
    std::uint32_t mtime_nsec = 0;
    std::int64_t ctime_sec = 0;
    std::uint32_t ctime_nsec = 0;

    bool operator==(const FileStat &) const = default;
    bool regular() const;
    bool directory() const;

    std::string encode() const;
    static FileStat decode(std::string_view data);
};

// stat() (following symlinks); exists == false when the path is missing.
FileStat file_stat(const fs::path &path);
// Canonical path with every symlink resolved, or "missing".
std::string link_fingerprint(const fs::path &path);
Digest digest_of(std::string_view data);
std::string hex(const Digest &digest);

std::string quote_cpp(std::string_view text);
// The text compiled for a script: a "#!" first line becomes an empty line
// (compilers reject it), and "#line 1 name" keeps diagnostics on the
// script's own name and line numbers.
std::string effective_source(const std::string &original,
                             const std::string &name);
std::string trim(std::string_view text);
Strings split_args(std::string_view text);
void append(Strings &target, const Strings &source);

bool within(const fs::path &child, const fs::path &parent);
fs::path absolute(const fs::path &path);
fs::path xdg(std::string_view variable, std::string_view fallback);
void private_dir(const fs::path &path);
bool safe_file(const fs::path &path);
// A file of an installed toolchain read as input (a module manifest, the
// standard library's module sources): a regular file owned by root or by
// this user, in a directory of the same owners, neither writable by others.
bool trusted_toolchain_file(const fs::path &path);

struct TempDir {
    fs::path path;
    Fd lease;

    explicit TempDir(const fs::path &parent);
    ~TempDir();
};

struct Lock {
    Fd fd;
    bool acquired = false;

    Lock(const fs::path &path, bool exclusive = true, bool wait = true);
    static Lock directory(const fs::path &path, bool exclusive,
                          bool wait = true);

  private:
    Lock(Fd descriptor, bool exclusive, bool wait);
    void acquire(bool exclusive, bool wait);
};

// Concurrency budget for one launcher invocation. Workers and subprocesses
// are only created by operations that have independent work to distribute;
// a direct cache hit creates neither.
struct ExecutionPolicy {
    static constexpr unsigned kAutoJobsLimit = 8;

    unsigned max_workers = 1;
    unsigned max_subprocesses = 1;

    // jobs == 0 selects automatically from the available CPUs.
    static ExecutionPolicy from_jobs(unsigned jobs);
};

// Calls work(i) for every i in [0, count) using at most policy.max_workers
// threads, the caller included. Threads exist only during the call, and
// nested calls from worker threads run sequentially. If work throws, later
// indices are skipped and the exception of the lowest failing index is
// rethrown, as a sequential loop would.
void parallel_for(const ExecutionPolicy &policy, std::size_t count,
                  const std::function<void(std::size_t)> &work);

struct ProcessSpec {
    Strings args;
    fs::path scratch;
    bool merge_output = true;
    // "NAME=value" entries replacing (or adding) inherited variables.
    Strings environment = {};
    // When set, stdout is handed over in chunks as it is read instead of
    // being collected in Result::output (with merge_output, stderr too).
    // An exception thrown by the sink terminates the process group.
    std::function<void(std::string_view)> stdout_sink = {};
};

struct Result {
    int code = 0;
    std::string output;
    std::string stderr_output;
    bool canceled = false;
};

Result process(const Strings &args, const fs::path &scratch = {});
Result process(const ProcessSpec &spec);
std::vector<Result> run_processes(const std::vector<ProcessSpec> &specs,
                                  unsigned max_concurrent = 0,
                                  bool stop_on_failure = false);
[[noreturn]] void execute(int fd, const Strings &args);
void install_signals();
void check_interrupted();

struct Flags {
    Strings cpp, cxx, ld, libs, ordered;
};

enum class CacheMode : std::uint8_t { Off, Exists, Source, Strict };

// A feature the launcher may enable by itself: off, on, or auto (enabled
// when the script's units need it).
enum class FeaturePolicy : std::uint8_t { Disabled, Automatic, Enabled };
// true/on, false/off or auto; `name` names the setting in the error.
FeaturePolicy parse_feature_policy(std::string_view name,
                                   std::string_view value);
CacheMode parse_cache_mode(std::string_view value);
std::string_view cache_mode_name(CacheMode mode);

struct Options {
    std::string action = "run", script, compiler, standard = "c++23",
                optimization = "0", pch_header;
    Strings program_args, compiler_args;
    Flags flags;
    bool pch = false, rebuild = false, rebuild_pch = false, verbose = false,
         timings = false, metrics = false;
    // --time-trace: the compiler profiles each unit this run compiles
    // (with --rebuild, every one); see time_trace_arguments().
    bool time_trace = false;
    bool standard_explicit = false;
    // How a cached binary is reused (--cache, config "cache"):
    //   off     never reused or stored: every run compiles
    //   exists  the last binary built for this script path and options
    //           runs without reading the source; otherwise as "source"
    //   source  the default: same main source contents and options
    //   strict  also every dependency and the toolchain are revalidated
    CacheMode cache_mode = CacheMode::Source;
    // cache_mode == Strict (the former configuration key's name).
    bool validate_external_dependencies = false;
    unsigned jobs = 0;     // 0 = automatic
    std::string cache_dir; // empty: use the XDG cache root
    std::string workspace; // empty: the script's directory
    // scan: translation units; packages: operation and its arguments.
    Strings inputs;
    std::string format = "text", backend = "auto";
    Strings packages; // --package / config "packages", in order
    bool resolve_packages = false, static_link = false, scan_cache = true;

    // Build policies (config keys of the same names), each independent:
    //   dependency_tracking  scan the units before building (P1689 or the
    //                        preprocessor); implied by auto_link/modules
    //   auto_link            link the packages owning the headers the
    //                        units include (needs tracking)
    //   modules              build named modules declared by the units
    //                        (needs tracking; not with pch). The default,
    //                        auto, enables it when a unit declares or
    //                        imports modules: lexically, or confirmed by
    //                        the scanner after a failed plain build.
    //                        `modules` is the setting in effect.
    //   compile_commands     write .cxxexecute/compile_commands.json
    //   artifacts            where objects and module interfaces are kept:
    //                        global (the user cache) or workspace
    //                        (<workspace>/.cxxexecute)
    // Internal depfiles and manifests are kept whatever these say.
    bool dependency_tracking = false, auto_link = false, modules = false,
         compile_commands = false, workspace_artifacts = false;
    FeaturePolicy modules_policy = FeaturePolicy::Automatic;
    // auto_link: on (scan and resolve before building), off (never add a
    // library by itself), or auto (the default): after a build fails on a
    // missing header or undefined symbols, or when an imported module is
    // provided by an installed package. `auto_link` is the setting in
    // effect (auto starts disabled and is enabled on such evidence).
    FeaturePolicy auto_link_policy = FeaturePolicy::Automatic;
    // The module search path (see modules.hpp), by origin: --module-path,
    // the script's configuration, its directory's .cxx.conf, the global
    // configuration (absolute, in order). CXX_MODULE_PATH is read from the
    // environment.
    Strings module_paths_cli, module_paths_script, module_paths_directory,
        module_paths_config;
    // Conventional directories ($XDG_DATA_HOME/cxx/modules, the
    // cxx_make_module registry, $XDG_DATA_DIRS/cxx/modules) after those.
    bool default_module_paths = true;
    // Additional translation units (script config "sources", --source),
    // absolute, in order: module interfaces, implementation files...
    Strings sources;
    std::uint64_t cache_limit = 2048ULL * 1024 * 1024;
};

Options options(int argc, char **argv);
std::string help();

// Optional quantitative metrics (--metrics): counters and accumulated
// times, separating the compiler's work (subprocesses) from the
// launcher's. Disabled, each instrumentation point is one relaxed load and
// a predictable branch; nothing is measured.
namespace metrics {
enum class Counter : std::uint8_t {
    Subprocesses,
    ScannerProcesses,
    FilesHashed,
    BytesHashed,
    PositiveLookups,
    NegativeLookups,
    DirectoriesEnumerated,
    DirectoryEntries,
    ManifestsValidated,
    ManifestBytes,
    ArtifactsReused,
    ArtifactsPublished,
    CacheEntriesInspected,
    ModuleSearches,    // provider searches for one imported module
    ModuleIndexBuilds, // directory or pkg-config indexes (re)built
    PackageQueries,    // pkg-config processes for module metadata
    Count,
};
enum class Timer : std::uint8_t {
    Subprocesses,     // wall time waiting for children
    ScannerProcesses, // part of the above: dependency scanners
    ScannerIdentification,
    Hashing,
    ManifestValidation,
    ManifestSerialization,
    P1689Parsing,
    DepfileParsing,
    Publication,
    ModuleResolution, // provider searches, indexes included
    Count,
};
extern std::atomic<bool> active;
void enable();
void add(Counter counter, std::uint64_t amount);
void add(Timer timer, Clock::duration elapsed);
inline void count(Counter counter, std::uint64_t amount = 1) {
    if (active.load(std::memory_order_relaxed)) {
        add(counter, amount);
    }
}
// Accumulates the scope's duration into a timer (thread-safe).
class Scope {
  public:
    explicit Scope(Timer timer)
        : timer_(timer), on_(active.load(std::memory_order_relaxed)) {
        if (on_) {
            begin_ = Clock::now();
        }
    }
    ~Scope() {
        if (on_) {
            add(timer_, Clock::now() - begin_);
        }
    }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;

  private:
    Timer timer_;
    bool on_;
    Clock::time_point begin_;
};
// One line per metric on out; launcher_ms is the launcher's elapsed time.
void report(std::ostream &out, double launcher_ms);
} // namespace metrics

struct Log {
    bool verbose = false, timings = false;
    Clock::time_point start = Clock::now();
    std::vector<std::pair<std::string, double>> stages;

    void message(std::string_view text) const;
    void timing(std::string label, Clock::time_point begin);
    void report() const;
};

struct FileRecord {
    std::string path;
    FileStat stat;
    std::string link;
    Digest digest{};

    bool operator==(const FileRecord &) const = default;
};

struct DirRecord {
    std::string path;
    FileStat stat;
    std::string link;

    bool operator==(const DirRecord &) const = default;
};

// What an include lookup finds at one candidate path (stat(), following
// symlinks): only a change of state can change what the lookup resolves
// to; the content of a found file is a FileRecord of its own when used.
enum class PathState : std::uint8_t { Absent, File, Directory };

struct ProbeRecord {
    std::string path;
    PathState state = PathState::Absent;

    bool operator==(const ProbeRecord &) const = default;
};

PathState path_state(const std::string &path);

// The timestamp cutoff for a build step, established before reading its
// inputs. Linux can stamp local files with coarse or fine realtime. A stamp
// at or after the cutoff may reflect a change while the step read its inputs,
// so the step's result is not reused. This assumes a common clock and a
// filesystem that preserves the kernel timestamp precision.
struct InputWindow {
    std::int64_t sec = 0;
    std::uint32_t nsec = 0;
    // Bounds on realtime minus monotonic, bracketed by two clock reads.
    std::optional<std::pair<std::int64_t, std::int64_t>> wall_offset;
    bool clock_ok = true;

    static InputWindow open();
    bool clock_stable() const;
    bool touched(const FileStat &stat) const;
};

// Observations of files (content digests) and directories (search
// namespaces) whose stability makes a cached artifact reusable.
class Manifest {
  public:
    Strings extra;

    const std::vector<FileRecord> &files() const { return files_; }
    const std::vector<DirRecord> &dirs() const { return dirs_; }
    const std::vector<ProbeRecord> &probes() const { return probes_; }
    bool contains_file(const std::string &path) const;
    // First record for path, or nullptr.
    const FileRecord *find_file(const std::string &path) const;

    std::string serialize() const;
    static Manifest parse(std::string_view data);

    // Checks every recorded observation. A file whose metadata changed but
    // whose content digest did not is refreshed in place (refreshed = true).
    // Large manifests are checked on policy.max_workers threads.
    bool valid(std::string &reason, bool &refreshed,
               const ExecutionPolicy &policy = {});

    // Records a regular file. Its content is read once: hashed, optionally
    // returned through contents, and checked for modification during the
    // read. A record in known with identical metadata supplies the digest
    // without rereading (only when contents is not requested).
    void add_file(const fs::path &path, std::string *contents = nullptr,
                  const Manifest *known = nullptr);
    // Keeps an existing observation (e.g. the one used to build a PCH).
    // Identical records are stored once; differing records for the same
    // path are all kept, and all must hold.
    void add_record(const FileRecord &record);
    void add_record(const DirRecord &record);
    // Records one directory without traversing it.
    void add_directory(const fs::path &path);
    // Records every directory below roots (bounded), excluding a subtree.
    // The fallback of IncludeLookups for lookups it cannot enumerate.
    void add_directories(const Strings &roots, const fs::path &excluded);
    // Records the state of one include lookup candidate (once per path).
    void add_probe(const ProbeRecord &record);

    void clear_files();
    void clear_dirs();

    // The first observation outside excluded stamped inside window, or
    // empty. recorded: the metadata captured when the observation was made
    // (made after the step ended). Otherwise each file is examined again
    // now, and a change since the observation counts as well.
    std::string changed_in(const InputWindow &window, const fs::path &excluded,
                           bool recorded) const;

  private:
    std::vector<FileRecord> files_;
    std::vector<DirRecord> dirs_;
    std::vector<ProbeRecord> probes_;
    std::unordered_set<std::string> probe_paths_;
    // Path -> index of the first record for it.
    std::unordered_map<std::string, std::size_t> file_index_;
    std::unordered_set<std::string> dir_paths_;
    // False after parse(): built on the first directory addition.
    bool dirs_indexed_ = true;

    void index_dirs();
};

Strings dependencies(std::string_view contents);

// The include lookups one compilation could have made, observed path by
// path instead of by traversing the search directories: the cost follows
// the files the compilation read, not the size of the trees it searched.
//
// Every #include, #include_next, #import, #embed, __has_include,
// __has_include_next and __has_embed spelled in a file the compilation read
// (active or not: a superset) is resolved along the search directories as
// the compiler would, recording the state of each candidate up to the first
// file found (all of them for the *_next forms, whose start is not known).
// A header that appears later in an earlier candidate, or a found one that
// disappears, then changes the state of a recorded candidate.
//
// Lookups the text does not spell (computed includes, implicit
// preincludes such as stdc-predef.h, -include) are bounded by the files
// they found: each dependency no literal lookup explains is given the
// candidates of every spelling it has below a search directory. Only a
// query whose spelling cannot be determined (__has_include(MACRO) without
// a literal definition) falls back to Manifest::add_directories.
class IncludeLookups {
  public:
    // search: the compiler's directories in search order, then any other
    // root its options name (duplicates and nonexistent ones included: a
    // nonexistent directory is recorded absent). excluded: build outputs.
    // gcc: GCC also probes "<candidate>.gch" for the includes of the
    // primary source and implicitly preincludes stdc-predef.h.
    // The state of each search directory is taken here: construct before
    // the compilation.
    IncludeLookups(const Strings &search, fs::path excluded, bool gcc);

    // Files included by options (-include, -imacros) among flags.
    void add_forced(const Strings &flags);

    // Records the state of every search directory: called before the
    // compilation, so that one created meanwhile is noticed later.
    void observe_search(Manifest &manifest) const;
    // The primary source (its directory is the first one searched by its
    // quoted includes).
    void add_source(const fs::path &path, std::string_view contents);
    // A file the compilation read, as its dependency file names it.
    void add_file(const fs::path &path, std::string_view contents);

    // Records every candidate into manifest. Throws Error when a found
    // candidate changed after window opened (the compilation may have seen
    // either state) or when the lookups exceed their bound.
    void record(Manifest &manifest, const InputWindow &window);

    std::size_t probes() const { return probes_; }
    // Why the traversal fallback was used (empty: it was not).
    const std::string &fallback() const { return fallback_; }

  private:
    struct File {
        std::string path, text;
        bool primary = false;
    };

    Strings search_;
    std::vector<PathState> search_states_;
    fs::path excluded_;
    bool gcc_;
    Strings forced_; // header names with their delimiters
    std::vector<File> files_;
    std::string fallback_;
    std::size_t probes_ = 0;
};

// Preprocessing whose result is not determined by the files a compilation
// read (and its depfile reports): clock macros anywhere; outside system
// headers, include/embed queries (negative answers are not recorded) and
// token pasting that could form either. Pasting counts only when some
// non-system file of the same compilation spells an identifier that is a
// proper prefix of such a name ("__DA", "__has_"): a pasted identifier
// starts with its leftmost operand, an identifier spelled in some file.
class PreprocessingHazards {
  public:
    // One file read by the compilation (path for the reason only).
    void add(std::string_view contents, bool system, std::string_view path);
    bool found() const { return !reason_.empty(); }
    const std::string &reason() const { return reason_; }

  private:
    std::string reason_, pasting_, prefix_;
};
// One file considered alone.
bool volatile_source(std::string_view contents, bool system);

struct Cache {
    fs::path root;

    explicit Cache();
    explicit Cache(const fs::path &directory);
    fs::path lock_path(std::string_view key) const;
    void stats() const;
    // A full collection: every entry is enumerated and the oldest are
    // evicted until the cache fits the limit (all: everything unused).
    void clean(std::uint64_t limit, bool all, Log &log) const;
    // The collection after a build, amortized: this process's publications
    // are added to the bytes published since the last full collection,
    // which runs only when they reach limit / kCollectionShare, when it is
    // older than kCollectionInterval, or when that state is missing or
    // invalid. The cache can exceed its limit by that share (and one
    // build's output) for at most that interval.
    void collect(std::uint64_t limit, Log &log) const;
    static constexpr std::uint64_t kCollectionShare = 16;
    static constexpr std::chrono::seconds kCollectionInterval{24 * 60 * 60};
};

// Records bytes this process published into the user's cache (binaries,
// PCHs, global store artifacts): what Cache::collect() is amortized against.
void note_publication(std::uint64_t bytes);

// What a toolchain was observed to support. Capabilities are established by
// feature probes, not inferred from version numbers; Unknown means the probe
// has not run (optional features are only probed when needed).
enum class Capability : std::uint8_t { Unknown, Available, Unavailable };

struct CompilerCapabilities {
    Capability pch = Capability::Unknown;
    Capability compiler_depfiles = Capability::Unknown;
    Capability linker_depfiles = Capability::Unknown;

    Capability dependency_scanning = Capability::Unknown;
    Capability p1689 = Capability::Unknown;
    Capability missing_header_scanning = Capability::Unknown;

    Capability named_modules = Capability::Unknown;
    Capability module_partitions = Capability::Unknown;
    Capability header_units = Capability::Unknown;
    Capability std_module = Capability::Unknown;
    Capability std_compat_module = Capability::Unknown;

    Capability module_mapper = Capability::Unknown;
    Capability reduced_bmi = Capability::Unknown;
    Capability compile_std_module = Capability::Unknown;
    Capability pch_with_modules = Capability::Unknown;
    // Clang: -fpch-validate-input-files-content (an mtime difference is
    // resolved by comparing the input's content).
    Capability pch_content_validation = Capability::Unknown;

    // Native module lookup (probed with a real interface and importer):
    // Clang -fprebuilt-module-path=DIR finds DIR/<name>.pcm by itself;
    // -fmodule-file=<name>=<path> maps one module explicitly. GCC's module
    // mapper is module_mapper above.
    Capability prebuilt_module_paths = Capability::Unknown;
    Capability explicit_module_mapping = Capability::Unknown;
    // Clang's experimental -fmodules-driver (the driver scans and builds
    // modules itself): reported, never used (see docs/modules.md).
    Capability modules_driver = Capability::Unknown;
    // -print-library-module-manifest-path names an installed manifest.
    Capability std_library_manifest = Capability::Unknown;

    bool operator==(const CompilerCapabilities &) const = default;

    // One byte per capability, in declaration order. Unknown trailing
    // fields decode as Unknown, so capabilities can be appended.
    std::string encode() const;
    static CompilerCapabilities decode(std::string_view data);
};

struct Compiler {
    Strings command, compile_flags;
    std::string family, identity;
    Manifest toolchain;
    Strings include_roots, library_roots;
    // Manifest query result from the selected driver and compile flags.
    // Clang can report "<NOT PRESENT>"; GCC's unresolved basename is omitted.
    std::string std_module_manifest;
    fs::path gcc_installation, runtime_library;
    std::string standard_library;
    CompilerCapabilities capabilities;
    bool cacheable = true;
    std::string bypass_reason;

    bool link_dependencies() const {
        return capabilities.linker_depfiles == Capability::Available;
    }
    // Disables persistent reuse, keeping the first reason.
    void bypass(const std::string &reason);
};

// Identifies the toolchain selected by the options (cached per user in the
// global store): executable closure, target, predefined macros, search
// paths and capabilities. Independent probes run concurrently within
// policy.max_subprocesses; toolchain files are hashed on policy.max_workers.
Compiler discover(const Options &options, Cache &cache, Log &log,
                  const ExecutionPolicy &policy = {});
std::string environment_identity();
bool gcc_selection_flag(std::string_view flag);
bool compiler_flag_has_operand(std::string_view flag);
Strings extract_gcc_selection(Strings &flags);
void classify_flags(Compiler &compiler, const Options &options);
bool system_header(const Compiler &compiler, const fs::path &path);
// Link flags that find the selected private C++ runtime under the loader's
// normal search rules.
Strings runtime_library_flags(const Compiler &compiler);
// Discovers the files a compilation and a link read. This implementation
// costs no extra process: the compiler and the linker write dependency files
// while they run (-MD, --dependency-file). A scanning step that must run
// before compilation (P1689 / clang-scan-deps, to order module builds) is a
// separate implementation of the same role; nothing requires one today.
struct DependencyScanner {
    // Arguments that make the compilation write its dependencies.
    static Strings compile_arguments(const fs::path &depfile,
                                     std::string_view target);
    // Arguments that make the link write its dependencies (GNU ld, lld).
    static Strings link_arguments(const fs::path &depfile);
    // The dependencies recorded in a depfile written by either.
    static Strings read(const fs::path &depfile);
};

// One compiler command, assembled from its parts in a fixed order:
// driver, compilation flags, inputs, dependency reporting, link flags,
// output.
struct CompilerInvocation {
    Strings driver;
    Strings flags;
    Strings inputs;
    Strings dependencies;
    Strings link;
    fs::path output;

    Strings arguments() const;
};

// Every kind of artifact the launcher builds or will build. Only
// PrecompiledHeader and Executable are produced today; the others fix their
// storage location and identity rules ahead of object/module builds.
enum class ArtifactKind : std::uint8_t {
    PrecompiledHeader,
    ModuleInterface,
    HeaderUnit,
    ObjectFile,
    Executable,
    DependencyManifest,
    DependencyScan,
    PackageResolution,
    // Module provider indexes: one directory's manifests, the pkg-config
    // files declaring modules, one .pc file's module variables.
    ModuleIndex,
};

std::string_view artifact_kind_name(ArtifactKind kind);

// How a stored artifact is revalidated before reuse.
enum class ValidationPolicy : std::uint8_t {
    Direct,   // recorded file inputs (content-addressed key)
    External, // plus search-directory observations
};

// One build product: what it is, what produced it, what it depends on and
// where it was published. Required artifacts are identities of other
// artifacts it consumes (e.g. module interfaces); no scheduler uses them yet.
struct Artifact {
    ArtifactKind kind = ArtifactKind::ObjectFile;
    std::string identity;
    std::string toolchain;
    Strings flags;
    Manifest inputs;
    Strings requires_artifacts;
    ValidationPolicy validation = ValidationPolicy::Direct;
    // Publication: the stored file, set by ArtifactStore.
    fs::path path;

    std::string serialize() const;
    static Artifact parse(std::string_view data);
};

// Identity of an artifact: changes whenever anything that can change its
// bytes or meaning changes. input_key summarizes the inputs' contents.
std::string artifact_identity(ArtifactKind kind, std::string_view toolchain,
                              const Strings &flags, std::string_view input_key,
                              const Strings &requires_artifacts = {});

// A published artifact held for use, e.g. a module interface while its
// importers compile. Removal (eviction, "cache clean", a workspace store's
// deletion) skips a leased artifact. Publication of the same identity is
// not excluded, but each generation is a file of its own named by its
// contents: the leased one stays as it was until the lease ends.
struct ArtifactLease {
    Artifact artifact;
    std::unique_ptr<Lock> store, entry; // shared, until destruction
};

// One stored artifact, as listed for eviction.
struct StoredArtifact {
    fs::path metadata, path;
    std::string lock_name; // entry name: "<kind>-<identity>"
    FileStat metadata_stat;
    std::uint64_t size = 0;
    fs::file_time_type time;
};

// A directory of published artifacts: the global cache, or a workspace's
// ".cxxexecute/" store. A workspace store is created on first use only;
// scripts that never publish there leave nothing beside their sources.
class ArtifactStore {
  public:
    static constexpr std::string_view workspace_directory = ".cxxexecute";

    // The global cache root, already created and checked by Cache.
    static ArtifactStore global(const Cache &cache);
    // <workspace>/.cxxexecute; the filesystem is not touched.
    static ArtifactStore workspace(const fs::path &workspace_root);

    const fs::path &root() const { return root_; }
    bool exists() const;
    // Creates the store if needed and checks it is a private directory of
    // this user (not a symlink). Idempotent and safe against races.
    void ensure();
    Lock lock_store(bool create = false) const;

    // The artifact's location without a generation: its directory, and the
    // path artifacts had before generations (still accepted).
    fs::path path_of(const Artifact &artifact) const;
    fs::path lock_path(const Artifact &artifact) const;

    // Writes the artifact through produce(temporary) and publishes it with
    // an atomic rename, followed by its metadata; the caller holds no lock.
    // The result leases the published artifact (ignored: released).
    ArtifactLease publish(Artifact &artifact,
                          const std::function<void(const fs::path &)> &produce);
    // The stored artifact if its file and recorded inputs are still valid
    // and it was validated at least as strictly as required: one recorded
    // without lookup evidence (Direct) never serves an External request.
    std::optional<Artifact>
    lookup(ArtifactKind kind, const std::string &toolchain,
           const std::string &identity, const ExecutionPolicy &policy = {},
           ValidationPolicy required = ValidationPolicy::Direct) const;
    // lookup(), leased before validation: once returned, the artifact
    // stays until the lease ends. Never creates the store.
    std::optional<ArtifactLease>
    acquire(ArtifactKind kind, const std::string &toolchain,
            const std::string &identity, const ExecutionPolicy &policy = {},
            ValidationPolicy required = ValidationPolicy::Direct) const;
    // Every published artifact, for eviction.
    std::vector<StoredArtifact> stored() const;
    // Removes one, unless it is being published or leased.
    bool evict(const StoredArtifact &entry) const;
    // Removes temporaries abandoned by interrupted publications.
    void collect_temporaries() const;
    // Removes every stored artifact of one kind (not locked by a writer).
    void remove_kind(ArtifactKind kind) const;
    // Removes a workspace store entirely, only if it is a store.
    void remove() const;

  private:
    fs::path root_;
    bool global_ = false;
    void initialize() const;

    fs::path metadata_path(ArtifactKind kind, const std::string &toolchain,
                           const std::string &identity) const;
    // Where one generation (contents) of an artifact is published.
    fs::path generation_path(const Artifact &artifact,
                             const Digest &digest) const;
    // Whether the artifact's path is one of its generations in this store.
    bool owns(const Artifact &artifact) const;
    // The generation a superseded marker names, if it is one of this store.
    std::optional<fs::path> superseded_path(const fs::path &marker,
                                            const std::string &name) const;
};

// The workspace root: the explicit override, otherwise the script's
// directory. Never searched upwards.
fs::path workspace_root(const Options &options);

struct Pch {
    fs::path header, artifact;
    std::string identity;
    Manifest manifest;
    Strings use_flags;
    std::unique_ptr<Lock> lease;
    bool compiled = false;
};

Strings consuming_flags(const Compiler &compiler, const Pch &pch);
Pch prepare_pch(const Options &options, Compiler &compiler, Cache &cache,
                Log &log, const fs::path &scratch, bool force = false);

int run(int argc, char **argv);
} // namespace cxx
