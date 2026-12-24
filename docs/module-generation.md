# Generate module facades with cxx_make_module

`cxx_make_module` generates a named module interface (`.cppm`) for a C or
C++ library. Publish the facade to the local registry with `--publish` and
the launcher can discover it on the next build. The `<pkg>-modules` package
supplies consumer flags and libraries. Run the generator explicitly.

```sh
cxx_make_module /opt/xlnt --output out/
cxx_make_module --package=libcurl --print
cxx_make_module /opt/xlnt --publish
cxx_make_module --inspect /opt/xlnt
```

## Interface construction

The interface includes the library headers in the global module fragment
and re-exports names with declarations such as
`export namespace ns { using ::ns::name; }`. This is the strategy used by
libc++ for its `std` module. Declarations remain attached to the global
module so header and module consumers can refer to the same entities.
Templates, CTAD, ADL, and hidden friends have experimental coverage that
depends on the library and compiler.

The generator streams the subprocess output of Clang's `-ast-dump=json`
with function bodies skipped. AST nesting can exceed 100 levels. Most of
the raw output comes from the standard library and dependencies. Selective
precompilation can omit those declarations from the dump. The package's
include directories define which headers it owns. Discovery uses consumer
flags from `pkg-config --cflags` and `--libs`, or from an explicitly
selected CMake target.

## AST extraction with a precompiled prefix

Clang's AST dump omits declarations loaded from a precompiled header (PCH).
With `--ast-pch=auto`, the generator precompiles suitable external headers
so the dump focuses on the package. In the recorded CppRequests experiment,
the dump dropped from 898 MB to 4.5 MB and median total generation time
from about 2.4 s to 0.8 s. See [benchmark results](../benchmarks/RESULTS.md).

1. A `clang -E` pass finds the external headers included directly by the
   package or translation unit, retaining their original spelling and order.
2. Includes remain in place if they occur inside braces or after a package
   pragma such as `pack` or `visibility`, if an external header includes
   a package header, or if a header declares a name requested by
   `--export-dependency`. The generator locates those declarations by text
   and can use a filtered AST dump for macro-generated names. It caches the
   results as hints.
3. The generator preprocesses the unit again with the proposed prefix first
   and compares tokens per source file, accounting for the moved lines.
   This catches differences involving macro state in either direction,
   `__COUNTER__`, and `__has_include`. If the output changes, the generator
   can leave a suspect header in place and repeat the comparison. It
   identifies suspect headers from macros they define and the changed file
   references. A repeated include without an include guard, such as
   libstdc++'s `<bits/version.h>`, can still be compatible.
4. The launcher builds and caches the PCH with the same compiler flags.
   Its manifest validates both the content and the set of headers read.
   An edited dependency rebuilds the prefix.

| Mode | Behavior |
|---|---|
| `auto` (default) | Falls back to a full AST and records the reason when the prefix cannot be verified |
| `on` | Requires the prefix and fails if it cannot be used |
| `off` | Dumps the complete AST |
| `verify` | Compares generated interfaces, exclusions, coverage, and notes when both paths apply. Read the report to see when only the full AST was usable |

A package's using-declaration for a name from the prefix is one possible
fallback trigger. `generation.json` records the precompiled headers,
headers kept in place and their reasons, phase timings, and any
`ast.fallback` reason. The prefix is used for AST extraction only.
Generated interfaces and validation compile from source.

Matching preprocessed tokens per file does not establish semantic
equivalence. Moving declarations can affect lookup, overload resolution,
and deduction. A matching facade also covers only the exported surface
examined by the generator. Use `--ast-pch=off` and test real consumers when
the distinction matters.

## Export rules

- The facade exports classes, enums and unscoped enumerators, functions
  and overloads, operators and literal operators, class/function/alias/
  variable templates, concepts, typedefs, inline or extern variables,
  inline namespaces, and `extern "C"` functions. Package-owned
  using-declarations can be exported. Using-directives are expanded into
  individual names.
- The report explains omissions including internal linkage (`static`,
  anonymous namespaces, non-inline namespace-scope `const`), implementation
  namespaces such as `detail`, `internal`, and `CurlDetail`, reserved
  identifiers, declarations in namespaces the package does not define,
  namespace aliases, and dependency or standard-library names. Extend
  omissions with `--private-namespace`.
