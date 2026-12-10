# Build architecture and diagnostics

The launcher invokes an installed GCC or Clang and replaces its own
process with the native executable. Ordinary single-file builds collect
dependencies from the compiler's depfile. Enabling policies adds scanner,
package, object, and module tasks as needed. A direct hit can execute from
the binary receipt without constructing a plan or consulting the store.

## Build policies

| Policy | CLI | Configuration | Effect |
|---|---|---|---|
| Dependency tracking | `--[no-]dependency-tracking`, `--dependency-tracking=auto` | `dependency_tracking = true`, `false`, or `"auto"` | Scan before compilation. The default `auto` scans when modules or auto-link need it |
| Auto-link | `--[no-]auto-link`, `--auto-link=auto` | `auto_link = true`, `false`, or `"auto"` | Resolve packages from headers. The default `auto` enables it after a relevant build failure |
| Module lookup | `--module-path DIR`, `--no-default-module-paths` | `module_paths = ["dir"]`, `default_module_paths = false` | Choose where imports are resolved. Also reads `CXX_MODULE_PATH` |
| Modules | `--[no-]modules`, `--modules=auto` | `modules = true`, `false`, or `"auto"` | Build named modules. The default `auto` selects the module path when needed |
| Packages | `--package=MODULE` | `packages = ["MODULE"]` | Add explicit pkg-config flags, even without a scan |
| Static package metadata | `--static` | — | Include `Requires.private` and `Libs.private` |
| Extra units | `--source=FILE` | `sources = ["a.cpp"]` (script layer) | Add translation units |
| Artifact store | `--artifacts=global` or `workspace` | `artifacts = "workspace"` | Keep managed objects and BMIs in the user cache or workspace |
| Compilation database | `--[no-]compile-commands` | `compile_commands = true` | Maintain `.cxxexecute/compile_commands.json` |
| Parallelism | `--jobs=N` or `auto` | `jobs = 4` | Set the number of parallel build jobs |

Modules and auto-link require dependency tracking. PCH cannot be combined
with module builds or additional translation units. `--static` requires
packages or auto-link. A script cannot list itself in `sources`, and
`sources` belongs in script configuration. Invalid combinations report
their origin and exit with status 2.

`--verbose` prints the `BuildPlan` with tasks, dependencies, artifacts,
and flags. A single-unit path can use `CompileAndLink` alone or after
`PreparePCH`, `Scan`, and `Resolve`. A multi-unit build schedules
`CompileObject` and `Link`; module builds add `BuildModule` in graph
order. Ready tasks can proceed in parallel. An edit usually regenerates
the affected unit and relinks with the cached objects. Object keys include
effective flags, source content, toolchain, ABI, standard library, and
transitive BMI digests. Validation uses each object's depfile manifest.

## Dependency scanning

```sh
cxx_execute scan hello.cpp
cxx_execute scan --format=json --backend=auto hello.cpp
cxx_execute scan --resolve --package=zlib hello.cpp
cxx_execute packages find curl/curl.h
cxx_execute packages resolve libcurl
cxx_execute packages refresh
```

`scan` and `packages` inspect dependencies without compiling or running the
program. Use `cxx_execute -- scan` to run a script named `scan`.
`--format`, `--backend`, `--resolve`, and `--no-scan-cache` control
inspection, while `--package` and `--static` also apply to regular
execution. Inspection returns 0 on success, 1 for dependency or graph
problems, and 2 for usage errors.

A unit's `DependencyScanResult` records files, roles, compiler-observed or
launcher-inferred evidence, provided and required modules, missing includes,
and a status of `complete`, `partial`, `inconclusive`, `unsupported`,
or `invalid`. Roles distinguish sources, project and system headers,
toolchain resources, `-include`, `-imacros`, and PCH. A depfile gives the
transitive set of files and does not provide individual include edges.

