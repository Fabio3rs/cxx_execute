# Automatic module and dependency discovery

With the toolchain configured once, a script can import a standard-library
module, an interface beside the script, and modules from installed packages.
With a compatible Clang/libc++ toolchain and the corresponding providers
installed, save this as `example.cpp`, mark it executable, and run
`./example.cpp`.

```cpp
#!/usr/bin/env -S cxx_execute
import std;
import database;     // database.cppm beside the script
import cpprequests;  // Installed package with module metadata
import httplib;      // Module supplied by the cpp-httplib package
#include <sqlite3.h> // Linked by auto_link = auto when used

int main() {}
```

The compiler's scanner supplies the imports, using P1689 on GCC or
`clang-scan-deps` on Clang. The launcher finds providers through configured
paths, naming conventions, and installed metadata. The compiler reads the
interfaces using its native search rules. Discovery uses targeted lookups
and the selected toolchain and ABI.

## Import resolution

1. The cached scan identifies imported modules.
2. For each import without a provider among the program's translation units,
   the resolver searches the levels below. The first level that supplies a
   provider wins. `modules find` reports lower-priority providers as shadowed.
3. The launcher adds the interfaces, their implementation units, and their
   required packages to the build. It scans the added units and resolves
   further imports until the graph stops changing. Visited sets and
   repeated-state detection terminate the search at any depth.
4. An interface found by filename must declare the requested module. For
   example, `other.cppm` containing `export module something_else;` is
   rejected and the search continues. A declaration mismatch in an
   interface named by package metadata is a package error.
5. The launcher checks for duplicate providers, cycles, and invalid
   partitions, then builds BMIs and objects in dependency order, links, and
   runs the result.

A missing provider produces a diagnostic listing searched locations and
rejected candidates.

```text
cxx_execute: modules cannot be built:
  missing-provider: import utils (in teste.cpp): no provider found
    searched:
      script directory (script): /home/u/scripts
      module path (default): /home/u/.local/share/cxx/modules
      ...
      pkg-config (cxx_modules variables)
      toolchain library directory: /usr/lib/gcc/x86_64-linux-gnu/14/
  hint: put the interface beside the script (<name>.cppm), ...
```

## Search order

| Order | Source | Label | Kind |
|---|---|---|---|
| 1 | Script directory, or current directory if no script is selected | `script` | Project |
| 2 | Repeated `--module-path DIR` options, in order | `cli` | Project |
| 3 | Colon-separated `CXX_MODULE_PATH` | `env` | Project |
| 4 | `module_paths = [...]` in `script.cpp.cxx.conf` | `script-config` | Project |
| 5 | `module_paths = [...]` in `.cxx.conf` beside the script, or in the current directory if no script is selected | `directory-config` | Project |
| 6 | `module_paths = [...]` in global configuration | `config` | Project |
| 7 | `$XDG_DATA_HOME/cxx/modules` | `default` | Installed |
| 8 | `cxx_make_module` registry at `$XDG_DATA_HOME/cxx_execute/packages/*` | `registry` | Installed |
| 9 | `cxx/modules` under each `$XDG_DATA_DIRS` directory, defaulting to `/usr/local/share:/usr/share` | `default` | Installed |
| 10 | pkg-config packages that advertise modules | `pkg-config` | Installed |
| 11 | Manifests in the toolchain's library directories | `toolchain` | Installed |
| 12 | Prebuilt `<name>.pcm` or `<name>.gcm` in the directories above | `prebuilt` | Depends on directory |

- `--no-default-module-paths` or `default_module_paths = false` removes
  the default XDG paths and the registry (levels 7–9).
- `std` and `std.*` come exclusively from the selected toolchain's standard-library provider.
- Relative CLI and environment paths resolve against the current directory.
  Paths from configuration files resolve against their file's directory.
  Canonical paths are deduplicated in first-seen order and symlinks are
  followed. `modules paths` marks missing directories as `missing`. The
  resolver records their absence so it can detect their later creation.
