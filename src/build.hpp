#pragma once
// Planning and execution of a script's build (GOAL 3): the stages a run
// goes through, and the builder for programs of several translation units
// or named modules. A script of one unit without modules keeps the
// traditional single compile-and-link invocation (runner.cpp).
#include "modules.hpp"
#include "scan.hpp"
#include <optional>
#include <stop_token>

namespace cxx {

enum class TaskKind : std::uint8_t {
    Scan,
    Resolve,
    PreparePch,
    CompileAndLink,
    BuildModule,   // a unit that provides a module: interface and object
    CompileObject, // a unit that provides none
    Link,
    Execute,
};

std::string_view task_name(TaskKind kind);

struct PlannedTask {
    TaskKind kind = TaskKind::Execute;
    std::string subject;            // unit, module or package names
    std::vector<std::size_t> after; // tasks it waits for (indices)
};

// What a run does, decided before anything is built: the tasks in an order
// compatible with their dependencies, the artifacts they produce and the
// flags every compilation uses (after package resolution).
struct BuildPlan {
    std::vector<PlannedTask> tasks;
    Strings artifacts;
    Strings effective_flags;

    std::size_t add(TaskKind kind, std::string subject,
                    std::vector<std::size_t> after = {});
    // "Scan -> Resolve -> CompileAndLink -> Execute" and one line per task.
    std::string describe() const;
};

// One translation unit of the program.
struct BuildUnit {
    fs::path source;     // the original file
    std::string display; // the name diagnostics use (#line)
    std::string text;    // contents as read
    FileStat stamp;      // metadata when read
    bool main = false;
    bool from_stdin() const { return main && display == "-"; }
    const std::string *stdin_text() const {
        return from_stdin() ? &text : nullptr;
    }
    bool std_module = false;
    bool generated_std = false; // Clang libstdc++ header-unit provider
    // Where the unit came from: given (script, sources), or found as the
    // provider of an imported module.
    ProviderOrigin origin = ProviderOrigin::Unit;
    std::string where; // how it was found (diagnostics)
    // An installed module unit (package, toolchain, standard library):
    // compiled with the toolchain's base flags (no script directory, no
    // other package's include directories or macros) plus extra_flags,
    // so every script with the same base flags shares its artifacts.
    bool external = false;
    Strings extra_flags;    // std modules: their include directories...
    Strings packages;       // pkg-config packages the unit's module needs
    Strings manifest_flags; // external: the manifest's own (-I, -D)
    std::string expected;   // the module it was found to provide
    std::optional<DependencyScanResult> scan;
    Strings provides, imports; // module names ("m", "m:part")
};

// A module provided by a precompiled interface the compiler finds by
// itself in a forwarded directory (Clang: -fprebuilt-module-path; GCC: a
// mapper line), when no interface source provides it.
struct PrebuiltModule {
    std::string name;
    fs::path bmi;
    fs::path directory; // forwarded to the compiler
    FileRecord record;  // the interface as validated
    std::string bmi_digest;
};

// A compiler or linker failure, with its diagnostics (not shown yet).
struct BuildFailure : Error {
    std::string output;
    BuildFailure(const std::string &message, int status, std::string text)
        : Error(message, status), output(std::move(text)) {}
};

// Runs work(i, stop) for every task once the tasks in after[i] have finished,
// at most limit at a time (threads exist only during the call). After a failure
// no other task starts; the exception of the lowest failed index is rethrown.
// after must be acyclic.
void run_graph(const std::vector<std::vector<std::size_t>> &after,
               unsigned limit,
               const std::function<void(std::size_t, std::stop_token)> &work);

// The module units of the standard library the compile flags select
// (Clang: the manifest -print-library-module-manifest-path names, e.g.
// libc++.modules.json). Empty when there are none, with the reason in why.
// Runs no process: the manifest was found with the toolchain.
std::vector<BuildUnit> standard_library_modules(const Compiler &compiler,
                                                std::string &why);
// After standard_library_modules() found none: what would provide them,
// as a configuration to choose (never applied by itself: another standard
// library or compiler can change the program's ABI). Probes the selected
// Clang with libc++, then the Clangs on PATH; empty when none would.
std::string standard_library_suggestion(const Compiler &compiler);

// --time-trace: the compiler's own profile of compiling one unit. Clang:
// -ftime-trace, a Chrome trace kept in <cache>/profiles/<script>/ (replaced
// by the next profile of that unit, removed by cache clean); GCC:
// -ftime-report, on stderr. Not part of any artifact's identity: profiling
// does not change what is compiled.
Strings time_trace_arguments(const Compiler &compiler, const Cache &cache,
                             const fs::path &script, const fs::path &source,
                             Log &log);

// One entry of compile_commands.json.
struct CompileCommand {
    std::string directory, file;
    Strings arguments;
    // GCC's module mapper ("name path" lines naming stored interfaces): the
    // database gets a persistent copy in place of the build's temporary.
    std::string module_map;
};

// The script's own record of its commands: scripts/<key>.commands in the
// workspace store (its last configuration).
fs::path compile_commands_record(const ArtifactStore &store,
                                 const fs::path &script);
// Whether the script's record and the database exist (a cached binary
// still produces a database that was removed).
bool compile_commands_present(const ArtifactStore &store,
                              const fs::path &script);
// Replaces the script's record, then rewrites <store>/compile_commands.json
// from every script's record when it changes: running one script keeps the
// others' entries. Records of scripts that no longer exist are dropped.
void write_compile_commands(ArtifactStore &store, const fs::path &script,
                            const std::vector<CompileCommand> &commands,
                            Log &log);

// The program linked from several units, in a temporary directory.
struct LinkedProgram {
    fs::path executable;
    // Every input of every unit and of the link (no artifact of a store).
    Manifest manifest;
    std::vector<CompileCommand> commands;
    Strings libraries; // read by the linker (link depfile)
};

// Builds the units (module providers first, independent units in
// parallel), reusing stored objects and module interfaces whose identity
// and inputs still match, and links them.
class ProgramBuilder {
  public:
    // base: the toolchain without package flags, for external units.
    ProgramBuilder(const Options &options, Compiler &compiler,
                   const Compiler &base, Cache &cache, Log &log,
                   ExecutionPolicy policy, ArtifactStore &store,
                   const fs::path &temp);
    ~ProgramBuilder();

    // units: in an order where every provider precedes its importers.
    // Throws Error with the compiler's status when a step fails.
    LinkedProgram build(const std::vector<BuildUnit> &units, Manifest base,
                        const std::vector<PrebuiltModule> &prebuilt = {});
    // Ends the leases on the artifacts the build used.
    void release() { leases_.clear(); }

  private:
    struct State;
    const Options &options_;
    Compiler &compiler_;
    const Compiler &base_;
    Cache &cache_;
    Log &log_;
    ExecutionPolicy policy_;
    ArtifactStore &store_;
    fs::path temp_;
    std::vector<ArtifactLease> leases_; // held until the program is linked
    std::optional<bool> reduced_bmi_;

    Strings unit_flags(const BuildUnit &unit) const;
    const Compiler &unit_compiler(const BuildUnit &unit) const {
        return unit.external ? base_ : compiler_;
    }
    Strings module_flags(const BuildUnit &unit);
};

} // namespace cxx