| Backend | Mechanism |
|---|---|
| `legacy` | Real preprocessor with `-M -MG`. If `-MG` reports missing includes, the result is partial |
| `gcc` | GCC 14 or later, with `-fmodules-ts -fdeps-format=p1689r5` and a depfile in the same process |
| `clang` | Version-matched `clang-scan-deps -format=p1689` with a depfile. A single compile database can batch multiple units |

The launcher searches next to the Clang driver, then for
`clang-scan-deps-<major>` and `clang-scan-deps` on `PATH`. It caches the
version-matched selection by toolchain identity
(`metadata/compiler-scanner-*`) and rechecks searched directories and the
scanner. A relative `PATH` entry prevents reuse of the selection across
working directories. `CXX_EXECUTE_CLANG_BATCH=0` scans one unit per process.

`auto` starts with the legacy backend for units without lexical module
directives. The detector joins continued lines, ignores comments, string
and character literals, and preprocessor lines, and recognizes a leading
optional `export` and a `module` or `import` directive. It does not
evaluate preprocessor conditions. If an included header introduces a module
directive, the automatic scan switches to the module backend. Explicit
`legacy` reports an inconclusive scan in that case. If a module scanner
fails, preprocessing can still provide headers with a diagnostic that
module dependencies are unknown.

A graph checks missing or duplicate providers, cycles, cross-module
partition imports, incomplete scans, and mismatched toolchains. Header
include cycles protected by guards do not form module cycles. Scanner
quirks can surface in diagnostics. GCC can treat identical `#pragma once`
headers with matching mtimes as the same file and omit the second in the
depfile. GCC 14's `-fmodules-ts` defines `__cpp_modules` and lacks GCC 15's
`--compile-std-module` and `-fmodules`.

### Scan cache and preprocessing hazards

Only complete results enter the global store. A scan identity includes the
toolchain, requested backend, scanner version, effective flags, PCH,
working directory, relevant environment, and result format. Validation
tracks the headers read and include candidates so a new shadowing header
invalidates a cached scan.

Where possible the source contributes a dependency signature: directive
lines starting with `#` or `%:`, after line splicing, and module/import
lines, including their order and physical line numbers. Editing a function
body can reuse the scan while recompiling the object. Changing or moving
a directive invalidates it. The scanner falls back to the whole source for
`_Pragma`, `__pragma`, or `__COUNTER__` outside literals and comments,
unterminated block comments or raw strings, and continued module or import
lines. It rechecks the signature after scanning and skips publication if
it changed.