- Within a directory, a matching interface filename takes precedence over
  manifests. Multiple packages naming the same canonical interface count
  as one provider. If packages name different interfaces for the same
  module, select the desired package with `--package=<package>` or
  `packages = [...]`.
- Discovery rejects interfaces and manifests from world-writable
  directories or owners other than the current user and root. Group-writable
  files are accepted for third-party modules. The standard-library manifest follows stricter
  ownership and permission checks. Manifests supply paths, names, and
  `-I`, `-isystem`, and `-D` options.

### Lookup within a directory

For `import a.b;`, the resolver probes `a.b.cppm`, `a.b.ccm`,
`a.b.cxxm`, `a.b.c++m`, `a.b.ixx`, and `a.b.mpp`. For a partition
`a:p`, it looks for `a-p.<ext>` starting in the importing unit's
directory. These filename probes require no directory listing. The resolver
does not add a matching ordinary `.cpp` file to the build.

A `*.modules.json` manifest maps module names to interface files with
different names and declares implementation units. It uses the libc++
manifest format.

```json
{
  "version": 1, "revision": 1,
  "modules": [
    {"logical-name": "data.store", "source-path": "iface/store.cppm",
     "is-interface": true,
     "local-arguments": {
       "include-directories": ["../include"],
       "definitions": [{"name": "STORE_BASE", "value": "5"}]}},
    {"logical-name": "data.store", "source-path": "impl/store_impl.cpp",
     "is-interface": false}
  ]
}
```

- Paths resolve relative to the manifest.
- `is-interface: false` marks a module implementation unit.
- The `local-arguments` entries `include-directories`,
  `system-include-directories`, and `definitions` apply to the interface.
- Vendor-extension objects such as `_cpprequests` and `_cxx_execute` can
  supply a `"pkg-config"` package name and informational `"imports"`.
  The compiler scanner confirms the actual dependencies.

The cache stores directory indexes as `module-index` artifacts. Validation
uses the directory's `DirRecord` and each manifest's `FileRecord`.

## Publishing modules through pkg-config

Advertise the modules in the package's `.pc` file. CppRequests uses this
convention.

```ini
prefix=${pcfiledir}/../..
cxx_modules_manifest=${libdir}/cpprequests.modules.json
cxx_module_dir=${prefix}/share/cpprequests/modules
cxx_modules=cpprequests
cxx_module_cpprequests=${cxx_module_dir}/cpprequests.cppm
```

- `cxx_modules` lists the provided names separated by spaces.
- `cxx_module_<name>` points to the interface. Replace `.` and `:` in
  the name with `_`, as in `cxx_module_cpprequests_poco`.
- `cxx_modules_manifest` points to a manifest with interface flags,
  implementation units, and additional modules. An entry may name its own
  package. The `cpprequests.poco` entry in the CppRequests manifest, for
  example, names `cpprequests-poco`.
- `${pcfiledir}` keeps the package relocatable. The index uses pkg-config
  to expand variables.

The metadata links modules to packages: `httplib` comes from
`cpp-httplib.pc` and `cpprequests.poco` from `cpprequests-poco.pc`. The
launcher reads consumer flags through `--cflags` and `--libs`, including
`Requires` and, with `--static`, `Requires.private` and `Libs.private`.
Exclude precompiled interface objects such as `libcpprequests-modules.a`
from `Libs` because the launcher builds the interface and linking both
would define its initializer twice.

A library shipping an interface can supply metadata through a `.pc`
adapter. The integration test uses this adapter for the cpp-httplib
interface produced by its own `generate_module.py`.

```ini
prefix=${pcfiledir}/../..
includedir=${prefix}/include
cxx_modules=httplib
cxx_module_httplib=${prefix}/share/cpp-httplib/modules/httplib.cppm

Name: cpp-httplib
Requires: openssl
Cflags: -I${includedir} -DCPPHTTPLIB_OPENSSL_SUPPORT
Libs: -pthread
```

For a library without an interface, such as dotenv-cpp, publish a facade
with `cxx_make_module <prefix> --publish`. The registry is on the search
path and can then supply `import dotenv;`.