- A function name is omitted when its exported `using` would also name
  an overload with internal linkage. This omits the public overloads of
  that name from the facade and records the reason in `generation.json`.
- The OpenCV 4 facade recovers public `MatExpr` operators and `min`/`max`
  overloads individually. It also supplies forwarding wrappers for selected
  static matrix, rectangle, vector and iterator operations, and for
  `cvRound`. Use `--disable-wrap-static` for consumers that also
  include the OpenCV headers and need the original static overloads without
  competing wrappers. Public `MatExpr` overloads are still exported.
- Specializations, deduction guides, and out-of-line definitions are
  available through the corresponding exported declarations.
- `--export-public-usings` follows a public using-declaration to an owned
  declaration in an implementation namespace. The facade exports the public
  name in its public scope. This covers libraries such as oneTBB, whose public
  algorithms refer to implementation names. Normal linkage and exclusion
  checks still apply.
- Export public dependency types explicitly, for example
  `--export-dependency=nlohmann::json`. Consumers that need macros must
  include the corresponding headers.
- Overrides include `--name` (sets both the published package/artifact name
  and default module name, useful for standalone headers such as
  `/usr/include/leptonica/allheaders.h`), `--module`, `--header`, `--prelude`,
  `--namespace`, `--exclude`, `--cflag`, and `--lib`.

Use `--exclude-header=H` repeatedly or `--exclude-headers=H1,H2` to skip
direct includes selected by discovery or passed with `--header`. Match a
header by its include path, absolute path, or basename. If an umbrella is
excluded, the generator tries the next umbrella and then the remaining
public headers. Retained headers can still include skipped headers
transitively.

Use `--prelude='#define ALGUMACOISA CONTEUDO'` to write a preprocessor line
after `module;` and before the direct includes.

## Macro extraction (experimental)

Named modules do not export preprocessor macros. Pass `--macros` to discover
active package macros (baseline `-E -dM` plus provenance-preserving `-E -dD`),
probe candidates in batches through Clang's AST JSON dump (reusing the
precompiled prefix when available), and emit C++ declarations in the interface:

- `--macros=none` (default), `--macros=constants`, `--macros=types`, or
  `--macros=constants,types`.
- Constant macros are captured in a non-exported named detail namespace before
  any `#undef` and re-exported with `inline constexpr auto`. String literal
  macros are exported as `inline constexpr <char-type> NAME[] = ...;`.
- Type-alias macros are captured with `using` before `#undef` and re-exported.
- Collisions with already-exported global declarations, reserved identifiers,
  keywords, include guards, and failing/recovery AST nodes are excluded and
  recorded in `generation.json` under `"macros"`.
- Filter candidates with `--macro-prefix=PREFIX` (repeatable) and
  `--exclude-macro=NAME` (repeatable).
- `--emit-macro-header` writes `include/<module>.inc` containing
  preprocessor-only macros (function-like, variadic, token pasting,
  stringification, context-dependent) together with their transitive package
  dependencies.
- `--emit-compat-header` writes `include/<module>-compat.inc` restoring
  original package macros (excluding include guards).
- When either `.inc` file is emitted, the companion `.pc` exposes
  `-isystem ${prefix}/include` for consumers, while internal validation compiles
  them with `-I` so real warnings stay visible.

## Validation and comparison

Validation builds the interface and imports it in a translation unit that
names each export in its exported scope. It then links and runs a program
with a header consumer in one unit and a module consumer in another.
Clang also compiles headers and imports in the same unit. The AST compiler
is required. GCC 14 or later, when installed, contributes an informational
result unless `--require-all` is set.
The terminal report starts at the first compiler error when one is available.
If required validation fails with `--output=DIR`, the rejected facade and
the full diagnostics for failed steps are saved under `DIR/.rejected`.

GCC 14 cannot deduce class template arguments through a class template
redeclared in another namespace. The generated facade guards such
re-exports with
`#if !defined(__GNUC__) || defined(__clang__) || __GNUC__ >= 15`. The
original namespace continues to export them.