Preprocessing hazards include clock macros (`__TIME__`, `__DATE__`,
`__TIMESTAMP__`) anywhere, and `__has_include`, `__has_embed`, `#embed`,
`%:embed`, and `.incbin` in non-system files. Token pasting (`##` or
`%:%:`) is considered when a non-system token could form one of the
hazardous identifiers, such as `__TI` pasted with `ME__`. The GLM
`static_assert` macro's unrelated token pasting is cacheable. The
[input window](cache.md#include-lookups) guards against changes during
scanning.

## Packages and auto-link

Pkg-config or pkgconf reports versions, ordered flags and libraries, and
metadata provenance. `PKG_CONFIG` selects the executable. The launcher
preserves repeated flags and dual-purpose options such as `-pthread`.
Static resolution includes private requirements and libraries.

Reverse lookup maps a header to an installed package's file list and
then to a `.pc` module whose include flags cover it. On Debian, Ubuntu,
and Mint it reads dpkg lists under `DPKG_ADMINDIR` when set. A header on
the default include path can map to the owning package's sole module.
Results are `reliable`, `ambiguous` (select with `--package`), or
`inconclusive` (possibly a suggested include flag with no inferred link
flags). RPM and Pacman backends declare themselves unavailable.
`scan --resolve` repeats a missing-header scan with newly resolved flags
until no progress, a repeated missing set, or four rounds.

Package resolution is cached and invalidated by changed `.pc` files,
search directories, dpkg database, and owning package lists.
`packages refresh` discards cached resolutions. Reverse lookups can
use an incremental SQLite index under `<cache>/packages/`, loaded with
`dlopen("libsqlite3.so.0")`. The index tracks paths under `include/`
and checks dpkg's `info/` directory and `status` file before rereading
changed lists. Without SQLite, or with `CXX_EXECUTE_DPKG_INDEX=0`, it
reads the lists directly.

Auto-link considers includes written by project units and headers that
the compiler found or reported missing. It skips standard-library headers
and headers within the units' own directories. Only reliable reverse
lookups contribute flags. For instance, `sqlite3.h` may be on a default
include path but still need `-lsqlite3`. Changed compilation flags can
trigger rescans, up to three rounds, and linker depfiles confirm the
resolved `-l` entries when available. The launcher does not install
packages during discovery.

## Named modules and incremental builds

In automatic mode, module syntax in the script or additional units selects
the module path. If a traditional compilation fails without prior lexical
evidence, the launcher can scan included headers and retry when it finds an
import. `modules = true` chooses the module path up front.
`--no-modules` or disabled dependency tracking opts out.

GCC 14 and Clang with a matching scanner support named interfaces,
interface and internal partitions, implementation units, and chains of
imports. Header units are unsupported. Clang can build reduced BMIs
when its probe accepts `-fmodules-reduced-bmi`. Clang's `import std`
and `std.compat` use the selected libc++ manifest, queried through
`-print-library-module-manifest-path`. The manifest and sources must
belong to the user or root and pass the toolchain permissions checks.
The manifest is part of the compiler identity. If absent, the launcher
observes the library directories so a later installation triggers a new
probe. The launcher preserves the requested compiler and library ABI and
uses error-path probes to suggest a compatible Clang/libc++ setup if
`std` cannot be found.

Managed GCC builds receive a `-fmodule-mapper`. Clang receives explicit
`-fmodule-file=name=path` mappings for the transitive closure. To make
GCC's CMI output reproducible, the interface build uses
`SOURCE_DATE_EPOCH=0`. Units with clock macros are rebuilt without it.
In GCC 14, editing a non-inline function body can leave an identical CMI,
allowing importer reuse. Clang 23 includes input content hashes in the
BMI, so interface edits can rebuild importers. Move definitions into
implementation units (`module m;`) to isolate implementation edits.

See [module discovery](module-discovery.md) for the lookup order, installed
providers, and metadata contracts.

## Compilation database

With `compile_commands = true`, the workspace writes
`.cxxexecute/compile_commands.json` when content changes. It merges the
most recent commands for each script from `.cxxexecute/scripts/<key>.commands`.
The database references original source paths and persistent mapper files
for GCC modules. A direct hit leaves it alone. If the database or the
script's record is deleted, a build recreates it.

Use `clangd --compile-commands-dir=.cxxexecute` or configure
`CompileFlags: {CompilationDatabase: .cxxexecute}` in `.clangd`. Clangd
reads the original script and may flag the shebang even though the launcher
removes it from the compiler's temporary copy.

## Timings, profiling, and tests

`--verbose` reports cache hits, misses, and bypass reasons. `--timings`
writes launcher phases to stderr, including configuration, compiler
identification, lookup, PCH, compile and link, and publication. It measures
up to exec, and the displayed phases do not exhaust all coordination costs.
Scan timings separate stored-result lookup from scanner execution and
recording, followed by module graph processing and planning.

`--metrics` adds cumulative subprocess and scanner time, launcher time
excluding child waits, bytes and files hashed, include probes and fallback
directory enumeration, cache entries inspected during cleanup, manifest
operations, P1689 and depfile parsing, and artifact reuse/publication.
Counters aggregate across threads. When disabled, measurement points only
read the atomic enable flag.

`--time-trace` profiles the units actually compiled. Add `--rebuild` to
profile all units. Clang writes `-ftime-trace` files under
`~/.cache/cxx_execute/profiles/<script>/` for Perfetto or Chrome tracing.
The next profile for a unit replaces the previous one. `cache clean`
removes them. GCC writes `-ftime-report` to stderr. Requesting a profile
leaves cache keys unchanged.

CTest runs each suite in its own temporary working directory, with a private
`TMPDIR` and XDG cache, configuration, and module registry. It removes that
workspace when the suite finishes. Use `ctest -j` to run suites concurrently.
For manual invocations from the repository root with `build/` on `PATH`:

```sh
ctest --test-dir build --output-on-failure
./tests/integration.cpp build/cxx_execute
./benchmarks/profile_cache.cpp build/cxx_execute --samples 30 \
  --output /tmp/cxx-profile-direct
```

The profile needs `strace` and `gzip`. Run it in an environment with
`ptrace`, such as NativeLab. The integration test reports a skip when
tracing is unavailable. Set `CXX_EXECUTE_REQUIRE_SCANNERS=1` to make
missing GCC 14 or compatible Clang scanners fail the suite, as in CI.

- General integration covers source semantics, precompiled headers, argument
  and stream handling, cache invalidation, parallel activity, path handling,
  and damaged artifacts. Configuration integration exercises precedence,
  round trips, administrative updates, concurrent saves, and publication
  safety without running build tools.
- Scanner and build integration cover real compiler backends, input changes
  during builds, deterministic local pkg-config and dpkg fixtures, system
  packages, multi-unit reuse, modules, compilation databases, and direct
  hits. Set `GLM_INCLUDE_DIR` to a directory containing `glm/glm.hpp` to
  exercise source-tree and private header-only package lookup.
- Module discovery tests cover search order and shadowing, manifest lookup,
  package relocation, indexes, ambiguity, cycles, prebuilt BMI compatibility,
  concurrent runs, and cross-script reuse.
- Optional real-library tests cover CppRequests, cpp-httplib, dotenv-cpp,
  libc++ modules, and auto-linking installed libraries. Build external
  prefixes with `tools/real_library_prefixes.sh`. The suite reports
  missing inputs as skips. The optional generator cases are listed in the
  [generation guide](module-generation.md).

To configure a different launcher compiler, use a separate build directory
with `-DCMAKE_CXX_COMPILER=g++` or `clang++`. Use
`-DENABLE_TESTS=OFF` to omit tests and `-DENABLE_SANITIZERS=ON` for
instrumentation. The launcher build requires no downloads or external
cryptography library. Its SHA-256 implementation selects SHA-NI at runtime
with a portable fallback. Tests and benchmarks use the vendored
[PicoSHA2](../third_party/picosha2/LICENSE), which retains its own license.
A few optional tests and the AST/PCH benchmark use Python.

See [validation history](../tests/validation.json), [CI workflows](https://github.com/Fabio3rs/cxx_execute/actions),
and [benchmarks](../benchmarks/RESULTS.md).

## Source layout

| Area | Files under `src/` |
|---|---|
| CLI, configuration, orchestration | `config.cpp`, `config_ops.cpp`, `runner.cpp` |
| Toolchain and subprocesses | `toolchain.cpp`, `flags.cpp`, `process.cpp` |
| PCH, artifact store, manifest and include validation | `pch.cpp`, `cache.cpp`, `artifact_store.cpp`, `dependency.cpp`, `lookup.cpp` |
| Scanning, packages, and graph | `scan.cpp`, `graph.cpp`, `packages.cpp`, `dpkg_index.cpp` |
| Incremental builds and modules | `build.cpp`, `module_resolver.cpp`, `module_manifest.cpp`, `modules_cli.cpp` |
| Facade generation | `clang_ast.cpp`, `ast_prefix.cpp`, `project_inspect.cpp`, `module_facade.cpp`, `make_module.cpp` |