The resolver searches `PKG_CONFIG_PATH` first. `PKG_CONFIG_LIBDIR` replaces
the default `pc_path` when set, as in a cross-build or sysroot.
Pkg-config applies `PKG_CONFIG_SYSROOT_DIR`. The first `.pc` for each package
name wins. Only files declaring `cxx_modules=` or `cxx_modules_manifest=`
are expanded in parallel by pkg-config. The persistent index tracks the
pkg-config binary, search directories, and each file record, so even an
in-place edit to a `.pc` file invalidates the index. Its key includes the
`PKG_CONFIG_*` variables. Module discovery does not use dpkg.

When the scanner encounters a missing `<module>.inc` or
`<module>-compat.inc`, auto-link can find the corresponding file in a
published registry package. The launcher retrieves the companion package's
flags and rescans the consumer. This works with the include before or after
the import. The include name follows the logical module name.

## Project and installed interfaces

Project interfaces use the program's flags, including its script-directory
`-iquote`. The direct-hit receipt records their file metadata and missing
higher-priority candidates. In `source` mode, an edit to a project interface
or a newly added `pick.cppm` that shadows it can invalidate the receipt
without consulting packages or listing directories.

Installed interfaces use the toolchain's base flags, the package's flags,
global language flags such as `-pthread`, and manifest arguments. This
excludes script-specific flags and other packages' `-I` or `-D`. The
global store shares their BMIs across scripts with compatible toolchains
and flags. Their headers count as system headers for preprocessing hazards.
For example, an `__has_include` in an installed dotenv header does not
disable executable caching by itself. `--verbose` shows compiler warnings
from installed interfaces.

## Cache behavior

| Mode | Validation on a hit |
|---|---|
| `exists` | The cached binary is available |
| `source` (default) | Script, project translation units and headers, discovered project interfaces, and missing higher-priority project candidates |
| `strict` | Project inputs, toolchain, system headers, packages, installed interfaces, and prebuilt BMIs |
| `off` | Builds every time |

In `source` mode, use `--rebuild` or `--cache=strict` to see a change to
an installed interface or its `.pc` file immediately. A build triggered
by a script edit also sees those changes.

Each BMI and object identity includes the toolchain, effective unit flags,
standard library, and the digests of transitively imported BMIs. The program
identity includes the policies, the configured search order, the packages,
and the interfaces. Installed interfaces are shareable across script paths.

## Standard library modules

With the default `modules = "auto"`, an import of `std` in a script or one
of its dependencies triggers standard-library provisioning. Compatible
scripts share the compiled provider. The launcher prefers the selected
driver's official module manifest and builds only the modules the graph
requires. GCC uses its native module mapper for installed interfaces.

Clang with libstdc++ and no official provider can precompile
`<bits/stdc++.h>` as a header unit and export it through an internally
generated `std` module. This experimental provider exposes the declarations
available in that header for the selected flags. Its export surface can
differ from the standardized `std` module and it supplies only `std`. Use
`--verbose` to see the selected provider and cache decisions.

For a private GCC installation with Clang, set the selection in the
compiler flags. The launcher uses it for both compiling and linking.

```sh
cxx_execute --compiler clang++ --cxxflag=-stdlib=libstdc++ \
  --cxxflag="--gcc-install-dir=$gcc_install_dir" ./example.cpp
```

`--gcc-toolchain=PATH` selects a GCC prefix. `--gcc-install-dir=PATH`
selects the driver installation directory for one version and target.
Relative operands are based on the current working directory. When
provided as separate flag and path arguments, the launcher joins them
into the driver's `=PATH` spelling.
For Debian-layout libstdc++ manifests, absolute packaged header paths under
`/usr` can be resolved within the selected prefix and header tree. Manifest
files and their resolved sources must satisfy the toolchain trust checks.

## Compiler integration

`cxx_execute modules capabilities` reports probes that compile and import
a test module. The launcher caches the results with the compiler identity.

