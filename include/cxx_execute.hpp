#pragma once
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
#include <vector>

namespace cxx {
namespace fs = std::filesystem;
using Strings = std::vector<std::string>;
using Clock = std::chrono::steady_clock;

inline constexpr std::string_view format_version = "cxx_execute-cache-1";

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

std::string fingerprint(const fs::path &path);
std::string link_fingerprint(const fs::path &path);

std::string quote_cpp(std::string_view text);
std::string trim(std::string_view text);
Strings split_args(std::string_view text);
void append(Strings &target, const Strings &source);

bool within(const fs::path &child, const fs::path &parent);
fs::path absolute(const fs::path &path);
fs::path xdg(std::string_view variable, std::string_view fallback);
void private_dir(const fs::path &path);
bool safe_file(const fs::path &path);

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

struct Options {
    std::string action = "run", script, compiler, standard = "c++23",
                optimization = "0", pch_header;
    Strings program_args, compiler_args;
    Flags flags;
    bool pch = false, rebuild = false, rebuild_pch = false, verbose = false,
         timings = false;
    bool standard_explicit = false;
    bool validate_external_dependencies = false;
    unsigned jobs = 0; // 0 = automatic
    std::uint64_t cache_limit = 2048ULL * 1024 * 1024;
};

Options options(int argc, char **argv);
std::string help();

struct Log {
    bool verbose = false, timings = false;
    Clock::time_point start = Clock::now();
    std::vector<std::pair<std::string, double>> stages;

    void message(std::string_view text) const;
    void timing(std::string label, Clock::time_point begin);
    void report() const;
};

struct FileRecord {
    std::string path, stat, link, digest;
};

struct Manifest {
    std::vector<FileRecord> files;
    std::vector<std::pair<std::string, std::string>> dirs;
    Strings extra;

    std::string serialize() const;
    static Manifest parse(std::string_view data);
    bool valid(std::string &reason, bool &refreshed);
    void add_file(const fs::path &path);
    void add_directories(const Strings &roots, const fs::path &excluded);
};

Strings dependencies(std::string_view contents);
std::set<std::string> observed_directories(const Manifest &manifest);
bool volatile_source(std::string_view contents, bool system);

struct Cache {
    fs::path root;

    explicit Cache();
    fs::path lock_path(std::string_view key) const;
    void stats() const;
    void clean(std::uint64_t limit, bool all, Log &log) const;
};

struct Compiler {
    Strings command, compile_flags;
    std::string family, identity;
    Manifest toolchain;
    Strings include_roots, library_roots;
    bool cacheable = true, link_dependencies = false;
    std::string bypass_reason;
};

Compiler discover(const Options &options, Cache &cache, Log &log);
std::string environment_identity();
void classify_flags(Compiler &compiler, const Options &options);
bool system_header(const Compiler &compiler, const fs::path &path);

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
