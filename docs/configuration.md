# CLI and configuration

## Command-line arguments

```sh
cxx_execute --compiler clang++ --verbose --timings hello.cpp
cxx_execute --no-pch hello.cpp
cxx_execute --pch-default hello.cpp
cxx_execute --pch prefix.hpp hello.cpp
cxx_execute --rebuild hello.cpp
cxx_execute --rebuild-pch hello.cpp
cxx_execute --cxxflag=-O2 --cxxflag=-Wall --ldflag=-fuse-ld=lld --lib=-lm -- hello.cpp arg1
cxx_execute --auto-link net.cpp
cxx_execute --source util.cpp --modules main.cpp
cxx_execute cache stats
cxx_execute cache clean
cxx_execute cache clean-workspace [DIR]
```

`--cppflag`, `--cxxflag`, `--ldflag`, and `--lib` each take one argument
and can be repeated. Pass a two-token compiler option with two occurrences,
such as `--cppflag=-include --cppflag='header with spaces.hpp'`.

Everything after the script path, including `--help` and `--version`, is a
program argument. Use `--` to end launcher option parsing for filenames
starting with a hyphen or matching a subcommand such as `cache`. `argv[0]`
keeps the script path as supplied. The compiled program determines its exit
status and signal behavior. Launcher errors return 2. Compilation failures
preserve the compiler's status. A missing compiler returns 127 and a failed
execution returns 126.

The shebang needs `/usr/bin/env` with `-S` support and must fit the kernel's
shebang length limit. Keep long option lists in the adjacent configuration
file. For scripts without a shebang, invoke `cxx_execute` directly.

## Configuration layers

Each layer is optional. Later layers override scalar settings from earlier
ones. List settings accumulate.

| Layer | File | Scope |
|---|---|---|
| `global` | `$XDG_CONFIG_HOME/cxx_execute/config.conf`, falling back to `~/.config/cxx_execute/config.conf` | All scripts |
| `local` | `.cxx.conf` in the script directory | Scripts in that directory |
| `script` | `hello.cpp.cxx.conf` next to `hello.cpp` | That script |

Environment variables and then CLI options follow the file layers. Local
configuration is loaded from the script's directory only. For administrative
operations, `modules`, `packages`, `cache stats`, and `cache clean` without
a selected script, the current directory is used.
`sources` is script-only, `workspace` is local or script-only, and
`cache_size_mb` is global-only. Relative `pch_header`, `workspace`, `cache_dir`,
`module_paths`, and `sources` resolve relative to the file that declares them.

```text
compiler = "g++"
standard = "c++23"
optimization = "0"
pch = false
cache = "source"
cache_size_mb = 2048
cppflags = []
cxxflags = ["-pipe"]
ldflags = []
ldlibs = []
# pch_header = "prefix.hpp"
```

The configuration parser accepts quoted strings, single-line arrays of
strings, booleans, and integers. A `#` outside a string starts a comment.
Double quotes support `\n`, `\r`, `\t`, `\\`, and `\"`.
Single quotes preserve characters literally. Unknown or duplicate keys and
invalid values produce errors with the filename and line number.
`cache_size_mb` is measured in MiB. The file uses a project-specific format.

## Compiler and flag precedence

Compiler selection proceeds from `--compiler` to `CXX`, then through the
script, local, and global files. With no selection, the launcher uses the
first available driver among `c++`, `g++`, and `clang++`.

Flags are appended in this order: defaults (`-std=c++23 -O0`), global,
local, script, environment, CLI. In each file, `cppflags` precedes
`cxxflags`. The launcher preserves CLI order between preprocessing and
compilation flags. The compiler resolves repeated or conflicting options.
`standard` and `optimization` set the initial defaults, followed by any
later `-std` and `-O` options. If the compiler rejects the automatic
`c++23` default, the launcher tries `c++2b` and then C++20 with a
diagnostic. An explicit standard is used as requested. The launcher reserves
options that control output, input language, dependencies, and PCH.

| Variable | Use |
|---|---|
| `CXX` | Compiler executable and optional arguments. `--compiler` replaces both |
| `CPPFLAGS` | Preprocessing flags for the source and PCH |
| `CXXFLAGS` | Compilation flags for the source and PCH |
| `LDFLAGS` | Link options after the source |
| `LDLIBS` | Libraries after the link options |

Environment values are split on whitespace, honoring single and double
quotes and backslash escapes outside single quotes. Unterminated quotes are
errors. The launcher does not invoke a shell or expand variables, globs, or
command substitutions.

```sh
CPPFLAGS='-I"include with spaces" -DNAME="value with spaces"' \
CXXFLAGS='-O2 -Wall -Wextra' LDLIBS='-pthread' cxx_execute hello.cpp
```

`--compiler` and the `compiler` key take an executable name or path.
`CXX='ccache g++'` selects an opaque invocation chain and disables
persistent reuse for that invocation. Relative paths in CLI flags, including
`--pch`, resolve against the original working directory.

The launcher caches compiler probes, toolchain file digests, search paths,
and capabilities per user. It adds the script directory separately as the
first `-iquote` and an include root. The working directory enters the
compiler identity if discovery depends on a relative option operand
(`-I`, `-iquote`, `-isystem`, `-idirafter`, `-include`, `-imacros`,
`-isysroot`, `--sysroot`, `-B`, `-L`, `-T`, `-fuse-ld=`) or on a
relative or empty path entry in the compiler environment (`PATH`, `CPATH`,
`CPLUS_INCLUDE_PATH`, `C_INCLUDE_PATH`, `LIBRARY_PATH`, `COMPILER_PATH`,
`LD_LIBRARY_PATH`, `GCC_EXEC_PREFIX`). Different flag sets can require
separate capability probes. They share toolchain file digests for the same
driver when metadata and symlink targets match
(`metadata/compiler-files-*`). `--verbose` reports the number hashed and
reused.