GCC 14 also fails to expose enumerators of unnamed unscoped enums from the
global module fragment through `using ::NAME;`. Pass `--gcc14-unnamed-enums`
to emit a guarded GCC < 15 workaround that captures their promoted values in
a non-exported detail namespace and re-exports them through an inline
namespace while keeping plain `using ::NAME;` for Clang and GCC 15+.

`--compare=ref.cppm` reads the reference interface's AST and compares its
explicit exports by qualified name with the generated set. It reports
differences on stderr and in `generation.json`. For CppRequests, the
default facade covers 162 of the 168 names in the hand-written interface.
The remaining six are dependency names (`CURL*`, `curl_off_t`, and
`nlohmann::json`). Requesting those with `--export-dependency` brings the
comparison to 168 of 168.

Optional tests in `tests/make_module_integration.cpp` use
`CXX_MAKE_MODULE_XLNT_SOURCE` for building, publishing, and round-tripping
an XLSX using the generated facade, and `CXX_MAKE_MODULE_CPPREQUESTS_PREFIX`
for comparison with the installed hand-written module.

## Output and publication

| File | Contents |
|---|---|
| `modules/<module>.cppm` | Generated source interface |
| `include/<module>.inc` | Optional preprocessor-only macros (`--emit-macro-header`) |
| `include/<module>-compat.inc` | Optional compatibility macros (`--emit-compat-header`) |
| `<pkg>.modules.json` | libc++-format manifest with a `_cxx_execute` extension |
| `pkgconfig/<pkg>-modules.pc` | Companion package metadata |
| `generation.json` | Provenance, options, input SHA-256 digests, compiler, AST metrics, exports, exclusions, and validation |

Each consumer builds its own BMI. The companion `.pc` follows the
[discovery metadata convention](module-discovery.md#publishing-modules-through-pkg-config)
and declares `Requires: <pkg> = <version>` when the consumer can find the
original package without extra search directories. It supplies its own
`Cflags` and `Libs` for a private installation and can add
`-Wl,-rpath,<libdir>` for shared libraries outside linker defaults.

`--publish` requires successful validation and installs to
`$XDG_DATA_HOME/cxx_execute/packages/<pkg>`, or
`~/.local/share/cxx_execute/packages/<pkg>`. Publication stages a complete
generation in a staging directory and uses `renameat2(RENAME_EXCHANGE)`
under a per-package lock to replace an existing generation. Interrupted or
failed generations leave the previous package usable. Use `--force` for
packages that already advertise modules and `--package` to select one of
several `.pc` files under a prefix.

## CMake packages and source trees

Discovery can report existing `compile_commands.json` and CMake File API
replies from an uninstalled source tree. Choose an explicit operation for
CMake evaluation or installation.

- `--cmake-package=Name [PREFIX]` evaluates
  `find_package(Name CONFIG)` in a disposable consumer project and reads
  the imported target's transitive `INTERFACE_*` usage requirements. Choose
  `--cmake-target` when the package namespace contains multiple targets.
- `--build-install` configures, builds, and installs a CMake source tree
  into a private registry prefix at `packages/.prefix/<name>-<key>`.
  It reuses a matching installation based on file paths, sizes, and mtimes
  (excluding `.git` and build directories), the build compiler, the
  standard, and `--cmake-arg` options. It builds out of tree and removes
  the build directory unless `--keep-build` was requested. Use trusted
  checkouts because CMake code runs with your permissions. Some projects,
  including xlnt, generate files in the source tree during configuration.
  Use a writable copy when you want to keep the original checkout intact.

```sh
cxx_make_module ~/src/xlnt --build-install --build-compiler=clang++ \
    --compiler=clang++ --std=c++23 \
    --cmake-arg=-DXLNT_CXX_LANG=23 --cmake-arg=-DSTATIC=ON \
    --cmake-arg=-DTESTS=OFF --publish
cxx_execute modules find xlnt
cxx_execute --compiler clang++ sheet.cpp
```

In shared include directories, package ownership is inferred from the
package's header names. The registry holds one published facade per
package. Older private installations are retained, and the registry
does not automatically choose among arbitrary ABI or package-manager
profiles. Private installation keys track tree metadata and configuration
arguments, with limited visibility into external build inputs.

See [real-library testing](real-library-testing.md) for the optional compatibility matrix.