| Capability | Use |
|---|---|
| `explicit_module_mapping` (Clang `-fmodule-file=M=P`) | Interfaces built from source |
| `prebuilt_module_paths` (Clang `-fprebuilt-module-path`) | Prebuilt BMIs without source |
| `module_mapper` (GCC `-fmodule-mapper`) | A mapper per unit with stored and prebuilt BMIs |
| `modules_driver` (Clang `-fmodules-driver`) | Probe only. The launcher manages persistent artifacts and parallel builds itself |
| `reduced_bmi` | `-fmodules-reduced-bmi` for interface builds |
| `standard_library_manifest` | The selected driver reports an installed standard-library manifest |

User-supplied `-fmodule*` options passed through `--cxxflag` disable
persistent executable caching. Launcher-generated options participate in
the managed cache.

## Prebuilt BMIs and ABI

A BMI depends on the compiler build and language options. The launcher
prefers an installed source interface and tries a prebuilt `.pcm` or
`.gcm` only when it finds no source. It probes the import with the selected
compiler and program flags, then caches the result by toolchain, flags,
and BMI digest. An incompatible or corrupt BMI is rejected with the
compiler's diagnostic and the search continues.

```text
rejected: pre/answer.pcm: this compiler cannot import it (built by another
compiler or with other options): ... module file 'pre/answer.pcm' uses a newer
format that cannot be read
```

Supply libraries for a prebuilt BMI through metadata or `--ldflag`.
Libc++ and libstdc++ have incompatible ABIs. Keep separate installation
prefixes for each variant, as the integration tests do with `cpprequests`
and `cpprequests-libcxx`. Metadata does not identify the standard library
used to build a binary package. The launcher queries the selected driver and adds a RUNPATH for private
standard-library directories outside the loader defaults. The executable
then locates the selected library under the normal loader rules.

## Auto-link policy

| Value | Effect |
|---|---|
| `auto` (default) | Builds with selected packages first. On an undefined symbol or missing header, resolves packages and rebuilds if it finds one. Later builds remember to start with auto-link |
| `on` (`--auto-link` or `auto_link = true`) | Resolves packages for included headers up front |
| `off` (`--no-auto-link` or `--auto-link=off`) | Adds no libraries implicitly. A module requiring an unselected package reports a `--package` hint |

Failure signals include `undefined reference`, `undefined symbol`,
`linker command failed` from Clang, `collect2` from GCC, and GCC's echoed
`| #include` line. The latter signals also work for localized diagnostics.
A false positive costs a package query. If it finds nothing, the original
error appears with a note. A header claimed by multiple packages, such as
`openssl/sha.h` in `openssl`, `libssl`, and `libcrypto`, is reported as
ambiguous.

## Diagnostics

```sh
cxx_execute modules paths                # Search paths, pkg-config, and toolchain
cxx_execute modules capabilities         # Detected compiler support
cxx_execute modules find cpprequests      # Provider, alternatives, rejections, and flags
cxx_execute --format=json modules find X  # JSON output
cxx_execute modules list                 # Indexed modules
cxx_execute modules refresh              # Discard indexes
cxx_execute --script s.cpp modules find database  # Resolve as seen by s.cpp
```

Use `--verbose` to print chosen providers, rejections, and the build plan.
`--timings` reports `Module providers: N ms`. `--metrics` adds counts of
searches, index builds, and pkg-config queries.

## Troubleshooting

| Symptom | Cause or action |
|---|---|
| `missing-provider` with the interface beside the script | Check `rejected:` for a different declared module name or verify the extension |
| `ambiguous: several installed packages provide X` | Select a provider with `--package=` |
| `auto_link is off: pass --package=...` | Enable auto-link or select the required package |
| Package module is missing | Use `modules paths` to check the effective pkg-config directories and inspect the package's `cxx_modules` |
| Changes to an installed package are ignored | Use `--rebuild` or `--cache=strict` in place of a `source` hit |
| `symbol lookup error` in libc++ after running an older build | Rebuild so the launcher can apply the rpath |
| GCC 14 fails to import cpp-httplib or CppRequests with nlohmann/json | Use Clang. GCC 14 fails to read cpp-httplib's compiled module and can crash when importing the CppRequests variant |

Header units (`import <x>;`) are outside the supported build model.