## Inspect and manage files

Administrative operations read or write configuration only. Use
`--script FILE` to select the script and its local directory.

| Option | Target |
|---|---|
| `--dump-config[=LAYER]` | `local`, `global`, `script`, or `effective` |
| `--save-config[=LAYER]` | `local`, `global`, or `script` |
| `--edit-config[=LAYER]` | `local`, `global`, or `script` |
| `--unset-config=KEY` | The layer of the selected operation |
| `--clear-config=LIST` | The layer of the selected operation |

The default target is `script` when `--script` is supplied and `local`
otherwise. Unset and clear imply save when used alone. With a layer dump
they preview the change.

```sh
cxx_execute --dump-config
cxx_execute --dump-config=effective --script tool.cpp
cxx_execute --dump-config --script tool.cpp --modules
cxx_execute --save-config --cxxflag=-Wall --no-pch
cxx_execute --save-config --script tool.cpp --package=zlib
cxx_execute --save-config=global --cache=strict --cache-size-mb=4096
cxx_execute --unset-config=cxxflags --script tool.cpp
cxx_execute --clear-config=ldlibs
EDITOR=nano cxx_execute --edit-config --script tool.cpp
```

### Dump

A layer dump is parseable configuration in canonical order, with relative paths
preserved and legacy `validate_external_dependencies` translated to `cache`.
With CLI settings, it shows what an equivalent save would write.

The explicitly requested `effective` dump merges layers and CLI settings for
inspection. It uses absolute paths and comments out global-only
`cache_size_mb` so the output is parseable as script configuration. Copying
it to a layer can duplicate inherited flags, packages, and paths. Use
layer-specific operations to make changes. `auto` settings include comments
describing what selects their policy, and appear as `false` when forced off
by `dependency_tracking = false`. Environment-derived settings appear as
comments because the environment is applied on every run. Interleaved compile
flags are flattened into `cxxflags` to preserve their order. When environment
and CLI values are in the same list, the dump warns that one file cannot
represent the effective environment-before-CLI ordering.

### Save

Save replaces each explicitly selected key in full. Repeating a save cannot
duplicate flags. Other keys, comments, blank lines, ordering, and the edited
line's trailing comment are preserved. Inherited settings and defaults remain
implicit. `--pch-default` writes both `pch = true` and `pch_header = ""`.
CLI paths are resolved from the working directory and written relative to the
configuration file when they are below it. Global paths are absolute.

| CLI option | File key |
|---|---|
| `--compiler` | `compiler` |
| `--standard`, `--optimization` | `standard`, `optimization` |
| `--cache-dir` | `cache_dir` |
| `--cache-size-mb` | `cache_size_mb` (global only) |
| `--pch FILE`, `--pch-default`, `--no-pch` | `pch`, `pch_header` |
| `--cppflag`, `--cxxflag`, `--ldflag`, `--lib` | `cppflags`, `cxxflags`, `ldflags`, `ldlibs` |
| `--cache`, `--jobs` | `cache`, `jobs` |
| `--workspace`, `--artifacts`, `--[no-]compile-commands` | `workspace`, `artifacts`, `compile_commands` |
| `--[no-]dependency-tracking`, `--[no-]modules`, `--[no-]auto-link` (also `=on`, `=off`, `=auto`) | `dependency_tracking`, `modules`, `auto_link` |
| `--module-path`, `--[no-]default-module-paths` | `module_paths`, `default_module_paths` |
| `--package`, `--source` | `packages`, `sources` |

Run-only options such as `--rebuild`, `--rebuild-pch`, `--verbose`,
`--timings`, `--metrics`, and `--time-trace` produce a warning and are
ignored. Use `--script` instead of a positional script or program arguments.
The launcher rejects a save with `--static` (no file key), a `--cppflag`
after a `--cxxflag` (unrepresentable order), an option outside its allowed
layer, or an invalid existing file. Use `--edit-config` to repair an invalid
file.

### Unset and clear

Repeat `--unset-config=KEY` to remove keys and their trailing comments. The
layer then inherits the value from lower layers or the default. Unsetting
`cache` also removes the legacy key. If no lines remain the launcher removes
the file. Comments keep it in place.

`--clear-config=LIST` writes an empty list at the target layer. Lower layers
still contribute their entries. Supported lists are `cppflags`, `cxxflags`,
`ldflags`, `ldlibs`, `packages`, `module_paths`, and `sources`. Unknown
keys, clearing a scalar, and changing and removing the same key in one
operation are errors. To restore the automatic compiler or workspace
selection, remove the defining key. `workspace = ""` also selects the script
directory.

### Edit and publish

Edit opens a copy with `$VISUAL`, then `$EDITOR`, then `vi`. The launcher
tokenizes the editor command using the same rules as flag variables. It
applies CLI settings to the copy before opening it, and starts a new file
with a template comment. An unchanged new file is discarded. A nonzero editor
status cancels the operation. Invalid edits can be reopened interactively.
Outside a terminal, the launcher keeps the edited copy and prints its path.

Save and edit parse the new text with its lower layers and check the combined
policies. For example, enabling modules on top of a configuration with PCH
enabled is rejected. They write and sync a temporary file in the target
directory, then replace the target atomically. Existing permissions are
preserved and symlinks are followed. New files start with private permissions
restricted by the process umask. The launcher locks the resolved destination
directory and existing lower-layer directories during validation and
publication. Different cache locations use the same locks. Edit locks after
the editor exits and publishes only if the target and its contents are
unchanged and validation still passes. On conflict it keeps the edited
copy. External editors that write directly do not participate in these locks.

See [cache and PCH](cache.md) for `--cache` and invalidation rules.
