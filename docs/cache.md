# Cache, concurrency, and precompiled headers

## Choose a cache mode

Use `--cache=MODE` or `cache = "MODE"` in
[configuration](configuration.md).

| Mode | Behavior |
|---|---|
| `off` | Compiles every time without publishing an executable |
| `exists` | Runs the last valid executable for this script path and these options without reading the source. On a miss, behaves like `source` |
| `source` (default) | Reuses an executable when script content, options, and tracked project inputs match |
| `strict` | Also validates observed external inputs, including headers, libraries, and the toolchain |

`--rebuild` forces a build. `--rebuild-pch` also regenerates the PCH.
Installed packages and system headers can change without invalidating a
direct hit in `source` or `exists`. The `source` receipt records official
standard-library module sources and the selected manifest and runtime.
With an explicit GCC selector, it also records the toolchain files and
selection directories. The legacy config key
`validate_external_dependencies = true` selects `strict` and `false`
selects `source`. Flags, compiler/PCH selection, the working directory,
and relevant build environment variables affect cache identity. Program
arguments do not. A `strict` build can use strict artifacts produced
earlier. It rebuilds artifacts produced in `source` mode without the
required include observations.

## Storage and validation

Set `cache_dir` in the script directory's `.cxx.conf` to keep cache writes
in a writable workspace:

```toml
cache_dir = ".cxx-cache"
```

The path is the cache root itself. A relative value is resolved from the
configuration file that declares it. For a one-off run, `--cache-dir DIR`
overrides the files and resolves relative to the working directory.
For a sandbox with a private `/tmp`, an absolute path such as
`/tmp/cxx-cache` keeps the cache in that mount. Use a dedicated directory:
the launcher initializes a new or empty root and marks it for future use.
This root also holds temporary files used when `cache = "off"`.

Run `cxx_execute cache stats` or `cxx_execute cache clean` from the project
directory to use its configuration. Put `--script FILE` before `cache` to
include a script-specific configuration, or `--cache-dir DIR` to select a
root directly. `cache clean-workspace` operates on the workspace artifact
store.

The default cache root is `$XDG_CACHE_HOME/cxx_execute` or
`~/.cache/cxx_execute`. Relative XDG values are ignored. The root contains
`pch`, `binaries`, `metadata`, `temporary`, and `locks`. The user must own it, and it must be a real directory (not a symlink). Keep
caches local to a user and machine. Ancestor directories must be owned by
root or the current user. Unsafe ownership or symlinks cause an error.

SHA-256 identities use length-prefixed binary serialization. The direct
executable record associates script content and options with a published
binary. A hit checks the local artifact's integrity, permissions, and
symlink safety and validates the receipt's recorded inputs. It avoids
loading the full dependency manifest or starting the compiler. Older cache entries may need one full lookup to create the new
record.

Full validation records device, inode, size, permissions, nanosecond mtime
and ctime, resolved path, and a digest. It reads changed files and can
refresh their metadata if the digest still matches. This depends on reliable
local filesystem metadata. It cannot protect against tampering by the same
user, restoration that also falsifies ctime and inode, or changes after
the last validation.

Misses and rebuilds collect dependencies through `-MD`, including system
headers. PCH dependencies have a separate manifest that contributes to
executable validity. GNU ld and lld can report static libraries, objects,
and linker scripts in a linker depfile.

### Include lookups

Strict compilation records the state of include candidates to detect newly
created files that would change resolution. This covers `#include`,
`#include_next`, `#embed`, and `__has_include` spellings in files the
compiler actually read, including inactive branches and supported macro
wrappers and header-name macros. Each candidate is recorded as missing,
file, or directory, up to the matching header. A missing path component
covers everything beneath it. The resulting files bound computed includes
and implicit preincludes such as `stdc-predef.h` or `-include`. GCC's
candidate `.gch` files are also observed.

Targeted probes scale with the script's dependencies. Independent scripts
in the same directory can therefore keep separate cache entries. An
unresolvable lookup such as `__has_include(MACRO)` with an opaque header
name falls back to recursive inspection of the search directories, with
a limit of 20,000 entries. Going over that limit disables reuse for the
compilation. Cached dependency scans record include lookups regardless of
executable cache mode.

The launcher uses an input window to reject artifacts whose inputs appear
to have changed while the compiler or scanner read them. It waits for a
coarse realtime sample past its initial fine realtime sample before
reading the inputs. Either mtime or ctime on or after the cutoff can
indicate a change. The launcher compares bracketed realtime and monotonic
samples to detect wall-clock steps and bypasses reuse when the clock check
fails. This assumes that local filesystems preserve kernel timestamp
precision and use the same clock. Timestamps can miss changes on filesystems
that truncate or assign them independently, and opposing clock adjustments
between samples can go undetected. PCH construction uses the same check.

Opaque wrappers, unclassified switches, unsupported linker flags, response
files, plugins, LTO, `--config`, volatile preprocessing, and ambiguous
depfiles can bypass persistent reuse even in `source` mode. Clang
configuration paths are also checked for potentially implicit `.cfg`
files. A path that cannot be inspected causes a bypass. The checks are
conservative and `--verbose` reports the reason. Files read by arbitrary
compiler extensions are outside the validation contract.

## Artifact store and workspace

Each artifact has a kind, toolchain, flags, inputs, required artifact
identities, validation policy, and published path. The SHA-256 identity
combines those build inputs, with paths grouped by toolchain such as
`objects/<toolchain>/<id>.o`. The store has entries for PCHs, module
interfaces, objects, binaries, scans, and package resolutions. Header units
have an artifact kind reserved for them.

A workspace can keep artifacts in `.cxxexecute/`, with directories such as
`objects`, `modules`, `pch`, `deps`, `bin`, `metadata`,
`temporary`, and `locks`, plus a `.gitignore`. It defaults to the script
directory. Select another root with `--workspace DIR` or
`workspace = "dir"` in local or script configuration. The launcher creates
the store when needed and runs the compiler in the original working
directory. Ownership, real-directory, and ancestor checks apply. Store
paths are excluded from include search observations. With managed modules,
the launcher keeps BMIs in its store. Caller-supplied `-fmodule*` flags
disable persistent executable caching and leave the compiler's own
behavior in effect, including a possible `gcm.cache/` in the working
directory.

### Concurrent publishing and cleanup

Per-identity locks allow unrelated builds to proceed concurrently. Artifacts
and manifests are published by atomic rename. Incomplete or modified
entries cause misses. While linking an object, importing a BMI, or loading
a PCH, the process holds shared store and artifact leases. Cleanup takes
nonblocking exclusive locks and skips in-use entries.

A generation's filename includes a digest suffix, such as
`<id>-<digest16>.o`. Republishing an identity leaves an existing consumer's
file available. The preceding generation is removed immediately if unused
or marked with a `metadata/<toolchain>/<kind>-<id>.superseded-<file>` entry
for cleanup when its lease ends.

The runner executes the binary through an open descriptor and closes its
internal descriptors during exec. The program inherits the arguments,
environment, working directory, umask, standard streams, and normal Linux
signal behavior.

Global cleanup is amortized across builds, using publication age and tracking
published bytes in `metadata/collection`. It scans the cache when those
bytes reach one-sixteenth of the limit (128 MiB at the default), when the
last sweep was over 24 hours ago, or when the state is missing or invalid.
The cache can temporarily exceed the limit by that fraction plus a build's
output. Hits trigger no cleanup or recency writes. `--verbose` reports
whether cleanup ran or was deferred.

`cache clean` and `cache clean-workspace DIR` respect active operations.
Workspace cleanup locks the workspace directory outside `.cxxexecute/`
and requires a recognized `.store-version` marker. Opening a recognized
legacy store for a build adds that marker. Cleanup accounts for artifact
files, manifests, and temporaries. A SIGKILL
between creating a temporary directory and its lease can leave an orphan
that needs manual removal while launchers are stopped. Lock files remain
to preserve a single lock instance per key.

## Precompiled headers and source semantics

PCH is off by default. Enable the built-in aggregator with `--pch-default`
or a custom header with `--pch prefix.hpp`. In a configuration file use
`pch = true` and optionally `pch_header`. `--no-pch` overrides a setting
from a file. `--pch-default` also overrides a configured custom header.
`--rebuild-pch` enables and rebuilds the PCH and executable. It conflicts
with `--no-pch`. The launcher supports PCH for single-unit scripts without
modules.

The PCH is a prefix included before the script. Define a macro that must
configure a preincluded header (such as `_GLIBCXX_DEBUG`) through `-D`, or
use `--no-pch`. Compile without PCH to check that your script declares all
its required includes. The built-in prefix includes `<print>` and
`<format>` when available.

GCC uses `.gch` with a sentinel header to prevent silent fallback. Clang
uses `-include-pch`. The launcher independently validates all inputs from
the PCH depfile, system and transitive headers included. It records
metadata, symlink targets, and SHA-256. In strict mode it also tracks include
search changes. The table summarizes observations with GCC 13/14 and Clang
18–23.

| Change | GCC PCH check | Clang PCH check | Launcher |
|---|---|---|---|
| Header content changed | Can accept a stale PCH | Rejects on size or second-resolution mtime change | Miss by metadata and hash |
| Same size and mtime | Accepts | Accepts | Miss by ctime or inode and hash |
| Transitive header removed | Accepts | Rejects | Miss |
| Header touched with identical content | Accepts | Would reject without content validation | Hit with refreshed metadata |
| New header shadows another | Accepts | Accepts | Miss in strict mode |

When supported, the launcher enables Clang's
`-fpch-validate-input-files-content` at construction and use to tolerate
timestamp-only changes. If an input changes during construction, the
launcher falls back to the textual prefix. A failed compilation with a PCH
is checked against a separate minimal translation unit. If the compiler
rejects the PCH, the launcher rebuilds it once. Ordinary script errors do
not regenerate it. Compilation flags and dual-purpose options such as
`-pthread` in `LDLIBS` participate in the PCH build and key. Pure link
flags are excluded. Unrecognized compile options in link categories can
disable caching.

The launcher writes a copy of the script in a private directory, replacing
its shebang with a blank line. It uses `#line` to preserve names and line
numbers and adds the original script directory first in the `-iquote`
search. Working directory and stdin are preserved. Tests cover
`__FILE__`, `__LINE__`, and `std::source_location`. Extensions such as
`__BASE_FILE__` may expose the temporary path. Script filenames can contain
spaces, quotes, Unicode, and newlines. Header filenames the compiler cannot
represent in its depfile may cause a diagnostic or cache bypass. The launcher
passes paths directly without shell interpretation.
